/*
    Adrenaline
    Copyright (C) 2026 shoui520

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
 * Core 1 Vita GXM 960x544 GE Renderer Runtime & Ring Consumer.
 *
 * Manages:
 *   - Dedicated immediate SceGxmContext (independent from vita2d's _vita2d_context)
 *   - Zero-copy sceGxmMapMemory(READ) over all 64 MiB of uncached PSP CDRAM
 *     (0x70000000 32M, 0x72000000 16M, 0x73000000 16M)
 *   - Dynamic 8 MiB vertex + 2 MiB index LPDDR staging rings
 *   - Core 1 (SCE_KERNEL_CPU_MASK_USER_1) lockless consumer thread
 *   - Live menu mode switching (Off / Trace / Native 960x544) & config persistence
 */

#include <arm_neon.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>

#include <psp2/display.h>
#include <psp2/compat.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>

#include "ge_internal.h"
#include "ge_debug.h"
#include "../main.h"

#define GXM_GE_TRACE_PATH       "ux0:data/gxm_ge_trace.txt"
#define GXM_GE_BOOT_LOG_PATH    "ux0:data/gxm_ge_boot.txt"
#define GXM_GE_TELEM_PATH       "ux0:data/gxm_telemetry.txt"

#define GE_VDM_RING_SIZE        (256U * 1024U)
#define GE_VTX_RING_GXM_SIZE    (4U   * 1024U * 1024U)
#define GE_FRAG_RING_GXM_SIZE   (2U   * 1024U * 1024U)
#define GE_FRAG_USSE_SIZE       (64U  * 1024U)

#if GE_DEBUG_DRAWS
void geBootLog(const char *fmt, ...)
{
    char buf[768];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof(buf))
        n = (int)(sizeof(buf) - 1U);
    SceUID fd = sceIoOpen(GXM_GE_BOOT_LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, buf, (SceSize)n);
        sceIoClose(fd);
    }
}
#endif

#define ge_boot_log geBootLog

static uint32_t s_native_log_frames = 0;
static int      s_exc_logged        = 0;
static uint32_t s_bad_usp_logged    = 0;

void geTelemReset(GxmGeCtx *c)
{
    if (!c || !GE_DEBUG_DRAWS)
        return;
    if (!c->telem)
        c->telem = (GeTelemCtx *)calloc(1U, sizeof(GeTelemCtx));
    else
        sceClibMemset(c->telem, 0, sizeof(GeTelemCtx));
}

void geTelemRecordAnom(GxmGeCtx *c, const char *fmt, ...)
{
    if (!c || !c->telem || c->telem->anom_cnt >= GE_TELEM_MAX_ANOM)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->telem->anom[c->telem->anom_cnt],
              sizeof(c->telem->anom[0]), fmt, ap);
    va_end(ap);
    c->telem->anom_cnt++;
}

static int telem_buf_append(char *buf, uint32_t *len, uint32_t cap, const char *fmt, ...)
{
    if (*len + 2U >= cap)
        return 0;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (n <= 0)
        return 0;
    uint32_t add = (uint32_t)n;
    if (*len + add >= cap)
        *len = cap - 1U;
    else
        *len += add;
    return 1;
}

void geTelemFlushFile(GxmGeCtx *c)
{
    if (!c || !c->telem)
        return;
    GeTelemCtx *t = c->telem;

    uint32_t cap = 32U * 1024U;
    char    *buf = (char *)malloc(cap);
    if (!buf)
        return;
    uint32_t len = 0U;

    telem_buf_append(buf, &len, cap,
                     "=== GXM 960x544 Telemetry (proto v%u, DF32_S8 TILED Forward-Z) ===\n",
                     (unsigned)GXM_GE_SHARED_VERSION);

    SceKernelFreeMemorySizeInfo fmi;
    sceClibMemset(&fmi, 0, sizeof(fmi));
    fmi.size = sizeof(fmi);
    sceKernelGetFreeMemorySize(&fmi);
    telem_buf_append(buf, &len, cap,
                     "BOOT: ARM=%d GPU=%d BUS=%d XBAR=%d MHz | free user=%uK cdram=%uK\n",
                     scePowerGetArmClockFrequency(), scePowerGetGpuClockFrequency(),
                     scePowerGetBusClockFrequency(), scePowerGetGpuXbarClockFrequency(),
                     (unsigned)(fmi.size_user >> 10), (unsigned)(fmi.size_cdram >> 10));
    if (t->seed_line[0])
        telem_buf_append(buf, &len, cap, "SEED: %s\n", t->seed_line);
    if (c->bench_line[0])
        telem_buf_append(buf, &len, cap, "BENCH: %s\n", c->bench_line);

    telem_buf_append(buf, &len, cap, "\n[FRAMES]\n");
    for (uint32_t i = 0; i < t->frames_logged && i < GE_TELEM_MAX_FRAMES; ++i) {
        const GeTelemFrame *f = &t->frames[i];
        uint32_t sub = f->vtx_us + f->tex_us + f->draw_us + f->scene_us + f->bounce_us
                     + f->cb_us + f->cache_us + f->stall_us + f->flush_us
                     + f->vjob_wait_us + f->clut_us + f->bbox_us;
        uint32_t oth = (f->parse_us > sub) ? (f->parse_us - sub) : 0U;
        telem_buf_append(buf, &len, cap,
                         "F%u(%s) disp=%08X ok=%d L=%u C=%u rf=%u D=%u B=%u V=%u sp=%u rtt=%u xs=%u txu=%u vrb=%u drp=%u 2p=%u bb=%u/%u"
                         " | dt=%uus ph=%u/%u/%u parse=%uus(vtx=%u tex=%u drw=%u scn=%u fls=%u stl=%u bnc=%u cb=%u cfl=%u cl=%u bb=%u vj=%u/%u/%u vjw=%u oth=%u) gxm=%u(w=%u)us\n",
                         (unsigned)i, f->tag, (unsigned)f->disp_top, f->valid,
                         (unsigned)f->lists, (unsigned)f->cmds, (unsigned)f->refills, (unsigned)f->draws, (unsigned)f->batches,
                         (unsigned)f->verts, (unsigned)f->splits, (unsigned)f->rtts,
                         (unsigned)f->xstarts, (unsigned)f->tex_uploads, (unsigned)f->vram_bounces,
                         (unsigned)f->dropped_prims, (unsigned)f->split2p,
                         (unsigned)f->bbox_culled, (unsigned)f->bbox_calls,
                         (unsigned)f->dt_us, (unsigned)f->fb2e_us, (unsigned)f->e2f_us, (unsigned)f->f2fb_us,
                         (unsigned)f->parse_us, (unsigned)f->vtx_us,
                         (unsigned)f->tex_us, (unsigned)f->draw_us, (unsigned)f->scene_us, (unsigned)f->flush_us,
                         (unsigned)f->stall_us, (unsigned)f->bounce_us,
                         (unsigned)f->cb_us, (unsigned)f->cache_us,
                         (unsigned)f->clut_us, (unsigned)f->bbox_us,
                         (unsigned)f->vjob_busy_us[0], (unsigned)f->vjob_busy_us[1],
                         (unsigned)f->vjob_busy_us[2],
                         (unsigned)f->vjob_wait_us, (unsigned)oth,
                         (unsigned)f->gxm_us, (unsigned)f->gxm_wait_us);
    }

    telem_buf_append(buf, &len, cap,
                     "\n[HISTOGRAMS F2]\nUNIFORM_DEDUP: v=%u/%u f=%u/%u\n"
                     "CALL_STATS: tot=%u uniq=%u rep=%u chain=%u def_chg=%u dirty_chk=%u\nFOP_TOP:",
                     (unsigned)t->f2_vuni_hits, (unsigned)t->f2_vuni_total,
                     (unsigned)t->f2_funi_hits, (unsigned)t->f2_funi_total,
                     (unsigned)t->f2_call_total, (unsigned)t->f2_call_unique,
                     (unsigned)t->f2_call_repeat, (unsigned)t->f2_call_chained,
                     (unsigned)t->f2_def_chg, (unsigned)t->f2_dirty_chk);
    uint32_t used_fop[8] = { 0 };
    for (uint32_t k = 0; k < 8U; ++k) {
        uint32_t best_op = 0U, best_c = 0U;
        for (uint32_t op = 0; op < 256U; ++op) {
            uint32_t cnt = t->fop_counts[op];
            if (cnt <= best_c)
                continue;
            int dup = 0;
            for (uint32_t j = 0; j < k; ++j)
                if (used_fop[j] == op) { dup = 1; break; }
            if (!dup) { best_c = cnt; best_op = op; }
        }
        if (best_c == 0U)
            break;
        used_fop[k] = best_op;
        telem_buf_append(buf, &len, cap, " %02X=%u", (unsigned)best_op, (unsigned)best_c);
    }

    telem_buf_append(buf, &len, cap, "\nOP_TOP:");
    uint32_t used_op[8] = { 0 };
    for (uint32_t k = 0; k < 8U; ++k) {
        uint32_t best_op = 0U, best_c = 0U;
        for (uint32_t op = 0; op < 256U; ++op) {
            uint32_t cnt = t->op_counts[op];
            if (cnt <= best_c)
                continue;
            int dup = 0;
            for (uint32_t j = 0; j < k; ++j)
                if (used_op[j] == op) { dup = 1; break; }
            if (!dup) { best_c = cnt; best_op = op; }
        }
        if (best_c == 0U)
            break;
        used_op[k] = best_op;
        telem_buf_append(buf, &len, cap, " %02X=%u", (unsigned)best_op, (unsigned)best_c);
    }

    telem_buf_append(buf, &len, cap, "\nVTYPE_TOP:");
    uint32_t used_vt[12] = { 0 };
    for (uint32_t k = 0; k < 12U && k < t->vtype_cnt; ++k) {
        uint32_t best_i = 0U, best_v = 0U;
        int found = 0;
        for (uint32_t i = 0; i < t->vtype_cnt; ++i) {
            int dup = 0;
            for (uint32_t j = 0; j < k; ++j)
                if (used_vt[j] == i) { dup = 1; break; }
            if (!dup && (!found || t->vtypes[i].verts > best_v)) {
                best_v = t->vtypes[i].verts;
                best_i = i;
                found  = 1;
            }
        }
        if (!found)
            break;
        used_vt[k] = best_i;
        telem_buf_append(buf, &len, cap, " %06X:%ud/%uv",
                         (unsigned)t->vtypes[best_i].vtype,
                         (unsigned)t->vtypes[best_i].draws,
                         (unsigned)t->vtypes[best_i].verts);
    }
    telem_buf_append(buf, &len, cap, "\n");

    if (t->vp_cnt > 0U) {
        telem_buf_append(buf, &len, cap, "VPS:\n");
        for (uint32_t i = 0; i < t->vp_cnt; ++i) {
            const GeTelemVp *v = &t->vps[i];
            if (v->through) {
                telem_buf_append(buf, &len, cap,
                                 "  V%u n=%u thr=1 fbp=%06X(f=%u) zbp=%06X clip=(%u,%u..%u,%u)\n",
                                 (unsigned)i, (unsigned)v->count, (unsigned)v->fbp, (unsigned)v->fpf,
                                 (unsigned)v->zbp, (unsigned)v->clip[0], (unsigned)v->clip[1],
                                 (unsigned)v->clip[2], (unsigned)v->clip[3]);
            } else {
                telem_buf_append(buf, &len, cap,
                                 "  V%u n=%u thr=0 fbp=%06X(f=%u) zbp=%06X zs=%.1f zp=%.1f mn=%u mx=%u p10=%.3f p14=%.3f clip=(%u,%u..%u,%u)\n",
                                 (unsigned)i, (unsigned)v->count, (unsigned)v->fbp, (unsigned)v->fpf,
                                 (unsigned)v->zbp, (double)v->zs, (double)v->zp,
                                 (unsigned)v->minz, (unsigned)v->maxz,
                                 (double)v->p10, (double)v->p14,
                                 (unsigned)v->clip[0], (unsigned)v->clip[1],
                                 (unsigned)v->clip[2], (unsigned)v->clip[3]);
            }
        }
    }

    if (t->clear_cnt > 0U) {
        telem_buf_append(buf, &len, cap, "\n[CLEARS F2]\n");
        for (uint32_t i = 0; i < t->clear_cnt; ++i) {
            const GeTelemClear *cl = &t->clears[i];
            telem_buf_append(buf, &len, cap,
                             "C%u cmode=%03X col=%08X z=%u fbp=%06X zbp=%06X clip=(%u,%u..%u,%u)\n",
                             (unsigned)i, (unsigned)cl->cmode, (unsigned)cl->col,
                             (unsigned)cl->z, (unsigned)cl->fbp, (unsigned)cl->zbp,
                             (unsigned)cl->clip[0], (unsigned)cl->clip[1],
                             (unsigned)cl->clip[2], (unsigned)cl->clip[3]);
        }
    }

    telem_buf_append(buf, &len, cap, "\n[STATES F2] (unique=%u overflow=%u)\n",
                     (unsigned)t->state_cnt, (unsigned)t->state_overflow);
    for (uint32_t i = 0; i < t->state_cnt; ++i) {
        const GeTelemState *st = &t->states[i];
        telem_buf_append(buf, &len, cap,
                         "S%02u n=%-3u ic=%-6u thr=%u rc=%u fbp=%06X(f=%u) tme=%u p=%u swz=%u tf=%05X "
                         "ate=%u(%06X) cte=%u abe=%u(%04X%s) z=%u/%u/%u bc=%u/%u ste=%u(%06X/%06X) "
                         "pm=%06X/%02X cl=%06X lte=%u vp=%u fp=%u pt=%u%s | vt=%06X tbp=%08X(%ux%u) v0=(%.1f,%.1f,%.1f uv=%.2f,%.2f col=%08X)\n",
                         (unsigned)i, (unsigned)st->count, (unsigned)st->total_ic,
                         (unsigned)st->through, (unsigned)st->is_rects,
                         (unsigned)st->fbp, (unsigned)st->fpf,
                         (unsigned)st->tex_en, (unsigned)st->psm, (unsigned)st->swz,
                         (unsigned)st->tfunc, (unsigned)st->ate, (unsigned)st->atest,
                         (unsigned)st->cte, (unsigned)st->abe, (unsigned)st->alpha_reg,
                         st->alpha_2x ? "*2" : "",
                         (unsigned)st->zte, (unsigned)st->zfunc, (unsigned)st->zmsk,
                         (unsigned)st->bce, (unsigned)st->fface,
                         (unsigned)st->ste, (unsigned)st->stest, (unsigned)st->sop,
                         (unsigned)st->pmsk1, (unsigned)st->pmsk2, (unsigned)st->clut_reg,
                         (unsigned)st->lte, (unsigned)st->vp_kind, (unsigned)st->fp_kind,
                         (unsigned)st->pass_type, st->is_2pass ? " 2P" : "",
                         (unsigned)st->ex_vtype, (unsigned)st->ex_tbp,
                         (unsigned)st->ex_tw, (unsigned)st->ex_th,
                         (double)st->ex_pos[0], (double)st->ex_pos[1], (double)st->ex_pos[2],
                         (double)st->ex_uv[0], (double)st->ex_uv[1], (unsigned)st->ex_col);
    }

    telem_buf_append(buf, &len, cap, "\n[ANOMALIES] (count=%u)\n", (unsigned)t->anom_cnt);
    for (uint32_t i = 0; i < t->anom_cnt; ++i)
        telem_buf_append(buf, &len, cap, "  %s\n", t->anom[i]);

    SceUID fd = sceIoOpen(GXM_GE_TELEM_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, buf, len);
        sceIoClose(fd);
    }
    free(buf);
}

void geVramBounceInvalidate(GxmGeCtx *c)
{
    if (c->ge.clut_raw_pending && ge_is_psp_vram(c->ge.clut_cbp))
        geClutMaterialize(c, &c->ge);
    if (++c->ge.clut_vram_epoch == 0U)
        c->ge.clut_vram_epoch = 1U;
    c->vram_page_valid         = 0U;
    c->vram_shadow_valid       = 0U;
    c->vram_dynamic_pages      = 0U;
    c->vram_static_data_pages  = 0U;
    c->vram_xstart_pages       = 0U;
    c->vjob_vram_pages         = 0U;
    c->sub_vram_pages          = 0U;
    c->vram_tex_pages          = 0U;
    c->vram_bounced_this_frame = 0U;
    c->xstart_ov_cnt           = 0U;
    c->xstart_ov_pages         = 0U;
    c->xov_fast_off            = 0U;
    c->xov_fast_end            = 0U;
    c->xov_fast_ptr            = NULL;
    c->xstart_slab_head        = 0U;
    c->spad_valid              = 0;
    c->dyn_ram_tex_frame       = 0U;
    c->vram_hot_pages          = 0U;
    c->vram_audit_tick         = 0U;
    c->vram_audit_page         = 0U;
    sceClibMemset(c->vram_dyn_idle, 0, sizeof(c->vram_dyn_idle));
    sceClibMemset(c->vram_dyn_changes, 0, sizeof(c->vram_dyn_changes));
}

