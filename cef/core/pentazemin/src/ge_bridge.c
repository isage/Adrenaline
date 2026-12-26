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
 * ePSP-side GE / Display / DMAC bridge (Pentazemin kernel module).
 *
 * Intercepts sceGE_Manager, sceDisplay_Service, and sceDmacMemcpy and forwards
 * display lists locklessly to Vita ARM/SceGxm via uncached CDRAM at 0xABC00000.
 *
 * When mode == GXM_GE_MODE_OFF (or Vita worker is not ready), every call passes
 * straight through to the real hardware ePSP GE with near-zero overhead.
 * Live hot-switching mid-game is safe because GXM display list IDs carry a
 * distinct tag (GXM_GE_DLID_TAG_VAL) separate from hardware GE IDs.
 */

#include <stddef.h>
#include <string.h>

#include <pspsdk.h>
#include <pspge.h>
#include <pspdisplay.h>
#include <pspintrman.h>
#include <pspintrman_kernel.h>
#include <pspkermit.h>
#include <pspsysmem_kernel.h>
#include <pspthreadman_kernel.h>
#include <psputilsforkernel.h>

#include <cfwmacros.h>
#include <systemctrl.h>
#include <adrenaline_log.h>

#include "ge_bridge.h"
#include "../../../../gxm_ge_proto.h"

#define SCE_GE_INT              25
#define EDRAM_BASE_MASK         0x1FE00000U
#define EDRAM_BASE_VAL          0x04000000U

#define PSP_SYNC()              __asm__ volatile("sync" ::: "memory")

static GxmGeShared *const g_shm = (GxmGeShared *)GXM_GE_SHARED_PSP_ADDR;

static SceUID g_ge_wake_evf  = -1;
static SceUID g_ge_cb_sema   = -1;
static int    g_ge_hooked        = 0;
static int    g_disp_hooked      = 0;
static int    g_dmac_hooked      = 0;
static int    g_vblank_sub_reg   = 0;
static int    g_hw_state_seeded  = 0;
static volatile int g_in_ge_cb   = 0;
static u32    g_slot_cursor      = 0;
static u32    g_seq_counter      = 1;

/* Original function trampolines */
static int (*orig_sceGeListEnQueue)(const void *list, void *stall, int cbid, PspGeListArgs *arg);
static int (*orig_sceGeListEnQueueHead)(const void *list, void *stall, int cbid, PspGeListArgs *arg);
static int (*orig_sceGeListDeQueue)(int dlid);
static int (*orig_sceGeListUpdateStallAddr)(int dlid, void *stall);
static int (*orig_sceGeListSync)(int dlid, int syncType);
static int (*orig_sceGeDrawSync)(int syncType);
static int (*orig_sceGeBreak)(int mode, PspGeBreakParam *pParam);
static int (*orig_sceGeContinue)(void);
static int (*orig_sceGeSaveContext)(PspGeContext *ctx);
static int (*orig_sceGeRestoreContext)(const PspGeContext *ctx);
static u32 (*orig_sceGeGetCmd)(int cmd);
static int (*orig_sceGeGetMtx)(int type, void *matrix);
static u32 (*drv_sceGeGetCmd)(int cmd);
static int (*drv_sceGeGetMtx)(int type, void *matrix);
static PspGeContext g_seed_ctx_buf __attribute__((aligned(64)));
static int (*orig_sceGeEdramSetAddrTranslation)(int width);
static int (*orig_sceGeSetCallback)(PspGeCallbackData *cb);
static int (*orig_sceGeUnsetCallback)(int cbid);

static int (*orig_sceDisplaySetFrameBuf)(void *topaddr, int bufferwidth, int pixelformat, int sync);
static int (*orig_sceDisplaySetMode)(int mode, int width, int height);
static int (*orig_sceDisplayGetFrameBuf)(void **topaddr, int *bufferwidth, int *pixelformat, int sync);
static int (*drv_sceDisplayGetForegroundLevel)(void);

static int (*orig_sceDmacMemcpy)(void *dst, const void *src, SceSize size);
static int (*_sceKernelCallSubIntrHandler)(int intr_code, int sub_intr, int arg0, int arg1);
static int (*_sceKernelGetUserIntrStack)(void);
static int (*_sceKernelSetIntrLevel)(int intno, int level);
static volatile int g_in_vram_bounce = 0;
static u32    s_edram_page_hash[32];
static u32    s_edram_bounced_mask   = 0U;

#ifdef GXM_GE_CATCH_EXCEPTIONS
/*
 * Allegrex default exception handler (registered via ExceptionManagerForKernel
 * sceKernelRegisterDefaultExceptionHandler, NID 0x0A998599).
 *
 * Handlers need an 8-byte chaining header (.word 0, 0) immediately before their
 * code. On entry, the exception vector has already saved $v0/$v1
 * to COP0_CTRL_4/$5, EPC to COP0_CTRL_0, STATUS to COP0_CTRL_2, and CAUSE to
 * COP0_CTRL_3. We dump all crash registers straight into uncached g_shm
 * (0xABC00000) using only $v0/$v1 so Vita Core 1 logs the exact fault site
 * immediately without waiting for the 30-second heartbeat watchdog.
 */
extern void ge_bridge_default_exc_handler(void);

_Static_assert(offsetof(GxmGeShared, dbg_exc_hit)    == 0x00F4U, "dbg_exc_hit offset");
_Static_assert(offsetof(GxmGeShared, dbg_exc_cause)  == 0x00F8U, "dbg_exc_cause offset");
_Static_assert(offsetof(GxmGeShared, dbg_exc_epc)    == 0x00FCU, "dbg_exc_epc offset");
_Static_assert(offsetof(GxmGeShared, dbg_exc_badva)  == 0x0100U, "dbg_exc_badva offset");
_Static_assert(offsetof(GxmGeShared, dbg_exc_status) == 0x0104U, "dbg_exc_status offset");
_Static_assert(offsetof(GxmGeShared, dbg_exc_sp)     == 0x0108U, "dbg_exc_sp offset");
_Static_assert(offsetof(GxmGeShared, dbg_exc_ra)     == 0x010CU, "dbg_exc_ra offset");

__asm__(
    ".section .text\n"
    ".align 2\n"
    ".globl ge_bridge_default_exc_handler\n"
    "ge_bridge_default_exc_handler:\n"
    "\t.word 0\n"
    "\t.word 0\n"
    "\t.set push\n"
    "\t.set noreorder\n"
    "\tlui   $v0, 0xABC0\n"
    "\tcfc0  $v1, $3\n"
    "\tsw    $v1, 0x00F8($v0)\n"
    "\tcfc0  $v1, $0\n"
    "\tsw    $v1, 0x00FC($v0)\n"
    "\tmfc0  $v1, $8\n"
    "\tsw    $v1, 0x0100($v0)\n"
    "\tcfc0  $v1, $2\n"
    "\tsw    $v1, 0x0104($v0)\n"
    "\tsw    $sp, 0x0108($v0)\n"
    "\tsw    $ra, 0x010C($v0)\n"
    "\tsync\n"
    "\tori   $v1, $zero, 1\n"
    "\tsw    $v1, 0x00F4($v0)\n"
    "\tsync\n"
    "1:\n"
    "\tb     1b\n"
    "\tnop\n"
    "\t.set pop\n"
);
#endif

static inline int is_gxm_active(void)
{
    return g_shm->magic == GXM_GE_SHARED_MAGIC &&
           g_shm->vita_ready != 0U &&
           g_shm->mode == GXM_GE_MODE_NATIVE;
}

static inline int is_gxm_trace(void)
{
    return g_shm->magic == GXM_GE_SHARED_MAGIC &&
           g_shm->vita_ready != 0U &&
           g_shm->mode == GXM_GE_MODE_TRACE;
}

static inline int is_gxm_dlid(int dlid)
{
    return ((u32)dlid & GXM_GE_DLID_TAG_MASK) == GXM_GE_DLID_TAG_VAL;
}

static inline u32 dlid_to_slot(int dlid)
{
    return (u32)dlid & (GXM_GE_MAX_LISTS - 1U);
}

