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
 * Virtual Framebuffer Manager (960x544 Main FBs + 2x RTTs + DF32_S8 Depth Pool).
 *
 * Replaces direct ARM access to the hardware-locked 2 MiB Tachyon eDRAM with
 * full 32-bit 2x resolution SceGxmColorSurfaces tracked by PSP VRAM offset:
 *   - Pools SceGxmRenderTarget objects strictly by (w, h) (max 24, well under 48).
 *   - Allocates surfaces in reclaimed CDRAM first, spilling cleanly to LPDDR.
 *   - Preserves depth/stencil across mid-frame RTT switches via FORCE_LOAD/STORE.
 *   - Handles XSTART & DMAC RAM<->VRAM transfers (including hardware 1.2ms
 *     sceGxmTransferDownscale for 960x544 -> 480x272 readbacks).
 *   - Publishes double-buffered 960x544 presentation textures for AdrenalineDraw.
 */

#include <psp2/kernel/processmgr.h>
#include "ge_internal.h"
#include "ge_debug.h"

/* ---- Pixel Format Conversion Helpers (PSP PSM <-> ABGR8888) ---- */

static inline uint32_t psp_5650_to_8888(uint16_t p)
{
    uint32_t r = (p & 0x1FU);
    uint32_t g = (p >> 5) & 0x3FU;
    uint32_t b = (p >> 11) & 0x1FU;
    r = (r << 3) | (r >> 2);
    g = (g << 2) | (g >> 4);
    b = (b << 3) | (b >> 2);
    return 0xFF000000U | (b << 16) | (g << 8) | r;
}

static inline uint32_t psp_5551_to_8888(uint16_t p)
{
    uint32_t r = (p & 0x1FU);
    uint32_t g = (p >> 5) & 0x1FU;
    uint32_t b = (p >> 10) & 0x1FU;
    uint32_t a = (p >> 15) ? 0xFFU : 0x00U;
    r = (r << 3) | (r >> 2);
    g = (g << 3) | (g >> 2);
    b = (b << 3) | (b >> 2);
    return (a << 24) | (b << 16) | (g << 8) | r;
}

static inline uint32_t psp_4444_to_8888(uint16_t p)
{
    uint32_t r = (p & 0x0FU) * 0x11U;
    uint32_t g = ((p >> 4) & 0x0FU) * 0x11U;
    uint32_t b = ((p >> 8) & 0x0FU) * 0x11U;
    uint32_t a = ((p >> 12) & 0x0FU) * 0x11U;
    return (a << 24) | (b << 16) | (g << 8) | r;
}

static inline uint16_t psp_8888_to_5650(uint32_t c)
{
    uint32_t r = (c >>  3) & 0x1FU;
    uint32_t g = (c >> 10) & 0x3FU;
    uint32_t b = (c >> 19) & 0x1FU;
    return (uint16_t)(r | (g << 5) | (b << 11));
}

static inline uint16_t psp_8888_to_5551(uint32_t c)
{
    uint32_t r = (c >>  3) & 0x1FU;
    uint32_t g = (c >> 11) & 0x1FU;
    uint32_t b = (c >> 19) & 0x1FU;
    uint32_t a = (c >> 31) & 0x01U;
    return (uint16_t)(r | (g << 5) | (b << 10) | (a << 15));
}

static inline uint16_t psp_8888_to_4444(uint32_t c)
{
    uint32_t r = (c >>  4) & 0x0FU;
    uint32_t g = (c >> 12) & 0x0FU;
    uint32_t b = (c >> 20) & 0x0FU;
    uint32_t a = (c >> 28) & 0x0FU;
    return (uint16_t)(r | (g << 4) | (b << 8) | (a << 12));
}

/* ---- RenderTarget Pool ---- */

static int reclaim_idle_buffer(GxmGeCtx *c);

static GeRtEntry *rt_pool_get(GxmGeCtx *c, uint32_t w, uint32_t h)
{
    for (uint32_t i = 0; i < GE_MAX_RTS; ++i) {
        if (c->rts[i].in_use && c->rts[i].w == w && c->rts[i].h == h)
            return &c->rts[i];
    }

    for (uint32_t i = 0; i < GE_MAX_RTS; ++i) {
        if (c->rts[i].in_use)
            continue;

        SceGxmRenderTargetParams rp;
        sceClibMemset(&rp, 0, sizeof(rp));
        rp.width           = (uint16_t)w;
        rp.height          = (uint16_t)h;
        rp.scenesPerFrame  = (w == GE_NATIVE_W && h == GE_NATIVE_H) ? 8 : 2;
        rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rp.driverMemBlock  = -1;

        int err;
        do {
            err = sceGxmCreateRenderTarget(&rp, &c->rts[i].rt);
        } while (err < 0 && reclaim_idle_buffer(c));
        if (err < 0) {
            static int s_rt_err = 0;
            if (s_rt_err < 8) {
                geBootLog("[gxm_vfb] FAIL rt_pool_get rc=0x%08X %ux%u\n",
                          (unsigned)err, (unsigned)w, (unsigned)h);
                s_rt_err++;
            }
            return NULL;
        }

        c->rts[i].in_use = 1;
        c->rts[i].w      = w;
        c->rts[i].h      = h;
        return &c->rts[i];
    }

    static int s_rt_full = 0;
    if (s_rt_full < 4) {
        geBootLog("[gxm_vfb] FAIL rt_pool_get FULL %ux%u\n", (unsigned)w, (unsigned)h);
        s_rt_full++;
    }
    return NULL;
}

/* ---- Depth/Stencil Surface Pool ---- */

GeDepthBuf *geDepthFind(GxmGeCtx *c, uint32_t zbp_off)
{
    if (c->cur_depth != NULL && c->cur_depth->zbp_off == zbp_off)
        return c->cur_depth;
    for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i) {
        if (c->depths[i].in_use && c->depths[i].zbp_off == zbp_off)
            return &c->depths[i];
    }
    return NULL;
}

static void vfb_release(GxmGeCtx *c, GeVfb *v);

/*
 * Give back the buffer that has gone unused the longest, for when memory runs out. Games
 * switch sets: GTA: Vice City Stories' pause menu has its own colour and depth buffers, and
 * found no room for them next to the ones left over from the street.
 */
static int reclaim_idle_buffer(GxmGeCtx *c)
{
    /* Render targets no buffer uses any more, e.g. from windows that grew step by step */
    for (uint32_t i = 0; i < GE_MAX_RTS; ++i) {
        GeRtEntry *rt = &c->rts[i];
        int        used = (rt == c->present_rt);
        for (uint32_t k = 0; k < GE_MAX_VFBS && !used; ++k)
            used = c->vfbs[k].in_use && c->vfbs[k].rt_entry == rt;
        if (!rt->in_use || used || rt == c->rt_keep)
            continue;
        geVfbEndSceneSubmit(c);
        sceGxmFinish(c->gxm);
        sceGxmDestroyRenderTarget(rt->rt);
        rt->rt     = NULL;
        rt->in_use = 0;
        return 1;
    }

    uint32_t    now    = c->frame_no;
    uint32_t    oldest = GE_IDLE_BUFFER_FRAMES;
    GeVfb      *v_pick = NULL;
    GeDepthBuf *d_pick = NULL;

    for (uint32_t i = 0; i < GE_MAX_VFBS; ++i) {
        GeVfb   *v    = &c->vfbs[i];
        uint32_t used = (v->sampled_frame > v->last_draw_frame) ? v->sampled_frame : v->last_draw_frame;
        if (!v->in_use || v == c->cur_vfb || (int32_t)(now - used) <= (int32_t)oldest ||
            v->vram_off == (c->last_disp_top & PSP_VRAM_MASK))
            continue;
        oldest = now - used;
        v_pick = v;
    }
    for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i) {
        GeDepthBuf *d = &c->depths[i];
        if (!d->in_use || d == c->cur_depth || (int32_t)(now - d->last_frame) <= (int32_t)oldest)
            continue;
        oldest = now - d->last_frame;
        d_pick = d;
    }

    if (d_pick != NULL) {
        geVfbEndSceneSubmit(c);
        sceGxmFinish(c->gxm);
        geGpuFree(d_pick->mem_uid, d_pick->mem);
        d_pick->in_use  = 0;
        d_pick->mem_uid = -1;
        d_pick->mem     = NULL;
        return 1;
    }
    if (v_pick != NULL) {
        vfb_release(c, v_pick);
        return 1;
    }
    return 0;
}

static void ram_copy_free(GeRamCopy *r);
static void lookup_pic_free(GeLookupPic *p);

static void self_copy_free(GxmGeCtx *c)
{
    GeSelfCopy *s = &c->self;
    if (s->mem == NULL)
        return;
    geGpuFree(s->uid, s->mem);
    s->mem   = NULL;
    s->uid   = -1;
    s->valid = 0;
}

/*
 * Give back depth buffers of screens left a while ago (e.g. a pause menu), so that system
 * dialogs find room in the crowded address window. Their contents are never needed again:
 * unlike colour, depth is always cleared before a screen is drawn anew.
 */
static void trim_depth_buffers(GxmGeCtx *c)
{
    if ((c->frame_no & 63U) != 0U)
        return;
    if (c->self.mem != NULL && (int32_t)(c->frame_no - c->self.last_frame) >= GE_TRIM_FRAMES) {
        geVfbEndScene(c);
        sceGxmFinish(c->gxm);
        self_copy_free(c);
    }
    for (uint32_t i = 0; i < GE_RAM_COPIES; ++i) {
        GeRamCopy *r = &c->ram_copies[i];
        if (r->mem == NULL || (int32_t)(c->frame_no - r->last_frame) < GE_TRIM_FRAMES)
            continue;
        geVfbEndScene(c);
        sceGxmFinish(c->gxm);
        ram_copy_free(r);
    }
    for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i) {
        GeDepthBuf *d = &c->depths[i];
        if (!d->in_use || d == c->cur_depth || (int32_t)(c->frame_no - d->last_frame) < GE_TRIM_FRAMES)
            continue;
        geVfbEndScene(c);
        sceGxmFinish(c->gxm);
        geGpuFree(d->mem_uid, d->mem);
        d->in_use  = 0;
        d->mem_uid = -1;
        d->mem     = NULL;
    }
}

/*
 * Memory for a colour or depth buffer, reclaiming idle ones until it fits. What they give
 * back may be video memory, so that is tried again as well.
 */
static void *alloc_buffer(GxmGeCtx *c, uint32_t bytes, uint32_t align, SceUID *uid, int *in_cdram)
{
    const SceGxmMemoryAttribFlags rw = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;

    *in_cdram = 0;
    void *mem = geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, align, rw, uid);
    while (mem == NULL && reclaim_idle_buffer(c)) {
        mem = geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, bytes, align, rw, uid);
        if (mem != NULL)
            *in_cdram = 1;
        else
            mem = geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, align, rw, uid);
    }
    return mem;
}

/* Video memory, if 2 MiB of it stay free for a second screen buffer */
static void *alloc_spare_cdram(uint32_t bytes, uint32_t align, SceUID *uid)
{
    SceKernelFreeMemorySizeInfo fmi;
    sceClibMemset(&fmi, 0, sizeof(fmi));
    fmi.size = sizeof(fmi);
    if (sceKernelGetFreeMemorySize(&fmi) < 0 ||
        fmi.size_cdram < ge_align_up(bytes, 256U * 1024U) + 2048U * 1024U)
        return NULL;
    return geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, bytes, align,
                      SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE, uid);
}

static GeDepthBuf *depth_pool_get(GxmGeCtx *c, uint32_t zbp_off, uint32_t w, uint32_t h)
{
    uint32_t aw = ge_align_up(w, SCE_GXM_TILE_SIZEX);
    uint32_t ah = ge_align_up(h, SCE_GXM_TILE_SIZEY);

    for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i) {
        GeDepthBuf *d = &c->depths[i];
        if (d->in_use && d->zbp_off == zbp_off && d->w >= aw && d->h >= ah) {
            d->last_frame = c->frame_no;
            return d;
        }
    }

    /* Reuse first slot matching zbp_off or an empty slot (evict last if full) */
    uint32_t slot = GE_MAX_DEPTH_BUFS - 1U;
    for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i) {
        if (!c->depths[i].in_use || c->depths[i].zbp_off == zbp_off) {
            slot = i;
            break;
        }
    }

    GeDepthBuf *d = &c->depths[slot];
    if (d->in_use) {
        geVfbEndSceneSubmit(c);
        sceGxmFinish(c->gxm);
        geGpuFree(d->mem_uid, d->mem);
        d->in_use  = 0;
        d->mem_uid = -1;
        d->mem     = NULL;
    }

    /* Keep minimum 960x544 depth buffer so main FB & RTTs share cleanly */
    if (aw < GE_NATIVE_W) aw = GE_NATIVE_W;
    if (ah < ge_align_up(GE_NATIVE_H, SCE_GXM_TILE_SIZEY))
        ah = ge_align_up(GE_NATIVE_H, SCE_GXM_TILE_SIZEY);

    uint32_t np          = aw * ah;
    uint32_t depth_bytes = ge_align_up(np * sizeof(float), SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT);
    uint32_t total       = depth_bytes + ge_align_up(np, SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT);

    /*
     * Depth must survive a scene split bit-exactly: the tile hardware compares in
     * 32-bit float, so a 24-bit store would round it and coplanar GEQUAL draws in
     * the next scene would fail against their own depth (Miku draws each HUD quad
     * from its own list). DF32_S8 reloads exactly what was stored.
     *
     * Depth + stencil take 2.5 MiB at 960x544. Keep them in fast on-die CDRAM when
     * at least 2 MiB remains reserved for the second 960x544 display VFB.
     */
    d->mem = alloc_spare_cdram(total, SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT, &d->mem_uid);
    if (!d->mem) {
        int in_cdram;
        d->mem = alloc_buffer(c, total, SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT, &d->mem_uid, &in_cdram);
    }
    if (!d->mem) {
        static int s_dp_err = 0;
        if (s_dp_err < 8) {
            geBootLog("[gxm_vfb] FAIL depth_pool_get alloc zbp=0x%06X %ux%u bytes=%u\n",
                      (unsigned)zbp_off, (unsigned)aw, (unsigned)ah, (unsigned)total);
            s_dp_err++;
        }
        return NULL;
    }

    /* Initialize depth to 1.0f (far) and stencil to 0 */
    float   *depth   = (float *)d->mem;
    uint8_t *stencil = (uint8_t *)d->mem + depth_bytes;
    for (uint32_t i = 0; i < np; ++i)
        depth[i] = 1.0f;
    sceClibMemset(stencil, 0, np);

    int err = sceGxmDepthStencilSurfaceInit(&d->surf,
                                            SCE_GXM_DEPTH_STENCIL_FORMAT_DF32_S8,
                                            SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                            aw, depth, stencil);
    if (err < 0) {
        static int s_ds_err = 0;
        if (s_ds_err < 8) {
            geBootLog("[gxm_vfb] FAIL DepthStencilInit rc=0x%08X %ux%u\n",
                      (unsigned)err, (unsigned)aw, (unsigned)ah);
            s_ds_err++;
        }
        geGpuFree(d->mem_uid, d->mem);
        d->mem_uid = -1;
        d->mem     = NULL;
        return NULL;
    }

    sceGxmDepthStencilSurfaceSetBackgroundDepth(&d->surf, 1.0f);
    sceGxmDepthStencilSurfaceSetForceLoadMode(&d->surf, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
    sceGxmDepthStencilSurfaceSetForceStoreMode(&d->surf, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);

    d->in_use        = 1;
    d->zbp_off       = zbp_off;
    d->last_frame    = c->frame_no;
    d->w             = aw;
    d->h             = ah;
    d->z_clean_valid = 1;
    d->z_clean_val   = 65535.0f;
    sceClibMemset(d->tie_rank, 0, sizeof(d->tie_rank));
    return d;
}