void geVramBounceInvalidatePages(GxmGeCtx *c, uint32_t page_mask)
{
    if (page_mask != 0U) {
        if ((c->xstart_ov_pages & page_mask) != 0U)
            geVramShadowCommitOverlays(c);
        if (c->ge.clut_raw_pending && ge_is_psp_vram(c->ge.clut_cbp))
            geClutMaterialize(c, &c->ge);
        if (++c->ge.clut_vram_epoch == 0U)
            c->ge.clut_vram_epoch = 1U;
        c->vram_xstart_pages &= ~page_mask;
    }
    c->vram_page_valid &= ~page_mask;
}

/* Wait until no worker core holds PSP RAM lines (all of them are idle: geVjobDrain ran) */
static void ge_wait_l1_flushed(GxmGeCtx *c)
{
    uint32_t nw    = c->vjob_num_workers;
    uint32_t spins = 0U;

    c->dbg_stage = 14U; /* l1_flush */
    while (c->running) {
        uint32_t dirty = c->sub_active ? c->sub_l1_dirty : 0U;
        for (uint32_t wi = 0; wi < nw; ++wi)
            dirty |= c->vjob_w[wi].l1_dirty;
        if (dirty == 0U)
            break;
        if (++spins < 16384U)
            __asm__ volatile("yield" ::: "memory");
        else
            sceKernelDelayThread(50);
    }
    c->dbg_stage = 2U;

    for (uint32_t wi = 0; wi < nw; ++wi)
        c->vjob_w[wi].l1_flush_req = 0U;
    c->sub_l1_flush_req = 0U;
    __asm__ volatile("dmb ish" ::: "memory");
}

void geInvalidateCachedPspRam(GxmGeCtx *c)
{
    GE_DEBUG_MARK2(8U);
    /* Overlays alias RAM bytes of the ending mem_epoch: merge them while still coherent */
    geVramShadowCommitOverlays(c);

    /* Ensure submit & vertex workers finished reading previous mem_epoch before invalidating */
    geVjobDrain(c);

    /* Snapshot any lazy RAM CLUT before Allegrex may overwrite RAM in next epoch */
    if (c->ge.clut_raw_pending && !ge_is_psp_vram(c->ge.clut_cbp))
        geClutMaterialize(c, &c->ge);

    if (!c->ram_cached_ok)
        return;

    uint64_t t0 = c->profile_this_frame ? sceKernelGetProcessTimeWide() : 0ULL;

    /*
     * Clean+invalidate the 32 KiB L1 D-cache of every core that read PSP RAM (~36 us, in
     * parallel). 0x61000000 is mapped L1WBWA (outer non-cacheable, never in L2), so once
     * no L1 holds a line the next read comes from memory.
     */
    uint32_t nw = c->vjob_num_workers;
    for (uint32_t wi = 0; wi < nw; ++wi) {
        if (c->vjob_w[wi].l1_dirty != 0U)
            c->vjob_w[wi].l1_flush_req = 1U;
    }
    if (c->sub_active && c->sub_l1_dirty != 0U)
        c->sub_l1_flush_req = 1U;
    __asm__ volatile("dsb sy" ::: "memory");

    kuCleanInvalidateLocalL1Dcache();
    ge_wait_l1_flushed(c);

    if (c->profile_this_frame)
        c->prof_cache_us += (sceKernelGetProcessTimeWide() - t0);
}

static void ge_run_silicon_bench(GxmGeCtx *c, int rc_a, int rc_b, int rc_g, int rc_x)
{
    if (c->bench_logged || !c->vram_shadow || !c->vtx_pool)
        return;
    c->bench_logged = 1;

    /* 1. Pure ALU latency test: 200,000 dependent LCG steps (~600k cycles = ~1,350 us @ 444 MHz) */
    uint64_t t0 = sceKernelGetProcessTimeWide();
    uint32_t acc = 0x12345678U;
    for (uint32_t i = 0; i < 200000U; ++i) {
        acc = acc * 1664525U + 1013904223U;
        __asm__ volatile("" : "+r"(acc));
    }
    uint32_t alu_us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);

    /* 2. 256 KiB USER_RW -> USER_RW (L1+L2 cached RAM bandwidth) */
    uint8_t *src_rw = c->vram_shadow;
    uint8_t *dst_rw = c->vram_shadow + 256U * 1024U;
    t0 = sceKernelGetProcessTimeWide();
    sceClibMemcpy(dst_rw, src_rw, 256U * 1024U);
    uint32_t rw2rw_us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);

    /* 3. 256 KiB uncached 0x70000000 -> USER_RW (uncached CDRAM burst read bandwidth) */
    t0 = sceKernelGetProcessTimeWide();
    sceClibMemcpy(dst_rw, (const void *)(uintptr_t)VITA_PSP_RAM_UNCACHED, 256U * 1024U);
    uint32_t uc2rw_us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);

    /* 4. 256 KiB L1WBWA 0x61000000 -> USER_RW + 4800 random 32B CDRAM misses + 1x local L1 DCCISW */
    uint32_t l1r_us = 0U, l1rnd_us = 0U, l1fl_us = 0U;
    if (c->ram_cached_ok) {
        kuCleanInvalidateLocalL1Dcache();
        t0 = sceKernelGetProcessTimeWide();
        sceClibMemcpy(dst_rw, (const void *)(uintptr_t)c->ram_cached_base, 256U * 1024U);
        l1r_us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);

        /* 4,800 strided 32B reads across 8 MiB of L1-only CDRAM (models 4,841 random CALLs!) */
        const uint32_t *rb = (const uint32_t *)(uintptr_t)c->ram_cached_base;
        uint32_t        idx = 0U;
        t0 = sceKernelGetProcessTimeWide();
        for (uint32_t i = 0; i < 4800U; ++i) {
            idx = (idx + 1721U) & 0x1FFFF8U;    /* 8 MiB window, 32B aligned */
            acc ^= rb[idx];
        }
        l1rnd_us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);

        t0 = sceKernelGetProcessTimeWide();
        kuCleanInvalidateLocalL1Dcache();
        l1fl_us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    }

    /* 5. 256 KiB USER_RW -> USER_RW_UNCACHE vtx_pool (batch flush write bandwidth) */
    t0 = sceKernelGetProcessTimeWide();
    sceClibMemcpy(c->vtx_pool, src_rw, 256U * 1024U);
    uint32_t rw2uc_us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);

    int pri = sceKernelGetThreadCurrentPriority();
    int aff = sceKernelGetThreadCpuAffinityMask(0);
    snprintf(c->bench_line, sizeof(c->bench_line),
             "alu200k=%uus rw2rw=%uus uc2rw=%uus l1r=%uus l1rnd=%uus l1fl=%uus rw2uc=%uus pri=0x%X aff=0x%X rc=(%d,%d,%d,%d) x=%02X",
             (unsigned)alu_us, (unsigned)rw2rw_us, (unsigned)uc2rw_us,
             (unsigned)l1r_us, (unsigned)l1rnd_us, (unsigned)l1fl_us, (unsigned)rw2uc_us,
             (unsigned)pri, (unsigned)aff, rc_a, rc_b, rc_g, rc_x, (unsigned)(acc & 0xFFU));
    ge_boot_log("[gxm_ge] BENCH: %s\n", c->bench_line);
}

static void ge_set_native_clocks(GxmGeCtx *c, int boost)
{
    if (boost) {
        int rc_a = scePowerSetArmClockFrequency(444);
        int rc_b = scePowerSetBusClockFrequency(222);
        int rc_x = scePowerSetGpuXbarClockFrequency(166);
        int rc_g = scePowerSetGpuClockFrequency(222);
        if (rc_g < 0) {
            rc_g = scePowerSetGpuClockFrequency(166);
            if (rc_g < 0)
                rc_g = scePowerSetGpuClockFrequency(111);
        }
        if (!c->clocks_boosted) {
            c->clocks_boosted = 1;
            ge_boot_log("[gxm_ge] clocks boosted: ARM=%d GPU=%d BUS=%d XBAR=%d MHz\n",
                        scePowerGetArmClockFrequency(),
                        scePowerGetGpuClockFrequency(),
                        scePowerGetBusClockFrequency(),
                        scePowerGetGpuXbarClockFrequency());
            if (GE_DEBUG_DRAWS)
                ge_run_silicon_bench(c, rc_a, rc_b, rc_g, rc_x);
        }
    } else if (c->clocks_boosted) {
        scePowerSetGpuClockFrequency(41);
        c->clocks_boosted = 0;
    }
}

/*
 * Dynamic eDRAM pages (display lists, vertices, indices written by the game's CPU).
 *
 * PUSH_MASK skips a page when a hash of 1 word in 127 is unchanged. That is nearly free for
 * static geometry, but misses small edits: Disgaea rebuilds its lists in eDRAM every frame
 * and kept drawing old commands. The Vita compares whole pages instead. A page seen changing
 * GE_DYN_HOT_CHANGES times becomes hot and is copied on every request, until it has stayed
 * identical for GE_DYN_COOL_COPIES copies. Every GE_DYN_AUDIT_PERIOD requests one cold page
 * is copied as well, so an edit the hash cannot see is still found.
 */
#define GE_DYN_HOT_CHANGES  3U
#define GE_DYN_COOL_COPIES  3600U
#define GE_DYN_AUDIT_PERIOD 8U
#define GE_VRAM_PAGE_SIZE   65536U
#define GE_BOUNCE_TAIL      64U

static int ge_page_equal(const uint8_t *a, const uint8_t *b)
{
    for (uint32_t i = 0; i < GE_VRAM_PAGE_SIZE; i += 64U) {
        uint32x4_t d0 = veorq_u32(vld1q_u32((const uint32_t *)(a + i)),
                                  vld1q_u32((const uint32_t *)(b + i)));
        uint32x4_t d1 = veorq_u32(vld1q_u32((const uint32_t *)(a + i + 16U)),
                                  vld1q_u32((const uint32_t *)(b + i + 16U)));
        uint32x4_t d2 = veorq_u32(vld1q_u32((const uint32_t *)(a + i + 32U)),
                                  vld1q_u32((const uint32_t *)(b + i + 32U)));
        uint32x4_t d3 = veorq_u32(vld1q_u32((const uint32_t *)(a + i + 48U)),
                                  vld1q_u32((const uint32_t *)(b + i + 48U)));
        uint32x4_t d  = vorrq_u32(vorrq_u32(d0, d1), vorrq_u32(d2, d3));
        uint32x2_t r  = vorr_u32(vget_low_u32(d), vget_high_u32(d));

        if ((vget_lane_u32(r, 0) | vget_lane_u32(r, 1)) != 0U)
            return 0;
    }
    return 1;
}

static void ge_dyn_page_changed(GxmGeCtx *c, uint32_t p)
{
    c->vram_dyn_idle[p] = 0U;
    if (c->vram_dyn_changes[p] < GE_DYN_HOT_CHANGES)
        c->vram_dyn_changes[p]++;
    if (c->vram_dyn_changes[p] >= GE_DYN_HOT_CHANGES)
        c->vram_hot_pages |= 1U << p;
}

static void ge_dyn_page_unchanged(GxmGeCtx *c, uint32_t p)
{
    uint32_t bit = 1U << p;

    if ((c->vram_hot_pages & bit) == 0U || ++c->vram_dyn_idle[p] < GE_DYN_COOL_COPIES)
        return;

    /* One more change is enough to make it hot again */
    c->vram_hot_pages      &= ~bit;
    c->vram_dyn_idle[p]     = 0U;
    c->vram_dyn_changes[p]  = GE_DYN_HOT_CHANGES - 1U;
}

static int ge_on_submit_core(const GxmGeCtx *c)
{
    return c->sub_thid >= 0 && sceKernelGetThreadId() == c->sub_thid;
}

/*
 * direct: the other cores read the memory the Allegrex side is about to write, not a copy.
 * An open scene can stay: the GPU never reads any of this, and nobody waits for the scene
 * lock while holding vram_bounce_mtx.
 */
static void ge_bounce_begin(GxmGeCtx *c, int direct)
{
    if (direct && !ge_on_submit_core(c))
        geVjobDrain(c);
    c->dbg_stage = 10U; /* vram_bounce */

    if (c->vram_bounce_mtx_init)
        sceKernelLockLwMutex(&c->vram_bounce_mtx, 1, NULL);
}

static void ge_bounce_end(GxmGeCtx *c, uint64_t t0)
{
    if (c->vram_bounce_mtx_init)
        sceKernelUnlockLwMutex(&c->vram_bounce_mtx, 1);

    if (c->profile_this_frame)
        c->prof_bounce_us += (sceKernelGetProcessTimeWide() - t0);
    c->frame_vram_bounces++;
}

/* One request/ack round trip with the Allegrex side. Caller holds vram_bounce_mtx. */
static int ge_bounce_call(GxmGeCtx *c, uint32_t op, uint32_t off, uint32_t len)
{
    GxmGeShared *s   = c->shm;
    uint32_t     req = s->vram_req_seq + 1U;

    s->vram_req_op  = op;
    s->vram_req_off = off;
    s->vram_req_len = len;
    __sync_synchronize();
    s->vram_req_seq = req;
    __sync_synchronize();

    if (s->irq_pending == 0U) {
        s->irq_pending = 1U;
        __sync_synchronize();
        sceCompatInterrupt(GXM_GE_VIRTUAL_INTR);
    }

    GE_DEBUG_MARK2(6U);
    uint64_t t0        = sceKernelGetProcessTimeWide();
    int      re_kicked = 0;
    geDebugCountBounce(op);
    while (s->vram_ack_seq != req && c->running) {
        if (s->mode == GXM_GE_MODE_OFF || c->state_park_req)
            return 0;
        uint64_t dt = sceKernelGetProcessTimeWide() - t0;
        if (dt > 200000ULL)
            return 0;   /* 200ms safety watchdog */
        if (!re_kicked && dt > 250ULL && s->irq_pending == 0U) {
            s->irq_pending = 1U;
            __sync_synchronize();
            sceCompatInterrupt(GXM_GE_VIRTUAL_INTR);
            re_kicked = 1;
        }
        if (dt < 1500ULL)
            __asm__ volatile("yield" ::: "memory");
        else
            sceKernelDelayThread(100);
    }

    __sync_synchronize();
    geDebugBounceDone(op, off, s->vram_req_off, sceKernelGetProcessTimeWide() - t0);
    return (s->vram_ack_seq == req) ? 1 : 0;
}

/*
 * Pages of vram_shadow are about to change: let the other cores finish reading them. Most
 * requests find nothing new and never get here. Gran Turismo sends its list in 17 pieces per
 * frame, and every piece may have changed its vertices. Core 3 may need the mutex to finish.
 */
static void ge_shadow_wait_readers(GxmGeCtx *c)
{
    if (ge_on_submit_core(c))
        return;
    if (c->vram_bounce_mtx_init)
        sceKernelUnlockLwMutex(&c->vram_bounce_mtx, 1);
    geVjobDrain(c);
    if (c->vram_bounce_mtx_init)
        sceKernelLockLwMutex(&c->vram_bounce_mtx, 1, NULL);
}

/* Refresh Vita's L1/L2-cached eDRAM shadow from the bounce buffer via its L1WBWA mirror */
static void ge_shadow_refresh(GxmGeCtx *c, uint32_t pages)
{
    if (pages == 0U || c->vram_shadow == NULL)
        return;

    ge_shadow_wait_readers(c);
    uint32_t src_base = VITA_PSP_VRAM_BOUNCE;
    if (c->ram_cached_ok) {
        kuCleanInvalidateLocalL1Dcache();
        src_base = c->ram_cached_base + (VITA_PSP_VRAM_BOUNCE - VITA_PSP_RAM_UNCACHED);
    }

    uint32_t tracked = c->vram_shadow_valid & c->vram_dynamic_pages & ~c->vram_xstart_pages;
    uint32_t m       = pages;
    while (m != 0U) {
        uint32_t       p   = (uint32_t)__builtin_ctz(m);
        uint8_t       *dst = c->vram_shadow + (p << 16);
        const uint8_t *src = (const uint8_t *)(uintptr_t)(src_base + (p << 16));
        m &= m - 1U;

        if ((tracked & (1U << p)) != 0U) {
            if (ge_page_equal(dst, src)) {
                ge_dyn_page_unchanged(c, p);
                continue;
            }
            ge_dyn_page_changed(c, p);
        }
        sceClibMemcpy(dst, src, GE_VRAM_PAGE_SIZE);
    }

    /* Keep no bounce lines: the next bounce may be read on another core */
    if (c->ram_cached_ok)
        kuCleanInvalidateLocalL1Dcache();
    c->vram_shadow_valid |= pages;
}