static inline int is_edram_ptr(const void *p)
{
    return (((u32)p) & EDRAM_BASE_MASK) == EDRAM_BASE_VAL;
}

static u32 ring_push(u32 op, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5)
{
    u32 intr = sceKernelCpuSuspendIntr();
    u32 w    = g_shm->ring_write;

    /* Spin briefly if ring is full (2048 slots is huge; only happens if Vita stalls) */
    while ((w - g_shm->ring_read) >= GXM_GE_RING_CAP) {
        if (sceKernelIsIntrContext() || intr == 0U) {
            __asm__ volatile("nop; nop; nop; nop");
        } else {
            sceKernelCpuResumeIntr(intr);
            sceKernelDelayThread(100);
            intr = sceKernelCpuSuspendIntr();
        }
        w = g_shm->ring_write;
    }

    u32 seq = g_seq_counter++;
    GxmGeRingCmd *slot = &g_shm->ring[w & GXM_GE_RING_MASK];

    slot->op   = op;
    slot->arg0 = a0;
    slot->arg1 = a1;
    slot->arg2 = a2;
    slot->arg3 = a3;
    slot->arg4 = a4;
    slot->arg5 = a5;
    slot->seq  = seq;

    PSP_SYNC();
    g_shm->ring_write = w + 1U;
    PSP_SYNC();

    sceKernelCpuResumeIntr(intr);
    return seq;
}

static int alloc_list_slot(int wait_if_full)
{
    while (1) {
        u32 intr = sceKernelCpuSuspendIntr();

        for (u32 n = 0; n < GXM_GE_MAX_LISTS; ++n) {
            u32 idx = (g_slot_cursor + n) & (GXM_GE_MAX_LISTS - 1U);
            GxmGeListSlot *s = &g_shm->slots[idx];

            if (s->in_use == 0U || s->state == GXM_GE_LIST_DONE || s->state == GXM_GE_LIST_CANCEL_DONE) {
                s->in_use      = 1U;
                s->state       = GXM_GE_LIST_QUEUED;
                s->sig_pending = 0U;
                s->sig_ack     = 0U;
                g_slot_cursor  = (idx + 1U) & (GXM_GE_MAX_LISTS - 1U);
                PSP_SYNC();
                sceKernelCpuResumeIntr(intr);
                return (int)idx;
            }
        }

        sceKernelCpuResumeIntr(intr);

        if (!wait_if_full || !is_gxm_active())
            return -1;

        if (sceKernelIsIntrContext()) {
            __asm__ volatile("nop; nop; nop; nop");
        } else {
            sceKernelDelayThread(200);
        }
    }
}

static inline void mark_edram_dirty_range(u32 dst_addr, u32 size)
{
    if (size == 0U || g_shm->magic != GXM_GE_SHARED_MAGIC)
        return;
    u32 off = dst_addr & 0x001FFFFFU;
    u32 end = off + size;
    if (end > 0x00200000U)
        end = 0x00200000U;
    u32 p0 = off >> 16;
    u32 p1 = (end - 1U) >> 16;
    u32 mask = 0U;
    for (u32 p = p0; p <= p1; ++p)
        mask |= (1U << p);
    s_edram_bounced_mask   &= ~mask;
    g_shm->vram_dirty_mask |= mask;
}

/* Snapshot live hardware ePSP GE registers, matrices & display FB on Off/Trace -> Native */
static void seed_hw_ge_state_once(void)
{
    if (g_hw_state_seeded)
        return;

    /* Finish any in-flight hardware ePSP GE work before sampling registers */
    if (orig_sceGeDrawSync != NULL) {
        if (sceKernelIsIntrContext()) {
            /* Never block inside an ISR; defer full seed if HW GE is still busy */
            if (orig_sceGeDrawSync(1) != 0)
                return;
        } else {
            orig_sceGeDrawSync(0);
        }
    }

    g_hw_state_seeded = 1;

    u32 seed_flags = 0U;
    u32 (*get_cmd)(int)        = (drv_sceGeGetCmd != NULL) ? drv_sceGeGetCmd : orig_sceGeGetCmd;
    int (*get_mtx)(int, void*) = (drv_sceGeGetMtx != NULL) ? drv_sceGeGetMtx : orig_sceGeGetMtx;

    if (get_cmd != NULL) {
        for (int i = 0; i < 256; ++i)
            g_shm->ge_regs[i] = get_cmd(i);
        seed_flags |= 1U;
    }
    if (get_mtx != NULL) {
        int any_mtx = 0;
        for (int t = 0; t < 12; ++t) {
            u32 tmp[16];
            u32 off = 0U, cnt = 12U;
            if      (t < 8)   { off = (u32)t * 12U; }
            else if (t == 8)  { off = 96U; }
            else if (t == 9)  { off = 108U; }
            else if (t == 10) { off = 120U; cnt = 16U; }
            else              { off = 136U; }

            if (get_mtx(t, tmp) == 0) {
                /* Hardware GE matrices are 24-bit floats; shift left 8 for IEEE float32 */
                for (u32 k = 0; k < cnt; ++k)
                    g_shm->ge_mtx[off + k] = (tmp[k] & 0x00FFFFFFU) << 8;
                any_mtx = 1;
            }
        }
        if (any_mtx)
            seed_flags |= 2U;
    }

    /*
     * Also take a context snapshot when in thread context: it has the exact register set
     * and matrix encoding even if the sceGe_driver exports differ.
     */
    if (!sceKernelIsIntrContext() && orig_sceGeSaveContext != NULL) {
        memset(&g_seed_ctx_buf, 0, sizeof(g_seed_ctx_buf));
        if (orig_sceGeSaveContext(&g_seed_ctx_buf) == 0) {
            memcpy((void *)g_shm->seed_ctx, &g_seed_ctx_buf, sizeof(g_seed_ctx_buf));
            seed_flags |= 4U;
        }
    }

    g_shm->seed_flags = seed_flags;

    /* Seed current display framebuffer (essential for single-buffered games like Tetris!) */
    if (orig_sceDisplayGetFrameBuf != NULL && !sceKernelIsIntrContext()) {
        void *fb     = NULL;
        int   stride = 0;
        int   fmt    = 0;
        if (orig_sceDisplayGetFrameBuf(&fb, &stride, &fmt, 0) == 0 && fb != NULL) {
            g_shm->disp_topaddr    = (u32)fb;
            g_shm->disp_stride     = (u32)stride;
            g_shm->disp_fmt        = (u32)fmt;
            g_shm->live_fb_topaddr = (u32)fb;
            g_shm->live_fb_stride  = (u32)stride;
            g_shm->live_fb_fmt     = (u32)fmt;
        }
    }

    s_edram_bounced_mask   = 0U;
    g_shm->vram_dirty_mask = 0xFFFFFFFFU;
    PSP_SYNC();
    ring_push(GXM_GE_OP_SEED_STATE, seed_flags, 0U, 0U, 0U, 0U, 0U);
}

static void service_vram_bounce(void);

static void wait_for_sync_seq(u32 target_seq)
{
    u32 spins = 0;

    while ((int32_t)(g_shm->sync_ack_seq - target_seq) < 0) {
        service_vram_bounce();

        if (sceKernelIsIntrContext() || ++spins < 4000U) {
            __asm__ volatile("nop; nop; nop; nop");
        } else {
            sceKernelDelayThread(50);
        }
        if (!is_gxm_active())
            break;
    }
}

/* ============================================================================
 * Host -> Guest Virtual Interrupt & Callback / VRAM-Bounce Worker Thread
 * ============================================================================ */

static void service_pending_callbacks(void);

static inline int is_valid_user_sp(u32 usp)
{
    return (usp >= 0x08001000U && usp < 0x0C000000U);
}

#define GXM_EVF_DRAW_IDLE   0x00000001U
#define GXM_EVF_LIST_PULSE  0x00000002U

static inline void ge_bridge_wait_evf(void)
{
    if (g_ge_wake_evf >= 0) {
        SceUInt timeout = 1000U;    /* 1 ms safety watchdog */
        sceKernelWaitEventFlag(g_ge_wake_evf, GXM_EVF_DRAW_IDLE | GXM_EVF_LIST_PULSE,
                               PSP_EVENT_WAITOR, NULL, &timeout);
    } else {
        sceKernelDelayThread(50);
    }
}