/* ---- VFB Allocation & Lookup ---- */

static void vfb_release(GxmGeCtx *c, GeVfb *v)
{
    if (!v->in_use)
        return;
    geVfbEndSceneSubmit(c);
    sceGxmFinish(c->gxm);
    if (c->self.vram_off == v->vram_off)
        c->self.valid = 0;
    geGpuFree(v->mem_uid, v->mem);
    volatile uint32_t *saved_notif = v->notif_ptr;
    sceClibMemset(v, 0, sizeof(*v));
    v->mem_uid            = -1;
    v->needs_restore_slot = -1;
    v->notif_ptr          = saved_notif;
}

static int vfb_is_large_off(const GxmGeCtx *c, uint32_t vram_off)
{
    for (uint32_t i = 0; i < c->large_fb_cnt; ++i) {
        if (c->large_fbs[i] == vram_off)
            return 1;
    }
    return 0;
}

static int vfb_is_known_main_off(const GxmGeCtx *c, uint32_t vram_off)
{
    vram_off &= PSP_VRAM_MASK;
    if (vfb_is_large_off(c, vram_off))
        return c->last_disp_top != 0U && vram_off == (c->last_disp_top & PSP_VRAM_MASK);
    if (vram_off == 0x000000U || vram_off == 0x044000U ||
        vram_off == 0x088000U || vram_off == 0x08C000U || vram_off == 0x0CC000U)
        return 1;
    if (c->last_disp_top != 0U && vram_off == (c->last_disp_top & PSP_VRAM_MASK))
        return 1;
    for (uint32_t i = 0; i < c->known_disp_fb_cnt; ++i) {
        if (c->known_disp_fbs[i] == vram_off)
            return 1;
    }
    return 0;
}

/*
 * Remember targets that really are taller than the screen. GTA: Vice City Stories renders
 * 512x320 where other games keep their second screen buffer, then scales it down to the
 * screen. An unbounded region alone proves nothing, so the viewport has to be as tall.
 */
void geVfbNoteTarget(GxmGeCtx *c, uint32_t fbp, uint32_t reg_w, uint32_t reg_h, float vp_half_h)
{
    uint32_t off = fbp & PSP_VRAM_MASK;
    float    vph = __builtin_fabsf(vp_half_h) * 2.0f;

    if (__builtin_expect(reg_h <= 288U || reg_h > 512U || reg_w > 512U, 1))
        return;
    if (vph <= 288.0f || vph > (float)reg_h + 1.0f || c->large_fb_cnt >= 4U ||
        vfb_is_large_off(c, off))
        return;

    c->large_fbs[c->large_fb_cnt++] = off;
    geBootLog("[gxm_vfb] large target off=0x%06X %ux%u\n",
              (unsigned)off, (unsigned)reg_w, (unsigned)reg_h);
}

/*
 * Drop every target and finished picture. The game went on without them while the renderer
 * was off (or another state was loaded): whatever they show is out of date by now, and real
 * eDRAM holds the truth until something is drawn again.
 */
void geVfbForgetAll(GxmGeCtx *c)
{
    c->present_valid = 0;
    for (uint32_t i = 0; i < GE_PRESENT_BUFS; ++i)
        c->present_sub_seq[i] = 0U;
    __sync_synchronize();

    for (uint32_t i = 0; i < GE_MAX_VFBS; ++i)
        vfb_release(c, &c->vfbs[i]);
    for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i)
        c->depths[i].z_clean_valid = 0;

    c->cur_vfb         = NULL;
    c->last_disp_top   = 0U;
    c->presented_early = 0;
}

int geVfbIsLargeOff(const GxmGeCtx *c, uint32_t fbp)
{
    return vfb_is_large_off(c, fbp & PSP_VRAM_MASK);
}

int geVfbIsMainOff(const GxmGeCtx *c, uint32_t fbp)
{
    return vfb_is_known_main_off(c, fbp & PSP_VRAM_MASK);
}

static GeVfb *vfb_create(GxmGeCtx *c, uint32_t vram_off, uint32_t psp_stride,
                         uint32_t psp_w, uint32_t psp_h, uint32_t psp_fmt,
                         int prefer_cdram)
{
    /* Find free or LRU slot (never evict active cur_vfb) */
    uint32_t pick   = 0;
    uint32_t oldest = 0xFFFFFFFFU;

    for (uint32_t i = 0; i < GE_MAX_VFBS; ++i) {
        if (!c->vfbs[i].in_use) {
            pick = i;
            break;
        }
        if (&c->vfbs[i] != c->cur_vfb && c->vfbs[i].last_use < oldest) {
            oldest = c->vfbs[i].last_use;
            pick   = i;
        }
    }

    GeVfb *v = &c->vfbs[pick];
    if (v->in_use)
        vfb_release(c, v);

    if (psp_w < 16U)  psp_w = 480U;
    if (psp_h < 16U)  psp_h = 272U;
    if (psp_w > 512U) psp_w = 512U;
    if (psp_h > 512U) psp_h = 512U;
    if (psp_stride < psp_w) psp_stride = ge_align_up(psp_w, 64U);

    uint32_t scale      = GE_SCALE_FACTOR;
    uint32_t gxm_w      = psp_w * scale;
    uint32_t gxm_h      = psp_h * scale;
    int      use_tiled  = (gxm_w >= 32U && gxm_h >= 32U &&
                           (gxm_w & 31U) == 0U && (gxm_h & 31U) == 0U) ? 1 : 0;
    uint32_t gxm_stride = use_tiled ? gxm_w : ge_align_up(gxm_w, 64U);
    uint32_t bytes      = gxm_stride * gxm_h * 4U;

    GeRtEntry *rt = rt_pool_get(c, gxm_w, gxm_h);
    if (!rt)
        return NULL;

    /* Reserve fast on-die CDRAM strictly for main display FBs (offscreen RTTs use LPDDR!) */
    void   *mem      = NULL;
    SceUID  uid      = -1;
    int     in_cdram = 0;

    int full_size = (gxm_w == GE_NATIVE_W && gxm_h == GE_NATIVE_H);
    if ((prefer_cdram && full_size) || vfb_is_large_off(c, vram_off)) {
        mem = geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                         bytes, SCE_GXM_COLOR_SURFACE_ALIGNMENT,
                         SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
                         &uid);
        if (mem)
            in_cdram = 1;
    }
    if (!mem && full_size && !prefer_cdram) {
        /* Passes over the whole screen, e.g. the outlines of The Simpsons Game */
        mem = alloc_spare_cdram(bytes, SCE_GXM_COLOR_SURFACE_ALIGNMENT, &uid);
        if (mem)
            in_cdram = 1;
    }
    if (!mem) {
        /* Its render target exists already, but no buffer refers to it yet */
        c->rt_keep = rt;
        mem        = alloc_buffer(c, bytes, SCE_GXM_COLOR_SURFACE_ALIGNMENT, &uid, &in_cdram);
        c->rt_keep = NULL;
    }
    if (!mem && !prefer_cdram) {
        mem = alloc_spare_cdram(bytes, SCE_GXM_COLOR_SURFACE_ALIGNMENT, &uid);
        if (mem)
            in_cdram = 1;
    }
    if (!mem) {
        static int s_alloc_err = 0;
        if (s_alloc_err < 8) {
            SceKernelFreeMemorySizeInfo fmi;
            sceClibMemset(&fmi, 0, sizeof(fmi));
            fmi.size = sizeof(fmi);
            sceKernelGetFreeMemorySize(&fmi);
            geBootLog("[gxm_vfb] FAIL vfb_create alloc off=0x%06X %ux%u bytes=%u cd=%d free=(u=%uK c=%uK)\n",
                      (unsigned)vram_off, (unsigned)gxm_w, (unsigned)gxm_h, (unsigned)bytes,
                      prefer_cdram, (unsigned)(fmi.size_user >> 10), (unsigned)(fmi.size_cdram >> 10));
            s_alloc_err++;
        }
        return NULL;
    }

    sceClibMemset(mem, 0, bytes);

    int err;
    if (use_tiled) {
        err = sceGxmColorSurfaceInit(&v->color_surf,
                                     SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR,
                                     SCE_GXM_COLOR_SURFACE_TILED,
                                     SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                     SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                     gxm_w, gxm_h, gxm_stride, mem);
        if (err == 0) {
            err = sceGxmTextureInitTiled(&v->tex, mem,
                                         SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                                         gxm_w, gxm_h, 1);
        }
    } else {
        err = sceGxmColorSurfaceInit(&v->color_surf,
                                     SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR,
                                     SCE_GXM_COLOR_SURFACE_LINEAR,
                                     SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                     SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                     gxm_w, gxm_h, gxm_stride, mem);
        if (err == 0) {
            err = sceGxmTextureInitLinearStrided(&v->tex, mem,
                                                 SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                                                 gxm_w, gxm_h, gxm_stride * 4U);
        }
    }
    if (err < 0) {
        static int s_surf_err = 0;
        if (s_surf_err < 8) {
            geBootLog("[gxm_vfb] FAIL vfb_create surf/tex rc=0x%08X off=0x%06X %ux%u tiled=%d\n",
                      (unsigned)err, (unsigned)vram_off, (unsigned)gxm_w, (unsigned)gxm_h, use_tiled);
            s_surf_err++;
        }
        geGpuFree(uid, mem);
        return NULL;
    }

    /* LINEAR_STRIDED uses MAG filter for both min & mag (never call SetMinFilter!) */
    if (use_tiled)
        sceGxmTextureSetMinFilter(&v->tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&v->tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetUAddrMode(&v->tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&v->tex, SCE_GXM_TEXTURE_ADDR_CLAMP);

    v->in_use           = 1;
    v->vram_off         = vram_off;
    v->psp_stride       = psp_stride;
    v->psp_w            = psp_w;
    v->psp_h            = psp_h;
    v->psp_fmt          = psp_fmt;
    v->scale            = scale;
    v->gxm_w            = gxm_w;
    v->gxm_h            = gxm_h;
    v->gxm_stride       = gxm_stride;
    v->mem_uid          = uid;
    v->mem              = mem;
    v->in_cdram           = in_cdram;
    v->is_tiled           = use_tiled;
    v->needs_restore_slot = -1;
    v->full_clear_count   = 0U;
    v->notif_seq          = 0U;
    v->rt_entry         = rt;
    v->last_use          = ++c->vfb_lru;
    v->last_draw_frame   = 0;
    v->drawn_this_frame  = 0;
    v->has_ever_drawn    = 0;
    v->dirty_for_present = 0;

    if (prefer_cdram) {
        geBootLog("[gxm_vfb] main_fb off=0x%06X %ux%u in_cdram=%d tiled=%d\n",
                  (unsigned)vram_off, (unsigned)gxm_w, (unsigned)gxm_h, in_cdram, use_tiled);
    }

    return v;
}

GeVfb *geVfbFindByOff(GxmGeCtx *c, uint32_t vram_off)
{
    vram_off &= PSP_VRAM_MASK;
    for (uint32_t i = 0; i < GE_MAX_VFBS; ++i) {
        if (c->vfbs[i].in_use && c->vfbs[i].vram_off == vram_off)
            return &c->vfbs[i];
    }
    return NULL;
}

static GeVfb *vfb_find_by_off(GxmGeCtx *c, uint32_t vram_off)
{
    return geVfbFindByOff(c, vram_off);
}

/* What blit_fs_submit() needs to look its source up in a palette */
typedef struct {
    SceGxmTexture palette;
    float         part[4];
    float         steps[4];
    float         to_pal[4];
} GeLookupPass;