/* *copied: pages that had changed (GXM_GE_VRAM_REQ_PUSH_MASK), read before another core can ask */
static int ge_request_bounce(GxmGeCtx *c, uint32_t op, uint32_t off, uint32_t len, uint32_t *copied)
{
    GxmGeShared *s = c->shm;
    if (!s || !c->running || s->mode == GXM_GE_MODE_OFF)
        return 0;

    ge_bounce_begin(c, op == GXM_GE_VRAM_REQ_PUSH_SPAD || c->vram_shadow == NULL);
    uint64_t t0 = sceKernelGetProcessTimeWide();
    int      ok = ge_bounce_call(c, op, off, len);

    if (ok && (op == GXM_GE_VRAM_REQ_PUSH_MASK ||
               (op == GXM_GE_VRAM_REQ_PUSH && len > 0U && off < PSP_VRAM_SIZE))) {
        uint32_t copied_mask = s->vram_req_off;
        if (copied != NULL)
            *copied = copied_mask;
        uint32_t span_mask   = off;
        if (op == GXM_GE_VRAM_REQ_PUSH) {
            uint32_t end_o = off + len;
            if (end_o > PSP_VRAM_SIZE)
                end_o = PSP_VRAM_SIZE;
            uint32_t p0 = off >> 16;
            uint32_t p1 = (end_o - 1U) >> 16;
            span_mask   = (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);
        }
        ge_shadow_refresh(c, span_mask & (copied_mask | ~c->vram_shadow_valid));
    }

    ge_bounce_end(c, t0);
    return ok;
}

/*
 * Copy whole pages without the sampled hash. The Allegrex side only hashes requests that are
 * 64 KiB aligned, so each run of pages goes over as "all but the last 64 bytes", then the rest.
 */
static int ge_request_pages_forced(GxmGeCtx *c, uint32_t pages)
{
    GxmGeShared *s = c->shm;
    if (!s || !c->running || s->mode == GXM_GE_MODE_OFF)
        return 0;

    ge_bounce_begin(c, c->vram_shadow == NULL);
    uint64_t t0 = sceKernelGetProcessTimeWide();
    uint32_t m  = pages;
    int      ok = 1;
    while (ok && m != 0U) {
        uint32_t p0 = (uint32_t)__builtin_ctz(m);
        uint32_t n  = 0U;
        while (p0 + n < 32U && (m & (1U << (p0 + n))) != 0U) {
            m &= ~(1U << (p0 + n));
            n++;
        }
        uint32_t off  = p0 << 16;
        uint32_t body = (n << 16) - GE_BOUNCE_TAIL;
        ok = ge_bounce_call(c, GXM_GE_VRAM_REQ_PUSH, off, body) &&
             ge_bounce_call(c, GXM_GE_VRAM_REQ_PUSH, off + body, GE_BOUNCE_TAIL);
    }
    if (ok)
        ge_shadow_refresh(c, pages);

    ge_bounce_end(c, t0);
    return ok;
}

/* Next cold dynamic page to verify in full, or 0 when none is due */
static uint32_t ge_dyn_audit_page(GxmGeCtx *c, uint32_t cold)
{
    if (cold == 0U || (++c->vram_audit_tick % GE_DYN_AUDIT_PERIOD) != 0U)
        return 0U;

    uint32_t later = cold & (0xFFFFFFFFU << c->vram_audit_page);
    uint32_t p     = (uint32_t)__builtin_ctz(later != 0U ? later : cold);
    c->vram_audit_page = (p + 1U) & 31U;
    return 1U << p;
}

static int ge_request_pages(GxmGeCtx *c, uint32_t pages, int is_tex, uint32_t *copied_out)
{
    uint32_t forced = pages & c->vram_hot_pages;
    if (!is_tex)
        forced |= ge_dyn_audit_page(c, pages & ~forced & c->vram_shadow_valid);

    uint32_t cold   = pages & ~forced;
    uint32_t copied = forced;
    if (cold != 0U) {
        uint32_t changed = 0U;
        if (!ge_request_bounce(c, GXM_GE_VRAM_REQ_PUSH_MASK, cold, 0U, &changed))
            return 0;
        copied |= changed;
    }
    if (forced != 0U && !ge_request_pages_forced(c, forced))
        return 0;

    *copied_out = copied;
    return 1;
}

static const void *ge_psp_ptr_impl(GxmGeCtx *c, uint32_t psp_addr, uint32_t min_len,
                                   uint32_t *avail_out, int is_tex)
{
    uint32_t phys = psp_addr & GE_ADDR_MASK;

    /* Fast path: PSP Main RAM (L1WBWA cached 0x60000000 when verified, else uncached 0x70000000) */
    if (phys >= PSP_RAM_BASE && phys < PSP_RAM_END) {
        uint32_t avail = PSP_RAM_END - phys;
        if (avail_out)
            *avail_out = avail;
        uint32_t touch = (min_len > 0U && min_len < avail) ? min_len : (min_len > 0U ? avail : 4U);
        return ge_psp_ram_read_ptr(c, phys, touch);
    }

    /* Universal PSP eDRAM path (0x04000000..0x047FFFFF -> 2 MiB mirrored, 64 KiB pages) */
    if (phys >= PSP_VRAM_BASE && phys < PSP_VRAM_END) {
        uint32_t off = phys & PSP_VRAM_MASK;
        if (min_len == 0U)
            min_len = 4U;
        uint32_t end_off = off + min_len;
        if (end_off > PSP_VRAM_SIZE)
            end_off = PSP_VRAM_SIZE;

        uint32_t p0        = off >> 16;
        uint32_t p1        = (end_off - 1U) >> 16;
        uint32_t need_mask = (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);

        /* Track dynamic eDRAM (DLs/verts/idxs) separately from eDRAM textures */
        if (is_tex)
            c->vram_tex_pages |= need_mask;
        else
            c->vram_dynamic_pages |= need_mask & ~c->vram_xstart_pages;

        /* Merge any uncommitted Core 2 XSTART vertex overlays touching these pages */
        if (__builtin_expect(c->xstart_ov_cnt != 0U && (c->xstart_ov_pages & need_mask) != 0U, 0)) {
            if (!is_tex || !(c->sub_thid >= 0 && sceKernelGetThreadId() == c->sub_thid))
                geVramShadowCommitRange(c, p0 << 16, (p1 + 1U) << 16);
        }

        uint32_t missing = need_mask & ~c->vram_page_valid;
        if (missing != 0U) {
            /*
             * Coalesce all invalidated dynamic eDRAM pages into ONE exact bitmask
             * bounce IRQ so Allegrex hashes & skips unchanged pages cleanly (never
             * freeze live eDRAM DLs/verts for 64 frames like Disgaea / Shining Blade!).
             */
            uint32_t req_mask = is_tex
                              ? missing
                              : (((c->vram_dynamic_pages | need_mask) & ~c->vram_xstart_pages)
                                 & ~c->vram_page_valid);
            if (req_mask != 0U) {
                uint32_t copied = 0U;
                if (!ge_request_pages(c, req_mask, is_tex, &copied)) {
                    if (avail_out)
                        *avail_out = 0U;
                    return NULL;
                }
                if (!is_tex) {
                    geTelemRecordAnom(c, "dyn_vram psp=0x%08X req=0x%08X dyn=0x%08X cp=0x%08X hot=0x%08X",
                                      (unsigned)psp_addr, (unsigned)req_mask,
                                      (unsigned)c->vram_dynamic_pages,
                                      (unsigned)copied, (unsigned)c->vram_hot_pages);
                }
                c->vram_page_valid |= req_mask;
            }
        }

        if (avail_out)
            *avail_out = PSP_VRAM_SIZE - off;
        return c->vram_shadow
             ? (const void *)(c->vram_shadow + off)
             : (const void *)(uintptr_t)(VITA_PSP_VRAM_BOUNCE + off);
    }

    /* Universal PSP Scratchpad path (0x00010000..0x00013FFF -> 16 KiB) */
    if (phys >= PSP_SPAD_BASE && phys < PSP_SPAD_END) {
        uint32_t off = phys - PSP_SPAD_BASE;
        if (!c->spad_valid) {
            if (!ge_request_bounce(c, GXM_GE_VRAM_REQ_PUSH_SPAD, 0U, GXM_GE_SPAD_BOUNCE_SIZE, NULL)) {
                if (avail_out)
                    *avail_out = 0U;
                return NULL;
            }
            c->spad_valid = 1;
        }
        if (avail_out)
            *avail_out = GXM_GE_SPAD_BOUNCE_SIZE - off;
        return (const void *)(uintptr_t)(VITA_PSP_SPAD_BOUNCE + off);
    }

    if (avail_out)
        *avail_out = 0U;
    return NULL;
}

const void *gePspDataPtr(GxmGeCtx *c, uint32_t psp_addr, uint32_t min_len, uint32_t *avail_out)
{
    return ge_psp_ptr_impl(c, psp_addr, min_len, avail_out, 0);
}

const void *gePspTexPtr(GxmGeCtx *c, uint32_t psp_addr, uint32_t min_len, uint32_t *avail_out)
{
    return ge_psp_ptr_impl(c, psp_addr, min_len, avail_out, 1);
}

/* Which 64 KiB pages of real eDRAM changed (by sampled hash) since they were last fetched? */
uint32_t gePspVramChanged(GxmGeCtx *c, uint32_t vram_off, uint32_t len)
{
    if (len == 0U || vram_off >= PSP_VRAM_SIZE)
        return 0U;
    if (len > PSP_VRAM_SIZE - vram_off)
        len = PSP_VRAM_SIZE - vram_off;

    uint32_t p0     = vram_off >> 16;
    uint32_t p1     = (vram_off + len - 1U) >> 16;
    uint32_t pages  = (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);
    uint32_t copied = 0U;

    /* Hot pages are copied unseen, and those written by XSTART belong to the renderer */
    pages &= ~(c->vram_hot_pages | c->vram_xstart_pages);
    if (pages == 0U || !ge_request_pages(c, pages, 1, &copied))
        return 0U;
    c->vram_page_valid |= pages;
    return copied & pages;
}

#if GE_DEBUG_DRAWS
/*
 * Like gePspTexPtr(), but always copies: the usual request skips pages whose sampled hash
 * did not change, which misses details as small as a one-pixel border.
 */
const void *gePspVramFresh(GxmGeCtx *c, uint32_t vram_off, uint32_t len)
{
    if (len == 0U || vram_off >= PSP_VRAM_SIZE || len > PSP_VRAM_SIZE - vram_off)
        return NULL;

    uint32_t p0    = vram_off >> 16;
    uint32_t p1    = (vram_off + len - 1U) >> 16;
    uint32_t pages = ((0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0)) & ~c->vram_xstart_pages;
    if (pages != 0U) {
        if (!ge_request_pages_forced(c, pages))
            return NULL;
        c->vram_page_valid |= pages;
    }
    return gePspTexPtr(c, PSP_VRAM_BASE + vram_off, len, NULL);
}
#endif

void gxmGeSceneLock(void)
{
    if (g_ge_ctx.scene_mtx_init)
        sceKernelLockLwMutex(&g_ge_ctx.scene_mtx, 1, NULL);
}

int gxmGeSceneLockCore0(void)
{
    g_ge_ctx.core0_wants_scene = 1;
    __sync_synchronize();
    int ok = 1;
    if (g_ge_ctx.scene_mtx_init) {
        SceUInt timeout = 50000;    /* 50ms safety cap so Core 0 can never hard-freeze */
        if (sceKernelLockLwMutex(&g_ge_ctx.scene_mtx, 1, &timeout) < 0)
            ok = 0;
    }
    g_ge_ctx.core0_wants_scene = 0;
    return ok;
}

void gxmGeSceneUnlock(void)
{
    if (g_ge_ctx.scene_mtx_init)
        sceKernelUnlockLwMutex(&g_ge_ctx.scene_mtx, 1);
}

/* Global renderer state & menu-bound mode setting */
GxmGeCtx g_ge_ctx;
static uint8_t s_mode = GXM_GE_MODE_OFF;    /* what Adrenaline asked for */

/* ---- GPU Memory Allocators ---- */

void *geGpuAlloc(SceKernelMemBlockType type, uint32_t size, uint32_t align,
                 SceGxmMemoryAttribFlags attribs, SceUID *uid_out)
{
    (void)align;
    if (type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW)
        size = ge_align_up(size, 256U * 1024U);
    else
        size = ge_align_up(size, 4U * 1024U);

    SceUID uid = sceKernelAllocMemBlock("GxmGeGpu", type, size, NULL);
    if (uid < 0 && type == SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE) {
        /* The physically contiguous budget is separate and otherwise stays unused */
        uint32_t pc_size = ge_align_up(size, 1024U * 1024U);
        SceUID   pc_uid  = sceKernelAllocMemBlock("GxmGeGpu",
                                                  SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,
                                                  pc_size, NULL);
        if (pc_uid >= 0) {
            uid  = pc_uid;
            size = pc_size;
        }
    }
    if (uid < 0) {
        if (type != SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW) {
            static int s_mb_err = 0;
            if (s_mb_err < 8) {
                geBootLog("[gxm_ge] FAIL AllocMemBlock type=0x%X size=%u rc=0x%08X\n",
                          (unsigned)type, (unsigned)size, (unsigned)uid);
                s_mb_err++;
            }
        }
        *uid_out = -1;
        return NULL;
    }

    void *mem = NULL;
    if (sceKernelGetMemBlockBase(uid, &mem) < 0 || !mem) {
        sceKernelFreeMemBlock(uid);
        *uid_out = -1;
        return NULL;
    }

    int map_rc = sceGxmMapMemory(mem, size, attribs);
    if (map_rc < 0) {
        static int s_map_err = 0;
        if (s_map_err < 8) {
            geBootLog("[gxm_ge] FAIL sceGxmMapMemory type=0x%X ptr=%p size=%u rc=0x%08X\n",
                      (unsigned)type, mem, (unsigned)size, (unsigned)map_rc);
            s_map_err++;
        }
        sceKernelFreeMemBlock(uid);
        *uid_out = -1;
        return NULL;
    }

    *uid_out = uid;
    return mem;
}

void geGpuFree(SceUID uid, void *ptr)
{
    if (ptr)
        sceGxmUnmapMemory(ptr);
    if (uid >= 0)
        sceKernelFreeMemBlock(uid);
}

void *geVertexUsseAlloc(uint32_t size, SceUID *uid_out, uint32_t *offset_out)
{
    size = ge_align_up(size, 4U * 1024U);
    SceUID uid = sceKernelAllocMemBlock("GxmGeVUsse",
                                      SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                      size, NULL);
    if (uid < 0) {
        *uid_out = -1;
        return NULL;
    }
    void *mem = NULL;
    if (sceKernelGetMemBlockBase(uid, &mem) < 0 || !mem) {
        sceKernelFreeMemBlock(uid);
        *uid_out = -1;
        return NULL;
    }
    if (sceGxmMapVertexUsseMemory(mem, size, offset_out) < 0) {
        sceKernelFreeMemBlock(uid);
        *uid_out = -1;
        return NULL;
    }
    *uid_out = uid;
    return mem;
}

void *geFragmentUsseAlloc(uint32_t size, SceUID *uid_out, uint32_t *offset_out)
{
    size = ge_align_up(size, 4U * 1024U);
    SceUID uid = sceKernelAllocMemBlock("GxmGeFUsse",
                                      SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                      size, NULL);
    if (uid < 0) {
        *uid_out = -1;
        return NULL;
    }
    void *mem = NULL;
    if (sceKernelGetMemBlockBase(uid, &mem) < 0 || !mem) {
        sceKernelFreeMemBlock(uid);
        *uid_out = -1;
        return NULL;
    }
    if (sceGxmMapFragmentUsseMemory(mem, size, offset_out) < 0) {
        sceKernelFreeMemBlock(uid);
        *uid_out = -1;
        return NULL;
    }
    *uid_out = uid;
    return mem;
}

void geFlushGpuRings(GxmGeCtx *c)
{
    geVfbEndScene(c);
    if (c->gxm)
        sceGxmFinish(c->gxm);
    for (uint32_t i = 0; i < GE_RING_BUFS; ++i) {
        c->ring_notif_ptr[i] = NULL;
        c->ring_notif_val[i] = 0U;
    }
    c->vtx_head      = 0U;
    c->idx_head      = 0U;
    c->st_vuni_valid = 0;
    c->st_funi_valid = 0;
}