static int ge_bridge_virtual_intr(void)
{
    /*
     * Kermit IRQ 0x1F runs at Allegrex intrLevel = 3, which can preempt level-2
     * interrupts (VBlank IRQ 30, ThreadMan SysTimer IRQ 15, GE IRQ 25).
     * Calling sceKernelCallSubIntrHandler() while nested (COP0_CTRL_13 > 1) or
     * whenever sceKernelGetUserIntrStack() returns a kernel-space stack pointer
     * causes an immediate user-mode AdES fault inside the game's GE callback!
     *
     * Check BOTH COP0_CTRL_13 == 1 AND sceKernelGetUserIntrStack() in user RAM:
     *   - Safe   -> drain cb_ring immediately via _sceKernelCallSubIntrHandler.
     *   - Unsafe -> record forensic state, clear irq_pending, and let Vita
     *               re-trigger cleanly ~50us later!
     */
    u32 intr_depth  = 0;
    u32 intr_epc    = 0;
    u32 intr_status = 0;
    u32 cop0_c14    = 0;
    __asm__ volatile("cfc0 %0, $13" : "=r"(intr_depth));
    __asm__ volatile("cfc0 %0, $0"  : "=r"(intr_epc));
    __asm__ volatile("cfc0 %0, $2"  : "=r"(intr_status));
    __asm__ volatile("cfc0 %0, $14" : "=r"(cop0_c14));

    u32 usp = (_sceKernelGetUserIntrStack != NULL) ? (u32)_sceKernelGetUserIntrStack() : 0x08800000U;

    if (g_shm->magic == GXM_GE_SHARED_MAGIC && g_shm->vita_ready != 0U) {
        /* Always wake worker thread first if Vita is waiting on an eDRAM/scratchpad bounce */
        if (g_ge_cb_sema >= 0 && g_shm->vram_req_seq != g_shm->vram_ack_seq)
            sceKernelSignalSema(g_ge_cb_sema, 1);

        if (g_shm->cb_read != g_shm->cb_write) {
            g_shm->dbg_intr_epc    = intr_epc;
            g_shm->dbg_intr_status = intr_status;
            g_shm->dbg_intr_depth  = intr_depth;
            g_shm->dbg_user_depth  = is_valid_user_sp(usp) ? 0U : 1U;
            g_shm->dbg_stage       = 1U;
            PSP_SYNC();

            if (intr_depth == 1U && is_valid_user_sp(usp)) {
                service_pending_callbacks();
            } else {
                if (!is_valid_user_sp(usp)) {
                    g_shm->dbg_bad_usp     = usp;
                    g_shm->dbg_bad_c14     = cop0_c14;
                    g_shm->dbg_bad_usp_cnt = g_shm->dbg_bad_usp_cnt + 1U;
                }
                g_shm->stat_irq_deferred = g_shm->stat_irq_deferred + 1U;
                g_shm->irq_pending       = 0U;
                PSP_SYNC();
            }

            g_shm->dbg_stage = 4U;
            PSP_SYNC();
        } else {
            g_shm->irq_pending = 0U;
            PSP_SYNC();
        }

        /* Wake any Allegrex threads sleeping in sceGeDrawSync/sceGeListSync (after irq_pending=0) */
        if (g_ge_wake_evf >= 0) {
            u32 bits = 0U;
            if ((int32_t)(g_shm->draw_done_seq - g_shm->draw_submit_seq) >= 0)
                bits |= GXM_EVF_DRAW_IDLE;
            if (g_shm->psp_waiting_sync != 0U)
                bits |= GXM_EVF_LIST_PULSE;
            if (bits != 0U)
                sceKernelSetEventFlag(g_ge_wake_evf, bits);
        }
    }
    return 0;
}

static void fast_copy_u32(void *dst, const void *src, u32 len)
{
    if ((((u32)dst | (u32)src | len) & 15U) == 0U) {
        u32       *d = (u32 *)dst;
        const u32 *s = (const u32 *)src;
        u32        n = len >> 4;
        while (n-- > 0U) {
            u32 w0 = s[0], w1 = s[1], w2 = s[2], w3 = s[3];
            d[0] = w0; d[1] = w1; d[2] = w2; d[3] = w3;
            s += 4;
            d += 4;
        }
    } else {
        memcpy(dst, src, len);
    }
}

static u32 hash_edram_page_u32(const u32 *p)
{
    /* Sample 130 words across 64 KiB (prime stride 127 words = 508 B) + tail word */
    u32 h = 2166136261U;
    for (u32 i = 0; i < 16384U; i += 127U) {
        h ^= p[i];
        h *= 16777619U;
    }
    h ^= p[16383U];
    h *= 16777619U;
    return h;
}

static void copy_edram_dma_or_cpu(void *dst, const void *src, u32 len)
{
    /*
     * Use the PSP's DMA controller whenever in thread context.
     */
    if (orig_sceDmacMemcpy != NULL && len > 256U && !sceKernelIsIntrContext()) {
        int k1 = pspSdkSetK1(0);
        int rc = orig_sceDmacMemcpy(dst, src, len);
        pspSdkSetK1(k1);
        if (rc == 0)
            return;
    }
    fast_copy_u32(dst, src, len);
}

static void service_vram_bounce(void)
{
    u32 intr = sceKernelCpuSuspendIntr();
    if (g_in_vram_bounce || g_shm->vram_req_seq == g_shm->vram_ack_seq) {
        sceKernelCpuResumeIntr(intr);
        return;
    }
    g_in_vram_bounce = 1;
    u32 req_seq = g_shm->vram_req_seq;
    u32 op      = g_shm->vram_req_op;
    u32 off     = g_shm->vram_req_off;
    u32 len     = g_shm->vram_req_len;
    sceKernelCpuResumeIntr(intr);

    u32 copied_mask = 0U;

    if (op == GXM_GE_VRAM_REQ_PUSH_SPAD) {
        /* Copy full 16 KiB PSP Scratchpad (0x00010000) -> uncached bounce 0xABD00000 */
        copy_edram_dma_or_cpu((void *)GXM_GE_SPAD_BOUNCE_PSP, (const void *)0x00010000U, GXM_GE_SPAD_BOUNCE_SIZE);
    } else if (op == GXM_GE_VRAM_REQ_PUSH_MASK) {
        /* Hash and SC128-DMAC-copy ONLY the exact 64 KiB eDRAM pages requested in off(bitmask) */
        sceKernelDcacheWritebackAll();
        u32 m = off;
        while (m != 0U) {
            u32        p     = (u32)__builtin_ctz(m);
            u32        bit   = 1U << p;
            const u32 *src_p = (const u32 *)(0x44000000U + (p << 16));
            u32        h     = hash_edram_page_u32(src_p);
            m &= m - 1U;
            if ((s_edram_bounced_mask & bit) != 0U && h == s_edram_page_hash[p])
                continue;
            copy_edram_dma_or_cpu((void *)(GXM_GE_VRAM_BOUNCE_PSP + (p << 16)), src_p, 65536U);
            s_edram_page_hash[p]  = h;
            s_edram_bounced_mask |= bit;
            copied_mask          |= bit;
        }
        g_shm->vram_req_off = copied_mask;
    } else if (len > 0U && off < GXM_GE_VRAM_BOUNCE_SIZE && len <= GXM_GE_VRAM_BOUNCE_SIZE - off) {
        /* Flush cached Allegrex writes to eDRAM (0x04xxxxxx) before reading uncached 0x44xxxxxx */
        void *edram_uc  = (void *)(0x44000000U + off);
        void *bounce_uc = (void *)(GXM_GE_VRAM_BOUNCE_PSP + off);

        if (op == GXM_GE_VRAM_REQ_PUSH) {
            sceKernelDcacheWritebackAll();

            if (((off | len) & 0xFFFFU) == 0U) {
                u32 p0 = off >> 16;
                u32 p1 = (off + len - 1U) >> 16;
                for (u32 p = p0; p <= p1; ++p) {
                    const u32 *src_p = (const u32 *)(0x44000000U + (p << 16));
                    u32        h     = hash_edram_page_u32(src_p);
                    u32        bit   = 1U << p;
                    if ((s_edram_bounced_mask & bit) != 0U && h == s_edram_page_hash[p])
                        continue;
                    copy_edram_dma_or_cpu((void *)(GXM_GE_VRAM_BOUNCE_PSP + (p << 16)), src_p, 65536U);
                    s_edram_page_hash[p]  = h;
                    s_edram_bounced_mask |= bit;
                    copied_mask          |= bit;
                }
            } else {
                u32 p0 = off >> 16;
                u32 p1 = (off + len - 1U) >> 16;
                copy_edram_dma_or_cpu(bounce_uc, edram_uc, len);
                for (u32 p = p0; p <= p1; ++p) {
                    u32 bit = 1U << p;
                    s_edram_bounced_mask &= ~bit;
                    copied_mask          |= bit;
                }
            }

            /* Return bitmask of pages actually copied so Vita updates cached shadow selectively */
            g_shm->vram_req_off = copied_mask;
        } else if (op == GXM_GE_VRAM_REQ_PULL) {
            u32 p0 = off >> 16;
            u32 p1 = (off + len - 1U) >> 16;
            copy_edram_dma_or_cpu(edram_uc, bounce_uc, len);
            sceKernelDcacheInvalidateRange((void *)(0x04000000U + off), len);
            for (u32 p = p0; p <= p1; ++p)
                s_edram_bounced_mask &= ~(1U << p);
        }
    }

    PSP_SYNC();
    g_shm->vram_ack_seq = req_seq;
    PSP_SYNC();

    intr = sceKernelCpuSuspendIntr();
    g_in_vram_bounce = 0;
    sceKernelCpuResumeIntr(intr);
}

