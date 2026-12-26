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
 * Save-state support for the GXM GE renderer.
 *
 * The display-list ring and slots live in PSP RAM and travel with it, but a list is often
 * suspended half way, waiting for the game to append commands. The registers, matrices, CLUT,
 * call stack and queue needed to continue it exist only here, and so do the eDRAM pages that
 * GE block transfers wrote (the real eDRAM never sees those).
 *
 * The worker parks between lists while RAM is copied or replaced, then resumes from the
 * restored snapshot.
 */

#include <string.h>

#include <psp2/kernel/processmgr.h>

#include "ge_internal.h"

#define GE_STATE_MAGIC          0x31534547U /* "GES1" */
#define GE_STATE_PARK_TIMEOUT   3000000ULL

typedef struct {
    uint32_t magic;
    uint32_t list_queue_len;
    uint32_t list_queue[GXM_GE_MAX_LISTS];
    uint8_t  slot_started[GXM_GE_MAX_LISTS];
    uint32_t vram_xstart_pages;
    uint32_t max_finished_seq;
    uint32_t saved_ctx_slot;
    int      saved_ctx_valid;
    GeState  ge;
    GeState  saved_ctx;
} GeStateSnapshot;

static GeStateSnapshot s_snap;

/* ---- Worker side ---- */

/* Finish everything in flight so that no other core touches PSP RAM */
static void ge_state_settle(GxmGeCtx *c)
{
    if (c->gpu_ready) {
        geParserFlushBatch(c);
        geVjobDrain(c);
        geVfbEndScene(c);
        sceGxmFinish(c->gxm);
    }
    if (c->ge.clut_raw_pending)
        geClutMaterialize(c, &c->ge);
    geInvalidateCachedPspRam(c);
    geParserSyncShadowToShm(c);
}

static void ge_state_capture(GxmGeCtx *c)
{
    s_snap.magic             = GE_STATE_MAGIC;
    s_snap.list_queue_len    = c->list_queue_len;
    s_snap.vram_xstart_pages = c->vram_xstart_pages;
    s_snap.max_finished_seq  = c->max_finished_seq;
    s_snap.saved_ctx_slot    = c->saved_ctx_slot;
    s_snap.saved_ctx_valid   = c->saved_ctx_valid;
    s_snap.ge                = c->ge;
    s_snap.saved_ctx         = c->saved_ctx;
    memcpy(s_snap.list_queue, c->list_queue, sizeof(s_snap.list_queue));
    memcpy(s_snap.slot_started, c->slot_started, sizeof(s_snap.slot_started));
}

/* Drop what was derived from the RAM, eDRAM or textures of another moment */
static void ge_state_forget_caches(GeState *ge, uint32_t tex_flush_gen)
{
    for (uint32_t i = 0; i < GE_MAX_CALL_DEPTH; ++i) {
        ge->call_frames[i].ptr = NULL;
        ge->call_frames[i].end = NULL;
    }
    memset(ge->clut_src_cache, 0, sizeof(ge->clut_src_cache));
    ge->clut_val_epoch    = 0xFFFFFFFFU;
    ge->clut_vram_epoch   = 1U;
    ge->tex_flush_gen     = tex_flush_gen;
    ge->world_view_dirty  = 1;
    ge->mvp_dirty         = 1;
    ge->light_cache_dirty = 1;
    ge->light_full_dirty  = 1;
    ge->mat_cache_dirty   = 1;
    ge->env_cache_dirty   = 1;
    ge->bone_dirty_mask   = 0xFFU;
    ge->bone_in_vjob_mask = 0U;
    ge->vuni_mtx_gen++;
    ge->vuni_reg_gen++;
}

static int ge_state_snapshot_usable(void)
{
    return s_snap.magic == GE_STATE_MAGIC && s_snap.list_queue_len <= GXM_GE_MAX_LISTS &&
           s_snap.ge.call_depth <= GE_MAX_CALL_DEPTH;
}