/* Direct fullscreen blit on caller's thread (requires !c->in_scene; zero ring allocs!) */
static int blit_fs_submit(GxmGeCtx *c, GeRtEntry *dst_rt, SceGxmColorSurface *dst_surf,
                          uint32_t dst_w, uint32_t dst_h,
                          const SceGxmTexture *src_tex,
                          const SceGxmValidRegion *region,
                          const SceGxmNotification *done,
                          const GeLookupPass *lookup)
{
    if (!c->fs_blit_verts || !c->fs_blit_idx)
        return 0;
    c->self.valid = 0;

    gxmGeSceneLock();
    int err = sceGxmBeginScene(c->gxm, 0, dst_rt->rt, region, NULL, NULL, dst_surf, NULL);
    if (err < 0) {
        gxmGeSceneUnlock();
        return 0;
    }

    sceGxmSetViewport(c->gxm,
                      (float)dst_w * 0.5f,  (float)dst_w * 0.5f,
                      (float)dst_h * 0.5f, -(float)dst_h * 0.5f,
                      0.5f, 1.0f);
    sceGxmSetRegionClip(c->gxm, SCE_GXM_REGION_CLIP_NONE, 0, 0, dst_w - 1U, dst_h - 1U);
    sceGxmSetCullMode(c->gxm, SCE_GXM_CULL_NONE);
    sceGxmSetFrontPolygonMode(c->gxm, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(c->gxm, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetFrontDepthFunc(c->gxm, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(c->gxm, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(c->gxm, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(c->gxm, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetFrontStencilFunc(c->gxm, SCE_GXM_STENCIL_FUNC_ALWAYS,
                              SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                              SCE_GXM_STENCIL_OP_KEEP, 0, 0);
    sceGxmSetBackStencilFunc(c->gxm, SCE_GXM_STENCIL_FUNC_ALWAYS,
                             SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                             SCE_GXM_STENCIL_OP_KEEP, 0, 0);

    sceGxmSetVertexProgram(c->gxm, c->sh.blit_vp);
    sceGxmSetFragmentProgram(c->gxm, (lookup != NULL) ? c->sh.lookup_fp : c->sh.blit_fp);
    sceGxmSetFragmentTexture(c->gxm, 0, src_tex);
    if (lookup != NULL) {
        void *buf = NULL;
        sceGxmSetFragmentTexture(c->gxm, 1, &lookup->palette);
        if (sceGxmReserveFragmentDefaultUniformBuffer(c->gxm, &buf) >= 0) {
            sceGxmSetUniformDataF(buf, c->sh.l_part, 0, 4, lookup->part);
            sceGxmSetUniformDataF(buf, c->sh.l_steps, 0, 4, lookup->steps);
            sceGxmSetUniformDataF(buf, c->sh.l_to_pal, 0, 4, lookup->to_pal);
        }
    }
    sceGxmSetVertexStream(c->gxm, 0, c->fs_blit_verts);
    sceGxmDraw(c->gxm, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, c->fs_blit_idx, 6);
    SceGxmNotification        fn;
    const SceGxmNotification *fn_ptr = done;
    if (done != NULL) {
        c->last_gpu_notif_ptr = done->address;
        c->last_gpu_notif_seq = done->value;
    } else if (c->geom_notif_ptr != NULL) {
        uint32_t seq = c->present_next_seq++;
        if (seq == 0U)
            seq = c->present_next_seq++;
        fn.address            = c->geom_notif_ptr;
        fn.value              = seq;
        fn_ptr                = &fn;
        c->last_gpu_notif_ptr = c->geom_notif_ptr;
        c->last_gpu_notif_seq = seq;
    }
    sceGxmEndScene(c->gxm, NULL, fn_ptr);
    c->frame_scenes++;
    c->gxm_state_valid = 0;
    gxmGeSceneUnlock();
    return 1;
}

static void vfb_ensure_restored_submit(GxmGeCtx *c, GeVfb *v)
{
    if (!v || v->needs_restore_slot < 0)
        return;
    int rs = v->needs_restore_slot;
    v->needs_restore_slot = -1;
    if ((uint32_t)rs < GE_PRESENT_BUFS && c->present_mem[rs] != NULL) {
        /* Preserve full ABGR alpha channel (present_tex[] uses 1BGR for opaque display!) */
        SceGxmTexture abgr_tex;
        if (sceGxmTextureInitTiled(&abgr_tex, c->present_mem[rs],
                                   SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                                   GE_NATIVE_W, GE_NATIVE_H, 1) == 0) {
            sceGxmTextureSetMagFilter(&abgr_tex, SCE_GXM_TEXTURE_FILTER_POINT);
            sceGxmTextureSetMinFilter(&abgr_tex, SCE_GXM_TEXTURE_FILTER_POINT);
            sceGxmTextureSetUAddrMode(&abgr_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
            sceGxmTextureSetVAddrMode(&abgr_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
            blit_fs_submit(c, v->rt_entry, &v->color_surf, v->gxm_w, v->gxm_h, &abgr_tex, NULL, NULL, NULL);
            return;
        }
        blit_fs_submit(c, v->rt_entry, &v->color_surf, v->gxm_w, v->gxm_h, &c->present_tex[rs], NULL, NULL, NULL);
    }
}

/* ---- GPU Blit Helper (draws src texture rect into dst surface) ---- */

static int blit_rect_to_surface_ex(GxmGeCtx *c, GeRtEntry *dst_rt, SceGxmColorSurface *dst_surf,
                                   uint32_t dst_w, uint32_t dst_h,
                                   const SceGxmTexture *src_tex,
                                   float x0, float y0, float x1, float y1,
                                   float u0, float v0, float u1, float v1,
                                   const SceGxmNotification *vtx_notif,
                                   const SceGxmNotification *frag_notif)
{
    c->self.valid = 0;
    geVfbEndScene(c);
    geEnsureRingSpace(c, 4U * sizeof(GeBlitVertex) + 64U, 6U * sizeof(uint16_t) + 64U);

    GeBlitVertex *verts = (GeBlitVertex *)geAllocVerts(c, 4U * sizeof(GeBlitVertex));
    uint16_t     *idx   = (uint16_t *)geAllocIndices(c, 6U * sizeof(uint16_t));
    if (!verts || !idx)
        return 0;

    float ndc_x0 =  2.0f * (x0 / (float)dst_w) - 1.0f;
    float ndc_x1 =  2.0f * (x1 / (float)dst_w) - 1.0f;
    float ndc_y0 =  1.0f - 2.0f * (y0 / (float)dst_h);
    float ndc_y1 =  1.0f - 2.0f * (y1 / (float)dst_h);

    verts[0] = (GeBlitVertex){ { ndc_x0, ndc_y0 }, { u0, v0 } };
    verts[1] = (GeBlitVertex){ { ndc_x1, ndc_y0 }, { u1, v0 } };
    verts[2] = (GeBlitVertex){ { ndc_x0, ndc_y1 }, { u0, v1 } };
    verts[3] = (GeBlitVertex){ { ndc_x1, ndc_y1 }, { u1, v1 } };

    idx[0] = 0; idx[1] = 1; idx[2] = 2;
    idx[3] = 2; idx[4] = 1; idx[5] = 3;
    /* Drain Core 2 Write-Combining buffer to LPDDR before SGX543 TA reads blit quad */
    __asm__ volatile("dsb sy" ::: "memory");

    gxmGeSceneLock();
    int err = sceGxmBeginScene(c->gxm, 0, dst_rt->rt, NULL, NULL, NULL, dst_surf, NULL);
    if (err < 0) {
        gxmGeSceneUnlock();
        static int s_blit_err = 0;
        if (s_blit_err < 4) {
            geBootLog("[gxm_vfb] FAIL blit sceGxmBeginScene rc=0x%08X %ux%u\n",
                      (unsigned)err, (unsigned)dst_w, (unsigned)dst_h);
            s_blit_err++;
        }
        return 0;
    }

    sceGxmSetViewport(c->gxm,
                      (float)dst_w * 0.5f,  (float)dst_w * 0.5f,
                      (float)dst_h * 0.5f, -(float)dst_h * 0.5f,
                      0.5f, 1.0f);
    sceGxmSetRegionClip(c->gxm, SCE_GXM_REGION_CLIP_NONE, 0, 0, dst_w - 1U, dst_h - 1U);
    sceGxmSetCullMode(c->gxm, SCE_GXM_CULL_NONE);
    sceGxmSetFrontPolygonMode(c->gxm, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(c->gxm, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetFrontDepthFunc(c->gxm, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(c->gxm, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(c->gxm, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(c->gxm, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetFrontStencilFunc(c->gxm, SCE_GXM_STENCIL_FUNC_ALWAYS,
                              SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                              SCE_GXM_STENCIL_OP_KEEP, 0, 0);
    sceGxmSetBackStencilFunc(c->gxm, SCE_GXM_STENCIL_FUNC_ALWAYS,
                             SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                             SCE_GXM_STENCIL_OP_KEEP, 0, 0);

    sceGxmSetVertexProgram(c->gxm, c->sh.blit_vp);
    sceGxmSetFragmentProgram(c->gxm, c->sh.blit_fp);
    sceGxmSetFragmentTexture(c->gxm, 0, src_tex);
    sceGxmSetVertexStream(c->gxm, 0, verts);
    sceGxmDraw(c->gxm, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, idx, 6);
    SceGxmNotification        fb_fn;
    const SceGxmNotification *fn_use = frag_notif;
    if (fn_use != NULL) {
        c->last_gpu_notif_ptr = fn_use->address;
        c->last_gpu_notif_seq = fn_use->value;
    } else if (c->geom_notif_ptr != NULL) {
        uint32_t seq = c->present_next_seq++;
        if (seq == 0U)
            seq = c->present_next_seq++;
        fb_fn.address         = c->geom_notif_ptr;
        fb_fn.value           = seq;
        fn_use                = &fb_fn;
        c->last_gpu_notif_ptr = c->geom_notif_ptr;
        c->last_gpu_notif_seq = seq;
    }
    sceGxmEndScene(c->gxm, vtx_notif, fn_use);
    c->gxm_state_valid = 0;
    gxmGeSceneUnlock();
    return 1;
}

static void blit_rect_to_surface(GxmGeCtx *c, GeRtEntry *dst_rt, SceGxmColorSurface *dst_surf,
                                 uint32_t dst_w, uint32_t dst_h,
                                 const SceGxmTexture *src_tex,
                                 float x0, float y0, float x1, float y1,
                                 float u0, float v0, float u1, float v1)
{
    blit_rect_to_surface_ex(c, dst_rt, dst_surf, dst_w, dst_h, src_tex,
                            x0, y0, x1, y1, u0, v0, u1, v1, NULL, NULL);
}

/* ---- Public VFB Lifecycle ---- */

int geVfbInit(GxmGeCtx *c)
{
    for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i)
        c->depths[i].mem_uid = -1;
    volatile uint32_t *notif_reg = (volatile uint32_t *)sceGxmGetNotificationRegion();

    for (uint32_t i = 0; i < GE_MAX_VFBS; ++i) {
        c->vfbs[i].mem_uid            = -1;
        c->vfbs[i].needs_restore_slot = -1;
        c->vfbs[i].notif_ptr          = notif_reg ? (notif_reg + 132U + i) : NULL;
        c->vfbs[i].notif_seq          = 0U;
        if (c->vfbs[i].notif_ptr)
            *c->vfbs[i].notif_ptr = 0U;
    }

    c->present_rt = rt_pool_get(c, GE_NATIVE_W, GE_NATIVE_H);
    if (!c->present_rt)
        return -1;

    uint32_t pres_bytes = GE_NATIVE_STRIDE * GE_NATIVE_H * 4U;

    /* Linear, because gxmGeShowPresentDirect() puts these buffers on screen as they are */
    for (uint32_t i = 0; i < GE_PRESENT_BUFS; ++i) {
        c->present_uid[i]     = -1;
        c->present_sub_seq[i] = 0U;
        c->present_notif[i]   = notif_reg ? (notif_reg + 128U + i) : NULL;
        if (c->present_notif[i])
            *c->present_notif[i] = 0U;

        /*
         * The display can only read video or physically contiguous memory. The GPU writes
         * each picture just once, so fast video memory is better spent on render targets.
         */
        c->present_mem[i] = geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,
                                       ge_align_up(pres_bytes, 1024U * 1024U),
                                       SCE_GXM_COLOR_SURFACE_ALIGNMENT,
                                       SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
                                       &c->present_uid[i]);
        if (!c->present_mem[i]) {
            c->present_mem[i] = geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                           pres_bytes, SCE_GXM_COLOR_SURFACE_ALIGNMENT,
                                           SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
                                           &c->present_uid[i]);
        }
        if (!c->present_mem[i])
            return -1;

        sceClibMemset(c->present_mem[i], 0, pres_bytes);

        int err = sceGxmColorSurfaceInit(&c->present_surf[i],
                                         SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR,
                                         SCE_GXM_COLOR_SURFACE_LINEAR,
                                         SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                         SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                         GE_NATIVE_W, GE_NATIVE_H,
                                         GE_NATIVE_STRIDE, c->present_mem[i]);
        err |= sceGxmTextureInitLinear(&c->present_tex[i],
                                      c->present_mem[i],
                                      SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1BGR,
                                      GE_NATIVE_W, GE_NATIVE_H, 1);
        if (err < 0)
            return err;

        sceGxmTextureSetMagFilter(&c->present_tex[i], SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMinFilter(&c->present_tex[i], SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetUAddrMode(&c->present_tex[i], SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&c->present_tex[i], SCE_GXM_TEXTURE_ADDR_CLAMP);
    }

    /* 512x272x4 staging buffer for RAM<->VRAM uploads & 2x hardware downscale readbacks */
    c->readback_uid = -1;
    c->readback_mem = (uint8_t *)geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                            512U * 272U * 4U, 256,
                                            SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
                                            &c->readback_uid);
    if (!c->readback_mem)
        return -1;

    c->present_next_seq   = 1U;
    c->present_write_idx  = 0U;
    c->geom_notif_ptr     = notif_reg ? (notif_reg + 148U) : NULL;
    if (c->geom_notif_ptr)
        *c->geom_notif_ptr = 0U;
    c->last_gpu_notif_ptr = NULL;
    c->last_gpu_notif_seq = 0U;
    c->present_front      = 0;
    c->present_pending    = -1;
    c->present_valid     = 0;
    c->present_frame_id  = 0;
    c->known_disp_fb_cnt = 0U;
    c->large_fb_cnt      = 0U;
    return 0;
}

void geVfbTerm(GxmGeCtx *c)
{
    geVfbEndScene(c);
    if (c->gxm)
        sceGxmFinish(c->gxm);

    for (uint32_t i = 0; i < GE_MAX_VFBS; ++i) {
        if (c->vfbs[i].in_use)
            vfb_release(c, &c->vfbs[i]);
    }
    for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i) {
        if (c->depths[i].in_use) {
            geGpuFree(c->depths[i].mem_uid, c->depths[i].mem);
            c->depths[i].in_use  = 0;
            c->depths[i].mem_uid = -1;
        }
    }
    for (uint32_t i = 0; i < GE_PRESENT_BUFS; ++i) {
        if (c->present_mem[i]) {
            geGpuFree(c->present_uid[i], c->present_mem[i]);
            c->present_mem[i] = NULL;
            c->present_uid[i] = -1;
        }
    }
    self_copy_free(c);
    for (uint32_t i = 0; i < GE_RAM_COPIES; ++i)
        ram_copy_free(&c->ram_copies[i]);
    for (uint32_t i = 0; i < GE_LOOKUP_PICS; ++i)
        lookup_pic_free(&c->lookup_pics[i]);
    if (c->readback_mem) {
        geGpuFree(c->readback_uid, c->readback_mem);
        c->readback_mem = NULL;
        c->readback_uid = -1;
    }
    for (uint32_t i = 0; i < GE_MAX_RTS; ++i) {
        if (c->rts[i].in_use && c->rts[i].rt) {
            sceGxmDestroyRenderTarget(c->rts[i].rt);
            c->rts[i].rt     = NULL;
            c->rts[i].in_use = 0;
        }
    }
}

void geVfbEndSceneSubmit(GxmGeCtx *c)
{
    geDebugEndFrom(c);
    /* Ensure vertex workers finish WC writes + DSB before SGX543 TA kicks.
     * Never call geVjobDrain() (which calls geSubmitDrain) when Core 3 owns the scene! */
    if (c->sub_exec_targets != NULL)
        geVjobDrainTarget(c, c->sub_exec_targets);
    else if (c->in_scene_owner != 3)
        geVjobDrain(c);
    if (!c->in_scene)
        return;
    GE_DEBUG_MARK(END);
    int      prof = c->profile_this_frame;
    uint64_t ts0  = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    c->dbg_stage  = 7U; /* end_scene */

    /* Tag every scene ended on a 960x544 tiled CDRAM VFB with a monotonic GPU fence
     * so zero-copy present hits 100% of frames even if Core 0 closed the scene early! */
    SceGxmNotification  vfb_fn;
    SceGxmNotification *fn_ptr = NULL;
    GeVfb              *ev     = c->cur_vfb;
    if (ev && ev->is_tiled && ev->in_cdram && ev->notif_ptr != NULL &&
        ev->gxm_w == GE_NATIVE_W && ev->gxm_h == GE_NATIVE_H) {
        uint32_t seq = c->present_next_seq++;
        if (seq == 0U)
            seq = c->present_next_seq++;
        vfb_fn.address        = ev->notif_ptr;
        vfb_fn.value          = seq;
        fn_ptr                = &vfb_fn;
        ev->notif_seq         = seq;
        c->last_gpu_notif_ptr = ev->notif_ptr;
        c->last_gpu_notif_seq = seq;
    } else if (c->geom_notif_ptr != NULL) {
        uint32_t seq = c->present_next_seq++;
        if (seq == 0U)
            seq = c->present_next_seq++;
        vfb_fn.address        = c->geom_notif_ptr;
        vfb_fn.value          = seq;
        fn_ptr                = &vfb_fn;
        c->last_gpu_notif_ptr = c->geom_notif_ptr;
        c->last_gpu_notif_seq = seq;
    }

    geDebugGpuScene(c, 0);
    sceGxmEndScene(c->gxm, NULL, fn_ptr);
    geDebugGpuScene(c, 1);
    c->frame_scenes++;
    if (ev != NULL)
        ev->scene_count++;
    c->in_scene               = 0;
    c->in_scene_owner         = 0;
    c->scene_draw_count       = 0;
    c->scene_max_pass         = 0;
    c->scene_2p_active        = 0;
    c->scene_clear_only       = 0;
    c->scene_clr_cov_x        = 0.0f;
    c->scene_clr_cov_y        = 0.0f;
    c->scene_clr_area         = 0.0f;
    c->scene_clr_full_counted = 0;
    c->scene_has_discard      = 0;
    c->scene_zwrite_blend     = 0;
    c->scene_has_2d_overlay   = 0;
    c->scene_stencil_read     = 0;
    c->gxm_state_valid        = 0;
    c->st_vuni_valid     = 0;
    c->st_funi_valid     = 0;
    c->cur_vfb           = NULL;
    c->cur_depth         = NULL;
    gxmGeSceneUnlock();
    c->dbg_stage  = 2U;
    if (prof)
        c->prof_scene_us += (sceKernelGetProcessTimeWide() - ts0);
}

void geVfbEndScene(GxmGeCtx *c)
{
    geDebugEndFrom(c);
    if (c->batch_active)
        geParserFlushBatch(c);
    if (c->sub_active) {
        /*
         * SceKernelLwMutex enforces strict thread ownership: whenever Core 3
         * may own scene_mtx, ask Core 3 to execute sceGxmEndScene + Unlock!
         */
        geSubmitEndScene(c);
    }
    if (c->in_scene)
        geVfbEndSceneSubmit(c);
}

static void present_single_buffer(GxmGeCtx *c, GeVfb *v);

static uint32_t max_u32(uint32_t a, uint32_t b)
{
    return (a > b) ? a : b;
}

/* ---- Bind VFB + Depth Surface for Drawing (minimizes scene switches!) ---- */

GeVfb *geVfbBindForDraw(GxmGeCtx *c, uint32_t fbp, uint32_t fbw, uint32_t psm,
                        uint32_t zbp, uint32_t zbw, uint32_t reg_w, uint32_t reg_h,
                        int need_depth)
{
    (void)zbw;
    uint32_t vram_off = fbp & PSP_VRAM_MASK;
    uint32_t z_off    = zbp & PSP_VRAM_MASK;
    uint32_t stride   = fbw & 0x7FFU;
    if (stride == 0)
        stride = 512U;

    /* Any other draw into the target makes its copy outdated */
    if (c->self.vram_off == vram_off && !c->self.active)
        c->self.valid = 0;

    /* Consume the caller's one-shot draw extent (whole surface unless explicitly bounded) */
    uint32_t ext_x = c->bind_ext_x;
    uint32_t ext_y = c->bind_ext_y;
    c->bind_ext_x  = GE_EXTENT_ALL;
    c->bind_ext_y  = GE_EXTENT_ALL;
    int covered    = (ext_x <= c->scene_ext_x && ext_y <= c->scene_ext_y);

    /*
     * A pass that outgrows its bounded scene reopens it. Its target remembers the size, so the
     * next frame starts with one scene that has room for all of it.
     */
    if (!covered && ext_x <= 512U && ext_y <= 512U && c->in_scene && c->cur_vfb != NULL &&
        c->cur_vfb->vram_off == vram_off) {
        GeVfb *v   = c->cur_vfb;
        v->grown_x = max_u32(v->grown_x, ext_x);
        v->grown_y = max_u32(v->grown_y, ext_y);
        if (c->scene_ext_x <= 512U) v->grown_x = max_u32(v->grown_x, c->scene_ext_x);
        if (c->scene_ext_y <= 512U) v->grown_y = max_u32(v->grown_y, c->scene_ext_y);
    }

    /* Ultra-fast leaf path (~98% of batches): already bound to matching VFB (& depth if needed) */
    if (__builtin_expect(c->in_scene && c->cur_vfb != NULL && covered &&
                         c->cur_vfb->vram_off == vram_off &&
                         (!need_depth || (c->cur_depth != NULL && c->cur_depth->zbp_off == z_off)) &&
                         ((stride == 512U && c->cur_vfb->psp_w == 480U && c->cur_vfb->psp_h == 272U &&
                           !vfb_is_large_off(c, vram_off)) ||
                          (reg_w >= 16U && reg_h >= 16U &&
                           reg_w <= c->cur_vfb->psp_w && reg_h <= c->cur_vfb->psp_h)), 1)) {
        GeVfb *v = c->cur_vfb;
        v->psp_stride        = stride;
        v->psp_fmt           = psm;
        v->last_use          = ++c->vfb_lru;
        v->last_draw_frame   = c->frame_no;
        v->drawn_this_frame  = 1;
        v->has_ever_drawn    = 1;
        v->dirty_for_present = 1;
        return v;
    }

    /*
     * Infer logical PSP dimensions from region/stride.
     * Note: sceGuScissor() updates REGION2 to match the scissor box, while games like GoW
     * leave REGION2 unbounded (>512)
     * and clip via SCISSOR2. Standard stride-512 display offsets ALWAYS map to 480x272!
     */
    uint32_t psp_w = reg_w;
    uint32_t psp_h = reg_h;

    int is_main_fb = (stride == 512U && vfb_is_known_main_off(c, vram_off));

    if (is_main_fb || (stride == 512U && psp_w > 256U && psp_h >= 240U && psp_h <= 288U)) {
        psp_w = 480U;
        psp_h = 272U;
    } else {
        if (psp_w < 16U || psp_w > 512U) psp_w = (stride <= 480U) ? stride : 480U;
        if (psp_h < 16U || psp_h > 512U) psp_h = 272U;
        if (stride >= 64U && psp_w > stride)
            psp_w = stride;
        psp_w = ge_align_up(psp_w, 16U);
        psp_h = ge_align_up(psp_h, 16U);
        if (psp_w > 512U) psp_w = 512U;
        if (psp_h > 512U) psp_h = 512U;
    }

    /* Second fast path after dimension clamping (e.g. reg_h == 276 clamped to 272) */
    if (c->in_scene && c->cur_vfb && covered &&
        c->cur_vfb->vram_off == vram_off &&
        c->cur_vfb->psp_w >= psp_w && c->cur_vfb->psp_h >= psp_h &&
        (!need_depth || (c->cur_depth != NULL && c->cur_depth->zbp_off == z_off))) {
        GeVfb *v = c->cur_vfb;
        v->psp_stride        = stride;
        v->psp_fmt           = psm;
        v->last_use          = ++c->vfb_lru;
        v->last_draw_frame   = c->frame_no;
        v->drawn_this_frame  = 1;
        v->has_ever_drawn    = 1;
        v->dirty_for_present = 1;
        return v;
    }

    /* End current scene (and release scene lock) before any VFB/depth allocation */
    GeVfb *left = c->in_scene ? c->cur_vfb : NULL;
    geVfbEndSceneSubmit(c);
    if (left != NULL && left->vram_off != vram_off)
        present_single_buffer(c, left);

    GeVfb *v = vfb_find_by_off(c, vram_off);
    if (v != NULL) {
        /* Reallocate cleanly if dimensions grew (release old slot first so no duplicate vram_off!) */
        if (is_main_fb && (v->psp_w != psp_w || v->psp_h != psp_h)) {
            /* A former large target that became a screen buffer */
            vfb_release(c, v);
            v = vfb_create(c, vram_off, stride, psp_w, psp_h, psm, 1);
        } else if (psp_w > v->psp_w || psp_h > v->psp_h) {
            uint32_t nw = (psp_w > v->psp_w) ? psp_w : v->psp_w;
            uint32_t nh = (psp_h > v->psp_h) ? psp_h : v->psp_h;
            vfb_release(c, v);
            v = vfb_create(c, vram_off, stride, nw, nh, psm, is_main_fb);
        } else {
            v->psp_stride = stride;
            v->psp_fmt    = psm;
        }
    } else {
        v = vfb_create(c, vram_off, stride, psp_w, psp_h, psm, is_main_fb);
    }
    if (!v)
        return NULL;

    /*
     * Only attach a depth/stencil surface to offscreen RTTs when depth or
     * stencil is actually active: skips ~4 MiB/scene of wasted FORCE_LOAD+STORE
     * depth bandwidth on pure 2D bloom, blur, and shadow-copy RTT passes! The same
     * holds for the main FB once it was sampled this frame (post-process composite, HUD),
     * or when nothing used depth in it lately (GTA only copies its picture there).
     */
    int         post_pass    = (v->sampled_frame == c->frame_no + 1U);
    int         expects_z    = (c->frame_no + 1U - v->depth_frame) <= 2U;
    int         attach_depth = (need_depth || (is_main_fb && !post_pass && expects_z)) ? 1 : 0;
    if (need_depth)
        v->depth_frame = c->frame_no + 1U;
    GeDepthBuf *d            = attach_depth ? depth_pool_get(c, z_off, v->gxm_w, v->gxm_h) : NULL;
    if (attach_depth && !d)
        return NULL;

    /* Restore pixels if zero-copy swap occurred and this draw wasn't preceded by a full color clear */
    if (v->needs_restore_slot >= 0)
        vfb_ensure_restored_submit(c, v);

    v->last_use          = ++c->vfb_lru;
    v->last_draw_frame   = c->frame_no;
    v->drawn_this_frame  = 1;
    v->has_ever_drawn    = 1;
    v->dirty_for_present = 1;
    v->foreign           = 0;

    int skip_zload = c->skip_depth_load;
    c->skip_depth_load = 0;

    int      prof = c->profile_this_frame;
    uint64_t ts0  = prof ? sceKernelGetProcessTimeWide() : 0ULL;

    c->dbg_stage = 5U;  /* scene_lock */
    gxmGeSceneLock();
    c->dbg_stage = 6U;  /* begin_scene */
    if (d && skip_zload) {
        sceGxmDepthStencilSurfaceSetBackgroundDepth(&d->surf, c->clear_bg_depth);
        sceGxmDepthStencilSurfaceSetBackgroundStencil(&d->surf, c->clear_bg_stencil);
        sceGxmDepthStencilSurfaceSetForceLoadMode(&d->surf, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
    }

    /*
     * Restrict bounded 2D passes to the tiles they touch: tiles outside the valid region
     * are neither loaded, shaded nor stored (e.g. GoW's 64x64 blur inside a 960x544 RTT).
     */
    SceGxmValidRegion  region;
    SceGxmValidRegion *region_ptr = NULL;
    c->scene_ext_x = GE_EXTENT_ALL;
    c->scene_ext_y = GE_EXTENT_ALL;
    if (!is_main_fb && ext_x != GE_EXTENT_ALL && ext_y != GE_EXTENT_ALL) {
        uint32_t rw = ge_align_up(max_u32(ext_x, v->grown_x) * v->scale, SCE_GXM_TILE_SIZEX);
        uint32_t rh = ge_align_up(max_u32(ext_y, v->grown_y) * v->scale, SCE_GXM_TILE_SIZEY);
        if (rw > v->gxm_w) rw = v->gxm_w;
        if (rh > v->gxm_h) rh = v->gxm_h;
        if (rw < v->gxm_w || rh < v->gxm_h) {
            region.xMax    = rw - 1U;
            region.yMax    = rh - 1U;
            region_ptr     = &region;
            c->scene_ext_x = (rw < v->gxm_w) ? (rw / v->scale) : GE_EXTENT_ALL;
            c->scene_ext_y = (rh < v->gxm_h) ? (rh / v->scale) : GE_EXTENT_ALL;
        }
    }

    int err = sceGxmBeginScene(c->gxm, 0, v->rt_entry->rt,
                               region_ptr, NULL, NULL,
                               &v->color_surf, d ? &d->surf : NULL);
    if (d && skip_zload)
        sceGxmDepthStencilSurfaceSetForceLoadMode(&d->surf, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
    if (err < 0) {
        gxmGeSceneUnlock();
        c->dbg_stage = 2U;
        if (prof)
            c->prof_scene_us += (sceKernelGetProcessTimeWide() - ts0);
        static int s_logged_err = 0;
        if (s_logged_err < 4) {
            geBootLog("[gxm_vfb] FAIL sceGxmBeginScene rc=0x%08X vfb=%ux%u depth=%ux%u\n",
                      (unsigned)err, (unsigned)v->gxm_w, (unsigned)v->gxm_h,
                      d ? (unsigned)d->w : 0U, d ? (unsigned)d->h : 0U);
            s_logged_err++;
        }
        return NULL;
    }
    if (prof)
        c->prof_scene_us += (sceKernelGetProcessTimeWide() - ts0);

    c->in_scene               = 1;
    c->in_scene_owner         = (c->sub_exec_targets != NULL) ? 3 : 2;
    c->scene_draw_count       = 0;
    c->scene_max_pass         = 0;
    c->scene_clear_only       = 0;
    c->scene_clr_cov_x        = 0.0f;
    c->scene_clr_cov_y        = 0.0f;
    c->scene_clr_area         = 0.0f;
    c->scene_clr_full_counted = 0;
    c->scene_has_discard      = 0;
    c->scene_zwrite_blend     = 0;
    c->scene_has_2d_overlay   = 0;
    c->scene_stencil_read     = 0;
    c->cur_vfb                = v;
    c->cur_depth              = d;

    if (v->psp_w != 480U || v->psp_h != 272U) {
        c->frame_rtts++;
        if (c->telem && c->telem->capturing_f2) {
            geTelemRecordAnom(c, "RTT fbp=0x%06X bw=%u %ux%u f=%u zbp=0x%06X",
                              (unsigned)vram_off, (unsigned)stride,
                              (unsigned)v->psp_w, (unsigned)v->psp_h,
                              (unsigned)psm, (unsigned)z_off);
        }
    }

    return v;
}

/* ---- Render-To-Texture Lookup ---- */

/*
 * Did anyone but the GE overwrite this target? Prince of Persia Revelations decodes its videos
 * right into eDRAM the GE rendered to before. Nothing drawn here ever reaches real eDRAM, so
 * once the memory behind a target that is only being read starts to change, it is not ours.
 *
 * v->foreign: 0 = not looked at, 1 = first contents seen, 2 = changed since: use real eDRAM.
 */
#define GE_FOREIGN_IDLE_FRAMES  2U

static int foreign_write_check(GxmGeCtx *c, GeVfb *v)
{
    if (v->foreign == 2 || c->frame_no - v->last_draw_frame < GE_FOREIGN_IDLE_FRAMES ||
        v->foreign_frame == c->frame_no)
        return v->foreign == 2;

    /*
     * Changes are only known per 64 KiB page, and the first and last page may be shared with
     * unrelated data: Prince of Persia Revelations loads textures right behind the target that
     * holds its loading picture. Judge by the pages which belong to the target alone.
     */
    uint32_t bpp   = (v->psp_fmt == GE_PSM_8888) ? 4U : 2U;
    uint32_t start = v->vram_off;
    uint32_t end   = start + v->psp_stride * v->psp_h * bpp;
    uint32_t own_s = ge_align_up(start, 0x10000U);
    uint32_t own_e = end & ~0xFFFFU;
    if (own_s < own_e) {
        start = own_s;
        end   = own_e;
    }
    uint32_t changed = gePspVramChanged(c, start, end - start);

    v->foreign       = (v->foreign == 1 && changed != 0U) ? 2 : 1;
    v->foreign_frame = c->frame_no;
    return v->foreign == 2;
}

GeVfb *geVfbFindTexture(GxmGeCtx *c, uint32_t vram_off, uint32_t tbw, uint32_t w, uint32_t h)
{
    (void)tbw; (void)w; (void)h;
    uint32_t off = vram_off & PSP_VRAM_MASK;
    GeVfb *v = vfb_find_by_off(c, off);
    if (!v || foreign_write_check(c, v))
        return NULL;

    /* Ensure any pending draws into this RTT are flushed before sampling */
    int own_copy = (c->self.active && c->self.vram_off == v->vram_off);
    if (c->in_scene && c->cur_vfb == v && !own_copy)
        geVfbEndSceneSubmit(c);
    if (v->needs_restore_slot >= 0) {
        if (c->in_scene)
            geVfbEndSceneSubmit(c);
        vfb_ensure_restored_submit(c, v);
    }

    v->last_use      = ++c->vfb_lru;
    v->sampled_frame = c->frame_no + 1U;
    return v;
}

/* ---- Draws That Sample Their Own Render Target ---- */

/* Such effects are made of a few rectangles; reading more vertices back would be slow */
#define GE_SELF_READ_MAX_IDXS   96U

static int rects_meet(const GeRectF *a, const GeRectF *b)
{
    return a->x0 < b->x1 && b->x0 < a->x1 && a->y0 < b->y1 && b->y0 < a->y1;
}

/*
 * Blurs shift the picture by a pixel or two, in strips. Each strip then also reads the edge of
 * the one before it, which makes no visible difference: only count more than that as overlap.
 */
static int rects_overlap(const GeRectF *src, const GeRectF *dirty)
{
    const float slack = 2.5f;

    float w  = src->x1 - src->x0;
    float h  = src->y1 - src->y0;
    float x0 = (src->x0 > dirty->x0) ? src->x0 : dirty->x0;
    float y0 = (src->y0 > dirty->y0) ? src->y0 : dirty->y0;
    float x1 = (src->x1 < dirty->x1) ? src->x1 : dirty->x1;
    float y1 = (src->y1 < dirty->y1) ? src->y1 : dirty->y1;

    return x1 - x0 > ((w >= 8.0f * slack) ? slack : 0.0f) &&
           y1 - y0 > ((h >= 8.0f * slack) ? slack : 0.0f);
}

static void rect_add(GeRectF *r, float x, float y)
{
    if (x < r->x0) r->x0 = x;
    if (y < r->y0) r->y0 = y;
    if (x > r->x1) r->x1 = x;
    if (y > r->y1) r->y1 = y;
}

static const GeRectF s_empty_rect = { 1e9f, 1e9f, -1e9f, -1e9f };

/*
 * Copy the target as it is now: all of a screen buffer, else as far as small passes reach.
 * Returns 0 if there is no memory for that.
 */
static int self_copy_take(GxmGeCtx *c, GeVfb *v)
{
    GeSelfCopy *s = &c->self;

    geVfbEndSceneSubmit(c);
    vfb_ensure_restored_submit(c, v);

    if (s->mem != NULL && (s->gxm_w != v->gxm_w || s->gxm_h != v->gxm_h)) {
        sceGxmFinish(c->gxm);
        self_copy_free(c);
    }
    if (s->mem == NULL) {
        uint32_t bytes = v->gxm_w * v->gxm_h * 4U;
        int      in_cdram;
        s->mem = alloc_spare_cdram(bytes, SCE_GXM_COLOR_SURFACE_ALIGNMENT, &s->uid);
        if (s->mem == NULL)
            s->mem = alloc_buffer(c, bytes, SCE_GXM_COLOR_SURFACE_ALIGNMENT, &s->uid, &in_cdram);
        if (s->mem == NULL)
            return 0;
        if (sceGxmColorSurfaceInit(&s->surf, SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR, SCE_GXM_COLOR_SURFACE_TILED,
                                   SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                   v->gxm_w, v->gxm_h, v->gxm_w, s->mem) < 0 ||
            sceGxmTextureInitTiled(&s->tex, s->mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                                   v->gxm_w, v->gxm_h, 1U) < 0) {
            self_copy_free(c);
            return 0;
        }
        s->gxm_w = v->gxm_w;
        s->gxm_h = v->gxm_h;
    }

    SceGxmTexture src = v->tex;
    sceGxmTextureSetMinFilter(&src, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&src, SCE_GXM_TEXTURE_FILTER_POINT);
    uint32_t need_x = v->gxm_w;
    uint32_t need_y = v->gxm_h;
    if (!geVfbIsMainOff(c, v->vram_off)) {
        need_x = ge_align_up(v->grown_x * v->scale, SCE_GXM_TILE_SIZEX);
        need_y = ge_align_up(v->grown_y * v->scale, SCE_GXM_TILE_SIZEY);
        if (need_x > v->gxm_w) need_x = v->gxm_w;
        if (need_y > v->gxm_h) need_y = v->gxm_h;
    }

    SceGxmValidRegion region = { .xMax = need_x - 1U, .yMax = need_y - 1U };
    if (!blit_fs_submit(c, v->rt_entry, &s->surf, v->gxm_w, v->gxm_h, &src, &region, NULL, NULL))
        return 0;

    s->have_x   = (need_x < v->gxm_w) ? need_x / v->scale : GE_EXTENT_ALL;
    s->have_y   = (need_y < v->gxm_h) ? need_y / v->scale : GE_EXTENT_ALL;
    s->vram_off = v->vram_off;
    s->valid    = 1;
    s->dirty    = s_empty_rect;
    return 1;
}

/*
 * Called before the texture of a 2D draw is looked up. If the draw samples its own target where
 * it (or an earlier one since the last copy) writes, it gets a copy to read instead. One copy
 * usually serves the whole effect, which then also needs no new scene for every draw.
 */
void geVfbPrepareSelfRead(GxmGeCtx *c, const GeState *ge, const GeVertex *gpu_v,
                          const uint16_t *draw_i, uint32_t i_count)
{
    uint32_t tbp = (ge->regs[GE_CMD_TBP0] & 0x00FFFFF0U) | ((ge->regs[GE_CMD_TBW0] & 0x00FF0000U) << 8);
    uint32_t psm = ge->regs[GE_CMD_TPSM] & 0xFU;
    uint32_t off = ge->regs[GE_CMD_FBP] & PSP_VRAM_MASK;

    if (!ge_is_psp_vram(tbp) || (tbp & PSP_VRAM_MASK) != off || (tbp & 0x00600000U) != 0U ||
        (ge->regs[GE_CMD_TMODE] & 1U) != 0U || (psm > GE_PSM_8888 && psm != GE_PSM_T32) ||
        i_count > GE_SELF_READ_MAX_IDXS)
        return;
    GeVfb *v = vfb_find_by_off(c, off);
    if (v == NULL || !v->is_tiled)
        return;

    if (c->sub_exec_targets != NULL)
        geVjobDrainTarget(c, c->sub_exec_targets);
    else
        geVjobDrain(c);

    GeRectF src = s_empty_rect;
    GeRectF dst = s_empty_rect;
    for (uint32_t i = 0; i < i_count; ++i) {
        const GeVertex *p = &gpu_v[draw_i[i]];
        rect_add(&src, p->uv[0],  p->uv[1]);
        rect_add(&dst, p->pos[0], p->pos[1]);
    }
    if ((ge->regs[GE_CMD_TFILTER] & 0x101U) != 0U) {
        src.x0 -= 0.5f;
        src.y0 -= 0.5f;
        src.x1 += 0.5f;
        src.y1 += 0.5f;
    }

    /* Later strips usually read on: remember how far, so that one copy serves them all */
    if (src.x1 > 0.0f) v->grown_x = max_u32(v->grown_x, (src.x1 < 512.0f) ? (uint32_t)src.x1 + 1U : 512U);
    if (src.y1 > 0.0f) v->grown_y = max_u32(v->grown_y, (src.y1 < 512.0f) ? (uint32_t)src.y1 + 1U : 512U);

    GeSelfCopy *s = &c->self;
    if (!s->valid || s->vram_off != off || v->grown_x > s->have_x || v->grown_y > s->have_y ||
        rects_overlap(&src, &s->dirty)) {
        /* Reading and writing different tiles is safe without a copy */
        const float tile  = (float)(SCE_GXM_TILE_SIZEX / GE_SCALE_FACTOR);
        GeRectF     tiles = {
            __builtin_floorf(dst.x0 / tile) * tile, __builtin_floorf(dst.y0 / tile) * tile,
            __builtin_ceilf(dst.x1 / tile) * tile,  __builtin_ceilf(dst.y1 / tile) * tile
        };
        if (!rects_meet(&src, &tiles) || !self_copy_take(c, v))
            return;
    }

    rect_add(&s->dirty, dst.x0, dst.y0);
    rect_add(&s->dirty, dst.x1, dst.y1);
    s->active     = 1;
    s->last_frame = c->frame_no;
}

/* What to sample for target v */
const SceGxmTexture *geVfbTexture(const GxmGeCtx *c, const GeVfb *v)
{
    return (c->self.active && c->self.vram_off == v->vram_off) ? &c->self.tex : &v->tex;
}

/* ---- XSTART Block Transfer (RAM->VRAM, VRAM->VRAM, VRAM->RAM) ---- */

static void lookup_pic_free(GeLookupPic *p)
{
    if (p->mem != NULL)
        geGpuFree(p->uid, p->mem);
    sceClibMemset(p, 0, sizeof(*p));
}

static int lookup_pic_alloc(GxmGeCtx *c, GeLookupPic *p, uint32_t w, uint32_t h)
{
    uint32_t gw = ge_align_up(w * GE_SCALE_FACTOR, SCE_GXM_TILE_SIZEX);
    uint32_t gh = ge_align_up(h * GE_SCALE_FACTOR, SCE_GXM_TILE_SIZEY);
    int      in_cdram;

    p->mem = alloc_buffer(c, (gw * gh + GE_LOOKUP_PALS * 256U) * 4U, SCE_GXM_COLOR_SURFACE_ALIGNMENT,
                          &p->uid, &in_cdram);
    if (p->mem == NULL)
        return 0;
    return sceGxmColorSurfaceInit(&p->surf, SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR, SCE_GXM_COLOR_SURFACE_TILED,
                                  SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                  gw, gh, gw, p->mem) >= 0 &&
           sceGxmTextureInitTiled(&p->tex, p->mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, gw, gh, 1U) >= 0;
}

static int lookup_pic_make(GxmGeCtx *c, GeVfb *v, GeLookupPic *p)
{
    uint32_t   gw = ge_align_up(p->w * GE_SCALE_FACTOR, SCE_GXM_TILE_SIZEX);
    uint32_t   gh = ge_align_up(p->h * GE_SCALE_FACTOR, SCE_GXM_TILE_SIZEY);
    GeRtEntry *rt = rt_pool_get(c, gw, gh);
    if (rt == NULL)
        return 0;

    p->pal_slot   = (p->pal_slot + 1U) % GE_LOOKUP_PALS;
    uint32_t *pal = (uint32_t *)p->mem + gw * gh + p->pal_slot * 256U;
    sceClibMemcpy(pal, p->palette, sizeof(p->palette));
    __asm__ volatile("dsb sy" ::: "memory");

    GeLookupPass  pass;
    SceGxmTexture src = v->tex;
    sceClibMemset(&pass, 0, sizeof(pass));
    if (sceGxmTextureInitLinear(&pass.palette, pal, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 256U, 1U, 0U) < 0)
        return 0;
    sceGxmTextureSetMinFilter(&pass.palette, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&pass.palette, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMinFilter(&src, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&src, SCE_GXM_TEXTURE_FILTER_POINT);

    pass.part[0] = (float)p->w / (float)v->psp_w;
    pass.part[1] = (float)p->h / (float)v->psp_h;
    ge_lookup16_uniforms(p->clut, v->psp_fmt == GE_PSM_4444, pass.steps, pass.to_pal);
    if (!blit_fs_submit(c, rt, &p->surf, gw, gh, &src, NULL, NULL, &pass))
        return 0;

    p->made_frame = c->frame_no + 1U;
    p->made_scene = v->scene_count;
    return 1;
}

static int lookup_pic_is_current(const GxmGeCtx *c, const GeVfb *v, const GeLookupPic *p)
{
    return p->made_frame == c->frame_no + 1U && p->made_scene == v->scene_count;
}

/*
 * The top left w x h pixels of 16-bit target v, looked up in a palette. Returns NULL if that is
 * not possible.
 *
 * Making one ends the open scene, which is expensive on the main framebuffer. So the first one
 * that is asked for also renews the others that were in use lately.
 */
const SceGxmTexture *geVfbLookupPicture(GxmGeCtx *c, GeVfb *v, uint32_t w, uint32_t h, uint32_t clut,
                                        const uint32_t palette[256])
{
    GeLookupPic *p = NULL;

    if (!v->is_tiled || v->scale != GE_SCALE_FACTOR)
        return NULL;
    if (c->in_scene && c->cur_vfb == v)
        geVfbEndSceneSubmit(c);

    for (uint32_t i = 0; i < GE_LOOKUP_PICS && p == NULL; ++i) {
        GeLookupPic *q = &c->lookup_pics[i];
        if (q->vram_off == v->vram_off && q->w == w && q->h == h && q->clut == clut)
            p = q;
    }
    if (p == NULL) {
        p = &c->lookup_pics[0];
        for (uint32_t i = 1; i < GE_LOOKUP_PICS; ++i) {
            if (c->lookup_pics[i].used_frame < p->used_frame)
                p = &c->lookup_pics[i];
        }
        if (p->w != w || p->h != h) {
            if (p->mem != NULL) {
                geVfbEndScene(c);
                sceGxmFinish(c->gxm);
            }
            lookup_pic_free(p);
            if (!lookup_pic_alloc(c, p, w, h)) {
                lookup_pic_free(p);
                return NULL;
            }
        }
        p->vram_off   = v->vram_off;
        p->w          = w;
        p->h          = h;
        p->clut       = clut;
        p->made_frame = 0U;
    }
    if (__builtin_memcmp(p->palette, palette, sizeof(p->palette)) != 0) {
        sceClibMemcpy(p->palette, palette, sizeof(p->palette));
        p->made_frame = 0U;
    }
    p->used_frame = c->frame_no + 1U;
    if (lookup_pic_is_current(c, v, p))
        return &p->tex;

    geVfbEndSceneSubmit(c);
    if (v->needs_restore_slot >= 0)
        vfb_ensure_restored_submit(c, v);
    for (uint32_t i = 0; i < GE_LOOKUP_PICS; ++i) {
        GeLookupPic *q = &c->lookup_pics[i];
        if (q->w != 0U && q->vram_off == v->vram_off && c->frame_no + 1U - q->used_frame <= 2U &&
            !lookup_pic_is_current(c, v, q))
            lookup_pic_make(c, v, q);
    }
    return lookup_pic_is_current(c, v, p) ? &p->tex : NULL;
}

static void upload_ram_rect_to_vfb(GxmGeCtx *c, GeVfb *dst,
                                   const uint8_t *src_ram, uint32_t src_stride,
                                   uint32_t sx, uint32_t sy,
                                   uint32_t dx, uint32_t dy,
                                   uint32_t w, uint32_t h,
                                   uint32_t bpp_mode, uint32_t psp_fmt)
{
    if (!dst || !src_ram || !c->readback_mem || w == 0 || h == 0)
        return;
    if (w > 512U) w = 512U;
    if (h > 272U) h = 272U;

    uint32_t *stage = (uint32_t *)c->readback_mem;
    uint32_t  st_stride = ge_align_up(w, 16U);

    for (uint32_t y = 0; y < h; ++y) {
        uint32_t *row_out = stage + y * st_stride;
        if (bpp_mode == 1U || psp_fmt == GE_PSM_8888) {
            const uint32_t *row_in = (const uint32_t *)src_ram + (sy + y) * src_stride + sx;
            sceClibMemcpy(row_out, row_in, w * 4U);
        } else {
            const uint16_t *row_in = (const uint16_t *)src_ram + (sy + y) * src_stride + sx;
            if (psp_fmt == GE_PSM_5650) {
                for (uint32_t x = 0; x < w; ++x) row_out[x] = psp_5650_to_8888(row_in[x]);
            } else if (psp_fmt == GE_PSM_5551) {
                for (uint32_t x = 0; x < w; ++x) row_out[x] = psp_5551_to_8888(row_in[x]);
            } else {
                for (uint32_t x = 0; x < w; ++x) row_out[x] = psp_4444_to_8888(row_in[x]);
            }
        }
    }

    SceGxmTexture st_tex;
    if (sceGxmTextureInitLinearStrided(&st_tex, stage,
                                       SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                                       w, h, st_stride * 4U) < 0)
        return;

    sceGxmTextureSetMagFilter(&st_tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetUAddrMode(&st_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&st_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);

    float s = (float)dst->scale;
    blit_rect_to_surface(c, dst->rt_entry, &dst->color_surf, dst->gxm_w, dst->gxm_h,
                         &st_tex,
                         (float)dx * s, (float)dy * s,
                         (float)(dx + w) * s, (float)(dy + h) * s,
                         0.0f, 0.0f, 1.0f, 1.0f);

    dst->last_draw_frame   = c->frame_no;
    dst->drawn_this_frame  = 1;
    dst->has_ever_drawn    = 1;
    dst->dirty_for_present = 1;
}

static void readback_vfb_rect_to_ram(GxmGeCtx *c, GeVfb *src,
                                     uint8_t *dst_ram, uint32_t dst_stride,
                                     uint32_t sx, uint32_t sy,
                                     uint32_t dx, uint32_t dy,
                                     uint32_t w, uint32_t h,
                                     uint32_t bpp_mode, uint32_t psp_fmt)
{
    if (!src || !dst_ram || !c->readback_mem || w == 0 || h == 0)
        return;

    geVfbEndScene(c);
    if (src->needs_restore_slot >= 0)
        vfb_ensure_restored_submit(c, src);
    sceGxmFinish(c->gxm);

    uint32_t *down_buf    = (uint32_t *)c->readback_mem;
    uint32_t  down_stride = 512U;
    uint32_t  mw          = (src->psp_w < 512U) ? src->psp_w : 512U;
    uint32_t  mh          = (src->psp_h < 272U) ? src->psp_h : 272U;

    if (src->is_tiled) {
        /* Hardware bilinear downscale directly from TILED VFB into linear readback buffer */
        GeRtEntry         *rb_rt = rt_pool_get(c, 480U, 272U);
        SceGxmColorSurface rb_surf;
        if (rb_rt == NULL)
            return;     /* better what the game has there than leftovers of another transfer */
        if (sceGxmColorSurfaceInit(&rb_surf,
                                   SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR,
                                   SCE_GXM_COLOR_SURFACE_LINEAR,
                                   SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                   SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                   480U, 272U, down_stride, down_buf) == 0) {
            float dw = (mw <= 480U) ? (float)mw : 480.0f;
            float dh = (mh <= 272U) ? (float)mh : 272.0f;
            blit_rect_to_surface(c, rb_rt, &rb_surf, 480U, 272U,
                                 &src->tex, 0.0f, 0.0f, dw, dh,
                                 0.0f, 0.0f, 1.0f, 1.0f);
            sceGxmFinish(c->gxm);
        }
    } else if (src->gxm_w == GE_NATIVE_W && src->gxm_h == GE_NATIVE_H) {
        /* Fast hardware 2x box downscale for linear 960x544 surfaces */
        int err = sceGxmTransferDownscale(
            SCE_GXM_TRANSFER_FORMAT_U8U8U8U8_ABGR, src->mem,
            0, 0, GE_NATIVE_W, GE_NATIVE_H, src->gxm_stride * 4U,
            SCE_GXM_TRANSFER_FORMAT_U8U8U8U8_ABGR, down_buf,
            0, 0, down_stride * 4U,
            NULL, 0, NULL);
        if (err == 0)
            sceGxmTransferFinish();
    } else {
        /* Generic CPU 2x2 downsample for linear arbitrarily sized RTTs */
        const uint32_t *s32 = (const uint32_t *)src->mem;
        uint32_t ss = src->gxm_stride;
        uint32_t sc = src->scale;

        for (uint32_t y = 0; y < mh; ++y) {
            uint32_t *out = down_buf + y * down_stride;
            const uint32_t *r0 = s32 + (y * sc) * ss;
            for (uint32_t x = 0; x < mw; ++x)
                out[x] = r0[x * sc];
        }
    }

    /* Pack requested sub-rect into PSP RAM */
    for (uint32_t y = 0; y < h; ++y) {
        if (sy + y >= 272U)
            break;
        const uint32_t *row_in = down_buf + (sy + y) * down_stride + sx;
        if (bpp_mode == 1U || psp_fmt == GE_PSM_8888) {
            uint32_t *row_out = (uint32_t *)dst_ram + (dy + y) * dst_stride + dx;
            sceClibMemcpy(row_out, row_in, w * 4U);
        } else {
            uint16_t *row_out = (uint16_t *)dst_ram + (dy + y) * dst_stride + dx;
            if (psp_fmt == GE_PSM_5650) {
                for (uint32_t x = 0; x < w; ++x) row_out[x] = psp_8888_to_5650(row_in[x]);
            } else if (psp_fmt == GE_PSM_5551) {
                for (uint32_t x = 0; x < w; ++x) row_out[x] = psp_8888_to_5551(row_in[x]);
            } else {
                for (uint32_t x = 0; x < w; ++x) row_out[x] = psp_8888_to_4444(row_in[x]);
            }
        }
    }
}

/* ---- Screen Areas Copied to PSP RAM and Back ---- */

static void ram_copy_free(GeRamCopy *r)
{
    if (r->mem != NULL)
        geGpuFree(r->uid, r->mem);
    sceClibMemset(r, 0, sizeof(*r));
}

/*
 * What goes back to the screen keeps every pixel. A texture gets the resolution the game asked
 * for: Naruto: Ultimate Ninja Impact blurs its picture by stretching 64x64 pixels of it over the
 * screen, and more detail than that turns the blur into a second, ghostly picture.
 */
static uint32_t ram_copy_scale(const GxmGeCtx *c, const GeRamCopy *r)
{
    int drawn = (r->drawn_frame != 0U && c->frame_no + 1U - r->drawn_frame <= 1U);
    return drawn ? 1U : GE_SCALE_FACTOR;
}

/* Enough of the memory to notice when the game writes something else there */
static uint32_t ram_copy_hash(const GeRamCopy *r)
{
    const uint32_t *p     = (const uint32_t *)ge_psp_ram_ptr(r->addr);
    uint32_t        words = (r->stride * r->h * ((r->fmt == GE_PSM_8888) ? 4U : 2U)) >> 2;
    uint32_t        hash  = 2166136261U;

    if (p == NULL)
        return 0U;
    for (uint32_t i = 0; i < 32U; ++i)
        hash = (hash ^ p[(words * i) >> 5]) * 16777619U;
    return hash;
}

/*
 * Something of the GE reads this memory. Returns the copy to use instead, or NULL if what is
 * in RAM is up to date.
 */
const GeRamCopy *geRamCopyUse(GxmGeCtx *c, uint32_t addr, uint32_t stride, uint32_t fmt, int as_texture)
{
    addr &= GE_ADDR_MASK;
    for (uint32_t i = 0; i < GE_RAM_COPIES; ++i) {
        GeRamCopy *r = &c->ram_copies[i];
        if (r->addr != addr || r->stride != stride || r->fmt != fmt)
            continue;

        r->used_frame = c->frame_no + 1U;
        if (as_texture)
            r->drawn_frame = r->used_frame;
        if (r->live && (c->frame_no - r->last_frame > 1U || ram_copy_hash(r) != r->check)) {
            r->live = 0;
            r->seen = 0U;
        }
        return r->live ? r : NULL;
    }
    return NULL;
}

static int ram_copy_alloc(GxmGeCtx *c, GeRamCopy *r, uint32_t scale)
{
    uint32_t gw = ge_align_up(r->w * scale, SCE_GXM_TILE_SIZEX);
    uint32_t gh = ge_align_up(r->h * scale, SCE_GXM_TILE_SIZEY);
    int      in_cdram;

    r->mem = alloc_buffer(c, gw * gh * 4U, SCE_GXM_COLOR_SURFACE_ALIGNMENT, &r->uid, &in_cdram);
    if (r->mem == NULL)
        return 0;
    r->scale = scale;
    r->gxm_w = gw;
    r->gxm_h = gh;
    return sceGxmColorSurfaceInit(&r->surf, SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR, SCE_GXM_COLOR_SURFACE_TILED,
                                  SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                  gw, gh, gw, r->mem) >= 0 &&
           sceGxmTextureInitTiled(&r->tex, r->mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, gw, gh, 1U) >= 0;
}

/*
 * A block transfer from target v to PSP RAM is about to happen. Returns 1 if it was made on the
 * GPU. Otherwise *track is what ram_copy_done() needs after the real one, or NULL.
 */
static int ram_copy_make(GxmGeCtx *c, GeVfb *v, uint32_t dst_addr, uint32_t stride,
                         uint32_t sx, uint32_t sy, uint32_t w, uint32_t h, uint32_t fmt,
                         GeRamCopy **track)
{
    uint32_t   addr = dst_addr & GE_ADDR_MASK;
    GeRamCopy *r    = NULL;

    *track = NULL;
    if (w > GE_RAM_COPY_SIZE || h > GE_RAM_COPY_SIZE || stride < w || !v->is_tiled ||
        sx + w > v->psp_w || sy + h > v->psp_h)
        return 0;

    for (uint32_t i = 0; i < GE_RAM_COPIES && r == NULL; ++i) {
        if (c->ram_copies[i].addr == addr)
            r = &c->ram_copies[i];
    }
    if (r == NULL) {
        r = &c->ram_copies[0];
        for (uint32_t i = 1; i < GE_RAM_COPIES; ++i) {
            if (c->ram_copies[i].addr == 0U || c->ram_copies[i].last_frame < r->last_frame)
                r = &c->ram_copies[i];
            if (r->addr == 0U)
                break;
        }
    }
    if (r->addr != addr || r->stride != stride || r->w != w || r->h != h || r->fmt != fmt) {
        if (r->mem != NULL) {
            geVfbEndScene(c);
            sceGxmFinish(c->gxm);
        }
        ram_copy_free(r);
        r->addr   = addr;
        r->stride = stride;
        r->w      = w;
        r->h      = h;
        r->fmt    = fmt;
    } else if (r->last_frame != c->frame_no) {
        r->seen = (c->frame_no - r->last_frame <= 1U) ? r->seen + 1U : 0U;
    }
    r->last_frame = c->frame_no;

    uint32_t scale = ram_copy_scale(c, r);
    if (r->mem != NULL && r->scale != scale) {
        geVfbEndScene(c);
        sceGxmFinish(c->gxm);
        geGpuFree(r->uid, r->mem);
        r->mem = NULL;
    }

    /*
     * The render target is looked up every time and after the memory: whenever memory runs
     * short, reclaim_idle_buffer() may destroy any that no screen buffer uses.
     */
    int        used = (r->used_frame != 0U && c->frame_no + 1U - r->used_frame <= 1U);
    GeRtEntry *rt   = NULL;
    if (!GE_DEBUG_NO_RAM_COPY && r->seen >= GE_RAM_COPY_FRAMES && used && ram_copy_hash(r) == r->check &&
        (r->mem != NULL || ram_copy_alloc(c, r, scale)))
        rt = rt_pool_get(c, r->gxm_w, r->gxm_h);
    if (rt == NULL) {
        r->live = 0;
        *track  = r;
        return 0;
    }

    geVfbEndScene(c);
    if (v->needs_restore_slot >= 0)
        vfb_ensure_restored_submit(c, v);
    r->live = blit_rect_to_surface_ex(c, rt, &r->surf, r->gxm_w, r->gxm_h, &v->tex,
                                      0.0f, 0.0f, (float)(w * scale), (float)(h * scale),
                                      (float)sx / (float)v->psp_w,       (float)sy / (float)v->psp_h,
                                      (float)(sx + w) / (float)v->psp_w, (float)(sy + h) / (float)v->psp_h,
                                      NULL, NULL);
    if (!r->live)
        *track = r;
    return r->live;
}

static void ram_copy_done(GeRamCopy *r)
{
    if (r != NULL)
        r->check = ram_copy_hash(r);
}

/* 64 KiB eDRAM page bitmask covering [off, end) */
static inline uint32_t vram_span_pages(uint32_t off, uint32_t end)
{
    uint32_t p0 = off >> 16;
    uint32_t p1 = (end - 1U) >> 16;
    return (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);
}

/*
 * Merge the XSTART overlays intersecting [off, end) into canonical vram_shadow
 * (called on Core 2 only). Only in-flight readers of the bytes being overwritten
 * are waited for:
 *   - Core 0/1 vertex workers decoding from vram_shadow -> geVjobWaitWorkers
 *   - Core 3 textures / CLUTs decoding from vram_shadow -> geSubmitDrain
 */
void geVramShadowCommitRange(GxmGeCtx *c, uint32_t off, uint32_t end)
{
    if (c->xstart_ov_cnt == 0U || end <= off)
        return;
    if (end > PSP_VRAM_SIZE)
        end = PSP_VRAM_SIZE;
    if ((c->xstart_ov_pages & vram_span_pages(off, end)) == 0U)
        return;

    uint32_t left  = 0U;
    uint32_t pages = 0U;

    for (uint32_t i = 0; i < c->xstart_ov_cnt; ++i) {
        GeXstartOv ov = c->xstart_ov[i];
        uint32_t   pm = vram_span_pages(ov.off, ov.end);

        if (ov.end <= off || ov.off >= end) {
            c->xstart_ov[left++] = ov;
            pages               |= pm;
            continue;
        }

        if ((c->vjob_vram_pages & pm) != 0U)
            geVjobWaitWorkers(c);
        if (((c->sub_vram_pages | c->vram_tex_pages) & pm) != 0U)
            geSubmitDrain(c);

        uint32_t len = ov.end - ov.off;
        if (c->vram_shadow != NULL)
            sceClibMemcpy(c->vram_shadow + ov.off, ov.ptr, len);
        if ((c->vram_tex_pages & pm) != 0U)
            geTexCacheInvalidateVramRange(c, ov.off, len);
        c->frame_ov_commits++;
        c->frame_ov_bytes += len;

        if (c->xov_fast_off == ov.off) {
            c->xov_fast_off = 0U;
            c->xov_fast_end = 0U;
            c->xov_fast_ptr = NULL;
        }
    }

    c->xstart_ov_cnt   = left;
    c->xstart_ov_pages = pages;
}

void geVramShadowCommitOverlays(GxmGeCtx *c)
{
    geVramShadowCommitRange(c, 0U, PSP_VRAM_SIZE);
}

/* Mirror raw GE XSTART / DMAC writes into c->vram_shadow (or zero-stall xstart_slab!) */
static void vram_shadow_copy_rect(GxmGeCtx *c, const uint8_t *src_base, uint32_t src_limit,
                                  uint32_t sbw, uint32_t sx, uint32_t sy,
                                  uint32_t doff, uint32_t dbw, uint32_t dx, uint32_t dy,
                                  uint32_t w, uint32_t h, uint32_t bpp, int allow_overlay)
{
    if (!c->vram_shadow || !src_base || w == 0U || h == 0U)
        return;

    uint32_t row_bytes = w * bpp;
    uint32_t first_off = (doff + (dy * dbw + dx) * bpp) & PSP_VRAM_MASK;
    uint32_t span_end  = first_off + ((h - 1U) * dbw * bpp) + row_bytes;
    if (span_end > PSP_VRAM_SIZE)
        span_end = PSP_VRAM_SIZE;
    if (span_end <= first_off)
        return;

    uint32_t p0          = first_off >> 16;
    uint32_t p1          = (span_end - 1U) >> 16;
    uint32_t pmask       = (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);
    uint32_t total_bytes = row_bytes * h;

    /*
     * Zero-copy XSTART overlay path:
     * Streaming engines (e.g. GoW) push ~2 MiB/frame of vertices and mini display
     * lists through a handful of small eDRAM buffers. PSP Main RAM cannot change
     * within a mem_epoch, so a contiguous RAM->eDRAM transfer only has to record
     * that [off, end) currently aliases its RAM source: the parser and Core 0/1
     * then read the L1-cached RAM mirror directly and nothing is copied. Overlays
     * still live when RAM may change are merged by geVramShadowCommitOverlays().
     */
    if (allow_overlay && sbw == w && dbw == w && sx == 0U && dx == 0U &&
        total_bytes <= 256U * 1024U && (first_off + total_bytes) <= PSP_VRAM_SIZE &&
        (c->vram_page_valid & pmask) == pmask) {
        uint32_t soff = sy * row_bytes;
        if (soff < src_limit) {
            uint32_t n = total_bytes;
            if (soff + n > src_limit)
                n = src_limit - soff;

            const uint8_t *ov_ptr = src_base + soff;
            int            direct = (c->ram_cached_ok &&
                                     (((uint32_t)(uintptr_t)ov_ptr ^ first_off) & 3U) == 0U);
            if (n > 0U && (direct || c->xstart_slab != NULL)) {
                if (c->xstart_ov_cnt + 2U >= GE_XSTART_MAX_OVS)
                    geVramShadowCommitOverlays(c);

                if (!direct) {
                    uint32_t slab_off = ge_align_up(c->xstart_slab_head, 16U);
                    if (slab_off + n > GE_XSTART_SLAB_SIZE) {
                        /* Workers may still be reading older slab slices: wait before reuse */
                        geVramShadowCommitOverlays(c);
                        geVjobWaitWorkers(c);
                        slab_off = 0U;
                    }
                    sceClibMemcpy(c->xstart_slab + slab_off, ov_ptr, n);
                    ov_ptr              = c->xstart_slab + slab_off;
                    c->xstart_slab_head = slab_off + n;
                }

                /* Maintain strictly pairwise-disjoint live overlay spans */
                uint32_t ns  = first_off;
                uint32_t ne  = first_off + n;
                uint32_t cnt = c->xstart_ov_cnt;
                for (uint32_t i = 0; i < cnt; ) {
                    GeXstartOv *ov = &c->xstart_ov[i];
                    uint32_t    a  = ov->off;
                    uint32_t    b  = ov->end;
                    if (b <= ns || a >= ne) {
                        i++;
                    } else if (ns <= a && ne >= b) {
                        c->xstart_ov[i] = c->xstart_ov[--cnt];
                    } else if (ns <= a && ne < b) {
                        ov->ptr += (ne - a);
                        ov->off  = ne;
                        i++;
                    } else if (ns > a && ne >= b) {
                        ov->end = ns;
                        i++;
                    } else {
                        /* New span strictly inside [a, b): split into [a, ns) + [ne, b) */
                        c->xstart_ov[cnt].off = ne;
                        c->xstart_ov[cnt].end = b;
                        c->xstart_ov[cnt].ptr = ov->ptr + (ne - a);
                        cnt++;
                        ov->end = ns;
                        i++;
                    }
                }

                c->xstart_ov[cnt].off = ns;
                c->xstart_ov[cnt].end = ne;
                c->xstart_ov[cnt].ptr = ov_ptr;
                c->xstart_ov_cnt      = cnt + 1U;
                c->xstart_ov_pages   |= pmask;
                c->xov_fast_off       = ns;
                c->xov_fast_end       = ne;
                c->xov_fast_ptr       = ov_ptr;

                c->vram_page_valid         |= pmask;
                c->vram_xstart_pages       |= pmask;
                c->vram_bounced_this_frame |= pmask;

                if (ge_is_psp_vram(c->ge.clut_cbp)) {
                    uint32_t coff = c->ge.clut_cbp & PSP_VRAM_MASK;
                    if (coff < ne && (coff + 1024U) > ns) {
                        c->ge.clut_hash = 0U;
                        c->ge.clut_vram_epoch++;
                    }
                }
                return;
            }
        }
    }

    geVramShadowCommitRange(c, first_off, span_end);

    /*
     * Split async hazard waits cleanly:
     *   - Core 0/1 vertex workers reading eDRAM vertices -> geVjobWaitWorkers (ZERO Core 3 stall!)
     *   - Core 3 reading eDRAM textures/CLUTs            -> geSubmitDrain (NO scene end!)
     */
    if ((c->vjob_vram_pages & pmask) != 0U)
        geVjobWaitWorkers(c);
    if (((c->sub_vram_pages | c->vram_tex_pages) & pmask) != 0U)
        geSubmitDrain(c);

    /* Bounce any uninitialized sibling bytes in partially overwritten 64 KiB pages first */
    if ((c->vram_page_valid & pmask) != pmask)
        (void)gePspDataPtr(c, PSP_VRAM_BASE + first_off, span_end - first_off, NULL);

    /* Fast single-memcpy path for contiguous linear XSTART blocks (e.g. 128x196 vertex/DL DMAs!) */
    if (sbw == w && dbw == w && sx == 0U && dx == 0U &&
        (first_off + total_bytes) <= PSP_VRAM_SIZE) {
        uint32_t soff = sy * row_bytes;
        if (soff < src_limit) {
            uint32_t n = total_bytes;
            if (soff + n > src_limit)
                n = src_limit - soff;
            if (n > 0U)
                sceClibMemcpy(c->vram_shadow + first_off, src_base + soff, n);
        }
    } else {
        for (uint32_t y = 0; y < h; ++y) {
            uint32_t soff = ((sy + y) * sbw + sx) * bpp;
            uint32_t dcur = (doff + ((dy + y) * dbw + dx) * bpp) & PSP_VRAM_MASK;
            if (soff >= src_limit)
                break;
            uint32_t n = row_bytes;
            if (soff + n > src_limit)
                n = src_limit - soff;
            if (dcur + n > PSP_VRAM_SIZE)
                n = PSP_VRAM_SIZE - dcur;
            if (n > 0U)
                sceClibMemcpy(c->vram_shadow + dcur, src_base + soff, n);
        }
    }

    c->vram_page_valid         |= pmask;
    c->vram_xstart_pages       |= pmask;
    c->vram_bounced_this_frame |= pmask;
    if ((c->vram_tex_pages & pmask) != 0U)
        geTexCacheInvalidateVramRange(c, first_off, span_end - first_off);

    if (ge_is_psp_vram(c->ge.clut_cbp)) {
        uint32_t coff = c->ge.clut_cbp & PSP_VRAM_MASK;
        if (coff < span_end && (coff + 1024U) > first_off) {
            c->ge.clut_hash = 0U;
            c->ge.clut_vram_epoch++;
        }
    }
}

void geVfbHandleXstart(GxmGeCtx *c, uint32_t xstart_arg)
{
    const GeState *ge = &c->ge;
    uint32_t bpp32 = xstart_arg & 1U;
    uint32_t bpp   = bpp32 ? 4U : 2U;

    uint32_t src_addr = (ge->regs[GE_CMD_TRXSBP] & 0x00FFFFFFU)
                      | ((ge->regs[GE_CMD_TRXSBW] & 0x00FF0000U) << 8);
    uint32_t src_bw   = ge->regs[GE_CMD_TRXSBW] & 0xFFFFU;

    uint32_t dst_addr = (ge->regs[GE_CMD_TRXDBP] & 0x00FFFFFFU)
                      | ((ge->regs[GE_CMD_TRXDBW] & 0x00FF0000U) << 8);
    uint32_t dst_bw   = ge->regs[GE_CMD_TRXDBW] & 0xFFFFU;

    uint32_t sx = (ge->regs[GE_CMD_XPOS1] >>  0) & 0x3FFU;
    uint32_t sy = (ge->regs[GE_CMD_XPOS1] >> 10) & 0x3FFU;
    uint32_t dx = (ge->regs[GE_CMD_XPOS2] >>  0) & 0x3FFU;
    uint32_t dy = (ge->regs[GE_CMD_XPOS2] >> 10) & 0x3FFU;
    uint32_t w  = ((ge->regs[GE_CMD_XSIZE] >>  0) & 0x3FFU) + 1U;
    uint32_t h  = ((ge->regs[GE_CMD_XSIZE] >> 10) & 0x3FFU) + 1U;

    uint32_t psp_fmt  = ge->regs[GE_CMD_FPF] & 0x3U;
    uint32_t src_vram = ge_is_psp_vram(src_addr);
    uint32_t dst_vram = ge_is_psp_vram(dst_addr);
    uint32_t sbw      = src_bw ? src_bw : w;
    uint32_t dbw      = dst_bw ? dst_bw : w;

    if (dst_vram) {
        uint32_t doff = dst_addr & PSP_VRAM_MASK;
        for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i) {
            if (c->depths[i].in_use && c->depths[i].zbp_off == doff)
                c->depths[i].z_clean_valid = 0;
        }
    }

    c->frame_xstarts++;
    if (c->telem && c->telem->capturing_f2) {
        geTelemRecordAnom(c, "XSTART %08X(%u,%u)->%08X(%u,%u) %ux%u bpp32=%u",
                          (unsigned)src_addr, (unsigned)sx, (unsigned)sy,
                          (unsigned)dst_addr, (unsigned)dx, (unsigned)dy,
                          (unsigned)w, (unsigned)h, (unsigned)bpp32);
    }

    /* Block copies out of eDRAM and any write to PSP RAM need fully merged overlays */
    if (src_vram || !dst_vram)
        geVramShadowCommitOverlays(c);

    if (src_vram && dst_vram) {
        geSubmitDrain(c);
        uint32_t soff = src_addr & PSP_VRAM_MASK;
        uint32_t doff = dst_addr & PSP_VRAM_MASK;
        GeVfb   *sv   = vfb_find_by_off(c, soff);
        GeVfb   *dv   = vfb_find_by_off(c, doff);
        if (sv || dv) {
            geVfbEndScene(c);
            if (!dv && sv)
                dv = vfb_create(c, doff, dst_bw ? dst_bw : sv->psp_stride,
                                sv->psp_w, sv->psp_h, psp_fmt,
                                vfb_is_known_main_off(c, doff));
        }
        if (sv && dv) {
            if (sv->needs_restore_slot >= 0)
                vfb_ensure_restored_submit(c, sv);
            if (dx == 0U && dy == 0U && w >= dv->psp_w && h >= dv->psp_h)
                dv->needs_restore_slot = -1;
            else if (dv->needs_restore_slot >= 0)
                vfb_ensure_restored_submit(c, dv);
            float u0 = (float)sx / (float)sv->psp_w;
            float v0 = (float)sy / (float)sv->psp_h;
            float u1 = (float)(sx + w) / (float)sv->psp_w;
            float v1 = (float)(sy + h) / (float)sv->psp_h;
            float ds = (float)dv->scale;
            blit_rect_to_surface(c, dv->rt_entry, &dv->color_surf, dv->gxm_w, dv->gxm_h,
                                 &sv->tex,
                                 (float)dx * ds, (float)dy * ds,
                                 (float)(dx + w) * ds, (float)(dy + h) * ds,
                                 u0, v0, u1, v1);
            dv->last_draw_frame   = c->frame_no;
            dv->drawn_this_frame  = 1;
            dv->has_ever_drawn    = 1;
            dv->dirty_for_present = 1;
        } else if (c->vram_shadow) {
            uint32_t savail = 0U;
            const uint8_t *sp = (const uint8_t *)gePspDataPtr(c, src_addr, w * bpp, &savail);
            if (sp && savail > 0U)
                vram_shadow_copy_rect(c, sp, savail, sbw, sx, sy, doff, dbw, dx, dy, w, h, bpp, 0);
        }
    } else if (!src_vram && dst_vram) {
        uint32_t       sphys   = src_addr & GE_ADDR_MASK;
        uint32_t       doff    = dst_addr & PSP_VRAM_MASK;
        uint32_t       slimit  = (sphys >= PSP_RAM_BASE && sphys < PSP_RAM_END)
                               ? (PSP_RAM_END - sphys) : 0U;
        const uint8_t *src_ptr = (slimit > 0U)
                               ? (const uint8_t *)ge_psp_ram_ptr(src_addr) : NULL;

        /* An area of the screen going back where it came from */
        const GeRamCopy *rc = NULL;
        for (uint32_t i = 0; i < GE_RAM_COPIES && rc == NULL; ++i) {
            if (c->ram_copies[i].addr == sphys && sphys != 0U) {
                geSubmitDrain(c);
                rc = geRamCopyUse(c, src_addr, sbw, psp_fmt, 0);
                break;
            }
        }
        GeVfb *back = (rc != NULL) ? vfb_find_by_off(c, doff) : NULL;
        if (back != NULL && sx + w <= rc->w && sy + h <= rc->h) {
            geVfbEndScene(c);
            if (back->needs_restore_slot >= 0)
                vfb_ensure_restored_submit(c, back);
            float ds = (float)back->scale;
            float iw = (float)rc->scale / (float)rc->gxm_w;
            float ih = (float)rc->scale / (float)rc->gxm_h;
            blit_rect_to_surface(c, back->rt_entry, &back->color_surf, back->gxm_w, back->gxm_h, &rc->tex,
                                 (float)dx * ds, (float)dy * ds,
                                 (float)(dx + w) * ds, (float)(dy + h) * ds,
                                 (float)sx * iw, (float)sy * ih,
                                 (float)(sx + w) * iw, (float)(sy + h) * ih);
            back->last_draw_frame   = c->frame_no;
            back->drawn_this_frame  = 1;
            back->has_ever_drawn    = 1;
            back->dirty_for_present = 1;
            return;
        }

        if (src_ptr) {
            /* L1-cached mirror streams ~3x faster than uncached and is what overlays alias */
            const uint8_t *cpu_ptr = c->ram_cached_ok
                                   ? (const uint8_t *)(uintptr_t)(sphys + c->ram_vaddr_bias)
                                   : src_ptr;
            vram_shadow_copy_rect(c, cpu_ptr, slimit, sbw, sx, sy, doff, dbw, dx, dy, w, h, bpp, 1);
        }

        /* Only end scene & upload to a 2x VFB if doff targets a real VFB or display FB blit! */
        if ((ge->regs[GE_CMD_FBP] & PSP_VRAM_MASK) == doff)
            geSubmitDrain(c);
        GeVfb *dv = vfb_find_by_off(c, doff);
        int    is_fb_blit = (dv != NULL) || (dst_bw == 512U && w >= 256U && h >= 128U);
        if (src_ptr && is_fb_blit) {
            geVfbEndScene(c);
            if (!dv)
                dv = vfb_create(c, doff, 512U, 480U, 272U, psp_fmt,
                                vfb_is_known_main_off(c, doff));
            if (dv) {
                if (dx == 0U && dy == 0U && w >= dv->psp_w && h >= dv->psp_h)
                    dv->needs_restore_slot = -1;
                else if (dv->needs_restore_slot >= 0)
                    vfb_ensure_restored_submit(c, dv);
                upload_ram_rect_to_vfb(c, dv, src_ptr, sbw,
                                       sx, sy, dx, dy, w, h, bpp32, psp_fmt);
            }
        }
    } else if (src_vram && !dst_vram) {
        geSubmitDrain(c);
        uint8_t *dst_ptr = (uint8_t *)ge_psp_ram_ptr(dst_addr);
        GeVfb   *sv      = vfb_find_by_off(c, src_addr & PSP_VRAM_MASK);
        if (sv && dst_ptr) {
            GeRamCopy *track = NULL;
            c->dbg_stage = 15U; /* ram_copy */
            if (dx == 0U && dy == 0U && bpp32 == (uint32_t)(psp_fmt == GE_PSM_8888) &&
                ram_copy_make(c, sv, dst_addr, dbw, sx, sy, w, h, psp_fmt, &track)) {
                c->dbg_stage = 2U;
                return;
            }
            c->dbg_stage = 16U; /* readback */
            readback_vfb_rect_to_ram(c, sv, dst_ptr, dbw,
                                     sx, sy, dx, dy, w, h, bpp32, psp_fmt);
            ram_copy_done(track);
            c->dbg_stage = 2U;
        } else if (dst_ptr && c->vram_shadow) {
            uint32_t savail = 0U;
            const uint8_t *sp = (const uint8_t *)gePspDataPtr(c, src_addr, w * bpp, &savail);
            if (sp && savail > 0U) {
                for (uint32_t y = 0; y < h; ++y) {
                    uint32_t soff = ((sy + y) * sbw + sx) * bpp;
                    if (soff + w * bpp > savail)
                        break;
                    sceClibMemcpy(dst_ptr + ((dy + y) * dbw + dx) * bpp, sp + soff, w * bpp);
                }
            }
        }
    } else {
        /* RAM -> RAM block copy (uncached streaming read -> uncached write; caller invalidates L1) */
        const uint8_t *sp = (const uint8_t *)ge_psp_ram_ptr(src_addr);
        uint8_t       *dp = (uint8_t *)ge_psp_ram_ptr(dst_addr);
        if (sp && dp) {
            for (uint32_t y = 0; y < h; ++y)
                sceClibMemcpy(dp + ((dy + y) * dbw + dx) * bpp,
                              sp + ((sy + y) * sbw + sx) * bpp,
                              w * bpp);
        }
    }
}

void geVfbHandleDmacToVram(GxmGeCtx *c, uint32_t dst_vram, uint32_t src_ram, uint32_t size)
{
    const uint8_t *sp = (const uint8_t *)ge_psp_ram_ptr(src_ram);
    if (!sp || size == 0U)
        return;

    uint32_t off = dst_vram & PSP_VRAM_MASK;
    for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i) {
        if (c->depths[i].in_use && c->depths[i].zbp_off == off)
            c->depths[i].z_clean_valid = 0;
    }

    if (c->vram_shadow) {
        uint32_t n = size;
        if (off + n > PSP_VRAM_SIZE)
            n = PSP_VRAM_SIZE - off;
        if (n > 0U) {
            uint32_t p0    = off >> 16;
            uint32_t p1    = (off + n - 1U) >> 16;
            uint32_t pmask = (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);
            geVramShadowCommitRange(c, off, off + n);
            if ((c->vjob_vram_pages & pmask) != 0U)
                geVjobWaitWorkers(c);
            if (((c->sub_vram_pages | c->vram_tex_pages) & pmask) != 0U)
                geSubmitDrain(c);
            if ((c->vram_page_valid & pmask) != pmask)
                (void)gePspDataPtr(c, PSP_VRAM_BASE + off, n, NULL);
            sceClibMemcpy(c->vram_shadow + off, sp, n);
            c->vram_page_valid         |= pmask;
            c->vram_bounced_this_frame |= pmask;
            if ((c->vram_tex_pages & pmask) != 0U)
                geTexCacheInvalidateVramRange(c, off, n);
        }
    }

    if (size < 64U)
        return;

    uint32_t psp_fmt = c->ge.regs[GE_CMD_FPF] & 0x3U;
    uint32_t bpp     = (psp_fmt == GE_PSM_8888) ? 4U : 2U;
    GeVfb   *dv      = vfb_find_by_off(c, off);

    if (!dv && size >= 480U * 272U * 2U) {
        geVfbEndScene(c);
        dv = vfb_create(c, off, 512U, 480U, 272U, psp_fmt,
                        vfb_is_known_main_off(c, off));
    }
    if (!dv)
        return;

    uint32_t rows = size / (dv->psp_stride * bpp);
    if (rows > dv->psp_h) rows = dv->psp_h;
    if (rows == 0)
        return;

    upload_ram_rect_to_vfb(c, dv, sp, dv->psp_stride,
                           0, 0, 0, 0, dv->psp_w, rows,
                           (bpp == 4U) ? 1U : 0U, dv->psp_fmt);
}

void geVfbHandleDmacFromVram(GxmGeCtx *c, uint32_t dst_ram, uint32_t src_vram, uint32_t size)
{
    uint8_t *dp = (uint8_t *)ge_psp_ram_ptr(dst_ram);
    if (!dp || size < 64U)
        return;
    geVramShadowCommitOverlays(c);

    GeVfb *sv = vfb_find_by_off(c, src_vram & PSP_VRAM_MASK);
    if (!sv)
        return;

    uint32_t bpp  = (sv->psp_fmt == GE_PSM_8888) ? 4U : 2U;
    uint32_t rows = size / (sv->psp_stride * bpp);
    if (rows > sv->psp_h) rows = sv->psp_h;
    if (rows == 0)
        return;

    readback_vfb_rect_to_ram(c, sv, dp, sv->psp_stride,
                             0, 0, 0, 0, sv->psp_w, rows,
                             (bpp == 4U) ? 1U : 0U, sv->psp_fmt);
}

static uint32_t pick_oldest_present_slot(const GxmGeCtx *c)
{
    /* Never overwrite present_front OR the newest GPU-completed slot (prevents time travel!) */
    int      latest_ready = -1;
    uint32_t latest_seq   = 0U;
    for (uint32_t i = 0; i < GE_PRESENT_BUFS; ++i) {
        uint32_t sub = c->present_sub_seq[i];
        if (sub != 0U && c->present_notif[i] != NULL && *c->present_notif[i] == sub) {
            if (latest_ready < 0 || (int32_t)(sub - latest_seq) > 0) {
                latest_ready = (int)i;
                latest_seq   = sub;
            }
        }
    }

    uint32_t best     = c->present_write_idx % GE_PRESENT_BUFS;
    int      have_any = 0;
    uint32_t oldest_s = 0U;
    for (uint32_t i = 0; i < GE_PRESENT_BUFS; ++i) {
        if ((int)i == c->present_front || (int)i == c->present_pending || (int)i == latest_ready)
            continue;
        uint32_t sub = c->present_sub_seq[i];
        if (sub == 0U)
            return i;
        if (!have_any || (int32_t)(sub - oldest_s) < 0) {
            best     = i;
            oldest_s = sub;
            have_any = 1;
        }
    }
    if (!have_any && (int)best == c->present_front)
        best = (best + 1U) % GE_PRESENT_BUFS;
    return best;
}

/*
 * Let the GPU fall at most one frame behind. With all three present buffers in flight, a
 * GPU-bound game (GTA: Vice City Stories) showed its input several slow frames late.
 */
static void wait_previous_present(GxmGeCtx *c)
{
    int newest = -1;
    for (uint32_t i = 0; i < GE_PRESENT_BUFS; ++i) {
        if (c->present_sub_seq[i] == 0U || c->present_notif[i] == NULL)
            continue;
        if (newest < 0 || (int32_t)(c->present_sub_seq[i] - c->present_sub_seq[newest]) > 0)
            newest = (int)i;
    }
    if (newest < 0 || *c->present_notif[newest] == c->present_sub_seq[newest])
        return;

    c->dbg_stage = 8U;  /* present_wait */
    uint64_t           t0 = sceKernelGetProcessTimeWide();
    SceGxmNotification n  = { c->present_notif[newest], c->present_sub_seq[newest] };
    sceGxmNotificationWait(&n);
    c->frame_gxm_wait_us += (sceKernelGetProcessTimeWide() - t0);
}

/*
 * Prince of Persia Revelations sets the buffer that is on screen already before it flips to
 * the one it just drew. The first of the two shows nothing new and does not end the frame,
 * but used to wait for the GPU like a real flip.
 */
int geVfbIsRepeatedFlip(const GxmGeCtx *c, uint32_t disp_top)
{
    if (disp_top == 0U || disp_top != c->last_disp_top || !c->present_valid || c->frame_draws == 0U)
        return 0;
    for (uint32_t i = 0; i < GE_MAX_VFBS; ++i) {
        const GeVfb *v = &c->vfbs[i];
        if (v->in_use && v->vram_off == (disp_top & PSP_VRAM_MASK))
            return !v->dirty_for_present;
    }
    return 0;
}

/*
 * Show a screen buffer the moment the game turns to another target, for games that never
 * flip. GTA: Vice City Stories starts each list by copying the previous picture to its only
 * screen buffer; waiting for the end of that list showed everything a whole frame late.
 */
static void present_single_buffer(GxmGeCtx *c, GeVfb *v)
{
    const GxmGeShared *s = c->shm;

    if (!v->dirty_for_present || v->gxm_w != GE_NATIVE_W || v->gxm_h != GE_NATIVE_H ||
        v->vram_off != (s->live_fb_topaddr & PSP_VRAM_MASK) || s->live_fb_topaddr == 0U ||
        c->present_notif[0] == NULL ||
        sceKernelGetProcessTimeWide() - c->last_disp_set_us <= GE_SINGLE_FB_US)
        return;

    uint32_t slot = pick_oldest_present_slot(c);
    if (c->present_sub_seq[slot] != 0U && *c->present_notif[slot] != c->present_sub_seq[slot]) {
        SceGxmNotification busy = { c->present_notif[slot], c->present_sub_seq[slot] };
        sceGxmNotificationWait(&busy);
    }
    for (uint32_t i = 0; i < GE_MAX_VFBS; ++i) {
        if (c->vfbs[i].in_use && c->vfbs[i].needs_restore_slot == (int)slot)
            vfb_ensure_restored_submit(c, &c->vfbs[i]);
    }
    vfb_ensure_restored_submit(c, v);

    /* Slot 0 marks it in flight, so that Core 0 cannot show it half drawn */
    c->present_sub_seq[slot] = 0U;
    __sync_synchronize();

    uint32_t seq = c->present_next_seq++;
    if (seq == 0U)
        seq = c->present_next_seq++;
    SceGxmNotification done = { c->present_notif[slot], seq };
    if (!blit_fs_submit(c, c->present_rt, &c->present_surf[slot], GE_NATIVE_W, GE_NATIVE_H,
                        &v->tex, NULL, &done, NULL))
        return;

    __sync_synchronize();
    c->present_sub_seq[slot] = seq;
    geDebugLagPresent(seq);
    c->present_write_idx     = (slot + 1U) % GE_PRESENT_BUFS;
    c->present_valid         = 1;
    c->present_frame_id      = c->frame_no;
    c->presented_early       = 1;
    v->dirty_for_present     = 0;
}

void geVfbPresentDisplay(GxmGeCtx *c, uint32_t disp_top, uint32_t disp_stride,
                         uint32_t disp_fmt, uint32_t disp_w, uint32_t disp_h)
{
    (void)disp_stride; (void)disp_fmt;

    geVfbEndScene(c);
    trim_depth_buffers(c);

    if (disp_top == 0 || !ge_is_psp_vram(disp_top)) {
        c->present_valid = 0;
        return;
    }

    c->last_disp_top = disp_top;

    uint32_t off = disp_top & PSP_VRAM_MASK;
    int      seen = 0;
    for (uint32_t i = 0; i < c->known_disp_fb_cnt; ++i) {
        if (c->known_disp_fbs[i] == off) {
            seen = 1;
            break;
        }
    }
    if (!seen && c->known_disp_fb_cnt < 4U)
        c->known_disp_fbs[c->known_disp_fb_cnt++] = off;

    uint64_t now = sceKernelGetProcessTimeWide();
    if (c->frame_draws > 0U || c->frame_xstarts > 0U) {
        c->last_ge_draw_us = now;
        c->idle_flips      = 0U;
    } else {
        c->idle_flips++;
    }

    GeVfb *v = vfb_find_by_off(c, off);

    /*
     * Real-time hybrid fallback:
     *   - If GE has NEVER drawn to this display FB (CPU boot screen, Disgaea,
     *     XMB), yield immediately to the PSP's own picture.
     *   - If GE previously drew to it, keep presenting across slow 3D frames
     *     and only yield after >= 15 consecutive zero-draw flips AND > 500 ms
     *     without any GE draw (hands over cleanly to AVC FMVs / CPU screens
     *     without ever flickering on slow 3D games!).
     */
    if (!v || !v->has_ever_drawn ||
        (c->idle_flips >= 15U && (now - c->last_ge_draw_us) > 500000ULL)) {
        if (c->vtx_head > 0U || c->idx_head > 0U)
            geSwapGeomRing(c, c->last_gpu_notif_ptr, c->last_gpu_notif_seq);
        c->present_valid = 0;
        return;
    }

    uint32_t w = (disp_w >= 16U && disp_w <= 512U) ? disp_w : 480U;
    uint32_t h = (disp_h >= 16U && disp_h <= 512U) ? disp_h : 272U;

    float u1 = (float)w / (float)v->psp_w;
    float v1 = (float)h / (float)v->psp_h;
    if (u1 > 1.0f) u1 = 1.0f;
    if (v1 > 1.0f) v1 = 1.0f;

    /* Already on screen: only the per-frame geometry ring is left to turn over */
    int shown = c->presented_early && !v->dirty_for_present;
    c->presented_early = 0;
    if (shown) {
        geSwapGeomRing(c, c->last_gpu_notif_ptr, c->last_gpu_notif_seq);
        return;
    }

    wait_previous_present(c);

    uint32_t slot = pick_oldest_present_slot(c);

    if (c->present_notif[slot] != NULL) {
        /*
         * Zero-stall async triple-buffered present!
         * Only wait if SGX543 hasn't finished writing this slot from 2-3 frames ago.
         */
        if (c->present_sub_seq[slot] != 0U &&
            *c->present_notif[slot] != c->present_sub_seq[slot]) {
            c->dbg_stage = 8U;  /* present_wait */
            uint64_t tw0 = sceKernelGetProcessTimeWide();
            SceGxmNotification wait_n = { c->present_notif[slot], c->present_sub_seq[slot] };
            sceGxmNotificationWait(&wait_n);
            c->frame_gxm_wait_us += (sceKernelGetProcessTimeWide() - tw0);
        }

        /* Preserve any dormant VFB still relying on this present slot before reusing it */
        for (uint32_t i = 0; i < GE_MAX_VFBS; ++i) {
            GeVfb *ov = &c->vfbs[i];
            if (ov->in_use && ov != v && ov->needs_restore_slot == (int)slot)
                vfb_ensure_restored_submit(c, ov);
        }

        /*
         * Mark slot in-flight (0) BEFORE swapping or kicking SGX543 so Core 0
         * cannot select and sample this buffer while it is being mutated!
         */
        c->present_sub_seq[slot] = 0U;
        __sync_synchronize();

        uint32_t seq = 0U;

        if (v->needs_restore_slot >= 0)
            vfb_ensure_restored_submit(c, v);
        seq = c->present_next_seq++;
        if (seq == 0U)
            seq = c->present_next_seq++;
        SceGxmNotification done_n = { c->present_notif[slot], seq };
        if (!blit_rect_to_surface_ex(c, c->present_rt, &c->present_surf[slot],
                                     GE_NATIVE_W, GE_NATIVE_H,
                                     &v->tex,
                                     0.0f, 0.0f, (float)GE_NATIVE_W, (float)GE_NATIVE_H,
                                     0.0f, 0.0f, u1, v1, NULL, &done_n)) {
            c->present_sub_seq[slot] = 0U;
            return;
        }

        __sync_synchronize();
        c->present_sub_seq[slot] = seq;
        geDebugLagPresent(seq);
        c->present_write_idx     = (slot + 1U) % GE_PRESENT_BUFS;

        /*
         * Tie double-buffered geometry ring to the STRICTLY LATEST 3D fragment
         * fence of the entire frame (handles double-buffered FB swaps & RTTs where
         * disp_top was NOT the last scene rendered, preventing live ring overwrites!).
         */
        volatile uint32_t *ring_ptr = c->present_notif[slot];
        uint32_t           ring_seq = seq;
        if (c->last_gpu_notif_ptr != NULL && c->last_gpu_notif_seq != 0U &&
            (int32_t)(c->last_gpu_notif_seq - ring_seq) > 0) {
            ring_ptr = c->last_gpu_notif_ptr;
            ring_seq = c->last_gpu_notif_seq;
        }
        geSwapGeomRing(c, ring_ptr, ring_seq);

        v->dirty_for_present = 0;
        __sync_synchronize();
        c->present_valid    = 1;
        c->present_frame_id = c->frame_no;
    } else {
        /* Defensive fallback when notification region is unavailable */
        blit_rect_to_surface_ex(c, c->present_rt, &c->present_surf[slot],
                                GE_NATIVE_W, GE_NATIVE_H,
                                &v->tex,
                                0.0f, 0.0f, (float)GE_NATIVE_W, (float)GE_NATIVE_H,
                                0.0f, 0.0f, u1, v1, NULL, NULL);
        sceGxmFinish(c->gxm);
        c->present_write_idx = (slot + 1U) % GE_PRESENT_BUFS;
        c->vtx_head          = 0U;
        c->idx_head          = 0U;

        v->dirty_for_present = 0;
        __sync_synchronize();
        c->present_front    = (int)slot;
        c->present_valid    = 1;
        c->present_frame_id = c->frame_no;
    }
}