void geSwapGeomRing(GxmGeCtx *c, volatile uint32_t *notif_ptr, uint32_t notif_val)
{
    c->ring_notif_ptr[c->ring_idx] = notif_ptr;
    c->ring_notif_val[c->ring_idx] = notif_val;

    uint32_t           next     = c->ring_idx ^ 1U;
    volatile uint32_t *wait_ptr = c->ring_notif_ptr[next];
    uint32_t           wait_val = c->ring_notif_val[next];

    /* Wait ONLY if SGX543 hasn't yet finished the geometry from 2 frames ago */
    if (wait_ptr != NULL && wait_val != 0U && (int32_t)(*wait_ptr - wait_val) < 0) {
        c->dbg_stage = 9U;  /* ring_swap_wait */
        uint64_t tw0 = sceKernelGetProcessTimeWide();
        if (wait_ptr == c->geom_notif_ptr) {
            /* Shared monotonic fence may advance past wait_val: poll >= safely (never hangs!) */
            while ((int32_t)(*wait_ptr - wait_val) < 0 && c->running)
                sceKernelDelayThread(100);
        } else {
            SceGxmNotification wait_n = { wait_ptr, wait_val };
            sceGxmNotificationWait(&wait_n);
        }
        c->frame_gxm_wait_us += (sceKernelGetProcessTimeWide() - tw0);
    }
    c->ring_notif_ptr[next] = NULL;
    c->ring_notif_val[next] = 0U;

    c->ring_idx      = next;
    c->vtx_pool      = c->vtx_pool_buf[next];
    c->idx_pool      = c->idx_pool_buf[next];
    c->vtx_head      = 0U;
    c->idx_head      = 0U;
    c->st_vuni_valid = 0;
    c->st_funi_valid = 0;
}

void geEnsureRingSpace(GxmGeCtx *c, uint32_t vtx_bytes, uint32_t idx_bytes)
{
    vtx_bytes = ge_align_up(vtx_bytes, 32U);
    idx_bytes = ge_align_up(idx_bytes, 32U);
    if (c->vtx_head + vtx_bytes > GE_VTX_RING_SIZE ||
        c->idx_head + idx_bytes > GE_IDX_RING_SIZE)
        geFlushGpuRings(c);
}

void *geAllocVerts(GxmGeCtx *c, uint32_t bytes)
{
    bytes = ge_align_up(bytes, 32U);
    if (bytes > GE_VTX_RING_SIZE)
        return NULL;
    if (c->vtx_head + bytes > GE_VTX_RING_SIZE)
        geFlushGpuRings(c);
    void *p = c->vtx_pool + c->vtx_head;
    c->vtx_head += bytes;
    return p;
}

void *geAllocIndices(GxmGeCtx *c, uint32_t bytes)
{
    bytes = ge_align_up(bytes, 32U);
    if (bytes > GE_IDX_RING_SIZE)
        return NULL;
    if (c->idx_head + bytes > GE_IDX_RING_SIZE)
        geFlushGpuRings(c);
    void *p = c->idx_pool + c->idx_head;
    c->idx_head += bytes;
    return p;
}

/* ---- Map All 64 MiB Uncached PSP CDRAM Zero-Copy for SGX543 ---- */

static void map_psp_cdram_for_sgx(void)
{
    sceGxmMapMemory((void *)0x70000000U, 0x02000000U, SCE_GXM_MEMORY_ATTRIB_READ);
    sceGxmMapMemory((void *)0x72000000U, 0x01000000U, SCE_GXM_MEMORY_ATTRIB_READ);
    sceGxmMapMemory((void *)0x73000000U, 0x01000000U, SCE_GXM_MEMORY_ATTRIB_READ);
}

/* ---- Telemetry & Trace Logger ---- */