static void service_pending_callbacks(void)
{
    /*
     * Strict re-entrancy guard + Dekker handshake on g_shm->irq_pending:
     * While irq_pending == 1, Vita will NOT call sceCompatInterrupt(12),
     * preventing both recursive Kermit IRQ nesting AND compatInterrupt()
     * spinning 1s on gCompatMutex (which previously starved audioout -> FATAL!).
     */
    if (g_in_ge_cb)
        return;
    g_in_ge_cb = 1;

    for (;;) {
        int deferred_bad_usp = 0;

        while (g_shm->cb_read != g_shm->cb_write) {
            /* Re-verify user interrupt stack before EVERY callback dispatch */
            if (_sceKernelGetUserIntrStack != NULL) {
                u32 usp = (u32)_sceKernelGetUserIntrStack();
                if (!is_valid_user_sp(usp)) {
                    u32 c14 = 0;
                    __asm__ volatile("cfc0 %0, $14" : "=r"(c14));
                    g_shm->dbg_bad_usp       = usp;
                    g_shm->dbg_bad_c14       = c14;
                    g_shm->dbg_bad_usp_cnt   = g_shm->dbg_bad_usp_cnt + 1U;
                    g_shm->stat_irq_deferred = g_shm->stat_irq_deferred + 1U;
                    deferred_bad_usp         = 1;
                    break;
                }
            }

            u32 rd = g_shm->cb_read;
            PSP_SYNC();
            GxmGeCbEvent ev = g_shm->cb_ring[rd & GXM_GE_CB_RING_MASK];
            /* Advance cb_read BEFORE calling user callback so it can never fire twice */
            g_shm->cb_read = rd + 1U;
            PSP_SYNC();

            if (ev.cbid < 16U && _sceKernelCallSubIntrHandler != NULL) {
                int sub = (int)(ev.cbid * 2U + (ev.kind == GXM_GE_SIG_FINISH ? 1U : 0U));
                u32 pc  = (g_shm->psp_sdk_ver <= 0x02000010U) ? 0U : ev.pc;

                g_shm->dbg_sub   = (u32)sub;
                g_shm->dbg_arg   = ev.arg;
                g_shm->dbg_pc    = pc;
                g_shm->dbg_stage = 2U;
                PSP_SYNC();

                _sceKernelCallSubIntrHandler(SCE_GE_INT, sub, (int)ev.arg, (int)pc);

                g_shm->dbg_stage = 3U;
                PSP_SYNC();
            }
        }

        /* Ack any suspended SIGNAL slots after draining FIFO */
        if (!deferred_bad_usp) {
            for (u32 i = 0; i < GXM_GE_MAX_LISTS; ++i) {
                GxmGeListSlot *s = &g_shm->slots[i];
                u32 pend = s->sig_pending;
                if (pend != 0U && pend != s->sig_ack)
                    s->sig_ack = pend;
            }
        }

        /* Dekker fence: clear irq_pending, then re-check cb_ring before returning */
        g_shm->irq_pending = 0U;
        PSP_SYNC();
        if (deferred_bad_usp || g_shm->cb_read == g_shm->cb_write)
            break;
        g_shm->irq_pending = 1U;
        PSP_SYNC();
    }

    g_in_ge_cb = 0;
}

static int ge_vblank_subintr(int sub, void *arg)
{
    (void)sub;
    (void)arg;

    int k1 = pspSdkSetK1(0);

    if (g_shm->magic == GXM_GE_SHARED_MAGIC && g_shm->vita_ready != 0U) {
        if (orig_sceDisplayGetFrameBuf != NULL) {
            void *fb     = NULL;
            int   stride = 0;
            int   fmt    = 0;
            if (orig_sceDisplayGetFrameBuf(&fb, &stride, &fmt, 0) == 0 && fb != NULL) {
                g_shm->live_fb_topaddr = (u32)fb;
                g_shm->live_fb_stride  = (u32)stride;
                g_shm->live_fb_fmt     = (u32)fmt;
            }
        }

        /*
         * The display shows one of four layers: the game uses 2, the system's own dialogs
         * ("Do you want to quit the game?") use 0 and hide the game completely.
         */
        if (drv_sceDisplayGetForegroundLevel != NULL) {
            int level = drv_sceDisplayGetForegroundLevel();
            g_shm->system_screen = (level == 0 || level == 1) ? 1U : 0U;
        }

        PSP_SYNC();
        g_shm->vblank_seq = g_shm->vblank_seq + 1U;
        PSP_SYNC();
    }

    pspSdkSetK1(k1);
    return 0;
}

static void try_register_vblank_subintr(void)
{
    if (g_vblank_sub_reg || !g_disp_hooked)
        return;

    /*
     * Register sub-intr 31 on VBlank IRQ 30 (unused by the OS, and called after the
     * new framebuffer address took effect). Gives Vita Core 1 a zero-overhead
     * 60 Hz live framebuffer heartbeat with zero ring pushes.
     */
    int rc = sceKernelRegisterSubIntrHandler(30, 31, ge_vblank_subintr, NULL);
    g_shm->dbg_vblank_sub_rc = (u32)rc;
    if (rc >= 0) {
        sceKernelEnableSubIntr(30, 31);
        g_vblank_sub_reg = 1;
    }
    PSP_SYNC();
}

static int ge_bridge_worker_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;

    while (1) {
        SceUInt timeout = 2000; /* 2 ms fallback poll if IRQ coalesced */
        sceKernelWaitSema(g_ge_cb_sema, 1, &timeout);

        if (!g_vblank_sub_reg && g_disp_hooked)
            try_register_vblank_subintr();

        if (g_shm->magic == GXM_GE_SHARED_MAGIC && g_shm->vita_ready != 0U)
            service_vram_bounce();
    }

    return 0;
}

/* ============================================================================
 * Hooked sceGE_Manager Functions
 * ============================================================================ */