/* PSP RAM now belongs to another moment: bring the worker in line with it */
static void ge_state_adopt(GxmGeCtx *c, int have_snapshot)
{
    GxmGeShared *s         = c->shm;
    uint32_t     flush_gen = c->ge.tex_flush_gen + 1U;

    c->present_valid = 0;

    if (s->magic != GXM_GE_SHARED_MAGIC || s->version != GXM_GE_SHARED_VERSION) {
        /* Saved by a build without this renderer: nothing on the PSP side talks to us */
        memset((void *)s, 0, sizeof(*s));
        s->magic   = GXM_GE_SHARED_MAGIC;
        s->version = GXM_GE_SHARED_VERSION;
    }
    s->vita_ready    = 1U;
    c->last_boot_gen = s->boot_gen;

    if (s->mode != GXM_GE_MODE_NATIVE || !c->gpu_ready) {
        /* The regular mode switch takes it from here */
        s->mode           = GXM_GE_MODE_OFF;
        s->ring_read      = s->ring_write;
        c->list_queue_len = 0U;
        __sync_synchronize();
        return;
    }

    geNativeReset(c);
    if (have_snapshot && ge_state_snapshot_usable()) {
        c->ge                = s_snap.ge;
        c->saved_ctx         = s_snap.saved_ctx;
        c->saved_ctx_slot    = s_snap.saved_ctx_slot;
        c->saved_ctx_valid   = s_snap.saved_ctx_valid;
        c->max_finished_seq  = s_snap.max_finished_seq;
        c->list_queue_len    = s_snap.list_queue_len;
        c->vram_xstart_pages = s_snap.vram_xstart_pages;
        c->vram_shadow_valid = s_snap.vram_xstart_pages;
        c->vram_page_valid   = s_snap.vram_xstart_pages;
        memcpy(c->list_queue, s_snap.list_queue, sizeof(c->list_queue));
        memcpy(c->slot_started, s_snap.slot_started, sizeof(c->slot_started));
        ge_state_forget_caches(&c->saved_ctx, flush_gen);
    } else {
        /* Unfinished lists cannot be continued: release them so the game is not left waiting */
        geNativeDropLists(c);
        s->seed_flags = 3U;
        geParserSeedFromShm(c);
    }
    ge_state_forget_caches(&c->ge, flush_gen);
    geNativeStart(c);
    __sync_synchronize();
}

void geStateParkPoint(GxmGeCtx *c)
{
    if (!c->state_park_req)
        return;

    if (c->state_want_gpu)
        geInitGpuLazy(c);
    ge_state_settle(c);
    ge_state_capture(c);
    __sync_synchronize();

    c->state_parked = 1;
    while (c->state_park_req && c->running)
        sceKernelDelayThread(1000);
    __sync_synchronize();

    if (c->state_result != GXM_GE_STATE_KEPT)
        ge_state_adopt(c, c->state_result == GXM_GE_STATE_RESTORED);

    /* An interrupt raised while the PSP was suspended is lost: allow the next one */
    c->shm->irq_pending = 0U;
    __sync_synchronize();
    geBootLog("[gxm_ge] state: result=%d mode=%u queue=%u ring=%u/%u cb=%u/%u\n",
              c->state_result, (unsigned)c->shm->mode, (unsigned)c->list_queue_len,
              (unsigned)c->shm->ring_read, (unsigned)c->shm->ring_write,
              (unsigned)c->shm->cb_read, (unsigned)c->shm->cb_write);

    c->state_parked = 0;
}

/* ---- Save-state side ---- */

int gxmGeStatePark(int want_gpu)
{
    GxmGeCtx *c = &g_ge_ctx;

    if (!c->initialized)
        return 0;

    c->state_result   = GXM_GE_STATE_KEPT;
    c->state_want_gpu = want_gpu;
    __sync_synchronize();
    c->state_park_req = 1;

    uint64_t t0 = sceKernelGetProcessTimeWide();
    while (!c->state_parked) {
        if ((sceKernelGetProcessTimeWide() - t0) > GE_STATE_PARK_TIMEOUT)
            return -1;
        sceKernelDelayThread(1000);
    }
    return 0;
}

int gxmGeStateGetBlocks(GxmGeStateBlock blocks[GXM_GE_STATE_BLOCKS])
{
    GxmGeCtx *c = &g_ge_ctx;

    if (!c->initialized || !c->state_parked || !c->gpu_ready || c->vram_shadow == NULL)
        return 0;

    blocks[0].data = &s_snap;
    blocks[0].size = sizeof(s_snap);
    blocks[1].data = c->vram_shadow;
    blocks[1].size = PSP_VRAM_SIZE;
    return GXM_GE_STATE_BLOCKS;
}

void gxmGeStateResume(int result)
{
    GxmGeCtx *c = &g_ge_ctx;

    if (!c->initialized || !c->state_park_req)
        return;

    c->state_result = result;
    __sync_synchronize();
    c->state_park_req = 0;

    /* The PSP must not run before its shared memory is consistent again */
    while (c->state_parked)
        sceKernelDelayThread(500);
}