static void publish_frame_stats(GxmGeCtx *c)
{
    GxmGeShared *s = c->shm;
    if (!s)
        return;

    uint32_t vfb_cnt = 0;
    for (uint32_t i = 0; i < GE_MAX_VFBS; ++i) {
        if (c->vfbs[i].in_use)
            vfb_cnt++;
    }

    s->stat_frames      = c->frame_no;
    s->stat_lists       = c->frame_lists;
    s->stat_draws       = c->frame_draws;
    s->stat_verts       = c->frame_verts;
    s->stat_rtts        = c->frame_rtts;
    s->stat_xstart      = c->frame_xstarts;
    s->stat_tex_uploads = c->frame_tex_uploads;
    s->stat_vfb_count   = vfb_cnt;
    s->stat_parse_us    = (uint32_t)c->frame_parse_us;
    s->stat_gxm_us      = (uint32_t)c->frame_gxm_us;
    s->stat_bbox       += c->frame_bbox_calls;

    if (s->mode == GXM_GE_MODE_TRACE && c->trace_logged_frames < 120U && c->frame_lists > 0U) {
        if (c->trace_fd < 0) {
            c->trace_fd = sceIoOpen(GXM_GE_TRACE_PATH,
                                    SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        }
        if (c->trace_fd >= 0) {
            char line[192];
            int n = snprintf(line, sizeof(line),
                             "F%05u lists=%u draws=%u verts=%u rtts=%u xstart=%u parse_us=%u disp=0x%08X %ux%u\n",
                             c->frame_no, c->frame_lists, c->frame_draws, c->frame_verts,
                             c->frame_rtts, c->frame_xstarts, (uint32_t)c->frame_parse_us,
                             s->disp_topaddr, s->disp_width, s->disp_height);
            if (n > 0)
                sceIoWrite(c->trace_fd, line, (SceSize)n);
            c->trace_logged_frames++;
        }
    }

    if (c->telem && c->telem->capturing_f2 && c->frame_batches > 0U) {
        c->telem->capturing_f2 = 0;
        c->telem->f2_done      = 1;
        geTelemFlushFile(c);
    }

    c->vram_bounced_this_frame = 0U;
    c->last_flush_op           = 0U;
    c->prev_frame_lists        = c->frame_lists;
    c->frame_lists             = 0;
    c->frame_draws             = 0;
    c->frame_batches           = 0;
    c->frame_native_batches    = 0;
    c->frame_at_batches        = 0;
    c->frame_vram_bounces      = 0;
    c->frame_dropped_prims     = 0;
    c->frame_vbuf_fails        = 0;
    c->frame_fbuf_fails        = 0;
    c->frame_split2p           = 0;
    c->frame_bbox_calls        = 0;
    c->frame_bbox_culled       = 0;
    c->scene_splits            = 0;
    c->frame_scenes            = 0;
    c->frame_clears_skipped    = 0;
    c->frame_zc_present        = 0;
    c->frame_verts             = 0;
    c->frame_cmds              = 0;
    c->frame_refills           = 0;
    c->frame_rtts              = 0;
    c->frame_xstarts           = 0;
    c->frame_tex_uploads       = 0;
    c->frame_ov_commits        = 0;
    c->frame_ov_bytes          = 0;
    c->frame_parse_us          = 0;
    c->frame_gxm_us            = 0;
    c->frame_gxm_wait_us       = 0;
    c->frame_first_enq_us      = 0;
    c->frame_last_fin_us       = 0;
    c->prof_vtx_us             = 0;
    c->prof_tex_us             = 0;
    c->prof_draw_us            = 0;
    c->prof_scene_us           = 0;
    c->prof_bounce_us          = 0;
    c->prof_cb_us              = 0;
    c->prof_cache_us           = 0;
    c->prof_stall_us           = 0;
    c->prof_flush_us           = 0;
    c->prof_clut_us            = 0;
    c->prof_bbox_us            = 0;
    for (uint32_t wi = 0; wi < GE_VJOB_WORKERS; ++wi)
        c->vjob_w[wi].busy_us  = 0U;
    c->prof_vjob_wait_us       = 0;
    c->prof_vjob_wait_c3_us    = 0;
    c->sub_busy_us             = 0U;
    c->sub_wait_us             = 0U;
    /* F2: full histograms + per-draw; F3: zero-distortion coarse breakdown on fast path; F4: unprofiled */
    c->profile_this_frame      = (s_native_log_frames == 2U || s_native_log_frames == 3U) ? 1 : 0;
    if (c->telem && !c->telem->f2_done && s_native_log_frames >= 2U)
        c->telem->capturing_f2 = 1;
}

/* ---- Core 1 Worker Thread ---- */

/* ---- Strict PSP GE Display-List FIFO Queue ---- */

static void list_queue_push(GxmGeCtx *c, uint32_t slot_idx, int at_head)
{
    if (c->list_queue_len >= GXM_GE_MAX_LISTS)
        return;
    /* Avoid duplicate entry */
    for (uint32_t i = 0; i < c->list_queue_len; ++i) {
        if (c->list_queue[i] == slot_idx)
            return;
    }
    if (at_head && c->list_queue_len > 0U) {
        /* Insert immediately behind currently executing head if already started, else at 0 */
        uint32_t pos = c->slot_started[c->list_queue[0]] ? 1U : 0U;
        for (uint32_t i = c->list_queue_len; i > pos; --i)
            c->list_queue[i] = c->list_queue[i - 1U];
        c->list_queue[pos] = slot_idx;
        c->list_queue_len++;
    } else {
        c->list_queue[c->list_queue_len++] = slot_idx;
    }
}

static void list_queue_remove(GxmGeCtx *c, uint32_t slot_idx)
{
    for (uint32_t i = 0; i < c->list_queue_len; ++i) {
        if (c->list_queue[i] == slot_idx) {
            for (uint32_t j = i; j + 1U < c->list_queue_len; ++j)
                c->list_queue[j] = c->list_queue[j + 1U];
            c->list_queue_len--;
            return;
        }
    }
}

static void drain_ready_lists(GxmGeCtx *c, int trace_only)
{
    GxmGeShared *s = c->shm;
    while (c->list_queue_len > 0U && c->running) {
        uint32_t idx = c->list_queue[0];
        GxmGeListSlot *slot = &s->slots[idx];
        if (!slot->in_use) {
            list_queue_remove(c, idx);
            continue;
        }
        uint32_t pc    = slot->list_addr & GE_ADDR_MASK_WORD;
        uint32_t stall = slot->stall_addr & GE_ADDR_MASK_WORD;
        if (stall != 0U && pc == stall)
            break;

        uint64_t t0 = sceKernelGetProcessTimeWide();
        geParserExecuteSlot(c, idx, trace_only);
        c->frame_parse_us += (sceKernelGetProcessTimeWide() - t0);

        if (!slot->in_use)
            list_queue_remove(c, idx);
        else
            break;
    }
}

static void ge_do_present_frame(GxmGeCtx *c, uint32_t disp_top, uint32_t disp_stride,
                                uint32_t disp_fmt, int trace_only, const char *src_tag)
{
    GxmGeShared *s  = c->shm;
    uint64_t     t0 = sceKernelGetProcessTimeWide();

    if (!trace_only) {
        /* Re-enforce GPU clock if ScePspemu/resume ever dropped it back to 41 MHz */
        if ((c->frame_no & 127U) == 0U && scePowerGetGpuClockFrequency() < 111)
            ge_set_native_clocks(c, 1);

        geParserSyncShadowToShm(c);
        geVfbPresentDisplay(c, disp_top, disp_stride, disp_fmt,
                            s->disp_width, s->disp_height);
        geVjobResetFrame(c);
    }

    uint64_t t1       = sceKernelGetProcessTimeWide();
    uint64_t gxm_dt   = t1 - t0;
    uint64_t prev_p   = c->last_present_us;
    uint32_t dt_us    = prev_p ? (uint32_t)(t1 - prev_p) : 0U;
    uint32_t fb2e_us  = (prev_p && c->frame_first_enq_us >= prev_p)
                      ? (uint32_t)(c->frame_first_enq_us - prev_p) : 0U;
    uint32_t e2f_us   = (c->frame_first_enq_us && c->frame_last_fin_us >= c->frame_first_enq_us)
                      ? (uint32_t)(c->frame_last_fin_us - c->frame_first_enq_us) : 0U;
    uint32_t f2fb_us  = (c->frame_last_fin_us && t0 >= c->frame_last_fin_us)
                      ? (uint32_t)(t0 - c->frame_last_fin_us) : 0U;
    c->last_present_us = t1;
    c->frame_gxm_us   += gxm_dt;

    if (!trace_only && s_native_log_frames < GE_TELEM_MAX_FRAMES) {
        if (c->telem) {
            GeTelemFrame *tf = &c->telem->frames[s_native_log_frames];
            snprintf(tf->tag, sizeof(tf->tag), "%s", src_tag);
            tf->disp_top      = disp_top;
            tf->lists         = c->frame_lists;
            tf->draws         = c->frame_draws;
            tf->batches       = c->frame_batches;
            tf->verts         = c->frame_verts;
            tf->splits        = c->scene_splits;
            tf->rtts          = c->frame_rtts;
            tf->xstarts       = c->frame_xstarts;
            tf->tex_uploads   = c->frame_tex_uploads;
            tf->vram_bounces  = c->frame_vram_bounces;
            tf->dropped_prims = c->frame_dropped_prims;
            tf->split2p       = c->frame_split2p;
            tf->bbox_calls    = c->frame_bbox_calls;
            tf->bbox_culled   = c->frame_bbox_culled;
            tf->parse_us      = (uint32_t)c->frame_parse_us;
            tf->vtx_us        = (uint32_t)c->prof_vtx_us;
            tf->tex_us        = (uint32_t)c->prof_tex_us;
            tf->draw_us       = (uint32_t)c->prof_draw_us;
            tf->scene_us      = (uint32_t)c->prof_scene_us;
            tf->bounce_us     = (uint32_t)c->prof_bounce_us;
            tf->cb_us         = (uint32_t)c->prof_cb_us;
            tf->cache_us      = (uint32_t)c->prof_cache_us;
            tf->stall_us      = (uint32_t)c->prof_stall_us;
            tf->flush_us      = (uint32_t)c->prof_flush_us;
            for (uint32_t wi = 0; wi < GE_VJOB_WORKERS; ++wi)
                tf->vjob_busy_us[wi] = c->vjob_w[wi].busy_us;
            tf->vjob_wait_us  = (uint32_t)c->prof_vjob_wait_us;
            tf->refills       = c->frame_refills;
            tf->clut_us       = (uint32_t)c->prof_clut_us;
            tf->bbox_us       = (uint32_t)c->prof_bbox_us;
            tf->cmds          = c->frame_cmds;
            tf->gxm_us        = (uint32_t)gxm_dt;
            tf->gxm_wait_us   = (uint32_t)c->frame_gxm_wait_us;
            tf->fb2e_us       = fb2e_us;
            tf->e2f_us        = e2f_us;
            tf->f2fb_us       = f2fb_us;
            tf->dt_us         = dt_us;
            tf->valid         = c->present_valid;
            c->telem->frames_logged = s_native_log_frames + 1U;
        }
        if (c->frame_vbuf_fails > 0U || c->frame_fbuf_fails > 0U) {
            geTelemRecordAnom(c, "F%u UBUF_FAIL v=%u f=%u",
                              (unsigned)s_native_log_frames,
                              (unsigned)c->frame_vbuf_fails, (unsigned)c->frame_fbuf_fails);
        }
        ge_boot_log("[gxm_ge] NATIVE(%s) F%u disp=0x%08X L=%u C=%u(rf=%u) D=%u B=%u(sc=%u sp=%u cs=%u zc=%u 2p=%u nfp=%u atfp=%u vrb=%u drp=%u) V=%u txu=%u dt=%uus ph=%u/%u/%u parse=%uus(vtx=%u tex=%u drw=%u scn=%u fls=%u stl=%u bnc=%u cb=%u cfl=%u cl=%u bb=%u vj=%u/%u/%u vjw=%u/%u sub=%u/%u) gxm=%u(w=%u)us ov=%u/%uB\n",
                    src_tag, (unsigned)s_native_log_frames, (unsigned)disp_top,
                    (unsigned)c->frame_lists, (unsigned)c->frame_cmds, (unsigned)c->frame_refills,
                    (unsigned)c->frame_draws, (unsigned)c->frame_batches,
                    (unsigned)c->frame_scenes, (unsigned)c->scene_splits,
                    (unsigned)c->frame_clears_skipped, (unsigned)c->frame_zc_present,
                    (unsigned)c->frame_split2p, (unsigned)c->frame_native_batches,
                    (unsigned)c->frame_at_batches, (unsigned)c->frame_vram_bounces,
                    (unsigned)c->frame_dropped_prims,
                    (unsigned)c->frame_verts,
                    (unsigned)c->frame_tex_uploads, (unsigned)dt_us,
                    (unsigned)fb2e_us, (unsigned)e2f_us, (unsigned)f2fb_us,
                    (unsigned)c->frame_parse_us,
                    (unsigned)c->prof_vtx_us, (unsigned)c->prof_tex_us,
                    (unsigned)c->prof_draw_us, (unsigned)c->prof_scene_us, (unsigned)c->prof_flush_us,
                    (unsigned)c->prof_stall_us, (unsigned)c->prof_bounce_us,
                    (unsigned)c->prof_cb_us, (unsigned)c->prof_cache_us,
                    (unsigned)c->prof_clut_us, (unsigned)c->prof_bbox_us,
                    (unsigned)c->vjob_w[0].busy_us, (unsigned)c->vjob_w[1].busy_us,
                    (unsigned)c->vjob_w[2].busy_us,
                    (unsigned)c->prof_vjob_wait_us, (unsigned)c->prof_vjob_wait_c3_us,
                    (unsigned)c->sub_busy_us, (unsigned)c->sub_wait_us,
                    (unsigned)gxm_dt, (unsigned)c->frame_gxm_wait_us,
                    (unsigned)c->frame_ov_commits, (unsigned)c->frame_ov_bytes);
        s_native_log_frames++;
        if (s_native_log_frames == GE_TELEM_MAX_FRAMES && c->telem)
            geTelemFlushFile(c);
    } else if (!trace_only && c->frame_no >= 60U && c->frame_no < 65U) {
        /* Log 5 true steady-state unprofiled frames (after SD flush & static eDRAM promotion!) */
        ge_boot_log("[gxm_ge] STEADY(%s) F%u disp=0x%08X L=%u C=%u D=%u B=%u(sc=%u sp=%u cs=%u zc=%u vrb=%u rtt=%u) V=%u txu=%u dt=%uus ph=%u/%u/%u parse=%uus gxm=%u(w=%u)us nfp=%u ov=%u/%uB\n",
                    src_tag, (unsigned)c->frame_no, (unsigned)disp_top,
                    (unsigned)c->frame_lists, (unsigned)c->frame_cmds,
                    (unsigned)c->frame_draws, (unsigned)c->frame_batches,
                    (unsigned)c->frame_scenes, (unsigned)c->scene_splits,
                    (unsigned)c->frame_clears_skipped, (unsigned)c->frame_zc_present,
                    (unsigned)c->frame_vram_bounces, (unsigned)c->frame_rtts,
                    (unsigned)c->frame_verts, (unsigned)c->frame_tex_uploads,
                    (unsigned)dt_us, (unsigned)fb2e_us, (unsigned)e2f_us, (unsigned)f2fb_us,
                    (unsigned)c->frame_parse_us, (unsigned)gxm_dt, (unsigned)c->frame_gxm_wait_us,
                    (unsigned)c->frame_native_batches,
                    (unsigned)c->frame_ov_commits, (unsigned)c->frame_ov_bytes);
    } else if (!trace_only && c->frame_no >= 65U) {
        static uint32_t s_slow_logs = 0U;
        if (dt_us > 50000U && s_slow_logs < 8U) {
            s_slow_logs++;
            ge_boot_log("[gxm_ge] SLOW(%s) F%u disp=0x%08X L=%u C=%u D=%u B=%u(sc=%u sp=%u cs=%u zc=%u vrb=%u rtt=%u xs=%u) V=%u txu=%u dt=%uus ph=%u/%u/%u parse=%uus gxm=%u(w=%u)us nfp=%u ov=%u/%uB\n",
                        src_tag, (unsigned)c->frame_no, (unsigned)disp_top,
                        (unsigned)c->frame_lists, (unsigned)c->frame_cmds,
                        (unsigned)c->frame_draws, (unsigned)c->frame_batches,
                        (unsigned)c->frame_scenes, (unsigned)c->scene_splits,
                        (unsigned)c->frame_clears_skipped, (unsigned)c->frame_zc_present,
                        (unsigned)c->frame_vram_bounces,
                        (unsigned)c->frame_rtts, (unsigned)c->frame_xstarts,
                        (unsigned)c->frame_verts, (unsigned)c->frame_tex_uploads,
                        (unsigned)dt_us, (unsigned)fb2e_us, (unsigned)e2f_us, (unsigned)f2fb_us,
                        (unsigned)c->frame_parse_us, (unsigned)gxm_dt, (unsigned)c->frame_gxm_wait_us,
                        (unsigned)c->frame_native_batches,
                        (unsigned)c->frame_ov_commits, (unsigned)c->frame_ov_bytes);
        } else if ((c->frame_no % 120U) == 0U && c->frame_no <= 600U) {
            ge_boot_log("[gxm_ge] BEAT(%s) F%u disp=0x%08X D=%u B=%u(sc=%u sp=%u cs=%u zc=%u vrb=%u rtt=%u) V=%u txu=%u dt=%uus ph=%u/%u/%u parse=%uus gxm=%u(w=%u)us nfp=%u ov=%u/%uB\n",
                        src_tag, (unsigned)c->frame_no, (unsigned)disp_top,
                        (unsigned)c->frame_draws, (unsigned)c->frame_batches,
                        (unsigned)c->frame_scenes, (unsigned)c->scene_splits,
                        (unsigned)c->frame_clears_skipped, (unsigned)c->frame_zc_present,
                        (unsigned)c->frame_vram_bounces, (unsigned)c->frame_rtts,
                        (unsigned)c->frame_verts, (unsigned)c->frame_tex_uploads,
                        (unsigned)dt_us, (unsigned)fb2e_us, (unsigned)e2f_us, (unsigned)f2fb_us,
                        (unsigned)c->frame_parse_us, (unsigned)gxm_dt, (unsigned)c->frame_gxm_wait_us,
                        (unsigned)c->frame_native_batches,
                        (unsigned)c->frame_ov_commits, (unsigned)c->frame_ov_bytes);
        }
    }

    c->frame_no++;
    publish_frame_stats(c);
}

static void process_ring_cmd(GxmGeCtx *c, const GxmGeRingCmd *cmd, int trace_only)
{
    static uint32_t s_log_cmds = 0;
    GxmGeShared *s = c->shm;

    if (s_log_cmds < 8U) {
        ge_boot_log("[gxm_ge] cmd#%u op=%u a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X trace=%d\n",
                    (unsigned)s_log_cmds, (unsigned)cmd->op,
                    (unsigned)cmd->arg0, (unsigned)cmd->arg1,
                    (unsigned)cmd->arg2, (unsigned)cmd->arg3, trace_only);
        s_log_cmds++;
    }

    switch (cmd->op) {
    case GXM_GE_OP_ENQUEUE: {
        uint32_t idx   = cmd->arg0 & 0xFFFFU;
        uint32_t flags = cmd->arg5;
        if (c->frame_first_enq_us == 0ULL)
            c->frame_first_enq_us = sceKernelGetProcessTimeWide();
        /*
         * Invalidate dynamic eDRAM pages (DLs/verts/idxs written directly by Allegrex CPU)
         * and scratchpad, while keeping static eDRAM textures AND locally GE-XSTART-authored
         * shadow pages intact!
         */
        uint32_t inv_mask = c->vram_dynamic_pages & ~c->vram_xstart_pages;
        if (inv_mask != 0U) {
            if (c->sub_active && c->sub_read != c->sub_write &&
                (c->vram_page_valid & inv_mask) != 0U)
                geSubmitDrain(c);
            c->vram_page_valid &= ~inv_mask;
        }
        c->spad_valid = 0;
        if (idx < GXM_GE_MAX_LISTS) {
            c->slot_started[idx] = 0;
            list_queue_push(c, idx, (flags & GXM_GE_ENQ_FLAG_HEAD) != 0U);
        }
        break;
    }

    case GXM_GE_OP_DEQUEUE: {
        uint32_t idx = cmd->arg0 & 0xFFFFU;
        if (idx < GXM_GE_MAX_LISTS) {
            list_queue_remove(c, idx);
            c->slot_started[idx] = 0;
            s->slots[idx].state  = GXM_GE_LIST_CANCEL_DONE;
            s->slots[idx].in_use = 0;
        }
        break;
    }

    case GXM_GE_OP_BREAK:
        if (cmd->arg0 != 0U) {
            c->list_queue_len = 0;
            for (uint32_t i = 0; i < GXM_GE_MAX_LISTS; ++i) {
                c->slot_started[i] = 0;
                if (s->slots[i].in_use) {
                    s->slots[i].state  = GXM_GE_LIST_CANCEL_DONE;
                    s->slots[i].in_use = 0;
                }
            }
        }
        if (!trace_only)
            geVfbEndScene(c);
        break;

    case GXM_GE_OP_CONTINUE:
        break;

    case GXM_GE_OP_SAVE_CTX:
        drain_ready_lists(c, trace_only);
        if (!trace_only && cmd->arg0 != 0U)
            geParserSaveContext(c, cmd->arg0);
        geParserSyncShadowToShm(c);
        break;

    case GXM_GE_OP_RESTORE_CTX:
        drain_ready_lists(c, trace_only);
        geParserRestoreContext(c, cmd->arg0);
        break;

    case GXM_GE_OP_DISPLAY_SET_FB:
        drain_ready_lists(c, trace_only);
        c->last_disp_set_us = sceKernelGetProcessTimeWide();
        geDebugPoll(c);
        if (geVfbIsRepeatedFlip(c, cmd->arg0))
            break;
        ge_do_present_frame(c, cmd->arg0, cmd->arg1, cmd->arg2, trace_only, "FB");
        break;

    case GXM_GE_OP_VBLANK:
        break;

    case GXM_GE_OP_DISPLAY_SET_MODE:
        break;

    case GXM_GE_OP_DMAC_TO_VRAM: {
        drain_ready_lists(c, trace_only);
        uint32_t off = cmd->arg0 & PSP_VRAM_MASK;
        uint32_t end = off + cmd->arg2;
        if (end > PSP_VRAM_SIZE) end = PSP_VRAM_SIZE;
        uint32_t pmask = 0U;
        if (cmd->arg2 > 0U) {
            for (uint32_t p = off >> 16; p <= ((end - 1U) >> 16); ++p)
                pmask |= (1U << p);
        }
        geVramBounceInvalidatePages(c, pmask);
        geInvalidateCachedPspRam(c);
        if (++c->mem_epoch == 0U)
            c->mem_epoch = 1U;
        if (!trace_only)
            geVfbHandleDmacToVram(c, cmd->arg0, cmd->arg1, cmd->arg2);
        break;
    }

    case GXM_GE_OP_DMAC_FROM_VRAM:
        drain_ready_lists(c, trace_only);
        geInvalidateCachedPspRam(c);
        if (!trace_only)
            geVfbHandleDmacFromVram(c, cmd->arg0, cmd->arg1, cmd->arg2);
        break;

    case GXM_GE_OP_EDRAM_TRANS:
        break;

    case GXM_GE_OP_SEED_STATE: {
        geParserSeedFromShm(c);
        uint32_t sf = s->seed_flags;
        if (c->telem) {
            snprintf(c->telem->seed_line, sizeof(c->telem->seed_line),
                     "flags=0x%X(cmd=%u mtx=%u sctx=%u) fbp=%06X zbp=%06X zf=%u tf=%05X cl=%06X ate=%u abe=%u ala=%u ama=%u xs=%.1f ys=%.1f zs=%.1f zp=%.1f",
                     (unsigned)sf, (unsigned)(sf & 1U), (unsigned)((sf >> 1) & 1U),
                     (unsigned)((sf >> 2) & 1U),
                     (unsigned)(c->ge.regs[GE_CMD_FBP] & 0x00FFFFFFU),
                     (unsigned)(c->ge.regs[GE_CMD_ZBP] & 0x00FFFFFFU),
                     (unsigned)(c->ge.regs[GE_CMD_ZTEST] & 7U),
                     (unsigned)(c->ge.regs[GE_CMD_TFUNC] & 0x1FFFFU),
                     (unsigned)(c->ge.regs[GE_CMD_CLUT] & 0x00FFFFFFU),
                     (unsigned)(c->ge.regs[GE_CMD_ATE] & 1U),
                     (unsigned)(c->ge.regs[GE_CMD_ABE] & 1U),
                     (unsigned)(c->ge.regs[GE_CMD_ALA] & 0xFFU),
                     (unsigned)(c->ge.regs[GE_CMD_AMA] & 0xFFU),
                     (double)ge_f24(c->ge.regs[GE_CMD_XSCALE]),
                     (double)ge_f24(c->ge.regs[GE_CMD_YSCALE]),
                     (double)ge_f24(c->ge.regs[GE_CMD_ZSCALE]),
                     (double)ge_f24(c->ge.regs[GE_CMD_ZPOS]));
        }
        ge_boot_log("[gxm_ge] SEED flags=0x%X FBP=0x%06X ZBP=0x%06X ZTEST=%u TFUNC=0x%05X CLUT=0x%06X ATE=%u ABE=%u XS=%.1f YS=%.1f\n",
                    (unsigned)sf,
                    (unsigned)(c->ge.regs[GE_CMD_FBP] & 0x00FFFFFFU),
                    (unsigned)(c->ge.regs[GE_CMD_ZBP] & 0x00FFFFFFU),
                    (unsigned)(c->ge.regs[GE_CMD_ZTEST] & 7U),
                    (unsigned)(c->ge.regs[GE_CMD_TFUNC] & 0x1FFFFU),
                    (unsigned)(c->ge.regs[GE_CMD_CLUT] & 0x00FFFFFFU),
                    (unsigned)(c->ge.regs[GE_CMD_ATE] & 1U),
                    (unsigned)(c->ge.regs[GE_CMD_ABE] & 1U),
                    (double)ge_f24(c->ge.regs[GE_CMD_XSCALE]),
                    (double)ge_f24(c->ge.regs[GE_CMD_YSCALE]));
        break;
    }

    default:
        break;
    }

    /* Acknowledge sync barriers (BREAK, RESTORE_CTX, DMAC_FROM_VRAM) */
    if (cmd->seq != 0U && s->sync_ack_seq != cmd->seq) {
        s->sync_ack_seq = cmd->seq;
        __sync_synchronize();
    }
}

int geInitGpuLazy(GxmGeCtx *c)
{
    if (c->gpu_ready)
        return 0;
    if (c->gpu_failed)
        return -1;

    SceKernelFreeMemorySizeInfo fmi;
    sceClibMemset(&fmi, 0, sizeof(fmi));
    fmi.size = sizeof(fmi);
    sceKernelGetFreeMemorySize(&fmi);
    ge_boot_log("[gxm_ge] lazy GPU init: free user=%uK cdram=%uK phycont=%uK\n",
                (unsigned)((fmi.size_user - fmi.size_phycont) >> 10),
                (unsigned)(fmi.size_cdram >> 10),
                (unsigned)(fmi.size_phycont >> 10));

    /* Zero-copy GPU map over all 64 MiB of PSP CDRAM */
    map_psp_cdram_for_sgx();

    /* Create dedicated immediate SceGxmContext (independent from vita2d) */
    uint32_t fusse_off = 0;
    void *vdm   = geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, GE_VDM_RING_SIZE, 4,
                             SCE_GXM_MEMORY_ATTRIB_READ, &c->vdm_uid);
    void *vrng  = geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, GE_VTX_RING_GXM_SIZE, 4,
                             SCE_GXM_MEMORY_ATTRIB_READ, &c->vtx_ring_gxm_uid);
    void *frng  = geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, GE_FRAG_RING_GXM_SIZE, 4,
                             SCE_GXM_MEMORY_ATTRIB_READ, &c->frag_ring_gxm_uid);
    void *fusse = geFragmentUsseAlloc(GE_FRAG_USSE_SIZE, &c->frag_usse_uid, &fusse_off);
    c->ctx_host_mem = malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);

    if (!vdm || !vrng || !frng || !fusse || !c->ctx_host_mem) {
        ge_boot_log("[gxm_ge] FAIL ring alloc: vdm=%p vrng=%p frng=%p fusse=%p host=%p\n",
                    vdm, vrng, frng, fusse, c->ctx_host_mem);
        c->gpu_failed = 1;
        return -1;
    }

    SceGxmContextParams cp;
    sceClibMemset(&cp, 0, sizeof(cp));
    cp.hostMem                      = c->ctx_host_mem;
    cp.hostMemSize                  = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    cp.vdmRingBufferMem             = vdm;
    cp.vdmRingBufferMemSize         = GE_VDM_RING_SIZE;
    cp.vertexRingBufferMem          = vrng;
    cp.vertexRingBufferMemSize      = GE_VTX_RING_GXM_SIZE;
    cp.fragmentRingBufferMem        = frng;
    cp.fragmentRingBufferMemSize    = GE_FRAG_RING_GXM_SIZE;
    cp.fragmentUsseRingBufferMem    = fusse;
    cp.fragmentUsseRingBufferMemSize = GE_FRAG_USSE_SIZE;
    cp.fragmentUsseRingBufferOffset = fusse_off;

    int rc = sceGxmCreateContext(&cp, &c->gxm);
    if (rc < 0) {
        ge_boot_log("[gxm_ge] FAIL sceGxmCreateContext: 0x%08X\n", (unsigned)rc);
        c->gpu_failed = 1;
        return rc;
    }

    for (uint32_t i = 0; i < GE_RING_BUFS; ++i) {
        c->vtx_pool_buf[i] = (uint8_t *)geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                                   GE_VTX_RING_SIZE, 64,
                                                   SCE_GXM_MEMORY_ATTRIB_READ, &c->vtx_pool_uid[i]);
        c->idx_pool_buf[i] = (uint8_t *)geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                                   GE_IDX_RING_SIZE, 64,
                                                   SCE_GXM_MEMORY_ATTRIB_READ, &c->idx_pool_uid[i]);
        c->ring_notif_ptr[i] = NULL;
        c->ring_notif_val[i] = 0U;
        if (!c->vtx_pool_buf[i] || !c->idx_pool_buf[i]) {
            ge_boot_log("[gxm_ge] FAIL geom ring %u: vtx=%p idx=%p\n",
                        (unsigned)i, c->vtx_pool_buf[i], c->idx_pool_buf[i]);
            c->gpu_failed = 1;
            return -1;
        }
    }
    c->ring_idx = 0U;
    c->vtx_pool = c->vtx_pool_buf[0];
    c->idx_pool = c->idx_pool_buf[0];

    c->id_idx_buf = (uint16_t *)geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                           65536U * sizeof(uint16_t), 64,
                                           SCE_GXM_MEMORY_ATTRIB_READ, &c->id_idx_uid);
    if (!c->id_idx_buf) {
        ge_boot_log("[gxm_ge] FAIL id_idx alloc\n");
        c->gpu_failed = 1;
        return -1;
    }
    for (uint32_t i = 0; i < 65536U; ++i)
        c->id_idx_buf[i] = (uint16_t)i;

    /*
     * Allocate L1/L2-cached work block via SCE_KERNEL_MEMBLOCK_TYPE_USER_RW:
     *   +0x000000 (2048 KiB): vram_shadow (2 MiB cached PSP eDRAM mirror)
     *   +0x200000 ( 160 KiB): batch_l1_verts (4096 x 36 B)
     *   +0x228000 (  32 KiB): batch_l1_idx (12288 x 2 B)
     *   +0x230000 (  64 KiB): vtx_pf_mem (16 x 4 KiB direct-mapped Main RAM vertex cache)
     *   +0x240000 ( 128 KiB): dl_cache_mem (64 x 2 KiB direct-mapped Main RAM DL cache)
     * Total: 2432 KiB (0x260000) in full L1+L2 cached LPDDR (zero DCCIMVAC cfl tax!).
     */
    if (!c->work_mem_base) {
        uint32_t work_sz = PSP_VRAM_SIZE + 384U * 1024U + GE_XSTART_SLAB_SIZE;
        SceUID   wuid    = sceKernelAllocMemBlock("GxmGeWork",
                                                  SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                                  work_sz, NULL);
        if (wuid >= 0) {
            void *wbase = NULL;
            if (sceKernelGetMemBlockBase(wuid, &wbase) == 0 && wbase != NULL) {
                c->work_mem_uid   = wuid;
                c->work_mem_base  = (uint8_t *)wbase;
                c->vram_shadow    = c->work_mem_base;
                c->batch_l1_verts = (GeVertex *)(c->work_mem_base + PSP_VRAM_SIZE);
                c->batch_l1_idx   = (uint16_t *)(c->work_mem_base + PSP_VRAM_SIZE + 160U * 1024U);
                c->vtx_pf_mem     = c->work_mem_base + PSP_VRAM_SIZE + 192U * 1024U;
                c->dl_cache_mem   = (uint32_t *)(c->work_mem_base + PSP_VRAM_SIZE + 256U * 1024U);
                c->xstart_slab    = c->work_mem_base + PSP_VRAM_SIZE + 384U * 1024U;
            } else {
                sceKernelFreeMemBlock(wuid);
            }
        }
    }
    c->vram_shadow_valid = 0U;
    c->xstart_slab_head  = 0U;
    c->bind_ext_x        = GE_EXTENT_ALL;
    c->bind_ext_y        = GE_EXTENT_ALL;
    c->scene_ext_x       = GE_EXTENT_ALL;
    c->scene_ext_y       = GE_EXTENT_ALL;
    c->xstart_ov_cnt     = 0U;
    c->xstart_ov_pages   = 0U;
    c->xov_fast_off      = 0U;
    c->xov_fast_end      = 0U;
    c->xov_fast_ptr      = NULL;
    sceClibMemset(c->vtx_pf_epoch, 0, sizeof(c->vtx_pf_epoch));
    sceClibMemset(c->dl_line_epoch, 0, sizeof(c->dl_line_epoch));

    /*
     * Find the 64 MiB L1WBWA mirror of PSP Main RAM (e.g. at 0x61000000).
     * With kuCleanInvalidateLocalL1Dcache() (15 us local Core 1 DCCISW sweep),
     * we get zero-overfetch hardware-prefetched L1WBWA reads for all DLs & vertices
     * at ~600x lower flush cost than sceCompatCache(3)!
     */
    const int mode_wb_inv = (int)(SCE_COMPAT_CACHE_INVALIDATE | SCE_COMPAT_CACHE_WRITEBACK);
    c->ram_cached_ok   = 0;
    c->ram_cached_base = 0U;
    c->ram_vaddr_bias  = 0U;
    for (uint32_t cand = 0x60000000U; cand <= 0x7C000000U; cand += 0x01000000U) {
        if (cand == VITA_PSP_RAM_UNCACHED)
            continue;
        if (sceCompatCache(mode_wb_inv, (void *)(uintptr_t)cand, 64U) == 0 &&
            sceCompatCache(mode_wb_inv, (void *)(uintptr_t)(cand + 0x03FFFFC0U), 64U) == 0) {
            static const uint32_t probe_offs[5] = {
                0x00000000U, 0x00800000U, 0x02000000U, 0x03000000U, 0x03E00000U
            };
            int match = 1;
            for (uint32_t k = 0; k < 5U; ++k) {
                uint32_t off = probe_offs[k];
                kuCleanInvalidateLocalL1Dcache();
                uint32_t uc = *(const volatile uint32_t *)(uintptr_t)(VITA_PSP_RAM_UNCACHED + off);
                uint32_t cc = *(const volatile uint32_t *)(uintptr_t)(cand + off);
                if (uc != cc) {
                    match = 0;
                    break;
                }
            }
            kuCleanInvalidateLocalL1Dcache();
            if (match) {
                c->ram_cached_base = cand;
                c->ram_vaddr_bias  = cand - PSP_RAM_BASE;
                c->ram_cached_ok   = 1;
            }
            break;
        }
    }
    c->ram_cache_any_dirty = 0;
    sceClibMemset(c->ram_cache_dirty, 0, sizeof(c->ram_cache_dirty));
    ge_boot_log("[gxm_ge] cached work: vram_shadow=%p batch_v=%p ram_cached=%d(base=0x%08X, dccisw=1)\n",
                c->vram_shadow, c->batch_l1_verts, c->ram_cached_ok, (unsigned)c->ram_cached_base);

    rc = geShaderMgrInit(c);
    if (rc < 0) {
        ge_boot_log("[gxm_ge] FAIL geShaderMgrInit: 0x%08X\n", (unsigned)rc);
        c->gpu_failed = 1;
        return rc;
    }

    rc = geVfbInit(c);
    if (rc < 0) {
        ge_boot_log("[gxm_ge] FAIL geVfbInit: 0x%08X\n", (unsigned)rc);
        c->gpu_failed = 1;
        return rc;
    }

    rc = geTexCacheInit(c);
    if (rc < 0) {
        ge_boot_log("[gxm_ge] FAIL geTexCacheInit: 0x%08X\n", (unsigned)rc);
        c->gpu_failed = 1;
        return rc;
    }

    /*
     * Start 4-core pipelined workers (Core 2 parser stays jitter-free!):
     *   - Probe Core 3 (0x80000, CapUnlocker) @ pri=0x66 for Async GXM Submit Thread!
     *     When Core 3 succeeds:
     *       Core 2 @ 0x64 = DL Parser + Direct NEON Bones + Job Dispatch
     *       Core 3 @ 0x66 = Async GXM Submit (drw + scn + tex + vjw offloaded off Core 2!)
     *       Core 0 @ 0xA4 + Core 1 @ 0x44 = 2 Lockless NEON Vertex Decode Workers
     *   - Stock 3-core fallback: inline GXM submit + 2 Vertex Workers (Core 1 + Core 0).
     */
    if (c->vjob_num_workers == 0U && c->vjob_mem_uid < 0) {
        uint32_t one_ring_sz = GE_VJOB_RING_CAP * (uint32_t)sizeof(GeVjob);
        uint32_t rings_sz    = GE_VJOB_WORKERS * one_ring_sz;
        uint32_t bones_sz    = GE_VJOB_MAX_BONES * 12U * (uint32_t)sizeof(float) + 64U;
        uint32_t tot_sz      = ge_align_up(rings_sz + bones_sz, 4U * 1024U);
        SceUID   vj_uid      = sceKernelAllocMemBlock("GxmGeVjob",
                                                      SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                                      tot_sz, NULL);
        if (vj_uid >= 0) {
            void *vj_base = NULL;
            if (sceKernelGetMemBlockBase(vj_uid, &vj_base) == 0 && vj_base != NULL) {
                c->vjob_mem_uid         = vj_uid;
                c->vjob_bones           = (float (*)[12])((uint8_t *)vj_base + rings_sz);
                c->vjob_bone_head       = 0U;
                c->vjob_bone_repub_head = 0U;
                c->vjob_cur_w           = 0U;
                c->vjob_cur_ptr         = &c->vjob_w[0];
                c->vjob_active_hint     = 1;
                c->vjob_list_active     = 0;
                c->ge.bone_dirty_mask   = 0xFFU;

                for (uint32_t wi = 0; wi < GE_VJOB_WORKERS; ++wi) {
                    GeVjobWorker *w = &c->vjob_w[wi];
                    w->thid         = -1;
                    w->ring         = (GeVjob *)((uint8_t *)vj_base + wi * one_ring_sz);
                    w->pad_cl0      = 0U;
                    w->local_wr     = 0U;
                    w->cached_rd    = 0U;
                    w->wc_dirty     = 0U;
                    w->core_epoch   = 0U;
                    w->busy_us      = 0U;
                    w->write        = 0U;
                    w->read         = 0U;
                    w->drain_req    = 0U;
                    w->drain_target = 0U;
                    w->drain_ack    = 0U;
                    w->flushed_rd   = 0U;
                }
                __sync_synchronize();

                /* Spawn 2 Vertex Decode Workers on Core 0 @ 0x68 (below AdrenalineDraw!) and Core 1 @ 0x44 */
                static const char *const vtx_names[2] = { "AdrenalineGxmVtx0", "AdrenalineGxmVtx1" };
                static const int         vtx_pris[2]  = { 0x68, 0x44 };
                static const int         vtx_masks[2] = { SCE_KERNEL_CPU_MASK_USER_0, SCE_KERNEL_CPU_MASK_USER_1 };
                uint32_t started = 0U;
                for (uint32_t wi = 0; wi < 2U; ++wi) {
                    SceUID vth = sceKernelCreateThread(vtx_names[wi], geVjobWorkerThread,
                                                       vtx_pris[wi], 0x10000, 0,
                                                       vtx_masks[wi], NULL);
                    if (vth >= 0) {
                        c->vjob_w[wi].thid = vth;
                        uint32_t wid = wi;
                        sceKernelStartThread(vth, sizeof(wid), &wid);
                        started++;
                    } else {
                        ge_boot_log("[gxm_ge] WARN vtx worker %u create failed: 0x%08X\n",
                                    (unsigned)wi, (unsigned)vth);
                        break;
                    }
                }
                c->vjob_num_workers = started;

                /* Probe Core 3 (0x80000, CapUnlocker) for dedicated Async GXM Submit Thread! */
                uint32_t sub_ring_sz = ge_align_up(GE_SUB_RING_CAP * (uint32_t)sizeof(GeSubPkt), 64U);
                uint32_t sub_tot_sz  = ge_align_up(sub_ring_sz + (uint32_t)sizeof(GeState) + 64U, 4U * 1024U);
                SceUID   sub_uid     = sceKernelAllocMemBlock("GxmGeSub",
                                                              SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                                              sub_tot_sz, NULL);
                if (sub_uid >= 0) {
                    void *sub_base = NULL;
                    if (sceKernelGetMemBlockBase(sub_uid, &sub_base) == 0 && sub_base != NULL) {
                        c->sub_mem_uid      = sub_uid;
                        c->sub_ring         = (GeSubPkt *)sub_base;
                        c->sub_ge           = (GeState *)((uint8_t *)sub_base + sub_ring_sz);
                        c->sub_local_wr     = 0U;
                        c->sub_cached_rd    = 0U;
                        c->sub_last_mtx_gen = 0U;
                        c->sub_sent_valid   = 0;
                        c->sub_core_epoch   = 0U;
                        c->sub_exec_targets = NULL;
                        c->sub_write        = 0U;
                        c->sub_read         = 0U;
                        c->sub_drain_req    = 0U;
                        c->sub_drain_ack    = 0U;
                        geParserResetState(c->sub_ge);
                        __sync_synchronize();

                        SceUID sth = sceKernelCreateThread("AdrenalineGxmSubmit", geSubmitWorkerThread,
                                                           0x66, 0x20000, 0, 0x00080000, NULL);
                        if (sth >= 0) {
                            c->sub_thid    = sth;
                            c->sub_active  = 1;
                            c->ge_on_core3 = 1;
                            sceKernelStartThread(sth, 0, NULL);
                            ge_boot_log("[gxm_ge] Quad-core pipeline started: Core2(DL) + Core3(GXM@0x66, ring=%u) + Core0/Core1(Vtx=%u, ring=%ux%u, bones=%u)\n",
                                        (unsigned)GE_SUB_RING_CAP, (unsigned)started,
                                        (unsigned)started, (unsigned)GE_VJOB_RING_CAP,
                                        (unsigned)GE_VJOB_MAX_BONES);
                        } else {
                            c->sub_active  = 0;
                            c->ge_on_core3 = 0;
                            sceKernelFreeMemBlock(sub_uid);
                            c->sub_mem_uid = -1;
                            c->sub_ring    = NULL;
                            c->sub_ge      = NULL;
                            ge_boot_log("[gxm_ge] Core 3 GXM submit probe returned 0x%08X -> Tri-core fallback (Vtx=%u Core0+Core1)\n",
                                        (unsigned)sth, (unsigned)started);
                        }
                    } else {
                        sceKernelFreeMemBlock(sub_uid);
                    }
                }

                if (started == 0U) {
                    sceKernelFreeMemBlock(vj_uid);
                    c->vjob_mem_uid = -1;
                    c->vjob_bones   = NULL;
                    c->vjob_cur_ptr = NULL;
                    for (uint32_t wi = 0; wi < GE_VJOB_WORKERS; ++wi)
                        c->vjob_w[wi].ring = NULL;
                }
            } else {
                sceKernelFreeMemBlock(vj_uid);
            }
        }
    }

    sceKernelGetFreeMemorySize(&fmi);
    ge_boot_log("[gxm_ge] GPU READY! rem user=%uK cdram=%uK phycont=%uK\n",
                (unsigned)((fmi.size_user - fmi.size_phycont) >> 10),
                (unsigned)(fmi.size_cdram >> 10),
                (unsigned)(fmi.size_phycont >> 10));

    c->gpu_ready = 1;
    return 0;
}