static int enqueue_common(const void *list, void *stall, int cbid, PspGeListArgs *arg, int is_head)
{
    int k1 = pspSdkSetK1(0);

    /* Shadow trace mode: submit to real GE AND mirror list into a slot for Vita parser */
    if (is_gxm_trace()) {
        g_hw_state_seeded    = 0;
        s_edram_bounced_mask = 0U;
        int tidx = alloc_list_slot(0);
        if (tidx >= 0) {
            GxmGeListSlot *ts = &g_shm->slots[tidx];
            ts->dlid        = 0U;
            ts->list_addr   = (u32)list;
            ts->stall_addr  = (u32)stall;
            ts->cbid        = -1;
            ts->ctx_addr    = 0U;
            ts->stack_addr  = 0U;
            ts->stack_depth = 0U;
            ts->submit_seq  = g_shm->draw_submit_seq + 1U;
            ts->done_seq    = 0U;
            PSP_SYNC();
            ring_push(GXM_GE_OP_ENQUEUE, (u32)tidx, (u32)list, (u32)stall,
                      0U, 0U, is_head ? GXM_GE_ENQ_FLAG_HEAD : 0U);
        }
        pspSdkSetK1(k1);
        return is_head ? orig_sceGeListEnQueueHead(list, stall, cbid, arg)
                       : orig_sceGeListEnQueue(list, stall, cbid, arg);
    }

    if (!is_gxm_active()) {
        g_hw_state_seeded    = 0;
        s_edram_bounced_mask = 0U;
        pspSdkSetK1(k1);
        return is_head ? orig_sceGeListEnQueueHead(list, stall, cbid, arg)
                       : orig_sceGeListEnQueue(list, stall, cbid, arg);
    }

    /* Seed Vita parser with live hardware GE registers/matrices on first Native list */
    seed_hw_ge_state_once();

    /* Ensure all cached Allegrex display lists, vertices & textures are visible in CDRAM */
    sceKernelDcacheWritebackAll();

    int slot_idx = alloc_list_slot(1);
    if (slot_idx < 0) {
        /* Mode was switched OFF while waiting; fall back cleanly to hardware GE */
        pspSdkSetK1(k1);
        return is_head ? orig_sceGeListEnQueueHead(list, stall, cbid, arg)
                       : orig_sceGeListEnQueue(list, stall, cbid, arg);
    }

    GxmGeListSlot *s = &g_shm->slots[slot_idx];
    u32 flags        = is_head ? GXM_GE_ENQ_FLAG_HEAD : 0U;
    u32 ctx_addr     = 0U,
        stack_addr   = 0U,
        stack_depth  = 0U;

    if (arg != NULL && arg->size >= 8U) {
        if (arg->context != NULL) {
            ctx_addr = (u32)arg->context;
            flags   |= GXM_GE_ENQ_FLAG_HAS_CTX;
        }
        if (arg->size >= 16U && arg->stacks != NULL && arg->numStacks > 0U) {
            stack_addr  = (u32)arg->stacks;
            stack_depth = arg->numStacks;
            flags      |= GXM_GE_ENQ_FLAG_HAS_STACK;
        }
    }

    if (sceKernelIsIntrContext())
        g_shm->dbg_enq_in_intr = g_shm->dbg_enq_in_intr + 1U;

    /* Protect submit_seq + slot population + ring_push from re-entrant GE callbacks */
    u32 intr = sceKernelCpuSuspendIntr();

    u32 submit_seq = g_shm->draw_submit_seq + 1U;
    int dlid       = (int)(GXM_GE_DLID_TAG_VAL | ((submit_seq & 0xFFU) << 8) | (u32)slot_idx);

    s->dlid        = (u32)dlid;
    s->list_addr   = (u32)list;
    s->stall_addr  = (u32)stall;
    s->cbid        = cbid;
    s->ctx_addr    = ctx_addr;
    s->stack_addr  = stack_addr;
    s->stack_depth = stack_depth;
    s->submit_seq  = submit_seq;
    s->done_seq    = 0U;

    PSP_SYNC();
    g_shm->draw_submit_seq    = submit_seq;
    g_shm->disp_set_since_enq = 0U;
    if (g_ge_wake_evf >= 0)
        sceKernelClearEventFlag(g_ge_wake_evf, ~GXM_EVF_DRAW_IDLE);
    ring_push(GXM_GE_OP_ENQUEUE, (u32)slot_idx, (u32)list, (u32)stall,
              (u32)cbid, ctx_addr, flags);

    sceKernelCpuResumeIntr(intr);

    pspSdkSetK1(k1);
    return dlid;
}

static int sceGeListEnQueue_hook(const void *list, void *stall, int cbid, PspGeListArgs *arg)
{
    return enqueue_common(list, stall, cbid, arg, 0);
}

static int sceGeListEnQueueHead_hook(const void *list, void *stall, int cbid, PspGeListArgs *arg)
{
    return enqueue_common(list, stall, cbid, arg, 1);
}

static int sceGeListUpdateStallAddr_hook(int dlid, void *stall)
{
    if (!is_gxm_dlid(dlid))
        return orig_sceGeListUpdateStallAddr(dlid, stall);

    int k1 = pspSdkSetK1(0);
    GxmGeListSlot *s = &g_shm->slots[dlid_to_slot(dlid)];

    if (s->dlid == (u32)dlid) {
        /* The original writes back the D-cache on every call as well */
        sceKernelDcacheWritebackAll();
        /* Lockless single-word uncached write — Vita parser polls stall_addr directly */
        s->stall_addr = (u32)stall;
        PSP_SYNC();
    }

    pspSdkSetK1(k1);
    return 0;
}

static int sceGeListDeQueue_hook(int dlid)
{
    if (!is_gxm_dlid(dlid))
        return orig_sceGeListDeQueue(dlid);

    int k1 = pspSdkSetK1(0);
    u32 idx = dlid_to_slot(dlid);

    ring_push(GXM_GE_OP_DEQUEUE, idx, 0U, 0U, 0U, 0U, 0U);
    g_shm->slots[idx].in_use = 0U;
    g_shm->slots[idx].state  = GXM_GE_LIST_CANCEL_DONE;
    PSP_SYNC();

    pspSdkSetK1(k1);
    return 0;
}

static int sceGeListSync_hook(int dlid, int syncType)
{
    if (!is_gxm_dlid(dlid))
        return orig_sceGeListSync(dlid, syncType);

    int k1 = pspSdkSetK1(0);
    GxmGeListSlot *s = &g_shm->slots[dlid_to_slot(dlid)];

    /* If slot was already completed and recycled by a newer dlid, it is DONE */
    if (s->dlid != (u32)dlid) {
        pspSdkSetK1(k1);
        return GXM_GE_LIST_DONE;
    }

    if (syncType == 1) {
        int st = (int)s->state;
        pspSdkSetK1(k1);
        return st;
    }

    if (sceKernelIsIntrContext()) {
        while (s->dlid == (u32)dlid &&
               s->state != GXM_GE_LIST_DONE && s->state != GXM_GE_LIST_CANCEL_DONE) {
            service_vram_bounce();
            __asm__ volatile("nop; nop; nop; nop");
            if (!is_gxm_active())
                break;
        }
    } else {
        u32 intr = sceKernelCpuSuspendIntr();
        g_shm->psp_waiting_sync = g_shm->psp_waiting_sync + 1U;
        PSP_SYNC();
        sceKernelCpuResumeIntr(intr);

        while (s->dlid == (u32)dlid &&
               s->state != GXM_GE_LIST_DONE && s->state != GXM_GE_LIST_CANCEL_DONE) {
            service_vram_bounce();
            if (s->dlid != (u32)dlid ||
                s->state == GXM_GE_LIST_DONE || s->state == GXM_GE_LIST_CANCEL_DONE ||
                !is_gxm_active())
                break;

            if (g_ge_wake_evf >= 0) {
                sceKernelClearEventFlag(g_ge_wake_evf, ~GXM_EVF_LIST_PULSE);
                PSP_SYNC();
                if (s->dlid != (u32)dlid ||
                    s->state == GXM_GE_LIST_DONE || s->state == GXM_GE_LIST_CANCEL_DONE ||
                    !is_gxm_active())
                    break;
            }
            ge_bridge_wait_evf();
        }

        intr = sceKernelCpuSuspendIntr();
        if (g_shm->psp_waiting_sync > 0U)
            g_shm->psp_waiting_sync = g_shm->psp_waiting_sync - 1U;
        PSP_SYNC();
        sceKernelCpuResumeIntr(intr);
    }

    pspSdkSetK1(k1);
    return GXM_GE_LIST_DONE;
}

static int sceGeDrawSync_hook(int syncType)
{
    int k1 = pspSdkSetK1(0);

    if (!is_gxm_active()) {
        pspSdkSetK1(k1);
        return orig_sceGeDrawSync(syncType);
    }

    u32 target = g_shm->draw_submit_seq;

    if (syncType == 1) {
        int st = ((int32_t)(g_shm->draw_done_seq - target) >= 0)
            ? GXM_GE_LIST_DONE
            : GXM_GE_LIST_QUEUED;
        pspSdkSetK1(k1);
        return st;
    }

    if ((int32_t)(g_shm->draw_done_seq - target) >= 0) {
        pspSdkSetK1(k1);
        return GXM_GE_LIST_DONE;
    }

    if (sceKernelIsIntrContext()) {
        while ((int32_t)(g_shm->draw_done_seq - target) < 0) {
            service_vram_bounce();
            __asm__ volatile("nop; nop; nop; nop");
            if (!is_gxm_active())
                break;
        }
    } else {
        u32 intr = sceKernelCpuSuspendIntr();
        g_shm->psp_waiting_sync = g_shm->psp_waiting_sync + 1U;
        PSP_SYNC();
        sceKernelCpuResumeIntr(intr);

        while ((int32_t)(g_shm->draw_done_seq - target) < 0) {
            service_vram_bounce();
            if ((int32_t)(g_shm->draw_done_seq - target) >= 0 || !is_gxm_active())
                break;

            if (g_ge_wake_evf >= 0) {
                sceKernelClearEventFlag(g_ge_wake_evf, ~GXM_EVF_LIST_PULSE);
                PSP_SYNC();
                if ((int32_t)(g_shm->draw_done_seq - target) >= 0 || !is_gxm_active())
                    break;
            }
            ge_bridge_wait_evf();
        }

        intr = sceKernelCpuSuspendIntr();
        if (g_shm->psp_waiting_sync > 0U)
            g_shm->psp_waiting_sync = g_shm->psp_waiting_sync - 1U;
        PSP_SYNC();
        sceKernelCpuResumeIntr(intr);
    }

    pspSdkSetK1(k1);
    return GXM_GE_LIST_DONE;
}

static int sceGeBreak_hook(int mode, PspGeBreakParam *pParam)
{
    int k1 = pspSdkSetK1(0);

    if (!is_gxm_active()) {
        pspSdkSetK1(k1);
        return orig_sceGeBreak(mode, pParam);
    }

    u32 seq = ring_push(GXM_GE_OP_BREAK, (u32)mode, 0U, 0U, 0U, 0U, 0U);
    g_shm->sync_req_seq = seq;
    PSP_SYNC();
    wait_for_sync_seq(seq);

    pspSdkSetK1(k1);
    return 0;
}

static int sceGeContinue_hook(void)
{
    int k1 = pspSdkSetK1(0);

    if (!is_gxm_active()) {
        pspSdkSetK1(k1);
        return orig_sceGeContinue();
    }

    ring_push(GXM_GE_OP_CONTINUE, 0U, 0U, 0U, 0U, 0U, 0U);
    pspSdkSetK1(k1);
    return 0;
}

static int sceGeSaveContext_hook(PspGeContext *ctx)
{
    int k1 = pspSdkSetK1(0);

    if (!is_gxm_active()) {
        pspSdkSetK1(k1);
        return orig_sceGeSaveContext(ctx);
    }

    if (ctx != NULL) {
        /* Flush pending Vita lists & write the context */
        sceKernelDcacheWritebackInvalidateRange((void *)ctx, sizeof(PspGeContext));
        u32 seq = ring_push(GXM_GE_OP_SAVE_CTX, (u32)ctx, 0U, 0U, 0U, 0U, 0U);
        g_shm->sync_req_seq = seq;
        PSP_SYNC();
        wait_for_sync_seq(seq);
        sceKernelDcacheInvalidateRange((void *)ctx, sizeof(PspGeContext));
    }

    pspSdkSetK1(k1);
    return 0;
}

static int sceGeRestoreContext_hook(const PspGeContext *ctx)
{
    int k1 = pspSdkSetK1(0);

    if (!is_gxm_active()) {
        pspSdkSetK1(k1);
        return orig_sceGeRestoreContext(ctx);
    }

    if (ctx != NULL) {
        sceKernelDcacheWritebackRange((void *)ctx, sizeof(PspGeContext));
        u32 seq = ring_push(GXM_GE_OP_RESTORE_CTX, (u32)ctx, 0U, 0U, 0U, 0U, 0U);
        g_shm->sync_req_seq = seq;
        PSP_SYNC();
        wait_for_sync_seq(seq);
    }

    pspSdkSetK1(k1);
    return 0;
}

static u32 sceGeGetCmd_hook(int cmd)
{
    int k1 = pspSdkSetK1(0);

    if (!is_gxm_active() || cmd < 0 || cmd >= 256) {
        pspSdkSetK1(k1);
        return orig_sceGeGetCmd(cmd);
    }

    u32 val = g_shm->ge_regs[cmd];
    pspSdkSetK1(k1);
    return val;
}

static int sceGeGetMtx_hook(int type, void *matrix)
{
    int k1 = pspSdkSetK1(0);

    if (!is_gxm_active() || matrix == NULL || type < 0 || type > 11) {
        pspSdkSetK1(k1);
        return orig_sceGeGetMtx(type, matrix);
    }

    u32 off = 0U, count = 12U;
    if (type < 8) {
        off = (u32)type * 12U;
    } else if (type == 8) {
        off = 96U;              /* world */
    } else if (type == 9) {
        off = 108U;             /* view */
    } else if (type == 10) {
        off = 120U; count = 16U;    /* proj */
    } else {
        off = 136U;             /* tgen */
    }

    u32 *dst = (u32 *)matrix;
    for (u32 i = 0; i < count; ++i)
        dst[i] = (g_shm->ge_mtx[off + i] >> 8) & 0x00FFFFFFU;

    pspSdkSetK1(k1);
    return 0;
}

static int sceGeEdramSetAddrTranslation_hook(int width)
{
    int k1 = pspSdkSetK1(0);

    if (g_shm->magic == GXM_GE_SHARED_MAGIC) {
        g_shm->edram_addr_trans = (u32)width;
        if (is_gxm_active())
            ring_push(GXM_GE_OP_EDRAM_TRANS, (u32)width, 0U, 0U, 0U, 0U, 0U);
    }

    pspSdkSetK1(k1);
    return orig_sceGeEdramSetAddrTranslation(width);
}

static int sceGeSetCallback_hook(PspGeCallbackData *cb)
{
    int has_sig = 0, has_fin = 0;
    if ((u32)cb >= 0x08800000U && (u32)cb < 0x0C000000U) {
        has_sig = (cb->signal_func != NULL) ? 1 : 0;
        has_fin = (cb->finish_func != NULL) ? 1 : 0;
    } else {
        has_sig = 1;
        has_fin = 1;
    }
    int cbid = orig_sceGeSetCallback(cb);

    if (cbid >= 0 && cbid < 16) {
        int k1 = pspSdkSetK1(0);
        if (g_shm->magic == GXM_GE_SHARED_MAGIC) {
            u32 bit = 1U << (u32)cbid;
            if (has_sig) g_shm->cb_has_signal_mask |= bit;
            else         g_shm->cb_has_signal_mask &= ~bit;
            if (has_fin) g_shm->cb_has_finish_mask |= bit;
            else         g_shm->cb_has_finish_mask &= ~bit;
            g_shm->cb_tracking_ready = 1U;
            PSP_SYNC();
        }
        pspSdkSetK1(k1);
    }
    return cbid;
}

static int sceGeUnsetCallback_hook(int cbid)
{
    int ret = orig_sceGeUnsetCallback(cbid);

    if (ret >= 0 && cbid >= 0 && cbid < 16) {
        int k1 = pspSdkSetK1(0);
        if (g_shm->magic == GXM_GE_SHARED_MAGIC) {
            u32 bit = 1U << (u32)cbid;
            g_shm->cb_has_signal_mask &= ~bit;
            g_shm->cb_has_finish_mask &= ~bit;
            PSP_SYNC();
        }
        pspSdkSetK1(k1);
    }
    return ret;
}