/*
 * Leaving native mode: stay in it until every accepted list has run. Dropping one would
 * also drop its FINISH callback, and a game waiting for that hangs forever (Miku does).
 * Give up after half a second in case the head list waits on a stall that never moves.
 */
static int ge_hold_native(GxmGeCtx *c)
{
    static uint64_t s_deadline_us;

    const GxmGeShared *s       = c->shm;
    uint64_t           now     = sceKernelGetProcessTimeWide();
    int                pending = s->ring_read != s->ring_write || c->list_queue_len != 0U ||
                                 s->cb_read != s->cb_write;

    if (s_deadline_us == 0ULL)
        s_deadline_us = now + 500000ULL;
    if (pending && now < s_deadline_us)
        return 1;
    s_deadline_us = 0ULL;
    return 0;
}

/* Wait for the GPU and start over with empty geometry rings */
static void ge_reset_gpu(GxmGeCtx *c)
{
    if (!c->gpu_ready)
        return;

    geVfbEndScene(c);
    sceGxmFinish(c->gxm);
    for (uint32_t i = 0; i < GE_PRESENT_BUFS; ++i)
        c->present_sub_seq[i] = 0U;
    for (uint32_t i = 0; i < GE_RING_BUFS; ++i) {
        c->ring_notif_ptr[i] = NULL;
        c->ring_notif_val[i] = 0U;
    }
    c->vtx_head      = 0U;
    c->idx_head      = 0U;
    c->st_vuni_valid = 0;
    c->st_funi_valid = 0;
}