/* ============================================================================
 * Hooked sceDisplay & sceDmacMemcpy
 * ============================================================================ */

static int display_set_fb_common(int (*orig_fn)(void *, int, int, int),
                                 void *topaddr, int bufferwidth, int pixelformat, int sync)
{
    int k1 = pspSdkSetK1(0);

    if (g_shm->magic == GXM_GE_SHARED_MAGIC && g_shm->vita_ready != 0U) {
        g_shm->disp_topaddr       = (u32)topaddr;
        g_shm->disp_stride        = (u32)bufferwidth;
        g_shm->disp_fmt           = (u32)pixelformat;
        g_shm->disp_set_since_enq = 1U;
        PSP_SYNC();
        g_shm->disp_seq           = g_shm->disp_seq + 1U;
        PSP_SYNC();

        if (g_shm->mode != GXM_GE_MODE_OFF) {
            ring_push(GXM_GE_OP_DISPLAY_SET_FB,
                      (u32)topaddr, (u32)bufferwidth, (u32)pixelformat, (u32)sync, 0U, 0U);
        }
    }

    pspSdkSetK1(k1);
    return orig_fn(topaddr, bufferwidth, pixelformat, sync);
}

static int sceDisplaySetFrameBuf_hook(void *topaddr, int bufferwidth, int pixelformat, int sync)
{
    return display_set_fb_common(orig_sceDisplaySetFrameBuf, topaddr, bufferwidth, pixelformat, sync);
}

static int sceDisplaySetMode_hook(int mode, int width, int height)
{
    int k1 = pspSdkSetK1(0);

    if (g_shm->magic == GXM_GE_SHARED_MAGIC) {
        g_shm->disp_width  = (u32)width;
        g_shm->disp_height = (u32)height;
        if (g_shm->vita_ready != 0U && g_shm->mode != GXM_GE_MODE_OFF)
            ring_push(GXM_GE_OP_DISPLAY_SET_MODE, (u32)mode, (u32)width, (u32)height, 0U, 0U, 0U);
    }

    pspSdkSetK1(k1);
    return orig_sceDisplaySetMode(mode, width, height);
}

static int dmac_memcpy_common(int (*orig_fn)(void *, const void *, SceSize),
                              void *dst, const void *src, SceSize size)
{
    int k1 = pspSdkSetK1(0);

    if (size > 0U && is_edram_ptr(dst))
        mark_edram_dirty_range((u32)dst, (u32)size);

    if (is_gxm_active() && size > 0U) {
        int dst_vram = is_edram_ptr(dst);
        int src_vram = is_edram_ptr(src);

        if (dst_vram && !src_vram) {
            /* CPU RAM -> VRAM: Vita reads src zero-copy from CDRAM */
            sceKernelDcacheWritebackRange((void *)src, size);
            ring_push(GXM_GE_OP_DMAC_TO_VRAM, (u32)dst, (u32)src, (u32)size, 0U, 0U, 0U);
        } else if (!dst_vram && src_vram) {
            /* VRAM -> CPU RAM: Vita downscales/copies into dst in CDRAM */
            sceKernelDcacheWritebackInvalidateRange(dst, size);
            u32 seq = ring_push(GXM_GE_OP_DMAC_FROM_VRAM, (u32)dst, (u32)src, (u32)size, 0U, 0U, 0U);
            g_shm->sync_req_seq = seq;
            PSP_SYNC();
            wait_for_sync_seq(seq);
            sceKernelDcacheInvalidateRange(dst, size);
            pspSdkSetK1(k1);
            return 0;
        }
    }

    pspSdkSetK1(k1);
    return orig_fn(dst, src, size);
}

static int sceDmacMemcpy_hook(void *dst, const void *src, SceSize size)
{
    return dmac_memcpy_common(orig_sceDmacMemcpy, dst, src, size);
}

/* ============================================================================
 * Module Hook Installation
 * ============================================================================ */

static void hook_ge_module(SceModule *mod)
{
    if (g_ge_hooked || mod == NULL)
        return;

    /*
     * Patch sceGe_user syscall entries directly (zero instruction mutation
     * inside sceGE_Manager -> 100% immune to PC-relative prologue branches
     * in sceGeGetCmd/sceGeGetMtx/sceGeSaveContext/sceGeRestoreContext).
     */
    u32 fn;
#define HOOK_GE_USER(nid, hook_fn, orig_ptr) \
    do { \
        fn = sctrlHENFindFunctionInMod(mod, "sceGe_user", (nid)); \
        if (fn != 0U) { \
            (orig_ptr) = (void *)fn; \
            sctrlHENPatchSyscall((void *)fn, (void *)(hook_fn)); \
        } \
    } while (0)

    HOOK_GE_USER(0xAB49E76AU, sceGeListEnQueue_hook,            orig_sceGeListEnQueue);
    HOOK_GE_USER(0x1C0D95A6U, sceGeListEnQueueHead_hook,        orig_sceGeListEnQueueHead);
    HOOK_GE_USER(0x5FB86AB0U, sceGeListDeQueue_hook,            orig_sceGeListDeQueue);
    HOOK_GE_USER(0xE0D68148U, sceGeListUpdateStallAddr_hook,    orig_sceGeListUpdateStallAddr);
    HOOK_GE_USER(0x03444EB4U, sceGeListSync_hook,               orig_sceGeListSync);
    HOOK_GE_USER(0xB287BD61U, sceGeDrawSync_hook,               orig_sceGeDrawSync);
    HOOK_GE_USER(0xB448EC0DU, sceGeBreak_hook,                  orig_sceGeBreak);
    HOOK_GE_USER(0x4C06E472U, sceGeContinue_hook,               orig_sceGeContinue);
    HOOK_GE_USER(0x438A385AU, sceGeSaveContext_hook,            orig_sceGeSaveContext);
    HOOK_GE_USER(0x0BF608FBU, sceGeRestoreContext_hook,         orig_sceGeRestoreContext);
    HOOK_GE_USER(0xDC93CFEFU, sceGeGetCmd_hook,                 orig_sceGeGetCmd);
    HOOK_GE_USER(0x57C8945BU, sceGeGetMtx_hook,                 orig_sceGeGetMtx);
    HOOK_GE_USER(0xB77905EAU, sceGeEdramSetAddrTranslation_hook, orig_sceGeEdramSetAddrTranslation);
    HOOK_GE_USER(0xA4FC06A4U, sceGeSetCallback_hook,            orig_sceGeSetCallback);
    HOOK_GE_USER(0x05DB22CEU, sceGeUnsetCallback_hook,          orig_sceGeUnsetCallback);

#undef HOOK_GE_USER

    /* Resolve kernel-only sceGe_driver exports for hardware GE register/matrix seeding */
    fn = sctrlHENFindFunctionInMod(mod, "sceGe_driver", 0xE6EE2394U);
    if (fn == 0U)
        fn = sctrlHENFindFunctionInMod(mod, "sceGe_driver", 0xEA35519FU);
    if (fn == 0U)
        fn = sctrlHENFindFunctionInMod(mod, "sceGe_driver", 0xDC93CFEFU);
    drv_sceGeGetCmd = (void *)fn;

    fn = sctrlHENFindFunctionInMod(mod, "sceGe_driver", 0x95D0CDC2U);
    if (fn == 0U)
        fn = sctrlHENFindFunctionInMod(mod, "sceGe_driver", 0xA0FC93DAU);
    if (fn == 0U)
        fn = sctrlHENFindFunctionInMod(mod, "sceGe_driver", 0x57C8945BU);
    drv_sceGeGetMtx = (void *)fn;

    g_ge_hooked = 1;
    sctrlFlushCache();
}

static void hook_display_module(SceModule *mod)
{
    if (g_disp_hooked || mod == NULL)
        return;

    u32 fb_user   = sctrlHENFindFunctionInMod(mod, "sceDisplay", 0x289D82FEU);
    u32 mode_fn   = sctrlHENFindFunctionInMod(mod, "sceDisplay", 0x0E20F177U);
    u32 get_fb_fn = sctrlHENFindFunctionInMod(mod, "sceDisplay", 0xEEDA2E54U);

    if (fb_user != 0U) {
        orig_sceDisplaySetFrameBuf = (void *)fb_user;
        sctrlHENPatchSyscall((void *)fb_user, (void *)sceDisplaySetFrameBuf_hook);
    }
    if (mode_fn != 0U) {
        orig_sceDisplaySetMode = (void *)mode_fn;
        sctrlHENPatchSyscall((void *)mode_fn, (void *)sceDisplaySetMode_hook);
    }
    if (get_fb_fn != 0U)
        orig_sceDisplayGetFrameBuf = (void *)get_fb_fn;

    /* sceDisplayGetForegroundLevel of the PspEmu firmware */
    drv_sceDisplayGetForegroundLevel =
        (void *)sctrlHENFindFunctionInMod(mod, "sceDisplay_driver", 0x8059136AU);

    g_shm->dbg_disp_hook_fb = fb_user;
    g_disp_hooked = 1;
    sctrlFlushCache();
}

static void hook_dmac_module(SceModule *mod)
{
    if (g_dmac_hooked || mod == NULL)
        return;

    u32 d_user = sctrlHENFindFunctionInMod(mod, "sceDmac", 0x617F3FE6U);
    if (d_user != 0U) {
        orig_sceDmacMemcpy = (void *)d_user;
        sctrlHENPatchSyscall((void *)d_user, (void *)sceDmacMemcpy_hook);
    }

    g_dmac_hooked = 1;
    sctrlFlushCache();
}

void patchGeBridgeModules(SceModule *mod)
{
    if (mod == NULL)
        return;

    if (strcmp(mod->modname, "sceGE_Manager") == 0)
        hook_ge_module(mod);
    else if (strcmp(mod->modname, "sceDisplay_Service") == 0)
        hook_display_module(mod);
    else if (strcmp(mod->modname, "sceLowIO_Driver") == 0)
        hook_dmac_module(mod);
}

void initGeBridge(void)
{
    /* Preserve Vita-written mode & vita_ready across PSP game reboots! */
    if (g_shm->magic != GXM_GE_SHARED_MAGIC || g_shm->version != GXM_GE_SHARED_VERSION) {
        memset(g_shm, 0, sizeof(*g_shm));
        g_shm->magic   = GXM_GE_SHARED_MAGIC;
        g_shm->version = GXM_GE_SHARED_VERSION;
    } else {
        /* Reset per-boot queue state while keeping Vita's mode & vita_ready intact */
        g_shm->ring_write      = 0U;
        g_shm->ring_read       = 0U;
        g_shm->draw_submit_seq = 0U;
        g_shm->draw_done_seq   = 0U;
        g_shm->sync_req_seq    = 0U;
        g_shm->sync_ack_seq    = 0U;
        g_shm->vram_req_seq    = 0U;
        g_shm->vram_ack_seq    = 0U;
        g_shm->cb_write        = 0U;
        g_shm->cb_read         = 0U;
        g_shm->irq_pending     = 0U;
        g_shm->cb_has_signal_mask = 0U;
        g_shm->cb_has_finish_mask = 0U;
        g_shm->cb_tracking_ready  = 1U;
        memset((void *)g_shm->slots, 0, sizeof(g_shm->slots));
    }

    g_shm->cb_tracking_ready  = 1U;
    g_shm->disp_width         = 480U;
    g_shm->disp_height        = 272U;
    g_shm->vram_dirty_mask    = 0xFFFFFFFFU;
    g_shm->disp_set_since_enq = 0U;
    g_shm->psp_waiting_sync   = 0U;
    g_shm->dbg_stage        = 0U;
    g_shm->dbg_sub          = 0U;
    g_shm->dbg_arg          = 0U;
    g_shm->dbg_pc           = 0U;
    g_shm->dbg_intr_epc     = 0U;
    g_shm->dbg_intr_status  = 0U;
    g_shm->dbg_intr_depth   = 0U;
    g_shm->dbg_user_depth   = 0U;
    g_shm->dbg_enq_in_intr  = 0U;
    g_shm->dbg_exc_hit      = 0U;
    g_shm->dbg_exc_cause    = 0U;
    g_shm->dbg_exc_epc      = 0U;
    g_shm->dbg_exc_badva    = 0U;
    g_shm->dbg_exc_status   = 0U;
    g_shm->dbg_exc_sp       = 0U;
    g_shm->dbg_exc_ra       = 0U;
    g_shm->dbg_bad_usp        = 0U;
    g_shm->dbg_bad_c14        = 0U;
    g_shm->dbg_bad_usp_cnt    = 0U;
    g_shm->live_fb_topaddr    = 0U;
    g_shm->live_fb_stride     = 0U;
    g_shm->live_fb_fmt        = 0U;
    g_shm->dbg_vblank_sub_rc  = 0xFFFFFFFFU;
    g_shm->dbg_disp_hook_fb   = 0U;
    g_shm->system_screen      = 0U;
    g_shm->seed_flags         = 0U;
    g_shm->psp_sdk_ver        = sceKernelGetCompiledSdkVersion();
    g_shm->boot_gen        += 1U;
    PSP_SYNC();

    /* Resolve InterruptManagerForKernel::CallSubIntrHandler, GetUserIntrStack & SetIntrLevel */
    _sceKernelCallSubIntrHandler = (void *)sctrlHENFindFunction(
        "sceInterruptManager", "InterruptManagerForKernel", 0x0C5F7AE3U
    );
    _sceKernelGetUserIntrStack = (void *)sctrlHENFindFunction(
        "sceInterruptManager", "InterruptManagerForKernel", 0xCD36EB65U
    );
    _sceKernelSetIntrLevel = (void *)sctrlHENFindFunction(
        "sceInterruptManager", "InterruptManagerForKernel", 0xB941600EU
    );

    /*
     *   Allegrex IRQ priority has Level 0 = highest, Level 3 = lowest.
     *   Every module invoking user-mode interrupt handlers (GE IRQ 25,
     *   VBlank IRQ 30, SysTimer IRQ 15) MUST run at Level 2 so no Level-2
     *   IRQ can preempt a user callback during a kernel syscall (which
     *   otherwise causes sceKernelGetUserIntrStack() to return a kernel $sp
     *   and triggers an immediate user-mode AdES fault!).
     *   Raise Kermit IRQ 0x1F from Level 3 -> Level 2 to match GE IRQ 25.
     */
    if (_sceKernelSetIntrLevel != NULL) {
        g_shm->dbg_kermit_lvl = (u32)_sceKernelSetIntrLevel(0x1F, 2);
    } else {
        g_shm->dbg_kermit_lvl = 0xDEADBEEFU;
    }
    PSP_SYNC();

#ifdef GXM_GE_CATCH_EXCEPTIONS
    /* Register default Allegrex exception catcher so any unhandled CPU fault logs immediately */
    int (*reg_def_exc)(void *) = (void *)sctrlHENFindFunction(
        "sceExceptionManager", "ExceptionManagerForKernel", 0x0A998599U
    );
    if (reg_def_exc != NULL) {
        reg_def_exc((void *)ge_bridge_default_exc_handler);
        sctrlFlushCache();
    }
#endif

    /* Hook any target modules already loaded before Pentazemin started */
    hook_ge_module((SceModule *)sceKernelFindModuleByName("sceGE_Manager"));
    hook_display_module((SceModule *)sceKernelFindModuleByName("sceDisplay_Service"));
    hook_dmac_module((SceModule *)sceKernelFindModuleByName("sceLowIO_Driver"));

    g_ge_wake_evf = sceKernelCreateEventFlag("GxmGeWakeEvf", 0x200U /* PSP_EVENT_WAITMULTIPLE */, 0, NULL);
    g_ge_cb_sema  = sceKernelCreateSema("GxmGeCbSema", 0, 0, 16, NULL);

    sceKermitRegisterVirtualIntrHandler(GXM_GE_VIRTUAL_INTR, ge_bridge_virtual_intr);

    SceUID thid = sceKernelCreateThread("GxmGeBridgeCb", ge_bridge_worker_thread, 0x11, 0x4000, 0, NULL);
    if (thid >= 0)
        sceKernelStartThread(thid, 0, NULL);

    g_shm->psp_ready = 1U;
    PSP_SYNC();
}