/* Forget every list the PSP submitted and give it back all slots */
void geNativeDropLists(GxmGeCtx *c)
{
    GxmGeShared *s = c->shm;

    s->ring_read       = s->ring_write;
    c->list_queue_len  = 0;
    c->saved_ctx_valid = 0;
    sceClibMemset(c->slot_started, 0, sizeof(c->slot_started));
    for (uint32_t i = 0; i < GXM_GE_MAX_LISTS; ++i) {
        s->slots[i].state  = GXM_GE_LIST_DONE;
        s->slots[i].in_use = 0;
    }
    c->max_finished_seq = s->draw_submit_seq;
    s->draw_done_seq    = s->draw_submit_seq;
    s->cb_write         = s->cb_read;
    s->irq_pending      = 0U;
    s->stat_irq_deferred = 0U;
    s->dbg_stage        = 0U;
    s->dbg_sub          = 0U;
    s->dbg_arg          = 0U;
    s->dbg_pc           = 0U;
    s->dbg_intr_epc     = 0U;
    s->dbg_intr_status  = 0U;
    s->dbg_intr_depth   = 0U;
    s->dbg_user_depth   = 0U;
    s->dbg_enq_in_intr  = 0U;
    s->dbg_exc_hit      = 0U;
    s->dbg_exc_cause    = 0U;
    s->dbg_exc_epc      = 0U;
    s->dbg_exc_badva    = 0U;
    s->dbg_exc_status   = 0U;
    s->dbg_exc_sp         = 0U;
    s->dbg_exc_ra         = 0U;
    s->dbg_bad_usp        = 0U;
    s->dbg_bad_c14        = 0U;
    s->dbg_bad_usp_cnt    = 0U;
}

/* Reset everything the worker derived from earlier frames or from PSP memory */
void geNativeReset(GxmGeCtx *c)
{
    GxmGeShared *s = c->shm;

    ge_reset_gpu(c);
    if (c->gpu_ready)
        geVfbForgetAll(c);
    s_native_log_frames   = 0;
    s_exc_logged          = 0;
    s_bad_usp_logged      = 0;
    geVramBounceInvalidate(c);
    geInvalidateCachedPspRam(c);
    c->vram_tex_flushed_frame = 0xFFFFFFFFU;
    c->last_disp_set_us       = sceKernelGetProcessTimeWide();
    c->last_ge_draw_us        = c->last_disp_set_us;
    c->last_present_us        = 0ULL;
    c->frame_first_enq_us     = 0ULL;
    c->frame_last_fin_us      = 0ULL;
    c->frame_gxm_wait_us      = 0ULL;
    c->pending_fin_valid      = 0;
    c->last_vblank_seq        = s->vblank_seq;
    c->idle_flips             = 0U;
    c->profile_this_frame     = 0;
    c->batch_active           = 0;
    c->batch_dirty_cnt        = 0;
    sceClibMemset(c->batch_dirty_mask, 0, sizeof(c->batch_dirty_mask));
    c->batch_gpu_v            = NULL;
    c->batch_gpu_i            = NULL;
    sceClibMemset(c->vtx_pf_epoch, 0, sizeof(c->vtx_pf_epoch));
    sceClibMemset(c->dl_line_epoch, 0, sizeof(c->dl_line_epoch));
    c->gxm_state_valid        = 0;
    c->last_tex_valid         = 0;
    c->last_tex_entry         = NULL;
    c->skip_depth_load        = 0;
    c->mem_epoch              = 1U;
    c->last_flush_op          = 0;
    c->frame_vbuf_fails       = 0;
    c->frame_fbuf_fails       = 0;
    c->frame_split2p          = 0;
    c->frame_bbox_calls       = 0;
    c->frame_bbox_culled      = 0;
    geTelemReset(c);
}

void geNativeStart(GxmGeCtx *c)
{
    c->vjob_active_hint = 1;
    geVjobResetFrame(c);
    ge_set_native_clocks(c, 1);
}

static int gxm_ge_worker_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    GxmGeCtx    *c = &g_ge_ctx;
    GxmGeShared *s = c->shm;

    s->vita_ready = 1U;
    __sync_synchronize();
    ge_boot_log("[gxm_ge] worker started on Core 2 @ pri=0x64 (mode=%u, psp_ready=%u)\n",
                (unsigned)s_mode, (unsigned)s->psp_ready);

    uint32_t idle_spins = 0;

    while (c->running) {
        geDebugPoll(c);
        geStateParkPoint(c);

        /* Detect ePSP reboot / game launch and reset renderer state cleanly */
        uint32_t bg = s->boot_gen;
        if (bg != c->last_boot_gen) {
            c->last_boot_gen  = bg;
            c->list_queue_len = 0;
            geVramBounceInvalidate(c);
            sceClibMemset(c->slot_started, 0, sizeof(c->slot_started));
            if (c->gpu_ready)
                geVfbEndScene(c);
            geParserResetState(&c->ge);
            c->present_valid = 0;
            ge_boot_log("[gxm_ge] ePSP boot_gen=%u detected (psp_ready=%u)\n",
                        (unsigned)bg, (unsigned)s->psp_ready);
        }

        uint32_t mode = s_mode;
        if (mode != s->mode && s->mode == GXM_GE_MODE_NATIVE && ge_hold_native(c))
            mode = GXM_GE_MODE_NATIVE;

        /* Lazily initialize GPU resources ONLY when user enables Native 960x544 */
        if (mode == GXM_GE_MODE_NATIVE && !c->gpu_ready) {
            if (geInitGpuLazy(c) < 0) {
                s_mode = GXM_GE_MODE_OFF;
                mode = GXM_GE_MODE_OFF;
            }
        }

        if (s->mode != mode) {
            if (mode == GXM_GE_MODE_NATIVE) {
                /*
                 * Flush any stale Trace-mode slots/ring entries BEFORE publishing
                 * s->mode = NATIVE so Allegrex immediately gets 256 clean slots!
                 */
                geNativeDropLists(c);
                geNativeReset(c);
                __sync_synchronize();
            }

            s->mode = mode;
            __sync_synchronize();
            ge_boot_log("[gxm_ge] mode -> %u (gpu_ready=%d psp_ready=%u kermit_lvl=0x%X vbl_sub=0x%X disp_fb=0x%08X)\n",
                        (unsigned)mode, c->gpu_ready, (unsigned)s->psp_ready,
                        (unsigned)s->dbg_kermit_lvl, (unsigned)s->dbg_vblank_sub_rc,
                        (unsigned)s->dbg_disp_hook_fb);
            if (mode == GXM_GE_MODE_NATIVE) {
                geNativeStart(c);
            } else {
                geVjobDrain(c);
                c->vjob_list_active = 0;
                c->vjob_active_hint = 0;
                ge_set_native_clocks(c, 0);
                ge_reset_gpu(c);
                c->present_valid = 0;
            }
            if (mode == GXM_GE_MODE_TRACE)
                c->trace_logged_frames = 0;
        }

        /* Log first occurrence if Miku/game ever hits a kernel-space user intr stack */
        if (s->dbg_bad_usp_cnt != 0U && s_bad_usp_logged < 3U) {
            s_bad_usp_logged++;
            __sync_synchronize();
            ge_boot_log("[gxm_ge] DEFERRED BAD_USP#%u: usp=0x%08X c14=0x%08X iepc=0x%08X ist=0x%08X id=%u cb=%u/%u def=%u\n",
                        (unsigned)s->dbg_bad_usp_cnt, (unsigned)s->dbg_bad_usp,
                        (unsigned)s->dbg_bad_c14, (unsigned)s->dbg_intr_epc,
                        (unsigned)s->dbg_intr_status, (unsigned)s->dbg_intr_depth,
                        (unsigned)s->cb_read, (unsigned)s->cb_write,
                        (unsigned)s->stat_irq_deferred);
        }

        /* Detect any unhandled Allegrex CPU exception immediately (no 30s wait) */
        if (s->dbg_exc_hit != 0U && !s_exc_logged) {
            s_exc_logged = 1;
            __sync_synchronize();
            char st[320];
            gxmGeDumpStateToBuf(st, sizeof(st));
            ge_boot_log("[gxm_ge] ALLEGREX EXCEPTION! code=%u cause=0x%08X epc=0x%08X badva=0x%08X status=0x%08X sp=0x%08X ra=0x%08X\n"
                        "[gxm_ge] STATE: %s\n",
                        (unsigned)((s->dbg_exc_cause >> 2) & 0x1FU),
                        (unsigned)s->dbg_exc_cause, (unsigned)s->dbg_exc_epc,
                        (unsigned)s->dbg_exc_badva, (unsigned)s->dbg_exc_status,
                        (unsigned)s->dbg_exc_sp, (unsigned)s->dbg_exc_ra, st);
        }

        if (mode == GXM_GE_MODE_OFF) {
            /* A list submitted just before the switch still owes the game its callbacks */
            while (c->gpu_ready && s->ring_read != s->ring_write && c->running) {
                uint32_t rd = s->ring_read;
                __sync_synchronize();
                GxmGeRingCmd cmd = s->ring[rd & GXM_GE_RING_MASK];
                __sync_synchronize();
                s->ring_read = rd + 1U;
                process_ring_cmd(c, &cmd, 0);
                drain_ready_lists(c, 0);
            }
            s->ring_read = s->ring_write;
            if (c->in_scene)
                geVfbEndScene(c);
            sceKernelDelayThread(4000);
            continue;
        }

        int trace_only = (mode == GXM_GE_MODE_TRACE);
        int did_work   = 0;

        /* 1. Drain lockless SPSC ring */
        while (s->ring_read != s->ring_write && c->running) {
            uint32_t rd = s->ring_read;
            __sync_synchronize();
            GxmGeRingCmd cmd = s->ring[rd & GXM_GE_RING_MASK];
            __sync_synchronize();
            s->ring_read = rd + 1U;

            process_ring_cmd(c, &cmd, trace_only);
            did_work = 1;
        }

        /* 2. Execute head display list in strict PSP GE FIFO order */
        while (c->list_queue_len > 0U && c->running) {
            uint32_t idx = c->list_queue[0];
            GxmGeListSlot *slot = &s->slots[idx];
            if (!slot->in_use) {
                list_queue_remove(c, idx);
                continue;
            }
            uint32_t pc    = slot->list_addr & GE_ADDR_MASK_WORD;
            uint32_t stall = slot->stall_addr & GE_ADDR_MASK_WORD;
            if (stall != 0U && pc == stall)
                break;  /* Head is stalled; wait for stall_addr update or ring cmd */

            uint64_t t0 = sceKernelGetProcessTimeWide();
            c->dbg_stage = 2U;  /* exec_slot */
            geParserExecuteSlot(c, idx, trace_only);
            c->dbg_stage = 1U;  /* loop_idle */
            c->frame_parse_us += (sceKernelGetProcessTimeWide() - t0);
            did_work = 1;

            if (!slot->in_use)
                list_queue_remove(c, idx);
            else
                break;  /* Yielded on stall */

            /* Check if a high-priority ring command arrived */
            if (s->ring_read != s->ring_write)
                break;
        }

        /*
         * 2b. Single-buffered / no-SetFrameBuf VBlank fallback (Tetris, single-FB menus):
         *     Only activates when ring is idle AND >200 ms elapsed without any
         *     sceDisplaySetFrameBuf call, presenting once per 60 Hz VBlank tick
         *     from IRQ 30 sub-intr 31 if the live scanout VFB was drawn to.
         */
        if (!trace_only && s->ring_read == s->ring_write) {
            uint32_t vb = s->vblank_seq;
            if (vb != c->last_vblank_seq) {
                c->last_vblank_seq = vb;
                uint64_t now = sceKernelGetProcessTimeWide();
                if ((now - c->last_disp_set_us) > GE_SINGLE_FB_US) {
                    uint32_t ltop = s->live_fb_topaddr ? s->live_fb_topaddr : s->disp_topaddr;
                    uint32_t lstr = s->live_fb_topaddr ? s->live_fb_stride  : s->disp_stride;
                    uint32_t lfmt = s->live_fb_topaddr ? s->live_fb_fmt     : s->disp_fmt;
                    if (ltop != 0U && ge_is_psp_vram(ltop)) {
                        GeVfb *lv = geVfbFindByOff(c, ltop & PSP_VRAM_MASK);
                        if (lv != NULL && (lv->dirty_for_present || c->presented_early)) {
                            ge_do_present_frame(c, ltop, lstr, lfmt, 0, "VB");
                            did_work = 1;
                        }
                    }
                }
            }
        }

        /* 3. Re-trigger any GE callback IRQ that Allegrex safely deferred (nested lvl-3) */
        if (!trace_only && s->cb_read != s->cb_write && s->irq_pending == 0U) {
            if (c->in_scene && c->core0_wants_scene && c->in_scene_owner != 3)
                geVfbEndScene(c);
            sceKernelDelayThread(50);
            if (s->cb_read != s->cb_write && s->irq_pending == 0U) {
                s->irq_pending = 1U;
                __sync_synchronize();
                sceCompatInterrupt(GXM_GE_VIRTUAL_INTR);
            }
            did_work = 1;
        }

        if (did_work) {
            idle_spins = 0;
        } else {
            /*
             * Yield global GXM scene lock immediately when Core 0 wants to present,
             * or kick SGX543 after ~1.6 ms of genuine idle (all yields + 16 x 100us sleeps)
             * so multi-list frames (e.g. Miku's 41 lists/frame) stay in 1-2 scenes instead
             * of ending 40 scenes per frame!
             */
            uint32_t yields = (c->prev_frame_lists > 4U) ? 1024U : 64U;
            if (!trace_only && c->in_scene &&
                ((c->core0_wants_scene && c->in_scene_owner != 3) || idle_spins >= yields + 16U))
                geVfbEndScene(c);
            if (idle_spins < yields) {
                idle_spins++;
                __asm__ volatile("yield" ::: "memory");
            } else {
                if (idle_spins < yields + 192U)
                    idle_spins++;
                sceKernelDelayThread(100);
            }
        }
    }

    return 0;
}

/* ---- Public API ---- */

void gxmGeSetMode(uint8_t mode)
{
    if (mode > GXM_GE_MODE_NATIVE)
        mode = GXM_GE_MODE_OFF;
    s_mode = mode;
    /* The worker publishes the change once accepted lists are finished (see ge_hold_native) */
}

uint8_t gxmGeGetMode(void)
{
    return s_mode;
}

static int find_latest_ready_present_slot(void)
{
    const GxmGeCtx *c = &g_ge_ctx;
    if (c->present_notif[0] == NULL)
        return (c->present_front >= 0 && (uint32_t)c->present_front < GE_PRESENT_BUFS)
             ? c->present_front : 0;

    int      best_slot = -1;
    uint32_t best_seq  = 0U;
    for (uint32_t i = 0; i < GE_PRESENT_BUFS; ++i) {
        uint32_t sub = c->present_sub_seq[i];
        if (sub != 0U && c->present_notif[i] != NULL) {
            __sync_synchronize();
            uint32_t done = *c->present_notif[i];
            __sync_synchronize();
            if (done == sub && c->present_sub_seq[i] == sub) {
                if (best_slot < 0 || (int32_t)(sub - best_seq) > 0) {
                    best_slot = (int)i;
                    best_seq  = sub;
                }
            }
        }
    }
    return best_slot;
}

int gxmGeHasNativeFrame(void)
{
    if (!g_ge_ctx.initialized || s_mode != GXM_GE_MODE_NATIVE)
        return 0;
    if (!g_ge_ctx.present_valid)
        return 0;
    /* The PSP's own picture has the system's dialog, ours only has the game */
    if (g_ge_ctx.shm->system_screen != 0U)
        return 0;
    return (find_latest_ready_present_slot() >= 0) ? 1 : 0;
}

uint32_t gxmGeGetPresentFrameId(void)
{
    const GxmGeCtx *c = &g_ge_ctx;
    if (!c->initialized || !c->present_valid)
        return 0U;
    int slot = find_latest_ready_present_slot();
    if (slot < 0)
        return 0U;
    if (c->present_notif[slot] != NULL) {
        geDebugLagDisplay(c->present_sub_seq[slot], 0);
        return c->present_sub_seq[slot];
    }
    return c->present_frame_id;
}

const SceGxmTexture *gxmGeGetPresentTexture(void)
{
    int slot = find_latest_ready_present_slot();
    if (slot < 0)
        slot = 0;
    g_ge_ctx.present_front = slot;
    geDebugLagDisplay(g_ge_ctx.present_sub_seq[slot], 1);
    return &g_ge_ctx.present_tex[slot];
}

/*
 * Flip straight to the newest finished picture and wait until it is on screen. Drawing it in
 * a GPU scene instead would queue behind whatever the game renders next, which delayed every
 * picture of a GPU-bound game by another frame.
 */
int gxmGeShowPresentDirect(void)
{
    GxmGeCtx *c    = &g_ge_ctx;
    int       slot = find_latest_ready_present_slot();
    if (slot < 0)
        return 0;

    SceDisplayFrameBuf fb;
    sceClibMemset(&fb, 0, sizeof(fb));
    fb.size        = sizeof(fb);
    fb.base        = c->present_mem[slot];
    fb.pitch       = GE_NATIVE_STRIDE;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width       = GE_NATIVE_W;
    fb.height      = GE_NATIVE_H;

    c->present_pending = slot;
    __sync_synchronize();
    geDebugLagDisplay(c->present_sub_seq[slot], 1);
    int rc = sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    if (rc < 0) {
        static int s_logged = 0;
        if (!s_logged) {
            geBootLog("[gxm_ge] direct display failed: 0x%08X\n", (unsigned)rc);
            s_logged = 1;
        }
        c->present_pending = -1;
        return 0;
    }

    /* Only now may the GPU draw into the buffer that was on screen before */
    sceDisplayWaitVblankStart();
    c->present_front   = slot;
    c->present_pending = -1;
    geDebugLagDisplay(c->present_sub_seq[slot], 0);
    return 1;
}

int gxmGeGetThumbnail(uint32_t *dst, uint32_t w, uint32_t h)
{
    if (!gxmGeHasNativeFrame())
        return 0;

    const SceGxmTexture *tex = gxmGeGetPresentTexture();
    const uint32_t      *src = (const uint32_t *)sceGxmTextureGetData(tex);
    uint32_t             tw  = sceGxmTextureGetWidth(tex);
    uint32_t             th  = sceGxmTextureGetHeight(tex);

    for (uint32_t y = 0; y < h; ++y) {
        const uint32_t *row = src + (y * th / h) * GE_NATIVE_STRIDE;
        for (uint32_t x = 0; x < w; ++x)
            *dst++ = 0xFF000000U | row[x * tw / w];
    }
    return 1;
}

void gxmGeGetStats(GxmGeStats *out)
{
    if (!out)
        return;
    sceClibMemset(out, 0, sizeof(*out));
    if (!g_ge_ctx.shm)
        return;

    GxmGeShared *s   = g_ge_ctx.shm;
    out->mode        = s->mode;
    out->psp_ready   = s->psp_ready;
    out->frames      = s->stat_frames;
    out->lists       = s->stat_lists;
    out->draws       = s->stat_draws;
    out->verts       = s->stat_verts;
    out->rtts        = s->stat_rtts;
    out->xstarts     = s->stat_xstart;
    out->vfb_count   = s->stat_vfb_count;
    out->tex_uploads = s->stat_tex_uploads;
    out->parse_us    = s->stat_parse_us;
    out->gxm_us      = s->stat_gxm_us;
}

void gxmGeDumpStateToBuf(char *buf, uint32_t cap)
{
    if (!buf || cap == 0U)
        return;
    GxmGeCtx    *c = &g_ge_ctx;
    GxmGeShared *s = c->shm;
    if (!s) {
        snprintf(buf, cap, "shm=NULL");
        return;
    }
    snprintf(buf, cap,
             "mode=%u cb=%u/%u irq=%u def=%u ring=%u/%u seq=%u/%u q=%u sc=%d "
             "st=%u sub=%u pc=0x%08X iepc=0x%08X ist=0x%08X id=%u ud=%u eqi=%u "
             "EXC=%u cause=0x%08X epc=0x%08X badva=0x%08X sp=0x%08X ra=0x%08X",
             (unsigned)s->mode, (unsigned)s->cb_read, (unsigned)s->cb_write,
             (unsigned)s->irq_pending, (unsigned)s->stat_irq_deferred,
             (unsigned)s->ring_read, (unsigned)s->ring_write,
             (unsigned)s->draw_done_seq, (unsigned)s->draw_submit_seq,
             (unsigned)c->list_queue_len, c->in_scene,
             (unsigned)s->dbg_stage, (unsigned)s->dbg_sub, (unsigned)s->dbg_pc,
             (unsigned)s->dbg_intr_epc, (unsigned)s->dbg_intr_status,
             (unsigned)s->dbg_intr_depth, (unsigned)s->dbg_user_depth,
             (unsigned)s->dbg_enq_in_intr, (unsigned)s->dbg_exc_hit,
             (unsigned)s->dbg_exc_cause, (unsigned)s->dbg_exc_epc,
             (unsigned)s->dbg_exc_badva, (unsigned)s->dbg_exc_sp,
             (unsigned)s->dbg_exc_ra);
}

#if GE_DEBUG_DRAWS
static void ge_watchdog_tick(void)
{
    static uint32_t s_last_frame = 0U;
    static uint32_t s_stuck_secs = 0U;

    GxmGeCtx    *c = &g_ge_ctx;
    GxmGeShared *s = c->shm;
    if (!c->initialized || !s || c->state_parked || s->mode != GXM_GE_MODE_NATIVE ||
        (c->frame_no == 0U && s->ring_write == 0U)) {
        s_last_frame = c->frame_no;
        s_stuck_secs = 0U;
        return;
    }

    uint32_t cur_frame = c->frame_no;
    if (cur_frame != s_last_frame) {
        s_last_frame = cur_frame;
        s_stuck_secs = 0U;
        return;
    }

    s_stuck_secs++;
    if (s_stuck_secs == 2U || s_stuck_secs == 6U) {
        uint32_t n0 = c->present_notif[0] ? *c->present_notif[0] : 0U;
        uint32_t n1 = c->present_notif[1] ? *c->present_notif[1] : 0U;
        uint32_t n2 = c->present_notif[2] ? *c->present_notif[2] : 0U;
        ge_boot_log("[gxm_ge] WATCHDOG STUCK %us! F=%u stg=%u vla=%d sc=%d(own=%d) c0w=%d q=%u ring=%u/%u cb=%u/%u irq=%u seq=%u/%u "
                    "pres=(v=%d fr=%d wi=%u s=%u/%u/%u n=%u/%u/%u) gr=(%u:%u/%u) "
                    "sub=(%u/%u/%u d=%u/%u) w0=(%u/%u/%u d=%u/%u) w1=(%u/%u/%u d=%u/%u) "
                    "psp_st=%u/%u pc=0x%08X exc=%u\n",
                    (unsigned)s_stuck_secs, (unsigned)cur_frame,
                    (unsigned)c->dbg_stage, c->vjob_list_active,
                    c->in_scene, c->in_scene_owner, c->core0_wants_scene,
                    (unsigned)c->list_queue_len,
                    (unsigned)s->ring_read, (unsigned)s->ring_write,
                    (unsigned)s->cb_read, (unsigned)s->cb_write,
                    (unsigned)s->irq_pending,
                    (unsigned)s->draw_done_seq, (unsigned)s->draw_submit_seq,
                    c->present_valid, c->present_front, (unsigned)c->present_write_idx,
                    (unsigned)c->present_sub_seq[0], (unsigned)c->present_sub_seq[1], (unsigned)c->present_sub_seq[2],
                    (unsigned)n0, (unsigned)n1, (unsigned)n2,
                    (unsigned)c->ring_idx, (unsigned)c->ring_notif_val[0], (unsigned)c->ring_notif_val[1],
                    (unsigned)c->sub_local_wr, (unsigned)c->sub_write, (unsigned)c->sub_read,
                    (unsigned)c->sub_drain_req, (unsigned)c->sub_drain_ack,
                    (unsigned)c->vjob_w[0].local_wr, (unsigned)c->vjob_w[0].write, (unsigned)c->vjob_w[0].read,
                    (unsigned)c->vjob_w[0].drain_req, (unsigned)c->vjob_w[0].drain_ack,
                    (unsigned)c->vjob_w[1].local_wr, (unsigned)c->vjob_w[1].write, (unsigned)c->vjob_w[1].read,
                    (unsigned)c->vjob_w[1].drain_req, (unsigned)c->vjob_w[1].drain_ack,
                    (unsigned)s->dbg_stage, (unsigned)s->dbg_sub, (unsigned)s->dbg_pc,
                    (unsigned)s->dbg_exc_hit);
    }
}

/* Logs what every core waits for when no frame was finished for a while */
static int ge_watchdog_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;

    while (1) {
        ge_watchdog_tick();
        sceKernelDelayThread(1000 * 1000);
    }

    return 0;
}

static void ge_debug_start(void)
{
    sceIoRemove(GXM_GE_BOOT_LOG_PATH);

    SceUID thid = sceKernelCreateThread("GxmGeWatchdog", ge_watchdog_thread, 0x50, 0x1000, 0, 0, NULL);
    if (thid >= 0)
        sceKernelStartThread(thid, 0, NULL);
}
#endif

int gxmGeInit(void)
{
    GxmGeCtx *c = &g_ge_ctx;
    if (c->initialized)
        return 0;
#if GE_DEBUG_DRAWS
    ge_debug_start();
#endif

    sceClibMemset(c, 0, sizeof(*c));
    c->worker_thid       = -1;
    c->sub_thid          = -1;
    c->sub_mem_uid       = -1;
    for (uint32_t wi = 0; wi < GE_VJOB_WORKERS; ++wi)
        c->vjob_w[wi].thid = -1;
    c->vjob_mem_uid      = -1;
    c->vdm_uid           = -1;
    c->vtx_ring_gxm_uid  = -1;
    c->frag_ring_gxm_uid = -1;
    c->frag_usse_uid     = -1;
    for (uint32_t i = 0; i < GE_RING_BUFS; ++i) {
        c->vtx_pool_uid[i] = -1;
        c->idx_pool_uid[i] = -1;
    }
    c->id_idx_uid        = -1;
    c->work_mem_uid      = -1;
    c->trace_fd          = -1;

    if (sceKernelCreateLwMutex(&c->scene_mtx, "GxmGeSceneMtx", 0, 0, NULL) == 0)
        c->scene_mtx_init = 1;
    if (sceKernelCreateLwMutex(&c->vram_bounce_mtx, "GxmGeVramMtx", 0, 0, NULL) == 0)
        c->vram_bounce_mtx_init = 1;

    SceKernelFreeMemorySizeInfo fmi;
    sceClibMemset(&fmi, 0, sizeof(fmi));
    fmi.size = sizeof(fmi);
    sceKernelGetFreeMemorySize(&fmi);
    ge_boot_log("[gxm_ge] init: cfg_mode=%u free user=%uK cdram=%uK phycont=%uK\n",
                (unsigned)s_mode,
                (unsigned)(fmi.size_user >> 10),
                (unsigned)(fmi.size_cdram >> 10),
                (unsigned)(fmi.size_phycont >> 10));

    /* Bind shared lockless control block at uncached bank 3 (0x73C00000) */
    c->shm = (GxmGeShared *)(uintptr_t)CONVERT_ADDRESS(GXM_GE_SHARED_PSP_ADDR);
    if (c->shm->magic != GXM_GE_SHARED_MAGIC || c->shm->version != GXM_GE_SHARED_VERSION) {
        sceClibMemset((void *)c->shm, 0, sizeof(GxmGeShared));
        c->shm->magic   = GXM_GE_SHARED_MAGIC;
        c->shm->version = GXM_GE_SHARED_VERSION;
    }
    /* Keep mode OFF until worker initializes GPU lazily if Native was saved */
    c->shm->mode = (s_mode == GXM_GE_MODE_NATIVE) ? GXM_GE_MODE_OFF : s_mode;
    __sync_synchronize();

    geParserResetState(&c->ge);

    /*
     * Pin the critical-path GE parser onto jitter-free Core 2 (0x40000) @ pri=0x64
     * (strictly below ScePspemuRemoteMe 0x60). Core 3 (0x80000, CapUnlocker) is
     * probed for Vertex Worker 0 so OS/Shell bursts on Core 3 never stall the parser!
     */
    c->running     = 1;
    c->ge_on_core3 = 0;
    c->worker_thid = sceKernelCreateThread("AdrenalineGxmGe", gxm_ge_worker_thread,
                                           0x64, 0x20000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (c->worker_thid < 0) {
        ge_boot_log("[gxm_ge] FAIL create worker thread: 0x%08X\n", (unsigned)c->worker_thid);
        gxmGeTerm();
        return -1;
    }

    sceKernelStartThread(c->worker_thid, 0, NULL);
    c->initialized = 1;
    return 0;
}

void gxmGeTerm(void)
{
    GxmGeCtx *c = &g_ge_ctx;
    c->running          = 0;
    c->vjob_active_hint = 0;
    c->vjob_list_active = 0;

    if (c->worker_thid >= 0) {
        sceKernelWaitThreadEnd(c->worker_thid, NULL, NULL);
        sceKernelDeleteThread(c->worker_thid);
        c->worker_thid = -1;
    }
    if (c->sub_thid >= 0) {
        sceKernelWaitThreadEnd(c->sub_thid, NULL, NULL);
        sceKernelDeleteThread(c->sub_thid);
        c->sub_thid = -1;
    }
    c->sub_active = 0;
    if (c->sub_mem_uid >= 0) {
        sceKernelFreeMemBlock(c->sub_mem_uid);
        c->sub_mem_uid = -1;
        c->sub_ring    = NULL;
        c->sub_ge      = NULL;
    }
    for (uint32_t wi = 0; wi < GE_VJOB_WORKERS; ++wi) {
        if (c->vjob_w[wi].thid >= 0) {
            sceKernelWaitThreadEnd(c->vjob_w[wi].thid, NULL, NULL);
            sceKernelDeleteThread(c->vjob_w[wi].thid);
            c->vjob_w[wi].thid = -1;
        }
        c->vjob_w[wi].ring = NULL;
    }
    c->vjob_cur_ptr     = NULL;
    c->vjob_num_workers = 0U;
    if (c->vjob_mem_uid >= 0) {
        sceKernelFreeMemBlock(c->vjob_mem_uid);
        c->vjob_mem_uid = -1;
        c->vjob_bones   = NULL;
    }
    if (c->trace_fd >= 0) {
        sceIoClose(c->trace_fd);
        c->trace_fd = -1;
    }
    if (c->telem) {
        free(c->telem);
        c->telem = NULL;
    }
    if (c->dump_buf) {
        free(c->dump_buf);
        c->dump_buf = NULL;
    }

    geTexCacheTerm(c);
    geVfbTerm(c);
    geShaderMgrTerm(c);

    if (c->gxm) {
        sceGxmDestroyContext(c->gxm);
        c->gxm = NULL;
    }
    if (c->ctx_host_mem) {
        free(c->ctx_host_mem);
        c->ctx_host_mem = NULL;
    }
    if (c->scratch_verts) {
        free(c->scratch_verts);
        c->scratch_verts = NULL;
    }
    if (c->scratch_idx) {
        free(c->scratch_idx);
        c->scratch_idx = NULL;
    }
    if (c->scratch_rect_verts) {
        free(c->scratch_rect_verts);
        c->scratch_rect_verts = NULL;
    }
    if (c->raw_vtx_buf) {
        free(c->raw_vtx_buf);
        c->raw_vtx_buf = NULL;
    }
    if (c->raw_idx_buf) {
        free(c->raw_idx_buf);
        c->raw_idx_buf = NULL;
    }
    if (c->tex_scratch_buf) {
        free(c->tex_scratch_buf);
        c->tex_scratch_buf = NULL;
    }
    if (c->work_mem_uid >= 0) {
        sceKernelFreeMemBlock(c->work_mem_uid);
        c->work_mem_uid   = -1;
        c->work_mem_base  = NULL;
        c->vram_shadow    = NULL;
        c->batch_l1_verts = NULL;
        c->batch_l1_idx   = NULL;
        c->vtx_pf_mem     = NULL;
        c->dl_cache_mem   = NULL;
        c->xstart_slab    = NULL;
    }

    ge_set_native_clocks(c, 0);

    for (uint32_t i = 0; i < GE_RING_BUFS; ++i) {
        if (c->vtx_pool_buf[i]) {
            geGpuFree(c->vtx_pool_uid[i], c->vtx_pool_buf[i]);
            c->vtx_pool_buf[i] = NULL;
            c->vtx_pool_uid[i] = -1;
        }
        if (c->idx_pool_buf[i]) {
            geGpuFree(c->idx_pool_uid[i], c->idx_pool_buf[i]);
            c->idx_pool_buf[i] = NULL;
            c->idx_pool_uid[i] = -1;
        }
    }
    c->vtx_pool = NULL;
    c->idx_pool = NULL;
    if (c->id_idx_buf) { geGpuFree(c->id_idx_uid, c->id_idx_buf); c->id_idx_buf = NULL; }
    if (c->vdm_uid           >= 0) sceKernelFreeMemBlock(c->vdm_uid);
    if (c->vtx_ring_gxm_uid  >= 0) sceKernelFreeMemBlock(c->vtx_ring_gxm_uid);
    if (c->frag_ring_gxm_uid >= 0) sceKernelFreeMemBlock(c->frag_ring_gxm_uid);
    if (c->frag_usse_uid     >= 0) sceKernelFreeMemBlock(c->frag_usse_uid);

    if (c->shm)
        c->shm->vita_ready = 0U;

    if (c->scene_mtx_init) {
        sceKernelDeleteLwMutex(&c->scene_mtx);
        c->scene_mtx_init = 0;
    }
    if (c->vram_bounce_mtx_init) {
        sceKernelDeleteLwMutex(&c->vram_bounce_mtx);
        c->vram_bounce_mtx_init = 0;
    }

    c->initialized = 0;
}
