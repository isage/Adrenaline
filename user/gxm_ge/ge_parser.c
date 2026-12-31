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
 * Complete PSP GE Display List Interpreter, Vertex Decoder & SceGxm Draw Engine.
 *
 * Implements:
 *   - All 256 GE register commands & 12 hardware matrices (8 bones, world, view, proj, tgen)
 *   - 32-level hardware + software CALL/RET, JUMP, BJUMP, BBOX frustum test
 *   - All SIGNAL+END software opcodes (RCALL/OCALL/RJUMP/OJUMP, RTBP/OTBP/RCBP/OCBP
 *     in-place display list patching, HANDLER_SUSPEND/CONTINUE/PAUSE, SYNC, BREAK)
 *   - Complete vertex decoder (THROUGH & 3D, 8/16/float attrs, 5650/5551/4444/8888 colors,
 *     8/16-bit indices, up to 8-bone skinning, up to 8-target morphing, VADDR/IADDR advance)
 *   - All 7 PSP primitives (including 2-vertex RECTANGLES sprite expansion & LINE_STRIP)
 *   - BEZIER & SPLINE curved surface tessellation
 *   - CMODE clear mode, XSTART block transfers, dual-path SceGxm blending
 *     (fast HW U8 blend + SGX543 __nativecolor TBDR programmable blend/logic/bitmask)
 */

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <arm_neon.h>
#include <psp2/compat.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>

#include "ge_internal.h"
#include "ge_debug.h"

/* ---- Math & Matrix Helpers ---- */

static void mtx43_to_44_col(const float m12[12], float m16[16])
{
    m16[ 0] = m12[ 0]; m16[ 1] = m12[ 1]; m16[ 2] = m12[ 2]; m16[ 3] = 0.0f;
    m16[ 4] = m12[ 3]; m16[ 5] = m12[ 4]; m16[ 6] = m12[ 5]; m16[ 7] = 0.0f;
    m16[ 8] = m12[ 6]; m16[ 9] = m12[ 7]; m16[10] = m12[ 8]; m16[11] = 0.0f;
    m16[12] = m12[ 9]; m16[13] = m12[10]; m16[14] = m12[11]; m16[15] = 1.0f;
}

/*
 * Reduce a texture matrix applied to vertex UVs to (scaleU, scaleV, offsetU, offsetV).
 * Returns 0 when it rotates, shears or projects and needs the texture matrix shader.
 */
static int fold_uv_matrix(const float m12[12], float so[4])
{
    if (m12[1] != 0.0f || m12[2] != 0.0f || m12[3] != 0.0f || m12[5] != 0.0f)
        return 0;

    /* Source vector is (u, v, 1, 1), q = 0 reads as 1: same rules as ge_v_3d_lit.cg */
    float q   = m12[8] + m12[11];
    float inv = (__builtin_fabsf(q) > 1e-5f) ? (1.0f / q) : 1.0f;

    so[0] = m12[0] * inv;
    so[1] = m12[4] * inv;
    so[2] = (m12[6] + m12[9])  * inv;
    so[3] = (m12[7] + m12[10]) * inv;
    return 1;
}

/* Column-major 4x4 multiply (ARM NEON): out = a * b */
static void mtx44_mul_col(float out[16], const float a[16], const float b[16])
{
    float32x4_t a0 = vld1q_f32(&a[ 0]);
    float32x4_t a1 = vld1q_f32(&a[ 4]);
    float32x4_t a2 = vld1q_f32(&a[ 8]);
    float32x4_t a3 = vld1q_f32(&a[12]);

    for (int c = 0; c < 4; ++c) {
        float32x4_t bc   = vld1q_f32(&b[c * 4]);
        float32x2_t bclo = vget_low_f32(bc);
        float32x2_t bchi = vget_high_f32(bc);
        float32x4_t r    = vmulq_lane_f32(a0, bclo, 0);
        r = vmlaq_lane_f32(r, a1, bclo, 1);
        r = vmlaq_lane_f32(r, a2, bchi, 0);
        r = vmlaq_lane_f32(r, a3, bchi, 1);
        vst1q_f32(&out[c * 4], r);
    }
}

static inline void ge_update_vjob_cache(GeState *ge)
{
    uint32_t tmap_r = ge->regs[GE_CMD_TMAP];
    uint32_t tmap_m = tmap_r & 3U;
    uint32_t fl     = 0U;
    if (ge->regs[GE_CMD_RNORM] & 1U)
        fl |= GE_VJOB_FLAG_REV_NRM;
    if ((ge->regs[GE_CMD_LTE] & 1U) || tmap_m == 2U ||
        (tmap_m == 1U && ((tmap_r >> 8) & 3U) >= 2U))
        fl |= GE_VJOB_FLAG_NEED_NRM;
    if (tmap_m != 0U || ge->uv_id)
        fl |= GE_VJOB_FLAG_UV_ID;
    ge->cached_vjob_flags     = fl;
    ge->cached_prim_strip_vtf = ge->cached_vtype
                              | (GE_PRIM_TRIANGLE_STRIP << GE_VJOB_PTYPE_SHIFT)
                              | GE_VJOB_FLAG_SRC_RAM
                              | fl;
    ge->cached_def_col        = ((ge->regs[GE_CMD_AMA] & 0xFFU) << 24)
                              | (ge->regs[GE_CMD_AMC] & 0x00FFFFFFU);
}

static inline void ge_update_uv_id(GeState *ge)
{
    ge->uv_id = (ge->uscale == 1.0f && ge->vscale == 1.0f &&
                 ge->uoffset == 0.0f && ge->voffset == 0.0f) ? 1 : 0;
    ge_update_vjob_cache(ge);
}

/* Internal CPU-only float vertex for cold generic / morph / bezier paths */
typedef struct {
    float    pos[3];
    uint32_t col;
    float    uv[2];
    float    nrm[3];
} GeRawVert;

/* Default IEEE-754 F16 normal (0.0, 0.0, 1.0, 0.0) -> { 0x00000000, 0x00003C00 } */
static inline uint32x2_t ge_default_nrm_f16(void)
{
    const uint32_t h[2] = { 0x00000000U, 0x00003C00U };
    return vld1_u32(h);
}

/* Exact 32-byte (16B + 16B) write-combining vertex copy */
static inline void ge_copy_vert_wc(GeVertex * restrict dst, const GeVertex * restrict src)
{
    const uint32_t *s = (const uint32_t *)src;
    uint32_t       *d = (uint32_t *)dst;
    vst1q_u32(d + 0U, vld1q_u32(s + 0U));
    vst1q_u32(d + 4U, vld1q_u32(s + 4U));
}

/* Exact 32-byte (16B + 16B) aligned write-combining stores with HW F16 normal pack */
static inline void ge_store_vert_lit_wc(GeVertex * restrict dst,
                                        float32x2_t vuv, uint32_t col,
                                        float32x4_t vnrm, float32x4_t vpos)
{
    uint32x4_t q0 = vsetq_lane_u32(col, vreinterpretq_u32_f32(vpos), 3);
    uint32x2_t nh = vreinterpret_u32_f16(vcvt_f16_f32(vnrm));
    uint32x4_t q1 = vcombine_u32(vreinterpret_u32_f32(vuv), nh);
    uint32_t  *d  = (uint32_t *)dst;
    vst1q_u32(d + 0U, q0);
    vst1q_u32(d + 4U, q1);
}

static inline void ge_store_vert_unlit_wc(GeVertex * restrict dst,
                                          float32x2_t vuv, uint32_t col,
                                          uint32x2_t v_nrm_h0, float32x4_t vpos)
{
    uint32x4_t q0 = vsetq_lane_u32(col, vreinterpretq_u32_f32(vpos), 3);
    uint32x4_t q1 = vcombine_u32(vreinterpret_u32_f32(vuv), v_nrm_h0);
    uint32_t  *d  = (uint32_t *)dst;
    vst1q_u32(d + 0U, q0);
    vst1q_u32(d + 4U, q1);
}

static inline void ge_pack_raw_vert_wc(GeVertex * restrict dst, const GeRawVert * restrict src)
{
    uint32x4_t q0    = vld1q_u32((const uint32_t *)src->pos);   /* pos[0..2] + col */
    uint32x2_t uv    = vld1_u32((const uint32_t *)src->uv);
    float      na[4] = { src->nrm[0], src->nrm[1], src->nrm[2], 0.0f };
    uint32x2_t nh    = vreinterpret_u32_f16(vcvt_f16_f32(vld1q_f32(na)));
    uint32_t  *d     = (uint32_t *)dst;
    vst1q_u32(d + 0U, q0);
    vst1q_u32(d + 4U, vcombine_u32(uv, nh));
}

/* Convert PSP VTYPE=0x0001FF (36 B: uv[2], col, nrm[3], pos[3]) -> 32 B GeVertex */
static inline void ge_copy_vtype_0001ff_wc(GeVertex * restrict dst,
                                           const uint8_t * restrict src, uint32_t count)
{
    const float *fp = (const float *)src;
    for (uint32_t i = 0; i < count; ++i, fp += 9U, ++dst) {
        float32x2_t vuv  = vld1_f32(fp + 0U);
        uint32_t    col  = ((const uint32_t *)fp)[2];
        float32x4_t vnrm = vld1q_f32(fp + 3U);
        float32x4_t vpos = ((i + 1U) < count)
                         ? vld1q_f32(fp + 6U)
                         : vcombine_f32(vld1_f32(fp + 6U), vld1_dup_f32(fp + 8U));
        ge_store_vert_lit_wc(dst, vuv, col, vnrm, vpos);
    }
}

static void mtx43_transform_pt(const float m[12], const float in[3], float out[3])
{
    float x = in[0], y = in[1], z = in[2];
    out[0] = m[0] * x + m[3] * y + m[6] * z + m[ 9];
    out[1] = m[1] * x + m[4] * y + m[7] * z + m[10];
    out[2] = m[2] * x + m[5] * y + m[8] * z + m[11];
}

static void mtx43_transform_vec(const float m[12], const float in[3], float out[3])
{
    float x = in[0], y = in[1], z = in[2];
    out[0] = m[0] * x + m[3] * y + m[6] * z;
    out[1] = m[1] * x + m[4] * y + m[7] * z;
    out[2] = m[2] * x + m[5] * y + m[8] * z;
}

static inline uint32_t ge_encode_f24(float f)
{
    union { float f; uint32_t u; } cvt = { f };
    return (cvt.u >> 8) & 0x00FFFFFFU;
}

static float s_u8_div128[256] __attribute__((aligned(16)));

static const uint8_t s_bone_bit_lut[96] = {
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
    0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
    0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08,
    0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
    0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
    0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
};

/* Forward declaration for eager VTYPE layout sync */
static __attribute__((noinline)) void decode_vtype_layout(uint32_t vtype, GeVtypeLayout *l);

static inline void ge_sync_vtype_layout(GeState *ge)
{
    uint32_t vt = ge->regs[GE_CMD_VTYPE] & 0x00FFFFFFU;
    decode_vtype_layout(vt, &ge->cached_vlayout);
    ge->cached_vtype          = vt;
    ge->cached_prim_strip_vtf = vt
                              | (GE_PRIM_TRIANGLE_STRIP << GE_VJOB_PTYPE_SHIFT)
                              | GE_VJOB_FLAG_SRC_RAM
                              | ge->cached_vjob_flags;
}

static inline void ge_set_vtype(GxmGeCtx *c, uint32_t vt)
{
    GeState *ge = &c->ge;
    ge->regs[GE_CMD_VTYPE] = vt;
    if (__builtin_expect(vt != ge->cached_vtype, 0)) {
        decode_vtype_layout(vt, &ge->cached_vlayout);
        ge->cached_vtype          = vt;
        ge->cached_prim_strip_vtf = vt
                                  | (GE_PRIM_TRIANGLE_STRIP << GE_VJOB_PTYPE_SHIFT)
                                  | GE_VJOB_FLAG_SRC_RAM
                                  | ge->cached_vjob_flags;
        c->prim_fast_ok           = 0U;
    }
}

/* ---- State Reset, Seed & Shadow Sync ---- */

void geParserResetState(GeState *ge)
{
    sceClibMemset(ge, 0, sizeof(*ge));
    for (uint32_t i = 0; i < 256U; ++i)
        s_u8_div128[i] = (float)i * (1.0f / 128.0f);

    /* Default identity matrices */
    ge->world[0] = 1.0f; ge->world[4] = 1.0f; ge->world[8]  = 1.0f;
    ge->view[0]  = 1.0f; ge->view[4]  = 1.0f; ge->view[8]   = 1.0f;
    ge->proj[0]  = 1.0f; ge->proj[5]  = 1.0f; ge->proj[10]  = 1.0f; ge->proj[15] = 1.0f;
    ge->tgen[0]  = 1.0f; ge->tgen[4]  = 1.0f; ge->tgen[8]   = 1.0f;
    for (int b = 0; b < 8; ++b) {
        ge->bone[b][0] = 1.0f;
        ge->bone[b][4] = 1.0f;
        ge->bone[b][8] = 1.0f;
    }
    ge->morph[0] = 1.0f;

    /* Default full-screen PSP viewport, region, scissor, depth & color */
    ge->regs[GE_CMD_REGION2]  = (271U << 10) | 479U;
    ge->regs[GE_CMD_SCISSOR2] = (271U << 10) | 479U;
    ge->regs[GE_CMD_XSCALE]   = ge_encode_f24( 240.0f);
    ge->regs[GE_CMD_YSCALE]   = ge_encode_f24(-136.0f);
    ge->regs[GE_CMD_ZSCALE]   = ge_encode_f24(-32767.5f);
    ge->regs[GE_CMD_XPOS]     = ge_encode_f24(2048.0f);
    ge->regs[GE_CMD_YPOS]     = ge_encode_f24(2048.0f);
    ge->regs[GE_CMD_ZPOS]     = ge_encode_f24(32767.5f);
    ge->regs[GE_CMD_OFFSETX]  = 1808U << 4;
    ge->regs[GE_CMD_OFFSETY]  = 1912U << 4;
    ge->regs[GE_CMD_ZTEST]    = 7U; /* GEQUAL (standard PSP reverse-Z) */
    ge->regs[GE_CMD_FBW]      = 512U;
    ge->regs[GE_CMD_ZBW]      = 512U;
    ge->regs[GE_CMD_FPF]      = GE_PSM_8888;
    ge->regs[GE_CMD_AMC]      = 0x00FFFFFFU;
    ge->regs[GE_CMD_AMA]      = 0x000000FFU;
    ge->regs[GE_CMD_DMC]      = 0x00FFFFFFU;
    ge->regs[GE_CMD_ALC]      = 0x00FFFFFFU;
    ge->regs[GE_CMD_ALA]      = 0x000000FFU;
    ge->regs[GE_CMD_USCALE]   = ge_encode_f24(1.0f);
    ge->regs[GE_CMD_VSCALE]   = ge_encode_f24(1.0f);
    ge->uscale                = 1.0f;
    ge->vscale                = 1.0f;
    ge->uoffset               = 0.0f;
    ge->voffset               = 0.0f;
    ge->uv_id                 = 1;
    ge->cached_vtype          = 0xFFFFFFFFU;
    ge->clut_val_epoch        = 0xFFFFFFFFU;
    ge->clut_vram_epoch       = 1U;
    ge->clut_raw_pending      = 0U;
    ge->clut_pend_load        = 0U;
    ge->clut_pend_cbp         = 0U;
    ge->clut_pend_blocks      = 0U;
    ge->tex_flush_pending     = 0U;
    ge->regs[GE_CMD_MAXZ]     = 0x0000FFFFU;
    ge->bbox_result           = 1;
    ge->world_view_dirty      = 1;
    ge->mvp_dirty             = 1;
    ge->light_cache_dirty     = 1;
    ge->light_full_dirty      = 1;
    ge->mat_cache_dirty       = 1;
    ge->env_cache_dirty       = 1;
    ge->vuni_mtx_gen          = 1U;
    ge->vuni_reg_gen          = 1U;
    ge->bone_dirty_mask       = 0xFFU;
    ge->bone_in_vjob_mask     = 0U;
    ge_sync_vtype_layout(ge);
    ge_update_vjob_cache(ge);
}

/* Registers that are part of a saved GE context (256 commands) */
static const uint8_t s_psp_save_regs[32] = {
    0x07, 0x00, 0xFD, 0xFF, 0xFF, 0xF1, 0xCF, 0x01,
    0xFC, 0x3F, 0xFB, 0xF9, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F, 0xFF,
    0xEF, 0xFF, 0xFD, 0xFF, 0xFF, 0x5B, 0x7F, 0x03
};

static inline uint32_t ge_encode_f24_cmd(uint32_t op, float f)
{
    return (op << 24) | ge_encode_f24(f);
}

/* Materialize lazy clut_raw bytes on demand (only called on texture cache miss or before invalidation!) */
void geClutMaterialize(GxmGeCtx *c, GeState *ge)
{
    if (!ge->clut_raw_pending)
        return;
    ge->clut_raw_pending = 0U;

    uint32_t nbytes = ge->clut_blocks * 32U;
    if (nbytes == 0U || nbytes > sizeof(ge->clut_raw))
        return;

    uint32_t       avail = 0U;
    const uint8_t *cp    = (const uint8_t *)gePspTexPtr(c, ge->clut_cbp, nbytes, &avail);
    if (cp && nbytes <= avail)
        sceClibMemcpy(ge->clut_raw, cp, nbytes);
}

static inline int ge_tpsm_is_indexed(uint32_t tpsm)
{
    uint32_t f = tpsm & 0x0FU;
    return (f >= GE_PSM_T4 && f <= GE_PSM_T32);
}

/*
 * Resolve CLUT hash for (cbp, blocks) using cross-frame eDRAM / intra-list RAM cache.
 * Returns: 2 = exact same (cbp, blocks, epoch) as active CLUT,
 *          1 = resolved valid hash in *hash_out / *epoch_out,
 *          0 = invalid pointer / unavailable.
 */
static int ge_resolve_clut_hash(GxmGeCtx *c, uint32_t cbp, uint32_t blocks,
                                uint32_t *hash_out, uint32_t *epoch_out)
{
    GeState *ge      = &c->ge;
    uint32_t nbytes  = blocks * 32U;
    int      is_vram = ge_is_psp_vram(cbp) ? 1 : 0;

    /* Check Allegrex DMAC/XSTART dirty bits before reading eDRAM CLUT */
    int clut_vram_dirty = 0;
    if (is_vram && c->shm && c->shm->vram_dirty_mask != 0U) {
        uint32_t off = cbp & PSP_VRAM_MASK;
        uint32_t end = off + nbytes;
        if (end > PSP_VRAM_SIZE)
            end = PSP_VRAM_SIZE;
        uint32_t pm = (0xFFFFFFFFU >> (31U - ((end - 1U) >> 16))) & (0xFFFFFFFFU << (off >> 16));
        if ((c->shm->vram_dirty_mask & pm) != 0U) {
            uint32_t dm = c->shm->vram_dirty_mask;
            c->shm->vram_dirty_mask = dm & ~pm;
            geVramBounceInvalidatePages(c, dm);
            clut_vram_dirty = 1;
        }
    }

    uint32_t cur_epoch = is_vram ? ge->clut_vram_epoch : c->mem_epoch;
    if (cur_epoch == 0U)
        cur_epoch = 1U;
    *epoch_out = cur_epoch;

    /* O(1) skip: same CBP + blocks in same epoch */
    if (!clut_vram_dirty &&
        cbp == ge->clut_cbp &&
        blocks == ge->clut_blocks &&
        cur_epoch == ge->clut_val_epoch)
        return 2;

    uint32_t        set = ((cbp >> 5) ^ (cbp >> 11) ^ blocks) & (GE_CLUT_SRC_SETS - 1U);
    GeClutSrcEntry *ce0 = &ge->clut_src_cache[set * 2U];
    GeClutSrcEntry *ce1 = ce0 + 1;

    if (!clut_vram_dirty) {
        if (ce0->epoch == cur_epoch && ce0->cbp == cbp && ce0->blocks == blocks) {
            *hash_out = ce0->hash;
            return 1;
        }
        if (ce1->epoch == cur_epoch && ce1->cbp == cbp && ce1->blocks == blocks) {
            *hash_out = ce1->hash;
            return 1;
        }
    }

    uint32_t       avail = 0U;
    const uint8_t *cp    = (const uint8_t *)gePspTexPtr(c, cbp, nbytes, &avail);
    if (cp && nbytes <= avail && nbytes <= sizeof(ge->clut_raw)) {
        uint32_t        nh = geTexHashBytes(cp, nbytes);
        GeClutSrcEntry *ce = (ce0->cbp == cbp && ce0->blocks == blocks) ? ce0
                           : (ce1->cbp == cbp && ce1->blocks == blocks) ? ce1
                           : (ce0->epoch != cur_epoch)                  ? ce0
                           : (ce1->epoch != cur_epoch)                  ? ce1
                           : ((c->frame_draws & 1U) ? ce1 : ce0);
        ce->cbp    = cbp;
        ce->blocks = blocks;
        ce->epoch  = cur_epoch;
        ce->hash   = nh;
        *hash_out  = nh;
        return 1;
    }
    return 0;
}

static inline void ge_commit_clut_resolved(GeState *ge, uint32_t cbp, uint32_t blocks,
                                           uint32_t nh, uint32_t cur_epoch)
{
    if (nh != ge->clut_hash || blocks != ge->clut_blocks) {
        ge->clut_blocks      = blocks;
        ge->clut_hash        = nh;
        ge->clut_dirty       = 1;
        ge->clut_raw_pending = 1U;
    }
    ge->clut_cbp       = cbp;
    ge->clut_val_epoch = cur_epoch;
    ge->clut_pend_load = 0U;
}

static __attribute__((noinline)) void ge_commit_pending_clut(GxmGeCtx *c)
{
    GeState *ge = &c->ge;
    if (!ge->clut_pend_load)
        return;

    int      prof = c->profile_this_frame;
    uint64_t tc0  = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    uint32_t cbp  = ge->clut_pend_cbp;
    uint32_t blk  = ge->clut_pend_blocks;
    uint32_t nh   = 0U;
    uint32_t ep   = 1U;
    int      rc   = ge_resolve_clut_hash(c, cbp, blk, &nh, &ep);
    if (rc == 1)
        ge_commit_clut_resolved(ge, cbp, blk, nh, ep);
    else
        ge->clut_pend_load = 0U;

    if (prof)
        c->prof_clut_us += (sceKernelGetProcessTimeWide() - tc0);
}

static inline void ge_commit_pending_clut_if_indexed(GxmGeCtx *c)
{
    const GeState *ge = &c->ge;
    if ((ge->regs[GE_CMD_TME] & 1U) != 0U && ge_tpsm_is_indexed(ge->regs[GE_CMD_TPSM]))
        ge_commit_pending_clut(c);
}

/* Lazy GE_CMD_CLOAD handler: snapshots (CBP, CBPH, blocks) with zero hash/flush until indexed PRIM! */
static __attribute__((noinline)) void ge_queue_cload(GxmGeCtx *c, uint32_t cload_arg)
{
    GeState *ge     = &c->ge;
    uint32_t blocks = cload_arg & 0x7FU;
    if (blocks == 0U)
        return;
    if (blocks > 64U)
        blocks = 64U;

    uint32_t cbp = (ge->regs[GE_CMD_CBP] & 0x00FFFFF0U)
                 | ((ge->regs[GE_CMD_CBPH] & 0x00FF0000U) << 8);
    ge->clut_pend_cbp    = cbp;
    ge->clut_pend_blocks = blocks;
    ge->clut_pend_load   = 1U;

    if (!c->batch_active)
        return;

    uint32_t widx = GE_CMD_CLOAD >> 5;
    uint32_t bit  = 1U << (GE_CMD_CLOAD & 31U);
    if ((c->batch_dirty_mask[widx] & bit) == 0U) {
        if (c->batch_dirty_cnt < GE_BATCH_DIRTY_MAX) {
            c->batch_dirty_mask[widx]            |= bit;
            c->batch_dirty[c->batch_dirty_cnt].op    = GE_CMD_CLOAD;
            c->batch_dirty[c->batch_dirty_cnt].saved = 0U;
            c->batch_dirty_cnt++;
            c->prim_fast_ok = 0U;
        } else {
            c->last_flush_op = GE_CMD_CLOAD;
            geParserFlushBatch(c);
        }
    }
}

static inline void ge_commit_pending_tflush(GxmGeCtx *c)
{
    if (c->ge.tex_flush_pending != 0U) {
        c->ge.tex_flush_pending = 0U;
        geTexCacheFlush(c);
    }
}

/* Lazy GE_CMD_TFLUSH handler: avoids eager batch splits on unchanged textures / culled BBOXes */
static __attribute__((noinline)) void ge_queue_tflush(GxmGeCtx *c)
{
    c->ge.tex_flush_pending = 1U;
    if (!c->batch_active)
        return;

    uint32_t widx = GE_CMD_TFLUSH >> 5;
    uint32_t bit  = 1U << (GE_CMD_TFLUSH & 31U);
    if ((c->batch_dirty_mask[widx] & bit) == 0U) {
        if (c->batch_dirty_cnt < GE_BATCH_DIRTY_MAX) {
            c->batch_dirty_mask[widx]             |= bit;
            c->batch_dirty[c->batch_dirty_cnt].op    = GE_CMD_TFLUSH;
            c->batch_dirty[c->batch_dirty_cnt].saved = 0U;
            c->batch_dirty_cnt++;
            c->prim_fast_ok = 0U;
        } else {
            c->last_flush_op = GE_CMD_TFLUSH;
            geParserFlushBatch(c);
        }
    }
}

/* Eager CLUT reload (used only on context restore / seed when no batch is open) */
static void ge_load_clut_from_regs(GxmGeCtx *c, uint32_t cload_arg)
{
    GeState *ge     = &c->ge;
    uint32_t blocks = cload_arg & 0x7FU;
    if (blocks == 0U)
        return;
    if (blocks > 64U)
        blocks = 64U;

    ge->clut_pend_cbp    = (ge->regs[GE_CMD_CBP] & 0x00FFFFF0U)
                         | ((ge->regs[GE_CMD_CBPH] & 0x00FF0000U) << 8);
    ge->clut_pend_blocks = blocks;
    ge->clut_pend_load   = 1U;
    ge_commit_pending_clut(c);
}

static void ge_apply_context_words(GxmGeCtx *c, const uint32_t tmp[512])
{
    GeState *ge = &c->ge;

    /* A saved context is a display list that starts at word 17 */
    for (uint32_t idx = 17U; idx < 512U; ++idx) {
        uint32_t w   = tmp[idx];
        uint32_t op  = w >> 24;
        uint32_t arg = w & 0x00FFFFFFU;

        if (op == GE_CMD_END || op == GE_CMD_FINISH)
            break;
        if (op == GE_CMD_NOP)
            continue;

        ge->regs[op] = arg;

        switch (op) {
        case GE_CMD_BASE:
            ge->base = (arg & 0x000F0000U) << 8;
            break;
        case GE_CMD_OFFSETADDR:
            ge->offset_addr = arg << 8;
            break;
        case GE_CMD_VADDR:
            ge->vaddr = (ge->base | arg) + ge->offset_addr;
            break;
        case GE_CMD_IADDR:
            ge->iaddr = (ge->base | arg) + ge->offset_addr;
            break;
        case GE_CMD_BOFS: {
            uint32_t bi = arg & 0x7FU;
            if (bi >= 96U) bi -= 96U;
            ge->bone_idx = bi;
            break;
        }
        case GE_CMD_BONE: {
            uint32_t bi = ge->bone_idx;
            if (bi < 96U) {
                (&ge->bone[0][0])[bi] = ge_f24(w);
                if (++bi >= 96U) bi = 0U;
                ge->bone_idx = bi;
            }
            break;
        }
        case GE_CMD_MW0: case GE_CMD_MW1: case GE_CMD_MW2: case GE_CMD_MW3:
        case GE_CMD_MW4: case GE_CMD_MW5: case GE_CMD_MW6: case GE_CMD_MW7:
            ge->morph[op - GE_CMD_MW0] = ge_f24(w);
            break;
        case GE_CMD_WMS: {
            uint32_t mi = arg & 0x0FU;
            if (mi >= 12U) mi -= 12U;
            ge->world_idx = mi;
            break;
        }
        case GE_CMD_WORLD: {
            uint32_t mi = ge->world_idx;
            if (mi < 12U) {
                ge->world[mi] = ge_f24(w);
                if (++mi >= 12U) mi = 0U;
                ge->world_idx = mi;
            }
            break;
        }
        case GE_CMD_VMS: {
            uint32_t mi = arg & 0x0FU;
            if (mi >= 12U) mi -= 12U;
            ge->view_idx = mi;
            break;
        }
        case GE_CMD_VIEW: {
            uint32_t mi = ge->view_idx;
            if (mi < 12U) {
                ge->view[mi] = ge_f24(w);
                if (++mi >= 12U) mi = 0U;
                ge->view_idx = mi;
            }
            break;
        }
        case GE_CMD_PMS:
            ge->proj_idx = arg & 15U;
            break;
        case GE_CMD_PROJ:
            ge->proj[ge->proj_idx & 15U] = ge_f24(w);
            ge->proj_idx = (ge->proj_idx + 1U) & 15U;
            break;
        case GE_CMD_TMS: {
            uint32_t mi = arg & 0x0FU;
            if (mi >= 12U) mi -= 12U;
            ge->tgen_idx = mi;
            break;
        }
        case GE_CMD_TGEN: {
            uint32_t mi = ge->tgen_idx;
            if (mi < 12U) {
                ge->tgen[mi] = ge_f24(w);
                if (++mi >= 12U) mi = 0U;
                ge->tgen_idx = mi;
            }
            break;
        }
        case GE_CMD_CLOAD:
            ge_load_clut_from_regs(c, arg);
            break;
        default:
            break;
        }
    }

    /* Restore live DMA pointer header fields if present */
    if (tmp[5] != 0U) ge->vaddr       = tmp[5];
    if (tmp[6] != 0U) ge->iaddr       = tmp[6];
    if (tmp[7] != 0U) ge->offset_addr = tmp[7];

    ge->uscale           = ge_f24(ge->regs[GE_CMD_USCALE]);
    ge->vscale           = ge_f24(ge->regs[GE_CMD_VSCALE]);
    ge->uoffset          = ge_f24(ge->regs[GE_CMD_UOFFSET]);
    ge->voffset          = ge_f24(ge->regs[GE_CMD_VOFFSET]);
    ge_update_uv_id(ge);
    ge_sync_vtype_layout(ge);
    ge->clut_val_epoch    = 0xFFFFFFFFU;
    ge->clut_pend_load    = 0U;
    ge->tex_flush_pending = 0U;
    ge->world_view_dirty  = 1;
    ge->mvp_dirty         = 1;
    ge->light_cache_dirty = 1;
    ge->light_full_dirty  = 1;
    ge->mat_cache_dirty   = 1;
    ge->env_cache_dirty   = 1;
    ge->vuni_mtx_gen++;
    ge->vuni_reg_gen++;
    ge->bone_dirty_mask   = 0xFFU;
    ge->bone_in_vjob_mask = 0U;
    c->prim_fast_ok       = 0U;
    geSubmitDrain(c);
    c->last_tex_valid     = 0;
    c->last_tex_entry     = NULL;
}

void geParserSeedFromShm(GxmGeCtx *c)
{
    if (!c->shm)
        return;
    if (c->batch_active)
        geParserFlushBatch(c);

    const GxmGeShared *s  = c->shm;
    GeState           *ge = &c->ge;
    uint32_t           sf = s->seed_flags;

    /* Never overwrite sane defaults with zeroed shared memory if HW seed failed */
    if (sf == 0U)
        return;

    if ((sf & 1U) != 0U) {
        float xs = ge_f24(s->ge_regs[GE_CMD_XSCALE]);
        float ys = ge_f24(s->ge_regs[GE_CMD_YSCALE]);
        if (isfinite(xs) && isfinite(ys) && __builtin_fabsf(xs) <= 8192.0f && __builtin_fabsf(ys) <= 8192.0f) {
            for (uint32_t i = 0; i < 256U; ++i) {
                uint32_t w = s->ge_regs[i];
                if ((w & 0x80000000U) == 0U || (w >> 24) == i)
                    ge->regs[i] = w & 0x00FFFFFFU;
            }
        }
    }

    if ((sf & 2U) != 0U) {
        uint32_t off = 0;
        for (int b = 0; b < 8; ++b) {
            for (int k = 0; k < 12; ++k) {
                union { uint32_t u; float f; } v = { s->ge_mtx[off++] };
                ge->bone[b][k] = v.f;
            }
        }
        for (int k = 0; k < 12; ++k) {
            union { uint32_t u; float f; } v = { s->ge_mtx[off++] };
            ge->world[k] = v.f;
        }
        for (int k = 0; k < 12; ++k) {
            union { uint32_t u; float f; } v = { s->ge_mtx[off++] };
            ge->view[k] = v.f;
        }
        for (int k = 0; k < 16; ++k) {
            union { uint32_t u; float f; } v = { s->ge_mtx[off++] };
            ge->proj[k] = v.f;
        }
        for (int k = 0; k < 12; ++k) {
            union { uint32_t u; float f; } v = { s->ge_mtx[off++] };
            ge->tgen[k] = v.f;
        }
    }

    /* Overlay the context the PSP itself saved, when there is one */
    if ((sf & 4U) != 0U) {
        uint32_t tmp[512];
        sceClibMemcpy(tmp, (const void *)s->seed_ctx, sizeof(tmp));
        ge_apply_context_words(c, tmp);
    } else {
        ge->base             = (ge->regs[GE_CMD_BASE] & 0x000F0000U) << 8;
        ge->offset_addr      = (ge->regs[GE_CMD_OFFSETADDR] & 0x00FFFFFFU) << 8;
        ge->vaddr            = ge->base | (ge->regs[GE_CMD_VADDR] & 0x00FFFFFFU);
        ge->iaddr            = ge->base | (ge->regs[GE_CMD_IADDR] & 0x00FFFFFFU);
        ge->uscale           = ge_f24(ge->regs[GE_CMD_USCALE]);
        ge->vscale           = ge_f24(ge->regs[GE_CMD_VSCALE]);
        ge->uoffset          = ge_f24(ge->regs[GE_CMD_UOFFSET]);
        ge->voffset          = ge_f24(ge->regs[GE_CMD_VOFFSET]);
        ge_update_uv_id(ge);
        ge_sync_vtype_layout(ge);
        ge->clut_val_epoch    = 0xFFFFFFFFU;
        ge->clut_pend_load    = 0U;
        ge->tex_flush_pending = 0U;
        ge->world_view_dirty  = 1;
        ge->mvp_dirty         = 1;
        ge->light_cache_dirty = 1;
        ge->light_full_dirty  = 1;
        ge->mat_cache_dirty   = 1;
        ge->env_cache_dirty   = 1;
        ge->vuni_mtx_gen++;
        ge->vuni_reg_gen++;
        ge->bone_dirty_mask   = 0xFFU;
        ge->bone_in_vjob_mask = 0U;
        c->prim_fast_ok       = 0U;
        geSubmitDrain(c);
        c->last_tex_valid     = 0;
        c->last_tex_entry     = NULL;
    }

    /* Reload currently latched CLUT (supports up to 64 blocks = 2048 bytes) */
    ge_load_clut_from_regs(c, ge->regs[GE_CMD_CLOAD]);
}

/*
 * Materialize any bones written directly into c->vjob_bones[] back into ge->bone[].
 * Called ONLY on cold paths (SaveContext, SyncShadowToShm, frame/slab wrap, indexed/
 * slow/sync-fallback draws, Bezier/Spline, skinned BBOX, or partial unaligned BONE writes).
 */
static __attribute__((noinline)) void ge_materialize_bones(GxmGeCtx *c)
{
    GeState *ge = &c->ge;
    uint32_t m  = ge->bone_in_vjob_mask;
    if (m == 0U || c->vjob_bones == NULL) {
        ge->bone_in_vjob_mask = 0U;
        return;
    }
    while (m != 0U) {
        uint32_t     b  = (uint32_t)__builtin_ctz(m);
        const float *bs = c->vjob_bones[ge->bone_pub_slot[b]];
        float       *bd = ge->bone[b];
        m &= m - 1U;
        vst1q_f32(bd + 0U, vld1q_f32(bs + 0U));
        vst1q_f32(bd + 4U, vld1q_f32(bs + 4U));
        vst1q_f32(bd + 8U, vld1q_f32(bs + 8U));
    }
    ge->bone_in_vjob_mask = 0U;
}

/*
 * Write a GE context as sceGeSaveContext() does: 17 words of header, then a display list
 * ending with GE_CMD_END. The PSP's own sceGeRestoreContext() can read it as well.
 */
void geParserSaveContext(GxmGeCtx *c, uint32_t ctx_guest_addr)
{
    if (c->ge.clut_pend_load != 0U)
        ge_commit_pending_clut(c);
    geClutMaterialize(c, &c->ge);
    uint32_t *dst = (uint32_t *)ge_psp_ram_ptr(ctx_guest_addr);
    if (!dst)
        return;

    GeState *ge = &c->ge;
    ge->regs[GE_CMD_BASE]       = (ge->base >> 8) & 0x000F0000U;
    ge->regs[GE_CMD_OFFSETADDR] = (ge->offset_addr >> 8) & 0x00FFFFFFU;
    ge->regs[GE_CMD_VADDR]      = (ge->vaddr - ge->offset_addr) & 0x00FFFFFFU;
    ge->regs[GE_CMD_IADDR]      = (ge->iaddr - ge->offset_addr) & 0x00FFFFFFU;

    uint32_t tmp[512];
    sceClibMemset(tmp, 0, sizeof(tmp));

    /* 17-word _SceGeContext header (ge_kernel.h:96-116) */
    tmp[5] = ge->vaddr;
    tmp[6] = ge->iaddr;
    tmp[7] = ge->offset_addr;

    /* dl[495] starts at word 17 (byte offset 68) */
    uint32_t *dl  = tmp + 17U;
    uint32_t *end = tmp + 511U;

    for (uint32_t i = 0; i < 256U && dl < end; ++i) {
        if ((s_psp_save_regs[i >> 3] >> (i & 7U)) & 1U)
            *dl++ = (i << 24) | (ge->regs[i] & 0x00FFFFFFU);
    }

    uint32_t cbp = (ge->regs[GE_CMD_CBP] & 0x00FFFFF0U)
                 | ((ge->regs[GE_CMD_CBPH] & 0x00FF0000U) << 8);
    if ((ge_is_psp_ram(cbp) || ge_is_psp_vram(cbp)) && dl < end)
        *dl++ = (GE_CMD_CLOAD << 24) | (ge->regs[GE_CMD_CLOAD] & 0x00FFFFFFU);

    if (dl + 1U + 96U < end) {
        if (__builtin_expect(ge->bone_in_vjob_mask != 0U, 0))
            ge_materialize_bones(c);
        *dl++ = (GE_CMD_BOFS << 24);
        for (int b = 0; b < 8; ++b)
            for (int k = 0; k < 12; ++k)
                *dl++ = ge_encode_f24_cmd(GE_CMD_BONE, ge->bone[b][k]);
    }
    if (dl + 1U + 12U < end) {
        *dl++ = (GE_CMD_WMS << 24);
        for (int k = 0; k < 12; ++k)
            *dl++ = ge_encode_f24_cmd(GE_CMD_WORLD, ge->world[k]);
    }
    if (dl + 1U + 12U < end) {
        *dl++ = (GE_CMD_VMS << 24);
        for (int k = 0; k < 12; ++k)
            *dl++ = ge_encode_f24_cmd(GE_CMD_VIEW, ge->view[k]);
    }
    if (dl + 1U + 16U < end) {
        *dl++ = (GE_CMD_PMS << 24);
        for (int k = 0; k < 16; ++k)
            *dl++ = ge_encode_f24_cmd(GE_CMD_PROJ, ge->proj[k]);
    }
    if (dl + 1U + 12U < end) {
        *dl++ = (GE_CMD_TMS << 24);
        for (int k = 0; k < 12; ++k)
            *dl++ = ge_encode_f24_cmd(GE_CMD_TGEN, ge->tgen[k]);
    }
    if (dl + 6U <= end) {
        *dl++ = (GE_CMD_BOFS << 24) | (ge->bone_idx  & 0x7FU);
        *dl++ = (GE_CMD_WMS  << 24) | (ge->world_idx & 0x0FU);
        *dl++ = (GE_CMD_VMS  << 24) | (ge->view_idx  & 0x0FU);
        *dl++ = (GE_CMD_PMS  << 24) | (ge->proj_idx  & 0x0FU);
        *dl++ = (GE_CMD_TMS  << 24) | (ge->tgen_idx  & 0x0FU);
    }
    *dl = (GE_CMD_END << 24);

    /* Single burst write into uncached PSP CDRAM */
    sceClibMemcpy(dst, tmp, sizeof(tmp));
}

void geParserSyncShadowToShm(GxmGeCtx *c)
{
    if (!c->shm)
        return;

    GxmGeShared *s  = c->shm;
    GeState     *ge = &c->ge;
    ge->regs[GE_CMD_BASE]       = (ge->base >> 8) & 0x000F0000U;
    ge->regs[GE_CMD_OFFSETADDR] = (ge->offset_addr >> 8) & 0x00FFFFFFU;
    ge->regs[GE_CMD_VADDR]      = (ge->vaddr - ge->offset_addr) & 0x00FFFFFFU;
    ge->regs[GE_CMD_IADDR]      = (ge->iaddr - ge->offset_addr) & 0x00FFFFFFU;

    for (uint32_t i = 0; i < 256U; ++i)
        s->ge_regs[i] = (i << 24) | (ge->regs[i] & 0x00FFFFFFU);

    if (__builtin_expect(ge->bone_in_vjob_mask != 0U, 0))
        ge_materialize_bones(c);

    uint32_t off = 0;
    for (int b = 0; b < 8; ++b) {
        for (int k = 0; k < 12; ++k) {
            union { float f; uint32_t u; } v = { ge->bone[b][k] };
            s->ge_mtx[off++] = v.u;
        }
    }
    for (int k = 0; k < 12; ++k) {
        union { float f; uint32_t u; } v = { ge->world[k] };
        s->ge_mtx[off++] = v.u;
    }
    for (int k = 0; k < 12; ++k) {
        union { float f; uint32_t u; } v = { ge->view[k] };
        s->ge_mtx[off++] = v.u;
    }
    for (int k = 0; k < 16; ++k) {
        union { float f; uint32_t u; } v = { ge->proj[k] };
        s->ge_mtx[off++] = v.u;
    }
    for (int k = 0; k < 12; ++k) {
        union { float f; uint32_t u; } v = { ge->tgen[k] };
        s->ge_mtx[off++] = v.u;
    }
}

void geParserRestoreContext(GxmGeCtx *c, uint32_t ctx_guest_addr)
{
    if (c->batch_active)
        geParserFlushBatch(c);
    uint32_t avail = 0U;
    const uint32_t *src = (const uint32_t *)gePspDataPtr(c, ctx_guest_addr, 512U * 4U, &avail);
    if (!src || avail < 512U * 4U)
        return;

    uint32_t tmp[512];
    sceClibMemcpy(tmp, src, sizeof(tmp));
    ge_apply_context_words(c, tmp);
}

/* Vertex alpha: 0 = none, 1 = any value, 2 = only 0 or 255 (RGBA5551 without morphing) */
static inline int ge_valpha_class(const GeVtypeLayout *l)
{
    if (l->col_fmt < 5U)
        return 0;
    return (l->col_fmt == 5U && l->mrp_cnt <= 1U) ? 2 : 1;
}

/* ---- Vertex Decoding (supports all PSP VTYPE formats, 8-bone skinning & 8-target morphing) ---- */

static __attribute__((noinline)) void decode_vtype_layout(uint32_t vtype, GeVtypeLayout *l)
{
    static const uint32_t sz_tbl[4] = { 0, 1, 2, 4 };
    static const uint32_t col_sz[8] = { 0, 0, 0, 0, 2, 2, 2, 4 };

    l->tex_fmt = (vtype >>  0) & 3U;
    l->col_fmt = (vtype >>  2) & 7U;
    l->nrm_fmt = (vtype >>  5) & 3U;
    l->pos_fmt = (vtype >>  7) & 3U;
    l->wgt_fmt = (vtype >>  9) & 3U;
    l->idx_fmt = (vtype >> 11) & 3U;
    l->wgt_cnt = l->wgt_fmt ? (((vtype >> 14) & 7U) + 1U) : 0U;
    l->mrp_cnt = ((vtype >> 18) & 7U) + 1U;
    l->through = (vtype >> 23) & 1U;

    uint32_t off = 0, max_a = 1U;

    if (l->wgt_fmt) {
        uint32_t a = sz_tbl[l->wgt_fmt];
        if (a > max_a) max_a = a;
        off += a * l->wgt_cnt;
    }
    if (l->tex_fmt) {
        uint32_t a = sz_tbl[l->tex_fmt];
        if (a > max_a) max_a = a;
        off = ge_align_up(off, a);
        l->off_tex = off;
        off += a * 2U;
    }
    if (l->col_fmt >= 4U) {
        uint32_t a = col_sz[l->col_fmt];
        if (a > max_a) max_a = a;
        off = ge_align_up(off, a);
        l->off_col = off;
        off += a;
    }
    if (l->nrm_fmt) {
        uint32_t a = sz_tbl[l->nrm_fmt];
        if (a > max_a) max_a = a;
        off = ge_align_up(off, a);
        l->off_nrm = off;
        off += a * 3U;
    }
    if (l->pos_fmt) {
        uint32_t a = sz_tbl[l->pos_fmt];
        if (a > max_a) max_a = a;
        off = ge_align_up(off, a);
        l->off_pos = off;
        off += a * 3U;
    }

    l->stride     = ge_align_up(off, max_a);
    l->vtx_step   = l->stride * l->mrp_cnt;
    l->need_bmask = (l->wgt_fmt != 0U && !l->through) ? ((1U << l->wgt_cnt) - 1U) : 0U;
    l->bkey_hi    = (l->through << 2)
                  | ((l->col_fmt >= 4U ? 1U : 0U) << 3)
                  | ((uint32_t)ge_valpha_class(l) << 4);
}

static inline const GeVtypeLayout *ge_get_vtype_layout(GeState *ge)
{
    uint32_t vt = ge->regs[GE_CMD_VTYPE] & 0x00FFFFFFU;
    if (vt != ge->cached_vtype) {
        decode_vtype_layout(vt, &ge->cached_vlayout);
        ge->cached_vtype = vt;
    }
    return &ge->cached_vlayout;
}

static inline uint16_t ge_read_u16(const uint8_t *p)
{
    uint16_t v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

static inline int16_t ge_read_s16(const uint8_t *p)
{
    int16_t v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint32_t ge_read_u32(const uint8_t *p)
{
    uint32_t v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

static inline float ge_read_f32(const uint8_t *p)
{
    float v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint32_t unpack_vtx_color(const uint8_t *p, uint32_t col_fmt)
{
    if (col_fmt == 7U)
        return ge_read_u32(p);
    uint16_t v = ge_read_u16(p);
    if (col_fmt == 4U) {
        uint32_t r = (v & 0x1FU);
        uint32_t g = (v >> 5) & 0x3FU;
        uint32_t b = (v >> 11) & 0x1FU;
        return 0xFF000000U | (((b << 3) | (b >> 2)) << 16)
             | (((g << 2) | (g >> 4)) << 8) | ((r << 3) | (r >> 2));
    } else if (col_fmt == 5U) {
        uint32_t r = (v & 0x1FU);
        uint32_t g = (v >> 5) & 0x1FU;
        uint32_t b = (v >> 10) & 0x1FU;
        uint32_t a = (v >> 15) ? 0xFFU : 0x00U;
        return (a << 24) | (((b << 3) | (b >> 2)) << 16)
             | (((g << 3) | (g >> 2)) << 8) | ((r << 3) | (r >> 2));
    } else {
        uint32_t r = (v & 0x0FU) * 0x11U;
        uint32_t g = ((v >> 4) & 0x0FU) * 0x11U;
        uint32_t b = ((v >> 8) & 0x0FU) * 0x11U;
        uint32_t a = ((v >> 12) & 0x0FU) * 0x11U;
        return (a << 24) | (b << 16) | (g << 8) | r;
    }
}

static void decode_one_raw_vertex(const uint8_t *vp, const GeVtypeLayout *l,
                                  uint32_t default_col, float wgt_out[8],
                                  GeRawVert *out)
{
    /* Weights */
    if (l->wgt_fmt) {
        if (l->wgt_fmt == 1U) {
            for (uint32_t i = 0; i < l->wgt_cnt; ++i)
                wgt_out[i] = (float)vp[i] * (1.0f / 128.0f);
        } else if (l->wgt_fmt == 2U) {
            for (uint32_t i = 0; i < l->wgt_cnt; ++i)
                wgt_out[i] = (float)ge_read_u16(vp + i * 2U) * (1.0f / 32768.0f);
        } else {
            for (uint32_t i = 0; i < l->wgt_cnt; ++i)
                wgt_out[i] = ge_read_f32(vp + i * 4U);
        }
    }

    /* Texture UV */
    if (l->tex_fmt == 0U) {
        out->uv[0] = 0.0f;
        out->uv[1] = 0.0f;
    } else if (l->tex_fmt == 1U) {
        const uint8_t *t = vp + l->off_tex;
        float s = l->through ? 1.0f : (1.0f / 128.0f);
        out->uv[0] = (float)t[0] * s;
        out->uv[1] = (float)t[1] * s;
    } else if (l->tex_fmt == 2U) {
        const uint8_t *t = vp + l->off_tex;
        float s = l->through ? 1.0f : (1.0f / 32768.0f);
        out->uv[0] = (float)ge_read_u16(t + 0U) * s;
        out->uv[1] = (float)ge_read_u16(t + 2U) * s;
    } else {
        const uint8_t *t = vp + l->off_tex;
        out->uv[0] = ge_read_f32(t + 0U);
        out->uv[1] = ge_read_f32(t + 4U);
    }

    /* Color */
    if (l->col_fmt >= 4U)
        out->col = unpack_vtx_color(vp + l->off_col, l->col_fmt);
    else
        out->col = default_col;

    /* Normal (real PSP GE uses (0,0,0) when nrm_fmt == 0 -> zero diffuse/specular) */
    if (l->nrm_fmt == 0U) {
        out->nrm[0] = 0.0f;
        out->nrm[1] = 0.0f;
        out->nrm[2] = 0.0f;
    } else if (l->nrm_fmt == 1U) {
        const int8_t *n = (const int8_t *)(vp + l->off_nrm);
        out->nrm[0] = (float)n[0] * (1.0f / 128.0f);
        out->nrm[1] = (float)n[1] * (1.0f / 128.0f);
        out->nrm[2] = (float)n[2] * (1.0f / 128.0f);
    } else if (l->nrm_fmt == 2U) {
        const uint8_t *n = vp + l->off_nrm;
        out->nrm[0] = (float)ge_read_s16(n + 0U) * (1.0f / 32768.0f);
        out->nrm[1] = (float)ge_read_s16(n + 2U) * (1.0f / 32768.0f);
        out->nrm[2] = (float)ge_read_s16(n + 4U) * (1.0f / 32768.0f);
    } else {
        const uint8_t *n = vp + l->off_nrm;
        out->nrm[0] = ge_read_f32(n + 0U);
        out->nrm[1] = ge_read_f32(n + 4U);
        out->nrm[2] = ge_read_f32(n + 8U);
    }

    /* Position */
    if (l->pos_fmt == 0U) {
        out->pos[0] = 0.0f;
        out->pos[1] = 0.0f;
        out->pos[2] = 0.0f;
    } else if (l->pos_fmt == 1U) {
        const int8_t *p = (const int8_t *)(vp + l->off_pos);
        if (l->through) {
            out->pos[0] = (float)p[0];
            out->pos[1] = (float)p[1];
            out->pos[2] = (float)(uint8_t)p[2];
        } else {
            out->pos[0] = (float)p[0] * (1.0f / 128.0f);
            out->pos[1] = (float)p[1] * (1.0f / 128.0f);
            out->pos[2] = (float)p[2] * (1.0f / 128.0f);
        }
    } else if (l->pos_fmt == 2U) {
        const uint8_t *p = vp + l->off_pos;
        if (l->through) {
            out->pos[0] = (float)ge_read_s16(p + 0U);
            out->pos[1] = (float)ge_read_s16(p + 2U);
            out->pos[2] = (float)ge_read_u16(p + 4U);
        } else {
            out->pos[0] = (float)ge_read_s16(p + 0U) * (1.0f / 32768.0f);
            out->pos[1] = (float)ge_read_s16(p + 2U) * (1.0f / 32768.0f);
            out->pos[2] = (float)ge_read_s16(p + 4U) * (1.0f / 32768.0f);
        }
    } else {
        const uint8_t *p = vp + l->off_pos;
        out->pos[0] = ge_read_f32(p + 0U);
        out->pos[1] = ge_read_f32(p + 4U);
        out->pos[2] = ge_read_f32(p + 8U);
    }
}

static void decode_vertex_full_raw(const GeState *ge, const uint8_t *base_ptr,
                                   const GeVtypeLayout *l, uint32_t vtx_idx,
                                   uint32_t default_col, int rev_nrm, int need_nrm,
                                   GeRawVert *out)
{
    uint32_t       total_stride = l->stride * l->mrp_cnt;
    const uint8_t *vp           = base_ptr + vtx_idx * total_stride;

    GeRawVert tmp;
    float     wgts[8] = { 0 };

    if (l->mrp_cnt == 1U) {
        decode_one_raw_vertex(vp, l, default_col, wgts, &tmp);
    } else {
        /* Multi-target vertex morphing (skip zero-weight targets!) */
        float pos[3] = { 0 }, nrm[3] = { 0 }, uv[2] = { 0 }, col[4] = { 0 };
        for (uint32_t m = 0; m < l->mrp_cnt; ++m) {
            float w = ge->morph[m];
            if (w == 0.0f)
                continue;
            GeRawVert mv;
            float     mw[8] = { 0 };
            decode_one_raw_vertex(vp + m * l->stride, l, default_col, mw, &mv);
            pos[0] += mv.pos[0] * w; pos[1] += mv.pos[1] * w; pos[2] += mv.pos[2] * w;
            nrm[0] += mv.nrm[0] * w; nrm[1] += mv.nrm[1] * w; nrm[2] += mv.nrm[2] * w;
            uv[0]  += mv.uv[0]  * w; uv[1]  += mv.uv[1]  * w;
            col[0] += (float)((mv.col >>  0) & 0xFFU) * w;
            col[1] += (float)((mv.col >>  8) & 0xFFU) * w;
            col[2] += (float)((mv.col >> 16) & 0xFFU) * w;
            col[3] += (float)((mv.col >> 24) & 0xFFU) * w;
            for (uint32_t b = 0; b < l->wgt_cnt; ++b)
                wgts[b] += mw[b] * w;
        }
        tmp.pos[0] = pos[0]; tmp.pos[1] = pos[1]; tmp.pos[2] = pos[2];
        tmp.nrm[0] = nrm[0]; tmp.nrm[1] = nrm[1]; tmp.nrm[2] = nrm[2];
        tmp.uv[0]  = uv[0];  tmp.uv[1]  = uv[1];
        uint32_t r = (col[0] < 0.0f) ? 0U : (col[0] > 255.0f ? 255U : (uint32_t)(col[0] + 0.5f));
        uint32_t g = (col[1] < 0.0f) ? 0U : (col[1] > 255.0f ? 255U : (uint32_t)(col[1] + 0.5f));
        uint32_t b = (col[2] < 0.0f) ? 0U : (col[2] > 255.0f ? 255U : (uint32_t)(col[2] + 0.5f));
        uint32_t a = (col[3] < 0.0f) ? 0U : (col[3] > 255.0f ? 255U : (uint32_t)(col[3] + 0.5f));
        tmp.col = (a << 24) | (b << 16) | (g << 8) | r;
    }

    /* 8-bone hardware skinning (skipped in THROUGH mode; skip normal skinning if unused) */
    if (l->wgt_cnt > 0U && !l->through) {
        float sp[3] = { 0, 0, 0 };
        float sn[3] = { 0, 0, 0 };
        int skin_nrm = (need_nrm && l->nrm_fmt != 0U);
        for (uint32_t b = 0; b < l->wgt_cnt; ++b) {
            float w = wgts[b];
            if (w == 0.0f)
                continue;
            float tp[3], tn[3];
            mtx43_transform_pt(ge->bone[b], tmp.pos, tp);
            sp[0] += tp[0] * w; sp[1] += tp[1] * w; sp[2] += tp[2] * w;
            if (skin_nrm) {
                mtx43_transform_vec(ge->bone[b], tmp.nrm, tn);
                sn[0] += tn[0] * w; sn[1] += tn[1] * w; sn[2] += tn[2] * w;
            }
        }
        tmp.pos[0] = sp[0]; tmp.pos[1] = sp[1]; tmp.pos[2] = sp[2];
        if (skin_nrm) {
            tmp.nrm[0] = sn[0]; tmp.nrm[1] = sn[1]; tmp.nrm[2] = sn[2];
        }
    }

    if (rev_nrm && need_nrm && l->nrm_fmt) {
        tmp.nrm[0] = -tmp.nrm[0];
        tmp.nrm[1] = -tmp.nrm[1];
        tmp.nrm[2] = -tmp.nrm[2];
    }

    /* Apply CPU-side UV transform for tmap == 0 (eliminates USCALE..VOFFSET batch flushes!) */
    if (!l->through && (ge->regs[GE_CMD_TMAP] & 3U) == 0U) {
        tmp.uv[0] = tmp.uv[0] * ge->uscale + ge->uoffset;
        tmp.uv[1] = tmp.uv[1] * ge->vscale + ge->voffset;
    }

    *out = tmp;
}

static void decode_vertex_full(const GeState *ge, const uint8_t *base_ptr,
                               const GeVtypeLayout *l, uint32_t vtx_idx,
                               uint32_t default_col, int rev_nrm, int need_nrm,
                               GeVertex *out)
{
    GeRawVert tmp;
    decode_vertex_full_raw(ge, base_ptr, l, vtx_idx, default_col, rev_nrm, need_nrm, &tmp);
    ge_pack_raw_vert_wc(out, &tmp);
}

/* ---- PSP -> GXM Enum Translators ---- */

/*
 * Forward-Z bijection (z_gxm = 1.0 - z_psp): maps PSP's typical Reverse-Z
 * (zScale=-0.5, GEQUAL, clear=0) to SGX543's native Forward-Z (zScale=+0.5,
 * LEQUAL, clear=1.0) on DF32_S8, reversing LESS/LEQUAL <-> GREATER/GEQUAL.
 */
static SceGxmDepthFunc psp_to_gxm_depth_func(uint32_t f)
{
    switch (f & 7U) {
        case 0: return SCE_GXM_DEPTH_FUNC_NEVER;
        case 1: return SCE_GXM_DEPTH_FUNC_ALWAYS;
        case 2: return SCE_GXM_DEPTH_FUNC_EQUAL;
        case 3: return SCE_GXM_DEPTH_FUNC_NOT_EQUAL;
        case 4: return SCE_GXM_DEPTH_FUNC_GREATER;
        case 5: return SCE_GXM_DEPTH_FUNC_GREATER_EQUAL;
        case 6: return SCE_GXM_DEPTH_FUNC_LESS;
        default: return SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
    }
}

static SceGxmStencilFunc psp_to_gxm_stencil_func(uint32_t f)
{
    switch (f & 7U) {
        case 0: return SCE_GXM_STENCIL_FUNC_NEVER;
        case 1: return SCE_GXM_STENCIL_FUNC_ALWAYS;
        case 2: return SCE_GXM_STENCIL_FUNC_EQUAL;
        case 3: return SCE_GXM_STENCIL_FUNC_NOT_EQUAL;
        case 4: return SCE_GXM_STENCIL_FUNC_LESS;
        case 5: return SCE_GXM_STENCIL_FUNC_LESS_EQUAL;
        case 6: return SCE_GXM_STENCIL_FUNC_GREATER;
        default: return SCE_GXM_STENCIL_FUNC_GREATER_EQUAL;
    }
}

static SceGxmStencilOp psp_to_gxm_stencil_op(uint32_t op)
{
    switch (op & 7U) {
        case 0: return SCE_GXM_STENCIL_OP_KEEP;
        case 1: return SCE_GXM_STENCIL_OP_ZERO;
        case 2: return SCE_GXM_STENCIL_OP_REPLACE;
        case 3: return SCE_GXM_STENCIL_OP_INVERT;
        case 4: return SCE_GXM_STENCIL_OP_INCR;
        case 5: return SCE_GXM_STENCIL_OP_DECR;
        default: return SCE_GXM_STENCIL_OP_KEEP;
    }
}

/* Evaluate PSP stencil comparison (ref <op> dst) statically for 0-bit / 1-bit FBs */
static int eval_psp_stencil_cmp(uint32_t func, uint32_t r, uint32_t d)
{
    switch (func & 7U) {
        case 0: return 0;
        case 1: return 1;
        case 2: return (r == d);
        case 3: return (r != d);
        case 4: return (r <  d);
        case 5: return (r <= d);
        case 6: return (r >  d);
        default: return (r >= d);
    }
}

/*
 * Configure SceGxm stencil state respecting PSP framebuffer alpha/stencil bit depth:
 *   - GE_PSM_5650 (0-bit): dst stencil is always 0 and never written
 *   - GE_PSM_5551 (1-bit): stored in stencil bit 0 (0 or 1); readback expands 0->0x00, 1->0xFF
 *   - GE_PSM_4444 (4-bit): stored in stencil bits 0..3 (0..15)
 *   - GE_PSM_8888 (8-bit): full 8-bit stencil
 */
static void apply_psp_stencil_state(SceGxmContext *gxm, uint32_t psm,
                                    uint32_t st, uint32_t sop, uint32_t pmsk2)
{
    uint32_t func = st & 7U;
    uint8_t  ref  = (uint8_t)((st >> 8) & 0xFFU);
    uint8_t  msk  = (uint8_t)((st >> 16) & 0xFFU);
    uint32_t s_sf = (sop >>  0) & 7U;
    uint32_t s_zf = (sop >>  8) & 7U;
    uint32_t s_zp = (sop >> 16) & 7U;

    if (psm == GE_PSM_5650) {
        int pass = eval_psp_stencil_cmp(func, (uint32_t)(ref & msk), 0U);
        SceGxmStencilFunc gf = pass ? SCE_GXM_STENCIL_FUNC_ALWAYS : SCE_GXM_STENCIL_FUNC_NEVER;
        sceGxmSetFrontStencilRef(gxm, 0);
        sceGxmSetBackStencilRef(gxm, 0);
        sceGxmSetFrontStencilFunc(gxm, gf, SCE_GXM_STENCIL_OP_KEEP,
                                  SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0, 0);
        sceGxmSetBackStencilFunc(gxm, gf, SCE_GXM_STENCIL_OP_KEEP,
                                 SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0, 0);
        return;
    }

    if (psm == GE_PSM_5551) {
        uint32_t r     = (uint32_t)(ref & msk);
        int      pass0 = eval_psp_stencil_cmp(func, r, 0U);
        int      pass1 = eval_psp_stencil_cmp(func, r, (uint32_t)msk);
        uint8_t  g_ref = (ref & 0x80U) ? 1U : 0U;
        uint8_t  wmsk  = ((pmsk2 & 0x80U) == 0U) ? 1U : 0U;

        /* If ALWAYS and INCR is used without REPLACE, set ref=1 so INCR -> REPLACE(1) saturates! */
        int has_incr    = (s_sf == 4U || s_zf == 4U || s_zp == 4U);
        int has_replace = (s_sf == 2U || s_zf == 2U || s_zp == 2U);
        if (pass0 && pass1 && has_incr && !has_replace)
            g_ref = 1U;

        SceGxmStencilFunc gf;
        if      (pass0 && pass1)  gf = SCE_GXM_STENCIL_FUNC_ALWAYS;
        else if (!pass0 && !pass1) gf = SCE_GXM_STENCIL_FUNC_NEVER;
        else if (!pass0 && pass1) gf = (g_ref == 1U) ? SCE_GXM_STENCIL_FUNC_EQUAL : SCE_GXM_STENCIL_FUNC_NOT_EQUAL;
        else                      gf = (g_ref == 0U) ? SCE_GXM_STENCIL_FUNC_EQUAL : SCE_GXM_STENCIL_FUNC_NOT_EQUAL;

        SceGxmStencilOp op_sf = (s_sf == 4U && g_ref == 1U) ? SCE_GXM_STENCIL_OP_REPLACE : psp_to_gxm_stencil_op(s_sf);
        SceGxmStencilOp op_zf = (s_zf == 4U && g_ref == 1U) ? SCE_GXM_STENCIL_OP_REPLACE : psp_to_gxm_stencil_op(s_zf);
        SceGxmStencilOp op_zp = (s_zp == 4U && g_ref == 1U) ? SCE_GXM_STENCIL_OP_REPLACE : psp_to_gxm_stencil_op(s_zp);

        sceGxmSetFrontStencilRef(gxm, g_ref);
        sceGxmSetBackStencilRef(gxm, g_ref);
        sceGxmSetFrontStencilFunc(gxm, gf, op_sf, op_zf, op_zp, 1U, wmsk);
        sceGxmSetBackStencilFunc(gxm, gf, op_sf, op_zf, op_zp, 1U, wmsk);
        return;
    }

    if (psm == GE_PSM_4444) {
        uint8_t g_ref  = (uint8_t)((ref >> 4) & 0x0FU);
        uint8_t g_msk  = (uint8_t)((msk >> 4) & 0x0FU);
        uint8_t g_wmsk = (uint8_t)((~(pmsk2 >> 4)) & 0x0FU);
        SceGxmStencilFunc gf    = psp_to_gxm_stencil_func(func);
        SceGxmStencilOp   op_sf = psp_to_gxm_stencil_op(s_sf);
        SceGxmStencilOp   op_zf = psp_to_gxm_stencil_op(s_zf);
        SceGxmStencilOp   op_zp = psp_to_gxm_stencil_op(s_zp);

        sceGxmSetFrontStencilRef(gxm, g_ref);
        sceGxmSetBackStencilRef(gxm, g_ref);
        sceGxmSetFrontStencilFunc(gxm, gf, op_sf, op_zf, op_zp, g_msk, g_wmsk);
        sceGxmSetBackStencilFunc(gxm, gf, op_sf, op_zf, op_zp, g_msk, g_wmsk);
        return;
    }

    /* GE_PSM_8888: full 8-bit stencil */
    SceGxmStencilFunc gf    = psp_to_gxm_stencil_func(func);
    SceGxmStencilOp   op_sf = psp_to_gxm_stencil_op(s_sf);
    SceGxmStencilOp   op_zf = psp_to_gxm_stencil_op(s_zf);
    SceGxmStencilOp   op_zp = psp_to_gxm_stencil_op(s_zp);
    uint8_t           wmsk  = (uint8_t)(~(pmsk2 & 0xFFU));

    sceGxmSetFrontStencilRef(gxm, ref);
    sceGxmSetBackStencilRef(gxm, ref);
    sceGxmSetFrontStencilFunc(gxm, gf, op_sf, op_zf, op_zp, msk, wmsk);
    sceGxmSetBackStencilFunc(gxm, gf, op_sf, op_zf, op_zp, msk, wmsk);
}

/* Map PSP PMSK1/PMSK2 to a GXM channel mask; returns 0 when __nativecolor is needed */
static int build_color_mask(const GeState *ge, uint8_t *cmask_out)
{
    /*
     * Bit-granular PMSK1/PMSK2 (partial channel bitmasks) need __nativecolor.
     * Mask to the active PSP framebuffer bit depth (FPF) so non-existent low bits
     * (e.g. PMSK2=0x01 on PSM_5551) never force an unnecessary __nativecolor fallback.
     * Also, when ABE=1, PSP hardware blending always preserves destination alpha
     * (alphaSrc=ZERO, alphaDst=ONE), so PMSK2 has no color-buffer effect.
     */
    uint32_t fpf    = ge->regs[GE_CMD_FPF] & 3U;
    int      abe_on = (ge->regs[GE_CMD_ABE] & 1U) != 0;
    uint32_t m_r    = (ge->regs[GE_CMD_PMSK1] >>  0) & 0xFFU;
    uint32_t m_g    = (ge->regs[GE_CMD_PMSK1] >>  8) & 0xFFU;
    uint32_t m_b    = (ge->regs[GE_CMD_PMSK1] >> 16) & 0xFFU;
    uint32_t m_a    = (ge->regs[GE_CMD_PMSK2] >>  0) & 0xFFU;

    if (fpf == GE_PSM_5650) {
        m_r &= 0xF8U; if (m_r == 0xF8U) m_r = 0xFFU;
        m_g &= 0xFCU; if (m_g == 0xFCU) m_g = 0xFFU;
        m_b &= 0xF8U; if (m_b == 0xF8U) m_b = 0xFFU;
        m_a  = 0U;
    } else if (fpf == GE_PSM_5551) {
        m_r &= 0xF8U; if (m_r == 0xF8U) m_r = 0xFFU;
        m_g &= 0xF8U; if (m_g == 0xF8U) m_g = 0xFFU;
        m_b &= 0xF8U; if (m_b == 0xF8U) m_b = 0xFFU;
        m_a  = (m_a & 0x80U) ? 0xFFU : 0U;
    } else if (fpf == GE_PSM_4444) {
        m_r &= 0xF0U; if (m_r == 0xF0U) m_r = 0xFFU;
        m_g &= 0xF0U; if (m_g == 0xF0U) m_g = 0xFFU;
        m_b &= 0xF0U; if (m_b == 0xF0U) m_b = 0xFFU;
        m_a &= 0xF0U; if (m_a == 0xF0U) m_a = 0xFFU;
    }
    if (abe_on)
        m_a = 0U;

    if ((m_r != 0U && m_r != 0xFFU) || (m_g != 0U && m_g != 0xFFU) ||
        (m_b != 0U && m_b != 0xFFU) || (m_a != 0U && m_a != 0xFFU))
        return 0;

    uint8_t cmask = 0;
    if (m_r == 0U) cmask |= SCE_GXM_COLOR_MASK_R;
    if (m_g == 0U) cmask |= SCE_GXM_COLOR_MASK_G;
    if (m_b == 0U) cmask |= SCE_GXM_COLOR_MASK_B;
    if (m_a == 0U) cmask |= SCE_GXM_COLOR_MASK_A;

    *cmask_out = cmask;
    return 1;
}

/*
 * Try to map PSP blend + mask + logic-op to SGX543 fixed-function U8 blending.
 * Also maps PSP 2*SRC_ALPHA / 1-2*SRC_ALPHA (sf/df in {6,7}) directly onto HW U8
 * blending via *alpha_scale_out = 2.0f (safe because PSP ABE=1 preserves dst alpha).
 * Returns 1 if exact HW blend is possible (fills *bi), 0 if __nativecolor is needed.
 */
static int try_build_hw_blend(const GeState *ge, int allow_const_alpha,
                              SceGxmBlendInfo *bi, int *has_blend,
                              float *alpha_scale_out)
{
    *alpha_scale_out = 1.0f;

    /* Logic ops (other than COPY=3) need __nativecolor */
    if ((ge->regs[GE_CMD_LOE] & 1U) && ((ge->regs[GE_CMD_LOP] & 0xFU) != 3U))
        return 0;

    int     abe_on = (ge->regs[GE_CMD_ABE] & 1U) != 0;
    uint8_t cmask  = 0;
    if (!build_color_mask(ge, &cmask))
        return 0;

    if (!abe_on) {
        if (cmask == SCE_GXM_COLOR_MASK_ALL) {
            *has_blend = 0;
            return 1;
        }
        sceClibMemset(bi, 0, sizeof(*bi));
        bi->colorMask = cmask;
        bi->colorFunc = SCE_GXM_BLEND_FUNC_NONE;
        bi->alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
        *has_blend    = 1;
        return 1;
    }

    uint32_t alpha_reg = ge->regs[GE_CMD_ALPHA];
    uint32_t sf = (alpha_reg >> 0) & 0xFU;
    uint32_t df = (alpha_reg >> 4) & 0xFU;
    uint32_t op = (alpha_reg >> 8) & 0x7U;

    SceGxmBlendFunc g_op;
    switch (op) {
        case 0: g_op = SCE_GXM_BLEND_FUNC_ADD;              break;
        case 1: g_op = SCE_GXM_BLEND_FUNC_SUBTRACT;         break;
        case 2: g_op = SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT; break;
        case 3: g_op = SCE_GXM_BLEND_FUNC_MIN;              break;
        case 4: g_op = SCE_GXM_BLEND_FUNC_MAX;              break;
        default: return 0; /* ABS (op==5) needs __nativecolor */
    }

    SceGxmBlendFactor g_sf, g_df;
    uint32_t sfix = ge->regs[GE_CMD_SFIX] & 0x00FFFFFFU;
    uint32_t dfix = ge->regs[GE_CMD_DFIX] & 0x00FFFFFFU;

    /* SceGxm requires factor=ONE for MIN/MAX (PSP also ignores factors for MIN/MAX) */
    if (op == 3U || op == 4U) {
        g_sf = SCE_GXM_BLEND_FACTOR_ONE;
        g_df = SCE_GXM_BLEND_FACTOR_ONE;
    } else {
        int sf_1x = (sf == 2U || sf == 3U);
        int sf_2x = (sf == 6U || sf == 7U);
        int df_1x = (df == 2U || df == 3U);
        int df_2x = (df == 6U || df == 7U);

        /* Mixing 1*srcA with 2*srcA in the same blend equation needs __nativecolor */
        if ((sf_2x && df_1x) || (df_2x && sf_1x))
            return 0;

        int s_is_fix = (sf == 10U && sfix != 0x000000U && sfix != 0xFFFFFFU);
        int d_is_fix = (df == 10U && dfix != 0x000000U && dfix != 0xFFFFFFU);

        if (s_is_fix || d_is_fix) {
            /* Map grayscale FIXA/FIXB blends onto fast HW U8 blend via negative uAlphaScale! */
            if (!allow_const_alpha)
                return 0;
            int s_gray = ((sfix & 0xFFU) == ((sfix >> 8) & 0xFFU) &&
                          (sfix & 0xFFU) == ((sfix >> 16) & 0xFFU));
            int d_gray = ((dfix & 0xFFU) == ((dfix >> 8) & 0xFFU) &&
                          (dfix & 0xFFU) == ((dfix >> 16) & 0xFFU));

            if (s_is_fix && d_is_fix) {
                if (!s_gray || !d_gray)
                    return 0;
                uint32_t sk = sfix & 0xFFU;
                uint32_t dk = dfix & 0xFFU;
                if (sk + dk >= 254U && sk + dk <= 256U) {
                    g_sf             = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
                    g_df             = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                    *alpha_scale_out = -(float)sk * (1.0f / 255.0f);
                } else if (sk == dk) {
                    g_sf             = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
                    g_df             = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
                    *alpha_scale_out = -(float)sk * (1.0f / 255.0f);
                } else {
                    return 0;
                }
            } else if (s_is_fix) {
                if (!s_gray || df_1x || df_2x)
                    return 0;
                g_sf             = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
                *alpha_scale_out = -(float)(sfix & 0xFFU) * (1.0f / 255.0f);
                switch (df) {
                    case 0: g_df = SCE_GXM_BLEND_FACTOR_SRC_COLOR;           break;
                    case 1: g_df = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; break;
                    case 4: g_df = SCE_GXM_BLEND_FACTOR_DST_ALPHA;           break;
                    case 5: g_df = SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; break;
                    case 10:
                        g_df = (dfix == 0x000000U) ? SCE_GXM_BLEND_FACTOR_ZERO
                                                   : SCE_GXM_BLEND_FACTOR_ONE;
                        break;
                    default: return 0;
                }
            } else {
                if (!d_gray || sf_1x || sf_2x)
                    return 0;
                g_df             = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
                *alpha_scale_out = -(float)(dfix & 0xFFU) * (1.0f / 255.0f);
                switch (sf) {
                    case 0: g_sf = SCE_GXM_BLEND_FACTOR_DST_COLOR;           break;
                    case 1: g_sf = SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR; break;
                    case 4: g_sf = SCE_GXM_BLEND_FACTOR_DST_ALPHA;           break;
                    case 5: g_sf = SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; break;
                    case 10:
                        g_sf = (sfix == 0x000000U) ? SCE_GXM_BLEND_FACTOR_ZERO
                                                   : SCE_GXM_BLEND_FACTOR_ONE;
                        break;
                    default: return 0;
                }
            }
        } else {
            if (sf_2x || df_2x)
                *alpha_scale_out = 2.0f;

            switch (sf) {
                case 0: g_sf = SCE_GXM_BLEND_FACTOR_DST_COLOR;           break;
                case 1: g_sf = SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR; break;
                case 2:
                case 6: g_sf = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;           break;
                case 3:
                case 7: g_sf = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; break;
                case 4: g_sf = SCE_GXM_BLEND_FACTOR_DST_ALPHA;           break;
                case 5: g_sf = SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; break;
                case 10:
                    if      (sfix == 0x000000U) g_sf = SCE_GXM_BLEND_FACTOR_ZERO;
                    else if (sfix == 0xFFFFFFU) g_sf = SCE_GXM_BLEND_FACTOR_ONE;
                    else return 0;
                    break;
                default: return 0; /* 2*dstA -> __nativecolor */
            }

            switch (df) {
                case 0: g_df = SCE_GXM_BLEND_FACTOR_SRC_COLOR;           break;
                case 1: g_df = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; break;
                case 2:
                case 6: g_df = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;           break;
                case 3:
                case 7: g_df = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; break;
                case 4: g_df = SCE_GXM_BLEND_FACTOR_DST_ALPHA;           break;
                case 5: g_df = SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; break;
                case 10:
                    if      (dfix == 0x000000U) g_df = SCE_GXM_BLEND_FACTOR_ZERO;
                    else if (dfix == 0xFFFFFFU) g_df = SCE_GXM_BLEND_FACTOR_ONE;
                    else return 0;
                    break;
                default: return 0; /* 2*dstA -> __nativecolor */
            }
        }
    }

    bi->colorMask = cmask;
    bi->colorFunc = g_op;
    bi->colorSrc  = g_sf;
    bi->colorDst  = g_df;
    /* PSP preserves destination alpha when alpha blending is enabled */
    bi->alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    bi->alphaSrc  = SCE_GXM_BLEND_FACTOR_ZERO;
    bi->alphaDst  = SCE_GXM_BLEND_FACTOR_ONE;
    *has_blend    = 1;
    return 1;
}

/*
 * Map FIXA / FIXB blends that try_build_hw_blend() rejects (RGB tints, unrelated gray
 * factors, or any of them under ATEST) to exact HW blending: the fragment variant
 * outputs src * FIXA, so the source factor becomes ONE and output alpha is free to carry
 * a gray FIXB. An RGB FIXB instead needs a preceding dst *= FIXB pass (*tint_out = 1).
 */
static int try_build_fix_blend(const GeState *ge, int ate_active, int allow_tint,
                               SceGxmBlendInfo *bi, int *tint_out)
{
    uint32_t alpha_reg = ge->regs[GE_CMD_ALPHA];
    uint32_t op        = (alpha_reg >> 8) & 7U;
    uint32_t dfix      = ge->regs[GE_CMD_DFIX] & 0x00FFFFFFU;
    uint8_t  cmask     = 0;

    if ((ge->regs[GE_CMD_ABE] & 1U) == 0U || (alpha_reg & 0xFFU) != 0xAAU || op > 2U)
        return 0;
    if ((ge->regs[GE_CMD_LOE] & 1U) != 0U && (ge->regs[GE_CMD_LOP] & 0xFU) != 3U)
        return 0;
    /* src - dst cannot leave dst untouched for pixels failing the alpha test */
    if (op == 1U && ate_active)
        return 0;
    if (!build_color_mask(ge, &cmask))
        return 0;

    int gray = ((dfix & 0xFFU) == ((dfix >> 8) & 0xFFU) &&
                (dfix & 0xFFU) == ((dfix >> 16) & 0xFFU));
    if (!gray && (!allow_tint || op == 1U))
        return 0;

    bi->colorMask = cmask;
    bi->colorFunc = (op == 0U) ? SCE_GXM_BLEND_FUNC_ADD
                  : (op == 1U) ? SCE_GXM_BLEND_FUNC_SUBTRACT
                               : SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
    bi->colorSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    bi->colorDst  = gray ? SCE_GXM_BLEND_FACTOR_SRC_ALPHA : SCE_GXM_BLEND_FACTOR_ONE;
    /* PSP preserves destination alpha when alpha blending is enabled */
    bi->alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    bi->alphaSrc  = SCE_GXM_BLEND_FACTOR_ZERO;
    bi->alphaDst  = SCE_GXM_BLEND_FACTOR_ONE;
    *tint_out     = !gray;
    return 1;
}

/*
 * Map blends that use both alpha and 2 * alpha (e.g. LBP's vignette, 2 * srcA over
 * 1 - srcA) to exact HW blending: the fragment variant multiplies the source factor in, so
 * output alpha only has to serve the destination. *src_2x tells which side is doubled.
 */
static int try_build_premul_blend(const GeState *ge, int ate_active, uint32_t at_func,
                                  uint32_t at_ref, uint32_t at_msk,
                                  SceGxmBlendInfo *bi, uint32_t *src_2x)
{
    uint32_t alpha_reg = ge->regs[GE_CMD_ALPHA];
    uint32_t sf        = (alpha_reg >> 0) & 0xFU;
    uint32_t df        = (alpha_reg >> 4) & 0xFU;
    uint32_t op        = (alpha_reg >> 8) & 7U;
    uint8_t  cmask     = 0;

    if ((ge->regs[GE_CMD_ABE] & 1U) == 0U || (op != 0U && op != 2U))
        return 0;
    if ((ge->regs[GE_CMD_LOE] & 1U) != 0U && (ge->regs[GE_CMD_LOP] & 0xFU) != 3U)
        return 0;

    int mixed = (sf == 6U && (df == 2U || df == 3U)) || (sf == 2U && (df == 6U || df == 7U));
    if (!mixed || !build_color_mask(ge, &cmask))
        return 0;

    /* Pixels with alpha 0 leave dst untouched under 1 - srcA: only that test may be dropped */
    if (ate_active) {
        int zero_only = at_msk == 0xFFU && (((at_func == 6U || at_func == 3U) && at_ref == 0U) ||
                                            (at_func == 7U && at_ref == 1U));
        if (!zero_only || (df & 1U) == 0U)
            return 0;
    }

    bi->colorMask = cmask;
    bi->colorFunc = (op == 0U) ? SCE_GXM_BLEND_FUNC_ADD : SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
    bi->colorSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    bi->colorDst  = (df & 1U) ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
                              : SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    /* PSP preserves destination alpha when alpha blending is enabled */
    bi->alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    bi->alphaSrc  = SCE_GXM_BLEND_FACTOR_ZERO;
    bi->alphaDst  = SCE_GXM_BLEND_FACTOR_ONE;
    *src_2x       = (sf == 6U) ? 1U : 0U;
    return 1;
}

/*
 * Pick the branch-free ge_f_var program equivalent to a generic fragment program, or
 * GE_FVAR_NONE when only the generic one covers this state.
 */
static uint32_t select_frag_variant(enum GeFragProg fp_kind, int tex_en, uint32_t tfunc,
                                    int fge, int sep_spec, int cte_active,
                                    uint32_t at_func, uint32_t at_msk, float alpha_scale)
{
    /* Untextured cutouts sample the white dummy texture: MODULATE with TCC is an identity */
    uint32_t tf_mode = tfunc & 7U;
    uint32_t repl    = (tex_en && tf_mode == 3U) ? 1U : 0U;
    uint32_t tcc     = tex_en ? ((tfunc >> 8) & 1U) : 1U;
    uint32_t cd2     = tex_en ? ((tfunc >> 16) & 1U) : 0U;
    uint32_t lvl     = sep_spec ? 2U : (fge ? 1U : 0U);
    uint32_t asc     = (alpha_scale != 1.0f) ? 1U : 0U;
    int      at_low  = (at_msk == 0xFFU && (at_func == 6U || at_func == 7U));
    int      tf_ok   = (!tex_en || tf_mode == 0U || tf_mode == 3U);

    switch (fp_kind) {
    case GE_FP_UNTEX:
        return GE_FVAR_KEY(GE_FVK_PLAIN, 0, 0, 0, 0, lvl, asc, 0);
    case GE_FP_TEX_FAST:
        return GE_FVAR_KEY(GE_FVK_PLAIN, 1, repl, tcc, cd2, lvl, asc, 0);
    case GE_FP_DISCARD_FAST:
        if (at_low && tf_ok && !asc)
            return GE_FVAR_KEY(GE_FVK_DISCARD, 1, repl, tcc, cd2, lvl, 0, 0);
        break;
    case GE_FP_BLEND_AT:
        if (at_low && tf_ok && !cte_active && alpha_scale > 0.0f)
            return GE_FVAR_KEY(GE_FVK_CUTOUT, 1, repl, tcc, cd2, lvl, 0, 0);
        break;
    default:
        break;
    }
    return GE_FVAR_NONE;
}

/*
 * Cheap programs for two effects the general shaders do cover, but at 100 to 200 cycles per
 * pixel. The Simpsons Game finds and draws its outlines with them over the whole screen.
 */
static uint32_t select_outline_variant(const GeState *ge, enum GeFragProg fp_kind, int tex_en,
                                       int ate_active, int cte_active, int plain)
{
    uint32_t tfunc = ge->regs[GE_CMD_TFUNC];
    uint32_t mode  = tfunc & 7U;
    uint32_t repl  = (mode == 3U) ? 1U : 0U;
    uint32_t tcc   = (tfunc >> 8) & 1U;

    /* plain: no fog, specular colour or texture matrix */
    if (!tex_en || !plain || ate_active || (mode != 0U && mode != 3U) || (tfunc & 0x10000U) != 0U)
        return GE_FVAR_NONE;

    if (fp_kind == GE_FP_NATIVE && !cte_active) {
        uint32_t pm    = ge->regs[GE_CMD_PMSK1] & 0x00FFFFFFU;
        uint32_t whole = 1U;
        for (uint32_t i = 0; i < 24U; i += 8U)
            whole &= (((pm >> i) & 0xFFU) == 0U || ((pm >> i) & 0xFFU) == 0xFFU);
        if ((ge->regs[GE_CMD_ABE] & 1U) != 0U && ((ge->regs[GE_CMD_ALPHA] >> 8) & 7U) == 5U &&
            (ge->regs[GE_CMD_LOE] & 1U) == 0U && whole)
            return GE_FVAR_KEY(GE_FVK_ABSDIFF, 1, repl, 0, 0, 0, 0, 0);
    }
    if (fp_kind == GE_FP_DISCARD && cte_active && (ge->regs[GE_CMD_CMSK] & 0x00FFFFFFU) == 0x00FFFFFFU) {
        uint32_t func = ge->regs[GE_CMD_CTEST] & 3U;
        if (func >= 2U)
            return GE_FVAR_KEY(GE_FVK_CTEST, 1, repl, tcc, 0, 0, func - 2U, 0);
    }
    return GE_FVAR_NONE;
}

/* ---- CMODE Clear Geometry Preparation (Core 2) & GPU Submission (Core 3 / Inline) ---- */

static int prepare_cmode_clear_geom(GxmGeCtx *c, const GeState *ge, const GeVertex *verts,
                                    uint32_t prim_type, uint32_t vcount,
                                    const GeClearVertex **out_cv, const uint16_t **out_idx,
                                    uint32_t *out_ic, SceGxmPrimitiveType *out_gp,
                                    uint32_t *out_col0, float *out_z0, int *out_is_full)
{
    uint32_t cmode = ge->regs[GE_CMD_CMODE];
    if ((cmode & 0x700U) == 0U)
        return 0;

    /* Scissor (CMODE respects intersection of SCISSOR & REGION!) */
    uint32_t r1  = ge->regs[GE_CMD_REGION1];
    uint32_t r2  = ge->regs[GE_CMD_REGION2];
    uint32_t s1  = ge->regs[GE_CMD_SCISSOR1];
    uint32_t s2  = ge->regs[GE_CMD_SCISSOR2];
    uint32_t rx0 = r1 & 0x3FFU, ry0 = (r1 >> 10) & 0x3FFU;
    uint32_t rx1 = r2 & 0x3FFU, ry1 = (r2 >> 10) & 0x3FFU;
    uint32_t sx0 = s1 & 0x3FFU, sy0 = (s1 >> 10) & 0x3FFU;
    uint32_t sx1 = s2 & 0x3FFU, sy1 = (s2 >> 10) & 0x3FFU;

    uint32_t px0 = (rx0 > sx0) ? rx0 : sx0;
    uint32_t py0 = (ry0 > sy0) ? ry0 : sy0;
    uint32_t px1 = (rx1 < sx1) ? rx1 : sx1;
    uint32_t py1 = (ry1 < sy1) ? ry1 : sy1;
    if (px0 > px1 || py0 > py1)
        return 0;

    uint32_t ev = (prim_type == GE_PRIM_RECTANGLES) ? (vcount * 2U * sizeof(GeClearVertex))
                                                    : (vcount * sizeof(GeClearVertex));
    uint32_t ei = (prim_type == GE_PRIM_RECTANGLES) ? (vcount * 3U * sizeof(uint16_t))
                                                    : (vcount * sizeof(uint16_t));
    geEnsureRingSpace(c, ev + 256U, ei + 256U);

    GeClearVertex *cv      = NULL;
    uint16_t      *idx     = NULL;
    uint32_t       ic      = 0;
    uint32_t       col0    = 0U;
    float          cz0     = 65535.0f;
    int            is_full = 0;

    /* Covering the screen is enough, except on targets that really are larger */
    uint32_t fbp    = ge->regs[GE_CMD_FBP] & 0x00FFFFFFU;
    int      large  = geVfbIsLargeOff(c, fbp);
    float    full_w = large ? (float)(rx1 + 1U) : 480.0f;
    float    full_h = large ? (float)(ry1 + 1U) : 272.0f;

    if (prim_type == GE_PRIM_RECTANGLES) {
        uint32_t quads = vcount >> 1;
        if (quads == 0)
            return 0;
        uint32_t tri_verts = quads * 4U;
        ic  = quads * 6U;
        cv  = (GeClearVertex *)geAllocVerts(c, tri_verts * sizeof(GeClearVertex));
        idx = (uint16_t *)geAllocIndices(c, ic * sizeof(uint16_t));
        if (!cv || !idx)
            return 0;

        float cl_x0     = (float)px0;
        float cl_y0     = (float)py0;
        float cl_x1     = (float)(px1 + 1U);
        float cl_y1     = (float)(py1 + 1U);
        int   full_clip = (px0 == 0U && py0 == 0U && px1 >= 479U && py1 >= 271U &&
                           (ge->regs[GE_CMD_FBW] & 0xFFFFU) == 512U);
        int   uniform   = 1;
        int   v_ok      = full_clip;
        int   h_ok      = full_clip;
        float v_cov     = 0.0f;
        float h_cov     = 0.0f;

        for (uint32_t q = 0; q < quads; ++q) {
            const GeVertex *v0  = &verts[q * 2U + 0U];
            const GeVertex *v1  = &verts[q * 2U + 1U];
            uint32_t        col = v1->col;
            float           z0  = v1->pos[2];
            if (z0 < 0.0f) z0 = 0.0f;
            if (z0 > 65535.0f) z0 = 65535.0f;
            /* Forward-Z bijection: z_gxm = 1.0 - z_psp */
            float cz = 65535.0f - z0;
            if (q == 0U) {
                col0 = col;
                cz0  = cz;
            } else if (col != col0 || cz != cz0) {
                uniform = 0;
            }

            float qx0 = (v0->pos[0] < v1->pos[0]) ? v0->pos[0] : v1->pos[0];
            float qx1 = (v0->pos[0] < v1->pos[0]) ? v1->pos[0] : v0->pos[0];
            float qy0 = (v0->pos[1] < v1->pos[1]) ? v0->pos[1] : v1->pos[1];
            float qy1 = (v0->pos[1] < v1->pos[1]) ? v1->pos[1] : v0->pos[1];
            if (qx0 < cl_x0) qx0 = cl_x0;
            if (qy0 < cl_y0) qy0 = cl_y0;
            if (qx1 > cl_x1) qx1 = cl_x1;
            if (qy1 > cl_y1) qy1 = cl_y1;
            if (qx1 < qx0) qx1 = qx0;
            if (qy1 < qy0) qy1 = qy0;

            if (v_ok) {
                if (qy0 <= 0.0f && qy1 >= full_h && qx0 <= v_cov) {
                    if (qx1 > v_cov) v_cov = qx1;
                } else {
                    v_ok = 0;
                }
            }
            if (h_ok) {
                if (qx0 <= 0.0f && qx1 >= full_w && qy0 <= h_cov) {
                    if (qy1 > h_cov) h_cov = qy1;
                } else {
                    h_ok = 0;
                }
            }

            uint32_t b = q * 4U;
            cv[b + 0] = (GeClearVertex){ { qx0, qy0, cz }, col };
            cv[b + 1] = (GeClearVertex){ { qx1, qy0, cz }, col };
            cv[b + 2] = (GeClearVertex){ { qx0, qy1, cz }, col };
            cv[b + 3] = (GeClearVertex){ { qx1, qy1, cz }, col };

            idx[q * 6U + 0U] = (uint16_t)(b + 0U);
            idx[q * 6U + 1U] = (uint16_t)(b + 1U);
            idx[q * 6U + 2U] = (uint16_t)(b + 2U);
            idx[q * 6U + 3U] = (uint16_t)(b + 2U);
            idx[q * 6U + 4U] = (uint16_t)(b + 1U);
            idx[q * 6U + 5U] = (uint16_t)(b + 3U);
        }
        is_full = (uniform && ((v_ok && v_cov >= full_w) || (h_ok && h_cov >= full_h))) ? 1 : 0;
    } else {
        if (vcount < 3U)
            return 0;
        ic  = vcount;
        cv  = (GeClearVertex *)geAllocVerts(c, vcount * sizeof(GeClearVertex));
        idx = (uint16_t *)geAllocIndices(c, ic * sizeof(uint16_t));
        if (!cv || !idx)
            return 0;
        for (uint32_t i = 0; i < vcount; ++i) {
            float z0 = verts[i].pos[2];
            if (z0 < 0.0f) z0 = 0.0f;
            if (z0 > 65535.0f) z0 = 65535.0f;
            float cz = 65535.0f - z0;
            if (i == 0U) {
                col0 = verts[i].col;
                cz0  = cz;
            }
            cv[i]  = (GeClearVertex){ { verts[i].pos[0], verts[i].pos[1], cz }, verts[i].col };
            idx[i] = (uint16_t)i;
        }
    }

    *out_cv      = cv;
    *out_idx     = idx;
    *out_ic      = ic;
    *out_gp      = (prim_type == GE_PRIM_TRIANGLE_STRIP) ? SCE_GXM_PRIMITIVE_TRIANGLE_STRIP
                 : (prim_type == GE_PRIM_TRIANGLE_FAN)   ? SCE_GXM_PRIMITIVE_TRIANGLE_FAN
                                                         : SCE_GXM_PRIMITIVE_TRIANGLES;
    *out_col0    = col0;
    *out_z0      = cz0;
    *out_is_full = is_full;
    c->c2_wc_dirty = 1U;
    return 1;
}

static void submit_cmode_clear_gpu(GxmGeCtx *c, const GeState *ge,
                                   const GeClearVertex *cv, const uint16_t *idx,
                                   uint32_t ic, SceGxmPrimitiveType gp,
                                   uint32_t col0, float cz0,
                                   int clear_flags, float bg_depth, uint8_t bg_stencil)
{
    uint32_t cmode           = ge->regs[GE_CMD_CMODE];
    int      clr_col         = (cmode >> 8) & 1U;
    int      clr_stencil     = (cmode >> 9) & 1U;
    int      clr_depth       = (cmode >> 10) & 1U;
    int      skip_depth_load = (clear_flags & 1) != 0;
    int      is_full         = (clear_flags & 2) != 0;
    float    cz_key          = (float)(uint32_t)(cz0 + 0.5f);

    uint32_t fbp   = (ge->regs[GE_CMD_FBP] & 0x00FFFFFFU) | ((ge->regs[GE_CMD_FBW] & 0x00FF0000U) << 8);
    uint32_t fbw   = ge->regs[GE_CMD_FBW] & 0xFFFFU;
    uint32_t zbp   = (ge->regs[GE_CMD_ZBP] & 0x00FFFFFFU) | ((ge->regs[GE_CMD_ZBW] & 0x00FF0000U) << 8);
    uint32_t zbw   = ge->regs[GE_CMD_ZBW] & 0xFFFFU;
    uint32_t psm   = ge->regs[GE_CMD_FPF] & 0x3U;
    uint32_t reg_w = (ge->regs[GE_CMD_REGION2] & 0x3FFU) + 1U;
    uint32_t reg_h = ((ge->regs[GE_CMD_REGION2] >> 10) & 0x3FFU) + 1U;
    geVfbNoteTarget(c, fbp, reg_w, reg_h, ge_f24(ge->regs[GE_CMD_YSCALE]));
    if (!geVfbIsMainOff(c, fbp)) {
        uint32_t sc_w = (ge->regs[GE_CMD_SCISSOR2] & 0x3FFU) + 1U;
        uint32_t sc_h = ((ge->regs[GE_CMD_SCISSOR2] >> 10) & 0x3FFU) + 1U;
        if (sc_w >= 16U && sc_w < reg_w) reg_w = sc_w;
        if (sc_h >= 16U && sc_h < reg_h) reg_h = sc_h;
    }

    /*
     * Skip redundant fullscreen depth-only clears (no zwrite draws occurred since
     * this depth buffer was last cleared to the exact same Z value): eliminates
     * needless SGX543 scene splits & ~8 MiB/split CDRAM load+store traffic!
     */
    if (clr_depth && !clr_col && !clr_stencil && is_full) {
        uint32_t    z_off = zbp & PSP_VRAM_MASK;
        GeDepthBuf *cur_d = (c->cur_depth && c->cur_depth->zbp_off == z_off) ? c->cur_depth : NULL;
        if (!cur_d) {
            for (uint32_t i = 0; i < GE_MAX_DEPTH_BUFS; ++i) {
                if (c->depths[i].in_use && c->depths[i].zbp_off == z_off) {
                    cur_d = &c->depths[i];
                    break;
                }
            }
        }
        if (cur_d && cur_d->z_clean_valid && cur_d->z_clean_val == cz_key) {
            c->frame_clears_skipped++;
            return;
        }
    }

    uint32_t fbp_off = fbp & PSP_VRAM_MASK;
    uint32_t z_off   = zbp & PSP_VRAM_MASK;

    /* Coalesce consecutive CMODE clear strips (e.g. GoW 9x64px clear strips) into 1 scene! */
    int need_depth       = (clr_depth || clr_stencil) ? 1 : 0;
    int same_clear_scene = (c->in_scene && c->scene_clear_only &&
                            c->cur_vfb != NULL && c->cur_vfb->vram_off == fbp_off &&
                            (!need_depth || (c->cur_depth != NULL && c->cur_depth->zbp_off == z_off)));
    if (c->in_scene && c->scene_draw_count > 0U && !same_clear_scene)
        geVfbEndSceneSubmit(c);

    float strip_x0 = 9999.0f, strip_y0 = 9999.0f, strip_x1 = -1.0f, strip_y1 = -1.0f;
    if (cv != NULL && idx != NULL && ic > 0U) {
        uint32_t lim = (ic < 64U) ? ic : 64U;
        for (uint32_t i = 0; i < lim; ++i) {
            const GeClearVertex *q = &cv[idx[i]];
            if (q->pos[0] < strip_x0) strip_x0 = q->pos[0];
            if (q->pos[1] < strip_y0) strip_y0 = q->pos[1];
            if (q->pos[0] > strip_x1) strip_x1 = q->pos[0];
            if (q->pos[1] > strip_y1) strip_y1 = q->pos[1];
        }
    }

    /* Fullscreen color clear (or strip #0 of a known multi-strip clear) skips zero-copy restore! */
    if (clr_col) {
        if (is_full) {
            GeVfb *dst_v = geVfbFindByOff(c, fbp_off);
            if (dst_v) {
                dst_v->needs_restore_slot = -1;
                dst_v->full_clear_count++;
            }
        } else if (!c->in_scene && strip_x0 <= 0.0f && strip_y0 <= 0.0f &&
                   strip_x1 >= 32.0f && strip_y1 >= 16.0f) {
            GeVfb *dst_v = geVfbFindByOff(c, fbp_off);
            if (dst_v && dst_v->full_clear_count >= 2U)
                dst_v->needs_restore_slot = -1;
        }
    }

    if (!c->in_scene && skip_depth_load) {
        c->clear_bg_depth   = bg_depth;
        c->clear_bg_stencil = bg_stencil;
        c->skip_depth_load  = 1;
    }

    c->self.active = 0;
    GeVfb *vfb = geVfbBindForDraw(c, fbp, fbw, psm, zbp, zbw, reg_w, reg_h, need_depth);
    c->skip_depth_load = 0;
    if (!vfb)
        return;

    if (c->scene_draw_count == 0U) {
        c->scene_clear_only       = 1;
        c->scene_clr_cov_x        = 0.0f;
        c->scene_clr_cov_y        = 0.0f;
        c->scene_clr_area         = 0.0f;
        c->scene_clr_full_counted = is_full ? 1 : 0;
    }
    if (clr_col && !c->scene_clr_full_counted && strip_x1 > strip_x0 && strip_y1 > strip_y0) {
        if (strip_y0 <= 0.0f && strip_y1 >= (float)vfb->psp_h && strip_x0 <= c->scene_clr_cov_x) {
            if (strip_x1 > c->scene_clr_cov_x)
                c->scene_clr_cov_x = strip_x1;
        }
        if (strip_x0 <= 0.0f && strip_x1 >= (float)vfb->psp_w && strip_y0 <= c->scene_clr_cov_y) {
            if (strip_y1 > c->scene_clr_cov_y)
                c->scene_clr_cov_y = strip_y1;
        }
        c->scene_clr_area += (strip_x1 - strip_x0) * (strip_y1 - strip_y0);
        float full_area = (float)vfb->psp_w * (float)vfb->psp_h * 0.99f;
        if (c->scene_clr_cov_x >= (float)vfb->psp_w ||
            c->scene_clr_cov_y >= (float)vfb->psp_h ||
            c->scene_clr_area  >= full_area) {
            vfb->needs_restore_slot   = -1;
            vfb->full_clear_count++;
            c->scene_clr_full_counted = 1;
        }
    }

    uint32_t r1  = ge->regs[GE_CMD_REGION1];
    uint32_t r2  = ge->regs[GE_CMD_REGION2];
    uint32_t s1  = ge->regs[GE_CMD_SCISSOR1];
    uint32_t s2  = ge->regs[GE_CMD_SCISSOR2];
    uint32_t rx0 = r1 & 0x3FFU, ry0 = (r1 >> 10) & 0x3FFU;
    uint32_t rx1 = r2 & 0x3FFU, ry1 = (r2 >> 10) & 0x3FFU;
    uint32_t sx0 = s1 & 0x3FFU, sy0 = (s1 >> 10) & 0x3FFU;
    uint32_t sx1 = s2 & 0x3FFU, sy1 = (s2 >> 10) & 0x3FFU;

    uint32_t px0 = (rx0 > sx0) ? rx0 : sx0;
    uint32_t py0 = (ry0 > sy0) ? ry0 : sy0;
    uint32_t px1 = (rx1 < sx1) ? rx1 : sx1;
    uint32_t py1 = (ry1 < sy1) ? ry1 : sy1;

    uint32_t x0 = px0 * vfb->scale;
    uint32_t y0 = py0 * vfb->scale;
    uint32_t x1 = (px1 + 1U) * vfb->scale - 1U;
    uint32_t y1 = (py1 + 1U) * vfb->scale - 1U;
    if (x1 >= vfb->gxm_w) x1 = vfb->gxm_w - 1U;
    if (y1 >= vfb->gxm_h) y1 = vfb->gxm_h - 1U;

    sceGxmSetViewport(c->gxm,
                      (float)vfb->gxm_w * 0.5f,  (float)vfb->gxm_w * 0.5f,
                      (float)vfb->gxm_h * 0.5f, -(float)vfb->gxm_h * 0.5f,
                      0.5f, 1.0f);
    if (x0 == 0 && y0 == 0 && x1 >= vfb->gxm_w - 1U && y1 >= vfb->gxm_h - 1U)
        sceGxmSetRegionClip(c->gxm, SCE_GXM_REGION_CLIP_NONE, 0, 0, vfb->gxm_w - 1U, vfb->gxm_h - 1U);
    else
        sceGxmSetRegionClip(c->gxm, SCE_GXM_REGION_CLIP_OUTSIDE, x0, y0, x1, y1);

    sceGxmSetCullMode(c->gxm, SCE_GXM_CULL_NONE);
    sceGxmSetFrontPolygonMode(c->gxm, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(c->gxm, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetFrontDepthFunc(c->gxm, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(c->gxm, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(c->gxm, clr_depth ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(c->gxm, clr_depth ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);

    uint32_t fpf  = ge->regs[GE_CMD_FPF] & 3U;
    uint8_t  sref = (fpf == GE_PSM_5650) ? 0U
                  : (fpf == GE_PSM_5551) ? ((col0 & 0x80000000U) ? 1U : 0U)
                  : (fpf == GE_PSM_4444) ? (uint8_t)((col0 >> 28) & 0x0FU)
                                         : (uint8_t)(col0 >> 24);
    int do_clr_st = (clr_stencil && fpf != GE_PSM_5650);
    sceGxmSetFrontStencilRef(c->gxm, sref);
    sceGxmSetBackStencilRef(c->gxm, sref);
    sceGxmSetFrontStencilFunc(c->gxm, SCE_GXM_STENCIL_FUNC_ALWAYS,
                              SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                              do_clr_st ? SCE_GXM_STENCIL_OP_REPLACE : SCE_GXM_STENCIL_OP_KEEP,
                              0xFF, do_clr_st ? 0xFF : 0x00);
    sceGxmSetBackStencilFunc(c->gxm, SCE_GXM_STENCIL_FUNC_ALWAYS,
                             SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                             do_clr_st ? SCE_GXM_STENCIL_OP_REPLACE : SCE_GXM_STENCIL_OP_KEEP,
                             0xFF, do_clr_st ? 0xFF : 0x00);

    /* PSP CMODE: clr_col clears RGB, clr_stencil clears FB Alpha + Stencil */
    SceGxmFragmentProgram *fp = (clr_col && clr_stencil) ? c->sh.clear_rgba_fp
                              : (clr_col)                ? c->sh.clear_rgb_fp
                              : (clr_stencil)            ? c->sh.clear_a_fp
                                                         : c->sh.clear_nocol_fp;

    sceGxmSetVertexProgram(c->gxm, c->sh.clear_vp);
    sceGxmSetFragmentProgram(c->gxm, fp);

    void *vbuf = NULL;
    if (sceGxmReserveVertexDefaultUniformBuffer(c->gxm, &vbuf) == 0 && vbuf) {
        float scr[4] = { 2.0f / (float)vfb->psp_w, 2.0f / (float)vfb->psp_h, 0.0f, 0.0f };
        sceGxmSetUniformDataF(vbuf, c->sh.c_screen, 0, 4, scr);
    }

    sceGxmSetVertexStream(c->gxm, 0, cv);
    sceGxmDraw(c->gxm, gp, SCE_GXM_INDEX_FORMAT_U16, idx, ic);
    c->scene_draw_count++;
    c->gxm_state_valid = 0;

    if (clr_depth && c->cur_depth) {
        if (is_full && ((vfb->psp_w == 480U && vfb->psp_h == 272U) || geVfbIsLargeOff(c, fbp))) {
            c->cur_depth->z_clean_valid = 1;
            sceClibMemset(c->cur_depth->tie_rank, 0, sizeof(c->cur_depth->tie_rank));
            c->cur_depth->z_clean_val   = cz_key;
        } else {
            c->cur_depth->z_clean_valid = 0;
        }
    }

    if (c->telem && c->telem->capturing_f2 && c->telem->clear_cnt < GE_TELEM_MAX_CLEARS) {
        GeTelemClear *cl = &c->telem->clears[c->telem->clear_cnt++];
        cl->cmode   = cmode & 0xFFFU;
        cl->col     = col0;
        cl->fbp     = ge->regs[GE_CMD_FBP] & 0x00FFFFFFU;
        cl->zbp     = ge->regs[GE_CMD_ZBP] & 0x00FFFFFFU;
        cl->z       = (uint16_t)(65535.0f - cz0 + 0.5f);
        cl->clip[0] = (uint16_t)x0;
        cl->clip[1] = (uint16_t)y0;
        cl->clip[2] = (uint16_t)x1;
        cl->clip[3] = (uint16_t)y1;
    }
}

/* ---- Fragment Uniform Helpers & Compact Telemetry Recording ---- */

static void compute_discard_fast_range(uint32_t at_func, uint32_t at_ref,
                                       float *lo_out, float *hi_out, float *inv_out)
{
    float ref_lo = ((float)at_ref - 0.5f) * (1.0f / 255.0f);
    float ref_hi = ((float)at_ref + 0.5f) * (1.0f / 255.0f);
    *inv_out = 0.0f;
    switch (at_func & 7U) {
    case 2U: *lo_out = ref_lo; *hi_out = ref_hi; break;
    case 3U: *lo_out = ref_lo; *hi_out = ref_hi; *inv_out = 1.0f; break;
    case 4U: *lo_out = -1.0f;  *hi_out = ref_lo; break;
    case 5U: *lo_out = -1.0f;  *hi_out = ref_hi; break;
    case 6U: *lo_out = ref_hi; *hi_out =  2.0f;  break;
    case 7U: *lo_out = ref_lo; *hi_out =  2.0f;  break;
    default: *lo_out = -1.0f;  *hi_out =  2.0f;  break;
    }
}

/* Direct write-combining uniform buffer writers */
static inline void ge_uni_f1(void * restrict buf, const GeUniSlot *u, float val)
{
    if (__builtin_expect(u->direct, 1)) {
        ((float *)buf)[u->word_off] = val;
    } else if (u->param) {
        sceGxmSetUniformDataF(buf, u->param, 0, 1, &val);
    }
}

static inline void ge_uni_f4(void * restrict buf, const GeUniSlot *u, const float src[4])
{
    if (__builtin_expect(u->direct, 1)) {
        if (!u->is_f16) {
            vst1q_f32((float *)buf + u->word_off, vld1q_f32(src));
        } else {
            uint16x4_t h4 = vreinterpret_u16_f16(vcvt_f16_f32(vld1q_f32(src)));
            vst1_u16((uint16_t *)((uint32_t *)buf + u->word_off), h4);
        }
    } else if (u->param) {
        sceGxmSetUniformDataF(buf, u->param, 0, 4, src);
    }
}

static inline void ge_uni_f16(void * restrict buf, const GeUniSlot *u, const float src[16])
{
    if (__builtin_expect(u->direct, 1)) {
        if (!u->is_f16) {
            float *dst = (float *)buf + u->word_off;
            vst1q_f32(dst +  0, vld1q_f32(src +  0));
            vst1q_f32(dst +  4, vld1q_f32(src +  4));
            vst1q_f32(dst +  8, vld1q_f32(src +  8));
            vst1q_f32(dst + 12, vld1q_f32(src + 12));
        } else {
            uint16_t *dst = (uint16_t *)((uint32_t *)buf + u->word_off);
            vst1_u16(dst +  0, vreinterpret_u16_f16(vcvt_f16_f32(vld1q_f32(src +  0))));
            vst1_u16(dst +  4, vreinterpret_u16_f16(vcvt_f16_f32(vld1q_f32(src +  4))));
            vst1_u16(dst +  8, vreinterpret_u16_f16(vcvt_f16_f32(vld1q_f32(src +  8))));
            vst1_u16(dst + 12, vreinterpret_u16_f16(vcvt_f16_f32(vld1q_f32(src + 12))));
        }
    } else if (u->param) {
        sceGxmSetUniformDataF(buf, u->param, 0, 16, src);
    }
}

static inline void ge_uni_h16_cached(void * restrict buf, const GeUniSlot *u,
                                     const uint16_t h16[16], const float f16[16])
{
    if (__builtin_expect(u->direct && u->is_f16, 1)) {
        uint16_t *dst = (uint16_t *)((uint32_t *)buf + u->word_off);
        vst1q_u16(dst + 0, vld1q_u16(h16 + 0));
        vst1q_u16(dst + 8, vld1q_u16(h16 + 8));
    } else {
        ge_uni_f16(buf, u, f16);
    }
}

/* Spot light i for ge_v_3d_lit.cg: unit view-space direction, cutoff and exponent */
static void ge_pack_spot(const GeState *ge, int i, float dir[4], float *exponent)
{
    float wd[3] = {
        ge_f24(ge->regs[GE_CMD_LXD0 + i * 3 + 0]),
        ge_f24(ge->regs[GE_CMD_LXD0 + i * 3 + 1]),
        ge_f24(ge->regs[GE_CMD_LXD0 + i * 3 + 2])
    };
    mtx43_transform_vec(ge->view, wd, dir);

    float len2 = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2];
    if (len2 > 1e-12f) {
        float inv = 1.0f / __builtin_sqrtf(len2);
        dir[0] *= inv;
        dir[1] *= inv;
        dir[2] *= inv;
    } else {
        dir[0] = 0.0f;
        dir[1] = 0.0f;
        dir[2] = -1.0f;
    }
    dir[3] = ge_f24(ge->regs[GE_CMD_SPOTCUT0 + i]);

    float e   = ge_f24(ge->regs[GE_CMD_SPOTEXP0 + i]);
    *exponent = (e > 0.0f) ? ((e < 1024.0f) ? e : 1024.0f) : 0.0f;
}

/* An 8-bit mask as its lowest bit and twice its highest bit (see shaders/ge_tests.cgh) */
static void ge_pack_mask(uint32_t mask, float *step, float *top)
{
    mask &= 0xFFU;
    *step = mask ? (float)(mask & (0U - mask)) : 256.0f;
    *top  = mask ? (float)(1U << (32U - (uint32_t)__builtin_clz(mask))) : 256.0f;
}

/* Colour test reference (already masked) and mask for each channel */
static void ge_pack_ctest(uint32_t cref, uint32_t cmsk, float ref[4], float step[4], float top[4])
{
    for (uint32_t i = 0; i < 3U; ++i) {
        ref[i] = (float)((cref & cmsk) >> (i * 8U) & 0xFFU);
        ge_pack_mask(cmsk >> (i * 8U), &step[i], &top[i]);
    }
    ref[3]  = 0.0f;
    step[3] = 1.0f;
    top[3]  = 256.0f;
}

/* Alpha test as a range of the masked 0..255 alpha: { lo, hi, invert, 0 } */
static void ge_pack_atest(uint32_t at_func, uint32_t at_ref, uint32_t at_msk,
                          float at[4], float mask[4])
{
    float rv = (float)(at_ref & at_msk);

    ge_pack_mask(at_msk, &mask[0], &mask[1]);
    mask[2] = 0.0f;
    mask[3] = 0.0f;

    at[0] = 0.0f;
    at[1] = 256.0f;
    at[2] = 0.0f;
    at[3] = 0.0f;
    switch (at_func & 7U) {
    case 0U: at[0] = 257.0f;                              break;
    case 2U: at[0] = rv;        at[1] = rv;               break;
    case 3U: at[0] = rv;        at[1] = rv; at[2] = 1.0f; break;
    case 4U: at[1] = rv - 1.0f;                           break;
    case 5U: at[1] = rv;                                  break;
    case 6U: at[0] = rv + 1.0f;                           break;
    case 7U: at[0] = rv;                                  break;
    default:                                              break;
    }
}

/* Upload the (at most four) uniforms a ge_f_var program declares; many declare none */
static void upload_variant_uniforms(GxmGeCtx *c, const GeState *ge, uint32_t var_key,
                                    uint32_t at_func, uint32_t at_ref, uint32_t at_msk,
                                    float alpha_scale)
{
    const GeFragVariant *v    = geShaderMgrFindVariant(c, var_key);
    uint32_t             kind = GE_FVAR_KIND(var_key);
    int                  fix  = (kind == GE_FVK_FIX || kind == GE_FVK_TINT);
    int                  look = (kind == GE_FVK_DEPTH || kind == GE_FVK_INDEX ||
                                 kind == GE_FVK_INDEX16 || kind == GE_FVK_EDGES);

    GeFragUniKey fkey;
    sceClibMemset(&fkey, 0, sizeof(fkey));
    fkey.fp_kind = 0x100U;
    fkey.flags_a = var_key;
    if (kind != GE_FVK_PLAIN)
        fkey.at_packed = (at_func & 7U) | ((at_ref & 0xFFU) << 8) | ((at_msk & 0xFFU) << 16);
    if (((var_key >> 7) & 3U) != 0U)
        fkey.fc_reg = ge->regs[GE_CMD_FC];
    if (look)
        fkey.tec_reg = ge->regs[GE_CMD_CLUT];
    if (kind == GE_FVK_INDEX16) {
        const uint32_t *area = c->bound_tex_area;
        fkey.tec_reg |= c->bound_tex_is_4444 ? 0x80000000U : 0U;
        fkey.cref_reg = area[0] | (area[1] << 11) | ((area[2] >> 5) << 22) | ((area[3] >> 5) << 27);
    }
    if (fix) {
        fkey.tec_reg  = ge->regs[GE_CMD_SFIX];
        fkey.cref_reg = ge->regs[GE_CMD_DFIX];
    }
    if (kind == GE_FVK_ABSDIFF)
        fkey.cref_reg = ge->regs[GE_CMD_PMSK1];
    if (kind == GE_FVK_CTEST)
        fkey.cref_reg = ge->regs[GE_CMD_CREF];
    __builtin_memcpy(&fkey.alpha_scale, &alpha_scale, 4U);

    if (c->st_funi_valid && __builtin_memcmp(&fkey, &c->st_funi_key, sizeof(fkey)) == 0)
        return;

    c->st_funi_key   = fkey;
    c->st_funi_valid = 1;
    if (!v->has_uniforms)
        return;

    void *fbuf = NULL;
    if (sceGxmReserveFragmentDefaultUniformBuffer(c->gxm, &fbuf) != 0 || !fbuf) {
        c->st_funi_valid = 0;
        c->frame_fbuf_fails++;
        return;
    }

    float fc[4], fa[4], fb[4];
    ge_rgb24_to_f3(ge->regs[GE_CMD_FC], fc);
    fc[3] = 1.0f;
    ge_uni_f4(fbuf, &v->fog_color, fc);

    /* Negative scales replace alpha by a constant (gray FIXA / FIXB on SRC_ALPHA) */
    float asc[4] = { alpha_scale, 0.0f, 0.0f, 0.0f };
    if (alpha_scale < 0.0f) {
        asc[0] = 0.0f;
        asc[1] = -alpha_scale;
    }
    ge_uni_f4(fbuf, &v->alpha_scale, asc);

    if (fix) {
        ge_rgb24_to_f3(ge->regs[GE_CMD_SFIX], fa);
        ge_rgb24_to_f3(ge->regs[GE_CMD_DFIX], fb);
        fa[3] = 1.0f;
        fb[3] = fb[0];
        ge_uni_f4(fbuf, &v->fix_a, fa);
        ge_uni_f4(fbuf, &v->fix_b, fb);

        /* Masked 0..255 pass range [lo, hi], inverted for NOTEQUAL */
        float at[4], am[4];
        ge_pack_atest(at_func, at_ref, at_msk, at, am);
        ge_uni_f4(fbuf, &v->alpha_test, at);
        ge_uni_f4(fbuf, &v->alpha_mask, am);
    } else if (look) {
        /* See ge_lookup16_uniforms() */
        uint32_t clut  = ge->regs[GE_CMD_CLUT];
        float    bit   = 1.0f / (256.0f * (float)(1U << ((clut >> 2) & 0x1FU)));
        float    lk[4] = { 0.0f, 0.0f, 0.0f, 0.5f * bit };

        if (kind == GE_FVK_DEPTH) {
            lk[0] = bit;
        } else if (kind == GE_FVK_INDEX16) {
            /* Last texel to read of the target the texture is a part of */
            const uint32_t *area    = c->bound_tex_area;
            float           part[4] = {
                ((float)area[0] - 0.5f) / (float)area[2],
                ((float)area[1] - 0.5f) / (float)area[3],
                0.0f,
                0.0f
            };
            float steps[4];
            ge_lookup16_uniforms(clut, c->bound_tex_is_4444, steps, lk);
            ge_uni_f4(fbuf, &v->alpha_test, steps);
            ge_uni_f4(fbuf, &v->fix_b, part);
        } else {
            /* Shift 0, 8, 16 or 24: red, green, blue or alpha */
            float channel[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            channel[(clut >> 5) & 3U] = 255.0f / 256.0f;
            lk[3] = 0.5f / 256.0f;
            ge_uni_f4(fbuf, &v->fix_b, channel);
        }
        ge_uni_f4(fbuf, &v->fix_a, lk);
    } else if (kind == GE_FVK_ABSDIFF || kind == GE_FVK_CTEST) {
        /* Protected channels (0 or 1), or the reference colour */
        ge_rgb24_to_f3(ge->regs[(kind == GE_FVK_CTEST) ? GE_CMD_CREF : GE_CMD_PMSK1], fa);
        fa[3] = 0.0f;
        ge_uni_f4(fbuf, &v->fix_a, fa);
    } else if (kind != GE_FVK_PLAIN) {
        float lo, hi, inv;
        compute_discard_fast_range(at_func, at_ref, &lo, &hi, &inv);
        float at[4] = { lo, 0.0f, 0.0f, 0.0f };
        ge_uni_f4(fbuf, &v->alpha_test, at);
    }
}

static void upload_frag_uniforms(GxmGeCtx *c, const GeState *ge, enum GeFragProg fp_kind,
                                 uint32_t var_key,
                                 int tex_en, uint32_t tfunc, uint32_t tf_mode,
                                 uint32_t tmap, int fge, int sep_spec,
                                 int ate_active, uint32_t at_func, uint32_t at_ref, uint32_t at_msk,
                                 int cte_active, uint32_t ct_func, int abe_en,
                                 float alpha_scale)
{
    if (var_key != GE_FVAR_NONE) {
        upload_variant_uniforms(c, ge, var_key, at_func, at_ref, at_msk, alpha_scale);
        return;
    }

    const GeFragUniforms *fu   = &c->sh.fu[fp_kind];
    void                 *fbuf = NULL;

    /*
     * Deduplicate fragment default uniform buffer reservations: skipping Reserve when
     * the bound program and all uniform inputs are identical saves CPU time and ring space.
     */
    GeFragUniKey fkey;
    int          cacheable = (fp_kind != GE_FP_NATIVE);
    if (cacheable) {
        uint32_t asc_bits;
        __builtin_memcpy(&asc_bits, &alpha_scale, 4U);
        uint32_t cd2x = (tex_en && ((tfunc >> 16) & 1U)) ? 1U : 0U;
        uint32_t tcc  = (tfunc >> 8) & 1U;

        fkey.fp_kind     = (uint32_t)fp_kind;
        fkey.flags_a     = ((uint32_t)(tex_en != 0)      <<  0)
                         | ((tf_mode & 7U)               <<  1)
                         | ((tmap & 3U)                  <<  4)
                         | ((uint32_t)(fge != 0)         <<  6)
                         | ((uint32_t)(sep_spec != 0)    <<  7)
                         | ((uint32_t)(ate_active != 0)  <<  8)
                         | ((uint32_t)(cte_active != 0)  <<  9)
                         | (cd2x                         << 10)
                         | (tcc                          << 11);
        fkey.at_packed   = (fp_kind == GE_FP_DISCARD_FAST)
                         ? ((at_func & 7U) | ((at_ref & 0xFFU) << 8))
                         : (fp_kind >= GE_FP_BLEND_AT)
                         ? ((at_func & 7U) | ((at_ref & 0xFFU) << 8) | ((at_msk & 0xFFU) << 16))
                         : 0U;
        fkey.ct_func     = (fp_kind >= GE_FP_BLEND_AT) ? (ct_func & 3U) : 0U;
        fkey.alpha_scale = asc_bits;
        __builtin_memcpy(fkey.uv_max, c->uv_max, sizeof(fkey.uv_max));
        fkey.fc_reg      = (fge || fp_kind == GE_FP_TEX_FAST || fp_kind == GE_FP_TEX_GEN ||
                            fp_kind == GE_FP_DISCARD_FAST || fp_kind == GE_FP_DISCARD)
                         ? ge->regs[GE_CMD_FC] : 0U;
        fkey.tec_reg     = (fp_kind == GE_FP_TEX_GEN || fp_kind == GE_FP_BLEND_AT ||
                            fp_kind == GE_FP_DISCARD)
                         ? ge->regs[GE_CMD_TEC] : 0U;
        fkey.cref_reg    = ((fp_kind == GE_FP_BLEND_AT && cte_active) || fp_kind == GE_FP_DISCARD)
                         ? ge->regs[GE_CMD_CREF] : 0U;
        fkey.cmsk_reg    = ((fp_kind == GE_FP_BLEND_AT && cte_active) || fp_kind == GE_FP_DISCARD)
                         ? ge->regs[GE_CMD_CMSK] : 0U;

        if (__builtin_expect(c->telem != NULL && c->telem->capturing_f2, 0))
            c->telem->f2_funi_total++;
        if (c->st_funi_valid &&
            __builtin_memcmp(&fkey, &c->st_funi_key, sizeof(fkey)) == 0) {
            if (__builtin_expect(c->telem != NULL && c->telem->capturing_f2, 0))
                c->telem->f2_funi_hits++;
            return;
        }
    } else if (__builtin_expect(c->telem != NULL && c->telem->capturing_f2, 0)) {
        c->telem->f2_funi_total++;
    }

    if (sceGxmReserveFragmentDefaultUniformBuffer(c->gxm, &fbuf) != 0 || !fbuf) {
        c->st_funi_valid = 0;
        c->frame_fbuf_fails++;
        return;
    }
    if (cacheable) {
        c->st_funi_key   = fkey;
        c->st_funi_valid = 1;
    } else {
        c->st_funi_valid = 0;
    }

    ge_uni_f4(fbuf, &fu->uv_max, c->uv_max); /* a no-op for programs without it */

    float cd_scale = (tex_en && ((tfunc >> 16) & 1U)) ? 2.0f : 1.0f;
    float tcc_f    = (float)((tfunc >> 8) & 1U);
    float fc[4];
    ge_rgb24_to_f3(ge->regs[GE_CMD_FC], fc);
    fc[3] = (float)sep_spec;

    if (fp_kind == GE_FP_UNTEX) {
        float modes[4] = { cd_scale, (float)fge, (float)sep_spec, alpha_scale };
        ge_uni_f4(fbuf, &fu->modes, modes);
        if (fge)
            ge_uni_f4(fbuf, &fu->fog_color, fc);
    } else if (fp_kind == GE_FP_TEX_FAST) {
        float modes[4] = { (tf_mode == 3U) ? 1.0f : 0.0f, tcc_f, cd_scale, (float)fge };
        ge_uni_f4(fbuf, &fu->modes, modes);
        ge_uni_f4(fbuf, &fu->fog_color, fc);
        ge_uni_f1(fbuf, &fu->alpha_scale, alpha_scale);
    } else if (fp_kind == GE_FP_TEX_GEN) {
        float tex_env[4];
        ge_rgb24_to_f3(ge->regs[GE_CMD_TEC], tex_env);
        tex_env[3] = cd_scale;
        float modes[4] = { (float)tf_mode, tcc_f, (float)fge, (float)sep_spec };
        fc[3] = alpha_scale;
        ge_uni_f4(fbuf, &fu->tex_env, tex_env);
        ge_uni_f4(fbuf, &fu->modes, modes);
        ge_uni_f4(fbuf, &fu->fog_color, fc);
    } else if (fp_kind == GE_FP_DISCARD_FAST) {
        /* When TME=0, bound_tex is dummy_tex (1,1,1,1): MODULATE+TCC=1 is identity! */
        float modes[4] = {
            (tex_en && tf_mode == 3U) ? 1.0f : 0.0f,
            tex_en ? tcc_f : 1.0f,
            cd_scale,
            (float)fge
        };
        float lo, hi, inv;
        compute_discard_fast_range(at_func, at_ref, &lo, &hi, &inv);
        float at4[4] = { lo, hi, inv, alpha_scale };
        ge_uni_f4(fbuf, &fu->modes, modes);
        ge_uni_f4(fbuf, &fu->fog_color, fc);
        ge_uni_f4(fbuf, &fu->alpha_test, at4);
    } else if (fp_kind == GE_FP_BLEND_AT) {
        float tex_env[4];
        ge_rgb24_to_f3(ge->regs[GE_CMD_TEC], tex_env);
        tex_env[3] = cd_scale;
        float modes[4] = {
            tex_en ? (float)tf_mode : 0.0f,
            tex_en ? tcc_f : 1.0f,
            (float)fge,
            (float)sep_spec
        };
        float alpha_test[4], alpha_mask[4];
        ge_pack_atest(ate_active ? at_func : 1U, at_ref, at_msk, alpha_test, alpha_mask);
        float color_test[4] = { (float)ct_func, (float)cte_active, alpha_scale, 0.0f };
        float cr[4], cs[4], ct[4];
        ge_pack_ctest(ge->regs[GE_CMD_CREF], ge->regs[GE_CMD_CMSK], cr, cs, ct);

        ge_uni_f4(fbuf, &fu->tex_env, tex_env);
        ge_uni_f4(fbuf, &fu->modes, modes);
        ge_uni_f4(fbuf, &fu->alpha_test, alpha_test);
        ge_uni_f4(fbuf, &fu->alpha_mask, alpha_mask);
        ge_uni_f4(fbuf, &fu->color_test, color_test);
        if (cte_active) {
            ge_uni_f4(fbuf, &fu->color_ref, cr);
            ge_uni_f4(fbuf, &fu->color_step, cs);
            ge_uni_f4(fbuf, &fu->color_top, ct);
        }
        if (fge)
            ge_uni_f4(fbuf, &fu->fog_color, fc);
    } else {
        /* GE_FP_DISCARD or GE_FP_NATIVE */
        float tex_env[4];
        ge_rgb24_to_f3(ge->regs[GE_CMD_TEC], tex_env);
        tex_env[3] = cd_scale;
        float modes[4];
        if (fp_kind == GE_FP_NATIVE) {
            modes[0] = tex_en ? (float)tf_mode : 0.0f;
            modes[1] = tex_en ? tcc_f : 1.0f;
            modes[2] = (tmap == 1U) ? 1.0f : 0.0f;
            modes[3] = 0.0f;
        } else {
            modes[0] = (float)tex_en;
            modes[1] = (float)tf_mode;
            modes[2] = tcc_f;
            modes[3] = (tmap == 1U) ? 1.0f : 0.0f;
        }
        float alpha_test[4], alpha_mask[4];
        ge_pack_atest(ate_active ? at_func : 1U, at_ref, at_msk, alpha_test, alpha_mask);
        float color_test[4] = { (float)ct_func, (float)cte_active, (float)fge, (float)sep_spec };
        float cr[4], cs[4], ct[4];
        ge_pack_ctest(ge->regs[GE_CMD_CREF], ge->regs[GE_CMD_CMSK], cr, cs, ct);
        cr[3] = alpha_scale;

        ge_uni_f4(fbuf, &fu->tex_env, tex_env);
        ge_uni_f4(fbuf, &fu->modes, modes);
        ge_uni_f4(fbuf, &fu->alpha_test, alpha_test);
        ge_uni_f4(fbuf, &fu->alpha_mask, alpha_mask);
        ge_uni_f4(fbuf, &fu->color_test, color_test);
        ge_uni_f4(fbuf, &fu->color_ref, cr);
        ge_uni_f4(fbuf, &fu->color_step, cs);
        ge_uni_f4(fbuf, &fu->color_top, ct);
        ge_uni_f4(fbuf, &fu->fog_color, fc);

        if (fp_kind == GE_FP_NATIVE) {
            uint32_t ab = ge->regs[GE_CMD_ALPHA];
            float bm[4] = {
                (float)abe_en,
                (float)((ab >> 8) & 7U),
                (float)((ab >> 0) & 0xFU),
                (float)((ab >> 4) & 0xFU)
            };
            float fa[4], fb[4];
            ge_rgb24_to_f3(ge->regs[GE_CMD_SFIX], fa); fa[3] = 1.0f;
            ge_rgb24_to_f3(ge->regs[GE_CMD_DFIX], fb); fb[3] = 1.0f;

            uint32_t pm1 = ge->regs[GE_CMD_PMSK1];
            uint32_t pm2 = ge->regs[GE_CMD_PMSK2];
            int pmsk_en  = (pm1 != 0U) || ((pm2 & 0xFFU) != 0U);
            uint32_t lop = ge->regs[GE_CMD_LOP];
            float    lo[4] = {
                (float)((lop >> 0) & 1U),
                (float)((lop >> 1) & 1U),
                (float)((lop >> 2) & 1U),
                (float)((lop >> 3) & 1U)
            };
            float lm[4] = {
                (float)(ge->regs[GE_CMD_LOE] & 1U),
                0.0f,
                (float)pmsk_en,
                1.0f
            };
            float pm[4] = {
                (float)((pm1 >>  0) & 0xFFU),
                (float)((pm1 >>  8) & 0xFFU),
                (float)((pm1 >> 16) & 0xFFU),
                (float)((pm2 >>  0) & 0xFFU)
            };

            ge_uni_f4(fbuf, &fu->blend_mode, bm);
            ge_uni_f4(fbuf, &fu->fix_a, fa);
            ge_uni_f4(fbuf, &fu->fix_b, fb);
            ge_uni_f4(fbuf, &fu->logic_op, lo);
            ge_uni_f4(fbuf, &fu->logic_mask, lm);
            ge_uni_f4(fbuf, &fu->pixel_mask, pm);
        }
    }
}

static inline uint64_t telem_fnv64(uint64_t h, uint32_t v)
{
    h ^= (uint64_t)v;
    h *= 1099511628211ULL;
    return h;
}

static void telem_record_batch(GxmGeCtx *c, const GeState *ge, uint32_t i_count, int through, int is_rects,
                               uint32_t fbp, uint32_t zbp, uint32_t fpf,
                               int tex_en, uint32_t tex_w, uint32_t tex_h,
                               int zte, int zmsk, int ste, int lte,
                               enum GeVertProg vp_kind, enum GeFragProg fp_kind,
                               uint32_t pass_type, int is_2pass, float alpha_scale,
                               const uint32_t clip[5], const GeVertex *gpu_v,
                               const uint16_t *draw_i)
{
    GeTelemCtx *t = c->telem;
    if (!t || !t->capturing_f2)
        return;

    t->fop_counts[c->last_flush_op & 0xFFU]++;

    /* Unique viewport / Z / clip profile */
    uint32_t fbp24 = fbp & 0x00FFFFFFU;
    uint32_t zbp24 = zbp & 0x00FFFFFFU;
    uint16_t mn    = (uint16_t)(ge->regs[GE_CMD_MINZ] & 0xFFFFU);
    uint16_t mx    = (uint16_t)(ge->regs[GE_CMD_MAXZ] & 0xFFFFU);
    float    zs    = ge_f24(ge->regs[GE_CMD_ZSCALE]);
    float    zp    = ge_f24(ge->regs[GE_CMD_ZPOS]);
    float    p10   = ge->proj[10];
    float    p14   = ge->proj[14];

    int vp_hit = 0;
    for (uint32_t i = 0; i < t->vp_cnt; ++i) {
        GeTelemVp *v = &t->vps[i];
        if (v->fbp == fbp24 && v->zbp == zbp24 && v->fpf == (uint8_t)fpf &&
            v->through == (uint8_t)through && v->minz == mn && v->maxz == mx &&
            v->clip[0] == (uint16_t)clip[1] && v->clip[1] == (uint16_t)clip[2] &&
            v->clip[2] == (uint16_t)clip[3] && v->clip[3] == (uint16_t)clip[4] &&
            (through || (v->zs == zs && v->zp == zp))) {
            v->count++;
            vp_hit = 1;
            break;
        }
    }
    if (!vp_hit && t->vp_cnt < GE_TELEM_MAX_VPS) {
        GeTelemVp *v = &t->vps[t->vp_cnt++];
        v->fbp     = fbp24;
        v->zbp     = zbp24;
        v->fpf     = (uint8_t)fpf;
        v->through = (uint8_t)through;
        v->minz    = mn;
        v->maxz    = mx;
        v->clip[0] = (uint16_t)clip[1];
        v->clip[1] = (uint16_t)clip[2];
        v->clip[2] = (uint16_t)clip[3];
        v->clip[3] = (uint16_t)clip[4];
        v->zs      = zs;
        v->zp      = zp;
        v->p10     = p10;
        v->p14     = p14;
        v->count   = 1U;
    }

    /* Deduplicated pipeline signature */
    uint32_t tpsm    = tex_en ? (ge->regs[GE_CMD_TPSM] & 0xFU) : 0U;
    uint32_t tswz    = tex_en ? (ge->regs[GE_CMD_TMODE] & 1U) : 0U;
    uint32_t tf      = tex_en ? (ge->regs[GE_CMD_TFUNC] & 0x1FFFFU) : 0U;
    uint32_t ate_r   = ge->regs[GE_CMD_ATE] & 1U;
    uint32_t at_r    = ate_r ? (ge->regs[GE_CMD_ATEST] & 0x00FFFFFFU) : 0U;
    uint32_t cte_r   = ge->regs[GE_CMD_CTE] & 1U;
    uint32_t abe_r   = ge->regs[GE_CMD_ABE] & 1U;
    uint32_t ab_r    = abe_r ? (ge->regs[GE_CMD_ALPHA] & 0xFFFFU) : 0U;
    uint32_t zf_r    = zte ? (ge->regs[GE_CMD_ZTEST] & 7U) : 0U;
    uint32_t bce_r   = (!through && !is_rects) ? (ge->regs[GE_CMD_BCE] & 1U) : 0U;
    uint32_t ff_r    = bce_r ? (ge->regs[GE_CMD_FFACE] & 1U) : 0U;
    uint32_t st_r    = ste ? (ge->regs[GE_CMD_STEST] & 0x00FFFFFFU) : 0U;
    uint32_t sop_r   = ste ? (ge->regs[GE_CMD_SOP] & 0x00FFFFFFU) : 0U;
    uint32_t pm1     = ge->regs[GE_CMD_PMSK1] & 0x00FFFFFFU;
    uint32_t pm2     = ge->regs[GE_CMD_PMSK2] & 0xFFU;
    uint32_t cl_r    = (tex_en && tpsm >= GE_PSM_T4 && tpsm <= GE_PSM_T32)
                     ? (ge->regs[GE_CMD_CLUT] & 0x00FFFFFFU) : 0U;

    uint64_t h = 14695981039346656037ULL;
    h = telem_fnv64(h, ((uint32_t)through << 0) | ((uint32_t)is_rects << 1) |
                       ((uint32_t)tex_en << 2) | (tpsm << 3) | (tswz << 7) |
                       (ate_r << 8) | (cte_r << 9) | (abe_r << 10) |
                       ((uint32_t)zte << 11) | (zf_r << 12) | ((uint32_t)zmsk << 15) |
                       (bce_r << 16) | (ff_r << 17) | ((uint32_t)ste << 18) |
                       ((uint32_t)lte << 19) | ((uint32_t)vp_kind << 20) |
                       ((uint32_t)fp_kind << 24) | (pass_type << 28) |
                       ((uint32_t)is_2pass << 30));
    h = telem_fnv64(h, fbp24 | (fpf << 24));
    h = telem_fnv64(h, tf);
    h = telem_fnv64(h, at_r);
    h = telem_fnv64(h, ab_r | ((alpha_scale > 1.5f) ? 0x10000U : 0U));
    h = telem_fnv64(h, st_r ^ (sop_r << 1));
    h = telem_fnv64(h, pm1 ^ (pm2 << 24));
    h = telem_fnv64(h, cl_r);

    for (uint32_t i = 0; i < t->state_cnt; ++i) {
        if (t->states[i].hash == h) {
            t->states[i].count++;
            t->states[i].total_ic += i_count;
            return;
        }
    }

    if (t->state_cnt >= GE_TELEM_MAX_STATES) {
        t->state_overflow++;
        return;
    }

    uint32_t tbp = (ge->regs[GE_CMD_TBP0] & 0x00FFFFFFU)
                 | ((ge->regs[GE_CMD_TBW0] & 0x00FF0000U) << 8);
    GeTelemState *st = &t->states[t->state_cnt++];
    st->hash       = h;
    st->count      = 1U;
    st->total_ic   = i_count;
    st->through    = (uint8_t)through;
    st->is_rects   = (uint8_t)is_rects;
    st->tex_en     = (uint8_t)tex_en;
    st->psm        = (uint8_t)tpsm;
    st->swz        = (uint8_t)tswz;
    st->ate        = (uint8_t)ate_r;
    st->cte        = (uint8_t)cte_r;
    st->abe        = (uint8_t)abe_r;
    st->zte        = (uint8_t)zte;
    st->zfunc      = (uint8_t)zf_r;
    st->zmsk       = (uint8_t)zmsk;
    st->bce        = (uint8_t)bce_r;
    st->fface      = (uint8_t)ff_r;
    st->ste        = (uint8_t)ste;
    st->lte        = (uint8_t)lte;
    st->vp_kind    = (uint8_t)vp_kind;
    st->fp_kind    = (uint8_t)fp_kind;
    st->pass_type  = (uint8_t)pass_type;
    st->is_2pass   = (uint8_t)is_2pass;
    st->fpf        = (uint8_t)fpf;
    st->alpha_2x   = (alpha_scale > 1.5f) ? 1U : 0U;
    st->fbp        = fbp24;
    st->tfunc      = tf;
    st->atest      = at_r;
    st->alpha_reg  = ab_r;
    st->stest      = st_r;
    st->sop        = sop_r;
    st->pmsk1      = pm1;
    st->pmsk2      = pm2;
    st->clut_reg   = cl_r;
    /* Only drain vertex workers on a newly seen unique state so F2 stays fully parallel! */
    if (c->sub_exec_targets != NULL)
        geVjobDrainTarget(c, c->sub_exec_targets);
    else
        geVjobDrain(c);
    const GeVertex *v0 = &gpu_v[draw_i[0]];

    st->ex_tbp     = tbp;
    st->ex_tw      = (uint16_t)tex_w;
    st->ex_th      = (uint16_t)tex_h;
    st->ex_vtype   = ge->regs[GE_CMD_VTYPE] & 0x00FFFFFFU;
    st->ex_col     = v0->col;
    st->ex_pos[0]  = v0->pos[0];
    st->ex_pos[1]  = v0->pos[1];
    st->ex_pos[2]  = v0->pos[2];
    st->ex_uv[0]   = v0->uv[0];
    st->ex_uv[1]   = v0->uv[1];
}

/*
 * Bound a 2D batch in PSP pixels for sceGxmBeginScene's valid region.
 * Reads the decoded vertices back from the uncached GPU ring, so vertex workers must
 * have finished this batch first.
 */
static void compute_through_extent(GxmGeCtx *c, const GeVertex *gpu_v,
                                   const uint16_t *draw_i, uint32_t i_count)
{
    if (c->sub_exec_targets != NULL)
        geVjobDrainTarget(c, c->sub_exec_targets);
    else
        geVjobDrain(c);

    uint32_t max_idx = 0U;
    for (uint32_t i = 0; i < i_count; ++i) {
        if (draw_i[i] > max_idx)
            max_idx = draw_i[i];
    }

    float max_x = 0.0f;
    float max_y = 0.0f;
    for (uint32_t i = 0; i <= max_idx; ++i) {
        float x = gpu_v[i].pos[0];
        float y = gpu_v[i].pos[1];
        if (!(x <= 1024.0f) || !(y <= 1024.0f))
            return;     /* huge or NaN: keep the whole surface */
        if (x > max_x) max_x = x;
        if (y > max_y) max_y = y;
    }

    c->bind_ext_x = (uint32_t)max_x + 1U;
    c->bind_ext_y = (uint32_t)max_y + 1U;
}

/*
 * Depth nudge that lets the newest of several coplanar flat draws win its tie.
 *
 * HUDs stack quads at one depth and rely on GEQUAL passing when depths are equal.
 * That always holds for the PSP's 16-bit depth, but SGX543 interpolates in 32-bit
 * float and a large or clipped quad can land a hair behind the one it covers.
 *
 * Each flat draw on an already used PSP depth level therefore moves one 24-bit unit
 * closer than the last. Ranks stay below one PSP depth step (256 units), so draws on
 * different levels keep their order. Slots are shared by levels 1024 apart, which
 * only makes a rank higher than it had to be.
 */
static float flat_tie_bias(GxmGeCtx *c, const GeState *ge, const GeVertex *gpu_v,
                           const uint16_t *draw_i, uint32_t i_count, int through,
                           SceGxmDepthFunc zfunc, int zwrite, float z_scale, float z_offset)
{
    GeDepthBuf  *d = c->cur_depth;
    const float *w = ge->world;
    const float *v = ge->view;
    const float *p = ge->proj;

    int takes_tie = (zfunc == SCE_GXM_DEPTH_FUNC_LESS_EQUAL || zfunc == SCE_GXM_DEPTH_FUNC_ALWAYS);
    if (!d || (!takes_tie && zfunc != SCE_GXM_DEPTH_FUNC_EQUAL))
        return 0.0f;

    /* PSP depth = kx * x + ky * y + kz * z + k0, in 16-bit depth units */
    float kx = 0.0f;
    float ky = 0.0f;
    float kz = 1.0f;
    float k0 = 0.0f;

    if (!through) {
        int skinned = (ge->regs[GE_CMD_VTYPE] & 0x600U) != 0U;
        int ortho   = p[3] == 0.0f && p[7] == 0.0f && p[11] == 0.0f && p[15] != 0.0f &&
                      p[2] == 0.0f && p[6] == 0.0f;
        if (skinned || !ortho)
            return 0.0f;

        float s = 65535.0f * z_scale / p[15];
        float e = s * p[10];
        kx = e * (v[2] * w[0] + v[5] * w[1]  + v[8] * w[2]);
        ky = e * (v[2] * w[3] + v[5] * w[4]  + v[8] * w[5]);
        kz = e * (v[2] * w[6] + v[5] * w[7]  + v[8] * w[8]);
        k0 = e * (v[2] * w[9] + v[5] * w[10] + v[8] * w[11] + v[11])
           + s * p[14] + 65535.0f * z_offset;
    }

    if (c->sub_exec_targets != NULL)
        geVjobDrainTarget(c, c->sub_exec_targets);
    else
        geVjobDrain(c);

    /* Up to 64 evenly spread samples: a missed bump only costs a sub-step nudge */
    uint32_t step = (i_count + 63U) / 64U;
    float    lo   = 0.0f;
    float    hi   = 0.0f;
    for (uint32_t i = 0; i < i_count; i += step) {
        const float *pos = gpu_v[draw_i[i]].pos;
        float        z   = kx * pos[0] + ky * pos[1] + kz * pos[2] + k0;
        if (i == 0U || z < lo) lo = z;
        if (i == 0U || z > hi) hi = z;
        if (!(hi - lo < 0.25f))
            return 0.0f;
    }
    if (!(lo >= 0.0f && hi <= 65535.5f))
        return 0.0f;

    uint8_t *slot = &d->tie_rank[(uint32_t)(lo + 0.5f) % GE_TIE_SLOTS];
    uint32_t rank = *slot;
    if (takes_tie && rank < GE_TIE_MAX_RANK)
        rank++;
    if (zwrite)
        *slot = (uint8_t)rank;
    return (float)rank * (-1.0f / 16777216.0f);
}

/*
 * Does the scissor box end inside a 32x32 GXM tile? Region clipping rounds it outwards to
 * whole tiles then (GTA: Vice City Stories' radar map spilled out of its frame).
 */
static int scissor_needs_planes(const GeState *ge)
{
    uint32_t s1 = ge->regs[GE_CMD_SCISSOR1];
    uint32_t s2 = ge->regs[GE_CMD_SCISSOR2];
    uint32_t r2 = ge->regs[GE_CMD_REGION2];
    uint32_t x1 = (s2 & 0x3FFU) + 1U;
    uint32_t y1 = ((s2 >> 10) & 0x3FFU) + 1U;
    uint32_t rx = (r2 & 0x3FFU) + 1U;
    uint32_t ry = ((r2 >> 10) & 0x3FFU) + 1U;
    uint32_t m  = SCE_GXM_TILE_SIZEX / GE_SCALE_FACTOR - 1U;

    /* A scissor that is no tighter than the region leaves nothing to cut */
    int cut_x = (x1 < rx && x1 < 480U && (x1 & m) != 0U);
    int cut_y = (y1 < ry && y1 < 272U && (y1 & m) != 0U);
    return cut_x || cut_y || ((s1 & 0x3FFU) & m) != 0U || (((s1 >> 10) & 0x3FFU) & m) != 0U;
}

/*
 * A stencil test that always passes and keeps the old value does nothing. Games leave it on
 * during 2D effects, where it would make every small pass load and store the depth surface.
 */
static int stencil_is_neutral(const GeState *ge, int zte)
{
    uint32_t func  = ge->regs[GE_CMD_STEST] & 7U;
    uint32_t zfail = (ge->regs[GE_CMD_SOP] >> 8) & 7U;
    uint32_t zpass = (ge->regs[GE_CMD_SOP] >> 16) & 7U;

    return func == 1U && zpass == 0U && (zfail == 0U || !zte);
}

/* One axis of the scissor for ge_clip.cgh: { s, s * low, s * high } in device coordinates */
static void pack_clip_planes(float lo, float hi, float vp_off, float vp_scale, float out[4])
{
    float inv = (vp_scale != 0.0f) ? 1.0f / vp_scale : 0.0f;
    float s   = (vp_scale < 0.0f) ? -1.0f : 1.0f;

    out[0] = s;
    out[1] = s * (lo - vp_off) * inv;
    out[2] = s * (hi - vp_off) * inv;
    out[3] = 0.0f;
}

/* ---- GPU Draw Submission (called on batch flush or oversized single draw) ---- */

static void submit_gpu_draw(GxmGeCtx *c, GeState *ge, SceGxmPrimitiveType gxm_prim, int is_rects,
                            const GeVertex *gpu_v, const uint16_t *draw_i,
                            uint32_t i_count, int through, int has_vcol, int has_valpha,
                            uint32_t raw, const float *raw_uv)
{
    if (!gpu_v || !draw_i || i_count == 0)
        return;

    int      prof = c->profile_this_frame;

    /* Resolve current PSP framebuffer & depth buffer */
    uint32_t fbp = (ge->regs[GE_CMD_FBP] & 0x00FFFFFFU)
                 | ((ge->regs[GE_CMD_FBW] & 0x00FF0000U) << 8);
    uint32_t fbw = ge->regs[GE_CMD_FBW] & 0xFFFFU;
    uint32_t zbp = (ge->regs[GE_CMD_ZBP] & 0x00FFFFFFU)
                 | ((ge->regs[GE_CMD_ZBW] & 0x00FF0000U) << 8);
    uint32_t zbw = ge->regs[GE_CMD_ZBW] & 0xFFFFU;
    uint32_t psm = ge->regs[GE_CMD_FPF] & 0x3U;

    uint32_t reg_w = (ge->regs[GE_CMD_REGION2] & 0x3FFU) + 1U;
    uint32_t reg_h = ((ge->regs[GE_CMD_REGION2] >> 10) & 0x3FFU) + 1U;
    geVfbNoteTarget(c, fbp, reg_w, reg_h, ge_f24(ge->regs[GE_CMD_YSCALE]));
    if (!geVfbIsMainOff(c, fbp)) {
        uint32_t sc_w = (ge->regs[GE_CMD_SCISSOR2] & 0x3FFU) + 1U;
        uint32_t sc_h = ((ge->regs[GE_CMD_SCISSOR2] >> 10) & 0x3FFU) + 1U;
        if (sc_w >= 16U && sc_w < reg_w) reg_w = sc_w;
        if (sc_h >= 16U && sc_h < reg_h) reg_h = sc_h;
    }

    /*
     * Resolve texture & blend fragment program BEFORE opening/binding the GXM
     * scene, so any RTT flush, eDRAM bounce, or shader eviction happens safely
     * outside an active scene.
     */
    int           tex_en          = (ge->regs[GE_CMD_TME] & 1U) != 0;
    float         rtt_uv_scale[2] = { 1.0f, 1.0f };
    uint32_t      tex_w = 1U, tex_h = 1U;
    SceGxmTexture bound_tex       = c->dummy_tex;

    c->self.active = 0;
    if (tex_en && through && gxm_prim == SCE_GXM_PRIMITIVE_TRIANGLES)
        geVfbPrepareSelfRead(c, ge, gpu_v, draw_i, i_count);

    if (tex_en) {
        if (ge == &c->ge) {
            if (__builtin_expect(ge->tex_flush_pending != 0U, 0))
                ge_commit_pending_tflush(c);
            if (__builtin_expect(ge->clut_pend_load != 0U, 0))
                ge_commit_pending_clut_if_indexed(c);
        }
        uint64_t tt0 = prof ? sceKernelGetProcessTimeWide() : 0ULL;
        GE_DEBUG_MARK(TEX);
        geTexCacheResolve(c, ge, &bound_tex, &tex_w, &tex_h, rtt_uv_scale);
        GE_DEBUG_MARK(SELECT);
        if (prof)
            c->prof_tex_us += (sceKernelGetProcessTimeWide() - tt0);
    }

    uint64_t td0  = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    uint64_t tsc0 = prof ? c->prof_scene_us : 0ULL;
    uint64_t tw0  = prof ? c->prof_vjob_wait_us : 0ULL;

    int zte    = (ge->regs[GE_CMD_ZTE] & 1U) != 0;
    int zmsk   = (ge->regs[GE_CMD_ZMSK] & 1U) != 0;
    int zwrite = (zte && !zmsk);
    int ste    = (ge->regs[GE_CMD_STE] & 1U) != 0 && !stencil_is_neutral(ge, zte);
    int abe_en = (ge->regs[GE_CMD_ABE] & 1U) != 0;

    /* Most games only mark things in the stencil here: such draws do not depend on what it holds */
    int stencil_read = ste && (ge->regs[GE_CMD_STEST] & 7U) != 1U;

    uint32_t tmap_reg = ge->regs[GE_CMD_TMAP];
    uint32_t tmap     = through ? 0U : (tmap_reg & 3U);
    uint32_t proj_src = (tmap_reg >> 8) & 3U;
    float    mtx_uv[4] = { 1.0f, 1.0f, 0.0f, 0.0f };
    if (tmap == 1U && proj_src == 1U && fold_uv_matrix(ge->tgen, mtx_uv)) {
        /* Scale + offset only (e.g. Nanoha's face atlas): draw it like any tmap 0 geometry */
        tmap = 0U;
        if (__builtin_expect(c->telem != NULL && c->telem->capturing_f2, 0))
            geTelemRecordAnom(c, "TMAP1 folded so=[%.3f,%.3f,%.3f,%.3f]",
                              mtx_uv[0], mtx_uv[1], mtx_uv[2], mtx_uv[3]);
    }
    uint32_t tfunc    = ge->regs[GE_CMD_TFUNC];
    uint32_t tf_mode  = tfunc & 7U;
    int      lte      = !through && ((ge->regs[GE_CMD_LTE] & 1U) != 0);
    int      fge      = !through && ((ge->regs[GE_CMD_FGE] & 1U) != 0);
    int      sep_spec = lte && ((ge->regs[GE_CMD_LMODE] & 1U) != 0);

    uint32_t cmat_eff = has_vcol ? (ge->regs[GE_CMD_CMAT] & 7U) : 0U;

    /* Directional lights need specular math only if some enabled light really emits it */
    int has_spec = 0;
    if (lte && ((cmat_eff & 4U) != 0U || (ge->regs[GE_CMD_SMC] & 0x00FFFFFFU) != 0U)) {
        for (uint32_t i = 0; i < 4U; ++i) {
            if ((ge->regs[GE_CMD_LTE0 + i] & 1U) != 0U &&
                (ge->regs[GE_CMD_LT0 + i] & 3U) == 1U &&
                (ge->regs[GE_CMD_SLC0 + i * 3U] & 0x00FFFFFFU) != 0U)
                has_spec = 1;
        }
    }
    if (!has_spec)
        sep_spec = 0;

    /*
     * Compute exact constant post-texture fragment alpha (0..255, or -1 if varying).
     * Used to fold mathematically trivial constant-alpha ATEST (e.g. LBP's 202
     * TCC=0 alpha>0 world draws) and opaque constant-alpha blends (e.g. Tekken 6
     * background/character geometry) straight onto fast PASS_TYPE_OPAQUE shaders!
     */
    int vtx_a = -1;
    if (!has_vcol) {
        if (lte) {
            uint32_t ala = ge->regs[GE_CMD_ALA] & 0xFFU;
            uint32_t ama = ge->regs[GE_CMD_AMA] & 0xFFU;
            vtx_a = (int)((ala * ama + 127U) / 255U);
        } else {
            vtx_a = (int)(ge->regs[GE_CMD_AMA] & 0xFFU);
        }
    } else if (!has_valpha) {
        /* RGB565 (col_fmt == 4) has no alpha channel: vertex alpha is always constant 255 */
        if (lte) {
            uint32_t ala = ge->regs[GE_CMD_ALA] & 0xFFU;
            if (cmat_eff & 1U) {
                vtx_a = (int)ala;
            } else {
                uint32_t ama = ge->regs[GE_CMD_AMA] & 0xFFU;
                vtx_a = (int)((ala * ama + 127U) / 255U);
            }
        } else {
            vtx_a = 255;
        }
    } else if (lte && !(cmat_eff & 1U)) {
        uint32_t ala = ge->regs[GE_CMD_ALA] & 0xFFU;
        uint32_t ama = ge->regs[GE_CMD_AMA] & 0xFFU;
        vtx_a = (int)((ala * ama + 127U) / 255U);
    }
    int const_alpha_val = (vtx_a >= 0 && (!tex_en || ((tfunc >> 8) & 1U) == 0U || tf_mode == 1U))
                        ? vtx_a : -1;

    /*
     * A texture without any transparent texel leaves the vertex alpha as it is. Vertex
     * alpha limited to 0 / 255 then makes the draw a plain cutout: GTA: Vice City Stories
     * marks its whole world as blended and drew every wall twice, shaded back to front.
     */
    uint32_t atst       = ge->regs[GE_CMD_ATEST];
    int      low_atest  = (ge->regs[GE_CMD_ATE] & 1U) == 0U ||
                          (((atst & 7U) == 6U || (atst & 7U) == 7U) && ((atst >> 8) & 0xFFU) <= 250U);
    uint32_t tex_min_a  = c->bound_tex_min_alpha;
    int      tex_opaque = tex_min_a >= (low_atest ? GE_TEX_NEARLY_SOLID : GE_TEX_SOLID);
    int      tex_solid  = !tex_en || ((tfunc >> 8) & 1U) == 0U || tex_opaque;
    int      alpha_binary = 0;
    if (tex_en && tex_opaque && ((tfunc >> 8) & 1U) != 0U && const_alpha_val < 0)
        const_alpha_val = (tf_mode == 3U) ? 255 : vtx_a;
    if (const_alpha_val < 0 && tex_solid && has_valpha == 2)
        alpha_binary = !lte || ((cmat_eff & 1U) != 0U && (ge->regs[GE_CMD_ALA] & 0xFFU) == 0xFFU);

    /*
     * No pixel can get less alpha than this. Gran Turismo counts 128 as solid, doubles alpha
     * when blending and tests everything for more than 32: most of its world needs neither.
     */
    uint32_t least_alpha = (const_alpha_val > 0) ? (uint32_t)const_alpha_val : 0U;
    if (const_alpha_val < 0 && tex_en && ((tfunc >> 8) & 1U) != 0U) {
        if (tf_mode == 3U)
            least_alpha = tex_min_a;
        else if (tf_mode == 0U && vtx_a > 0)
            least_alpha = tex_min_a * (uint32_t)vtx_a / 255U;
    }

    /*
     * SGX543 Pass-Type & Specialized Fragment Program Selection:
     *   - GE_FP_UNTEX    (19.5 cyc parallel)  : TME=0, zero discard
     *   - GE_FP_TEX_FAST (28.8 cyc parallel)  : TME=1, non-dep tex2D, MODULATE/REPLACE
     *   - GE_FP_TEX_GEN  (37.8 cyc parallel)  : TME=1, all 5 TFUNCs / projective UV
     *   - GE_FP_BLEND_AT (105 cyc parallel)   : zero-discard blended ATEST/CTEST (SRC_ALPHA)
     *   - GE_FP_DISCARD  (109 cyc parallel)   : unblended or Z/S-write cutout discard
     *   - GE_FP_NATIVE   (__nativecolor)      : FIXA/B, 2*A, ABS, LogicOps, bit-mask
     */
    uint32_t at_reg  = ge->regs[GE_CMD_ATEST];
    uint32_t at_func = at_reg & 7U;
    uint32_t at_ref  = (at_reg >> 8) & 0xFFU;
    uint32_t at_msk  = (at_reg >> 16) & 0xFFU;
    uint32_t ct_func = ge->regs[GE_CMD_CTEST] & 3U;

    int ate_active = ((ge->regs[GE_CMD_ATE] & 1U) != 0) && (at_func != 1U);
    /* Fold mathematically always-pass ATEST (GEQUAL 0 or LEQUAL max) to no-op */
    if (ate_active) {
        uint32_t rv = at_ref & at_msk;
        if ((at_func == 7U && rv == 0U) || (at_func == 5U && rv == at_msk))
            ate_active = 0;
        if (at_msk == 0xFFU && ((at_func == 6U && least_alpha > at_ref) || (at_func == 7U && least_alpha >= at_ref)))
            ate_active = 0;
    }
    /* Fold constant-alpha ATEST on CPU (avoids needless PASS_TYPE_DISCARD stalls) */
    if (ate_active && const_alpha_val >= 0) {
        uint32_t av = (uint32_t)const_alpha_val & at_msk;
        uint32_t rv = at_ref & at_msk;
        int      ok = 1;
        switch (at_func) {
        case 0U: ok = 0;          break;
        case 2U: ok = (av == rv); break;
        case 3U: ok = (av != rv); break;
        case 4U: ok = (av <  rv); break;
        case 5U: ok = (av <= rv); break;
        case 6U: ok = (av >  rv); break;
        case 7U: ok = (av >= rv); break;
        default: ok = 1;          break;
        }
        if (!ok)
            return;
        ate_active = 0;
    }
    int cte_active  = ((ge->regs[GE_CMD_CTE] & 1U) != 0) && (ct_func != 1U);
    int test_active = ate_active || cte_active;

    SceGxmBlendInfo bi;
    int   has_blend   = 0;
    float alpha_scale = 1.0f;
    int   use_hw      = try_build_hw_blend(ge, !test_active, &bi, &has_blend, &alpha_scale);

    /* Factors 6..9 double alpha. Beyond 1 only the programmable shader gets them right */
    uint32_t ab_sf    = ge->regs[GE_CMD_ALPHA] & 0xFU;
    uint32_t ab_df    = (ge->regs[GE_CMD_ALPHA] >> 4) & 0xFU;
    int      over_one = abe_en && const_alpha_val > 127 &&
                        (ab_sf == 6U || ab_sf == 7U || ab_df == 6U || ab_df == 7U);
    if (over_one)
        use_hw = 0;

    /*
     * Fold mathematically opaque RGB blends on main display FBs to has_blend = 0:
     *   - ADD(ONE, ZERO) (e.g. Tekken 6 ab=00AA cutout hair/lace)
     *   - ADD(SRC_ALPHA, ONE_MINUS_SRC_ALPHA) with constant alpha >= 1.0 (e.g. Tekken 6 world)
     *   - ADD(SRC_ALPHA, ONE_MINUS_SRC_ALPHA) with ATEST requiring alpha == 255 (e.g. Nanoha)
     *     or at least 240 (GTA: Vice City Stories draws softer pixels in a pass of their own)
     * Eliminates PASS_TYPE_TRANSLUCENT <-> PASS_TYPE_DISCARD scene-split thrashing
     * and restores SGX543 early-Z HSR on opaque 3D geometry!
     */
    int is_main_fb = ((fbw & 0x7FFU) == 512U &&
                      (geVfbIsMainOff(c, fbp) || geVfbIsLargeOff(c, fbp) ||
                       (reg_w <= 512U && reg_h <= 288U)));
    int solid_draw = !abe_en;
    if (use_hw && has_blend && is_main_fb && bi.colorMask == SCE_GXM_COLOR_MASK_ALL) {
        int opaque_copy = (bi.colorFunc == SCE_GXM_BLEND_FUNC_ADD &&
                           bi.colorSrc  == SCE_GXM_BLEND_FACTOR_ONE &&
                           bi.colorDst  == SCE_GXM_BLEND_FACTOR_ZERO);
        int opaque_srca = (alpha_scale > 0.0f &&
                           bi.colorFunc == SCE_GXM_BLEND_FUNC_ADD &&
                           bi.colorSrc  == SCE_GXM_BLEND_FACTOR_SRC_ALPHA &&
                           bi.colorDst  == SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA) &&
                          ((float)least_alpha * alpha_scale >= 254.5f ||
                           (ate_active && at_msk == 0xFFU && at_func == 2U && at_ref == 0xFFU) ||
                           (ate_active && at_msk == 0xFFU && at_func == 7U && at_ref >= 0xF0U) ||
                           (alpha_binary && ate_active && at_msk == 0xFFU && alpha_scale == 1.0f &&
                            ((at_func == 6U && at_ref < 0xFFU) || (at_func == 7U && at_ref > 0U))));
        if (opaque_copy || opaque_srca) {
            has_blend   = 0;
            alpha_scale = 1.0f;
            solid_draw  = 1;
        }
    }

    /* Compute GXM depth func early (Forward-Z: z_gxm = 1.0 - z_psp) */
    SceGxmDepthFunc zfunc = zte ? psp_to_gxm_depth_func(ge->regs[GE_CMD_ZTEST]) : SCE_GXM_DEPTH_FUNC_ALWAYS;

    int use_blend_at     = 0;
    int split_2pass      = 0;
    int can_discard_fast = (!cte_active && ate_active && at_msk == 0xFFU &&
                            tmap != 1U && (!tex_en || tf_mode == 0U || tf_mode == 3U) &&
                            at_func != 0U);

    /*
     * A program with discard always runs in the discard pass, even with blending attached,
     * and there it cannot read the destination.
     *
     * Universal fix for BOTH !zwrite and zwrite blended alpha/color-tested draws:
     *   - !zwrite: route through zero-discard GE_FP_BLEND_AT (or GE_FP_NATIVE).
     *   -  zwrite: 2-pass SGX543 split inside the SAME scene (zero scene split!):
     *       Pass 1: COLOR_MASK_NONE cutout discard -> writes exact Z & stencil.
     *       Pass 2: TRANSLUCENT color blend with zwrite=OFF, zfunc=EQUAL, stencil=KEEP.
     */
    if (has_blend && abe_en && test_active) {
        if (zwrite && zfunc == SCE_GXM_DEPTH_FUNC_NEVER)
            return;

        int src_alpha_blend = use_hw &&
                              (bi.colorFunc == SCE_GXM_BLEND_FUNC_ADD ||
                               bi.colorFunc == SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT) &&
                              bi.colorSrc  == SCE_GXM_BLEND_FACTOR_SRC_ALPHA &&
                              (bi.colorDst == SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA ||
                               bi.colorDst == SCE_GXM_BLEND_FACTOR_ONE);

        /* alpha > 0, alpha != 0, or alpha >= 1 is a no-op with SRC_ALPHA (or 2*SRC_ALPHA) blend! */
        int noop_zero_alpha = !cte_active && src_alpha_blend && at_msk == 0xFFU &&
                              (((at_func == 6U || at_func == 3U) && at_ref == 0U) ||
                               (at_func == 7U && at_ref == 1U));

        /*
         * Glows and light beams (alpha > 0, added to the picture) do not need the depth they
         * write: they hide nothing, and without it they take one draw in the current scene.
         */
        if (noop_zero_alpha && !through && !stencil_read &&
            bi.colorFunc == SCE_GXM_BLEND_FUNC_ADD && bi.colorDst == SCE_GXM_BLEND_FACTOR_ONE) {
            zwrite = 0;
            ste    = 0;
        }
        split_2pass = zwrite;

        if (noop_zero_alpha) {
            test_active = 0;
        } else if (src_alpha_blend && tmap != 1U) {
            /* Fast zero-discard parallel shader (fixes Nanoha & Queen's Blade at full speed!) */
            use_blend_at = 1;
        } else {
            /* Rare non-SRC_ALPHA blended ATEST/CTEST -> __nativecolor TRANSLUCENT */
            use_hw = 0;
        }
    }

    /* Remaining FIXA / FIXB blends: exact cheap HW blend instead of the 196-cycle native shader */
    uint32_t               fix_var  = GE_FVAR_NONE;
    uint32_t               tint_var = GE_FVAR_NONE;
    SceGxmFragmentProgram *tint_fp  = NULL;
    if (!use_hw && !over_one && tmap != 1U && (!tex_en || tf_mode == 0U || tf_mode == 3U) &&
        !cte_active && !fge && !sep_spec && !(ate_active && (zwrite || ste))) {
        SceGxmBlendInfo fbi;
        int             tint = 0;
        sceClibMemset(&fbi, 0, sizeof(fbi));
        if (try_build_fix_blend(ge, ate_active, through && !zwrite && !ste, &fbi, &tint)) {
            uint32_t ate  = ate_active ? 1U : 0U;
            uint32_t repl = (tex_en && tf_mode == 3U) ? 1U : 0U;
            uint32_t tcc  = ate ? (tex_en ? ((tfunc >> 8) & 1U) : 1U) : 0U;
            uint32_t cd2  = tex_en ? ((tfunc >> 16) & 1U) : 0U;
            uint32_t var  = GE_FVAR_KEY(GE_FVK_FIX, 1, repl, tcc, cd2, 0, 0, ate);
            int      ok   = 1;

            if (tint) {
                SceGxmBlendInfo tbi = fbi;
                tbi.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
                tbi.colorSrc  = SCE_GXM_BLEND_FACTOR_ZERO;
                tbi.colorDst  = SCE_GXM_BLEND_FACTOR_SRC_COLOR;
                tint_var = ate ? GE_FVAR_KEY(GE_FVK_TINT, 1, repl, tcc, 0, 0, 0, 1)
                               : GE_FVAR_KEY(GE_FVK_TINT, 0, 0, 0, 0, 0, 0, 0);
                tint_fp  = geShaderMgrGetFragVariant(c, tint_var, &tbi);
                ok       = (tint_fp != NULL);
            }
            if (ok && geShaderMgrGetFragVariant(c, var, &fbi) != NULL) {
                fix_var     = var;
                bi          = fbi;
                has_blend   = 1;
                use_hw      = 1;
                test_active = 0;
                alpha_scale = 1.0f;
            } else {
                tint_fp = NULL;
            }
        }
    }

    /* Blends mixing alpha with 2 * alpha */
    if (!use_hw && !over_one && tmap != 1U && (!tex_en || ((tf_mode == 0U || tf_mode == 3U) &&
        ((tfunc >> 16) & 1U) == 0U)) && !cte_active && !sep_spec &&
        !(ate_active && (zwrite || ste))) {
        SceGxmBlendInfo pbi;
        uint32_t        src_2x = 0U;
        sceClibMemset(&pbi, 0, sizeof(pbi));
        if (try_build_premul_blend(ge, ate_active, at_func, at_ref, at_msk, &pbi, &src_2x)) {
            uint32_t repl = (tex_en && tf_mode == 3U) ? 1U : 0U;
            uint32_t tcc  = tex_en ? ((tfunc >> 8) & 1U) : 1U;
            uint32_t var  = GE_FVAR_KEY(GE_FVK_PREMUL, 1, repl, tcc, 0, fge ? 1U : 0U, src_2x, 0);

            if (geShaderMgrGetFragVariant(c, var, &pbi) != NULL) {
                fix_var     = var;
                bi          = pbi;
                has_blend   = 1;
                use_hw      = 1;
                test_active = 0;
                alpha_scale = 1.0f;
            }
        }
    }

    int has_discard = (!split_2pass && use_hw && test_active && !use_blend_at) ? 1 : 0;

    enum GeFragProg fp_kind;
    if (!use_hw) {
        fp_kind = GE_FP_NATIVE;
    } else if (use_blend_at) {
        fp_kind = GE_FP_BLEND_AT;
    } else if (has_discard) {
        fp_kind = can_discard_fast ? GE_FP_DISCARD_FAST : GE_FP_DISCARD;
    } else if (!tex_en) {
        fp_kind = GE_FP_UNTEX;
    } else if (tmap != 1U && (tf_mode == 0U || tf_mode == 3U)) {
        fp_kind = GE_FP_TEX_FAST;
    } else {
        fp_kind = GE_FP_TEX_GEN;
    }

    uint32_t pass_type = (fp_kind == GE_FP_NATIVE || (has_blend && !has_discard)) ? 2U
                       : (has_discard ? 1U : 0U);
    uint32_t entry_pass = split_2pass ? 1U : pass_type;

    /*
     * Preserve exact PSP submission order across SGX543's 3 per-tile pass lists
     * (OPAQUE -> DISCARD -> TRANSLUCENT):
     *   - If an opaque draw (entry_pass == 0) arrives after DISCARD (1) or
     *     TRANSLUCENT (2), promote it to a zero-split copy-blend TRANSLUCENT
     *     pass (alphaDst=ONE needs the destination, which makes it translucent:
     *     FIFO order with full HW depth/stencil test &
     *     write!). This preserves strict submission order for coplanar LEQUAL
     *     stickers/decals (e.g. LBP) WITHOUT backwards 1->0 reordering AND keeps
     *     Tekken 6 at sp=2 with zero extra scene splits!
     *   - Otherwise, split whenever entry_pass regresses below scene_max_pass.
     */
    int std_srca_blend = use_hw && has_blend && abe_en &&
                         bi.colorFunc == SCE_GXM_BLEND_FUNC_ADD &&
                         bi.colorSrc  == SCE_GXM_BLEND_FACTOR_SRC_ALPHA &&
                         bi.colorDst  == SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;

    /* Lowest alpha that counts as solid (90 %). Blends with 2 * alpha are solid from 128 on */
    uint32_t solid_alpha = (alpha_scale > 1.5f) ? 115U : 230U;

    if (c->in_scene && c->cur_vfb && c->cur_vfb->vram_off == (fbp & PSP_VRAM_MASK) &&
        c->scene_draw_count > 0U) {
        if (c->scene_max_pass >= 1U && entry_pass == 0U && use_hw && !split_2pass &&
            !has_discard && (!zte || is_main_fb || abe_en)) {
            /*
             * If no Z-writing blend, 2D overlay or DISCARD without Z write has run in this
             * scene, a 3D depth-writing opaque mesh (zte && zwrite && !abe_en) can remain in
             * PASS_TYPE_OPAQUE with full SGX543 Early-Z HSR and zero scene split!
             *
             * Anything else is promoted rather than split: re-loading and re-storing
             * the 960x544 colour + depth surfaces (~8 MiB) costs more than the HSR it
             * would regain now that a typical layer shades in 1..6 cycles per pixel.
             * MotorStorm: Arctic Edge starts with a few cut-out fences: promoting all the
             * solid scenery after them took 10 ms more per frame.
             */
            int keep_opaque_hsr = (zte && zwrite && solid_draw &&
                                   !c->scene_has_discard &&
                                   !c->scene_zwrite_blend &&
                                   !c->scene_has_2d_overlay);
            if (!keep_opaque_hsr) {
                bi.colorMask = SCE_GXM_COLOR_MASK_ALL;
                bi.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.colorSrc  = SCE_GXM_BLEND_FACTOR_ONE;
                bi.colorDst  = SCE_GXM_BLEND_FACTOR_ZERO;
                bi.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.alphaSrc  = SCE_GXM_BLEND_FACTOR_ZERO;
                bi.alphaDst  = SCE_GXM_BLEND_FACTOR_ONE;
                has_blend    = 1;
                pass_type    = 2U;
                entry_pass   = 2U;
            }
        } else if (entry_pass < c->scene_max_pass && c->scene_splits < 32U) {
            /*
             * Chain standard SRC_ALPHA / 1-SRC_ALPHA 2-pass cutout draws onto anything:
             * Pass 1 only writes Z where alpha is solid, and there Pass 2 covers whatever
             * earlier blended draw that Z may have hidden. GTA: Vice City Stories draws
             * each mesh as solid part + soft edges and split 18 times per frame before.
             * Also, 3D opaque depth-writing DISCARD cutouts (entry_pass==1, zte, zwrite,
             * !abe_en) can coexist in the same scene as earlier 3D zwrite=0 translucent
             * effects (fire/glows/dust) without splitting 11-19x per frame (e.g. GoW)!
             */
            int marks_only         = !ste || (!stencil_read && !c->scene_stencil_read);
            int opaque_core        = (!cte_active && marks_only && at_msk == 0xFFU &&
                                      (at_func == 6U || at_func == 7U ||
                                       (at_func == 3U && at_ref < solid_alpha)));
            int safe_2p_chain      = (split_2pass && std_srca_blend &&
                                      c->scene_max_pass == 2U &&
                                      (c->scene_2p_active || opaque_core));
            int safe_3d_discard    = (entry_pass == 1U && !split_2pass &&
                                      zte && zwrite && solid_draw &&
                                      (!c->scene_zwrite_blend || abe_en) &&
                                      !c->scene_has_2d_overlay);
            if (!safe_2p_chain && !safe_3d_discard) {
                geDebugGpuSplit(ge, entry_pass, split_2pass, c->scene_has_2d_overlay);
                geVfbEndSceneSubmit(c);
                c->scene_splits++;
            }
        }
    }

    /*
     * The texture can be smaller than the render target it lives in, and the sampler only
     * clamps at the edge of the target. Projective UVs run far outside the texture (shadows),
     * so clamp those in the shader, half a texel inside the edge.
     */
    int clamp_u = tex_en && tmap == 1U && rtt_uv_scale[0] < 1.0f && (ge->regs[GE_CMD_TWRAP] & 1U) != 0U;
    int clamp_v = tex_en && tmap == 1U && rtt_uv_scale[1] < 1.0f && (ge->regs[GE_CMD_TWRAP] & 0x100U) != 0U;
    c->uv_max[0] = clamp_u ? rtt_uv_scale[0] * (1.0f - 0.5f / (float)(tex_w * GE_SCALE_FACTOR)) : 1.0e6f;
    c->uv_max[1] = clamp_v ? rtt_uv_scale[1] * (1.0f - 0.5f / (float)(tex_h * GE_SCALE_FACTOR)) : 1.0e6f;

    /*
     * On the PSP the stencil buffer is the colour alpha. Where an untextured draw off screen
     * replaces the stencil, write that value to the GXM colour alpha too: games then use it
     * as the coverage of the picture (e.g. shadow silhouettes).
     */
    uint32_t fpf       = ge->regs[GE_CMD_FPF] & 3U;
    uint32_t a_bits    = (fpf == GE_PSM_5551) ? 0x80U : (fpf == GE_PSM_4444) ? 0xF0U : 0xFFU;
    int      uses_srca = has_blend && bi.colorFunc != SCE_GXM_BLEND_FUNC_NONE &&
                         bi.colorFunc != SCE_GXM_BLEND_FUNC_MIN && bi.colorFunc != SCE_GXM_BLEND_FUNC_MAX &&
                         (bi.colorSrc == SCE_GXM_BLEND_FACTOR_SRC_ALPHA ||
                          bi.colorSrc == SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA ||
                          bi.colorDst == SCE_GXM_BLEND_FACTOR_SRC_ALPHA ||
                          bi.colorDst == SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
    if (ste && !tex_en && !is_main_fb && use_hw && !test_active && !split_2pass && !uses_srca &&
        fix_var == GE_FVAR_NONE && fpf != GE_PSM_5650 &&
        ((ge->regs[GE_CMD_SOP] >> 16) & 7U) == 2U &&               /* REPLACE on pass */
        (ge->regs[GE_CMD_PMSK2] & a_bits) == 0U) {
        uint32_t ref = (ge->regs[GE_CMD_STEST] >> 8) & a_bits;
        if (fpf == GE_PSM_5551)
            ref = ref ? 255U : 0U;
        else if (fpf == GE_PSM_4444)
            ref |= ref >> 4;
        alpha_scale = -(float)ref * (1.0f / 255.0f);               /* negative: constant alpha */
        if (has_blend) {
            bi.colorMask |= SCE_GXM_COLOR_MASK_A;
            if (bi.colorFunc != SCE_GXM_BLEND_FUNC_NONE) {
                bi.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
                bi.alphaDst  = SCE_GXM_BLEND_FACTOR_ZERO;
            }
        }
    }

    /*
     * For standard SRC_ALPHA / 1-SRC_ALPHA blended cutouts with low ATEST thresholds
     * (e.g. Disgaea alpha>1, LBP alpha>0), pass 1 writes Z/stencil ONLY for the opaque
     * core (solid_alpha) so semi-transparent sprite edges and vertex-alpha overlays
     * never overwrite Z and erase geometry behind them!
     */
    uint32_t p1_at_func = at_func;
    uint32_t p1_at_ref  = at_ref;
    if (std_srca_blend && !cte_active && ate_active && at_msk == 0xFFU &&
        (at_func == 6U || at_func == 7U || at_func == 3U) && at_ref < solid_alpha) {
        p1_at_func = 7U;    /* GEQUAL */
        p1_at_ref  = solid_alpha;
    }

    uint32_t               p1_var   = GE_FVAR_NONE;
    SceGxmFragmentProgram *fp1      = NULL;
    enum GeFragProg        fp1_kind = can_discard_fast ? GE_FP_DISCARD_FAST : GE_FP_DISCARD;
    if (split_2pass) {
        SceGxmBlendInfo bi_zonly;
        sceClibMemset(&bi_zonly, 0, sizeof(bi_zonly));
        bi_zonly.colorMask = SCE_GXM_COLOR_MASK_NONE;
        bi_zonly.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
        bi_zonly.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
        /* Colour is masked out: only the texture alpha path matters for the cutout */
        p1_var = (clamp_u || clamp_v) ? GE_FVAR_NONE : select_frag_variant(fp1_kind, tex_en, tfunc & ~0x10000U, 0, 0, cte_active,
                                     p1_at_func, at_msk, 1.0f);
        if (p1_var != GE_FVAR_NONE)
            fp1 = geShaderMgrGetFragVariant(c, p1_var, &bi_zonly);
        if (fp1 == NULL) {
            p1_var = GE_FVAR_NONE;
            fp1    = geShaderMgrGetFrag(c, fp1_kind, &bi_zonly);
        }
        if (fp1 == c->sh.native_fp)
            split_2pass = 0;
    }

    uint32_t fvar = (fix_var != GE_FVAR_NONE)
                  ? fix_var
                  : select_frag_variant(fp_kind, tex_en, tfunc, fge, sep_spec, cte_active,
                                        at_func, at_msk, alpha_scale);
    if (clamp_u || clamp_v)
        fvar = GE_FVAR_NONE;
    if (fvar == GE_FVAR_NONE && !split_2pass)
        fvar = select_outline_variant(ge, fp_kind, tex_en, ate_active, cte_active,
                                      !fge && !sep_spec && tmap != 1U);
    /* Effects on small off-screen pictures add up many faint copies, and every rounding counts */
    if (through && GE_FVAR_KIND(fvar) == GE_FVK_PLAIN && fvar == (fvar & GE_FVAR_KEY(0, 1, 0, 1, 0, 0, 0, 0)) &&
        tex_en && !geVfbIsMainOff(c, ge->regs[GE_CMD_FBP] & PSP_VRAM_MASK))
        fvar = GE_FVAR_KEY(GE_FVK_EXACT, 1, 0, (tfunc >> 8) & 1U, 0, 0, 0, 0);

    uint32_t lookup = tex_en ? c->bound_tex_lookup : 0U;
    if (lookup != 0U) {
        uint32_t repl = (tf_mode == 3U) ? 1U : 0U;
        if (use_hw) {
            fvar = GE_FVAR_KEY(lookup, 1, repl, (tfunc >> 8) & 1U, 0, 0, 0, 0);
        } else if (lookup == GE_FVK_INDEX && fvar != GE_FVAR_NONE && GE_FVAR_KIND(fvar) == GE_FVK_ABSDIFF &&
                   (ge->regs[GE_CMD_PMSK1] & 0x00FFFFFFU) == 0U) {
            fvar = GE_FVAR_KEY(GE_FVK_EDGES, 1, repl, 0, 0, 0, 0, 0);
        } else {
            return;
        }
    }
    SceGxmFragmentProgram *fp = NULL;
    if (fvar != GE_FVAR_NONE)
        fp = geShaderMgrGetFragVariant(c, fvar, (has_blend && use_hw) ? &bi : NULL);
    if (fp == NULL) {
        fvar = GE_FVAR_NONE;
        fp   = geShaderMgrGetFrag(c, (fix_var != GE_FVAR_NONE) ? GE_FP_NATIVE : fp_kind,
                                  has_blend ? &bi : NULL);
    }
    if (fp == c->sh.native_fp) {
        tint_fp     = NULL;
        fp_kind     = GE_FP_NATIVE;
        use_hw      = 0;
        has_discard = 0;
        pass_type   = 2U;
    }

    /* Select specialized parallel-mode vertex program */
    uint32_t lmask = ((ge->regs[GE_CMD_LTE0] & 1U) << 0)
                   | ((ge->regs[GE_CMD_LTE1] & 1U) << 1)
                   | ((ge->regs[GE_CMD_LTE2] & 1U) << 2)
                   | ((ge->regs[GE_CMD_LTE3] & 1U) << 3);

    int             exact_clip = scissor_needs_planes(ge);
    enum GeVertProg vp_kind;
    if (gxm_prim == SCE_GXM_PRIMITIVE_POINTS) {
        vp_kind    = GE_VP_POINT;
        exact_clip = 0;
    } else if (through) {
        vp_kind = GE_VP_THROUGH;
    } else if (exact_clip) {
        vp_kind = GE_VP_3D_LIT;
    } else if (!lte && tmap == 0U) {
        vp_kind = GE_VP_3D_UNLIT;
    } else if (lte && tmap == 0U) {
        int all_dir = 1;
        for (int i = 0; i < 4; ++i) {
            uint32_t lt = ge->regs[GE_CMD_LT0 + i];
            if ((lmask & (1U << i)) != 0U && ((((lt >> 8) & 3U) != 0U) || ((lt & 3U) == 2U))) {
                all_dir = 0;
                break;
            }
        }
        vp_kind = all_dir ? GE_VP_3D_LIT_DIR : GE_VP_3D_LIT;
    } else {
        vp_kind = GE_VP_3D_LIT;
    }
    SceGxmVertexProgram  *vp_prog = c->sh.vp[vp_kind];
    const GeVertUniforms *vu      = &c->sh.vu[vp_kind];
    uint32_t              vp_var  = 0U;
    if (vp_kind == GE_VP_3D_LIT_DIR) {
        uint32_t nl = (lmask & 1U) + ((lmask >> 1) & 1U) + ((lmask >> 2) & 1U) + ((lmask >> 3) & 1U);
        uint32_t li = nl * 2U + (uint32_t)has_spec;
        if (c->sh.lit_dir_vp[li] != NULL) {
            vp_prog = c->sh.lit_dir_vp[li];
            vu      = &c->sh.lit_dir_vu[li];
            vp_var  = li + 1U;
        }
    } else if (vp_kind == GE_VP_3D_LIT) {
        uint32_t tg = (tmap == 1U) ? (1U + proj_src) : ((tmap == 2U) ? 5U : 0U);
        uint32_t nl = (lmask & 1U) + ((lmask >> 1) & 1U) + ((lmask >> 2) & 1U) + ((lmask >> 3) & 1U);
        uint32_t lc = !lte ? 0U : (nl > 2U) ? 3U : (nl == 2U) ? 2U : 1U;
        uint32_t vi = tg * GE_VP_LIT_CLASSES + lc;
        vp_prog = c->sh.lit_tg_vp[vi];
        vu      = &c->sh.lit_tg_vu[vi];
        vp_var  = vi + 1U;
    }
    if (exact_clip) {
        uint32_t              ci      = through ? GE_VP_CLIP_THROUGH : (vp_var - 1U);
        const GeVertUniforms *clip_vu = NULL;
        SceGxmVertexProgram  *clip_vp = geShaderMgrGetClipVert(c, ci, &clip_vu);
        if (clip_vp != NULL) {
            vp_prog = clip_vp;
            vu      = clip_vu;
            vp_var += 64U;
        } else {
            exact_clip = 0;
        }
    }
    if (raw != 0U) {
        SceGxmVertexProgram *raw_vp = NULL;
        if (exact_clip)
            raw_vp = geShaderMgrGetRawVert(c, raw - 1U, (int)(vp_var - 65U));
        if (raw_vp == NULL) {
            exact_clip = 0;
            vp_kind    = GE_VP_3D_UNLIT;
            vu         = &c->sh.vu[GE_VP_3D_UNLIT];
            vp_var     = 0U;
            raw_vp     = c->sh.raw_vp[raw - 1U];
        }
        vp_prog = raw_vp;
        vp_var += 128U * raw;
    }

    /* Small 2D passes into offscreen targets only load, shade & store the tiles they touch */
    int scene_is_full = (c->in_scene && c->cur_vfb != NULL &&
                         c->cur_vfb->vram_off == (fbp & PSP_VRAM_MASK) &&
                         c->scene_ext_x == GE_EXTENT_ALL && c->scene_ext_y == GE_EXTENT_ALL);
    if (through && gxm_prim == SCE_GXM_PRIMITIVE_TRIANGLES && i_count <= 2048U &&
        !scene_is_full && !GE_DEBUG_NO_PARTIAL && !geVfbIsMainOff(c, fbp))
        compute_through_extent(c, gpu_v, draw_i, i_count);

    /*
     * Backdrop: drawn without depth test before anything wrote depth (sky, gradients). Put on
     * the far plane with a depth test it looks the same, but no longer has to be kept in
     * order: what comes later hides it. Otherwise solid geometry after it needs a new scene.
     */
    int backdrop = 0;
    if (!zte && !ste && pass_type == 2U && !split_2pass) {
        GeDepthBuf *zb = geDepthFind(c, zbp & PSP_VRAM_MASK);
        backdrop = (zb != NULL && zb->z_clean_valid && zb->z_clean_val == 65535.0f);
    }

    GE_DEBUG_MARK(BIND);
    GeVfb *vfb = geVfbBindForDraw(c, fbp, fbw, psm, zbp, zbw, reg_w, reg_h,
                                  (zte || ste || backdrop) ? 1 : 0);
    if (!vfb)
        return;
    if (backdrop)
        zfunc = SCE_GXM_DEPTH_FUNC_LESS_EQUAL;

    c->scene_clear_only = 0;
    if (stencil_read)
        c->scene_stencil_read = 1;
    c->frame_batches++;
    if (fp_kind == GE_FP_NATIVE)
        c->frame_native_batches++;
    else if (has_discard || use_blend_at)
        c->frame_at_batches++;

    GE_DEBUG_MARK(STATE);

    /* ---- Viewport, Exact PSP MINZ/MAXZ Hardware Z-Clip & Scissor ---- */
    float scale_f     = (float)vfb->scale;
    float vp_xs       = ge_f24(ge->regs[GE_CMD_XSCALE]);
    float vp_ys       = ge_f24(ge->regs[GE_CMD_YSCALE]);
    float zscale_norm = ge_f24(ge->regs[GE_CMD_ZSCALE]) * (1.0f / 65535.0f);
    float zpos_norm   = ge_f24(ge->regs[GE_CMD_ZPOS])   * (1.0f / 65535.0f);

    float vp[6];
    int   z_remap_en = 0;
    float z_mul      = 1.0f;
    float z_add      = 0.0f;

    if (through) {
        /* Match ge_v_through (z in [-0.5, +0.5] -> z_win in [0.0, 1.0], zero clip!) */
        vp[0] =  (float)vfb->gxm_w * 0.5f;
        vp[1] =  (float)vfb->gxm_w * 0.5f;
        vp[2] =  (float)vfb->gxm_h * 0.5f;
        vp[3] = -(float)vfb->gxm_h * 0.5f;
        vp[4] =  0.5f;
        vp[5] =  1.0f;
    } else {
        float off_x = (float)(ge->regs[GE_CMD_OFFSETX] & 0xFFFFU) * (1.0f / 16.0f);
        float off_y = (float)(ge->regs[GE_CMD_OFFSETY] & 0xFFFFU) * (1.0f / 16.0f);
        float xp    = ge_f24(ge->regs[GE_CMD_XPOS]);
        float yp    = ge_f24(ge->regs[GE_CMD_YPOS]);

        float z_off_psp = zpos_norm;
        float z_scl_psp = zscale_norm;

        /*
         * Exact PSP MINZ / MAXZ hardware depth-range test via SGX543 [-w, +w] Z-clip:
         * Intersect [zpos - |zscale|, zpos + |zscale|] with [minz, maxz] and [0, 1].
         * Preserve zscale_norm's sign on new_scl so z_mul > 0 ALWAYS (otherwise
         * clipPos.z flips sign relative to clipPos.w and breaks behind-camera clipping!).
         */
        float minz = (float)(ge->regs[GE_CMD_MINZ] & 0xFFFFU) * (1.0f / 65535.0f);
        float maxz = (float)(ge->regs[GE_CMD_MAXZ] & 0xFFFFU) * (1.0f / 65535.0f);
        float abs_zs = __builtin_fabsf(zscale_norm);
        if (minz < maxz && abs_zs > 1e-6f) {
            float za = zpos_norm - abs_zs;
            float zb = zpos_norm + abs_zs;
            float lo = (za > minz) ? za : minz;
            float hi = (zb < maxz) ? zb : maxz;
            if (lo < 0.0f) lo = 0.0f;
            if (hi > 1.0f) hi = 1.0f;

            if ((lo > za + 1e-4f || hi < zb - 1e-4f) && (hi - lo) > 1e-5f) {
                float half_span = (hi - lo) * 0.5f;
                float new_off   = (hi + lo) * 0.5f;
                float new_scl   = (zscale_norm < 0.0f) ? -half_span : half_span;
                z_off_psp  = new_off;
                z_scl_psp  = new_scl;
                z_remap_en = 1;
                z_mul      = zscale_norm / new_scl;
                z_add      = (zpos_norm - new_off) / new_scl;
            }
        }

        /* Forward-Z bijection: z_gxm = 1.0 - z_psp = (1.0 - z_off_psp) + (-z_scl_psp) * z_ndc */
        vp[0] = (xp - off_x) * scale_f;
        vp[1] = vp_xs * scale_f;
        vp[2] = (yp - off_y) * scale_f;
        vp[3] = vp_ys * scale_f;
        vp[4] = 1.0f - z_off_psp;
        vp[5] = -z_scl_psp;
    }
    if (backdrop) {
        vp[4] = 1.0f;
        vp[5] = 0.0f;
    }
    if (zte)
        vp[4] += flat_tie_bias(c, ge, gpu_v, draw_i, i_count, through, zfunc, zwrite,
                               zscale_norm, zpos_norm);

    /* Intersect REGION1..2 and SCISSOR1..2 */
    uint32_t rx0 = ge->regs[GE_CMD_REGION1] & 0x3FFU;
    uint32_t ry0 = (ge->regs[GE_CMD_REGION1] >> 10) & 0x3FFU;
    uint32_t rx1 = ge->regs[GE_CMD_REGION2] & 0x3FFU;
    uint32_t ry1 = (ge->regs[GE_CMD_REGION2] >> 10) & 0x3FFU;

    uint32_t sx0 = ge->regs[GE_CMD_SCISSOR1] & 0x3FFU;
    uint32_t sy0 = (ge->regs[GE_CMD_SCISSOR1] >> 10) & 0x3FFU;
    uint32_t sx1 = ge->regs[GE_CMD_SCISSOR2] & 0x3FFU;
    uint32_t sy1 = (ge->regs[GE_CMD_SCISSOR2] >> 10) & 0x3FFU;

    uint32_t cx0 = (rx0 > sx0 ? rx0 : sx0) * vfb->scale;
    uint32_t cy0 = (ry0 > sy0 ? ry0 : sy0) * vfb->scale;
    uint32_t cx1 = ((rx1 < sx1 ? rx1 : sx1) + 1U) * vfb->scale - 1U;
    uint32_t cy1 = ((ry1 < sy1 ? ry1 : sy1) + 1U) * vfb->scale - 1U;

    if (cx0 > cx1 || cy0 > cy1)
        return;
    if (cx1 >= vfb->gxm_w) cx1 = vfb->gxm_w - 1U;
    if (cy1 >= vfb->gxm_h) cy1 = vfb->gxm_h - 1U;

    /* Clipping must stay inside a partial scene: SceGxm only bounds the last row for us */
    int partial = (c->scene_ext_x != GE_EXTENT_ALL || c->scene_ext_y != GE_EXTENT_ALL);
    if (partial) {
        if (c->scene_ext_x != GE_EXTENT_ALL && cx1 >= c->scene_ext_x * vfb->scale)
            cx1 = c->scene_ext_x * vfb->scale - 1U;
        if (c->scene_ext_y != GE_EXTENT_ALL && cy1 >= c->scene_ext_y * vfb->scale)
            cy1 = c->scene_ext_y * vfb->scale - 1U;
        if (cx0 > cx1 || cy0 > cy1)
            return;
    }

    /* Scissor edges as clip planes, relative to the viewport set up above */
    float plane_x[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float plane_y[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (exact_clip) {
        pack_clip_planes((float)cx0, (float)(cx1 + 1U), vp[0], vp[1], plane_x);
        pack_clip_planes((float)cy0, (float)(cy1 + 1U), vp[2], vp[3], plane_y);
    }

    uint32_t clip[5];
    if (!partial && cx0 == 0 && cy0 == 0 && cx1 >= vfb->gxm_w - 1U && cy1 >= vfb->gxm_h - 1U) {
        clip[0] = SCE_GXM_REGION_CLIP_NONE;
        clip[1] = 0; clip[2] = 0;
        clip[3] = vfb->gxm_w - 1U; clip[4] = vfb->gxm_h - 1U;
    } else {
        clip[0] = SCE_GXM_REGION_CLIP_OUTSIDE;
        clip[1] = cx0; clip[2] = cy0;
        clip[3] = cx1; clip[4] = cy1;
    }

    /*
     * ---- Culling ----
     *   CULL = 1: keep CW, cull CCW
     *   CULL = 0: keep CCW, cull CW
     * Invert if viewport X/Y polarity is mirrored relative to standard (+xs, -ys).
     */
    SceGxmCullMode cull = SCE_GXM_CULL_NONE;
    if (!through && !is_rects && (ge->regs[GE_CMD_BCE] & 1U)) {
        uint32_t fface = ge->regs[GE_CMD_FFACE] & 1U;
        uint32_t flip  = ((vp_xs < 0.0f) != (vp_ys > 0.0f)) ? 1U : 0U;
        cull = (fface ^ flip) ? SCE_GXM_CULL_CCW : SCE_GXM_CULL_CW;
    }

    /* ---- Depth & Stencil ---- */
    SceGxmDepthWriteMode zw = zwrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
    if (zwrite && c->cur_depth)
        c->cur_depth->z_clean_valid = 0;

    uint32_t st_key[3];
    if (ste) {
        st_key[0] = 1U | (ge->regs[GE_CMD_STEST] << 1);
        st_key[1] = ge->regs[GE_CMD_SOP];
        st_key[2] = (ge->regs[GE_CMD_PMSK2] & 0xFFU) | (psm << 8);
    } else {
        st_key[0] = 0U;
        st_key[1] = 0U;
        st_key[2] = 0U;
    }

    /* ---- Apply Only Changed GXM Pipeline States ---- */
    int sv = c->gxm_state_valid;
    if (!sv) {
        c->st_vuni_valid = 0;
        c->st_funi_valid = 0;
    }

    uint32_t tex0_w[4];
    __builtin_memcpy(tex0_w, &bound_tex, 16U);
    if (!sv ||
        tex0_w[0] != c->st_tex0_words[0] || tex0_w[1] != c->st_tex0_words[1] ||
        tex0_w[2] != c->st_tex0_words[2] || tex0_w[3] != c->st_tex0_words[3]) {
        sceGxmSetFragmentTexture(c->gxm, 0, &bound_tex);
        __builtin_memcpy(c->st_tex0_words, tex0_w, 16U);
    }
    if (lookup != 0U)
        sceGxmSetFragmentTexture(c->gxm, 1, &c->bound_palette);

    if (!sv ||
        vp[0] != c->st_vp[0] || vp[1] != c->st_vp[1] || vp[2] != c->st_vp[2] ||
        vp[3] != c->st_vp[3] || vp[4] != c->st_vp[4] || vp[5] != c->st_vp[5]) {
        sceGxmSetViewport(c->gxm, vp[0], vp[1], vp[2], vp[3], vp[4], vp[5]);
        __builtin_memcpy(c->st_vp, vp, sizeof(vp));
    }

    if (!sv ||
        clip[0] != c->st_clip[0] || clip[1] != c->st_clip[1] || clip[2] != c->st_clip[2] ||
        clip[3] != c->st_clip[3] || clip[4] != c->st_clip[4]) {
        sceGxmSetRegionClip(c->gxm, (SceGxmRegionClipMode)clip[0], clip[1], clip[2], clip[3], clip[4]);
        __builtin_memcpy(c->st_clip, clip, sizeof(clip));
    }

    /* ---- Polygon Mode & Point/Line Width (REQUIRED by SGX543 for LINES & POINTS!) ---- */
    SceGxmPolygonMode poly_mode = (gxm_prim == SCE_GXM_PRIMITIVE_LINES)  ? SCE_GXM_POLYGON_MODE_LINE
                                : (gxm_prim == SCE_GXM_PRIMITIVE_POINTS) ? SCE_GXM_POLYGON_MODE_POINT
                                                                         : SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;
    uint32_t line_w = vfb->scale;

    if (!sv || cull != c->st_cull) {
        sceGxmSetCullMode(c->gxm, cull);
        c->st_cull = cull;
    }

    if (!sv || poly_mode != c->st_poly_mode) {
        sceGxmSetFrontPolygonMode(c->gxm, poly_mode);
        sceGxmSetBackPolygonMode(c->gxm, poly_mode);
        c->st_poly_mode = poly_mode;
    }

    if ((poly_mode != SCE_GXM_POLYGON_MODE_TRIANGLE_FILL) && (!sv || line_w != c->st_line_width)) {
        sceGxmSetFrontPointLineWidth(c->gxm, line_w);
        sceGxmSetBackPointLineWidth(c->gxm, line_w);
        c->st_line_width = line_w;
    }

    if (!sv || zfunc != c->st_zfunc) {
        sceGxmSetFrontDepthFunc(c->gxm, zfunc);
        sceGxmSetBackDepthFunc(c->gxm, zfunc);
        c->st_zfunc = zfunc;
    }

    if (!sv || zw != c->st_zwrite) {
        sceGxmSetFrontDepthWriteEnable(c->gxm, zw);
        sceGxmSetBackDepthWriteEnable(c->gxm, zw);
        c->st_zwrite = zw;
    }

    if (!sv ||
        st_key[0] != c->st_stencil_key[0] ||
        st_key[1] != c->st_stencil_key[1] ||
        st_key[2] != c->st_stencil_key[2]) {
        if (st_key[0] & 1U) {
            apply_psp_stencil_state(c->gxm, psm,
                                    ge->regs[GE_CMD_STEST],
                                    ge->regs[GE_CMD_SOP],
                                    ge->regs[GE_CMD_PMSK2]);
        } else {
            sceGxmSetFrontStencilFunc(c->gxm, SCE_GXM_STENCIL_FUNC_ALWAYS,
                                      SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                      SCE_GXM_STENCIL_OP_KEEP, 0, 0);
            sceGxmSetBackStencilFunc(c->gxm, SCE_GXM_STENCIL_FUNC_ALWAYS,
                                     SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                     SCE_GXM_STENCIL_OP_KEEP, 0, 0);
        }
        c->st_stencil_key[0] = st_key[0];
        c->st_stencil_key[1] = st_key[1];
        c->st_stencil_key[2] = st_key[2];
    }

    SceGxmFragmentProgram *first_fp = split_2pass ? fp1 : (tint_fp != NULL) ? tint_fp : fp;
    if (!sv || vp_prog != c->st_vp_prog) {
        sceGxmSetVertexProgram(c->gxm, vp_prog);
        c->st_vp_prog    = vp_prog;
        c->st_vuni_valid = 0;
    }
    if (!sv || first_fp != c->st_fp_prog) {
        sceGxmSetFragmentProgram(c->gxm, first_fp);
        c->st_fp_prog    = first_fp;
        c->st_funi_valid = 0;
    }
    c->gxm_state_valid = 1;

    /* ---- Upload Only Changed Vertex Uniforms ---- */
    float uv_so[4];
    if (through) {
        uv_so[0] = (1.0f / (float)tex_w) * rtt_uv_scale[0];
        uv_so[1] = (1.0f / (float)tex_h) * rtt_uv_scale[1];
        uv_so[2] = 0.0f;
        uv_so[3] = 0.0f;
    } else {
        /* tmap == 0 UV scale/offset is already baked on CPU during vertex decode */
        uv_so[0] = rtt_uv_scale[0] * mtx_uv[0];
        uv_so[1] = rtt_uv_scale[1] * mtx_uv[1];
        uv_so[2] = rtt_uv_scale[0] * mtx_uv[2];
        uv_so[3] = rtt_uv_scale[1] * mtx_uv[3];
    }
    if (raw != 0U) {
        /* Nobody applied the scale and offset of the texture coordinates yet */
        uv_so[2] += uv_so[0] * raw_uv[2];
        uv_so[3] += uv_so[1] * raw_uv[3];
        uv_so[0] *= raw_uv[0];
        uv_so[1] *= raw_uv[1];
    }

    GE_DEBUG_MARK(VUNI);
    GeVertUniKey vkey;
    uint32_t     z_en      = (uint32_t)(zte || zwrite);
    uint32_t     lmode_bit = ge->regs[GE_CMD_LMODE] & 1U;
    int          uses_mtx  = (vp_kind != GE_VP_THROUGH) && !(vp_kind == GE_VP_POINT && through);
    int          uses_reg  = (vp_kind == GE_VP_3D_LIT_DIR) ||
                             (vp_kind == GE_VP_3D_LIT && (lte || tmap == 2U));

    vkey.vp_kind = (uint32_t)vp_kind | (vp_var << 8);
    vkey.flags_a = ((uint32_t)(through != 0)    <<  0)
                 | ((uint32_t)(fge != 0)        <<  1)
                 | ((uint32_t)(z_remap_en != 0) <<  2)
                 | ((uint32_t)(lte != 0)        <<  3)
                 | (lmode_bit                   <<  4)
                 | ((cmat_eff & 7U)             <<  5)
                 | ((lmask & 0x0FU)             <<  8)
                 | ((tmap & 3U)                 << 12)
                 | ((proj_src & 3U)             << 14)
                 | (z_en                        << 16);
    __builtin_memcpy(&vkey.uv_so[0], &uv_so[0], sizeof(vkey.uv_so));
    vkey.scr_wh  = (vp_kind == GE_VP_THROUGH || vp_kind == GE_VP_POINT)
                 ? ((vfb->psp_w & 0xFFFFU) | ((vfb->psp_h & 0xFFFFU) << 16)) : 0U;
    if (vp_kind == GE_VP_POINT)
        __builtin_memcpy(&vkey.scale_f, &scale_f, 4U);
    else
        vkey.scale_f = 0U;
    if (uses_mtx && z_remap_en) {
        __builtin_memcpy(&vkey.z_mul, &z_mul, 4U);
        __builtin_memcpy(&vkey.z_add, &z_add, 4U);
    } else {
        vkey.z_mul = 0U;
        vkey.z_add = 0U;
    }
    vkey.fog1    = (uses_mtx && fge) ? ge->regs[GE_CMD_FOG1] : 0U;
    vkey.fog2    = (uses_mtx && fge) ? ge->regs[GE_CMD_FOG2] : 0U;
    vkey.tenv    = (vp_kind == GE_VP_3D_LIT && tmap == 2U) ? ge->regs[GE_CMD_TEXTURE_ENV] : 0U;
    vkey.mtx_gen = uses_mtx ? ge->vuni_mtx_gen : 0U;
    vkey.reg_gen = uses_reg ? ge->vuni_reg_gen : 0U;
    __builtin_memcpy(&vkey.clip[0], plane_x, 12U);
    __builtin_memcpy(&vkey.clip[3], plane_y, 12U);

    if (__builtin_expect(c->telem != NULL && c->telem->capturing_f2, 0))
        c->telem->f2_vuni_total++;
    if (c->st_vuni_valid &&
        __builtin_memcmp(&vkey, &c->st_vuni_key, sizeof(vkey)) == 0) {
        if (__builtin_expect(c->telem != NULL && c->telem->capturing_f2, 0))
            c->telem->f2_vuni_hits++;
        goto skip_vert_uniforms;
    }

    void *vbuf = NULL;
    if (sceGxmReserveVertexDefaultUniformBuffer(c->gxm, &vbuf) == 0 && vbuf) {
        c->st_vuni_key   = vkey;
        c->st_vuni_valid = 1;
        ge_uni_f4(vbuf, &vu->uv_scale_off, uv_so);
        if (exact_clip) {
            ge_uni_f4(vbuf, &vu->clip_x, plane_x);
            ge_uni_f4(vbuf, &vu->clip_y, plane_y);
        }

        if (vp_kind == GE_VP_THROUGH) {
            float scr[4] = {
                2.0f / (float)vfb->psp_w,
                2.0f / (float)vfb->psp_h,
                (float)(zte || zwrite),
                0.0f
            };
            ge_uni_f4(vbuf, &vu->screen, scr);
        } else if (vp_kind == GE_VP_POINT) {
            float scr[4] = {
                2.0f / (float)vfb->psp_w,
                2.0f / (float)vfb->psp_h,
                (float)(zte || zwrite),
                scale_f
            };
            float flags[4] = { (float)through, (float)fge, (float)z_remap_en, 0.0f };
            ge_uni_f4(vbuf, &vu->screen, scr);
            ge_uni_f4(vbuf, &vu->flags, flags);
            if (!through) {
                if (ge->world_view_dirty) {
                    float w44[16], v44[16];
                    mtx43_to_44_col(ge->world, w44);
                    mtx43_to_44_col(ge->view,  v44);
                    mtx44_mul_col(ge->world_view, v44, w44);
                    ge->world_view_dirty = 0;
                }
                ge_uni_f16(vbuf, &vu->world_view, ge->world_view);
                ge_uni_f16(vbuf, &vu->proj,       ge->proj);
                if (fge) {
                    float fp4[4] = { ge_f24(ge->regs[GE_CMD_FOG1]), ge_f24(ge->regs[GE_CMD_FOG2]), 0.0f, 0.0f };
                    ge_uni_f4(vbuf, &vu->fog_params, fp4);
                }
                if (z_remap_en) {
                    float zr[4] = { z_mul, z_add, 0.0f, 0.0f };
                    ge_uni_f4(vbuf, &vu->z_remap, zr);
                }
            }
        } else {
            /* GE_VP_3D_UNLIT, GE_VP_3D_LIT_DIR, or GE_VP_3D_LIT */
            if (ge->world_view_dirty) {
                float w44[16], v44[16];
                mtx43_to_44_col(ge->world, w44);
                mtx43_to_44_col(ge->view,  v44);
                mtx44_mul_col(ge->world_view, v44, w44);
                ge->world_view_dirty = 0;
            }
            if (raw != 0U && g_ge_raw_formats[raw - 1U].pos_s16) {
                /* Positions arrive as integers */
                float wv[16];
                for (uint32_t i = 0; i < 16U; ++i)
                    wv[i] = (i < 12U) ? (ge->world_view[i] * (1.0f / 32768.0f)) : ge->world_view[i];
                ge_uni_f16(vbuf, &vu->world_view, wv);
            } else {
                ge_uni_f16(vbuf, &vu->world_view, ge->world_view);
            }
            ge_uni_f16(vbuf, &vu->proj, ge->proj);

            float flags[4] = {
                (float)(ge->regs[GE_CMD_LMODE] & 1U),
                (float)cmat_eff,
                (float)fge,
                (float)z_remap_en
            };
            ge_uni_f4(vbuf, &vu->flags, flags);

            if (fge) {
                float fp4[4] = { ge_f24(ge->regs[GE_CMD_FOG1]), ge_f24(ge->regs[GE_CMD_FOG2]), 0.0f, 0.0f };
                ge_uni_f4(vbuf, &vu->fog_params, fp4);
            } else if (vp_kind == GE_VP_3D_LIT_DIR) {
                static const float z4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                ge_uni_f4(vbuf, &vu->fog_params, z4);
            }
            if (z_remap_en) {
                float zr[4] = { z_mul, z_add, 0.0f, 0.0f };
                ge_uni_f4(vbuf, &vu->z_remap, zr);
            } else if (vp_kind == GE_VP_3D_LIT_DIR) {
                static const float z4[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
                ge_uni_f4(vbuf, &vu->z_remap, z4);
            }

            if (vp_kind == GE_VP_3D_LIT_DIR) {
                if (ge->mat_cache_dirty) {
                    ge_rgb24_to_f3(ge->regs[GE_CMD_ALC], ge->cached_mat[0]);
                    ge->cached_mat[0][3] = (float)(ge->regs[GE_CMD_ALA] & 0xFFU) * (1.0f / 255.0f);
                    ge_rgb24_to_f3(ge->regs[GE_CMD_AMC], ge->cached_mat[1]);
                    ge->cached_mat[1][3] = (float)(ge->regs[GE_CMD_AMA] & 0xFFU) * (1.0f / 255.0f);
                    ge_rgb24_to_f3(ge->regs[GE_CMD_EMC], ge->cached_mat[2]);
                    ge->cached_mat[2][3] = 0.0f;
                    ge_rgb24_to_f3(ge->regs[GE_CMD_DMC], ge->cached_mat[3]);
                    ge->cached_mat[3][3] = 0.0f;
                    ge_rgb24_to_f3(ge->regs[GE_CMD_SMC], ge->cached_mat[4]);
                    ge->cached_mat[4][3] = ge_f24(ge->regs[GE_CMD_SPOW]);
                    ge->mat_cache_dirty  = 0;
                }

                ge_uni_f4(vbuf, &vu->global_amb,   ge->cached_mat[0]);
                ge_uni_f4(vbuf, &vu->mat_ambient,  ge->cached_mat[1]);
                ge_uni_f4(vbuf, &vu->mat_emissive, ge->cached_mat[2]);
                ge_uni_f4(vbuf, &vu->mat_diffuse,  ge->cached_mat[3]);
                ge_uni_f4(vbuf, &vu->mat_specular, ge->cached_mat[4]);

                if (ge->light_cache_dirty || ge->cached_lmask != lmask) {
                    float *lp    = ge->cached_lp;
                    float *lamb  = ge->cached_lamb;
                    float *ldiff = ge->cached_ldiff;
                    float *lspec = ge->cached_lspec;
                    sceClibMemset(lp,    0, sizeof(ge->cached_lp));
                    sceClibMemset(lamb,  0, sizeof(ge->cached_lamb));
                    sceClibMemset(ldiff, 0, sizeof(ge->cached_ldiff));
                    sceClibMemset(lspec, 0, sizeof(ge->cached_lspec));

                    /* Pack enabled lights into the leading slots (ge_v_lit_dir variants read NL of them) */
                    int n = 0;
                    for (int i = 0; i < 4; ++i) {
                        if ((lmask & (1U << i)) == 0U)
                            continue;
                        uint32_t cmode = ge->regs[GE_CMD_LT0 + i] & 3U;
                        float wp[3] = {
                            ge_f24(ge->regs[GE_CMD_LXP0 + i * 3 + 0]),
                            ge_f24(ge->regs[GE_CMD_LXP0 + i * 3 + 1]),
                            ge_f24(ge->regs[GE_CMD_LXP0 + i * 3 + 2])
                        };
                        float vp3[3];
                        mtx43_transform_vec(ge->view, wp, vp3);
                        float len2 = vp3[0] * vp3[0] + vp3[1] * vp3[1] + vp3[2] * vp3[2];
                        if (len2 > 1e-12f) {
                            float inv = 1.0f / __builtin_sqrtf(len2);
                            vp3[0] *= inv; vp3[1] *= inv; vp3[2] *= inv;
                        } else {
                            vp3[0] = 0.0f; vp3[1] = 0.0f; vp3[2] = 1.0f;
                        }
                        lp[n * 4 + 0] = vp3[0];
                        lp[n * 4 + 1] = vp3[1];
                        lp[n * 4 + 2] = vp3[2];
                        lp[n * 4 + 3] = (float)cmode;

                        ge_rgb24_to_f3(ge->regs[GE_CMD_ALC0 + i * 3], &lamb[n * 4]);
                        ge_rgb24_to_f3(ge->regs[GE_CMD_DLC0 + i * 3], &ldiff[n * 4]);
                        /* Specular only when cmode == 1 (DIFFUSE_AND_SPECULAR) */
                        if (cmode == 1U)
                            ge_rgb24_to_f3(ge->regs[GE_CMD_SLC0 + i * 3], &lspec[n * 4]);
                        n++;
                    }
                    for (; n < 4; ++n)
                        lp[n * 4 + 2] = 1.0f;

                    /* Pre-pack F16 light arrays once per light change for 6-insn batch uploads */
                    for (int i = 0; i < 4; ++i) {
                        vst1_u16(&ge->cached_lamb_h[i * 4],
                                 vreinterpret_u16_f16(vcvt_f16_f32(vld1q_f32(&lamb[i * 4]))));
                        vst1_u16(&ge->cached_ldiff_h[i * 4],
                                 vreinterpret_u16_f16(vcvt_f16_f32(vld1q_f32(&ldiff[i * 4]))));
                        vst1_u16(&ge->cached_lspec_h[i * 4],
                                 vreinterpret_u16_f16(vcvt_f16_f32(vld1q_f32(&lspec[i * 4]))));
                    }
                    ge->cached_lmask      = lmask;
                    ge->light_cache_dirty = 0;
                }

                ge_uni_f16(vbuf, &vu->light_pos, ge->cached_lp);
                ge_uni_h16_cached(vbuf, &vu->light_amb,  ge->cached_lamb_h,  ge->cached_lamb);
                ge_uni_h16_cached(vbuf, &vu->light_diff, ge->cached_ldiff_h, ge->cached_ldiff);
                ge_uni_h16_cached(vbuf, &vu->light_spec, ge->cached_lspec_h, ge->cached_lspec);
            } else if (vp_kind == GE_VP_3D_LIT) {
                if (tmap == 1U) {
                    float tg44[16];
                    mtx43_to_44_col(ge->tgen, tg44);
                    /* Pure 2D affine TGEN matrix (zero q-row): keep q = 1.0 instead of dividing by 0 */
                    if (ge->tgen[2] == 0.0f && ge->tgen[5] == 0.0f &&
                        ge->tgen[8] == 0.0f && ge->tgen[11] == 0.0f)
                        tg44[14] = 1.0f;
                    ge_uni_f16(vbuf, &vu->tex_mtx, tg44);
                    if (c->telem && c->telem->capturing_f2) {
                        geTelemRecordAnom(c, "TMAP1 pm=%u m=[%.2f,%.2f,%.2f|%.2f,%.2f,%.2f|%.2f,%.2f,%.2f|%.2f,%.2f,%.2f]",
                                          (unsigned)proj_src,
                                          ge->tgen[0], ge->tgen[1], ge->tgen[2],
                                          ge->tgen[3], ge->tgen[4], ge->tgen[5],
                                          ge->tgen[6], ge->tgen[7], ge->tgen[8],
                                          ge->tgen[9], ge->tgen[10], ge->tgen[11]);
                    }
                } else if (tmap == 2U) {
                    uint32_t tenv = ge->regs[GE_CMD_TEXTURE_ENV];
                    if (ge->env_cache_dirty || ge->cached_tenv != tenv) {
                        uint32_t lu = tenv & 3U;
                        uint32_t lv = (tenv >> 8) & 3U;
                        float lu_w[3] = {
                            ge_f24(ge->regs[GE_CMD_LXP0 + lu * 3U + 0U]),
                            ge_f24(ge->regs[GE_CMD_LXP0 + lu * 3U + 1U]),
                            ge_f24(ge->regs[GE_CMD_LXP0 + lu * 3U + 2U])
                        };
                        float lv_w[3] = {
                            ge_f24(ge->regs[GE_CMD_LXP0 + lv * 3U + 0U]),
                            ge_f24(ge->regs[GE_CMD_LXP0 + lv * 3U + 1U]),
                            ge_f24(ge->regs[GE_CMD_LXP0 + lv * 3U + 2U])
                        };
                        float lu_v[3], lv_v[3];
                        mtx43_transform_vec(ge->view, lu_w, lu_v);
                        mtx43_transform_vec(ge->view, lv_w, lv_v);
                        float ul = __builtin_sqrtf(lu_v[0] * lu_v[0] + lu_v[1] * lu_v[1] + lu_v[2] * lu_v[2]);
                        float vl = __builtin_sqrtf(lv_v[0] * lv_v[0] + lv_v[1] * lv_v[1] + lv_v[2] * lv_v[2]);
                        if (ul > 1e-6f) { lu_v[0] /= ul; lu_v[1] /= ul; lu_v[2] /= ul; }
                        if (vl > 1e-6f) { lv_v[0] /= vl; lv_v[1] /= vl; lv_v[2] /= vl; }
                        float *em = ge->cached_env_mtx;
                        em[ 0] = lu_v[0]; em[ 1] = lv_v[0]; em[ 2] = 0.0f; em[ 3] = 0.0f;
                        em[ 4] = lu_v[1]; em[ 5] = lv_v[1]; em[ 6] = 0.0f; em[ 7] = 0.0f;
                        em[ 8] = lu_v[2]; em[ 9] = lv_v[2]; em[10] = 0.0f; em[11] = 0.0f;
                        em[12] = 0.0f;    em[13] = 0.0f;    em[14] = 0.0f; em[15] = 1.0f;
                        ge->cached_tenv     = tenv;
                        ge->env_cache_dirty = 0;
                    }
                    ge_uni_f16(vbuf, &vu->tex_mtx, ge->cached_env_mtx);
                }

                if (lte) {
                    if (ge->mat_cache_dirty) {
                        ge_rgb24_to_f3(ge->regs[GE_CMD_ALC], ge->cached_mat[0]);
                        ge->cached_mat[0][3] = (float)(ge->regs[GE_CMD_ALA] & 0xFFU) * (1.0f / 255.0f);
                        ge_rgb24_to_f3(ge->regs[GE_CMD_AMC], ge->cached_mat[1]);
                        ge->cached_mat[1][3] = (float)(ge->regs[GE_CMD_AMA] & 0xFFU) * (1.0f / 255.0f);
                        ge_rgb24_to_f3(ge->regs[GE_CMD_EMC], ge->cached_mat[2]);
                        ge->cached_mat[2][3] = 0.0f;
                        ge_rgb24_to_f3(ge->regs[GE_CMD_DMC], ge->cached_mat[3]);
                        ge->cached_mat[3][3] = 0.0f;
                        ge_rgb24_to_f3(ge->regs[GE_CMD_SMC], ge->cached_mat[4]);
                        ge->cached_mat[4][3] = ge_f24(ge->regs[GE_CMD_SPOW]);
                        ge->mat_cache_dirty  = 0;
                    }

                    ge_uni_f4(vbuf, &vu->global_amb,   ge->cached_mat[0]);
                    ge_uni_f4(vbuf, &vu->mat_ambient,  ge->cached_mat[1]);
                    ge_uni_f4(vbuf, &vu->mat_emissive, ge->cached_mat[2]);
                    ge_uni_f4(vbuf, &vu->mat_diffuse,  ge->cached_mat[3]);
                    ge_uni_f4(vbuf, &vu->mat_specular, ge->cached_mat[4]);

                    if (ge->light_full_dirty || ge->cached_lmask_full != lmask) {
                        float *lp    = ge->cached_flp;
                        float *ld    = ge->cached_fld;
                        float *la    = ge->cached_fla;
                        float *lamb  = ge->cached_flamb;
                        float *ldiff = ge->cached_fldiff;
                        float *lspec = ge->cached_flspec;
                        sceClibMemset(lp,    0, sizeof(ge->cached_flp));
                        sceClibMemset(ld,    0, sizeof(ge->cached_fld));
                        sceClibMemset(la,    0, sizeof(ge->cached_fla));
                        sceClibMemset(lamb,  0, sizeof(ge->cached_flamb));
                        sceClibMemset(ldiff, 0, sizeof(ge->cached_fldiff));
                        sceClibMemset(lspec, 0, sizeof(ge->cached_flspec));

                        /* Pack enabled lights into the leading slots (see ge_v_3d_lit.cg) */
                        int n = 0;
                        for (int i = 0; i < 4; ++i) {
                            if ((lmask & (1U << i)) == 0U)
                                continue;

                            uint32_t lt    = ge->regs[GE_CMD_LT0 + i];
                            uint32_t ltype = (lt >> 8) & 3U;
                            uint32_t cmode = lt & 3U;
                            float    wp[3] = {
                                ge_f24(ge->regs[GE_CMD_LXP0 + i * 3 + 0]),
                                ge_f24(ge->regs[GE_CMD_LXP0 + i * 3 + 1]),
                                ge_f24(ge->regs[GE_CMD_LXP0 + i * 3 + 2])
                            };

                            la[n * 4 + 0] = 1.0f;
                            ld[n * 4 + 3] = -2.0f;
                            if (ltype == 0U) {
                                mtx43_transform_vec(ge->view, wp, &lp[n * 4]);
                            } else {
                                mtx43_transform_pt(ge->view, wp, &lp[n * 4]);
                                lp[n * 4 + 3] = 1.0f;
                                la[n * 4 + 0] = ge_f24(ge->regs[GE_CMD_LCA0 + i * 3]);
                                la[n * 4 + 1] = ge_f24(ge->regs[GE_CMD_LLA0 + i * 3]);
                                la[n * 4 + 2] = ge_f24(ge->regs[GE_CMD_LQA0 + i * 3]);
                            }
                            if (ltype == 2U)
                                ge_pack_spot(ge, i, &ld[n * 4], &la[n * 4 + 3]);

                            ge_rgb24_to_f3(ge->regs[GE_CMD_ALC0 + i * 3], &lamb[n * 4]);
                            ge_rgb24_to_f3(ge->regs[GE_CMD_DLC0 + i * 3], &ldiff[n * 4]);
                            ldiff[n * 4 + 3] = (cmode == 2U) ? 1.0f : 0.0f;
                            if (cmode == 1U)
                                ge_rgb24_to_f3(ge->regs[GE_CMD_SLC0 + i * 3], &lspec[n * 4]);
                            n++;
                        }
                        ge->cached_lmask_full = lmask;
                        ge->light_full_dirty  = 0;
                    }

                    ge_uni_f16(vbuf, &vu->light_pos,  ge->cached_flp);
                    ge_uni_f16(vbuf, &vu->light_dir,  ge->cached_fld);
                    ge_uni_f16(vbuf, &vu->light_att,  ge->cached_fla);
                    ge_uni_f16(vbuf, &vu->light_amb,  ge->cached_flamb);
                    ge_uni_f16(vbuf, &vu->light_diff, ge->cached_fldiff);
                    ge_uni_f16(vbuf, &vu->light_spec, ge->cached_flspec);
                }
            }
        }
    } else {
        c->st_vuni_valid = 0;
        c->frame_vbuf_fails++;
    }

skip_vert_uniforms:

    /* ---- Upload Fragment Uniforms & Issue Draw (1-pass or 2-pass blended cutout) ---- */
    if (__builtin_expect((c->scene_draw_count & 511U) == 511U, 0)) {
        if (c->sub_exec_targets != NULL)
            geVjobDrainTarget(c, c->sub_exec_targets);
        else
            geVjobDrain(c);
    }
    GE_DEBUG_MARK(DRAW);
    sceGxmSetVertexStream(c->gxm, 0, gpu_v);

    if (split_2pass) {
        /* Pass 1: Depth/Stencil cutout only (COLOR_MASK_NONE, PASS_TYPE_DISCARD) */
        upload_frag_uniforms(c, ge, fp1_kind, p1_var, tex_en, tfunc, tf_mode, tmap, fge, sep_spec,
                             ate_active, p1_at_func, p1_at_ref, at_msk, cte_active, ct_func,
                             0, 1.0f);
        sceGxmDraw(c->gxm, gxm_prim, SCE_GXM_INDEX_FORMAT_U16, draw_i, i_count);
        c->scene_draw_count++;
        if (1U > c->scene_max_pass)
            c->scene_max_pass = 1U;
        c->frame_split2p++;

        /*
         * Pass 2: Blended color only (PASS_TYPE_TRANSLUCENT, zwrite=OFF, stencil=KEEP).
         * Use relaxed original zfunc (LESS->LEQUAL, GREATER->GEQUAL, NOT_EQUAL->EQUAL)
         * rather than forced EQUAL so opaque cores occlude behind geometry while
         * semi-transparent pixels & coplanar sprites blend in exact FIFO submission order!
         */
        sceGxmSetFragmentProgram(c->gxm, fp);
        c->st_fp_prog    = fp;
        c->st_funi_valid = 0;
        SceGxmDepthFunc p2_zfunc = (zfunc == SCE_GXM_DEPTH_FUNC_LESS)      ? SCE_GXM_DEPTH_FUNC_LESS_EQUAL
                                 : (zfunc == SCE_GXM_DEPTH_FUNC_GREATER)   ? SCE_GXM_DEPTH_FUNC_GREATER_EQUAL
                                 : (zfunc == SCE_GXM_DEPTH_FUNC_NOT_EQUAL) ? SCE_GXM_DEPTH_FUNC_EQUAL
                                                                           : zfunc;
        if (c->st_zfunc != p2_zfunc) {
            sceGxmSetFrontDepthFunc(c->gxm, p2_zfunc);
            sceGxmSetBackDepthFunc(c->gxm, p2_zfunc);
            c->st_zfunc = p2_zfunc;
        }
        if (c->st_zwrite != SCE_GXM_DEPTH_WRITE_DISABLED) {
            sceGxmSetFrontDepthWriteEnable(c->gxm, SCE_GXM_DEPTH_WRITE_DISABLED);
            sceGxmSetBackDepthWriteEnable(c->gxm, SCE_GXM_DEPTH_WRITE_DISABLED);
            c->st_zwrite = SCE_GXM_DEPTH_WRITE_DISABLED;
        }
        if (c->st_stencil_key[0] != 0U) {
            sceGxmSetFrontStencilFunc(c->gxm, SCE_GXM_STENCIL_FUNC_ALWAYS,
                                      SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                      SCE_GXM_STENCIL_OP_KEEP, 0, 0);
            sceGxmSetBackStencilFunc(c->gxm, SCE_GXM_STENCIL_FUNC_ALWAYS,
                                     SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                     SCE_GXM_STENCIL_OP_KEEP, 0, 0);
            c->st_stencil_key[0] = 0U;
            c->st_stencil_key[1] = 0U;
            c->st_stencil_key[2] = 0U;
        }

        upload_frag_uniforms(c, ge, fp_kind, fvar, tex_en, tfunc, tf_mode, tmap, fge, sep_spec,
                             ate_active, at_func, at_ref, at_msk, cte_active, ct_func,
                             abe_en, alpha_scale);
        sceGxmDraw(c->gxm, gxm_prim, SCE_GXM_INDEX_FORMAT_U16, draw_i, i_count);
        c->scene_draw_count++;
        if (2U > c->scene_max_pass)
            c->scene_max_pass = 2U;
        c->scene_has_discard = 1;
        if (zwrite)
            c->scene_zwrite_blend = 1;
        if (!zte && !backdrop)
            c->scene_has_2d_overlay = 1;
        c->scene_2p_active = std_srca_blend ? 1 : 0;
    } else {
        if (tint_fp != NULL) {
            /* RGB FIXB: dst *= FIXB first, then blend src * FIXA with factor ONE below */
            upload_frag_uniforms(c, ge, fp_kind, tint_var, tex_en, tfunc, tf_mode, tmap, fge,
                                 sep_spec, ate_active, at_func, at_ref, at_msk, cte_active,
                                 ct_func, abe_en, 1.0f);
            sceGxmDraw(c->gxm, gxm_prim, SCE_GXM_INDEX_FORMAT_U16, draw_i, i_count);
            c->scene_draw_count++;
            sceGxmSetFragmentProgram(c->gxm, fp);
            c->st_fp_prog    = fp;
            c->st_funi_valid = 0;
        }
        upload_frag_uniforms(c, ge, fp_kind, fvar, tex_en, tfunc, tf_mode, tmap, fge, sep_spec,
                             ate_active, at_func, at_ref, at_msk, cte_active, ct_func,
                             abe_en, alpha_scale);
        int draw_rc = sceGxmDraw(c->gxm, gxm_prim, SCE_GXM_INDEX_FORMAT_U16, draw_i, i_count);
        geDebugRttDraw(c, vfb, gpu_v, draw_i, i_count, draw_rc, vp, clip, uv_so, fvar, pass_type);
        c->scene_draw_count++;
        if (pass_type > c->scene_max_pass)
            c->scene_max_pass = pass_type;
        /* Depth sorts out cut-outs that write it: solid draws after them may go first */
        int sorted_by_z = (zwrite && (zfunc == SCE_GXM_DEPTH_FUNC_LESS_EQUAL ||
                                      zfunc == SCE_GXM_DEPTH_FUNC_LESS));
        if (pass_type == 1U && !sorted_by_z)
            c->scene_has_discard = 1;
        if (pass_type == 2U) {
            c->scene_2p_active = 0;
            if (zwrite && abe_en)
                c->scene_zwrite_blend = 1;
        }
        if (!zte && !backdrop)
            c->scene_has_2d_overlay = 1;
    }

    /* Stop draw profiling timer BEFORE compact telemetry aggregation (exclude scene & vjob waits!) */
    if (prof) {
        uint64_t dt_drw = sceKernelGetProcessTimeWide() - td0;
        uint64_t dt_sub = (c->prof_scene_us - tsc0) + (c->prof_vjob_wait_us - tw0);
        c->prof_draw_us += (dt_drw > dt_sub) ? (dt_drw - dt_sub) : 0ULL;
    }

    if (c->telem && c->telem->capturing_f2) {
        telem_record_batch(c, ge, i_count, through, is_rects, fbp, zbp, psm,
                           tex_en, tex_w, tex_h, zte, zmsk, ste, lte,
                           vp_kind, fp_kind, pass_type, split_2pass, alpha_scale,
                           clip, gpu_v, draw_i);
    }
}

/* Forward declaration for lazy dirty-register batch check */
static __attribute__((noinline)) void ge_batch_check_dirty(GxmGeCtx *c);

/* Open a new write-combining batch directly in GPU vertex/index rings (out-of-line so handle_prim stays spill-free!) */
static __attribute__((noinline)) int ge_batch_open(GxmGeCtx *c, uint32_t kind, int thr,
                                                   int has_vcol, int has_valpha)
{
    /* Commit any lazily queued TFLUSH / CLOAD before opening a new batch */
    if (__builtin_expect(c->ge.tex_flush_pending != 0U, 0))
        ge_commit_pending_tflush(c);
    if (__builtin_expect(c->ge.clut_pend_load != 0U, 0))
        ge_commit_pending_clut_if_indexed(c);

    geEnsureRingSpace(c,
                      GE_BATCH_MAX_VERTS * sizeof(GeVertex) + 32U,
                      GE_BATCH_MAX_IDXS  * sizeof(uint16_t) + 32U);
    if (!c->vtx_pool || !c->idx_pool)
        return 0;

    c->batch_gpu_v      = (GeVertex *)(c->vtx_pool + c->vtx_head);
    c->batch_gpu_i      = (uint16_t *)(c->idx_pool + c->idx_head);
    c->batch_active     = 1;
    c->batch_key        = kind | ((uint32_t)thr << 2)
                        | ((uint32_t)has_vcol << 3) | ((uint32_t)has_valpha << 4);
    c->batch_kind       = kind;
    c->batch_through    = thr;
    c->batch_has_vcol   = has_vcol;
    c->batch_has_valpha = has_valpha;
    c->batch_vtx_count  = 0U;
    c->batch_idx_count  = 0U;
    c->batch_dirty_cnt  = 0U;
    c->batch_writer     = 0U;
    c->prim_fast_ok     = 0U;
    c->batch_fface      = c->ge.regs[GE_CMD_FFACE];
    c->batch_flip       = 0U;
    c->batch_raw        = 0U;

    /* Prince of Persia Revelations shrinks its picture step by step inside one buffer */
    const uint32_t *r = c->ge.regs;
    c->batch_self_read = (r[GE_CMD_TME] & 1U) != 0U &&
                         ge_is_psp_vram((r[GE_CMD_TBP0] & 0x00FFFFFFU) | ((r[GE_CMD_TBW0] & 0x00FF0000U) << 8)) &&
                         ((r[GE_CMD_TBP0] ^ r[GE_CMD_FBP]) & (PSP_VRAM_MASK & ~0xFU)) == 0U;
    return 1;
}

static inline void ge_vjob_publish_w(GeVjobWorker *w)
{
    if (w->local_wr != w->write) {
        __asm__ volatile("dmb ishst" ::: "memory");
        w->write = w->local_wr;
    }
}

static inline void ge_vjob_publish_all(GxmGeCtx *c)
{
    uint32_t nw = c->vjob_num_workers;
    for (uint32_t wi = 0; wi < nw; ++wi)
        ge_vjob_publish_w(&c->vjob_w[wi]);
}

/*
 * Merge XSTART overlays sampled by this draw's texture / CLUT into vram_shadow and track
 * the eDRAM pages Core 3 is about to read, so later merges only drain on true overlap.
 */
static void ge_prepare_vram_textures(GxmGeCtx *c, const GeState *ge)
{
    if ((ge->regs[GE_CMD_TME] & 1U) == 0U)
        return;

    uint32_t tbp = (ge->regs[GE_CMD_TBP0] & 0x00FFFFFFU)
                 | ((ge->regs[GE_CMD_TBW0] & 0x00FF0000U) << 8);
    uint32_t psm = ge->regs[GE_CMD_TPSM] & 0x0FU;

    /* Render targets are sampled straight from their VFB and never read vram_shadow */
    int is_rtt = ge_is_psp_vram(tbp) && psm <= GE_PSM_8888 &&
                 (ge->regs[GE_CMD_TMODE] & 1U) == 0U &&
                 geVfbFindByOff(c, tbp & PSP_VRAM_MASK) != NULL;

    if (__builtin_expect(ge_is_psp_vram(tbp) && !is_rtt, 0)) {
        uint32_t toff   = tbp & PSP_VRAM_MASK;
        uint32_t ts0    = ge->regs[GE_CMD_TSIZE0];
        uint32_t tw_exp = ts0 & 0x0FU;
        uint32_t th_exp = (ts0 >> 8) & 0x0FU;
        uint32_t tw     = (tw_exp <= 9U) ? (1U << tw_exp) : 512U;
        uint32_t th     = (th_exp <= 9U) ? (1U << th_exp) : 512U;
        uint32_t tbw    = ge->regs[GE_CMD_TBW0] & 0xFFFFU;
        uint32_t bpp    = (psm == GE_PSM_T4 || psm == GE_PSM_DXT1) ? 4U
                        : (psm == GE_PSM_T8 || psm == GE_PSM_DXT3 || psm == GE_PSM_DXT5) ? 8U
                        : (psm == GE_PSM_8888 || psm == GE_PSM_T32) ? 32U : 16U;
        uint32_t tbytes = (((tbw ? tbw : tw) * bpp) >> 3) * th;
        if (tbytes < 64U)
            tbytes = 64U;
        uint32_t tend = toff + tbytes;
        if (tend > PSP_VRAM_SIZE)
            tend = PSP_VRAM_SIZE;
        uint32_t p0  = toff >> 16;
        uint32_t p1  = (tend - 1U) >> 16;
        uint32_t tpm = (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);
        if (__builtin_expect((c->xstart_ov_pages & tpm) != 0U, 0))
            geVramShadowCommitRange(c, toff, tend);
        c->sub_vram_pages |= tpm;
    }
    if (__builtin_expect(ge_is_psp_vram(ge->clut_cbp), 0)) {
        uint32_t coff   = ge->clut_cbp & PSP_VRAM_MASK;
        uint32_t cbytes = (ge->clut_blocks > 0U) ? (ge->clut_blocks * 32U) : 1024U;
        uint32_t cend   = coff + cbytes;
        if (cend > PSP_VRAM_SIZE)
            cend = PSP_VRAM_SIZE;
        uint32_t p0  = coff >> 16;
        uint32_t p1  = (cend - 1U) >> 16;
        uint32_t cpm = (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);
        if (__builtin_expect((c->xstart_ov_pages & cpm) != 0U, 0))
            geVramShadowCommitRange(c, coff, cend);
        c->sub_vram_pages |= cpm;
    }
}

/*
 * Core 3 keeps its own copy of the registers. Most draws change a few of them, and moving all
 * 1 KiB between the cores took longer than anything else about a small draw.
 */
static void ge_submit_put_regs(GxmGeCtx *c, GeSubPkt *pkt, const GeState *ge)
{
    const uint32_t *now   = ge->regs;
    uint32_t       *sent  = c->sub_sent_regs;
    uint64_t        moved = 0ULL;

    for (uint32_t i = 0; i < 64U; ++i) {
        uint32x4_t a = vld1q_u32(now + i * 4U);
        uint32x4_t d = veorq_u32(a, vld1q_u32(sent + i * 4U));
        uint32x2_t m = vorr_u32(vget_low_u32(d), vget_high_u32(d));
        if ((vget_lane_u32(m, 0) | vget_lane_u32(m, 1)) == 0U && c->sub_sent_valid)
            continue;
        vst1q_u32(sent + i * 4U, a);
        vst1q_u32(pkt->regs + i * 4U, a);
        moved |= 1ULL << i;
    }
    c->sub_sent_valid = 1;
    pkt->regs_sent    = moved;
}

static void ge_submit_take_regs(GeState *sge, const GeSubPkt *pkt)
{
    for (uint32_t half = 0; half < 2U; ++half) {
        uint32_t m = (uint32_t)(pkt->regs_sent >> (half * 32U));
        while (m != 0U) {
            uint32_t i = (half * 32U + (uint32_t)__builtin_ctz(m)) * 4U;
            m &= m - 1U;
            vst1q_u32(sge->regs + i, vld1q_u32(pkt->regs + i));
        }
    }
}

static void ge_submit_enqueue_draw(GxmGeCtx *c, const GeState *ge,
                                   SceGxmPrimitiveType gxm_prim, int is_rects,
                                   const GeVertex *gpu_v, const uint16_t *gpu_i, uint32_t icount,
                                   int through, int has_vcol, int has_valpha, uint32_t raw)
{
    ge_prepare_vram_textures(c, ge);

    /* Never hand off to Core 3 while Core 2 itself still owns scene_mtx (e.g. after CMODE clear)! */
    if (__builtin_expect(c->in_scene && c->in_scene_owner == 2, 0))
        geVfbEndSceneSubmit(c);

    uint32_t wr = c->sub_local_wr;
    if (__builtin_expect((wr - c->sub_cached_rd) >= GE_SUB_RING_CAP, 0)) {
        uint32_t rd = c->sub_read;
        if ((wr - rd) >= GE_SUB_RING_CAP) {
            int      prof = c->profile_this_frame;
            uint64_t tw0  = prof ? sceKernelGetProcessTimeWide() : 0ULL;
            c->dbg_stage  = 11U;    /* sub_wait_space */
            while ((wr - (rd = c->sub_read)) >= GE_SUB_RING_CAP && c->running)
                __asm__ volatile("yield" ::: "memory");
            c->dbg_stage  = 2U;
            if (prof)
                c->sub_wait_us += (uint32_t)(sceKernelGetProcessTimeWide() - tw0);
        }
        c->sub_cached_rd = rd;
    }
    GeSubPkt *pkt        = &c->sub_ring[wr & GE_SUB_RING_MASK];
    pkt->op              = GE_SUB_OP_DRAW;
    pkt->gpu_v           = gpu_v;
    pkt->gpu_i           = gpu_i;
    pkt->icount          = icount;
    pkt->gxm_prim        = gxm_prim;
    pkt->is_rects        = is_rects;
    pkt->through         = through;
    pkt->has_vcol        = has_vcol;
    pkt->has_valpha      = has_valpha;
    pkt->raw             = raw;
    __builtin_memcpy(pkt->raw_uv, c->batch_raw_uv, sizeof(pkt->raw_uv));
    pkt->mem_epoch       = c->mem_epoch;
    pkt->vuni_mtx_gen    = ge->vuni_mtx_gen;
    pkt->vuni_reg_gen    = ge->vuni_reg_gen;
    pkt->tex_flush_gen   = ge->tex_flush_gen;
    pkt->clut_hash       = ge->clut_hash;
    pkt->clut_cbp        = ge->clut_cbp;
    pkt->clut_blocks     = ge->clut_blocks;
    pkt->clut_val_epoch  = ge->clut_val_epoch;
    pkt->clut_vram_epoch = ge->clut_vram_epoch;
    for (uint32_t wi = 0; wi < GE_VJOB_WORKERS; ++wi)
        pkt->vjob_target[wi] = c->vjob_w[wi].local_wr;
    ge_submit_put_regs(c, pkt, ge);
    if (ge->vuni_mtx_gen != c->sub_last_mtx_gen) {
        sceClibMemcpy(pkt->world, ge->world, sizeof(pkt->world));
        sceClibMemcpy(pkt->view,  ge->view,  sizeof(pkt->view));
        sceClibMemcpy(pkt->proj,  ge->proj,  sizeof(pkt->proj));
        sceClibMemcpy(pkt->tgen,  ge->tgen,  sizeof(pkt->tgen));
        pkt->mtx_copied     = 1U;
        c->sub_last_mtx_gen = ge->vuni_mtx_gen;
    } else {
        pkt->mtx_copied = 0U;
    }
    wr++;
    c->sub_local_wr = wr;
    if (__builtin_expect(c->c2_wc_dirty != 0U, 0)) {
        /* Drain Core 2 Write-Combining buffer to LPDDR before Core 3 kicks SGX543 */
        __asm__ volatile("dsb sy" ::: "memory");
        c->c2_wc_dirty = 0U;
    } else {
        __asm__ volatile("dmb ishst" ::: "memory");
    }
    c->sub_write    = wr;
}

static void ge_submit_enqueue_clear(GxmGeCtx *c, const GeState *ge,
                                    const GeClearVertex *cv, const uint16_t *idx,
                                    uint32_t ic, SceGxmPrimitiveType gp,
                                    uint32_t col0, float cz0,
                                    int clear_flags, float bg_depth, uint8_t bg_stencil)
{
    if (__builtin_expect(c->in_scene && c->in_scene_owner == 2, 0))
        geVfbEndSceneSubmit(c);

    uint32_t wr = c->sub_local_wr;
    if (__builtin_expect((wr - c->sub_cached_rd) >= GE_SUB_RING_CAP, 0)) {
        uint32_t rd = c->sub_read;
        if ((wr - rd) >= GE_SUB_RING_CAP) {
            int      prof = c->profile_this_frame;
            uint64_t tw0  = prof ? sceKernelGetProcessTimeWide() : 0ULL;
            c->dbg_stage  = 11U;    /* sub_wait_space */
            while ((wr - (rd = c->sub_read)) >= GE_SUB_RING_CAP && c->running)
                __asm__ volatile("yield" ::: "memory");
            c->dbg_stage  = 2U;
            if (prof)
                c->sub_wait_us += (uint32_t)(sceKernelGetProcessTimeWide() - tw0);
        }
        c->sub_cached_rd = rd;
    }
    GeSubPkt *pkt        = &c->sub_ring[wr & GE_SUB_RING_MASK];
    pkt->op              = GE_SUB_OP_CLEAR;
    pkt->gpu_v           = (const GeVertex *)cv;
    pkt->gpu_i           = idx;
    pkt->icount          = ic;
    pkt->gxm_prim        = gp;
    pkt->is_rects        = clear_flags;
    pkt->through         = (int)bg_stencil;
    pkt->has_vcol        = (int)col0;
    pkt->has_valpha      = (int)(uint32_t)(cz0 + 0.5f);
    pkt->clear_bg_depth  = bg_depth;
    pkt->mem_epoch       = c->mem_epoch;
    for (uint32_t wi = 0; wi < GE_VJOB_WORKERS; ++wi)
        pkt->vjob_target[wi] = c->vjob_w[wi].local_wr;
    ge_submit_put_regs(c, pkt, ge);
    pkt->mtx_copied = 0U;
    wr++;
    c->sub_local_wr = wr;
    if (__builtin_expect(c->c2_wc_dirty != 0U, 0)) {
        __asm__ volatile("dsb sy" ::: "memory");
        c->c2_wc_dirty = 0U;
    } else {
        __asm__ volatile("dmb ishst" ::: "memory");
    }
    c->sub_write    = wr;
}

void geParserFlushBatch(GxmGeCtx *c)
{
    if (!c->batch_active)
        return;

    GE_DEBUG_MARK2(7U);

    int      prof_fls = c->profile_this_frame && c->sub_active;
    uint64_t tf0      = prof_fls ? sceKernelGetProcessTimeWide() : 0ULL;

    GeState  *ge         = &c->ge;
    uint32_t  kind       = c->batch_kind;
    int       through    = c->batch_through;
    int       has_vcol   = c->batch_has_vcol;
    int       has_valpha = c->batch_has_valpha;
    uint32_t  vcount     = c->batch_vtx_count;
    uint32_t  icount     = c->batch_idx_count;
    GeVertex *gpu_v      = c->batch_gpu_v;
    uint16_t *gpu_i      = c->batch_gpu_i;
    uint32_t  raw        = c->batch_raw;
    if (raw != 0U)
        gpu_v = (GeVertex *)(uintptr_t)c->batch_raw_src;

    /* Temporarily restore lazily dirtied registers & hide any post-batch pending CLOAD / TFLUSH */
    uint32_t        dcnt              = c->batch_dirty_cnt;
    uint32_t        saved_clut_pend   = ge->clut_pend_load;
    uint32_t        saved_tflush_pend = ge->tex_flush_pending;
    GeBatchDirtyReg saved_list[GE_BATCH_DIRTY_MAX];
    uint32_t        cur_vals[GE_BATCH_DIRTY_MAX];
    uint32_t        rest_cnt          = 0U;
    int             re_dirty_light    = 0;
    int             re_dirty_mat      = 0;
    int             re_dirty_env      = 0;

    ge->clut_pend_load    = 0U;
    ge->tex_flush_pending = 0U;

    if (__builtin_expect(dcnt != 0U, 0)) {
        if (dcnt > GE_BATCH_DIRTY_MAX)
            dcnt = GE_BATCH_DIRTY_MAX;
        for (uint32_t i = 0; i < dcnt; ++i) {
            uint8_t op = c->batch_dirty[i].op;
            c->batch_dirty_mask[op >> 5] &= ~(1U << (op & 31U));
            if (op == GE_CMD_CLOAD || op == GE_CMD_TFLUSH)
                continue;
            saved_list[rest_cnt] = c->batch_dirty[i];
            cur_vals[rest_cnt]   = ge->regs[op];
            ge->regs[op]         = saved_list[rest_cnt].saved;
            if (cur_vals[rest_cnt] != saved_list[rest_cnt].saved) {
                if (op >= GE_CMD_LT0 && op <= GE_CMD_SLC3) {
                    re_dirty_light = 1;
                    re_dirty_env   = 1;
                } else if (op >= GE_CMD_EMC && op <= GE_CMD_ALA) {
                    re_dirty_mat = 1;
                } else if (op == GE_CMD_TEXTURE_ENV) {
                    re_dirty_env = 1;
                }
            }
            rest_cnt++;
        }
        c->batch_dirty_cnt = 0U;
        if (re_dirty_light) { ge->light_cache_dirty = 1; ge->light_full_dirty = 1; }
        if (re_dirty_mat)     ge->mat_cache_dirty = 1;
        if (re_dirty_env)     ge->env_cache_dirty = 1;
        if (re_dirty_light || re_dirty_mat || re_dirty_env)
            ge->vuni_reg_gen++;
    }

    uint32_t cur_fface     = ge->regs[GE_CMD_FFACE];
    ge->regs[GE_CMD_FFACE] = c->batch_fface;
    c->batch_flip          = 0U;

    /* Commit exact 32-byte aligned bytes in GPU rings so next batch starts on a fresh 32B WC line */
    if (vcount > 0U && icount > 0U && gpu_v != NULL && gpu_i != NULL) {
        if (raw == 0U)
            c->vtx_head += ge_align_up(vcount * sizeof(GeVertex), 32U);
        c->idx_head += ge_align_up(icount * sizeof(uint16_t), 32U);
    }
    c->batch_active     = 0;
    c->batch_writer     = 0U;
    c->prim_fast_ok     = 0U;
    c->batch_vtx_count  = 0;
    c->batch_idx_count  = 0;
    c->batch_gpu_v      = NULL;
    c->batch_gpu_i      = NULL;

    if (vcount > 0U && icount > 0U && gpu_v && gpu_i) {
        /* Push any tail unpublished jobs to vertex workers without stalling */
        ge_vjob_publish_all(c);

        SceGxmPrimitiveType gp = (kind == GE_BATCH_LINES)  ? SCE_GXM_PRIMITIVE_LINES
                               : (kind == GE_BATCH_POINTS) ? SCE_GXM_PRIMITIVE_POINTS
                                                           : SCE_GXM_PRIMITIVE_TRIANGLES;
        if (__builtin_expect(c->sub_active && c->sub_ring != NULL, 1)) {
            ge_submit_enqueue_draw(c, ge, gp, (kind == GE_BATCH_RECTS), gpu_v, gpu_i, icount,
                                   through, has_vcol, has_valpha, raw);
        } else {
            if (c->c2_wc_dirty != 0U) {
                __asm__ volatile("dsb sy" ::: "memory");
                c->c2_wc_dirty = 0U;
            }
            ge_prepare_vram_textures(c, ge);
            submit_gpu_draw(c, ge, gp, (kind == GE_BATCH_RECTS), gpu_v, gpu_i, icount,
                            through, has_vcol, has_valpha, raw, c->batch_raw_uv);
        }
    }

    /* Re-apply post-batch register values, pending CLOAD, and re-dirty caches */
    ge->regs[GE_CMD_FFACE] = cur_fface;
    if (__builtin_expect(rest_cnt != 0U, 0)) {
        for (uint32_t i = 0; i < rest_cnt; ++i)
            ge->regs[saved_list[i].op] = cur_vals[i];
        if (re_dirty_light) { ge->light_cache_dirty = 1; ge->light_full_dirty = 1; }
        if (re_dirty_mat)     ge->mat_cache_dirty = 1;
        if (re_dirty_env)     ge->env_cache_dirty = 1;
        if (re_dirty_light || re_dirty_mat || re_dirty_env)
            ge->vuni_reg_gen++;
    }
    ge->clut_pend_load    = saved_clut_pend;
    ge->tex_flush_pending = saved_tflush_pend;
    if (prof_fls)
        c->prof_flush_us += (sceKernelGetProcessTimeWide() - tf0);
}

static inline void emit_nonidx_indices(uint16_t * restrict iw, uint32_t prim_type,
                                       uint32_t vcount, uint32_t base, uint32_t add_idxs)
{
    if (prim_type == GE_PRIM_TRIANGLE_STRIP) {
        uint32_t tris = vcount - 2U;
        uint32_t t    = 0U;
        uint32_t b    = base;
        if (((uintptr_t)iw & 2U) == 0U) {
            for (; t + 1U < tris; t += 2U, b += 2U, iw += 6U) {
                uint32_t w0 = ((b + 0U) & 0xFFFFU) | (((b + 1U) & 0xFFFFU) << 16);
                uint32_t w1 = ((b + 2U) & 0xFFFFU) | (((b + 2U) & 0xFFFFU) << 16);
                uint32_t w2 = ((b + 1U) & 0xFFFFU) | (((b + 3U) & 0xFFFFU) << 16);
                __builtin_memcpy(iw + 0U, &w0, 4U);
                __builtin_memcpy(iw + 2U, &w1, 4U);
                __builtin_memcpy(iw + 4U, &w2, 4U);
            }
        } else {
            for (; t + 1U < tris; t += 2U, b += 2U, iw += 6U) {
                iw[0] = (uint16_t)(b + 0U);
                iw[1] = (uint16_t)(b + 1U);
                iw[2] = (uint16_t)(b + 2U);
                iw[3] = (uint16_t)(b + 2U);
                iw[4] = (uint16_t)(b + 1U);
                iw[5] = (uint16_t)(b + 3U);
            }
        }
        if (t < tris) {
            iw[0] = (uint16_t)(b + 0U);
            iw[1] = (uint16_t)(b + 1U);
            iw[2] = (uint16_t)(b + 2U);
        }
    } else if (prim_type == GE_PRIM_TRIANGLE_FAN) {
        uint32_t tris = vcount - 2U;
        uint16_t b0   = (uint16_t)base;
        for (uint32_t t = 0; t < tris; ++t, iw += 3U) {
            iw[0] = b0;
            iw[1] = (uint16_t)(base + t + 1U);
            iw[2] = (uint16_t)(base + t + 2U);
        }
    } else if (prim_type == GE_PRIM_LINE_STRIP) {
        uint32_t segs = vcount - 1U;
        for (uint32_t s = 0; s < segs; ++s, iw += 2U) {
            iw[0] = (uint16_t)(base + s);
            iw[1] = (uint16_t)(base + s + 1U);
        }
    } else {
        /* TRIANGLES / LINES / POINTS: strictly ascending sequential indices */
        uint32_t i = 0U;
        if (((uintptr_t)iw & 2U) != 0U && i < add_idxs) {
            iw[i] = (uint16_t)(base + i);
            i++;
        }
        for (; i + 1U < add_idxs; i += 2U) {
            uint32_t p = ((base + i) & 0xFFFFU) | (((base + i + 1U) & 0xFFFFU) << 16);
            __builtin_memcpy(&iw[i], &p, 4U);
        }
        if (i < add_idxs)
            iw[i] = (uint16_t)(base + i);
    }
}

/* ---- Main Draw Entry (batches consecutive same-state PRIMs directly into GPU rings) ---- */

static void submit_draw(GxmGeCtx *c, uint32_t prim_type, const GeVertex *src_verts,
                        uint32_t vcount, int through, int has_vcol, int has_valpha)
{
    if (vcount == 0)
        return;

    const GeState *ge = &c->ge;

    /* CMODE clear path (offloaded asynchronously to Core 3 when sub_active: zero stall!) */
    if (ge->regs[GE_CMD_CMODE] & 1U) {
        geParserFlushBatch(c);
        uint32_t             psm         = ge->regs[GE_CMD_FPF] & 0x3U;
        uint32_t             cmode       = ge->regs[GE_CMD_CMODE];
        const GeClearVertex *cv          = NULL;
        const uint16_t      *idx         = NULL;
        uint32_t             ic          = 0U;
        SceGxmPrimitiveType  gp          = SCE_GXM_PRIMITIVE_TRIANGLES;
        uint32_t             col0        = 0U;
        float                cz0         = 65535.0f;
        int                  is_full     = 0;
        if (!prepare_cmode_clear_geom(c, ge, src_verts, prim_type, vcount,
                                      &cv, &idx, &ic, &gp, &col0, &cz0, &is_full))
            return;

        int     clear_flags = is_full ? 2 : 0;
        float   bg_depth    = 0.0f;
        uint8_t bg_stencil  = 0U;

        /*
         * Fullscreen depth+stencil clear (single quad OR multi-strip sceGuClear!)
         * opening a fresh scene: hint geVfbBindForDraw to pass FORCE_LOAD_DISABLED
         * + backgroundDepth/Stencil so SGX543 skips the 2.5 MiB depth/stencil load.
         */
        if (is_full && (cmode & 0x400U) != 0U &&
            ((cmode & 0x200U) != 0U || psm == GE_PSM_5650)) {
            bg_depth    = cz0 * (1.0f / 65535.0f);
            bg_stencil  = (psm == GE_PSM_5650) ? 0U
                        : (psm == GE_PSM_5551) ? ((col0 & 0x80000000U) ? 1U : 0U)
                        : (psm == GE_PSM_4444) ? (uint8_t)((col0 >> 28) & 0x0FU)
                                               : (uint8_t)(col0 >> 24);
            clear_flags |= 1;
        }

        c->frame_draws++;
        c->frame_verts += vcount;
        c->frame_batches++;
        if (c->sub_active && c->sub_ring != NULL) {
            ge_vjob_publish_all(c);
            ge_submit_enqueue_clear(c, ge, cv, idx, ic, gp, col0, cz0,
                                    clear_flags, bg_depth, bg_stencil);
        } else {
            geVjobDrain(c);
            submit_cmode_clear_gpu(c, ge, cv, idx, ic, gp, col0, cz0,
                                   clear_flags, bg_depth, bg_stencil);
        }
        return;
    }

    c->frame_draws++;
    c->frame_verts += vcount;

    /* Determine batch primitive class and vertex/index counts */
    uint32_t kind      = GE_BATCH_TRIS;
    uint32_t add_verts = 0;
    uint32_t add_idxs  = 0;

    switch (prim_type) {
    case GE_PRIM_TRIANGLES:
        add_verts = (vcount / 3U) * 3U;
        add_idxs  = add_verts;
        kind      = GE_BATCH_TRIS;
        break;
    case GE_PRIM_TRIANGLE_STRIP:
        if (vcount < 3U) return;
        add_verts = vcount;
        add_idxs  = (vcount - 2U) * 3U;
        kind      = GE_BATCH_TRIS;
        break;
    case GE_PRIM_TRIANGLE_FAN:
        if (vcount < 3U) return;
        add_verts = vcount;
        add_idxs  = (vcount - 2U) * 3U;
        kind      = GE_BATCH_TRIS;
        break;
    case GE_PRIM_RECTANGLES: {
        uint32_t quads = vcount >> 1;
        if (quads == 0) return;
        add_verts = quads * 4U;
        add_idxs  = quads * 6U;
        kind      = GE_BATCH_RECTS;
        break;
    }
    case GE_PRIM_LINES:
        add_verts = vcount & ~1U;
        add_idxs  = add_verts;
        kind      = GE_BATCH_LINES;
        break;
    case GE_PRIM_LINE_STRIP:
        if (vcount < 2U) return;
        add_verts = vcount;
        add_idxs  = (vcount - 1U) * 2U;
        kind      = GE_BATCH_LINES;
        break;
    case GE_PRIM_POINTS:
        add_verts = vcount;
        add_idxs  = vcount;
        kind      = GE_BATCH_POINTS;
        break;
    default:
        return;
    }

    if (add_verts == 0U || add_idxs == 0U)
        return;

    /* Always break batch when vertex-color or vertex-alpha presence changes (keeps const_alpha_val exact!) */
    int vcol_mismatch = (c->batch_has_vcol != has_vcol) || (c->batch_has_valpha != has_valpha);

    /* Fast batched path: write directly into write-combining GPU vertex/index pools */
    if (add_verts <= GE_BATCH_MAX_VERTS && add_idxs <= GE_BATCH_MAX_IDXS &&
        c->vtx_pool != NULL && c->idx_pool != NULL) {
        /*
         * Flush asynchronously (zero drain!) if switching batch kind or if appending a
         * non-RECT draw onto an active worker-written batch so Core 2 always writes to
         * an exclusive 32B-aligned WC slice without ever stalling on geVjobDrain/geSubmitDrain!
         */
        if (c->batch_active &&
            (c->batch_kind != kind || c->batch_through != through || vcol_mismatch ||
             c->batch_writer == 1U || c->batch_flip != 0U ||
             c->batch_vtx_count + add_verts > GE_BATCH_MAX_VERTS ||
             c->batch_idx_count + add_idxs  > GE_BATCH_MAX_IDXS)) {
            c->last_flush_op = 0xF0U;
            geParserFlushBatch(c);
        }

        if (!c->batch_active && !ge_batch_open(c, kind, through, has_vcol, has_valpha))
            return;
        c->batch_writer = 2U;
        c->c2_wc_dirty  = 1U;

        uint32_t  base = c->batch_vtx_count;
        GeVertex *vw   = c->batch_gpu_v + base;
        uint16_t *iw   = c->batch_gpu_i + c->batch_idx_count;

        if (prim_type == GE_PRIM_RECTANGLES) {
            uint32_t quads = vcount >> 1;

            for (uint32_t q = 0; q < quads; ++q) {
                const GeVertex *v0 = &src_verts[q * 2U + 0U];
                const GeVertex *v1 = &src_verts[q * 2U + 1U];
                uint32_t lb = q * 4U;
                uint32_t gb = base + lb;
                GeVertex qv;

                qv = *v1;
                qv.pos[0] = v0->pos[0]; qv.pos[1] = v0->pos[1];
                qv.uv[0]  = v0->uv[0];  qv.uv[1]  = v0->uv[1];
                ge_copy_vert_wc(&vw[lb + 0U], &qv);

                qv = *v1;
                qv.pos[0] = v1->pos[0]; qv.pos[1] = v0->pos[1];
                qv.uv[0]  = v1->uv[0];  qv.uv[1]  = v0->uv[1];
                ge_copy_vert_wc(&vw[lb + 1U], &qv);

                qv = *v1;
                qv.pos[0] = v0->pos[0]; qv.pos[1] = v1->pos[1];
                qv.uv[0]  = v0->uv[0];  qv.uv[1]  = v1->uv[1];
                ge_copy_vert_wc(&vw[lb + 2U], &qv);

                ge_copy_vert_wc(&vw[lb + 3U], v1);

                iw[q * 6U + 0U] = (uint16_t)(gb + 0U);
                iw[q * 6U + 1U] = (uint16_t)(gb + 1U);
                iw[q * 6U + 2U] = (uint16_t)(gb + 2U);
                iw[q * 6U + 3U] = (uint16_t)(gb + 2U);
                iw[q * 6U + 4U] = (uint16_t)(gb + 1U);
                iw[q * 6U + 5U] = (uint16_t)(gb + 3U);
            }
        } else {
            sceClibMemcpy(vw, src_verts, add_verts * sizeof(GeVertex));
            emit_nonidx_indices(iw, prim_type, vcount, base, add_idxs);
        }

        c->batch_vtx_count += add_verts;
        c->batch_idx_count += add_idxs;
        return;
    }

    /* Oversized single draw (> 4096 verts): flush active batch and submit directly */
    geParserFlushBatch(c);
    if (vcount > 65535U) vcount = 65535U;

    uint32_t est_vbytes = (prim_type == GE_PRIM_RECTANGLES) ? ((vcount * 2U) * sizeof(GeVertex))
                                                            : (vcount * sizeof(GeVertex));
    uint32_t est_ibytes = (prim_type == GE_PRIM_RECTANGLES) ? ((vcount * 3U) * sizeof(uint16_t))
                        : (prim_type == GE_PRIM_LINE_STRIP) ? ((vcount * 2U) * sizeof(uint16_t))
                                                            : 0U;
    geEnsureRingSpace(c, est_vbytes + 256U, est_ibytes + 256U);

    GeVertex           *gpu_v    = NULL;
    const uint16_t     *draw_i   = NULL;
    uint32_t            i_count  = 0;
    SceGxmPrimitiveType gxm_prim = SCE_GXM_PRIMITIVE_TRIANGLES;

    if (prim_type == GE_PRIM_RECTANGLES) {
        uint32_t quads = vcount >> 1;
        if (quads > 16000U) quads = 16000U;
        gpu_v           = (GeVertex *)geAllocVerts(c, quads * 4U * sizeof(GeVertex));
        uint16_t *gpu_i = (uint16_t *)geAllocIndices(c, quads * 6U * sizeof(uint16_t));
        if (!gpu_v || !gpu_i) return;
        for (uint32_t q = 0; q < quads; ++q) {
            const GeVertex *v0 = &src_verts[q * 2U + 0U];
            const GeVertex *v1 = &src_verts[q * 2U + 1U];
            uint32_t b = q * 4U;
            GeVertex qv;
            qv = *v1; qv.pos[0] = v0->pos[0]; qv.pos[1] = v0->pos[1]; qv.uv[0] = v0->uv[0]; qv.uv[1] = v0->uv[1];
            ge_copy_vert_wc(&gpu_v[b + 0U], &qv);
            qv = *v1; qv.pos[0] = v1->pos[0]; qv.pos[1] = v0->pos[1]; qv.uv[0] = v1->uv[0]; qv.uv[1] = v0->uv[1];
            ge_copy_vert_wc(&gpu_v[b + 1U], &qv);
            qv = *v1; qv.pos[0] = v0->pos[0]; qv.pos[1] = v1->pos[1]; qv.uv[0] = v0->uv[0]; qv.uv[1] = v1->uv[1];
            ge_copy_vert_wc(&gpu_v[b + 2U], &qv);
            ge_copy_vert_wc(&gpu_v[b + 3U], v1);
            gpu_i[q * 6U + 0U] = (uint16_t)(b + 0U); gpu_i[q * 6U + 1U] = (uint16_t)(b + 1U); gpu_i[q * 6U + 2U] = (uint16_t)(b + 2U);
            gpu_i[q * 6U + 3U] = (uint16_t)(b + 2U); gpu_i[q * 6U + 4U] = (uint16_t)(b + 1U); gpu_i[q * 6U + 5U] = (uint16_t)(b + 3U);
        }
        draw_i   = gpu_i;
        i_count  = quads * 6U;
        gxm_prim = SCE_GXM_PRIMITIVE_TRIANGLES;
    } else if (prim_type == GE_PRIM_LINE_STRIP) {
        if (vcount > 32000U) vcount = 32000U;
        uint32_t segs   = vcount - 1U;
        gpu_v           = (GeVertex *)geAllocVerts(c, vcount * sizeof(GeVertex));
        uint16_t *gpu_i = (uint16_t *)geAllocIndices(c, segs * 2U * sizeof(uint16_t));
        if (!gpu_v || !gpu_i) return;
        sceClibMemcpy(gpu_v, src_verts, vcount * sizeof(GeVertex));
        for (uint32_t s = 0; s < segs; ++s) {
            gpu_i[s * 2U + 0U] = (uint16_t)s;
            gpu_i[s * 2U + 1U] = (uint16_t)(s + 1U);
        }
        draw_i   = gpu_i;
        i_count  = segs * 2U;
        gxm_prim = SCE_GXM_PRIMITIVE_LINES;
    } else {
        gpu_v = (GeVertex *)geAllocVerts(c, vcount * sizeof(GeVertex));
        if (!gpu_v || !c->id_idx_buf) return;
        sceClibMemcpy(gpu_v, src_verts, vcount * sizeof(GeVertex));
        draw_i  = c->id_idx_buf;
        i_count = vcount;
        switch (prim_type) {
            case GE_PRIM_POINTS:         gxm_prim = SCE_GXM_PRIMITIVE_POINTS;         break;
            case GE_PRIM_LINES:          gxm_prim = SCE_GXM_PRIMITIVE_LINES;          break;
            case GE_PRIM_TRIANGLE_STRIP: gxm_prim = SCE_GXM_PRIMITIVE_TRIANGLE_STRIP; break;
            case GE_PRIM_TRIANGLE_FAN:   gxm_prim = SCE_GXM_PRIMITIVE_TRIANGLE_FAN;   break;
            default:                     gxm_prim = SCE_GXM_PRIMITIVE_TRIANGLES;      break;
        }
    }

    c->c2_wc_dirty = 1U;
    if (c->sub_active && c->sub_ring != NULL) {
        if (__builtin_expect(c->ge.tex_flush_pending != 0U, 0))
            ge_commit_pending_tflush(c);
        if (__builtin_expect(c->ge.clut_pend_load != 0U, 0))
            ge_commit_pending_clut_if_indexed(c);
        ge_submit_enqueue_draw(c, &c->ge, gxm_prim, (prim_type == GE_PRIM_RECTANGLES),
                               gpu_v, draw_i, i_count, through, has_vcol, has_valpha, 0U);
    } else {
        __asm__ volatile("dsb sy" ::: "memory");
        c->c2_wc_dirty = 0U;
        ge_prepare_vram_textures(c, &c->ge);
        submit_gpu_draw(c, &c->ge, gxm_prim, (prim_type == GE_PRIM_RECTANGLES),
                        gpu_v, draw_i, i_count, through, has_vcol, has_valpha, 0U, NULL);
    }
}

/*
 * True Indexed Batched Index Emitter:
 * Emits remapped 16-bit indices directly into write-combining batch_gpu_i.
 */
static inline uint16_t ge_fetch_remap_idx(const uint8_t *idx_src, int idx8, uint32_t pos,
                                          uint32_t min_vi, uint32_t unique_vcount, uint32_t base)
{
    uint32_t raw = idx8 ? (uint32_t)idx_src[pos] : (uint32_t)ge_read_u16(idx_src + pos * 2U);
    uint32_t lv  = (raw >= min_vi && (raw - min_vi) < unique_vcount) ? (raw - min_vi) : 0U;
    return (uint16_t)(base + lv);
}

static void emit_indexed_indices(uint16_t * restrict iw, uint32_t prim_type,
                                 const uint8_t * restrict idx_src, int idx8,
                                 uint32_t idx_count, uint32_t add_idxs,
                                 uint32_t min_vi, uint32_t unique_vcount, uint32_t base)
{
    if (prim_type == GE_PRIM_TRIANGLE_STRIP) {
        uint32_t tris = idx_count - 2U;
        for (uint32_t t = 0; t < tris; ++t, iw += 3U) {
            uint16_t i0 = ge_fetch_remap_idx(idx_src, idx8, t + 0U, min_vi, unique_vcount, base);
            uint16_t i1 = ge_fetch_remap_idx(idx_src, idx8, t + 1U, min_vi, unique_vcount, base);
            uint16_t i2 = ge_fetch_remap_idx(idx_src, idx8, t + 2U, min_vi, unique_vcount, base);
            if ((t & 1U) == 0U) {
                iw[0] = i0;
                iw[1] = i1;
                iw[2] = i2;
            } else {
                iw[0] = i1;
                iw[1] = i0;
                iw[2] = i2;
            }
        }
    } else if (prim_type == GE_PRIM_TRIANGLE_FAN) {
        uint32_t tris = idx_count - 2U;
        uint16_t i0   = ge_fetch_remap_idx(idx_src, idx8, 0U, min_vi, unique_vcount, base);
        for (uint32_t t = 0; t < tris; ++t, iw += 3U) {
            iw[0] = i0;
            iw[1] = ge_fetch_remap_idx(idx_src, idx8, t + 1U, min_vi, unique_vcount, base);
            iw[2] = ge_fetch_remap_idx(idx_src, idx8, t + 2U, min_vi, unique_vcount, base);
        }
    } else if (prim_type == GE_PRIM_LINE_STRIP) {
        uint32_t segs = idx_count - 1U;
        for (uint32_t s = 0; s < segs; ++s, iw += 2U) {
            iw[0] = ge_fetch_remap_idx(idx_src, idx8, s,      min_vi, unique_vcount, base);
            iw[1] = ge_fetch_remap_idx(idx_src, idx8, s + 1U, min_vi, unique_vcount, base);
        }
    } else {
        /* TRIANGLES / LINES / POINTS */
        if (idx8) {
            for (uint32_t k = 0; k < add_idxs; ++k) {
                uint32_t raw = (uint32_t)idx_src[k];
                uint32_t lv  = (raw >= min_vi && (raw - min_vi) < unique_vcount) ? (raw - min_vi) : 0U;
                iw[k] = (uint16_t)(base + lv);
            }
        } else if (min_vi == 0U) {
            const uint16_t *i16 = (const uint16_t *)idx_src;
            for (uint32_t k = 0; k < add_idxs; ++k) {
                uint32_t raw = (uint32_t)i16[k];
                iw[k] = (uint16_t)(base + ((raw < unique_vcount) ? raw : 0U));
            }
        } else {
            for (uint32_t k = 0; k < add_idxs; ++k) {
                uint32_t raw = (uint32_t)ge_read_u16(idx_src + k * 2U);
                uint32_t lv  = (raw >= min_vi && (raw - min_vi) < unique_vcount) ? (raw - min_vi) : 0U;
                iw[k] = (uint16_t)(base + lv);
            }
        }
    }
}

/* ---- PRIM / BEZIER / SPLINE / BBOX Handlers ---- */

static int ensure_scratch_verts(GxmGeCtx *c, uint32_t count)
{
    if (count <= c->scratch_verts_cap)
        return 1;
    uint32_t cap = ge_align_up(count, 1024U);
    GeVertex *nv = (GeVertex *)realloc(c->scratch_verts, cap * sizeof(GeVertex));
    if (!nv)
        return 0;
    c->scratch_verts     = nv;
    c->scratch_verts_cap = cap;
    return 1;
}

static uint8_t *ensure_raw_buf(uint8_t **buf, uint32_t *cap, uint32_t need)
{
    if (need <= *cap && *buf != NULL)
        return *buf;
    uint32_t ncap = ge_align_up(need, 16384U);
    uint8_t *nb   = (uint8_t *)realloc(*buf, ncap);
    if (!nb)
        return NULL;
    *buf = nb;
    *cap = ncap;
    return nb;
}

/* ---- ARM NEON SIMD Helpers for Vertex Decoding & Bone Skinning ---- */

static inline void ge_neon_load_bone(const float *m,
                                     float32x4_t *c0, float32x4_t *c1,
                                     float32x4_t *c2, float32x4_t *c3)
{
    /* Safe for bone[0..7]: GeState.bone_pad guards the 4th lane of bone[7][9] */
    *c0 = vld1q_f32(&m[0]);
    *c1 = vld1q_f32(&m[3]);
    *c2 = vld1q_f32(&m[6]);
    *c3 = vld1q_f32(&m[9]);
}

static inline float32x4_t ge_neon_load_f3(const float *p, int safe_extra)
{
    if (__builtin_expect(safe_extra, 1))
        return vld1q_f32(p);
    return vcombine_f32(vld1_f32(p), vld1_dup_f32(&p[2]));
}

static inline float32x4_t ge_neon_load_s16x3(const uint8_t *p, int safe_extra, float32x4_t vscale)
{
    int16x4_t v16;
    if (__builtin_expect(safe_extra, 1)) {
        v16 = vld1_s16((const int16_t *)p);
    } else {
        int16_t tmp[4];
        tmp[0] = ge_read_s16(p + 0U);
        tmp[1] = ge_read_s16(p + 2U);
        tmp[2] = ge_read_s16(p + 4U);
        tmp[3] = 0;
        v16 = vld1_s16(tmp);
    }
    return vmulq_f32(vcvtq_f32_s32(vmovl_s16(v16)), vscale);
}

static inline float32x4_t ge_neon_load_s8x3(const uint8_t *p, float32x4_t vscale)
{
    /* Safe in every PSP vertex: nrm is always followed by >= 6 bytes of pos */
    int8x8_t  v8  = vld1_s8((const int8_t *)p);
    int16x4_t v16 = vget_low_s16(vmovl_s8(v8));
    return vmulq_f32(vcvtq_f32_s32(vmovl_s16(v16)), vscale);
}

static inline void ge_neon_store_f3(float out[3], float32x4_t v)
{
    vst1_f32(&out[0], vget_low_f32(v));
    out[2] = vgetq_lane_f32(v, 2);
}

/* ---- Shared Sequential Vertex Decoder (used by non-indexed & true indexed paths) ---- */

static __attribute__((noinline)) void decode_vertex_range(
    const GeState * restrict ge,
    const GeVtypeLayout * restrict lp,
    const uint8_t * restrict src_base,
    uint32_t vcount, uint32_t cnt,
    uint32_t def_col, int rev_nrm, int need_nrm,
    float us, float vs, float uo, float vo, int uv_id,
    GeVertex * restrict dst_out)
{
    uint32_t wgt_fmt = lp->wgt_fmt;
    uint32_t pos_fmt = lp->pos_fmt;
    uint32_t tex_fmt = lp->tex_fmt;
    uint32_t col_fmt = lp->col_fmt;
    uint32_t nrm_fmt = lp->nrm_fmt;

    if (lp->mrp_cnt == 1U && !lp->through &&
        wgt_fmt == 3U && pos_fmt == 3U &&
        (tex_fmt == 0U || tex_fmt == 3U) &&
        (col_fmt == 0U || col_fmt == 7U) &&
        (nrm_fmt == 0U || nrm_fmt == 3U) &&
        ((uintptr_t)src_base & 3U) == 0U && vcount <= cnt) {
        /* Fast Path 1: NEON SIMD float 1..8 bone skinned 3D (Nanoha characters! Zero ARM<->NEON stalls) */
        uint32_t     wcnt    = lp->wgt_cnt;
        uint32_t     fstep   = lp->stride  >> 2;
        uint32_t     o_tex   = lp->off_tex >> 2;
        uint32_t     o_col   = lp->off_col >> 2;
        uint32_t     o_nrm   = lp->off_nrm >> 2;
        uint32_t     o_pos   = lp->off_pos >> 2;
        int          has_tex = (tex_fmt == 3U);
        int          has_col = (col_fmt == 7U);
        int          has_nrm = (nrm_fmt == 3U) && need_nrm;
        const float *fp      = (const float *)src_base;
        GeVertex    *dst     = dst_out;
        float32x2_t  v_uvsc  = { us, vs };
        float32x2_t  v_uvo   = { uo, vo };

        if (!has_nrm) {
            uint32x2_t v_nrm_h0 = ge_default_nrm_f16();

            for (uint32_t i = 0; i < vcount; ++i, fp += fstep, ++dst) {
                if (i + 2U < vcount)
                    __builtin_prefetch(fp + fstep * 2U, 0, 0);

                float32x2_t vuv = has_tex
                                ? (uv_id ? vld1_f32(&fp[o_tex])
                                         : vmla_f32(v_uvo, vld1_f32(&fp[o_tex]), v_uvsc))
                                : v_uvo;
                float32x4_t vp   = ge_neon_load_f3(&fp[o_pos], (i + 1U) < vcount);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vphi = vget_high_f32(vp);
                float32x4_t vpos = vdupq_n_f32(0.0f);

                const uint32_t *wu = (const uint32_t *)fp;
                for (uint32_t b = 0; b < wcnt; ++b) {
                    if ((wu[b] & 0x7FFFFFFFU) == 0U)
                        continue;
                    float32x2_t vw = vld1_dup_f32(&fp[b]);
                    float32x4_t c0, c1, c2, c3;
                    ge_neon_load_bone(ge->bone[b], &c0, &c1, &c2, &c3);
                    float32x4_t bp = vmlaq_lane_f32(c3, c0, vplo, 0);
                    bp = vmlaq_lane_f32(bp, c1, vplo, 1);
                    bp = vmlaq_lane_f32(bp, c2, vphi, 0);
                    vpos = vmlaq_lane_f32(vpos, bp, vw, 0);
                }

                uint32_t col = has_col ? wu[o_col] : def_col;
                ge_store_vert_unlit_wc(dst, vuv, col, v_nrm_h0, vpos);
            }
        } else {
            float32x4_t v_nsign = vdupq_n_f32(rev_nrm ? -1.0f : 1.0f);
            for (uint32_t i = 0; i < vcount; ++i, fp += fstep, ++dst) {
                if (i + 2U < vcount)
                    __builtin_prefetch(fp + fstep * 2U, 0, 0);

                float32x2_t vuv = has_tex
                                ? (uv_id ? vld1_f32(&fp[o_tex])
                                         : vmla_f32(v_uvo, vld1_f32(&fp[o_tex]), v_uvsc))
                                : v_uvo;
                const uint32_t *wu  = (const uint32_t *)fp;
                uint32_t        col = has_col ? wu[o_col] : def_col;

                float32x4_t vn   = vld1q_f32(&fp[o_nrm]);
                float32x4_t vp   = ge_neon_load_f3(&fp[o_pos], (i + 1U) < vcount);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vphi = vget_high_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);
                float32x2_t vnhi = vget_high_f32(vn);

                float32x4_t vpos = vdupq_n_f32(0.0f);
                float32x4_t vnrm = vdupq_n_f32(0.0f);
                for (uint32_t b = 0; b < wcnt; ++b) {
                    if ((wu[b] & 0x7FFFFFFFU) == 0U)
                        continue;
                    float32x2_t vw = vld1_dup_f32(&fp[b]);
                    float32x4_t c0, c1, c2, c3;
                    ge_neon_load_bone(ge->bone[b], &c0, &c1, &c2, &c3);
                    float32x4_t bp = vmlaq_lane_f32(c3, c0, vplo, 0);
                    bp = vmlaq_lane_f32(bp, c1, vplo, 1);
                    bp = vmlaq_lane_f32(bp, c2, vphi, 0);
                    vpos = vmlaq_lane_f32(vpos, bp, vw, 0);
                    float32x4_t bn = vmulq_lane_f32(c0, vnlo, 0);
                    bn = vmlaq_lane_f32(bn, c1, vnlo, 1);
                    bn = vmlaq_lane_f32(bn, c2, vnhi, 0);
                    vnrm = vmlaq_lane_f32(vnrm, bn, vw, 0);
                }
                if (rev_nrm)
                    vnrm = vmulq_f32(vnrm, v_nsign);
                ge_store_vert_lit_wc(dst, vuv, col, vnrm, vpos);
            }
        }
    } else if (lp->mrp_cnt == 1U && !lp->through &&
               wgt_fmt == 1U && (pos_fmt == 2U || pos_fmt == 3U) &&
               (col_fmt == 0U || col_fmt == 4U || col_fmt == 7U) && vcount <= cnt) {
        /* Fast Path 1c/1e: NEON SIMD 8-bit weighted 16-bit/float32 pos skinned 3D (Tekken 6 & LBP!) */
        uint32_t       wcnt  = lp->wgt_cnt;
        uint32_t       step  = lp->stride;
        uint32_t       o_tex = lp->off_tex;
        uint32_t       o_col = lp->off_col;
        uint32_t       o_nrm = lp->off_nrm;
        uint32_t       o_pos = lp->off_pos;
        uint32_t       tfmt  = tex_fmt;
        uint32_t       cfmt  = col_fmt;
        uint32_t       nfmt  = need_nrm ? nrm_fmt : 0U;
        int            p_f32 = (pos_fmt == 3U);
        float          uv_b  = (tfmt == 1U) ? (1.0f / 128.0f) : (1.0f / 32768.0f);
        float          u_sc  = uv_b * us;
        float          v_sc  = uv_b * vs;
        float          nsign = rev_nrm ? -1.0f : 1.0f;
        float          n_s   = nsign * ((nfmt == 1U) ? (1.0f / 128.0f) : (1.0f / 32768.0f));
        const uint8_t *p     = src_base;
        GeVertex      *dst   = dst_out;

        if (tfmt == 1U && nfmt == 1U && !p_f32 && cfmt == 0U) {
            /* Specialized NEON SIMD loop for u8-wgt + u8-UV + s8-nrm + s16-pos (00x321: 40% of Tekken 6!) */
            float32x4_t v_pscale = vdupq_n_f32(1.0f / 32768.0f);
            float32x4_t v_nscale = vdupq_n_f32(nsign * (1.0f / 128.0f));
            float32x2_t v_uvsc   = { u_sc, v_sc };
            float32x2_t v_uvo    = { uo, vo };

            if (wcnt == 1U) {
                float32x4_t c0, c1, c2, c3;
                ge_neon_load_bone(ge->bone[0], &c0, &c1, &c2, &c3);
                for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                    uint8x8_t   u8v  = vld1_u8(p + o_tex);
                    uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                    float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);

                    float32x4_t vp   = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                    float32x4_t vn   = ge_neon_load_s8x3(p + o_nrm, v_nscale);
                    float32x2_t vw   = vld1_dup_f32(&s_u8_div128[p[0]]);
                    float32x2_t vplo = vget_low_f32(vp);
                    float32x2_t vnlo = vget_low_f32(vn);

                    float32x4_t bp = vmlaq_lane_f32(c3, c0, vplo, 0);
                    bp = vmlaq_lane_f32(bp, c1, vplo, 1);
                    bp = vmlaq_lane_f32(bp, c2, vget_high_f32(vp), 0);
                    float32x4_t vpos = vmulq_lane_f32(bp, vw, 0);

                    float32x4_t bn = vmulq_lane_f32(c0, vnlo, 0);
                    bn = vmlaq_lane_f32(bn, c1, vnlo, 1);
                    bn = vmlaq_lane_f32(bn, c2, vget_high_f32(vn), 0);
                    float32x4_t vnrm = vmulq_lane_f32(bn, vw, 0);

                    ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
                }
            } else {
                for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                    uint8x8_t   u8v  = vld1_u8(p + o_tex);
                    uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                    float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);

                    float32x4_t vp   = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                    float32x4_t vn   = ge_neon_load_s8x3(p + o_nrm, v_nscale);
                    float32x2_t vplo = vget_low_f32(vp);
                    float32x2_t vphi = vget_high_f32(vp);
                    float32x2_t vnlo = vget_low_f32(vn);
                    float32x2_t vnhi = vget_high_f32(vn);

                    float32x4_t vpos = vdupq_n_f32(0.0f);
                    float32x4_t vnrm = vdupq_n_f32(0.0f);
                    for (uint32_t b = 0; b < wcnt; ++b) {
                        uint32_t wb = p[b];
                        if (wb == 0U)
                            continue;
                        float32x2_t vw = vld1_dup_f32(&s_u8_div128[wb]);
                        float32x4_t c0, c1, c2, c3;
                        ge_neon_load_bone(ge->bone[b], &c0, &c1, &c2, &c3);
                        float32x4_t bp = vmlaq_lane_f32(c3, c0, vplo, 0);
                        bp = vmlaq_lane_f32(bp, c1, vplo, 1);
                        bp = vmlaq_lane_f32(bp, c2, vphi, 0);
                        vpos = vmlaq_lane_f32(vpos, bp, vw, 0);
                        float32x4_t bn = vmulq_lane_f32(c0, vnlo, 0);
                        bn = vmlaq_lane_f32(bn, c1, vnlo, 1);
                        bn = vmlaq_lane_f32(bn, c2, vnhi, 0);
                        vnrm = vmlaq_lane_f32(vnrm, bn, vw, 0);
                    }
                    ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
                }
            }
        } else {
            /* General 8-bit weighted NEON skinned path (covers Tekken 6 00x33D & LBP!) */
            float32x4_t v_pscale = vdupq_n_f32(1.0f / 32768.0f);
            float32x4_t v_nscale = vdupq_n_f32(n_s);
            float32x4_t v_nrm0   = { 0.0f, 0.0f, 1.0f, 0.0f };

            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                float u, v;
                if (tfmt == 1U) {
                    u = (float)p[o_tex + 0U] * u_sc + uo;
                    v = (float)p[o_tex + 1U] * v_sc + vo;
                } else if (tfmt == 2U) {
                    u = (float)ge_read_u16(p + o_tex + 0U) * u_sc + uo;
                    v = (float)ge_read_u16(p + o_tex + 2U) * v_sc + vo;
                } else if (tfmt == 3U) {
                    u = ge_read_f32(p + o_tex + 0U) * us + uo;
                    v = ge_read_f32(p + o_tex + 4U) * vs + vo;
                } else {
                    u = uo;
                    v = vo;
                }
                float32x2_t vuv = { u, v };
                uint32_t    col = (cfmt == 7U) ? ge_read_u32(p + o_col)
                                : (cfmt == 4U) ? unpack_vtx_color(p + o_col, 4U)
                                               : def_col;

                float32x4_t vp;
                if (p_f32) {
                    float tmp_p[4] = {
                        ge_read_f32(p + o_pos + 0U),
                        ge_read_f32(p + o_pos + 4U),
                        ge_read_f32(p + o_pos + 8U),
                        0.0f
                    };
                    vp = vld1q_f32(tmp_p);
                } else {
                    vp = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                }
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vphi = vget_high_f32(vp);
                float32x4_t vpos = vdupq_n_f32(0.0f);

                if (nfmt != 0U) {
                    float32x4_t vn;
                    if (nfmt == 1U) {
                        vn = ge_neon_load_s8x3(p + o_nrm, v_nscale);
                    } else if (nfmt == 2U) {
                        vn = ge_neon_load_s16x3(p + o_nrm, 1, v_nscale);
                    } else {
                        float tmp_n[4] = {
                            ge_read_f32(p + o_nrm + 0U) * nsign,
                            ge_read_f32(p + o_nrm + 4U) * nsign,
                            ge_read_f32(p + o_nrm + 8U) * nsign,
                            0.0f
                        };
                        vn = vld1q_f32(tmp_n);
                    }
                    float32x2_t vnlo = vget_low_f32(vn);
                    float32x2_t vnhi = vget_high_f32(vn);
                    float32x4_t vnrm = vdupq_n_f32(0.0f);

                    for (uint32_t b = 0; b < wcnt; ++b) {
                        uint32_t wb = p[b];
                        if (wb == 0U)
                            continue;
                        float32x2_t vw = vld1_dup_f32(&s_u8_div128[wb]);
                        float32x4_t c0, c1, c2, c3;
                        ge_neon_load_bone(ge->bone[b], &c0, &c1, &c2, &c3);
                        float32x4_t bp = vmlaq_lane_f32(c3, c0, vplo, 0);
                        bp = vmlaq_lane_f32(bp, c1, vplo, 1);
                        bp = vmlaq_lane_f32(bp, c2, vphi, 0);
                        vpos = vmlaq_lane_f32(vpos, bp, vw, 0);
                        float32x4_t bn = vmulq_lane_f32(c0, vnlo, 0);
                        bn = vmlaq_lane_f32(bn, c1, vnlo, 1);
                        bn = vmlaq_lane_f32(bn, c2, vnhi, 0);
                        vnrm = vmlaq_lane_f32(vnrm, bn, vw, 0);
                    }
                    ge_store_vert_lit_wc(dst, vuv, col, vnrm, vpos);
                } else {
                    for (uint32_t b = 0; b < wcnt; ++b) {
                        uint32_t wb = p[b];
                        if (wb == 0U)
                            continue;
                        float32x2_t vw = vld1_dup_f32(&s_u8_div128[wb]);
                        float32x4_t c0, c1, c2, c3;
                        ge_neon_load_bone(ge->bone[b], &c0, &c1, &c2, &c3);
                        float32x4_t bp = vmlaq_lane_f32(c3, c0, vplo, 0);
                        bp = vmlaq_lane_f32(bp, c1, vplo, 1);
                        bp = vmlaq_lane_f32(bp, c2, vphi, 0);
                        vpos = vmlaq_lane_f32(vpos, bp, vw, 0);
                    }
                    ge_store_vert_lit_wc(dst, vuv, col, v_nrm0, vpos);
                }
            }
        }
    } else if (lp->mrp_cnt == 1U && !lp->through &&
               wgt_fmt == 0U && pos_fmt == 3U &&
               (tex_fmt == 0U || tex_fmt == 3U) &&
               (col_fmt == 0U || col_fmt == 7U) &&
               (nrm_fmt == 0U || nrm_fmt == 3U) &&
               ((uintptr_t)src_base & 3U) == 0U && vcount <= cnt) {
        /* Fast Path 2: Non-skinned all-float 3D (tex_fmt 0 or 3, strictly ascending WC stores!) */
        uint32_t     fstep   = lp->stride  >> 2;
        uint32_t     o_tex   = lp->off_tex >> 2;
        uint32_t     o_col   = lp->off_col >> 2;
        uint32_t     o_nrm   = lp->off_nrm >> 2;
        uint32_t     o_pos   = lp->off_pos >> 2;
        int          has_tex = (tex_fmt == 3U);
        int          has_col = (col_fmt == 7U);
        int          has_nrm = (nrm_fmt == 3U) && need_nrm;
        const float *fp      = (const float *)src_base;
        GeVertex    *dst     = dst_out;
        float32x2_t  v_uvsc  = { us, vs };
        float32x2_t  v_uvo   = { uo, vo };

        if (has_tex && !has_col && !has_nrm) {
            uint32x2_t v_nrm_h0 = ge_default_nrm_f16();

            if (uv_id) {
                for (uint32_t i = 0; i < vcount; ++i, fp += fstep, ++dst) {
                    if (i + 2U < vcount)
                        __builtin_prefetch(fp + fstep * 2U, 0, 0);
                    float32x2_t vuv  = vld1_f32(&fp[o_tex]);
                    float32x4_t vpos = ge_neon_load_f3(&fp[o_pos], (i + 1U) < vcount);
                    ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vpos);
                }
            } else {
                for (uint32_t i = 0; i < vcount; ++i, fp += fstep, ++dst) {
                    if (i + 2U < vcount)
                        __builtin_prefetch(fp + fstep * 2U, 0, 0);
                    float32x2_t vuv  = vmla_f32(v_uvo, vld1_f32(&fp[o_tex]), v_uvsc);
                    float32x4_t vpos = ge_neon_load_f3(&fp[o_pos], (i + 1U) < vcount);
                    ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vpos);
                }
            }
        } else {
            float32x4_t v_nsign  = vdupq_n_f32(rev_nrm ? -1.0f : 1.0f);
            uint32x2_t  v_nrm_h0 = ge_default_nrm_f16();

            for (uint32_t i = 0; i < vcount; ++i, fp += fstep, ++dst) {
                if (i + 2U < vcount)
                    __builtin_prefetch(fp + fstep * 2U, 0, 0);
                float32x2_t vuv = has_tex
                                ? (uv_id ? vld1_f32(&fp[o_tex])
                                         : vmla_f32(v_uvo, vld1_f32(&fp[o_tex]), v_uvsc))
                                : v_uvo;
                uint32_t    col  = has_col ? ((const uint32_t *)fp)[o_col] : def_col;
                float32x4_t vpos = ge_neon_load_f3(&fp[o_pos], (i + 1U) < vcount);

                if (has_nrm) {
                    float32x4_t vn = rev_nrm ? vmulq_f32(vld1q_f32(&fp[o_nrm]), v_nsign)
                                             : vld1q_f32(&fp[o_nrm]);
                    ge_store_vert_lit_wc(dst, vuv, col, vn, vpos);
                } else {
                    ge_store_vert_unlit_wc(dst, vuv, col, v_nrm_h0, vpos);
                }
            }
        }
    } else if (lp->mrp_cnt == 1U && wgt_fmt == 0U &&
               (pos_fmt == 2U || pos_fmt == 3U) && vcount <= cnt) {
        /* Fast Path 2c/3: Non-skinned 16-bit or float32 pos (3D & THROUGH, mixed UV/NRM/COL) */
        uint32_t       step  = lp->stride;
        uint32_t       o_tex = lp->off_tex;
        uint32_t       o_col = lp->off_col;
        uint32_t       o_nrm = lp->off_nrm;
        uint32_t       o_pos = lp->off_pos;
        uint32_t       tfmt  = tex_fmt;
        uint32_t       cfmt  = col_fmt;
        uint32_t       nfmt  = need_nrm ? nrm_fmt : 0U;
        int            thr   = (int)lp->through;
        int            p_f32 = (pos_fmt == 3U);
        float          uv_b  = thr ? 1.0f : ((tfmt == 1U) ? (1.0f / 128.0f) : (1.0f / 32768.0f));
        float          u_sc  = uv_b * us;
        float          v_sc  = uv_b * vs;
        float          n_s   = (rev_nrm ? -1.0f : 1.0f) * ((nfmt == 1U) ? (1.0f / 128.0f) : (1.0f / 32768.0f));
        const uint8_t *p     = src_base;
        GeVertex      *dst   = dst_out;

        if (tfmt == 1U && nfmt == 0U && !p_f32 && !thr && cfmt == 4U) {
            /* NEON SIMD branchless loop for u8-UV + RGB565 + s16-pos (000111: Tekken 6 stage!) */
            float32x4_t v_pscale = vdupq_n_f32(1.0f / 32768.0f);
            float32x2_t v_uvsc   = { u_sc, v_sc };
            float32x2_t v_uvo    = { uo, vo };
            uint32x2_t  v_nrm_h0 = ge_default_nrm_f16();

            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                uint8x8_t   u8v = vld1_u8(p + o_tex);
                uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);

                uint32_t cv  = ge_read_u16(p + o_col);
                uint32_t r   = cv & 0x1FU;
                uint32_t g   = (cv >> 5) & 0x3FU;
                uint32_t b   = (cv >> 11) & 0x1FU;
                uint32_t col = 0xFF000000U | (((b << 3) | (b >> 2)) << 16)
                             | (((g << 2) | (g >> 4)) << 8) | ((r << 3) | (r >> 2));
                float32x4_t vp = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);

                ge_store_vert_unlit_wc(dst, vuv, col, v_nrm_h0, vp);
            }
        } else if (tfmt == 1U && nfmt == 0U && !p_f32 && !thr && cfmt == 0U) {
            /* NEON SIMD branchless loop for u8-UV + default col + s16-pos (000101) */
            float32x4_t v_pscale = vdupq_n_f32(1.0f / 32768.0f);
            float32x2_t v_uvsc   = { u_sc, v_sc };
            float32x2_t v_uvo    = { uo, vo };
            uint32x2_t  v_nrm_h0 = ge_default_nrm_f16();

            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                uint8x8_t   u8v = vld1_u8(p + o_tex);
                uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
                float32x4_t vp  = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vp);
            }
        } else {
            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                GeRawVert tmp;
                if (tfmt == 2U) {
                    tmp.uv[0] = (float)ge_read_u16(p + o_tex + 0U) * u_sc + uo;
                    tmp.uv[1] = (float)ge_read_u16(p + o_tex + 2U) * v_sc + vo;
                } else if (tfmt == 1U) {
                    tmp.uv[0] = (float)p[o_tex + 0U] * u_sc + uo;
                    tmp.uv[1] = (float)p[o_tex + 1U] * v_sc + vo;
                } else if (tfmt == 3U) {
                    tmp.uv[0] = ge_read_f32(p + o_tex + 0U) * us + uo;
                    tmp.uv[1] = ge_read_f32(p + o_tex + 4U) * vs + vo;
                } else {
                    tmp.uv[0] = uo;
                    tmp.uv[1] = vo;
                }

                tmp.col = (cfmt >= 4U) ? unpack_vtx_color(p + o_col, cfmt) : def_col;

                if (nfmt == 2U) {
                    tmp.nrm[0] = (float)ge_read_s16(p + o_nrm + 0U) * n_s;
                    tmp.nrm[1] = (float)ge_read_s16(p + o_nrm + 2U) * n_s;
                    tmp.nrm[2] = (float)ge_read_s16(p + o_nrm + 4U) * n_s;
                } else if (nfmt == 1U) {
                    const int8_t *n = (const int8_t *)(p + o_nrm);
                    tmp.nrm[0] = (float)n[0] * n_s;
                    tmp.nrm[1] = (float)n[1] * n_s;
                    tmp.nrm[2] = (float)n[2] * n_s;
                } else if (nfmt == 3U) {
                    float ns = rev_nrm ? -1.0f : 1.0f;
                    tmp.nrm[0] = ge_read_f32(p + o_nrm + 0U) * ns;
                    tmp.nrm[1] = ge_read_f32(p + o_nrm + 4U) * ns;
                    tmp.nrm[2] = ge_read_f32(p + o_nrm + 8U) * ns;
                } else {
                    tmp.nrm[0] = 0.0f;
                    tmp.nrm[1] = 0.0f;
                    tmp.nrm[2] = 0.0f;
                }

                if (p_f32) {
                    tmp.pos[0] = ge_read_f32(p + o_pos + 0U);
                    tmp.pos[1] = ge_read_f32(p + o_pos + 4U);
                    tmp.pos[2] = ge_read_f32(p + o_pos + 8U);
                } else if (thr) {
                    tmp.pos[0] = (float)ge_read_s16(p + o_pos + 0U);
                    tmp.pos[1] = (float)ge_read_s16(p + o_pos + 2U);
                    tmp.pos[2] = (float)ge_read_u16(p + o_pos + 4U);
                } else {
                    tmp.pos[0] = (float)ge_read_s16(p + o_pos + 0U) * (1.0f / 32768.0f);
                    tmp.pos[1] = (float)ge_read_s16(p + o_pos + 2U) * (1.0f / 32768.0f);
                    tmp.pos[2] = (float)ge_read_s16(p + o_pos + 4U) * (1.0f / 32768.0f);
                }

                ge_pack_raw_vert_wc(dst, &tmp);
            }
        }
    } else {
        for (uint32_t i = 0; i < vcount; ++i) {
            uint32_t vi = (i < cnt) ? i : 0U;
            decode_vertex_full(ge, src_base, lp, vi, def_col, rev_nrm, need_nrm, &dst_out[i]);
        }
    }
}

/* Out-of-line indexed primitive handler (decodes directly into write-combining GPU rings!) */
static __attribute__((noinline)) void handle_prim_indexed(
    GxmGeCtx *c, const GeVtypeLayout *lp, uint32_t arg, uint32_t iaddr)
{
    int      prof   = c->profile_this_frame;
    uint64_t tv0    = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    uint32_t ptype  = (arg >> 16) & 7U;
    uint32_t vcount = arg & 0xFFFFU;
    GeState *ge     = &c->ge;
    if (__builtin_expect(lp->need_bmask != 0U && ge->bone_in_vjob_mask != 0U, 0))
        ge_materialize_bones(c);
    uint32_t vaddr      = ge->vaddr;
    uint32_t vtx_step   = lp->vtx_step;
    int      has_vcol   = (lp->col_fmt >= 4U) ? 1 : 0;
    int      has_valpha = ge_valpha_class(lp);
    uint32_t def_col    = ((ge->regs[GE_CMD_AMA] & 0xFFU) << 24)
                        | (ge->regs[GE_CMD_AMC] & 0x00FFFFFFU);
    int      rev_nrm    = (ge->regs[GE_CMD_RNORM] & 1U) != 0;
    uint32_t tmap_r     = ge->regs[GE_CMD_TMAP];
    uint32_t tmap_m     = tmap_r & 3U;
    int      need_nrm   = ((ge->regs[GE_CMD_LTE] & 1U) != 0) || tmap_m == 2U ||
                          (tmap_m == 1U && ((tmap_r >> 8) & 3U) >= 2U);
    int      uv_xform   = (!lp->through && (ge->regs[GE_CMD_TMAP] & 3U) == 0U);
    int      uv_id      = (!uv_xform || ge->uv_id);
    float    us         = uv_id ? 1.0f : ge->uscale;
    float    vs         = uv_id ? 1.0f : ge->vscale;
    float    uo         = uv_id ? 0.0f : ge->uoffset;
    float    vo         = uv_id ? 0.0f : ge->voffset;
    uint32_t idx_bytes  = vcount * ((lp->idx_fmt == 1U) ? 1U : 2U);
    uint32_t iram_avail = 0U;
    const uint8_t *iptr = (const uint8_t *)gePspDataPtr(c, iaddr, idx_bytes, &iram_avail);
    if (!iptr || idx_bytes > iram_avail) {
        c->frame_dropped_prims++;
        geTelemRecordAnom(c, "DROP_IDX iaddr=0x%08X vcnt=%u bytes=%u avail=%u",
                          (unsigned)iaddr, (unsigned)vcount, (unsigned)idx_bytes, (unsigned)iram_avail);
        return;
    }

    const uint8_t *idx_src = iptr;
    int idx_cached = (ge_is_psp_ram(iaddr) && c->ram_cached_ok) ||
                     (ge_is_psp_vram(iaddr) && c->vram_shadow != NULL);
    if (!idx_cached) {
        uint8_t *cached_i = ensure_raw_buf(&c->raw_idx_buf, &c->raw_idx_cap, idx_bytes);
        if (cached_i) {
            sceClibMemcpy(cached_i, iptr, idx_bytes);
            idx_src = cached_i;
        }
    }

    int      idx8   = (lp->idx_fmt == 1U);
    uint32_t min_vi = 0xFFFFFFFFU, max_vi = 0U;
    if (idx8) {
        for (uint32_t i = 0; i < vcount; ++i) {
            uint32_t vi = (uint32_t)idx_src[i];
            if (vi < min_vi) min_vi = vi;
            if (vi > max_vi) max_vi = vi;
        }
    } else {
        for (uint32_t i = 0; i < vcount; ++i) {
            uint32_t vi = (uint32_t)ge_read_u16(idx_src + i * 2U);
            if (vi < min_vi) min_vi = vi;
            if (vi > max_vi) max_vi = vi;
        }
    }

    uint32_t req_vbytes = (min_vi <= max_vi) ? ((max_vi + 1U) * vtx_step) : vtx_step;
    uint32_t vram_avail = 0U;
    const uint8_t *vptr = (const uint8_t *)gePspDataPtr(c, vaddr, req_vbytes, &vram_avail);
    uint32_t max_vidx   = (vptr && vtx_step > 0U)
                        ? ((req_vbytes <= vram_avail) ? (max_vi + 1U) : (vram_avail / vtx_step))
                        : 0U;
    if (!vptr || max_vidx == 0U) {
        c->frame_dropped_prims++;
        geTelemRecordAnom(c, "DROP_IVTX vaddr=0x%08X max_vi=%u step=%u avail=%u",
                          (unsigned)vaddr, (unsigned)max_vi, (unsigned)vtx_step, (unsigned)vram_avail);
        return;
    }
    if (max_vi >= max_vidx)
        max_vi = max_vidx - 1U;
    if (min_vi > max_vi)
        min_vi = 0U;

    uint32_t span       = max_vi - min_vi + 1U;
    uint32_t span_bytes = span * vtx_step;

    uint32_t kind     = GE_BATCH_TRIS;
    uint32_t add_idxs = 0U;
    switch (ptype) {
    case GE_PRIM_TRIANGLES:
        add_idxs = (vcount / 3U) * 3U;
        kind     = GE_BATCH_TRIS;
        break;
    case GE_PRIM_TRIANGLE_STRIP:
    case GE_PRIM_TRIANGLE_FAN:
        if (vcount >= 3U)
            add_idxs = (vcount - 2U) * 3U;
        kind = GE_BATCH_TRIS;
        break;
    case GE_PRIM_LINES:
        add_idxs = vcount & ~1U;
        kind     = GE_BATCH_LINES;
        break;
    case GE_PRIM_LINE_STRIP:
        if (vcount >= 2U)
            add_idxs = (vcount - 1U) * 2U;
        kind = GE_BATCH_LINES;
        break;
    case GE_PRIM_POINTS:
        add_idxs = vcount;
        kind     = GE_BATCH_POINTS;
        break;
    default:
        break;
    }

    if (ptype != GE_PRIM_RECTANGLES && !(ge->regs[GE_CMD_CMODE] & 1U) &&
        add_idxs > 0U && add_idxs <= GE_BATCH_MAX_IDXS &&
        c->vtx_pool != NULL && c->idx_pool != NULL) {
        int thr = (int)lp->through;
        if (span <= vcount && span <= GE_BATCH_MAX_VERTS && span_bytes <= 256U * 1024U) {
            const uint8_t *src_span = vptr + min_vi * vtx_step;
            int vtx_cached = (ge_is_psp_ram(vaddr) && c->ram_cached_ok) ||
                             (ge_is_psp_vram(vaddr) && c->vram_shadow != NULL);
            if (!vtx_cached) {
                uint8_t *cached_v = ensure_raw_buf(&c->raw_vtx_buf, &c->raw_vtx_cap, span_bytes);
                if (cached_v) {
                    sceClibMemcpy(cached_v, src_span, span_bytes);
                    src_span = cached_v;
                }
            }

            if (c->batch_active &&
                (c->batch_kind != kind || c->batch_through != thr ||
                 c->batch_has_vcol != has_vcol || c->batch_has_valpha != has_valpha ||
                 c->batch_writer == 1U || c->batch_flip != 0U ||
                 c->batch_vtx_count + span     > GE_BATCH_MAX_VERTS ||
                 c->batch_idx_count + add_idxs > GE_BATCH_MAX_IDXS)) {
                c->last_flush_op = 0xF0U;
                geParserFlushBatch(c);
            }
            if (!c->batch_active && !ge_batch_open(c, kind, thr, has_vcol, has_valpha))
                return;
            c->batch_writer = 2U;
            c->c2_wc_dirty  = 1U;

            uint32_t  base = c->batch_vtx_count;
            GeVertex *vdst = c->batch_gpu_v + base;
            uint16_t *iw   = c->batch_gpu_i + c->batch_idx_count;

            decode_vertex_range(ge, lp, src_span, span, span,
                                def_col, rev_nrm, need_nrm,
                                us, vs, uo, vo, uv_id, vdst);
            emit_indexed_indices(iw, ptype, idx_src, idx8, vcount, add_idxs, min_vi, span, base);

            c->batch_vtx_count += span;
            c->batch_idx_count += add_idxs;
            c->frame_draws++;
            c->frame_verts += vcount;
            if (prof)
                c->prof_vtx_us += (sceKernelGetProcessTimeWide() - tv0);
            return;
        } else if (vcount <= GE_BATCH_MAX_VERTS && (vcount * vtx_step) <= 256U * 1024U) {
            uint8_t *raw_u = ensure_raw_buf(&c->raw_vtx_buf, &c->raw_vtx_cap, vcount * vtx_step);
            if (raw_u) {
                uint32_t tag[256];
                uint16_t slot_tbl[256];
                uint16_t remap[GE_BATCH_MAX_VERTS];
                uint32_t u_cnt = 0U;
                sceClibMemset(tag, 0xFF, sizeof(tag));

                for (uint32_t i = 0; i < vcount; ++i) {
                    uint32_t vi = idx8 ? (uint32_t)idx_src[i] : (uint32_t)ge_read_u16(idx_src + i * 2U);
                    if (vi >= max_vidx)
                        vi = 0U;
                    uint32_t h = (vi ^ (vi >> 8)) & 255U;
                    if (tag[h] == vi) {
                        remap[i] = slot_tbl[h];
                    } else {
                        uint32_t u = u_cnt++;
                        sceClibMemcpy(raw_u + u * vtx_step, vptr + vi * vtx_step, vtx_step);
                        tag[h]      = vi;
                        slot_tbl[h] = (uint16_t)u;
                        remap[i]    = (uint16_t)u;
                    }
                }

                if (c->batch_active &&
                    (c->batch_kind != kind || c->batch_through != thr ||
                     c->batch_has_vcol != has_vcol || c->batch_has_valpha != has_valpha ||
                     c->batch_writer == 1U || c->batch_flip != 0U ||
                     c->batch_vtx_count + u_cnt    > GE_BATCH_MAX_VERTS ||
                     c->batch_idx_count + add_idxs > GE_BATCH_MAX_IDXS)) {
                    c->last_flush_op = 0xF0U;
                    geParserFlushBatch(c);
                }
                if (!c->batch_active && !ge_batch_open(c, kind, thr, has_vcol, has_valpha))
                    return;
                c->batch_writer = 2U;
                c->c2_wc_dirty  = 1U;

                uint32_t  base = c->batch_vtx_count;
                GeVertex *vdst = c->batch_gpu_v + base;
                uint16_t *iw   = c->batch_gpu_i + c->batch_idx_count;

                decode_vertex_range(ge, lp, raw_u, u_cnt, u_cnt,
                                    def_col, rev_nrm, need_nrm,
                                    us, vs, uo, vo, uv_id, vdst);
                emit_indexed_indices(iw, ptype, (const uint8_t *)remap, 0, vcount, add_idxs, 0U, u_cnt, base);

                c->batch_vtx_count += u_cnt;
                c->batch_idx_count += add_idxs;
                c->frame_draws++;
                c->frame_verts += vcount;
                if (prof)
                    c->prof_vtx_us += (sceKernelGetProcessTimeWide() - tv0);
                return;
            }
        }
    }

    /* Fallback indexed path (RECTANGLES, CMODE clear, or oversized >4096 verts) */
    if (!ensure_scratch_verts(c, vcount))
        return;

    const uint8_t *src_base   = vptr;
    uint32_t       base_off   = 0U;
    uint32_t       used_bytes = vcount * vtx_step;
    if (span_bytes <= 256U * 1024U && span_bytes <= used_bytes * 2U) {
        uint8_t *cached_v = ensure_raw_buf(&c->raw_vtx_buf, &c->raw_vtx_cap, span_bytes);
        if (cached_v) {
            sceClibMemcpy(cached_v, vptr + min_vi * vtx_step, span_bytes);
            src_base = cached_v;
            base_off = min_vi;
        }
    }

    for (uint32_t i = 0; i < vcount; ++i) {
        uint32_t vi = idx8 ? (uint32_t)idx_src[i] : (uint32_t)ge_read_u16(idx_src + i * 2U);
        if (vi < base_off || vi > max_vi) vi = base_off;
        decode_vertex_full(ge, src_base, lp, vi - base_off, def_col, rev_nrm, need_nrm, &c->scratch_verts[i]);
    }

    if (prof)
        c->prof_vtx_us += (sceKernelGetProcessTimeWide() - tv0);
    submit_draw(c, ptype, c->scratch_verts, vcount, (int)lp->through, has_vcol, has_valpha);
}

/* Out-of-line PRIM handler so geParserExecuteSlot stays 100% register-resident! */
/*
 * Dedicated 4-register-argument NEON skinned decoder for u8-weight + u8-UV +
 * optional s8-normal + s16-pos 3D vertices ((vtype & 0x9C1FDF) == 0x000301):
 * covers 004321, 008321, 000321, 00C321, 004301, 000301 (~76% of Tekken 6!).
 * Zero stack args, preloaded bone[0] / bone[0..1] for 1/2-bone meshes, and
 * blend-matrix-then-transform for 3..8-bone meshes.
 */
static __attribute__((noinline)) void decode_u8w_s16p_fast(
    const GeState * restrict ge,
    const uint8_t * restrict src,
    GeVertex      * restrict dst,
    uint32_t                 vcount)
{
    const GeVtypeLayout *lp = &ge->cached_vlayout;
    uint32_t wcnt     = lp->wgt_cnt;
    uint32_t def_col  = ((ge->regs[GE_CMD_AMA] & 0xFFU) << 24)
                      | (ge->regs[GE_CMD_AMC] & 0x00FFFFFFU);
    int      rev_nrm  = (ge->regs[GE_CMD_RNORM] & 1U) != 0;
    int      need_nrm = ((ge->regs[GE_CMD_LTE] & 1U) != 0) || ((ge->regs[GE_CMD_TMAP] & 3U) == 2U);
    int      has_nrm  = (lp->nrm_fmt == 1U) && need_nrm;
    int      uv_id    = (((ge->regs[GE_CMD_TMAP] & 3U) != 0U) || ge->uv_id);
    float    us       = uv_id ? (1.0f / 128.0f) : (ge->uscale * (1.0f / 128.0f));
    float    vs       = uv_id ? (1.0f / 128.0f) : (ge->vscale * (1.0f / 128.0f));
    float    uo       = uv_id ? 0.0f : ge->uoffset;
    float    vo       = uv_id ? 0.0f : ge->voffset;

    float32x2_t    v_uvsc   = { us, vs };
    float32x2_t    v_uvo    = { uo, vo };
    const uint8_t *p        = src;

    if (has_nrm) {
        float32x2_t v_pnsc = { 1.0f / 32768.0f, rev_nrm ? (-1.0f / 128.0f) : (1.0f / 128.0f) };

        if (wcnt == 2U) {
            /* 004321 (#1 VTYPE in Tekken 6): stride=14, off_tex=2, off_nrm=4, off_pos=8 */
            float32x4_t a0, a1, a2, a3, b0, b1, b2, b3;
            ge_neon_load_bone(ge->bone[0], &a0, &a1, &a2, &a3);
            ge_neon_load_bone(ge->bone[1], &b0, &b1, &b2, &b3);

            for (uint32_t i = 0; i < vcount; ++i, p += 14U, ++dst) {
                uint8x8_t   u8v = vld1_u8(p + 2U);
                uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);

                int16x4_t s16p;
                if (__builtin_expect((i + 1U) < vcount, 1)) {
                    s16p = vld1_s16((const int16_t *)(p + 8U));
                } else {
                    int16_t tmp[4];
                    __builtin_memcpy(tmp, p + 8U, 6U);
                    tmp[3] = 0;
                    s16p = vld1_s16(tmp);
                }
                float32x4_t vp   = vmulq_lane_f32(vcvtq_f32_s32(vmovl_s16(s16p)), v_pnsc, 0);
                int8x8_t    s8n  = vld1_s8((const int8_t *)(p + 4U));
                float32x4_t vn   = vmulq_lane_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(vmovl_s8(s8n)))), v_pnsc, 1);
                float32x2_t w0   = vld1_dup_f32(&s_u8_div128[p[0]]);
                float32x2_t w1   = vld1_dup_f32(&s_u8_div128[p[1]]);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);

                float32x4_t m3   = vmlaq_lane_f32(vmulq_lane_f32(a3, w0, 0), b3, w1, 0);
                float32x4_t m0   = vmlaq_lane_f32(vmulq_lane_f32(a0, w0, 0), b0, w1, 0);
                float32x4_t vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
                float32x4_t vnrm = vmulq_lane_f32(m0, vnlo, 0);

                float32x4_t m1   = vmlaq_lane_f32(vmulq_lane_f32(a1, w0, 0), b1, w1, 0);
                vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
                vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);

                float32x4_t m2   = vmlaq_lane_f32(vmulq_lane_f32(a2, w0, 0), b2, w1, 0);
                vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);
                vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);

                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        } else if (wcnt == 1U) {
            /* 000321: stride=12, off_tex=1, off_nrm=3, off_pos=6 */
            float32x4_t v_pscale = vdupq_lane_f32(v_pnsc, 0);
            float32x4_t v_nscale = vdupq_lane_f32(v_pnsc, 1);
            float32x4_t c0, c1, c2, c3;
            ge_neon_load_bone(ge->bone[0], &c0, &c1, &c2, &c3);

            for (uint32_t i = 0; i < vcount; ++i, p += 12U, ++dst) {
                uint8x8_t   u8v = vld1_u8(p + 1U);
                uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);

                float32x4_t vp   = ge_neon_load_s16x3(p + 6U, (i + 1U) < vcount, v_pscale);
                float32x4_t vn   = ge_neon_load_s8x3(p + 3U, v_nscale);
                float32x2_t vw   = vld1_dup_f32(&s_u8_div128[p[0]]);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);

                float32x4_t bp = vmlaq_lane_f32(c3, c0, vplo, 0);
                bp = vmlaq_lane_f32(bp, c1, vplo, 1);
                bp = vmlaq_lane_f32(bp, c2, vget_high_f32(vp), 0);
                float32x4_t vpos = vmulq_lane_f32(bp, vw, 0);

                float32x4_t bn = vmulq_lane_f32(c0, vnlo, 0);
                bn = vmlaq_lane_f32(bn, c1, vnlo, 1);
                bn = vmlaq_lane_f32(bn, c2, vget_high_f32(vn), 0);
                float32x4_t vnrm = vmulq_lane_f32(bn, vw, 0);

                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        } else {
            /* 008321 (wcnt=3), 00C321 (wcnt=4), etc.: blend-matrix-then-transform! */
            float32x4_t v_pscale = vdupq_lane_f32(v_pnsc, 0);
            float32x4_t v_nscale = vdupq_lane_f32(v_pnsc, 1);
            uint32_t step  = lp->stride;
            uint32_t o_tex = lp->off_tex;
            uint32_t o_nrm = lp->off_nrm;
            uint32_t o_pos = lp->off_pos;

            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                uint8x8_t   u8v = vld1_u8(p + o_tex);
                uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);

                float32x4_t m0 = vdupq_n_f32(0.0f);
                float32x4_t m1 = vdupq_n_f32(0.0f);
                float32x4_t m2 = vdupq_n_f32(0.0f);
                float32x4_t m3 = vdupq_n_f32(0.0f);

                #pragma GCC unroll 1
                for (uint32_t b = 0; b < wcnt; ++b) {
                    uint32_t wb = p[b];
                    if (wb == 0U)
                        continue;
                    float32x2_t vw = vld1_dup_f32(&s_u8_div128[wb]);
                    float32x4_t c0, c1, c2, c3;
                    ge_neon_load_bone(ge->bone[b], &c0, &c1, &c2, &c3);
                    m0 = vmlaq_lane_f32(m0, c0, vw, 0);
                    m1 = vmlaq_lane_f32(m1, c1, vw, 0);
                    m2 = vmlaq_lane_f32(m2, c2, vw, 0);
                    m3 = vmlaq_lane_f32(m3, c3, vw, 0);
                }

                float32x4_t vp   = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                float32x4_t vn   = ge_neon_load_s8x3(p + o_nrm, v_nscale);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);

                float32x4_t vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);

                float32x4_t vnrm = vmulq_lane_f32(m0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);

                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        }
    } else {
        /* Unlit / normal-less u8-wgt s16-pos (004301, 000301, or unlit 00x321!) */
        float32x4_t v_pscale = vdupq_n_f32(1.0f / 32768.0f);
        uint32_t    step     = lp->stride;
        uint32_t    o_tex    = lp->off_tex;
        uint32_t    o_pos    = lp->off_pos;
        uint32x2_t  v_nrm_h0 = ge_default_nrm_f16();

        if (wcnt == 1U) {
            float32x4_t c0, c1, c2, c3;
            ge_neon_load_bone(ge->bone[0], &c0, &c1, &c2, &c3);
            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                uint8x8_t   u8v = vld1_u8(p + o_tex);
                uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
                float32x4_t vp  = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                float32x2_t vw  = vld1_dup_f32(&s_u8_div128[p[0]]);
                float32x2_t lo  = vget_low_f32(vp);
                float32x4_t bp  = vmlaq_lane_f32(c3, c0, lo, 0);
                bp = vmlaq_lane_f32(bp, c1, lo, 1);
                bp = vmlaq_lane_f32(bp, c2, vget_high_f32(vp), 0);
                ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vmulq_lane_f32(bp, vw, 0));
            }
        } else if (wcnt == 2U) {
            float32x4_t a0, a1, a2, a3, b0, b1, b2, b3;
            ge_neon_load_bone(ge->bone[0], &a0, &a1, &a2, &a3);
            ge_neon_load_bone(ge->bone[1], &b0, &b1, &b2, &b3);
            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                uint8x8_t   u8v = vld1_u8(p + o_tex);
                uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
                float32x4_t vp  = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                float32x2_t w0  = vld1_dup_f32(&s_u8_div128[p[0]]);
                float32x2_t w1  = vld1_dup_f32(&s_u8_div128[p[1]]);
                float32x2_t lo  = vget_low_f32(vp);
                float32x2_t hi  = vget_high_f32(vp);

                float32x4_t bp0 = vmlaq_lane_f32(a3, a0, lo, 0);
                bp0 = vmlaq_lane_f32(bp0, a1, lo, 1);
                bp0 = vmlaq_lane_f32(bp0, a2, hi, 0);

                float32x4_t bp1 = vmlaq_lane_f32(b3, b0, lo, 0);
                bp1 = vmlaq_lane_f32(bp1, b1, lo, 1);
                bp1 = vmlaq_lane_f32(bp1, b2, hi, 0);

                float32x4_t vpos = vmlaq_lane_f32(vmulq_lane_f32(bp0, w0, 0), bp1, w1, 0);
                ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vpos);
            }
        } else {
            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                uint8x8_t   u8v  = vld1_u8(p + o_tex);
                uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
                float32x4_t vp   = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                float32x2_t lo   = vget_low_f32(vp);
                float32x2_t hi   = vget_high_f32(vp);
                float32x4_t vpos = vdupq_n_f32(0.0f);
                #pragma GCC unroll 1
                for (uint32_t b = 0; b < wcnt; ++b) {
                    uint32_t wb = p[b];
                    if (wb == 0U)
                        continue;
                    float32x2_t vw = vld1_dup_f32(&s_u8_div128[wb]);
                    float32x4_t c0, c1, c2, c3;
                    ge_neon_load_bone(ge->bone[b], &c0, &c1, &c2, &c3);
                    float32x4_t bp = vmlaq_lane_f32(c3, c0, lo, 0);
                    bp = vmlaq_lane_f32(bp, c1, lo, 1);
                    bp = vmlaq_lane_f32(bp, c2, hi, 0);
                    vpos = vmlaq_lane_f32(vpos, bp, vw, 0);
                }
                ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vpos);
            }
        }
    }
}

/*
 * Dedicated 4-register-argument NEON skinned decoder for float32 1..8-bone +
 * float32 UV + float32 normal + float32 pos ((vtype & 0x9C1FFF) == 0x0007E3):
 * covers 100% of Nanoha characters (01C7E3, 0187E3, 0047E3, 0007E3, 00C7E3...).
 * Zero stack args, preloaded bone[0] / bone[0..1], and blend-matrix-then-transform
 * (halving NEON math per active bone for 3..8-bone lit vertices!).
 */
static __attribute__((noinline)) void decode_f32w_f32p_fast(
    const GeState * restrict ge,
    const uint8_t * restrict src,
    GeVertex      * restrict dst,
    uint32_t                 vcount)
{
    const GeVtypeLayout *lp = &ge->cached_vlayout;
    uint32_t     wcnt     = lp->wgt_cnt;
    uint32_t     fstep    = wcnt + 8U;
    uint32_t     o_tex    = wcnt;
    uint32_t     o_nrm    = wcnt + 2U;
    uint32_t     o_pos    = wcnt + 5U;
    uint32_t     def_col  = ((ge->regs[GE_CMD_AMA] & 0xFFU) << 24)
                          | (ge->regs[GE_CMD_AMC] & 0x00FFFFFFU);
    int          rev_nrm  = (ge->regs[GE_CMD_RNORM] & 1U) != 0;
    int          need_nrm = ((ge->regs[GE_CMD_LTE] & 1U) != 0) || ((ge->regs[GE_CMD_TMAP] & 3U) == 2U);
    int          uv_id    = (((ge->regs[GE_CMD_TMAP] & 3U) != 0U) || ge->uv_id);
    float32x2_t  v_uvsc   = { ge->uscale,  ge->vscale  };
    float32x2_t  v_uvo    = { ge->uoffset, ge->voffset };
    const float *fp       = (const float *)src;

    if (need_nrm) {
        if (wcnt == 1U) {
            float32x4_t c0, c1, c2, c3;
            ge_neon_load_bone(ge->bone[0], &c0, &c1, &c2, &c3);
            for (uint32_t i = 0; i < vcount; ++i, fp += 9U, ++dst) {
                if (i + 2U < vcount)
                    __builtin_prefetch(fp + 18U, 0, 0);
                float32x2_t vuv  = uv_id ? vld1_f32(&fp[1])
                                         : vmla_f32(v_uvo, vld1_f32(&fp[1]), v_uvsc);
                float32x4_t vp   = ge_neon_load_f3(&fp[6], (i + 1U) < vcount);
                float32x4_t vn   = vld1q_f32(&fp[3]);
                float32x2_t vw   = vld1_dup_f32(&fp[0]);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);

                float32x4_t bp = vmlaq_lane_f32(c3, c0, vplo, 0);
                bp = vmlaq_lane_f32(bp, c1, vplo, 1);
                bp = vmlaq_lane_f32(bp, c2, vget_high_f32(vp), 0);
                float32x4_t vpos = vmulq_lane_f32(bp, vw, 0);

                float32x4_t bn = vmulq_lane_f32(c0, vnlo, 0);
                bn = vmlaq_lane_f32(bn, c1, vnlo, 1);
                bn = vmlaq_lane_f32(bn, c2, vget_high_f32(vn), 0);
                float32x4_t vnrm = vmulq_lane_f32(bn, vw, 0);
                if (rev_nrm)
                    vnrm = vnegq_f32(vnrm);

                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        } else if (wcnt == 2U) {
            float32x4_t a0, a1, a2, a3, b0, b1, b2, b3;
            ge_neon_load_bone(ge->bone[0], &a0, &a1, &a2, &a3);
            ge_neon_load_bone(ge->bone[1], &b0, &b1, &b2, &b3);
            for (uint32_t i = 0; i < vcount; ++i, fp += 10U, ++dst) {
                if (i + 2U < vcount)
                    __builtin_prefetch(fp + 20U, 0, 0);
                float32x2_t vuv  = uv_id ? vld1_f32(&fp[2])
                                         : vmla_f32(v_uvo, vld1_f32(&fp[2]), v_uvsc);
                float32x4_t vp   = ge_neon_load_f3(&fp[7], (i + 1U) < vcount);
                float32x4_t vn   = vld1q_f32(&fp[4]);
                float32x2_t w0   = vld1_dup_f32(&fp[0]);
                float32x2_t w1   = vld1_dup_f32(&fp[1]);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);

                float32x4_t m3   = vmlaq_lane_f32(vmulq_lane_f32(a3, w0, 0), b3, w1, 0);
                float32x4_t m0   = vmlaq_lane_f32(vmulq_lane_f32(a0, w0, 0), b0, w1, 0);
                float32x4_t vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
                float32x4_t vnrm = vmulq_lane_f32(m0, vnlo, 0);

                float32x4_t m1   = vmlaq_lane_f32(vmulq_lane_f32(a1, w0, 0), b1, w1, 0);
                vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
                vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);

                float32x4_t m2   = vmlaq_lane_f32(vmulq_lane_f32(a2, w0, 0), b2, w1, 0);
                vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);
                vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);
                if (rev_nrm)
                    vnrm = vnegq_f32(vnrm);

                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        } else {
            /* 3..8-bone lit float skinning (blend-matrix-then-transform!) */
            for (uint32_t i = 0; i < vcount; ++i, fp += fstep, ++dst) {
                if (i + 2U < vcount)
                    __builtin_prefetch(fp + fstep * 2U, 0, 0);
                float32x2_t vuv = uv_id ? vld1_f32(&fp[o_tex])
                                        : vmla_f32(v_uvo, vld1_f32(&fp[o_tex]), v_uvsc);

                float32x4_t m0 = vdupq_n_f32(0.0f);
                float32x4_t m1 = vdupq_n_f32(0.0f);
                float32x4_t m2 = vdupq_n_f32(0.0f);
                float32x4_t m3 = vdupq_n_f32(0.0f);
                const uint32_t *wu = (const uint32_t *)fp;

                #pragma GCC unroll 1
                for (uint32_t b = 0; b < wcnt; ++b) {
                    if ((wu[b] & 0x7FFFFFFFU) == 0U)
                        continue;
                    float32x2_t vw = vld1_dup_f32(&fp[b]);
                    float32x4_t c0, c1, c2, c3;
                    ge_neon_load_bone(ge->bone[b], &c0, &c1, &c2, &c3);
                    m0 = vmlaq_lane_f32(m0, c0, vw, 0);
                    m1 = vmlaq_lane_f32(m1, c1, vw, 0);
                    m2 = vmlaq_lane_f32(m2, c2, vw, 0);
                    m3 = vmlaq_lane_f32(m3, c3, vw, 0);
                }

                float32x4_t vp   = ge_neon_load_f3(&fp[o_pos], (i + 1U) < vcount);
                float32x4_t vn   = vld1q_f32(&fp[o_nrm]);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);

                float32x4_t vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);

                float32x4_t vnrm = vmulq_lane_f32(m0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);
                if (rev_nrm)
                    vnrm = vnegq_f32(vnrm);

                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        }
    } else {
        uint32x2_t v_nrm_h0 = ge_default_nrm_f16();

        if (wcnt == 1U) {
            float32x4_t c0, c1, c2, c3;
            ge_neon_load_bone(ge->bone[0], &c0, &c1, &c2, &c3);
            for (uint32_t i = 0; i < vcount; ++i, fp += 9U, ++dst) {
                if (i + 2U < vcount)
                    __builtin_prefetch(fp + 18U, 0, 0);
                float32x2_t vuv = uv_id ? vld1_f32(&fp[1])
                                        : vmla_f32(v_uvo, vld1_f32(&fp[1]), v_uvsc);
                float32x4_t vp  = ge_neon_load_f3(&fp[6], (i + 1U) < vcount);
                float32x2_t vw  = vld1_dup_f32(&fp[0]);
                float32x2_t lo  = vget_low_f32(vp);
                float32x4_t bp  = vmlaq_lane_f32(c3, c0, lo, 0);
                bp = vmlaq_lane_f32(bp, c1, lo, 1);
                bp = vmlaq_lane_f32(bp, c2, vget_high_f32(vp), 0);
                ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vmulq_lane_f32(bp, vw, 0));
            }
        } else {
            for (uint32_t i = 0; i < vcount; ++i, fp += fstep, ++dst) {
                if (i + 2U < vcount)
                    __builtin_prefetch(fp + fstep * 2U, 0, 0);
                float32x2_t vuv  = uv_id ? vld1_f32(&fp[o_tex])
                                         : vmla_f32(v_uvo, vld1_f32(&fp[o_tex]), v_uvsc);
                float32x4_t vp   = ge_neon_load_f3(&fp[o_pos], (i + 1U) < vcount);
                float32x2_t lo   = vget_low_f32(vp);
                float32x2_t hi   = vget_high_f32(vp);
                float32x4_t vpos = vdupq_n_f32(0.0f);
                const uint32_t *wu = (const uint32_t *)fp;
                #pragma GCC unroll 1
                for (uint32_t b = 0; b < wcnt; ++b) {
                    if ((wu[b] & 0x7FFFFFFFU) == 0U)
                        continue;
                    float32x2_t vw = vld1_dup_f32(&fp[b]);
                    float32x4_t c0, c1, c2, c3;
                    ge_neon_load_bone(ge->bone[b], &c0, &c1, &c2, &c3);
                    float32x4_t bp = vmlaq_lane_f32(c3, c0, lo, 0);
                    bp = vmlaq_lane_f32(bp, c1, lo, 1);
                    bp = vmlaq_lane_f32(bp, c2, hi, 0);
                    vpos = vmlaq_lane_f32(vpos, bp, vw, 0);
                }
                ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vpos);
            }
        }
    }
}

/* ============================================================================
 * Dual-Core Core 1 Vertex & Index Decode Worker (AdrenalineGxmVtx)
 *
 * Consumes 64-byte lockless SPSC jobs produced by Core 2 (AdrenalineGxmGe).
 * Zero reads from Core 2's live GeState: reads ONLY job, vjob_bones[],
 * SCU-coherent vram_shadow or L1WBWA ram_cached_base (DCCISW-synced on epoch).
 * Writes strictly sequential 16B+16B+4B WC bursts to exclusive (vdst, iw) slices.
 * ============================================================================ */

void geSubmitEndScene(GxmGeCtx *c)
{
    if (!c->sub_active || !c->sub_ring)
        return;
    /* Fast skip if queue is already empty AND Core 3 does not own the active scene */
    if (c->sub_local_wr == c->sub_write && c->sub_read == c->sub_write &&
        c->sub_drain_ack == c->sub_drain_req && c->in_scene_owner != 3) {
        __asm__ volatile("dmb ish" ::: "memory");
        return;
    }

    ge_vjob_publish_all(c);

    uint32_t wr = c->sub_local_wr;
    if (__builtin_expect((wr - c->sub_cached_rd) >= GE_SUB_RING_CAP, 0)) {
        uint32_t rd = c->sub_read;
        while ((wr - (rd = c->sub_read)) >= GE_SUB_RING_CAP && c->running)
            __asm__ volatile("yield" ::: "memory");
        c->sub_cached_rd = rd;
    }
    GeSubPkt *pkt = &c->sub_ring[wr & GE_SUB_RING_MASK];
    pkt->op       = GE_SUB_OP_END_SCENE;
    for (uint32_t wi = 0; wi < GE_VJOB_WORKERS; ++wi)
        pkt->vjob_target[wi] = c->vjob_w[wi].local_wr;
    wr++;
    c->sub_local_wr = wr;
    __asm__ volatile("dmb ishst" ::: "memory");
    c->sub_write    = wr;

    geSubmitDrain(c);
}

void geSubmitDrain(GxmGeCtx *c)
{
    if (!c->sub_active || !c->sub_ring) {
        c->sub_vram_pages = 0U;
        return;
    }
    if (c->sub_local_wr != c->sub_write) {
        __asm__ volatile("dmb ishst" ::: "memory");
        c->sub_write = c->sub_local_wr;
    }
    if (c->sub_read == c->sub_write && c->sub_drain_ack == c->sub_drain_req) {
        __asm__ volatile("dmb ish" ::: "memory");
        c->sub_vram_pages = 0U;
        return;
    }

    __asm__ volatile("dmb ishst" ::: "memory");
    c->sub_drain_req = c->sub_drain_req + 1U;
    __asm__ volatile("dmb ishst" ::: "memory");

    int      prof  = c->profile_this_frame;
    uint64_t tw0   = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    uint32_t spins = 0U;
    c->dbg_stage   = 12U;   /* sub_drain */
    while ((c->sub_read != c->sub_write || c->sub_drain_ack != c->sub_drain_req) && c->running) {
        if (++spins < 16384U)
            __asm__ volatile("yield" ::: "memory");
        else
            sceKernelDelayThread(50);
    }
    c->dbg_stage      = 2U;
    __asm__ volatile("dmb ish" ::: "memory");
    c->sub_cached_rd  = c->sub_local_wr;
    c->sub_vram_pages = 0U;
    if (prof)
        c->sub_wait_us += (uint32_t)(sceKernelGetProcessTimeWide() - tw0);
}

/*
 * Idle spins before a helper core sleeps between two lists. Sleeping costs up to 200 us to
 * wake again, and every list end waits for all helpers: Miku's 41 lists per frame lost about
 * 30 ms that way. Frames made of many lists therefore keep the helpers awake across the gaps.
 */
static inline uint32_t ge_idle_spin_limit(const GxmGeCtx *c)
{
    return (c->prev_frame_lists > 4U) ? 65536U : 4096U;
}

int geSubmitWorkerThread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    GxmGeCtx *c                            = &g_ge_ctx;
    uint32_t  idle_spins                   = 0U;
    uint32_t  last_targets[GE_VJOB_WORKERS] = { 0U, 0U, 0U };

    while (c->running) {
        uint32_t rd = c->sub_read;
        uint32_t wr = c->sub_write;

        GE_DEBUG_MARK(IDLE);
        if (rd != wr) {
            idle_spins = 0U;
            __asm__ volatile("dmb ish" ::: "memory");

            int      prof = c->profile_this_frame;
            uint64_t tb0  = prof ? sceKernelGetProcessTimeWide() : 0ULL;
            GeState *sge  = c->sub_ge;

            while (rd != wr && c->running) {
                const GeSubPkt *pkt = &c->sub_ring[rd & GE_SUB_RING_MASK];
                GE_DEBUG_MARK(PACKET);
                for (uint32_t wi = 0; wi < GE_VJOB_WORKERS; ++wi)
                    last_targets[wi] = pkt->vjob_target[wi];

                if (pkt->op == GE_SUB_OP_END_SCENE) {
                    c->sub_exec_targets = pkt->vjob_target;
                    if (c->in_scene)
                        geVfbEndSceneSubmit(c);
                    c->sub_exec_targets = NULL;
                    rd++;
                    __asm__ volatile("dmb ish" ::: "memory");
                    c->sub_read = rd;
                    uint32_t nwr = c->sub_write;
                    if (nwr != wr) {
                        wr = nwr;
                        __asm__ volatile("dmb ish" ::: "memory");
                    }
                    continue;
                }
                if (pkt->op == GE_SUB_OP_CLEAR) {
                    ge_submit_take_regs(sge, pkt);
                    c->sub_exec_mem_epoch = pkt->mem_epoch;
                    c->sub_exec_targets   = pkt->vjob_target;
                    submit_cmode_clear_gpu(c, sge,
                                           (const GeClearVertex *)pkt->gpu_v,
                                           pkt->gpu_i, pkt->icount, pkt->gxm_prim,
                                           (uint32_t)pkt->has_vcol, (float)pkt->has_valpha,
                                           pkt->is_rects, pkt->clear_bg_depth,
                                           (uint8_t)pkt->through);
                    c->sub_exec_targets   = NULL;
                    rd++;
                    __asm__ volatile("dmb ish" ::: "memory");
                    c->sub_read = rd;
                    uint32_t nwr = c->sub_write;
                    if (nwr != wr) {
                        wr = nwr;
                        __asm__ volatile("dmb ish" ::: "memory");
                    }
                    continue;
                }
                if (pkt->mem_epoch != c->sub_core_epoch) {
                    GE_DEBUG_MARK(L1);
                    geL1FlushLocal(&c->sub_l1_dirty);
                    c->sub_core_epoch = pkt->mem_epoch;
                }
                GE_DEBUG_MARK(PACKET);
                if (c->ram_cached_ok && c->sub_l1_dirty == 0U)
                    c->sub_l1_dirty = 1U;   /* textures & CLUTs are read from PSP RAM */

                ge_submit_take_regs(sge, pkt);
                if (pkt->mtx_copied) {
                    sceClibMemcpy(sge->world, pkt->world, sizeof(sge->world));
                    sceClibMemcpy(sge->view,  pkt->view,  sizeof(sge->view));
                    sceClibMemcpy(sge->proj,  pkt->proj,  sizeof(sge->proj));
                    sceClibMemcpy(sge->tgen,  pkt->tgen,  sizeof(sge->tgen));
                    sge->world_view_dirty  = 1;
                    sge->mvp_dirty         = 1;
                    sge->light_cache_dirty = 1;
                    sge->light_full_dirty  = 1;
                    sge->env_cache_dirty   = 1;
                    sge->vuni_mtx_gen      = pkt->vuni_mtx_gen;
                }
                if (pkt->vuni_reg_gen != sge->vuni_reg_gen) {
                    sge->light_cache_dirty = 1;
                    sge->light_full_dirty  = 1;
                    sge->mat_cache_dirty   = 1;
                    sge->env_cache_dirty   = 1;
                    sge->vuni_reg_gen      = pkt->vuni_reg_gen;
                }
                sge->tex_flush_gen = pkt->tex_flush_gen;
                if (pkt->clut_hash != sge->clut_hash ||
                    pkt->clut_blocks != sge->clut_blocks ||
                    pkt->clut_cbp != sge->clut_cbp) {
                    sge->clut_hash        = pkt->clut_hash;
                    sge->clut_cbp         = pkt->clut_cbp;
                    sge->clut_blocks      = pkt->clut_blocks;
                    sge->clut_dirty       = 1;
                    sge->clut_raw_pending = 1U;
                }
                sge->clut_val_epoch  = pkt->clut_val_epoch;
                sge->clut_vram_epoch = pkt->clut_vram_epoch;

                c->sub_exec_mem_epoch = pkt->mem_epoch;
                c->sub_exec_targets   = pkt->vjob_target;
                submit_gpu_draw(c, sge, pkt->gxm_prim, pkt->is_rects,
                                pkt->gpu_v, pkt->gpu_i, pkt->icount,
                                pkt->through, pkt->has_vcol, pkt->has_valpha,
                                pkt->raw, pkt->raw_uv);
                GE_DEBUG_MARK(AFTER);
                c->sub_exec_targets   = NULL;

                rd++;
                __asm__ volatile("dmb ish" ::: "memory");
                c->sub_read = rd;

                uint32_t nwr = c->sub_write;
                if (nwr != wr) {
                    wr = nwr;
                    __asm__ volatile("dmb ish" ::: "memory");
                }
            }

            if (prof)
                c->sub_busy_us += (uint32_t)(sceKernelGetProcessTimeWide() - tb0);
        } else {
            uint32_t dreq = c->sub_drain_req;
            if (c->sub_drain_ack != dreq) {
                __asm__ volatile("dmb ish" ::: "memory");
                if (c->sub_write != rd)
                    continue;
                c->sub_drain_ack = dreq;
                idle_spins       = 0U;
            } else if (c->in_scene && c->in_scene_owner == 3 && c->core0_wants_scene) {
                /* Release global scene_mtx directly on Core 3 using last_targets (NEVER geVjobDrain!) */
                c->sub_exec_targets = last_targets;
                geVfbEndSceneSubmit(c);
                c->sub_exec_targets = NULL;
                sceKernelDelayThread(0);
                idle_spins = 0U;
            } else if (c->sub_l1_flush_req != 0U && c->sub_l1_dirty != 0U) {
                geL1FlushLocal(&c->sub_l1_dirty);
            } else if (c->vjob_list_active) {
                if (idle_spins < 65536U) {
                    idle_spins++;
                    __asm__ volatile("yield" ::: "memory");
                } else {
                    geL1FlushLocal(&c->sub_l1_dirty);
                    sceKernelDelayThread(100);
                }
            } else if (!c->vjob_active_hint) {
                geL1FlushLocal(&c->sub_l1_dirty);
                sceKernelDelayThread(4000);
            } else if (idle_spins < ge_idle_spin_limit(c)) {
                idle_spins++;
                __asm__ volatile("yield" ::: "memory");
            } else {
                geL1FlushLocal(&c->sub_l1_dirty);
                sceKernelDelayThread(200);
            }
        }
    }

    return 0;
}

void geVjobDrainTarget(GxmGeCtx *c, const uint32_t *targets)
{
    uint32_t nw = c->vjob_num_workers;
    if (nw == 0U || targets == NULL)
        return;

    uint32_t wait_mask = 0U;
    for (uint32_t wi = 0; wi < nw; ++wi) {
        GeVjobWorker *w = &c->vjob_w[wi];
        /* Fast O(1) skip if worker already completed & dsb-flushed past targets[wi]! */
        if ((int32_t)(w->flushed_rd - targets[wi]) >= 0)
            continue;
        w->drain_target = targets[wi];
        wait_mask      |= (1U << wi);
    }
    if (wait_mask == 0U) {
        __asm__ volatile("dmb ish" ::: "memory");
        return;
    }

    __asm__ volatile("dmb ishst" ::: "memory");
    for (uint32_t wi = 0; wi < nw; ++wi) {
        if (wait_mask & (1U << wi))
            c->vjob_w[wi].drain_req = c->vjob_w[wi].drain_req + 1U;
    }
    __asm__ volatile("dmb ishst" ::: "memory");

    int      prof  = c->profile_this_frame;
    uint64_t tw0   = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    GE_DEBUG_MARK(WAIT);
    uint32_t spins = 0U;
    for (;;) {
        int done = 1;
        for (uint32_t wi = 0; wi < nw; ++wi) {
            if ((wait_mask & (1U << wi)) == 0U)
                continue;
            GeVjobWorker *w = &c->vjob_w[wi];
            if ((int32_t)(w->flushed_rd - targets[wi]) >= 0 && w->drain_ack == w->drain_req)
                continue;
            if ((int32_t)(w->read - targets[wi]) < 0 || w->drain_ack != w->drain_req) {
                done = 0;
                break;
            }
        }
        if (done || !c->running)
            break;
        if (++spins < 16384U)
            __asm__ volatile("yield" ::: "memory");
        else
            sceKernelDelayThread(50);
    }
    __asm__ volatile("dmb ish" ::: "memory");
    if (prof)
        c->prof_vjob_wait_c3_us += (sceKernelGetProcessTimeWide() - tw0);
}

/*
 * Read-only vertex worker barrier for async Core 3 FINISH overlap:
 * Publishes all pending jobs and waits until Core 0/1 have finished reading PSP RAM
 * (w->read == w->write) WITHOUT touching drain_req/drain_target (no race with Core 3!)
 * and WITHOUT stalling Core 2 on Core 3's final scene split / HUD draw tail.
 */
void geVjobWaitWorkers(GxmGeCtx *c)
{
    uint32_t nw = c->vjob_num_workers;
    if (nw == 0U) {
        c->vjob_vram_pages = 0U;
        return;
    }

    int need_wait = 0;
    for (uint32_t wi = 0; wi < nw; ++wi) {
        GeVjobWorker *w = &c->vjob_w[wi];
        if (w->local_wr != w->write) {
            __asm__ volatile("dmb ishst" ::: "memory");
            w->write = w->local_wr;
        }
        if (w->read != w->write)
            need_wait = 1;
    }
    if (!need_wait) {
        c->vjob_vram_pages = 0U;
        return;
    }

    int      prof  = c->profile_this_frame;
    uint64_t tw0   = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    uint32_t spins = 0U;
    c->dbg_stage   = 13U;   /* vjob_wait_workers */
    for (;;) {
        int done = 1;
        for (uint32_t wi = 0; wi < nw; ++wi) {
            GeVjobWorker *w = &c->vjob_w[wi];
            if (w->read != w->write) {
                done = 0;
                break;
            }
        }
        if (done || !c->running)
            break;
        if (++spins < 16384U)
            __asm__ volatile("yield" ::: "memory");
        else
            sceKernelDelayThread(50);
    }
    c->dbg_stage = 2U;
    __asm__ volatile("dmb ish" ::: "memory");
    for (uint32_t wi = 0; wi < nw; ++wi)
        c->vjob_w[wi].cached_rd = c->vjob_w[wi].local_wr;
    c->vjob_vram_pages = 0U;
    if (prof)
        c->prof_vjob_wait_us += (sceKernelGetProcessTimeWide() - tw0);
}

void geVjobDrain(GxmGeCtx *c)
{
    /* Always drain async Core 3 GXM submit first so Core 2 & Core 3 never race on drain_req! */
    if (c->sub_active)
        geSubmitDrain(c);

    uint32_t nw = c->vjob_num_workers;
    if (nw == 0U) {
        c->vjob_vram_pages = 0U;
        c->sub_vram_pages  = 0U;
        return;
    }

    uint32_t wait_mask = 0U;
    for (uint32_t wi = 0; wi < nw; ++wi) {
        GeVjobWorker *w = &c->vjob_w[wi];
        if (w->local_wr != w->write) {
            __asm__ volatile("dmb ishst" ::: "memory");
            w->write = w->local_wr;
        }
        if (w->read == w->write && (int32_t)(w->flushed_rd - w->local_wr) >= 0) {
            w->cached_rd = w->local_wr;
            w->wc_dirty  = 0U;
            continue;
        }
        if (w->wc_dirty || w->read != w->write)
            wait_mask |= (1U << wi);
    }
    if (wait_mask == 0U) {
        __asm__ volatile("dmb ish" ::: "memory");
        c->vjob_vram_pages = 0U;
        c->sub_vram_pages  = 0U;
        return;
    }

    /* Strictly order w->write + w->drain_target BEFORE w->drain_req! */
    __asm__ volatile("dmb ishst" ::: "memory");
    for (uint32_t wi = 0; wi < nw; ++wi) {
        if (wait_mask & (1U << wi)) {
            GeVjobWorker *w = &c->vjob_w[wi];
            w->drain_target = w->local_wr;
            __asm__ volatile("dmb ishst" ::: "memory");
            w->drain_req    = w->drain_req + 1U;
        }
    }
    __asm__ volatile("dmb ishst" ::: "memory");

    int      prof  = c->profile_this_frame;
    uint64_t tw0   = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    uint32_t spins = 0U;
    c->dbg_stage   = 3U;    /* vjob_drain */
    for (;;) {
        int done = 1;
        for (uint32_t wi = 0; wi < nw; ++wi) {
            if ((wait_mask & (1U << wi)) == 0U)
                continue;
            GeVjobWorker *w = &c->vjob_w[wi];
            if (w->read != w->write || w->drain_ack != w->drain_req) {
                done = 0;
                break;
            }
        }
        if (done || !c->running)
            break;
        if (++spins < 16384U)
            __asm__ volatile("yield" ::: "memory");
        else
            sceKernelDelayThread(50);
    }
    c->dbg_stage   = 2U;
    __asm__ volatile("dmb ish" ::: "memory");
    for (uint32_t wi = 0; wi < nw; ++wi) {
        c->vjob_w[wi].cached_rd = c->vjob_w[wi].local_wr;
        c->vjob_w[wi].wc_dirty  = 0U;
    }
    c->vjob_vram_pages = 0U;
    c->sub_vram_pages  = 0U;
    if (prof)
        c->prof_vjob_wait_us += (sceKernelGetProcessTimeWide() - tw0);
}

void geVjobResetFrame(GxmGeCtx *c)
{
    if (c->vjob_num_workers == 0U) {
        geVramShadowCommitOverlays(c);
        c->xstart_slab_head = 0U;
        return;
    }
    geVjobDrain(c);
    geVramShadowCommitOverlays(c);
    c->xstart_slab_head = 0U;
    if (__builtin_expect(c->ge.bone_in_vjob_mask != 0U, 0))
        ge_materialize_bones(c);
    c->vjob_bone_head       = 0U;
    c->vjob_bone_repub_head = 0U;
    c->ge.bone_dirty_mask   = 0xFFU;
    c->prim_fast_ok         = 0U;
}

static __attribute__((noinline)) void vjob_decode_u8w_s16p(
    const float (* restrict bones)[12],
    const GeVjob * restrict job)
{
    uint32_t       vf        = job->vtype_flags;
    uint32_t       vtype     = vf & 0x00FFFFFFU;
    uint32_t       wcnt      = ((vtype >> 14) & 7U) + 1U;
    uint32_t       vcount    = job->add_verts;
    uint32_t       def_col   = job->def_col;
    int            rev_nrm   = (vf & GE_VJOB_FLAG_REV_NRM) != 0U;
    int            need_nrm  = (vf & GE_VJOB_FLAG_NEED_NRM) != 0U;
    int            has_nrm_a = (((vtype >> 5) & 3U) == 1U);
    int            has_nrm   = has_nrm_a && need_nrm;
    int            uv_id     = (vf & GE_VJOB_FLAG_UV_ID) != 0U;
    float          us        = uv_id ? (1.0f / 128.0f) : (job->us * (1.0f / 128.0f));
    float          vs        = uv_id ? (1.0f / 128.0f) : (job->vs * (1.0f / 128.0f));
    float          uo        = uv_id ? 0.0f : job->uo;
    float          vo        = uv_id ? 0.0f : job->vo;
    float32x2_t    v_uvsc    = { us, vs };
    float32x2_t    v_uvo     = { uo, vo };
    const uint8_t *p         = job->src;
    GeVertex      *dst       = job->vdst;

    if (has_nrm) {
        float32x2_t v_pnsc = { 1.0f / 32768.0f, rev_nrm ? (-1.0f / 128.0f) : (1.0f / 128.0f) };

        if (wcnt == 2U) {
            /* 004321 (#1 VTYPE in Tekken 6): packed v_pnsc keeps bone0+bone1 in Q-regs (zero spill!) */
            float32x4_t a0, a1, a2, a3, b0, b1, b2, b3;
            ge_neon_load_bone(bones[job->bone_idx[0]], &a0, &a1, &a2, &a3);
            ge_neon_load_bone(bones[job->bone_idx[1]], &b0, &b1, &b2, &b3);

            for (uint32_t i = 0; i < vcount; ++i, p += 14U, ++dst) {
                if (i + 4U < vcount)
                    __builtin_prefetch(p + 56U, 0, 0);
                uint8x8_t   u8v  = vld1_u8(p + 2U);
                uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);

                int16x4_t s16p;
                if (__builtin_expect((i + 1U) < vcount, 1)) {
                    s16p = vld1_s16((const int16_t *)(p + 8U));
                } else {
                    int16_t tmp[4];
                    __builtin_memcpy(tmp, p + 8U, 6U);
                    tmp[3] = 0;
                    s16p = vld1_s16(tmp);
                }
                float32x4_t vp   = vmulq_lane_f32(vcvtq_f32_s32(vmovl_s16(s16p)), v_pnsc, 0);
                int8x8_t    s8n  = vreinterpret_s8_u8(vext_u8(u8v, u8v, 2));
                float32x4_t vn   = vmulq_lane_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(vmovl_s8(s8n)))), v_pnsc, 1);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);
                uint32_t    w0i  = p[0];
                uint32_t    w1i  = p[1];
                float32x4_t vpos, vnrm;

                if (w1i == 0U) {
                    vpos = vmlaq_lane_f32(a3, a0, vplo, 0);
                    vpos = vmlaq_lane_f32(vpos, a1, vplo, 1);
                    vpos = vmlaq_lane_f32(vpos, a2, vget_high_f32(vp), 0);
                    vnrm = vmulq_lane_f32(a0, vnlo, 0);
                    vnrm = vmlaq_lane_f32(vnrm, a1, vnlo, 1);
                    vnrm = vmlaq_lane_f32(vnrm, a2, vget_high_f32(vn), 0);
                    if (__builtin_expect(w0i != 128U, 0)) {
                        float32x2_t vw = vld1_dup_f32(&s_u8_div128[w0i]);
                        vpos = vmulq_lane_f32(vpos, vw, 0);
                        vnrm = vmulq_lane_f32(vnrm, vw, 0);
                    }
                } else if (w0i == 0U) {
                    vpos = vmlaq_lane_f32(b3, b0, vplo, 0);
                    vpos = vmlaq_lane_f32(vpos, b1, vplo, 1);
                    vpos = vmlaq_lane_f32(vpos, b2, vget_high_f32(vp), 0);
                    vnrm = vmulq_lane_f32(b0, vnlo, 0);
                    vnrm = vmlaq_lane_f32(vnrm, b1, vnlo, 1);
                    vnrm = vmlaq_lane_f32(vnrm, b2, vget_high_f32(vn), 0);
                    if (__builtin_expect(w1i != 128U, 0)) {
                        float32x2_t vw = vld1_dup_f32(&s_u8_div128[w1i]);
                        vpos = vmulq_lane_f32(vpos, vw, 0);
                        vnrm = vmulq_lane_f32(vnrm, vw, 0);
                    }
                } else {
                    float32x2_t w0 = vld1_dup_f32(&s_u8_div128[w0i]);
                    float32x2_t w1 = vld1_dup_f32(&s_u8_div128[w1i]);
                    float32x4_t m3 = vmlaq_lane_f32(vmulq_lane_f32(a3, w0, 0), b3, w1, 0);
                    float32x4_t m0 = vmlaq_lane_f32(vmulq_lane_f32(a0, w0, 0), b0, w1, 0);
                    vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
                    vnrm = vmulq_lane_f32(m0, vnlo, 0);
                    float32x4_t m1 = vmlaq_lane_f32(vmulq_lane_f32(a1, w0, 0), b1, w1, 0);
                    vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
                    vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);
                    float32x4_t m2 = vmlaq_lane_f32(vmulq_lane_f32(a2, w0, 0), b2, w1, 0);
                    vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);
                    vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);
                }

                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        } else if (wcnt == 1U) {
            /* 000321: stride=12, off_tex=1, off_nrm=3, off_pos=6 */
            float32x4_t v_pscale = vdupq_lane_f32(v_pnsc, 0);
            float32x4_t c0, c1, c2, c3;
            ge_neon_load_bone(bones[job->bone_idx[0]], &c0, &c1, &c2, &c3);

            for (uint32_t i = 0; i < vcount; ++i, p += 12U, ++dst) {
                if (i + 4U < vcount)
                    __builtin_prefetch(p + 48U, 0, 0);
                uint8x8_t   u8v  = vld1_u8(p + 1U);
                uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
                float32x4_t vp   = ge_neon_load_s16x3(p + 6U, (i + 1U) < vcount, v_pscale);
                int8x8_t    s8n  = vreinterpret_s8_u8(vext_u8(u8v, u8v, 2));
                float32x4_t vn   = vmulq_lane_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(vmovl_s8(s8n)))), v_pnsc, 1);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);
                uint32_t    w0i  = p[0];

                float32x4_t vpos = vmlaq_lane_f32(c3, c0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, c1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, c2, vget_high_f32(vp), 0);
                float32x4_t vnrm = vmulq_lane_f32(c0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, c1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, c2, vget_high_f32(vn), 0);
                if (__builtin_expect(w0i != 128U, 0)) {
                    float32x2_t vw = vld1_dup_f32(&s_u8_div128[w0i]);
                    vpos = vmulq_lane_f32(vpos, vw, 0);
                    vnrm = vmulq_lane_f32(vnrm, vw, 0);
                }

                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        } else if (wcnt == 3U) {
            /* 008321 (#2 VTYPE in Tekken 6): stride=14, weight-cached blended matrix in Q-regs! */
            const float *b0     = bones[job->bone_idx[0]];
            const float *b1     = bones[job->bone_idx[1]];
            const float *b2     = bones[job->bone_idx[2]];
            uint32_t     prev_w = 0xFFFFFFFFU;
            float32x4_t  m0     = vdupq_n_f32(0.0f);
            float32x4_t  m1     = m0;
            float32x4_t  m2     = m0;
            float32x4_t  m3     = m0;

            for (uint32_t i = 0; i < vcount; ++i, p += 14U, ++dst) {
                if (i + 4U < vcount)
                    __builtin_prefetch(p + 56U, 0, 0);
                uint8x8_t   u8v  = vld1_u8(p + 3U);
                uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);

                int16x4_t s16p;
                if (__builtin_expect((i + 1U) < vcount, 1)) {
                    s16p = vld1_s16((const int16_t *)(p + 8U));
                } else {
                    int16_t tmp[4];
                    __builtin_memcpy(tmp, p + 8U, 6U);
                    tmp[3] = 0;
                    s16p = vld1_s16(tmp);
                }
                float32x4_t vp   = vmulq_lane_f32(vcvtq_f32_s32(vmovl_s16(s16p)), v_pnsc, 0);
                int8x8_t    s8n  = vreinterpret_s8_u8(vext_u8(u8v, u8v, 2));
                float32x4_t vn   = vmulq_lane_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(vmovl_s8(s8n)))), v_pnsc, 1);

                uint32_t w03;
                __builtin_memcpy(&w03, p, 4U);
                uint32_t wp = w03 & 0x00FFFFFFU;
                if (wp != prev_w) {
                    prev_w = wp;
                    if (wp == 0x000080U) {
                        ge_neon_load_bone(b0, &m0, &m1, &m2, &m3);
                    } else if (wp == 0x008000U) {
                        ge_neon_load_bone(b1, &m0, &m1, &m2, &m3);
                    } else if (wp == 0x800000U) {
                        ge_neon_load_bone(b2, &m0, &m1, &m2, &m3);
                    } else {
                        uint32_t w0i = wp & 0xFFU;
                        uint32_t w1i = (wp >> 8) & 0xFFU;
                        uint32_t w2i = wp >> 16;
                        int      has = 0;
                        if (w0i != 0U) {
                            float32x2_t vw = vld1_dup_f32(&s_u8_div128[w0i]);
                            float32x4_t c0, c1, c2, c3;
                            ge_neon_load_bone(b0, &c0, &c1, &c2, &c3);
                            m0  = vmulq_lane_f32(c0, vw, 0);
                            m1  = vmulq_lane_f32(c1, vw, 0);
                            m2  = vmulq_lane_f32(c2, vw, 0);
                            m3  = vmulq_lane_f32(c3, vw, 0);
                            has = 1;
                        }
                        if (w1i != 0U) {
                            float32x2_t vw = vld1_dup_f32(&s_u8_div128[w1i]);
                            float32x4_t c0, c1, c2, c3;
                            ge_neon_load_bone(b1, &c0, &c1, &c2, &c3);
                            if (has) {
                                m0 = vmlaq_lane_f32(m0, c0, vw, 0);
                                m1 = vmlaq_lane_f32(m1, c1, vw, 0);
                                m2 = vmlaq_lane_f32(m2, c2, vw, 0);
                                m3 = vmlaq_lane_f32(m3, c3, vw, 0);
                            } else {
                                m0  = vmulq_lane_f32(c0, vw, 0);
                                m1  = vmulq_lane_f32(c1, vw, 0);
                                m2  = vmulq_lane_f32(c2, vw, 0);
                                m3  = vmulq_lane_f32(c3, vw, 0);
                                has = 1;
                            }
                        }
                        if (w2i != 0U) {
                            float32x2_t vw = vld1_dup_f32(&s_u8_div128[w2i]);
                            float32x4_t c0, c1, c2, c3;
                            ge_neon_load_bone(b2, &c0, &c1, &c2, &c3);
                            if (has) {
                                m0 = vmlaq_lane_f32(m0, c0, vw, 0);
                                m1 = vmlaq_lane_f32(m1, c1, vw, 0);
                                m2 = vmlaq_lane_f32(m2, c2, vw, 0);
                                m3 = vmlaq_lane_f32(m3, c3, vw, 0);
                            } else {
                                m0  = vmulq_lane_f32(c0, vw, 0);
                                m1  = vmulq_lane_f32(c1, vw, 0);
                                m2  = vmulq_lane_f32(c2, vw, 0);
                                m3  = vmulq_lane_f32(c3, vw, 0);
                                has = 1;
                            }
                        }
                        if (!has) {
                            m0 = vdupq_n_f32(0.0f);
                            m1 = m0; m2 = m0; m3 = m0;
                        }
                    }
                }

                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);
                float32x4_t vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);
                float32x4_t vnrm = vmulq_lane_f32(m0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);

                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        } else {
            /* 00C321 (wcnt=4), 010321 (wcnt=5..8): weight-cached blended matrix in Q-regs! */
            float32x4_t  v_pscale = vdupq_lane_f32(v_pnsc, 0);
            uint32_t     o_tex    = wcnt;
            uint32_t     o_pos    = (wcnt + 6U) & ~1U;
            uint32_t     step     = o_pos + 6U;
            uint32_t     hi_mask  = (wcnt <= 4U) ? 0U
                                  : (wcnt >= 8U) ? 0xFFFFFFFFU
                                                 : ((1U << ((wcnt - 4U) * 8U)) - 1U);
            const float *bptrs[8];

            #pragma GCC unroll 1
            for (uint32_t b = 0; b < wcnt; ++b)
                bptrs[b] = bones[job->bone_idx[b]];

            int         have_m  = 0;
            uint32_t    prev_lo = 0U;
            uint32_t    prev_hi = 0U;
            float32x4_t m0      = vdupq_n_f32(0.0f);
            float32x4_t m1      = m0;
            float32x4_t m2      = m0;
            float32x4_t m3      = m0;

            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                if (i + 4U < vcount)
                    __builtin_prefetch(p + step * 4U, 0, 0);
                uint8x8_t   u8v = vld1_u8(p + o_tex);
                uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
                float32x4_t vp  = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                int8x8_t    s8n = vreinterpret_s8_u8(vext_u8(u8v, u8v, 2));
                float32x4_t vn  = vmulq_lane_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(vmovl_s8(s8n)))), v_pnsc, 1);

                uint32_t w03, w47 = 0U;
                __builtin_memcpy(&w03, p, 4U);
                if (__builtin_expect(hi_mask != 0U, 0)) {
                    __builtin_memcpy(&w47, p + 4U, 4U);
                    w47 &= hi_mask;
                }

                if (!have_m || w03 != prev_lo || w47 != prev_hi) {
                    have_m  = 1;
                    prev_lo = w03;
                    prev_hi = w47;

                    uint32_t nz = 0U;
                    if (w03 & 0x000000FFU) nz |= 1U;
                    if (w03 & 0x0000FF00U) nz |= 2U;
                    if (w03 & 0x00FF0000U) nz |= 4U;
                    if (w03 & 0xFF000000U) nz |= 8U;
                    if (__builtin_expect(w47 != 0U, 0)) {
                        if (w47 & 0x000000FFU) nz |= 16U;
                        if (w47 & 0x0000FF00U) nz |= 32U;
                        if (w47 & 0x00FF0000U) nz |= 64U;
                        if (w47 & 0xFF000000U) nz |= 128U;
                    }

                    if (nz == 0U) {
                        m0 = vdupq_n_f32(0.0f);
                        m1 = m0; m2 = m0; m3 = m0;
                    } else if ((nz & (nz - 1U)) == 0U) {
                        uint32_t b  = (uint32_t)__builtin_ctz(nz);
                        uint32_t wb = p[b];
                        ge_neon_load_bone(bptrs[b], &m0, &m1, &m2, &m3);
                        if (__builtin_expect(wb != 128U, 0)) {
                            float32x2_t vw = vld1_dup_f32(&s_u8_div128[wb]);
                            m0 = vmulq_lane_f32(m0, vw, 0);
                            m1 = vmulq_lane_f32(m1, vw, 0);
                            m2 = vmulq_lane_f32(m2, vw, 0);
                            m3 = vmulq_lane_f32(m3, vw, 0);
                        }
                    } else {
                        uint32_t    b0 = (uint32_t)__builtin_ctz(nz);
                        float32x2_t vw = vld1_dup_f32(&s_u8_div128[p[b0]]);
                        float32x4_t c0, c1, c2, c3;
                        nz &= nz - 1U;
                        ge_neon_load_bone(bptrs[b0], &c0, &c1, &c2, &c3);
                        m0 = vmulq_lane_f32(c0, vw, 0);
                        m1 = vmulq_lane_f32(c1, vw, 0);
                        m2 = vmulq_lane_f32(c2, vw, 0);
                        m3 = vmulq_lane_f32(c3, vw, 0);

                        #pragma GCC unroll 1
                        while (nz != 0U) {
                            uint32_t b = (uint32_t)__builtin_ctz(nz);
                            nz &= nz - 1U;
                            vw = vld1_dup_f32(&s_u8_div128[p[b]]);
                            ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                            m0 = vmlaq_lane_f32(m0, c0, vw, 0);
                            m1 = vmlaq_lane_f32(m1, c1, vw, 0);
                            m2 = vmlaq_lane_f32(m2, c2, vw, 0);
                            m3 = vmlaq_lane_f32(m3, c3, vw, 0);
                        }
                    }
                }

                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);
                float32x4_t vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);
                float32x4_t vnrm = vmulq_lane_f32(m0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);

                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        }
    } else {
        /* Unlit or normal-less u8-wgt s16-pos (004301, 000301, or unlit 00x321) */
        float32x4_t v_pscale = vdupq_n_f32(1.0f / 32768.0f);
        uint32_t    o_tex    = wcnt;
        uint32_t    o_pos    = has_nrm_a ? ((wcnt + 6U) & ~1U) : ((wcnt + 3U) & ~1U);
        uint32_t    step     = o_pos + 6U;
        uint32x2_t  v_nrm_h0 = ge_default_nrm_f16();

        if (wcnt == 1U) {
            float32x4_t c0, c1, c2, c3;
            ge_neon_load_bone(bones[job->bone_idx[0]], &c0, &c1, &c2, &c3);
            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                uint8x8_t   u8v  = vld1_u8(p + o_tex);
                uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
                float32x4_t vp   = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                float32x2_t lo   = vget_low_f32(vp);
                float32x4_t vpos = vmlaq_lane_f32(c3, c0, lo, 0);
                vpos = vmlaq_lane_f32(vpos, c1, lo, 1);
                vpos = vmlaq_lane_f32(vpos, c2, vget_high_f32(vp), 0);
                if (__builtin_expect(p[0] != 128U, 0))
                    vpos = vmulq_lane_f32(vpos, vld1_dup_f32(&s_u8_div128[p[0]]), 0);
                ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vpos);
            }
        } else if (wcnt == 2U) {
            float32x4_t a0, a1, a2, a3, b0, b1, b2, b3;
            ge_neon_load_bone(bones[job->bone_idx[0]], &a0, &a1, &a2, &a3);
            ge_neon_load_bone(bones[job->bone_idx[1]], &b0, &b1, &b2, &b3);
            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                uint8x8_t   u8v = vld1_u8(p + o_tex);
                uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
                float32x4_t vp  = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                float32x2_t lo  = vget_low_f32(vp);
                float32x2_t hi  = vget_high_f32(vp);
                uint32_t    w0i = p[0];
                uint32_t    w1i = p[1];
                float32x4_t vpos;
                if (w1i == 0U) {
                    vpos = vmlaq_lane_f32(a3, a0, lo, 0);
                    vpos = vmlaq_lane_f32(vpos, a1, lo, 1);
                    vpos = vmlaq_lane_f32(vpos, a2, hi, 0);
                    if (__builtin_expect(w0i != 128U, 0))
                        vpos = vmulq_lane_f32(vpos, vld1_dup_f32(&s_u8_div128[w0i]), 0);
                } else if (w0i == 0U) {
                    vpos = vmlaq_lane_f32(b3, b0, lo, 0);
                    vpos = vmlaq_lane_f32(vpos, b1, lo, 1);
                    vpos = vmlaq_lane_f32(vpos, b2, hi, 0);
                    if (__builtin_expect(w1i != 128U, 0))
                        vpos = vmulq_lane_f32(vpos, vld1_dup_f32(&s_u8_div128[w1i]), 0);
                } else {
                    float32x4_t bp0 = vmlaq_lane_f32(a3, a0, lo, 0);
                    bp0 = vmlaq_lane_f32(bp0, a1, lo, 1);
                    bp0 = vmlaq_lane_f32(bp0, a2, hi, 0);
                    float32x4_t bp1 = vmlaq_lane_f32(b3, b0, lo, 0);
                    bp1 = vmlaq_lane_f32(bp1, b1, lo, 1);
                    bp1 = vmlaq_lane_f32(bp1, b2, hi, 0);
                    vpos = vmlaq_lane_f32(vmulq_lane_f32(bp0, vld1_dup_f32(&s_u8_div128[w0i]), 0),
                                          bp1, vld1_dup_f32(&s_u8_div128[w1i]), 0);
                }
                ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vpos);
            }
        } else {
            const float *bptrs[8];
            #pragma GCC unroll 1
            for (uint32_t b = 0; b < wcnt; ++b)
                bptrs[b] = bones[job->bone_idx[b]];

            for (uint32_t i = 0; i < vcount; ++i, p += step, ++dst) {
                uint8x8_t   u8v  = vld1_u8(p + o_tex);
                uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
                float32x4_t vp   = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
                float32x2_t lo   = vget_low_f32(vp);
                float32x2_t hi   = vget_high_f32(vp);
                float32x4_t vpos = vdupq_n_f32(0.0f);
                #pragma GCC unroll 1
                for (uint32_t b = 0; b < wcnt; ++b) {
                    uint32_t wb = p[b];
                    if (wb == 0U)
                        continue;
                    float32x4_t c0, c1, c2, c3;
                    ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                    float32x4_t bp = vmlaq_lane_f32(c3, c0, lo, 0);
                    bp = vmlaq_lane_f32(bp, c1, lo, 1);
                    bp = vmlaq_lane_f32(bp, c2, hi, 0);
                    vpos = vmlaq_lane_f32(vpos, bp, vld1_dup_f32(&s_u8_div128[wb]), 0);
                }
                ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vpos);
            }
        }
    }
}

static __attribute__((noinline)) void vjob_decode_f32w_f32p(
    const float (* restrict bones)[12],
    const GeVjob * restrict job)
{
    uint32_t     vf       = job->vtype_flags;
    uint32_t     vtype    = vf & 0x00FFFFFFU;
    uint32_t     wcnt     = ((vtype >> 14) & 7U) + 1U;
    uint32_t     vcount   = job->add_verts;
    uint32_t     fstep    = wcnt + 8U;
    uint32_t     o_tex    = wcnt;
    uint32_t     o_nrm    = wcnt + 2U;
    uint32_t     o_pos    = wcnt + 5U;
    uint32_t     def_col  = job->def_col;
    int          rev_nrm  = (vf & GE_VJOB_FLAG_REV_NRM) != 0U;
    int          need_nrm = (vf & GE_VJOB_FLAG_NEED_NRM) != 0U;
    int          uv_id    = (vf & GE_VJOB_FLAG_UV_ID) != 0U;
    float32x2_t  v_uvsc   = { job->us, job->vs };
    float32x2_t  v_uvo    = { job->uo, job->vo };
    const float *fp       = (const float *)job->src;
    GeVertex    *dst      = job->vdst;

    if (need_nrm) {
        if (wcnt == 1U) {
            float32x4_t c0, c1, c2, c3;
            ge_neon_load_bone(bones[job->bone_idx[0]], &c0, &c1, &c2, &c3);
            for (uint32_t i = 0; i < vcount; ++i, fp += 9U, ++dst) {
                if (i + 2U < vcount)
                    __builtin_prefetch(fp + 18U, 0, 0);
                float32x2_t vuv  = uv_id ? vld1_f32(&fp[1])
                                         : vmla_f32(v_uvo, vld1_f32(&fp[1]), v_uvsc);
                float32x4_t vp   = ge_neon_load_f3(&fp[6], (i + 1U) < vcount);
                float32x4_t vn   = vld1q_f32(&fp[3]);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);
                float32x4_t vpos = vmlaq_lane_f32(c3, c0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, c1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, c2, vget_high_f32(vp), 0);
                float32x4_t vnrm = vmulq_lane_f32(c0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, c1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, c2, vget_high_f32(vn), 0);
                if (((const uint32_t *)fp)[0] != 0x3F800000U) {
                    float32x2_t vw = vld1_dup_f32(&fp[0]);
                    vpos = vmulq_lane_f32(vpos, vw, 0);
                    vnrm = vmulq_lane_f32(vnrm, vw, 0);
                }
                if (rev_nrm)
                    vnrm = vnegq_f32(vnrm);
                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        } else {
            /* 2..8-bone lit float skinning: pre-resolved bone ptrs, zero 8x unroll bloat */
            const float *bptrs[8];
            #pragma GCC unroll 1
            for (uint32_t b = 0; b < wcnt; ++b)
                bptrs[b] = bones[job->bone_idx[b]];

            for (uint32_t i = 0; i < vcount; ++i, fp += fstep, ++dst) {
                if (i + 2U < vcount)
                    __builtin_prefetch(fp + fstep * 2U, 0, 0);
                float32x2_t vuv  = uv_id ? vld1_f32(&fp[o_tex])
                                         : vmla_f32(v_uvo, vld1_f32(&fp[o_tex]), v_uvsc);
                float32x4_t vp   = ge_neon_load_f3(&fp[o_pos], (i + 1U) < vcount);
                float32x4_t vn   = vld1q_f32(&fp[o_nrm]);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);

                const uint32_t *wu = (const uint32_t *)fp;
                uint32_t        nz = 0U;
                #pragma GCC unroll 1
                for (uint32_t b = 0; b < wcnt; ++b) {
                    if ((wu[b] & 0x7FFFFFFFU) != 0U)
                        nz |= (1U << b);
                }

                float32x4_t vpos, vnrm;
                if ((nz & (nz - 1U)) == 0U) {
                    if (nz == 0U) {
                        vpos = vdupq_n_f32(0.0f);
                        vnrm = vdupq_n_f32(0.0f);
                    } else {
                        uint32_t    b = (uint32_t)__builtin_ctz(nz);
                        float32x4_t c0, c1, c2, c3;
                        ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                        vpos = vmlaq_lane_f32(c3, c0, vplo, 0);
                        vpos = vmlaq_lane_f32(vpos, c1, vplo, 1);
                        vpos = vmlaq_lane_f32(vpos, c2, vget_high_f32(vp), 0);
                        vnrm = vmulq_lane_f32(c0, vnlo, 0);
                        vnrm = vmlaq_lane_f32(vnrm, c1, vnlo, 1);
                        vnrm = vmlaq_lane_f32(vnrm, c2, vget_high_f32(vn), 0);
                        if (wu[b] != 0x3F800000U) {
                            float32x2_t vw = vld1_dup_f32(&fp[b]);
                            vpos = vmulq_lane_f32(vpos, vw, 0);
                            vnrm = vmulq_lane_f32(vnrm, vw, 0);
                        }
                    }
                } else {
                    uint32_t    b0 = (uint32_t)__builtin_ctz(nz);
                    float32x2_t vw = vld1_dup_f32(&fp[b0]);
                    float32x4_t c0, c1, c2, c3;
                    nz &= nz - 1U;
                    ge_neon_load_bone(bptrs[b0], &c0, &c1, &c2, &c3);
                    float32x4_t m0 = vmulq_lane_f32(c0, vw, 0);
                    float32x4_t m1 = vmulq_lane_f32(c1, vw, 0);
                    float32x4_t m2 = vmulq_lane_f32(c2, vw, 0);
                    float32x4_t m3 = vmulq_lane_f32(c3, vw, 0);

                    #pragma GCC unroll 1
                    while (nz != 0U) {
                        uint32_t b = (uint32_t)__builtin_ctz(nz);
                        nz &= nz - 1U;
                        vw = vld1_dup_f32(&fp[b]);
                        ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                        m0 = vmlaq_lane_f32(m0, c0, vw, 0);
                        m1 = vmlaq_lane_f32(m1, c1, vw, 0);
                        m2 = vmlaq_lane_f32(m2, c2, vw, 0);
                        m3 = vmlaq_lane_f32(m3, c3, vw, 0);
                    }

                    vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
                    vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
                    vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);
                    vnrm = vmulq_lane_f32(m0, vnlo, 0);
                    vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);
                    vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);
                }
                if (rev_nrm)
                    vnrm = vnegq_f32(vnrm);
                ge_store_vert_lit_wc(dst, vuv, def_col, vnrm, vpos);
            }
        }
    } else {
        uint32x2_t   v_nrm_h0 = ge_default_nrm_f16();
        const float *bptrs[8];
        #pragma GCC unroll 1
        for (uint32_t b = 0; b < wcnt; ++b)
            bptrs[b] = bones[job->bone_idx[b]];

        for (uint32_t i = 0; i < vcount; ++i, fp += fstep, ++dst) {
            if (i + 2U < vcount)
                __builtin_prefetch(fp + fstep * 2U, 0, 0);
            float32x2_t vuv  = uv_id ? vld1_f32(&fp[o_tex])
                                     : vmla_f32(v_uvo, vld1_f32(&fp[o_tex]), v_uvsc);
            float32x4_t vp   = ge_neon_load_f3(&fp[o_pos], (i + 1U) < vcount);
            float32x2_t lo   = vget_low_f32(vp);
            float32x2_t hi   = vget_high_f32(vp);
            float32x4_t vpos = vdupq_n_f32(0.0f);
            const uint32_t *wu = (const uint32_t *)fp;
            #pragma GCC unroll 1
            for (uint32_t b = 0; b < wcnt; ++b) {
                if ((wu[b] & 0x7FFFFFFFU) == 0U)
                    continue;
                float32x4_t c0, c1, c2, c3;
                ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                float32x4_t bp = vmlaq_lane_f32(c3, c0, lo, 0);
                bp = vmlaq_lane_f32(bp, c1, lo, 1);
                bp = vmlaq_lane_f32(bp, c2, hi, 0);
                vpos = vmlaq_lane_f32(vpos, bp, vld1_dup_f32(&fp[b]), 0);
            }
            ge_store_vert_unlit_wc(dst, vuv, def_col, v_nrm_h0, vpos);
        }
    }
}

static __attribute__((noinline)) void vjob_decode_generic(
    const float (* restrict bones)[12],
    const GeVjob * restrict job,
    uint32_t *last_vtype,
    GeVtypeLayout *last_vlayout)
{
    uint32_t vf       = job->vtype_flags;
    uint32_t vtype    = vf & 0x00FFFFFFU;
    uint32_t vcount   = job->add_verts;
    uint32_t def_col  = job->def_col;
    int      rev_nrm  = (vf & GE_VJOB_FLAG_REV_NRM) != 0U;
    int      need_nrm = (vf & GE_VJOB_FLAG_NEED_NRM) != 0U;
    int      uv_id    = (vf & GE_VJOB_FLAG_UV_ID) != 0U;
    float    us       = uv_id ? 1.0f : job->us;
    float    vs       = uv_id ? 1.0f : job->vs;
    float    uo       = uv_id ? 0.0f : job->uo;
    float    vo       = uv_id ? 0.0f : job->vo;

    if (vtype != *last_vtype) {
        decode_vtype_layout(vtype, last_vlayout);
        *last_vtype = vtype;
    }
    const GeVtypeLayout *lp = last_vlayout;
    const uint8_t       *p  = job->src;
    GeVertex            *d  = job->vdst;
    uint32_t             step = lp->stride;

    for (uint32_t i = 0; i < vcount; ++i, p += step, ++d) {
        GeRawVert tmp;
        float     wgts[8] = { 0 };
        decode_one_raw_vertex(p, lp, def_col, wgts, &tmp);

        if (lp->wgt_cnt > 0U && !lp->through) {
            float sp[3] = { 0, 0, 0 };
            float sn[3] = { 0, 0, 0 };
            int skin_nrm = (need_nrm && lp->nrm_fmt != 0U);
            for (uint32_t b = 0; b < lp->wgt_cnt; ++b) {
                float w = wgts[b];
                if (w == 0.0f)
                    continue;
                float tp[3], tn[3];
                const float *bm = bones[job->bone_idx[b]];
                mtx43_transform_pt(bm, tmp.pos, tp);
                sp[0] += tp[0] * w; sp[1] += tp[1] * w; sp[2] += tp[2] * w;
                if (skin_nrm) {
                    mtx43_transform_vec(bm, tmp.nrm, tn);
                    sn[0] += tn[0] * w; sn[1] += tn[1] * w; sn[2] += tn[2] * w;
                }
            }
            tmp.pos[0] = sp[0]; tmp.pos[1] = sp[1]; tmp.pos[2] = sp[2];
            if (skin_nrm) {
                tmp.nrm[0] = sn[0]; tmp.nrm[1] = sn[1]; tmp.nrm[2] = sn[2];
            }
        }

        if (rev_nrm && need_nrm && lp->nrm_fmt != 0U) {
            tmp.nrm[0] = -tmp.nrm[0];
            tmp.nrm[1] = -tmp.nrm[1];
            tmp.nrm[2] = -tmp.nrm[2];
        }

        if (!uv_id) {
            tmp.uv[0] = tmp.uv[0] * us + uo;
            tmp.uv[1] = tmp.uv[1] * vs + vo;
        }

        ge_pack_raw_vert_wc(d, &tmp);
    }
}

/* Dedicated NEON skinned decoder for 00x33D (1..8-bone u8w + u8 UV + RGBA8888 + s8 nrm + s16 pos) */
static __attribute__((noinline)) void vjob_decode_u8w_col32_s16p(
    const float (* restrict bones)[12],
    const GeVjob * restrict job)
{
    uint32_t       vf       = job->vtype_flags;
    uint32_t       vtype    = vf & 0x00FFFFFFU;
    uint32_t       wcnt     = ((vtype >> 14) & 7U) + 1U;
    uint32_t       vcount   = job->add_verts;
    int            rev_nrm  = (vf & GE_VJOB_FLAG_REV_NRM) != 0U;
    int            uv_id    = (vf & GE_VJOB_FLAG_UV_ID) != 0U;
    float          us       = uv_id ? (1.0f / 128.0f) : (job->us * (1.0f / 128.0f));
    float          vs       = uv_id ? (1.0f / 128.0f) : (job->vs * (1.0f / 128.0f));
    float          uo       = uv_id ? 0.0f : job->uo;
    float          vo       = uv_id ? 0.0f : job->vo;
    float32x2_t    v_uvsc   = { us, vs };
    float32x2_t    v_uvo    = { uo, vo };
    float32x4_t    v_pscale = vdupq_n_f32(1.0f / 32768.0f);
    float32x4_t    v_nscale = vdupq_n_f32(rev_nrm ? (-1.0f / 128.0f) : (1.0f / 128.0f));
    const uint8_t *p        = job->src;
    GeVertex      *d        = job->vdst;
    uint32_t       o_tex    = wcnt;
    uint32_t       o_col    = (wcnt + 5U) & ~3U;
    uint32_t       o_nrm    = o_col + 4U;
    uint32_t       o_pos    = o_col + 8U;
    uint32_t       step     = o_col + 16U;

    if (wcnt == 1U) {
        float32x4_t c0, c1, c2, c3;
        ge_neon_load_bone(bones[job->bone_idx[0]], &c0, &c1, &c2, &c3);
        for (uint32_t i = 0; i < vcount; ++i, p += 20U, ++d) {
            uint8x8_t   u8v  = vld1_u8(p + 1U);
            uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
            float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
            uint32_t    col  = ge_read_u32(p + 4U);
            float32x4_t vp   = ge_neon_load_s16x3(p + 12U, (i + 1U) < vcount, v_pscale);
            float32x4_t vn   = ge_neon_load_s8x3(p + 8U, v_nscale);
            float32x2_t vplo = vget_low_f32(vp);
            float32x2_t vnlo = vget_low_f32(vn);
            float32x4_t vpos = vmlaq_lane_f32(c3, c0, vplo, 0);
            vpos = vmlaq_lane_f32(vpos, c1, vplo, 1);
            vpos = vmlaq_lane_f32(vpos, c2, vget_high_f32(vp), 0);
            float32x4_t vnrm = vmulq_lane_f32(c0, vnlo, 0);
            vnrm = vmlaq_lane_f32(vnrm, c1, vnlo, 1);
            vnrm = vmlaq_lane_f32(vnrm, c2, vget_high_f32(vn), 0);
            if (__builtin_expect(p[0] != 128U, 0)) {
                float32x2_t vw = vld1_dup_f32(&s_u8_div128[p[0]]);
                vpos = vmulq_lane_f32(vpos, vw, 0);
                vnrm = vmulq_lane_f32(vnrm, vw, 0);
            }
            ge_store_vert_lit_wc(d, vuv, col, vnrm, vpos);
        }
        return;
    }

    const float *bptrs[8];
    #pragma GCC unroll 1
    for (uint32_t b = 0; b < wcnt; ++b)
        bptrs[b] = bones[job->bone_idx[b]];

    for (uint32_t i = 0; i < vcount; ++i, p += step, ++d) {
        uint8x8_t   u8v  = vld1_u8(p + o_tex);
        uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
        float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
        uint32_t    col  = ge_read_u32(p + o_col);
        float32x4_t vp   = ge_neon_load_s16x3(p + o_pos, (i + 1U) < vcount, v_pscale);
        float32x4_t vn   = ge_neon_load_s8x3(p + o_nrm, v_nscale);
        float32x2_t vplo = vget_low_f32(vp);
        float32x2_t vnlo = vget_low_f32(vn);

        uint32_t nz = 0U;
        #pragma GCC unroll 1
        for (uint32_t b = 0; b < wcnt; ++b) {
            if (p[b] != 0U)
                nz |= (1U << b);
        }

        float32x4_t vpos, vnrm;
        if ((nz & (nz - 1U)) == 0U) {
            if (nz == 0U) {
                vpos = vdupq_n_f32(0.0f);
                vnrm = vdupq_n_f32(0.0f);
            } else {
                uint32_t    b  = (uint32_t)__builtin_ctz(nz);
                uint32_t    wb = p[b];
                float32x4_t c0, c1, c2, c3;
                ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                vpos = vmlaq_lane_f32(c3, c0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, c1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, c2, vget_high_f32(vp), 0);
                vnrm = vmulq_lane_f32(c0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, c1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, c2, vget_high_f32(vn), 0);
                if (__builtin_expect(wb != 128U, 0)) {
                    float32x2_t vw = vld1_dup_f32(&s_u8_div128[wb]);
                    vpos = vmulq_lane_f32(vpos, vw, 0);
                    vnrm = vmulq_lane_f32(vnrm, vw, 0);
                }
            }
        } else {
            uint32_t    b0 = (uint32_t)__builtin_ctz(nz);
            float32x2_t vw = vld1_dup_f32(&s_u8_div128[p[b0]]);
            float32x4_t c0, c1, c2, c3;
            nz &= nz - 1U;
            ge_neon_load_bone(bptrs[b0], &c0, &c1, &c2, &c3);
            float32x4_t m0 = vmulq_lane_f32(c0, vw, 0);
            float32x4_t m1 = vmulq_lane_f32(c1, vw, 0);
            float32x4_t m2 = vmulq_lane_f32(c2, vw, 0);
            float32x4_t m3 = vmulq_lane_f32(c3, vw, 0);

            #pragma GCC unroll 1
            while (nz != 0U) {
                uint32_t b = (uint32_t)__builtin_ctz(nz);
                nz &= nz - 1U;
                vw = vld1_dup_f32(&s_u8_div128[p[b]]);
                ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                m0 = vmlaq_lane_f32(m0, c0, vw, 0);
                m1 = vmlaq_lane_f32(m1, c1, vw, 0);
                m2 = vmlaq_lane_f32(m2, c2, vw, 0);
                m3 = vmlaq_lane_f32(m3, c3, vw, 0);
            }

            vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
            vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
            vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);
            vnrm = vmulq_lane_f32(m0, vnlo, 0);
            vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);
            vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);
        }
        ge_store_vert_lit_wc(d, vuv, col, vnrm, vpos);
    }
}

/* Dedicated NEON unskinned decoder for 0001BE (u16 UV + ABGR8888 + s8 nrm + f32 pos, stride=24) */
static __attribute__((noinline)) void vjob_decode_0001be(const GeVjob * restrict job)
{
    uint32_t       vf       = job->vtype_flags;
    uint32_t       vcount   = job->add_verts;
    int            rev_nrm  = (vf & GE_VJOB_FLAG_REV_NRM) != 0U;
    int            need_nrm = (vf & GE_VJOB_FLAG_NEED_NRM) != 0U;
    int            uv_id    = (vf & GE_VJOB_FLAG_UV_ID) != 0U;
    float          us       = uv_id ? (1.0f / 32768.0f) : (job->us * (1.0f / 32768.0f));
    float          vs       = uv_id ? (1.0f / 32768.0f) : (job->vs * (1.0f / 32768.0f));
    float          uo       = uv_id ? 0.0f : job->uo;
    float          vo       = uv_id ? 0.0f : job->vo;
    float32x2_t    v_uvsc   = { us, vs };
    float32x2_t    v_uvo    = { uo, vo };
    const uint8_t *p        = job->src;
    GeVertex      *d        = job->vdst;

    if (need_nrm) {
        float32x4_t v_nscale = vdupq_n_f32(rev_nrm ? (-1.0f / 128.0f) : (1.0f / 128.0f));
        for (uint32_t i = 0; i < vcount; ++i, p += 24U, ++d) {
            if (i + 2U < vcount)
                __builtin_prefetch(p + 48U, 0, 0);
            uint16x4_t  u16v = vld1_u16((const uint16_t *)p);
            float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(vmovl_u16(u16v))), v_uvsc);
            uint32_t    col  = ge_read_u32(p + 4U);
            float32x4_t vn   = ge_neon_load_s8x3(p + 8U, v_nscale);
            float32x4_t vp   = ge_neon_load_f3((const float *)(p + 12U), (i + 1U) < vcount);
            ge_store_vert_lit_wc(d, vuv, col, vn, vp);
        }
    } else {
        uint32x2_t v_nrm_h0 = ge_default_nrm_f16();
        for (uint32_t i = 0; i < vcount; ++i, p += 24U, ++d) {
            if (i + 2U < vcount)
                __builtin_prefetch(p + 48U, 0, 0);
            uint16x4_t  u16v = vld1_u16((const uint16_t *)p);
            float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(vmovl_u16(u16v))), v_uvsc);
            uint32_t    col  = ge_read_u32(p + 4U);
            float32x4_t vp   = ge_neon_load_f3((const float *)(p + 12U), (i + 1U) < vcount);
            ge_store_vert_unlit_wc(d, vuv, col, v_nrm_h0, vp);
        }
    }
}

/* Dedicated NEON skinned decoder for 00x7BE (1..8 f32w + u16 UV + ABGR8888 + s8 nrm + f32 pos) */
static __attribute__((noinline)) void vjob_decode_f32w_col32_f32p(
    const float (* restrict bones)[12],
    const GeVjob * restrict job)
{
    uint32_t       vf       = job->vtype_flags;
    uint32_t       vtype    = vf & 0x00FFFFFFU;
    uint32_t       wcnt     = ((vtype >> 14) & 7U) + 1U;
    uint32_t       vcount   = job->add_verts;
    int            rev_nrm  = (vf & GE_VJOB_FLAG_REV_NRM) != 0U;
    int            need_nrm = (vf & GE_VJOB_FLAG_NEED_NRM) != 0U;
    int            uv_id    = (vf & GE_VJOB_FLAG_UV_ID) != 0U;
    float          us       = uv_id ? (1.0f / 32768.0f) : (job->us * (1.0f / 32768.0f));
    float          vs       = uv_id ? (1.0f / 32768.0f) : (job->vs * (1.0f / 32768.0f));
    float          uo       = uv_id ? 0.0f : job->uo;
    float          vo       = uv_id ? 0.0f : job->vo;
    float32x2_t    v_uvsc   = { us, vs };
    float32x2_t    v_uvo    = { uo, vo };
    uint32_t       o_tex    = wcnt * 4U;
    uint32_t       o_col    = o_tex + 4U;
    uint32_t       o_nrm    = o_tex + 8U;
    uint32_t       o_pos    = o_tex + 12U;
    uint32_t       step     = o_tex + 24U;
    const uint8_t *p        = job->src;
    GeVertex      *d        = job->vdst;

    if (need_nrm) {
        float32x4_t v_nscale = vdupq_n_f32(rev_nrm ? (-1.0f / 128.0f) : (1.0f / 128.0f));

        if (wcnt == 1U) {
            float32x4_t c0, c1, c2, c3;
            ge_neon_load_bone(bones[job->bone_idx[0]], &c0, &c1, &c2, &c3);
            for (uint32_t i = 0; i < vcount; ++i, p += 28U, ++d) {
                if (i + 2U < vcount)
                    __builtin_prefetch(p + 56U, 0, 0);
                uint16x4_t  u16v = vld1_u16((const uint16_t *)(p + 4U));
                float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(vmovl_u16(u16v))), v_uvsc);
                uint32_t    col  = ge_read_u32(p + 8U);
                float32x4_t vn   = ge_neon_load_s8x3(p + 12U, v_nscale);
                float32x4_t vp   = ge_neon_load_f3((const float *)(p + 16U), (i + 1U) < vcount);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);
                float32x4_t vpos = vmlaq_lane_f32(c3, c0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, c1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, c2, vget_high_f32(vp), 0);
                float32x4_t vnrm = vmulq_lane_f32(c0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, c1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, c2, vget_high_f32(vn), 0);
                if (__builtin_expect(((const uint32_t *)p)[0] != 0x3F800000U, 0)) {
                    float32x2_t vw = vld1_dup_f32((const float *)p);
                    vpos = vmulq_lane_f32(vpos, vw, 0);
                    vnrm = vmulq_lane_f32(vnrm, vw, 0);
                }
                ge_store_vert_lit_wc(d, vuv, col, vnrm, vpos);
            }
            return;
        }

        const float *bptrs[8];
        #pragma GCC unroll 1
        for (uint32_t b = 0; b < wcnt; ++b)
            bptrs[b] = bones[job->bone_idx[b]];

        for (uint32_t i = 0; i < vcount; ++i, p += step, ++d) {
            if (i + 2U < vcount)
                __builtin_prefetch(p + step * 2U, 0, 0);
            uint16x4_t  u16v = vld1_u16((const uint16_t *)(p + o_tex));
            float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(vmovl_u16(u16v))), v_uvsc);
            uint32_t    col  = ge_read_u32(p + o_col);
            float32x4_t vn   = ge_neon_load_s8x3(p + o_nrm, v_nscale);
            float32x4_t vp   = ge_neon_load_f3((const float *)(p + o_pos), (i + 1U) < vcount);
            float32x2_t vplo = vget_low_f32(vp);
            float32x2_t vnlo = vget_low_f32(vn);

            const float    *wf = (const float *)p;
            const uint32_t *wu = (const uint32_t *)p;
            uint32_t        nz = 0U;
            #pragma GCC unroll 1
            for (uint32_t b = 0; b < wcnt; ++b) {
                if ((wu[b] & 0x7FFFFFFFU) != 0U)
                    nz |= (1U << b);
            }

            float32x4_t vpos, vnrm;
            if ((nz & (nz - 1U)) == 0U) {
                if (nz == 0U) {
                    vpos = vdupq_n_f32(0.0f);
                    vnrm = vdupq_n_f32(0.0f);
                } else {
                    uint32_t    b = (uint32_t)__builtin_ctz(nz);
                    float32x4_t c0, c1, c2, c3;
                    ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                    vpos = vmlaq_lane_f32(c3, c0, vplo, 0);
                    vpos = vmlaq_lane_f32(vpos, c1, vplo, 1);
                    vpos = vmlaq_lane_f32(vpos, c2, vget_high_f32(vp), 0);
                    vnrm = vmulq_lane_f32(c0, vnlo, 0);
                    vnrm = vmlaq_lane_f32(vnrm, c1, vnlo, 1);
                    vnrm = vmlaq_lane_f32(vnrm, c2, vget_high_f32(vn), 0);
                    if (__builtin_expect(wu[b] != 0x3F800000U, 0)) {
                        float32x2_t vw = vld1_dup_f32(&wf[b]);
                        vpos = vmulq_lane_f32(vpos, vw, 0);
                        vnrm = vmulq_lane_f32(vnrm, vw, 0);
                    }
                }
            } else {
                uint32_t    b0 = (uint32_t)__builtin_ctz(nz);
                float32x2_t vw = vld1_dup_f32(&wf[b0]);
                float32x4_t c0, c1, c2, c3;
                nz &= nz - 1U;
                ge_neon_load_bone(bptrs[b0], &c0, &c1, &c2, &c3);
                float32x4_t m0 = vmulq_lane_f32(c0, vw, 0);
                float32x4_t m1 = vmulq_lane_f32(c1, vw, 0);
                float32x4_t m2 = vmulq_lane_f32(c2, vw, 0);
                float32x4_t m3 = vmulq_lane_f32(c3, vw, 0);

                #pragma GCC unroll 1
                while (nz != 0U) {
                    uint32_t b = (uint32_t)__builtin_ctz(nz);
                    nz &= nz - 1U;
                    vw = vld1_dup_f32(&wf[b]);
                    ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                    m0 = vmlaq_lane_f32(m0, c0, vw, 0);
                    m1 = vmlaq_lane_f32(m1, c1, vw, 0);
                    m2 = vmlaq_lane_f32(m2, c2, vw, 0);
                    m3 = vmlaq_lane_f32(m3, c3, vw, 0);
                }

                vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);
                vnrm = vmulq_lane_f32(m0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);
            }
            ge_store_vert_lit_wc(d, vuv, col, vnrm, vpos);
        }
    } else {
        uint32x2_t   v_nrm_h0 = ge_default_nrm_f16();
        const float *bptrs[8];
        #pragma GCC unroll 1
        for (uint32_t b = 0; b < wcnt; ++b)
            bptrs[b] = bones[job->bone_idx[b]];

        for (uint32_t i = 0; i < vcount; ++i, p += step, ++d) {
            if (i + 2U < vcount)
                __builtin_prefetch(p + step * 2U, 0, 0);
            uint16x4_t  u16v = vld1_u16((const uint16_t *)(p + o_tex));
            float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(vmovl_u16(u16v))), v_uvsc);
            uint32_t    col  = ge_read_u32(p + o_col);
            float32x4_t vp   = ge_neon_load_f3((const float *)(p + o_pos), (i + 1U) < vcount);
            float32x2_t lo   = vget_low_f32(vp);
            float32x2_t hi   = vget_high_f32(vp);
            float32x4_t vpos = vdupq_n_f32(0.0f);
            const float    *wf = (const float *)p;
            const uint32_t *wu = (const uint32_t *)p;
            #pragma GCC unroll 1
            for (uint32_t b = 0; b < wcnt; ++b) {
                if ((wu[b] & 0x7FFFFFFFU) == 0U)
                    continue;
                float32x4_t c0, c1, c2, c3;
                ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                float32x4_t bp = vmlaq_lane_f32(c3, c0, lo, 0);
                bp = vmlaq_lane_f32(bp, c1, lo, 1);
                bp = vmlaq_lane_f32(bp, c2, hi, 0);
                vpos = vmlaq_lane_f32(vpos, bp, vld1_dup_f32(&wf[b]), 0);
            }
            ge_store_vert_unlit_wc(d, vuv, col, v_nrm_h0, vpos);
        }
    }
}

/* Dedicated NEON skinned decoder for 00x7B9 (1..8 f32w + u8 UV + RGBA4444 + s8 nrm + f32 pos) */
static __attribute__((noinline)) void vjob_decode_f32w_4444_f32p(
    const float (* restrict bones)[12],
    const GeVjob * restrict job)
{
    uint32_t       vf       = job->vtype_flags;
    uint32_t       vtype    = vf & 0x00FFFFFFU;
    uint32_t       wcnt     = ((vtype >> 14) & 7U) + 1U;
    uint32_t       vcount   = job->add_verts;
    int            rev_nrm  = (vf & GE_VJOB_FLAG_REV_NRM) != 0U;
    int            need_nrm = (vf & GE_VJOB_FLAG_NEED_NRM) != 0U;
    int            uv_id    = (vf & GE_VJOB_FLAG_UV_ID) != 0U;
    float          us       = uv_id ? (1.0f / 128.0f) : (job->us * (1.0f / 128.0f));
    float          vs       = uv_id ? (1.0f / 128.0f) : (job->vs * (1.0f / 128.0f));
    float          uo       = uv_id ? 0.0f : job->uo;
    float          vo       = uv_id ? 0.0f : job->vo;
    float32x2_t    v_uvsc   = { us, vs };
    float32x2_t    v_uvo    = { uo, vo };
    uint32_t       o_tex    = wcnt * 4U;
    uint32_t       o_col    = o_tex + 2U;
    uint32_t       o_nrm    = o_tex + 4U;
    uint32_t       o_pos    = o_tex + 8U;
    uint32_t       step     = o_tex + 20U;
    const uint8_t *p        = job->src;
    GeVertex      *d        = job->vdst;

    if (need_nrm) {
        float32x4_t v_nscale = vdupq_n_f32(rev_nrm ? (-1.0f / 128.0f) : (1.0f / 128.0f));

        if (wcnt == 1U) {
            float32x4_t c0, c1, c2, c3;
            ge_neon_load_bone(bones[job->bone_idx[0]], &c0, &c1, &c2, &c3);
            for (uint32_t i = 0; i < vcount; ++i, p += 24U, ++d) {
                if (i + 2U < vcount)
                    __builtin_prefetch(p + 48U, 0, 0);
                uint8x8_t   u8v  = vld1_u8(p + 4U);
                uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
                float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
                uint32_t    cv   = ge_read_u16(p + 6U);
                uint32_t    ct   = (cv & 0x000FU) | ((cv & 0x00F0U) << 4)
                                 | ((cv & 0x0F00U) << 8) | ((cv & 0xF000U) << 12);
                uint32_t    col  = ct | (ct << 4);
                float32x4_t vn   = ge_neon_load_s8x3(p + 8U, v_nscale);
                float32x4_t vp   = ge_neon_load_f3((const float *)(p + 12U), (i + 1U) < vcount);
                float32x2_t vplo = vget_low_f32(vp);
                float32x2_t vnlo = vget_low_f32(vn);
                float32x4_t vpos = vmlaq_lane_f32(c3, c0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, c1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, c2, vget_high_f32(vp), 0);
                float32x4_t vnrm = vmulq_lane_f32(c0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, c1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, c2, vget_high_f32(vn), 0);
                if (__builtin_expect(((const uint32_t *)p)[0] != 0x3F800000U, 0)) {
                    float32x2_t vw = vld1_dup_f32((const float *)p);
                    vpos = vmulq_lane_f32(vpos, vw, 0);
                    vnrm = vmulq_lane_f32(vnrm, vw, 0);
                }
                ge_store_vert_lit_wc(d, vuv, col, vnrm, vpos);
            }
            return;
        }

        const float *bptrs[8];
        #pragma GCC unroll 1
        for (uint32_t b = 0; b < wcnt; ++b)
            bptrs[b] = bones[job->bone_idx[b]];

        for (uint32_t i = 0; i < vcount; ++i, p += step, ++d) {
            if (i + 2U < vcount)
                __builtin_prefetch(p + step * 2U, 0, 0);
            uint8x8_t   u8v  = vld1_u8(p + o_tex);
            uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
            float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
            uint32_t    cv   = ge_read_u16(p + o_col);
            uint32_t    ct   = (cv & 0x000FU) | ((cv & 0x00F0U) << 4)
                             | ((cv & 0x0F00U) << 8) | ((cv & 0xF000U) << 12);
            uint32_t    col  = ct | (ct << 4);
            float32x4_t vn   = ge_neon_load_s8x3(p + o_nrm, v_nscale);
            float32x4_t vp   = ge_neon_load_f3((const float *)(p + o_pos), (i + 1U) < vcount);
            float32x2_t vplo = vget_low_f32(vp);
            float32x2_t vnlo = vget_low_f32(vn);

            const float    *wf = (const float *)p;
            const uint32_t *wu = (const uint32_t *)p;
            uint32_t        nz = 0U;
            #pragma GCC unroll 1
            for (uint32_t b = 0; b < wcnt; ++b) {
                if ((wu[b] & 0x7FFFFFFFU) != 0U)
                    nz |= (1U << b);
            }

            float32x4_t vpos, vnrm;
            if ((nz & (nz - 1U)) == 0U) {
                if (nz == 0U) {
                    vpos = vdupq_n_f32(0.0f);
                    vnrm = vdupq_n_f32(0.0f);
                } else {
                    uint32_t    b = (uint32_t)__builtin_ctz(nz);
                    float32x4_t c0, c1, c2, c3;
                    ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                    vpos = vmlaq_lane_f32(c3, c0, vplo, 0);
                    vpos = vmlaq_lane_f32(vpos, c1, vplo, 1);
                    vpos = vmlaq_lane_f32(vpos, c2, vget_high_f32(vp), 0);
                    vnrm = vmulq_lane_f32(c0, vnlo, 0);
                    vnrm = vmlaq_lane_f32(vnrm, c1, vnlo, 1);
                    vnrm = vmlaq_lane_f32(vnrm, c2, vget_high_f32(vn), 0);
                    if (__builtin_expect(wu[b] != 0x3F800000U, 0)) {
                        float32x2_t vw = vld1_dup_f32(&wf[b]);
                        vpos = vmulq_lane_f32(vpos, vw, 0);
                        vnrm = vmulq_lane_f32(vnrm, vw, 0);
                    }
                }
            } else {
                uint32_t    b0 = (uint32_t)__builtin_ctz(nz);
                float32x2_t vw = vld1_dup_f32(&wf[b0]);
                float32x4_t c0, c1, c2, c3;
                nz &= nz - 1U;
                ge_neon_load_bone(bptrs[b0], &c0, &c1, &c2, &c3);
                float32x4_t m0 = vmulq_lane_f32(c0, vw, 0);
                float32x4_t m1 = vmulq_lane_f32(c1, vw, 0);
                float32x4_t m2 = vmulq_lane_f32(c2, vw, 0);
                float32x4_t m3 = vmulq_lane_f32(c3, vw, 0);

                #pragma GCC unroll 1
                while (nz != 0U) {
                    uint32_t b = (uint32_t)__builtin_ctz(nz);
                    nz &= nz - 1U;
                    vw = vld1_dup_f32(&wf[b]);
                    ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                    m0 = vmlaq_lane_f32(m0, c0, vw, 0);
                    m1 = vmlaq_lane_f32(m1, c1, vw, 0);
                    m2 = vmlaq_lane_f32(m2, c2, vw, 0);
                    m3 = vmlaq_lane_f32(m3, c3, vw, 0);
                }

                vpos = vmlaq_lane_f32(m3, m0, vplo, 0);
                vpos = vmlaq_lane_f32(vpos, m1, vplo, 1);
                vpos = vmlaq_lane_f32(vpos, m2, vget_high_f32(vp), 0);
                vnrm = vmulq_lane_f32(m0, vnlo, 0);
                vnrm = vmlaq_lane_f32(vnrm, m1, vnlo, 1);
                vnrm = vmlaq_lane_f32(vnrm, m2, vget_high_f32(vn), 0);
            }
            ge_store_vert_lit_wc(d, vuv, col, vnrm, vpos);
        }
    } else {
        uint32x2_t   v_nrm_h0 = ge_default_nrm_f16();
        const float *bptrs[8];
        #pragma GCC unroll 1
        for (uint32_t b = 0; b < wcnt; ++b)
            bptrs[b] = bones[job->bone_idx[b]];

        for (uint32_t i = 0; i < vcount; ++i, p += step, ++d) {
            if (i + 2U < vcount)
                __builtin_prefetch(p + step * 2U, 0, 0);
            uint8x8_t   u8v  = vld1_u8(p + o_tex);
            uint32x4_t  u32  = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
            float32x2_t vuv  = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
            uint32_t    cv   = ge_read_u16(p + o_col);
            uint32_t    ct   = (cv & 0x000FU) | ((cv & 0x00F0U) << 4)
                             | ((cv & 0x0F00U) << 8) | ((cv & 0xF000U) << 12);
            uint32_t    col  = ct | (ct << 4);
            float32x4_t vp   = ge_neon_load_f3((const float *)(p + o_pos), (i + 1U) < vcount);
            float32x2_t lo   = vget_low_f32(vp);
            float32x2_t hi   = vget_high_f32(vp);
            float32x4_t vpos = vdupq_n_f32(0.0f);
            const float    *wf = (const float *)p;
            const uint32_t *wu = (const uint32_t *)p;
            #pragma GCC unroll 1
            for (uint32_t b = 0; b < wcnt; ++b) {
                if ((wu[b] & 0x7FFFFFFFU) == 0U)
                    continue;
                float32x4_t c0, c1, c2, c3;
                ge_neon_load_bone(bptrs[b], &c0, &c1, &c2, &c3);
                float32x4_t bp = vmlaq_lane_f32(c3, c0, lo, 0);
                bp = vmlaq_lane_f32(bp, c1, lo, 1);
                bp = vmlaq_lane_f32(bp, c2, hi, 0);
                vpos = vmlaq_lane_f32(vpos, bp, vld1_dup_f32(&wf[b]), 0);
            }
            ge_store_vert_unlit_wc(d, vuv, col, v_nrm_h0, vpos);
        }
    }
}

/* ---- One vectorized decoder for every common format, specialized by the compiler ---- */

/* VTYPE bits 11..12: format of the indices */
#define GE_VTYPE_INDEX_BITS 0x00001800U

#define GE_ALIGN_TO(off, a) (((off) + (a) - 1U) & ~((a) - 1U))

/* Unpack a vertex colour: 4 = RGB565, 5 = RGBA5551, 6 = RGBA4444, 7 = RGBA8888 */
static inline __attribute__((always_inline)) uint32_t ge_vertex_color(const uint8_t *p, uint32_t fmt)
{
    if (fmt == 7U)
        return ge_read_u32(p);

    uint32_t v = ge_read_u16(p);
    if (fmt == 6U) {
        uint32_t c = (v & 0x000FU) | ((v & 0x00F0U) << 4) | ((v & 0x0F00U) << 8) | ((v & 0xF000U) << 12);
        return c | (c << 4);
    }

    uint32_t r = v & 0x1FU;
    uint32_t g = (fmt == 4U) ? ((v >> 5) & 0x3FU) : ((v >> 5) & 0x1FU);
    uint32_t b = (fmt == 4U) ? ((v >> 11) & 0x1FU) : ((v >> 10) & 0x1FU);
    uint32_t a = (fmt == 4U || (v & 0x8000U) != 0U) ? 0xFF000000U : 0U;

    r = (r << 3) | (r >> 2);
    g = (fmt == 4U) ? ((g << 2) | (g >> 4)) : ((g << 3) | (g >> 2));
    b = (b << 3) | (b >> 2);
    return a | (b << 16) | (g << 8) | r;
}

/* Blend up to 8 bones into one matrix, given as columns. Weights are bytes (1/128), 16 bits (1/32768) or floats */
static inline __attribute__((always_inline)) void ge_blend_bones(
    const float * const *bones, const uint8_t *weights, uint32_t wgt, uint32_t count, float32x4_t m[4])
{
    const float *fweights = (const float *)(const void *)weights;
    int          first    = 1;
    for (uint32_t b = 0; b < count; ++b) {
        float32x2_t w;
        if (wgt == 2U) {
            uint32_t raw = ge_read_u16(weights + b * 2U);
            if (raw == 0U)
                continue;
            w = vcvt_n_f32_u32(vdup_n_u32(raw), 15);
        } else {
            const float *weight = (wgt == 3U) ? &fweights[b] : &s_u8_div128[weights[b]];
            if ((wgt == 3U) ? ((ge_read_u32((const uint8_t *)weight) << 1) == 0U) : (weights[b] == 0U))
                continue;
            w = vld1_dup_f32(weight);
        }
        float32x4_t c0, c1, c2, c3;
        ge_neon_load_bone(bones[b], &c0, &c1, &c2, &c3);
        if (first) {
            m[0]  = vmulq_lane_f32(c0, w, 0);
            m[1]  = vmulq_lane_f32(c1, w, 0);
            m[2]  = vmulq_lane_f32(c2, w, 0);
            m[3]  = vmulq_lane_f32(c3, w, 0);
            first = 0;
        } else {
            m[0] = vmlaq_lane_f32(m[0], c0, w, 0);
            m[1] = vmlaq_lane_f32(m[1], c1, w, 0);
            m[2] = vmlaq_lane_f32(m[2], c2, w, 0);
            m[3] = vmlaq_lane_f32(m[3], c3, w, 0);
        }
    }
    if (first)
        m[0] = m[1] = m[2] = m[3] = vdupq_n_f32(0.0f);
}

/* Screen coordinates of a through-mode vertex: signed X and Y, unsigned Z */
static inline float32x4_t ge_neon_load_through_s16(const uint8_t *p)
{
    float32x2_t xy = {
        (float)ge_read_s16(p + 0U),
        (float)ge_read_s16(p + 2U)
    };
    float32x2_t z = { (float)ge_read_u16(p + 4U), 0.0f };
    return vcombine_f32(xy, z);
}

/*
 * The format arguments are constants at every call, so each call compiles to a loop without
 * any format checks. wgt: format of the weights, as many as the vertex type says.
 */
static inline __attribute__((always_inline)) void vjob_decode_format(
    const float (* restrict bones)[12], const GeVjob * restrict job,
    uint32_t tex, uint32_t col, uint32_t nrm, uint32_t pos, uint32_t wgt, int through)
{
    static const uint32_t col_size[8] = { 0U, 0U, 0U, 0U, 2U, 2U, 2U, 4U };

    uint32_t       vf       = job->vtype_flags;
    uint32_t       vcount   = job->add_verts;
    uint32_t       def_col  = job->def_col;
    int            uv_id    = (vf & GE_VJOB_FLAG_UV_ID) != 0U;
    int            use_nrm  = nrm != 0U && (vf & GE_VJOB_FLAG_NEED_NRM) != 0U;
    float          nrm_sign = (vf & GE_VJOB_FLAG_REV_NRM) ? -1.0f : 1.0f;
    const uint8_t *p        = job->src;
    GeVertex      *d        = job->vdst;

    /* Same layout rules as decode_vtype_layout() */
    uint32_t tex_unit = (tex == 3U) ? 4U : tex;
    uint32_t col_unit = col_size[col];
    uint32_t nrm_unit = (nrm == 3U) ? 4U : nrm;
    uint32_t pos_unit = (pos == 3U) ? 4U : pos;
    uint32_t wgt_unit = (wgt == 3U) ? 4U : wgt;
    uint32_t wcnt     = wgt ? (((vf >> 14) & 7U) + 1U) : 0U;
    uint32_t o_tex    = tex ? GE_ALIGN_TO(wcnt * wgt_unit, tex_unit) : (wcnt * wgt_unit);
    uint32_t o_col    = col ? GE_ALIGN_TO(o_tex + 2U * tex_unit, col_unit) : (o_tex + 2U * tex_unit);
    uint32_t o_nrm    = nrm ? GE_ALIGN_TO(o_col + col_unit, nrm_unit) : (o_col + col_unit);
    uint32_t o_pos    = GE_ALIGN_TO(o_nrm + 3U * nrm_unit, pos_unit);
    uint32_t widest   = (tex_unit > pos_unit) ? tex_unit : pos_unit;
    if (col_unit > widest)
        widest = col_unit;
    if (wgt_unit > widest)
        widest = wgt_unit;
    uint32_t step     = GE_ALIGN_TO(o_pos + 3U * pos_unit, widest);

    float       unit   = through ? 1.0f : (tex == 1U) ? (1.0f / 128.0f) : (tex == 2U) ? (1.0f / 32768.0f) : 1.0f;
    float32x2_t uv_mul = { uv_id ? unit : (job->us * unit), uv_id ? unit : (job->vs * unit) };
    float32x2_t uv_add = { uv_id ? 0.0f : job->uo, uv_id ? 0.0f : job->vo };
    float32x4_t p_mul  = vdupq_n_f32(1.0f / 32768.0f);
    float32x4_t n_mul  = vdupq_n_f32(nrm_sign * (1.0f / 128.0f));
    uint32x2_t  no_nrm = vdup_n_u32(0U);

    const float *bone_ptr[8];
    for (uint32_t b = 0; b < wcnt; ++b)
        bone_ptr[b] = bones[job->bone_idx[b]];

    for (uint32_t i = 0; i < vcount; ++i, p += step, ++d) {
        int more = (i + 1U) < vcount;
        __builtin_prefetch(p + 96U, 0, 0);

        float32x2_t uv;
        if (tex == 1U) {
            uint32x4_t t = vmovl_u16(vget_low_u16(vmovl_u8(vld1_u8(p + o_tex))));
            uv = vcvt_f32_u32(vget_low_u32(t));
        } else if (tex == 2U) {
            uint32x4_t t = vmovl_u16(vreinterpret_u16_u32(vdup_n_u32(ge_read_u32(p + o_tex))));
            uv = vcvt_f32_u32(vget_low_u32(t));
        } else if (tex == 3U) {
            uv = vld1_f32((const float *)(p + o_tex));
        } else {
            uv = vdup_n_f32(0.0f);
        }
        uv = vmla_f32(uv_add, uv, uv_mul);

        uint32_t    c = (col != 0U) ? ge_vertex_color(p + o_col, col) : def_col;
        float32x4_t v = through     ? ge_neon_load_through_s16(p + o_pos)
                      : (pos == 2U) ? ge_neon_load_s16x3(p + o_pos, more, p_mul)
                                    : ge_neon_load_f3((const float *)(p + o_pos), more);
        float32x4_t n = use_nrm ? ge_neon_load_s8x3(p + o_nrm, n_mul) : vdupq_n_f32(0.0f);

        if (wgt != 0U) {
            float32x4_t m[4];
            ge_blend_bones(bone_ptr, p, wgt, wcnt, m);

            float32x2_t xy = vget_low_f32(v);
            float32x2_t z  = vget_high_f32(v);
            v = vmlaq_lane_f32(m[3], m[0], xy, 0);
            v = vmlaq_lane_f32(v, m[1], xy, 1);
            v = vmlaq_lane_f32(v, m[2], z, 0);
            if (use_nrm) {
                xy = vget_low_f32(n);
                z  = vget_high_f32(n);
                n  = vmulq_lane_f32(m[0], xy, 0);
                n  = vmlaq_lane_f32(n, m[1], xy, 1);
                n  = vmlaq_lane_f32(n, m[2], z, 0);
            }
        }

        if (use_nrm)
            ge_store_vert_lit_wc(d, uv, c, n, v);
        else
            ge_store_vert_unlit_wc(d, uv, c, no_nrm, v);
    }
}

/* Returns 0 for a format that has to take the generic path */
static __attribute__((noinline)) int vjob_decode_common(const float (* restrict bones)[12],
                                                        const GeVjob * restrict job)
{
    /* Everything but the number of weights. Morphing, indices and through mode are not here */
    uint32_t key     = job->vtype_flags & 0x009C07FFU;
    int      aligned = ((uintptr_t)job->src & 3U) == 0U;

    /*                                             tex col nrm pos wgt through */
    switch (key) {
    case 0x000112U: vjob_decode_format(bones, job, 2U, 4U, 0U, 2U, 0U, 0); return 1;    /* Prince of Persia */
    case 0x000122U: vjob_decode_format(bones, job, 2U, 0U, 1U, 2U, 0U, 0); return 1;
    case 0x000115U: vjob_decode_format(bones, job, 1U, 5U, 0U, 2U, 0U, 0); return 1;    /* GTA */
    case 0x000121U: vjob_decode_format(bones, job, 1U, 0U, 1U, 2U, 0U, 0); return 1;
    case 0x00011EU: vjob_decode_format(bones, job, 2U, 7U, 0U, 2U, 0U, 0); return 1;
    case 0x00011AU: vjob_decode_format(bones, job, 2U, 6U, 0U, 2U, 0U, 0); return 1;    /* Monster Hunter */
    case 0x000322U: vjob_decode_format(bones, job, 2U, 0U, 1U, 2U, 1U, 0); return 1;
    case 0x00011CU: vjob_decode_format(bones, job, 0U, 7U, 0U, 2U, 0U, 0); return 1;    /* MotorStorm */
    case 0x00013EU: vjob_decode_format(bones, job, 2U, 7U, 1U, 2U, 0U, 0); return 1;
    case 0x00051CU: vjob_decode_format(bones, job, 0U, 7U, 0U, 2U, 2U, 0); return 1;
    case 0x00051EU: vjob_decode_format(bones, job, 2U, 7U, 0U, 2U, 2U, 0); return 1;
    case 0x00053EU: vjob_decode_format(bones, job, 2U, 7U, 1U, 2U, 2U, 0); return 1;
    case 0x00031EU: vjob_decode_format(bones, job, 2U, 7U, 0U, 2U, 1U, 0); return 1;    /* The Simpsons Game */
    case 0x80011CU: vjob_decode_format(bones, job, 0U, 7U, 0U, 2U, 0U, 1); return 1;
    case 0x80011AU: vjob_decode_format(bones, job, 2U, 6U, 0U, 2U, 0U, 1); return 1;    /* 2D */
    case 0x80011EU: vjob_decode_format(bones, job, 2U, 7U, 0U, 2U, 0U, 1); return 1;
    default:
        break;
    }
    if (!aligned)
        return 0;

    switch (key) {
    case 0x0003A3U: vjob_decode_format(bones, job, 3U, 0U, 1U, 3U, 1U, 0); return 1;    /* Prince of Persia */
    case 0x0003A2U: vjob_decode_format(bones, job, 2U, 0U, 1U, 3U, 1U, 0); return 1;    /* MotorStorm */
    case 0x00039FU: vjob_decode_format(bones, job, 3U, 7U, 0U, 3U, 1U, 0); return 1;
    case 0x00019EU: vjob_decode_format(bones, job, 2U, 7U, 0U, 3U, 0U, 0); return 1;
    case 0x0001BAU: vjob_decode_format(bones, job, 2U, 6U, 1U, 3U, 0U, 0); return 1;    /* Onechanbara Special */
    case 0x0001BBU: vjob_decode_format(bones, job, 3U, 6U, 1U, 3U, 0U, 0); return 1;
    case 0x0003BBU: vjob_decode_format(bones, job, 3U, 6U, 1U, 3U, 1U, 0); return 1;
    case 0x000183U: vjob_decode_format(bones, job, 3U, 0U, 0U, 3U, 0U, 0); return 1;
    case 0x0001A3U: vjob_decode_format(bones, job, 3U, 0U, 1U, 3U, 0U, 0); return 1;
    case 0x0001BFU: vjob_decode_format(bones, job, 3U, 7U, 1U, 3U, 0U, 0); return 1;
    case 0x00011FU: vjob_decode_format(bones, job, 3U, 7U, 0U, 2U, 0U, 0); return 1;    /* Crisis Core */
    case 0x000723U: vjob_decode_format(bones, job, 3U, 0U, 1U, 2U, 3U, 0); return 1;
    default:
        return 0;
    }
}

#if GE_DEBUG_DRAWS
/* Compare the vectorized decoder with the plain one on every 61st job */
static void vjob_verify_common(const float (* restrict bones)[12], const GeVjob * restrict job)
{
    static uint32_t s_tick, s_logged;
    GeVertex        want[16];
    GeVjob          copy;
    uint32_t        vtype = 0xFFFFFFFFU;
    GeVtypeLayout   layout;

    if ((++s_tick % 61U) != 0U || s_logged >= 12U)
        return;
    copy      = *job;
    copy.vdst = want;
    if (copy.add_verts > 16U)
        copy.add_verts = 16U;
    vjob_decode_generic(bones, &copy, &vtype, &layout);

    int lit = (job->vtype_flags & GE_VJOB_FLAG_NEED_NRM) != 0U;
    for (uint32_t i = 0; i < copy.add_verts; ++i) {
        const GeVertex *a  = &job->vdst[i];
        const GeVertex *b  = &want[i];
        int             ok = a->col == b->col;
        for (uint32_t k = 0; k < 3U; ++k) {
            float e = 1e-4f + 1e-4f * __builtin_fabsf(b->pos[k]);
            ok = ok && __builtin_fabsf(a->pos[k] - b->pos[k]) <= e;
            ok = ok && (!lit || __builtin_abs((int)a->nrm[k] - (int)b->nrm[k]) <= 8 ||
                        ((a->nrm[k] | b->nrm[k]) & 0x7FFFU) < 0x1000U);
        }
        for (uint32_t k = 0; k < 2U; ++k)
            ok = ok && __builtin_fabsf(a->uv[k] - b->uv[k]) <= 1e-4f + 1e-4f * __builtin_fabsf(b->uv[k]);
        if (!ok) {
            s_logged++;
            geBootLog("[vtx] vt=%06X v%u/%u col=%08X/%08X pos=%f,%f,%f/%f,%f,%f uv=%f,%f/%f,%f nrm=%04X/%04X\n",
                      (unsigned)(job->vtype_flags & 0xFFFFFFU), (unsigned)i, (unsigned)job->add_verts,
                      (unsigned)a->col, (unsigned)b->col,
                      (double)a->pos[0], (double)a->pos[1], (double)a->pos[2],
                      (double)b->pos[0], (double)b->pos[1], (double)b->pos[2],
                      (double)a->uv[0], (double)a->uv[1], (double)b->uv[0], (double)b->uv[1],
                      (unsigned)a->nrm[0], (unsigned)b->nrm[0]);
            return;
        }
    }
}
#else
#define vjob_verify_common(bones, job)  ((void)0)
#endif

/* VTYPE bits 18..20: number of morph targets - 1 */
#define GE_VTYPE_MORPH_BITS 0x001C0000U

/* Morphing the vertex workers can do: 16-bit texture coordinates, 8-bit normals, 16-bit positions */
static inline int ge_morph_on_workers(uint32_t vtype)
{
    return (vtype & ~GE_VTYPE_MORPH_BITS) == 0x000122U &&
           ((vtype & GE_VTYPE_MORPH_BITS) >> 18) < GE_VJOB_MORPH_TARGETS;
}

/* Spectators of MotorStorm: Arctic Edge. Every target is a whole vertex, one after another */
static __attribute__((noinline)) void vjob_decode_morph(const GeVjob * restrict job)
{
    const uint32_t stride  = 14U;
    uint32_t       vf      = job->vtype_flags;
    uint32_t       targets = ((vf & GE_VTYPE_MORPH_BITS) >> 18) + 1U;
    int            uv_id   = (vf & GE_VJOB_FLAG_UV_ID) != 0U;
    float          nrm_mul = (vf & GE_VJOB_FLAG_REV_NRM) ? (-1.0f / 128.0f) : (1.0f / 128.0f);
    float32x2_t    uv_mul  = { uv_id ? 1.0f : job->us, uv_id ? 1.0f : job->vs };
    float32x2_t    uv_add  = { uv_id ? 0.0f : job->uo, uv_id ? 0.0f : job->vo };
    const uint8_t *p       = job->src;
    GeVertex      *d       = job->vdst;

    float weights[GE_VJOB_MORPH_TARGETS];
    __builtin_memcpy(weights, job->bone_idx, sizeof(weights));

    float32x4_t pos_mul[GE_VJOB_MORPH_TARGETS];
    float32x4_t dir_mul[GE_VJOB_MORPH_TARGETS];
    for (uint32_t m = 0; m < targets; ++m) {
        pos_mul[m] = vdupq_n_f32(weights[m] * (1.0f / 32768.0f));
        dir_mul[m] = vdupq_n_f32(weights[m] * nrm_mul);
    }

    for (uint32_t i = 0; i < job->add_verts; ++i, ++d) {
        float32x4_t pos = vdupq_n_f32(0.0f);
        float32x4_t nrm = vdupq_n_f32(0.0f);
        float32x2_t uv  = vdup_n_f32(0.0f);
        for (uint32_t m = 0; m < targets; ++m, p += stride) {
            int more = (i + 1U) < job->add_verts;
            __builtin_prefetch(p + 96U, 0, 0);

            uint32x4_t t = vmovl_u16(vreinterpret_u16_u32(vdup_n_u32(ge_read_u32(p))));
            uv  = vmla_f32(uv, vcvt_f32_u32(vget_low_u32(t)), vget_low_f32(pos_mul[m]));
            nrm = vaddq_f32(nrm, ge_neon_load_s8x3(p + 4U, dir_mul[m]));
            pos = vaddq_f32(pos, ge_neon_load_s16x3(p + 8U, more, pos_mul[m]));
        }
        ge_store_vert_lit_wc(d, vmla_f32(uv_add, uv, uv_mul), job->def_col, nrm, pos);
    }
}

/* Indices of a job whose triangles have to face the other way than those of its batch */
static __attribute__((noinline)) void emit_flipped_triangles(const GeVjob * restrict job, uint32_t ptype,
                                                             const GeVjobIndices * restrict ix)
{
    uint16_t *iw   = job->iw;
    uint32_t  tris = job->add_idxs / 3U;

    for (uint32_t t = 0; t < tris; ++t, iw += 3U) {
        uint32_t v[3];
        if (ptype == GE_PRIM_TRIANGLE_STRIP) {
            v[0] = t + (t & 1U);
            v[1] = t + 1U - (t & 1U);
            v[2] = t + 2U;
        } else if (ptype == GE_PRIM_TRIANGLE_FAN) {
            v[0] = 0U;
            v[1] = t + 1U;
            v[2] = t + 2U;
        } else {
            v[0] = t * 3U;
            v[1] = t * 3U + 1U;
            v[2] = t * 3U + 2U;
        }

        uint16_t out[3];
        for (uint32_t k = 0; k < 3U; ++k) {
            out[k] = (ix->src != NULL)
                   ? ge_fetch_remap_idx(ix->src, !ix->wide, v[k], ix->first, job->add_verts, job->base)
                   : (uint16_t)(job->base + v[k]);
        }
        iw[0] = out[1];
        iw[1] = out[0];
        iw[2] = out[2];
    }
}

/* Turn an indexed draw into a plain one: put the vertices it names in a row */
static const GeVjob *vjob_gather(const GeVjob *job, const GeVjobIndices *ix, GeVjob *plain, uint8_t *buf)
{
    uint32_t size  = ix->gather;
    uint32_t count = job->vcount;
    uint8_t *d     = buf;

    for (uint32_t i = 0; i < count; ++i, d += size) {
        uint32_t vi = ix->wide ? ge_read_u16(ix->src + i * 2U) : ix->src[i];
        __builtin_memcpy(d, job->src + (vi - ix->first) * size, size);
    }

    *plain              = *job;
    plain->src          = buf;
    plain->vtype_flags &= ~GE_VJOB_FLAG_INDEXED;
    return plain;
}

static inline void vjob_exec_one(
    GxmGeCtx *c,
    GeVjobWorker *w,
    const GeVjob * restrict job,
    uint32_t *last_vtype,
    GeVtypeLayout *last_vlayout)
{
    uint32_t vf       = job->vtype_flags;
    uint32_t vtype    = vf & 0x00FFFFFFU & ~GE_VTYPE_INDEX_BITS;
    uint32_t ptype    = (vf >> GE_VJOB_PTYPE_SHIFT) & 7U;
    uint32_t add_v    = job->add_verts;
    int      need_nrm = (vf & GE_VJOB_FLAG_NEED_NRM) != 0U;
    int      rev_nrm  = (vf & GE_VJOB_FLAG_REV_NRM) != 0U;
    int      uv_id    = (vf & GE_VJOB_FLAG_UV_ID) != 0U;
    const float (*bones)[12] = c->vjob_bones;

    /* The parser already flushed this core when the epoch began (geInvalidateCachedPspRam) */
    if (job->mem_epoch != w->core_epoch) {
        geL1FlushLocal(&w->l1_dirty);
        w->core_epoch = job->mem_epoch;
    }
    if (c->ram_cached_ok && w->l1_dirty == 0U)
        w->l1_dirty = 1U;

    static uint8_t s_gather[GE_VJOB_WORKERS][GE_VJOB_GATHER_BYTES] __attribute__((aligned(32)));
    GeVjob         plain;
    if ((vf & GE_VJOB_FLAG_INDEXED) != 0U) {
        GeVjobIndices ix;
        __builtin_memcpy(&ix, &job->bone_idx[GE_VJOB_INDEXED_BONES], sizeof(ix));
        if (ix.gather != 0U) {
            job = vjob_gather(job, &ix, &plain, s_gather[w - c->vjob_w]);
            vf  = job->vtype_flags;
        }
    }

    if (job->vdst == NULL) {
        /* The GPU reads these vertices itself: only indices are needed */
    } else if ((vtype & GE_VTYPE_MORPH_BITS) != 0U) {
        vjob_decode_morph(job);
    } else if ((vtype & 0x9C1FDFU) == 0x000301U) {
        /* Tekken 6 004321 / 008321 / 000321 / 00C321 / 004301 / 000301 */
        vjob_decode_u8w_s16p(bones, job);
    } else if (vtype == 0x0001E3U && ((uintptr_t)job->src & 3U) == 0U && !need_nrm) {
        /* Nanoha 0001E3 unlit (75% of Nanoha!): exact 32B aligned WC stores */
        const float * restrict fp = (const float *)job->src;
        GeVertex    * restrict d  = job->vdst;
        uint32_t     def_col      = job->def_col;
        uint32x2_t   v_nrm_h0     = ge_default_nrm_f16();

        if (uv_id) {
            for (uint32_t i = 0; i < add_v; ++i, fp += 8U, ++d) {
                if (i + 3U < add_v)
                    __builtin_prefetch(fp + 24U, 0, 0);
                float32x2_t vuv  = vld1_f32(fp);
                float32x4_t vpos = ge_neon_load_f3(fp + 5U, (i + 1U) < add_v);
                ge_store_vert_unlit_wc(d, vuv, def_col, v_nrm_h0, vpos);
            }
        } else {
            float32x2_t v_uvsc = { job->us, job->vs };
            float32x2_t v_uvo  = { job->uo, job->vo };
            for (uint32_t i = 0; i < add_v; ++i, fp += 8U, ++d) {
                if (i + 3U < add_v)
                    __builtin_prefetch(fp + 24U, 0, 0);
                float32x2_t vuv  = vmla_f32(v_uvo, vld1_f32(fp), v_uvsc);
                float32x4_t vpos = ge_neon_load_f3(fp + 5U, (i + 1U) < add_v);
                ge_store_vert_unlit_wc(d, vuv, def_col, v_nrm_h0, vpos);
            }
        }
    } else if ((vtype & 0x9C1FFFU) == 0x0007E3U && ((uintptr_t)job->src & 3U) == 0U) {
        /* Nanoha 01C7E3 / 0187E3 / 0047E3 / 0007E3 / 00C7E3 (100% of Nanoha characters!) */
        vjob_decode_f32w_f32p(bones, job);
    } else if (vtype == 0x000111U || vtype == 0x000119U) {
        /* Tekken 6 stages: 000111 (RGB565) & 000119 (RGBA4444), stride=10 */
        const uint8_t * restrict p = job->src;
        GeVertex      * restrict d = job->vdst;
        float32x4_t v_pscale = vdupq_n_f32(1.0f / 32768.0f);
        float32x2_t v_uvsc   = { uv_id ? (1.0f / 128.0f) : (job->us * (1.0f / 128.0f)),
                                 uv_id ? (1.0f / 128.0f) : (job->vs * (1.0f / 128.0f)) };
        float32x2_t v_uvo    = { uv_id ? 0.0f : job->uo, uv_id ? 0.0f : job->vo };
        uint32x2_t  v_nrm_h0 = ge_default_nrm_f16();
        int         is_565   = (vtype == 0x000111U);

        for (uint32_t i = 0; i < add_v; ++i, p += 10U, ++d) {
            uint8x8_t   u8v = vld1_u8(p);
            uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
            float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
            uint32_t    cv  = ge_read_u16(p + 2U);
            uint32_t    col;
            if (is_565) {
                uint32_t r = cv & 0x1FU;
                uint32_t g = (cv >> 5) & 0x3FU;
                uint32_t b = (cv >> 11) & 0x1FU;
                col = 0xFF000000U | (((b << 3) | (b >> 2)) << 16)
                    | (((g << 2) | (g >> 4)) << 8) | ((r << 3) | (r >> 2));
            } else {
                uint32_t r = (cv & 0x0FU) * 0x11U;
                uint32_t g = ((cv >> 4) & 0x0FU) * 0x11U;
                uint32_t b = ((cv >> 8) & 0x0FU) * 0x11U;
                uint32_t a = ((cv >> 12) & 0x0FU) * 0x11U;
                col = (a << 24) | (b << 16) | (g << 8) | r;
            }
            float32x4_t vp = ge_neon_load_s16x3(p + 4U, (i + 1U) < add_v, v_pscale);
            ge_store_vert_unlit_wc(d, vuv, col, v_nrm_h0, vp);
        }
    } else if ((vtype & 0x9C1FFFU) == 0x00033DU) {
        /* Tekken 6 envmap 00033D / 00433D / 00833D / 00C33D (1..8-bone RGBA8888!) */
        vjob_decode_u8w_col32_s16p(bones, job);
    } else if (vtype == 0x0001BEU && ((uintptr_t)job->src & 3U) == 0U) {
        /* Unskinned u16 UV + ABGR8888 + s8 nrm + f32 pos (43% of GoW, 40% of LBP!) */
        vjob_decode_0001be(job);
    } else if ((vtype & 0x9C1FFFU) == 0x0007B9U && ((uintptr_t)job->src & 3U) == 0U) {
        /* 1..8 f32w + u8 UV + RGBA4444 + s8 nrm + f32 pos (30% of GoW!) */
        vjob_decode_f32w_4444_f32p(bones, job);
    } else if ((vtype & 0x9C1FFFU) == 0x0007BEU && ((uintptr_t)job->src & 3U) == 0U) {
        /* 1..8 f32w + u16 UV + ABGR8888 + s8 nrm + f32 pos (19% of GoW!) */
        vjob_decode_f32w_col32_f32p(bones, job);
    } else if (vtype == 0x00019FU && ((uintptr_t)job->src & 3U) == 0U) {
        /* Unskinned f32 UV + ABGR8888 + f32 pos (no normal, stride=24: GoW effects/HUD!) */
        const uint8_t * restrict p = job->src;
        GeVertex      * restrict d = job->vdst;
        uint32x2_t v_nrm_zero      = vdup_n_u32(0U);
        if (uv_id) {
            for (uint32_t i = 0; i < add_v; ++i, p += 24U, ++d) {
                float32x2_t vuv = vld1_f32((const float *)p);
                uint32_t    col = ge_read_u32(p + 8U);
                float32x4_t vp  = ge_neon_load_f3((const float *)(p + 12U), (i + 1U) < add_v);
                ge_store_vert_unlit_wc(d, vuv, col, v_nrm_zero, vp);
            }
        } else {
            float32x2_t v_uvsc = { job->us, job->vs };
            float32x2_t v_uvo  = { job->uo, job->vo };
            for (uint32_t i = 0; i < add_v; ++i, p += 24U, ++d) {
                float32x2_t vuv = vmla_f32(v_uvo, vld1_f32((const float *)p), v_uvsc);
                uint32_t    col = ge_read_u32(p + 8U);
                float32x4_t vp  = ge_neon_load_f3((const float *)(p + 12U), (i + 1U) < add_v);
                ge_store_vert_unlit_wc(d, vuv, col, v_nrm_zero, vp);
            }
        }
    } else if (vtype == 0x800102U) {
        /* Through-mode u16 UV + s16 pos (stride=10: GoW post-process glow & depth of field) */
        const uint8_t * restrict p = job->src;
        GeVertex      * restrict d = job->vdst;
        uint32_t   def_col         = job->def_col;
        uint32x2_t v_nrm_zero      = vdup_n_u32(0U);
        for (uint32_t i = 0; i < add_v; ++i, p += 10U, ++d) {
            float32x2_t vuv = { (float)ge_read_u16(p), (float)ge_read_u16(p + 2U) };
            float32x4_t vp  = {
                (float)(int16_t)ge_read_u16(p + 4U),
                (float)(int16_t)ge_read_u16(p + 6U),
                (float)ge_read_u16(p + 8U),
                0.0f
            };
            ge_store_vert_unlit_wc(d, vuv, def_col, v_nrm_zero, vp);
        }
    } else if (vtype == 0x0001FFU && ((uintptr_t)job->src & 3U) == 0U &&
               (!rev_nrm || !need_nrm) && uv_id) {
        ge_copy_vtype_0001ff_wc(job->vdst, job->src, add_v);
    } else if (vjob_decode_common(bones, job)) {
        vjob_verify_common(bones, job);
    } else {
        vjob_decode_generic(bones, job, last_vtype, last_vlayout);
    }

    GeVjobIndices ix = { NULL, 0U, 0U, 0U };
    if ((vf & GE_VJOB_FLAG_INDEXED) != 0U)
        __builtin_memcpy(&ix, &job->bone_idx[GE_VJOB_INDEXED_BONES], sizeof(ix));

    if ((vf & GE_VJOB_FLAG_FLIP) != 0U) {
        emit_flipped_triangles(job, ptype, &ix);
        return;
    }
    if (ix.src != NULL) {
        emit_indexed_indices(job->iw, ptype, ix.src, !ix.wide, job->vcount, job->add_idxs,
                             ix.first, job->add_verts, job->base);
        return;
    }
    emit_nonidx_indices(job->iw, ptype, job->vcount, job->base, job->add_idxs);
}

int geVjobWorkerThread(SceSize args, void *argp)
{
    uint32_t wid = 0U;
    if (args >= sizeof(uint32_t) && argp != NULL)
        __builtin_memcpy(&wid, argp, sizeof(uint32_t));
    if (wid >= GE_VJOB_WORKERS)
        wid = 0U;

    GxmGeCtx     *c            = &g_ge_ctx;
    GeVjobWorker *w            = &c->vjob_w[wid];
    uint32_t      last_vtype   = 0xFFFFFFFFU;
    GeVtypeLayout last_vlayout;
    uint32_t      idle_spins   = 0U;

    sceClibMemset(&last_vlayout, 0, sizeof(last_vlayout));

    while (c->running) {
        uint32_t rd = w->read;
        uint32_t wr = w->write;

        if (rd != wr) {
            idle_spins = 0U;
            __asm__ volatile("dmb ish" ::: "memory");

            int      prof = c->profile_this_frame;
            uint64_t tb0  = prof ? sceKernelGetProcessTimeWide() : 0ULL;
            uint32_t done = 0U;

            while (rd != wr && c->running) {
                const GeVjob *job = &w->ring[rd & GE_VJOB_RING_MASK];
                /*
                 * Lookahead CDRAM prefetch (1-2 jobs ahead) hides L1-only CDRAM
                 * miss latency across tiny 4-6 vertex draws (zero PL310 L2!).
                 */
                uint32_t avail = wr - rd;
                if (avail > 1U) {
                    const GeVjob *nj = &w->ring[(rd + 1U) & GE_VJOB_RING_MASK];
                    __builtin_prefetch(nj->src,       0, 0);
                    __builtin_prefetch(nj->src + 32U, 0, 0);
                    __builtin_prefetch(nj->src + 64U, 0, 0);
                    if (avail > 2U) {
                        const GeVjob *nj2 = &w->ring[(rd + 2U) & GE_VJOB_RING_MASK];
                        __builtin_prefetch(nj2,      0, 0);
                        __builtin_prefetch(nj2->src, 0, 0);
                    }
                }
                vjob_exec_one(c, w, job, &last_vtype, &last_vlayout);
                rd++;
                done++;
                if ((done & 7U) == 0U) {
                    /* Release ring+bone slots every 8 jobs so producer sees live queue depth */
                    __asm__ volatile("dmb ish" ::: "memory");
                    w->read = rd;
                    uint32_t dreq = w->drain_req;
                    if (__builtin_expect(w->drain_ack != dreq, 0)) {
                        __asm__ volatile("dmb ish" ::: "memory");
                        if ((int32_t)(rd - w->drain_target) >= 0) {
                            __asm__ volatile("dsb sy" ::: "memory");
                            w->flushed_rd = rd;
                            w->drain_ack  = dreq;
                        }
                    }
                    uint32_t nwr = w->write;
                    if (nwr != wr) {
                        wr = nwr;
                        __asm__ volatile("dmb ish" ::: "memory");
                    }
                }
            }

            /* Flush WC write buffers once per burst so Core 3 skips waking idle workers! */
            __asm__ volatile("dsb sy" ::: "memory");
            w->read       = rd;
            w->flushed_rd = rd;
            {
                uint32_t dreq = w->drain_req;
                if (__builtin_expect(w->drain_ack != dreq, 0)) {
                    __asm__ volatile("dmb ish" ::: "memory");
                    if ((int32_t)(rd - w->drain_target) >= 0)
                        w->drain_ack = dreq;
                }
            }

            if (prof)
                w->busy_us += (uint32_t)(sceKernelGetProcessTimeWide() - tb0);
        } else {
            uint32_t dreq = w->drain_req;
            if (w->drain_ack != dreq) {
                /* Acquire barrier + verify rd reached drain_target before acking drain */
                __asm__ volatile("dmb ish" ::: "memory");
                if ((int32_t)(rd - w->drain_target) < 0) {
                    if (w->write != rd)
                        continue;
                    __asm__ volatile("yield" ::: "memory");
                    continue;
                }
                __asm__ volatile("dsb sy" ::: "memory");
                w->flushed_rd = rd;
                w->drain_ack  = dreq;
                idle_spins    = 0U;
            } else if (w->l1_flush_req != 0U && w->l1_dirty != 0U) {
                geL1FlushLocal(&w->l1_dirty);
            } else if (c->vjob_list_active) {
                /* Active GE list on Core 2: spin barrier-free, bounded to avoid starving OS/audio */
                if (idle_spins < 65536U) {
                    idle_spins++;
                    __asm__ volatile("yield" ::: "memory");
                } else {
                    geL1FlushLocal(&w->l1_dirty);
                    sceKernelDelayThread(100);
                }
            } else if (!c->vjob_active_hint) {
                geL1FlushLocal(&w->l1_dirty);
                sceKernelDelayThread(4000);
            } else if (idle_spins < ge_idle_spin_limit(c)) {
                idle_spins++;
                __asm__ volatile("yield" ::: "memory");
            } else {
                geL1FlushLocal(&w->l1_dirty);
                sceKernelDelayThread(200);
            }
        }
    }

    return 0;
}

static __attribute__((noinline)) void telem_record_vtype(GxmGeCtx *c, uint32_t vtype, uint32_t vcount)
{
    GeTelemCtx *t = c->telem;
    for (uint32_t k = 0; k < t->vtype_cnt; ++k) {
        if (t->vtypes[k].vtype == vtype) {
            t->vtypes[k].draws++;
            t->vtypes[k].verts += vcount;
            return;
        }
    }
    if (t->vtype_cnt < GE_TELEM_MAX_VTYPES) {
        GeTelemVtype *vt = &t->vtypes[t->vtype_cnt++];
        vt->vtype = vtype;
        vt->draws = 1U;
        vt->verts = vcount;
    }
}

/* Cold fallback for CMODE clears, RECTANGLES, oversized draws, or cold eDRAM/SPAD fetches */
static __attribute__((noinline)) void handle_prim_slow(
    GxmGeCtx *c, const GeVtypeLayout *lp, uint32_t arg, uint32_t vaddr)
{
    int      prof   = c->profile_this_frame;
    uint64_t tv0    = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    uint32_t ptype  = (arg >> 16) & 7U;
    uint32_t vcount = arg & 0xFFFFU;
    GeState *ge     = &c->ge;
    if (__builtin_expect(lp->need_bmask != 0U && ge->bone_in_vjob_mask != 0U, 0))
        ge_materialize_bones(c);
    uint32_t vtx_step   = lp->vtx_step;
    int      has_vcol   = (lp->col_fmt >= 4U) ? 1 : 0;
    int      has_valpha = ge_valpha_class(lp);
    uint32_t vtype      = ge->cached_vtype;
    uint32_t def_col    = ((ge->regs[GE_CMD_AMA] & 0xFFU) << 24)
                        | (ge->regs[GE_CMD_AMC] & 0x00FFFFFFU);
    int      rev_nrm    = (ge->regs[GE_CMD_RNORM] & 1U) != 0;
    uint32_t tmap_r     = ge->regs[GE_CMD_TMAP];
    uint32_t tmap_m     = tmap_r & 3U;
    int      need_nrm   = ((ge->regs[GE_CMD_LTE] & 1U) != 0) || tmap_m == 2U ||
                          (tmap_m == 1U && ((tmap_r >> 8) & 3U) >= 2U);
    int      uv_xform   = (!lp->through && (ge->regs[GE_CMD_TMAP] & 3U) == 0U);
    int      uv_id      = (!uv_xform || ge->uv_id);
    float    us         = uv_id ? 1.0f : ge->uscale;
    float    vs         = uv_id ? 1.0f : ge->vscale;
    float    uo         = uv_id ? 0.0f : ge->uoffset;
    float    vo         = uv_id ? 0.0f : ge->voffset;

    uint32_t       req_vbytes = vcount * vtx_step;
    uint32_t       vram_avail = 0U;
    const uint8_t *vptr       = (const uint8_t *)gePspDataPtr(c, vaddr, req_vbytes, &vram_avail);
    uint32_t       max_vidx   = (vptr && vtx_step > 0U)
                              ? ((req_vbytes <= vram_avail) ? vcount : (vram_avail / vtx_step))
                              : 0U;
    if (!vptr || max_vidx == 0U) {
        c->frame_dropped_prims++;
        geTelemRecordAnom(c, "DROP_PRIM vaddr=0x%08X vcnt=%u step=%u avail=%u",
                          (unsigned)vaddr, (unsigned)vcount, (unsigned)vtx_step, (unsigned)vram_avail);
        return;
    }

    uint32_t       cnt      = (vcount < max_vidx) ? vcount : max_vidx;
    const uint8_t *src_base = vptr;
    int            cached   = (ge_is_psp_ram(vaddr) && c->ram_cached_ok) ||
                              (ge_is_psp_vram(vaddr) && c->vram_shadow != NULL);
    if (!cached) {
        uint32_t raw_bytes = cnt * vtx_step;
        if (raw_bytes <= 256U * 1024U) {
            uint8_t *cached_v = ensure_raw_buf(&c->raw_vtx_buf, &c->raw_vtx_cap, raw_bytes);
            if (cached_v) {
                sceClibMemcpy(cached_v, vptr, raw_bytes);
                src_base = cached_v;
            }
        }
    }

    if (!ensure_scratch_verts(c, vcount))
        return;

    if (vtype == 0x0001FFU && vcount <= max_vidx &&
        ((uintptr_t)src_base & 3U) == 0U && (!rev_nrm || !need_nrm) && uv_id) {
        ge_copy_vtype_0001ff_wc(c->scratch_verts, src_base, vcount);
        if (prof)
            c->prof_vtx_us += (sceKernelGetProcessTimeWide() - tv0);
        submit_draw(c, ptype, c->scratch_verts, vcount, 0, 1, 1);
        return;
    }

    decode_vertex_range(ge, lp, src_base, vcount, cnt,
                        def_col, rev_nrm, need_nrm,
                        us, vs, uo, vo, uv_id, c->scratch_verts);

    if (prof)
        c->prof_vtx_us += (sceKernelGetProcessTimeWide() - tv0);
    submit_draw(c, ptype, c->scratch_verts, vcount, (int)lp->through, has_vcol, has_valpha);
}

/* Out-of-line backpressure wait when a worker's 128-slot SPSC job ring is momentarily full */
static __attribute__((noinline)) void ge_vjob_wait_space(GxmGeCtx *c, GeVjobWorker *w, uint32_t wr)
{
    uint32_t rd = w->read;
    if ((wr - rd) < GE_VJOB_RING_CAP) {
        w->cached_rd = rd;
        return;
    }
    ge_vjob_publish_w(w);
    int      prof = c->profile_this_frame;
    uint64_t tw0  = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    c->dbg_stage  = 4U; /* vjob_wait_space */
    while ((wr - (rd = w->read)) >= GE_VJOB_RING_CAP && c->running)
        __asm__ volatile("yield" ::: "memory");
    c->dbg_stage  = 2U;
    w->cached_rd  = rd;
    if (prof)
        c->prof_vjob_wait_us += (sceKernelGetProcessTimeWide() - tw0);
}

/* Out-of-line 2-worker least-loaded queue selector (balanced 50/50 Core 0 + Core 1) */
static __attribute__((noinline)) GeVjobWorker *ge_vjob_pick_worker(GxmGeCtx *c)
{
    uint32_t nw     = c->vjob_num_workers;
    uint32_t wi     = c->vjob_cur_w;
    uint32_t best   = wi + 1U;
    uint32_t best_q = 0xFFFFFFFFU;

    if (best >= nw)
        best = 0U;

    for (uint32_t k = 0; k < nw; ++k) {
        uint32_t idx = wi + 1U + k;
        if (idx >= nw)
            idx -= nw;
        GeVjobWorker *wk = &c->vjob_w[idx];
        uint32_t      rd = wk->read;
        wk->cached_rd    = rd;
        uint32_t      q  = wk->local_wr - rd;
        if (q < best_q) {
            best_q = q;
            best   = idx;
        }
    }

    if (best != wi) {
        ge_vjob_publish_w(&c->vjob_w[wi]);
        c->vjob_cur_w   = best;
        c->vjob_cur_ptr = &c->vjob_w[best];
    }
    return c->vjob_cur_ptr;
}

/*
 * Out-of-line linear 4096-bone per-frame snapshot publisher (192 KiB L2-resident).
 * Eliminates bone_head_at[] writes on all 3,400 draws and eliminates mid-frame wraps
 * for all normal PSP frames (<= 4,088 bone uploads; Tekken 6 uses 1,680/frame).
 */
static __attribute__((noinline)) void ge_vjob_sync_bones(GxmGeCtx *c, uint32_t need_bmask)
{
    GeState *ge = &c->ge;
    uint32_t dm = ge->bone_dirty_mask & need_bmask;

    if (__builtin_expect((c->vjob_bone_head + 8U) > GE_VJOB_MAX_BONES, 0)) {
        if (ge->bone_in_vjob_mask != 0U)
            ge_materialize_bones(c);
        geVjobDrain(c);
        c->vjob_bone_head   = 0U;
        ge->bone_dirty_mask = 0xFFU;
        dm                  = need_bmask;
    }

    uint32_t head = c->vjob_bone_head;
    while (dm != 0U) {
        uint32_t     b  = (uint32_t)__builtin_ctz(dm);
        float       *bd = c->vjob_bones[head];
        const float *bs = ge->bone[b];
        dm &= dm - 1U;
        vst1q_f32(bd + 0U, vld1q_f32(bs + 0U));
        vst1q_f32(bd + 4U, vld1q_f32(bs + 4U));
        vst1q_f32(bd + 8U, vld1q_f32(bs + 8U));
        ge->bone_pub_slot[b] = (uint16_t)head;
        head++;
    }
    c->vjob_bone_head    = head;
    ge->bone_dirty_mask &= ~need_bmask;
}

/* Out-of-line single-core fallback / mrp_cnt > 1 (4 register args: zero stack spill in handle_prim!) */
static __attribute__((noinline)) void handle_prim_sync_fallback(
    GxmGeCtx *c, const GeVtypeLayout *lp, uint32_t arg, const uint8_t *src_base)
{
    int      prof      = c->profile_this_frame;
    uint64_t tv0       = prof ? sceKernelGetProcessTimeWide() : 0ULL;
    uint32_t ptype     = (arg >> 16) & 7U;
    uint32_t vcount    = arg & 0xFFFFU;
    uint32_t add_verts = 0U;
    uint32_t add_idxs  = 0U;
    if (__builtin_expect(lp->need_bmask != 0U && c->ge.bone_in_vjob_mask != 0U, 0))
        ge_materialize_bones(c);

    switch (ptype) {
    case GE_PRIM_TRIANGLE_STRIP:
    case GE_PRIM_TRIANGLE_FAN:
        add_verts = vcount;
        add_idxs  = (vcount - 2U) * 3U;
        break;
    case GE_PRIM_TRIANGLES:
        add_verts = (vcount / 3U) * 3U;
        add_idxs  = add_verts;
        break;
    case GE_PRIM_LINES:
        add_verts = vcount & ~1U;
        add_idxs  = add_verts;
        break;
    case GE_PRIM_LINE_STRIP:
        add_verts = vcount;
        add_idxs  = (vcount - 1U) * 2U;
        break;
    case GE_PRIM_POINTS:
        add_verts = vcount;
        add_idxs  = vcount;
        break;
    default:
        return;
    }

    GeState  *ge    = &c->ge;
    uint32_t  vtype = ge->cached_vtype;
    uint32_t  base  = c->batch_vtx_count;
    GeVertex *vdst  = c->batch_gpu_v + base;
    uint16_t *iw    = c->batch_gpu_i + c->batch_idx_count;
    int       thr   = (int)lp->through;

    /* Drain worker cores first so WC lines never overlap */
    geVjobDrain(c);
    c->batch_writer = 2U;
    c->c2_wc_dirty  = 1U;

    if ((vtype & 0x9C1FDFU) == 0x000301U) {
        decode_u8w_s16p_fast(ge, src_base, vdst, add_verts);
    } else if (vtype == 0x0001E3U && ((uintptr_t)src_base & 3U) == 0U &&
               (ge->regs[GE_CMD_LTE] & 1U) == 0U && (ge->regs[GE_CMD_TMAP] & 3U) != 2U) {
        const float * restrict fp = (const float *)src_base;
        uint32_t   def_col        = ((ge->regs[GE_CMD_AMA] & 0xFFU) << 24)
                                  | (ge->regs[GE_CMD_AMC] & 0x00FFFFFFU);
        uint32x2_t v_nrm_h0       = ge_default_nrm_f16();
        int        uv_id          = (((ge->regs[GE_CMD_TMAP] & 3U) != 0U) || ge->uv_id);

        if (uv_id) {
            for (uint32_t i = 0; i < add_verts; ++i, fp += 8U, ++vdst) {
                if (i + 3U < add_verts)
                    __builtin_prefetch(fp + 24U, 0, 0);
                float32x2_t vuv  = vld1_f32(fp);
                float32x4_t vpos = ge_neon_load_f3(fp + 5U, (i + 1U) < add_verts);
                ge_store_vert_unlit_wc(vdst, vuv, def_col, v_nrm_h0, vpos);
            }
        } else {
            float32x2_t v_uvsc = { ge->uscale,  ge->vscale  };
            float32x2_t v_uvo  = { ge->uoffset, ge->voffset };
            for (uint32_t i = 0; i < add_verts; ++i, fp += 8U, ++vdst) {
                if (i + 3U < add_verts)
                    __builtin_prefetch(fp + 24U, 0, 0);
                float32x2_t vuv  = vmla_f32(v_uvo, vld1_f32(fp), v_uvsc);
                float32x4_t vpos = ge_neon_load_f3(fp + 5U, (i + 1U) < add_verts);
                ge_store_vert_unlit_wc(vdst, vuv, def_col, v_nrm_h0, vpos);
            }
        }
    } else if ((vtype & 0x9C1FFFU) == 0x0007E3U && ((uintptr_t)src_base & 3U) == 0U) {
        decode_f32w_f32p_fast(ge, src_base, vdst, add_verts);
    } else if (vtype == 0x000111U) {
        const uint8_t * restrict p = src_base;
        int         uv_id    = (((ge->regs[GE_CMD_TMAP] & 3U) != 0U) || ge->uv_id);
        float32x4_t v_pscale = vdupq_n_f32(1.0f / 32768.0f);
        float32x2_t v_uvsc   = { uv_id ? (1.0f / 128.0f) : (ge->uscale * (1.0f / 128.0f)),
                                 uv_id ? (1.0f / 128.0f) : (ge->vscale * (1.0f / 128.0f)) };
        float32x2_t v_uvo    = { uv_id ? 0.0f : ge->uoffset,
                                 uv_id ? 0.0f : ge->voffset };
        uint32x2_t  v_nrm_h0 = ge_default_nrm_f16();

        for (uint32_t i = 0; i < add_verts; ++i, p += 10U, ++vdst) {
            uint8x8_t   u8v = vld1_u8(p);
            uint32x4_t  u32 = vmovl_u16(vget_low_u16(vmovl_u8(u8v)));
            float32x2_t vuv = vmla_f32(v_uvo, vcvt_f32_u32(vget_low_u32(u32)), v_uvsc);
            uint32_t    cv  = ge_read_u16(p + 2U);
            uint32_t    r   = cv & 0x1FU;
            uint32_t    g   = (cv >> 5) & 0x3FU;
            uint32_t    b   = (cv >> 11) & 0x1FU;
            uint32_t    col = 0xFF000000U | (((b << 3) | (b >> 2)) << 16)
                            | (((g << 2) | (g >> 4)) << 8) | ((r << 3) | (r >> 2));
            float32x4_t vp  = ge_neon_load_s16x3(p + 4U, (i + 1U) < add_verts, v_pscale);
            ge_store_vert_unlit_wc(vdst, vuv, col, v_nrm_h0, vp);
        }
    } else {
        uint32_t def_col  = ((ge->regs[GE_CMD_AMA] & 0xFFU) << 24)
                          | (ge->regs[GE_CMD_AMC] & 0x00FFFFFFU);
        int      rev_nrm  = (ge->regs[GE_CMD_RNORM] & 1U) != 0;
        uint32_t tmap_r   = ge->regs[GE_CMD_TMAP];
        uint32_t tmap_m   = tmap_r & 3U;
        int      need_nrm = ((ge->regs[GE_CMD_LTE] & 1U) != 0) || tmap_m == 2U ||
                            (tmap_m == 1U && ((tmap_r >> 8) & 3U) >= 2U);
        int      uv_xform = (!thr && (ge->regs[GE_CMD_TMAP] & 3U) == 0U);
        int      uv_id    = (!uv_xform || ge->uv_id);
        float    us       = uv_id ? 1.0f : ge->uscale;
        float    vs       = uv_id ? 1.0f : ge->vscale;
        float    uo       = uv_id ? 0.0f : ge->uoffset;
        float    vo       = uv_id ? 0.0f : ge->voffset;

        if (vtype == 0x0001FFU && ((uintptr_t)src_base & 3U) == 0U &&
            (!rev_nrm || !need_nrm) && uv_id) {
            ge_copy_vtype_0001ff_wc(vdst, src_base, add_verts);
        } else {
            decode_vertex_range(ge, lp, src_base, add_verts, add_verts,
                                def_col, rev_nrm, need_nrm,
                                us, vs, uo, vo, uv_id, vdst);
        }
    }

    emit_nonidx_indices(iw, ptype, vcount, base, add_idxs);

    c->batch_vtx_count += add_verts;
    c->batch_idx_count += add_idxs;
    c->frame_draws++;
    c->frame_verts += vcount;
    if (prof)
        c->prof_vtx_us += (sceKernelGetProcessTimeWide() - tv0);
}

/* Cold VRAM vertex pointer resolver (keeps handle_prim_fast_native register-lean) */
static __attribute__((noinline)) const uint8_t *ge_prim_resolve_vram_src(
    GxmGeCtx *c, uint32_t vphys, uint32_t req_vbytes)
{
    if ((vphys - PSP_VRAM_BASE) < (PSP_VRAM_END - PSP_VRAM_BASE) && c->vram_shadow != NULL) {
        uint32_t off = vphys & PSP_VRAM_MASK;
        if (__builtin_expect(req_vbytes <= (PSP_VRAM_SIZE - off), 1)) {
            uint32_t end_o = off + req_vbytes;

            /* O(1) hit against MRU XSTART overlay (zero vjob_vram_pages stall!) */
            if (__builtin_expect(off >= c->xov_fast_off && end_o <= c->xov_fast_end, 1))
                return c->xov_fast_ptr + (off - c->xov_fast_off);

            uint32_t p0 = off >> 16;
            uint32_t p1 = (end_o - 1U) >> 16;
            uint32_t pm = (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);

            if (__builtin_expect((c->xstart_ov_pages & pm) != 0U, 0)) {
                for (uint32_t i = 0; i < c->xstart_ov_cnt; ++i) {
                    const GeXstartOv *ov = &c->xstart_ov[i];
                    if (off >= ov->off && end_o <= ov->end) {
                        c->xov_fast_off = ov->off;
                        c->xov_fast_end = ov->end;
                        c->xov_fast_ptr = ov->ptr;
                        return ov->ptr + (off - ov->off);
                    }
                }
                geVramShadowCommitRange(c, off, end_o);
            }

            if (__builtin_expect((c->vram_page_valid & pm) == pm, 1)) {
                c->vram_dynamic_pages |= pm & ~c->vram_xstart_pages;
                c->vjob_vram_pages    |= pm;
                return c->vram_shadow + off;
            }
        }
    }
    return NULL;
}

/* Cold non-TRIANGLE_STRIP vertex/index counter (keeps __aeabi_uidiv out of handle_prim_fast_native!) */
static __attribute__((noinline)) void ge_prim_other_counts(
    uint32_t ptype, uint32_t vcount,
    uint32_t *out_verts, uint32_t *out_idxs, uint32_t *out_kind)
{
    uint32_t kind      = GE_BATCH_TRIS;
    uint32_t add_verts = 0U;
    uint32_t add_idxs  = 0U;

    switch (ptype) {
    case GE_PRIM_TRIANGLE_FAN:
        if (vcount >= 3U) {
            add_verts = vcount;
            add_idxs  = (vcount - 2U) * 3U;
        }
        break;
    case GE_PRIM_TRIANGLES:
        add_verts = (vcount / 3U) * 3U;
        add_idxs  = add_verts;
        break;
    case GE_PRIM_LINES:
        add_verts = vcount & ~1U;
        add_idxs  = add_verts;
        kind      = GE_BATCH_LINES;
        break;
    case GE_PRIM_LINE_STRIP:
        if (vcount >= 2U) {
            add_verts = vcount;
            add_idxs  = (vcount - 1U) * 2U;
        }
        kind = GE_BATCH_LINES;
        break;
    case GE_PRIM_POINTS:
        add_verts = vcount;
        add_idxs  = vcount;
        kind      = GE_BATCH_POINTS;
        break;
    default:
        break;
    }

    *out_verts = add_verts;
    *out_idxs  = add_idxs;
    *out_kind  = kind;
}

/* Marks a batch of raw PSP vertices, so that no decoded draw ever joins it */
#define GE_BATCH_KEY_RAW    (1U << 5)

/* Lowest and highest of a draw's indices */
static inline void ge_index_range(const uint8_t *src, int wide, uint32_t count,
                                  uint32_t *min_out, uint32_t *max_out)
{
    uint32_t lo = 0xFFFFU;
    uint32_t hi = 0U;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t vi = wide ? ge_read_u16(src + i * 2U) : src[i];
        if (vi < lo) lo = vi;
        if (vi > hi) hi = vi;
    }
    *min_out = lo;
    *max_out = hi;
}

/* Where the workers can read PSP memory, or NULL if only the parser can get at it */
static inline const uint8_t *ge_vjob_source(GxmGeCtx *c, uint32_t phys, uint32_t bytes, uint32_t *flags)
{
    if ((phys - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE) && bytes <= PSP_RAM_END - phys) {
        *flags |= GE_VJOB_FLAG_SRC_RAM;
        return (const uint8_t *)(uintptr_t)(phys + c->ram_vaddr_bias);
    }

    /* A block transfer still pending for video memory is read where it came from, in PSP RAM */
    const uint8_t *src = ge_prim_resolve_vram_src(c, phys, bytes);
    if (src != NULL && (uint32_t)(src - c->vram_shadow) >= PSP_VRAM_SIZE)
        *flags |= GE_VJOB_FLAG_SRC_RAM;
    return src;
}

/*
 * Hand an indexed draw to the vertex workers. Monster Hunter Portable 3rd draws its characters
 * as 1700 of these per frame, Onechanbara Special whole levels as 3000: too many to decode next
 * to the parser.
 * Returns 0 for the draws which only handle_prim_indexed() can do.
 */
static __attribute__((noinline)) int handle_prim_indexed_async(
    GxmGeCtx *c, const GeVtypeLayout *lp, uint32_t arg, uint32_t iaddr)
{
    GeState *ge     = &c->ge;
    uint32_t ptype  = (arg >> 16) & 7U;
    uint32_t vcount = arg & 0xFFFFU;
    int      wide   = (lp->idx_fmt != 1U);
    uint32_t iphys  = iaddr & GE_ADDR_MASK;
    uint32_t vphys  = ge->vaddr & GE_ADDR_MASK;

    if (c->vjob_cur_ptr == NULL || !c->ram_cached_ok || ptype == GE_PRIM_RECTANGLES ||
        (ge->regs[GE_CMD_CMODE] & 1U) != 0U || lp->mrp_cnt != 1U ||
        lp->wgt_cnt > GE_VJOB_INDEXED_BONES)
        return 0;

    uint32_t       src_flags = 0U;
    const uint8_t *isrc      = ge_vjob_source(c, iphys, vcount << wide, &src_flags);
    if (isrc == NULL)
        return 0;

    uint32_t kind, add_verts, add_idxs;
    if (ptype == GE_PRIM_TRIANGLE_STRIP) {
        kind     = GE_BATCH_TRIS;
        add_idxs = (vcount >= 3U) ? (vcount - 2U) * 3U : 0U;
    } else {
        ge_prim_other_counts(ptype, vcount, &add_verts, &add_idxs, &kind);
    }
    if (add_idxs == 0U || add_idxs > GE_BATCH_MAX_IDXS)
        return 0;

    uint32_t first, last;
    ge_index_range(isrc, wide, vcount, &first, &last);

    /* Strips cut from one big mesh use few of the vertices between the first and the last */
    uint32_t gather = 0U;
    add_verts       = last - first + 1U;
    if (add_verts > vcount) {
        if (vcount * lp->stride > GE_VJOB_GATHER_BYTES || lp->stride > 0xFFU)
            return 0;
        gather    = lp->stride;
        add_verts = vcount;
    }
    if (add_verts > GE_BATCH_MAX_VERTS)
        return 0;

    const uint8_t *vsrc = ge_vjob_source(c, vphys + first * lp->stride,
                                         (last - first + 1U) * lp->stride, &src_flags);
    if (vsrc == NULL)
        return 0;

    if (c->batch_active &&
        (c->batch_key != (kind | lp->bkey_hi) || c->batch_writer == 2U ||
         c->batch_vtx_count + add_verts > GE_BATCH_MAX_VERTS ||
         c->batch_idx_count + add_idxs  > GE_BATCH_MAX_IDXS)) {
        c->last_flush_op = 0xF0U;
        geParserFlushBatch(c);
    }
    if (!c->batch_active && !ge_batch_open(c, kind, (int)lp->through, (lp->col_fmt >= 4U) ? 1 : 0,
                                           ge_valpha_class(lp)))
        return 1;
    c->batch_writer = 1U;

    uint32_t      base = c->batch_vtx_count;
    uint32_t      icur = c->batch_idx_count;
    GeVjobWorker *w    = ((icur & 15U) == 0U && c->vjob_num_workers > 1U)
                       ? ge_vjob_pick_worker(c)
                       : c->vjob_cur_ptr;
    uint32_t      wr   = w->local_wr;
    if ((wr - w->cached_rd) >= GE_VJOB_RING_CAP)
        ge_vjob_wait_space(c, w, wr);
    if ((ge->bone_dirty_mask & lp->need_bmask) != 0U)
        ge_vjob_sync_bones(c, lp->need_bmask);

    GeVjob       *j     = &w->ring[wr & GE_VJOB_RING_MASK];
    GeVjobIndices ix    = { isrc, (uint16_t)first, (uint8_t)wide, (uint8_t)gather };
    uint32_t      flags = (ptype << GE_VJOB_PTYPE_SHIFT) | ge->cached_vjob_flags |
                          src_flags | GE_VJOB_FLAG_INDEXED | c->batch_flip;
    if (lp->through)
        flags |= GE_VJOB_FLAG_UV_ID;

    w->wc_dirty    = 1U;
    j->src         = vsrc;
    j->vdst        = c->batch_gpu_v + base;
    j->iw          = c->batch_gpu_i + icur;
    j->vtype_flags = (ge->cached_vtype & ~GE_VTYPE_INDEX_BITS) | flags;
    j->def_col     = ge->cached_def_col;
    j->mem_epoch   = c->mem_epoch;
    j->vcount      = (uint16_t)vcount;
    j->add_verts   = (uint16_t)add_verts;
    j->base        = (uint16_t)base;
    j->add_idxs    = (uint16_t)add_idxs;
    j->us          = ge->uscale;
    j->vs          = ge->vscale;
    j->uo          = ge->uoffset;
    j->vo          = ge->voffset;
    __builtin_memcpy(j->bone_idx, ge->bone_pub_slot, GE_VJOB_INDEXED_BONES * sizeof(uint16_t));
    __builtin_memcpy(&j->bone_idx[GE_VJOB_INDEXED_BONES], &ix, sizeof(ix));

    wr++;
    w->local_wr = wr;
    if ((wr & 3U) == 1U) {
        __asm__ volatile("dmb ishst" ::: "memory");
        w->write = wr;
    }

    c->batch_vtx_count = base + add_verts;
    c->batch_idx_count = icur + add_idxs;
    c->frame_draws++;
    c->frame_verts += vcount;
    return 1;
}

/*
 * Has this vertex array looked the same for a few frames? Only samples are compared: the GPU
 * reads the live data anyway, so a missed change is still drawn. Arrays the game rewrites all
 * the time have to be decoded at once though, because it may reuse them before the GPU is done.
 */
static int ge_raw_is_settled(GxmGeCtx *c, uint32_t vaddr, const uint8_t *src, uint32_t vcount, uint32_t bytes)
{
    uint32_t hash = 2166136261U;
    uint32_t step = (bytes / 6U) & ~3U;
    for (uint32_t i = 0; i < 6U; ++i) {
        uint32_t w[8];
        __builtin_memcpy(w, src + i * step, sizeof(w));
        for (uint32_t k = 0; k < 8U; ++k)
            hash = (hash ^ w[k]) * 16777619U;
    }

    static GeRawSeen s_seen[GE_RAW_SEEN_SLOTS];
    GeRawSeen       *e = &s_seen[(((vaddr >> 2) ^ (vcount << 20)) * 2654435761U) >> 22];
    if (e->vaddr != vaddr || e->vcount != vcount || e->hash != hash) {
        e->vaddr      = vaddr;
        e->vcount     = vcount;
        e->hash       = hash;
        e->last_frame = c->frame_no;
        e->frames     = 0U;
        return 0;
    }
    if (e->last_frame != c->frame_no) {
        e->last_frame = c->frame_no;
        if (e->frames < GE_RAW_MIN_FRAMES)
            e->frames++;
    }
    return e->frames >= GE_RAW_MIN_FRAMES;
}

/*
 * Let the GPU fetch the vertices of a large, settled, unlit draw from PSP memory. Copying the
 * 53000 level vertices of Crisis Core kept both workers busy for most of the frame.
 * Returns 0 for a draw that has to be decoded.
 */
static __attribute__((noinline)) int handle_prim_raw(
    GxmGeCtx *c, const GeVtypeLayout *lp, uint32_t ptype, uint32_t vcount, uint32_t vaddr,
    uint32_t kind, uint32_t add_verts, uint32_t add_idxs)
{
    GeState *ge  = &c->ge;
    uint32_t raw = 0U;
    for (uint32_t i = 0; i < GE_RAW_FORMATS; ++i) {
        if (g_ge_raw_formats[i].vtype == ge->cached_vtype)
            raw = i + 1U;
    }

    /* Perspective only: the depth of flat 2D draws is looked up in decoded vertices */
    uint32_t vphys = vaddr & GE_ADDR_MASK;
    if (raw == 0U || kind != GE_BATCH_TRIS || c->sh.raw_vp[raw - 1U] == NULL ||
        (vphys & 3U) != 0U || (ge->cached_vjob_flags & GE_VJOB_FLAG_NEED_NRM) != 0U ||
        (ge->regs[GE_CMD_TMAP] & 3U) != 0U || ge->proj[15] != 0.0f || c->vjob_cur_ptr == NULL)
        return 0;

    const GeRawFormat *f = &g_ge_raw_formats[raw - 1U];
    if (!ge_raw_is_settled(c, vphys, (const uint8_t *)(uintptr_t)(vphys + c->ram_vaddr_bias),
                           vcount, vcount * f->stride))
        return 0;

    float          unit  = f->uv_u16 ? (1.0f / 32768.0f) : 1.0f;
    float          uv[4] = { ge->uscale * unit, ge->vscale * unit, ge->uoffset, ge->voffset };
    const uint8_t *src   = (const uint8_t *)ge_psp_ram_ptr(vphys);

    /* Draws share a batch while their vertices lie within reach of 16-bit indices */
    uint32_t base = 0U;
    if (c->batch_active) {
        uint32_t delta = (uint32_t)(src - c->batch_raw_src);
        base = delta / f->stride;
        if (c->batch_raw != raw || src < c->batch_raw_src || base * f->stride != delta ||
            base + add_verts > 0xFFFFU || c->batch_idx_count + add_idxs > GE_BATCH_MAX_IDXS ||
            __builtin_memcmp(uv, c->batch_raw_uv, sizeof(uv)) != 0) {
            c->last_flush_op = 0xF2U;
            geParserFlushBatch(c);
            base = 0U;
        }
    }
    if (!c->batch_active) {
        if (!ge_batch_open(c, kind, 0, 1, ge_valpha_class(lp)))
            return 1;
        c->batch_key    |= GE_BATCH_KEY_RAW;
        c->batch_raw     = raw;
        c->batch_raw_src = src;
        c->batch_writer  = 1U;
        __builtin_memcpy(c->batch_raw_uv, uv, sizeof(uv));
    }

    uint32_t      icur = c->batch_idx_count;
    GeVjobWorker *w    = ((icur & 15U) == 0U && c->vjob_num_workers > 1U)
                       ? ge_vjob_pick_worker(c)
                       : c->vjob_cur_ptr;
    uint32_t      wr   = w->local_wr;
    if ((wr - w->cached_rd) >= GE_VJOB_RING_CAP)
        ge_vjob_wait_space(c, w, wr);

    GeVjob *j      = &w->ring[wr & GE_VJOB_RING_MASK];
    w->wc_dirty    = 1U;
    j->src         = NULL;
    j->vdst        = NULL;
    j->iw          = c->batch_gpu_i + icur;
    j->vtype_flags = (ptype << GE_VJOB_PTYPE_SHIFT) | c->batch_flip;
    j->mem_epoch   = c->mem_epoch;
    j->vcount      = (uint16_t)vcount;
    j->add_verts   = (uint16_t)add_verts;
    j->base        = (uint16_t)base;
    j->add_idxs    = (uint16_t)add_idxs;

    wr++;
    w->local_wr = wr;
    if ((wr & 3U) == 1U) {
        __asm__ volatile("dmb ishst" ::: "memory");
        w->write = wr;
    }

    if (base + add_verts > c->batch_vtx_count)
        c->batch_vtx_count = base + add_verts;
    c->batch_idx_count = icur + add_idxs;
    c->frame_draws++;
    c->frame_verts += vcount;
    return 1;
}

static inline __attribute__((always_inline)) void handle_prim_impl(
    GxmGeCtx * restrict c, uint32_t arg, int trace_only, int prof_f2)
{
    uint32_t vcount = arg & 0xFFFFU;
    if (__builtin_expect(vcount == 0U, 0))
        return;
    if (GE_DEBUG_RECORDING() && !trace_only)
        geDebugRecordPrim(c, arg);
    if (GE_DEBUG_SKIP(c->ge.regs) && !trace_only)
        return;

    GeState             *ge = &c->ge;
    const GeVtypeLayout *lp = &ge->cached_vlayout;
    if (__builtin_expect(lp->stride == 0U, 0))
        return;

    /* Indexed primitive cold tail-call (auto-advances IADDR per PSP hardware semantics) */
    if (__builtin_expect(lp->idx_fmt != 0U, 0)) {
        uint32_t iaddr = ge->iaddr;
        ge->iaddr = iaddr + vcount * ((lp->idx_fmt == 1U) ? 1U : 2U);
        if (trace_only) {
            c->frame_draws++;
            c->frame_verts += vcount;
            return;
        }
        if (__builtin_expect(c->batch_dirty_cnt != 0U, 0))
            ge_batch_check_dirty(c);
        if (prof_f2 && c->telem != NULL && c->telem->capturing_f2)
            telem_record_vtype(c, ge->cached_vtype, vcount);
        if (!handle_prim_indexed_async(c, lp, arg, iaddr))
            handle_prim_indexed(c, lp, arg, iaddr);
        return;
    }

    /* Auto-advance VADDR per PSP hardware semantics */
    uint32_t vaddr      = ge->vaddr;
    uint32_t req_vbytes = vcount * lp->vtx_step;
    ge->vaddr = vaddr + req_vbytes;

    if (__builtin_expect(trace_only, 0)) {
        c->frame_draws++;
        c->frame_verts += vcount;
        return;
    }

    /* Resolve lazy dirty-register log before inspecting CMODE/batch state (skips A->B->A flushes!) */
    if (__builtin_expect(c->batch_dirty_cnt != 0U, 0))
        ge_batch_check_dirty(c);

    uint32_t vtype = ge->cached_vtype;
    if (prof_f2 && c->telem != NULL && c->telem->capturing_f2)
        telem_record_vtype(c, vtype, vcount);

    uint32_t ptype = (arg >> 16) & 7U;
    if (__builtin_expect((ge->regs[GE_CMD_CMODE] & 1U) != 0U || ptype == GE_PRIM_RECTANGLES, 0)) {
        handle_prim_slow(c, lp, arg, vaddr);
        return;
    }

    /* Resolve hot cached RAM (single add via ram_vaddr_bias!) or cold VRAM shadow */
    uint32_t       vphys      = vaddr & GE_ADDR_MASK;
    const uint8_t *src_base   = NULL;
    uint32_t       src_ram_fl = 0U;

    if (__builtin_expect((vphys - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE) &&
                         c->ram_cached_ok && req_vbytes <= (PSP_RAM_END - vphys), 1)) {
        src_base   = (const uint8_t *)(uintptr_t)(vphys + c->ram_vaddr_bias);
        src_ram_fl = GE_VJOB_FLAG_SRC_RAM;
    } else {
        src_base = ge_prim_resolve_vram_src(c, vphys, req_vbytes);
        if (__builtin_expect(src_base == NULL, 0)) {
            handle_prim_slow(c, lp, arg, vaddr);
            return;
        }
        /* Overlay hits alias PSP RAM, so workers need the same L1 epoch check as RAM sources */
        if ((uint32_t)(src_base - c->vram_shadow) >= PSP_VRAM_SIZE)
            src_ram_fl = GE_VJOB_FLAG_SRC_RAM;
    }

    /* Fast-path TRIANGLE_STRIP (~99% of 3D PSP draws); cold types factored out-of-line */
    uint32_t kind      = GE_BATCH_TRIS;
    uint32_t add_verts = 0U;
    uint32_t add_idxs  = 0U;

    if (__builtin_expect(ptype == GE_PRIM_TRIANGLE_STRIP, 1)) {
        if (__builtin_expect(vcount >= 3U, 1)) {
            add_verts = vcount;
            add_idxs  = (vcount - 2U) * 3U;
        }
    } else {
        uint32_t ov, oi, ok;
        ge_prim_other_counts(ptype, vcount, &ov, &oi, &ok);
        add_verts = ov;
        add_idxs  = oi;
        kind      = ok;
    }

    if (__builtin_expect(add_verts == 0U, 0)) {
        c->frame_draws++;
        c->frame_verts += vcount;
        return;
    }

    if (__builtin_expect(add_verts > GE_BATCH_MAX_VERTS || add_idxs > GE_BATCH_MAX_IDXS, 0)) {
        handle_prim_slow(c, lp, arg, vaddr);
        return;
    }

    if (vcount >= GE_RAW_MIN_VERTS && src_ram_fl != 0U && (vphys - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE) &&
        handle_prim_raw(c, lp, ptype, vcount, vaddr, kind, add_verts, add_idxs))
        return;

    /* Fallthrough fast path (~95.6% of draws): batch already active and compatible */
    uint32_t bkey = kind | lp->bkey_hi;
    if (__builtin_expect(c->batch_active, 1)) {
        if (__builtin_expect(c->batch_key != bkey ||
                             (c->batch_flip != 0U && lp->mrp_cnt != 1U && !ge_morph_on_workers(vtype)) ||
                             c->batch_vtx_count + add_verts > GE_BATCH_MAX_VERTS ||
                             c->batch_idx_count + add_idxs  > GE_BATCH_MAX_IDXS, 0)) {
            c->last_flush_op = 0xF0U;
            geParserFlushBatch(c);
            if (!ge_batch_open(c, kind, (int)lp->through,
                               (lp->col_fmt >= 4U) ? 1 : 0,
                               ge_valpha_class(lp)))
                return;
        }
    } else {
        if (!ge_batch_open(c, kind, (int)lp->through,
                           (lp->col_fmt >= 4U) ? 1 : 0,
                           ge_valpha_class(lp)))
            return;
    }

    if (__builtin_expect(c->vjob_cur_ptr == NULL ||
                         (lp->mrp_cnt != 1U && !ge_morph_on_workers(vtype)), 0)) {
        handle_prim_sync_fallback(c, lp, arg, src_base);
        return;
    }

    /* Never mix worker WC writes into a batch that Core 2 already wrote directly */
    if (__builtin_expect(c->batch_writer == 2U, 0)) {
        c->last_flush_op = 0xF0U;
        geParserFlushBatch(c);
        if (!ge_batch_open(c, kind, (int)lp->through,
                           (lp->col_fmt >= 4U) ? 1 : 0,
                           ge_valpha_class(lp)))
            return;
    }
    c->batch_writer = 1U;

    uint64_t tv0 = 0ULL;
    if (prof_f2 && c->profile_this_frame)
        tv0 = sceKernelGetProcessTimeWide();

    uint32_t base = c->batch_vtx_count;
    uint32_t icur = c->batch_idx_count;

    /*
     * Zero-multiply WC-line-disjoint worker dispatch:
     * Rebalance on 32B (16-index) Cortex-A9 WC-line boundaries so Core 0 & Core 1
     * split 20k verts 50/50 (~5.0 ms each) with zero tail imbalance!
     */
    GeVjobWorker *w = (__builtin_expect((icur & 15U) == 0U && c->vjob_num_workers > 1U, 0))
                    ? ge_vjob_pick_worker(c)
                    : c->vjob_cur_ptr;

    uint32_t wr = w->local_wr;
    if (__builtin_expect((wr - w->cached_rd) >= GE_VJOB_RING_CAP, 0))
        ge_vjob_wait_space(c, w, wr);

    uint32_t slot_i  = wr & GE_VJOB_RING_MASK;
    GeVjob  *j       = &w->ring[slot_i];
    uint32_t need_bm = lp->need_bmask;
    if (need_bm != 0U) {
        if (__builtin_expect((ge->bone_dirty_mask & need_bm) != 0U, 0))
            ge_vjob_sync_bones(c, need_bm);
        if (__builtin_expect((need_bm & 0xF0U) == 0U, 1))
            __builtin_memcpy(j->bone_idx, ge->bone_pub_slot, 8U);
        else
            __builtin_memcpy(j->bone_idx, ge->bone_pub_slot, 16U);
    }
    if (__builtin_expect(lp->mrp_cnt != 1U, 0))
        __builtin_memcpy(j->bone_idx, ge->morph, GE_VJOB_MORPH_TARGETS * sizeof(float));
    w->wc_dirty = 1U;

    uint32_t flags = (ptype << GE_VJOB_PTYPE_SHIFT) | src_ram_fl | ge->cached_vjob_flags | c->batch_flip;
    if (lp->through)
        flags |= GE_VJOB_FLAG_UV_ID;
    if (__builtin_expect((flags & GE_VJOB_FLAG_UV_ID) == 0U, 0)) {
        j->us = ge->uscale;
        j->vs = ge->vscale;
        j->uo = ge->uoffset;
        j->vo = ge->voffset;
    }

    j->src         = src_base;
    j->vdst        = c->batch_gpu_v + base;
    j->iw          = c->batch_gpu_i + icur;
    j->vtype_flags = vtype | flags;
    j->def_col     = ge->cached_def_col;
    j->mem_epoch   = c->mem_epoch;
    j->vcount      = (uint16_t)vcount;
    j->add_verts   = (uint16_t)add_verts;
    j->base        = (uint16_t)base;
    j->add_idxs    = (uint16_t)add_idxs;

    wr++;
    w->local_wr = wr;
    /* Publish on job #1, #5, #9, ... (low wakeup latency on short XSTART bursts!) */
    if ((wr & 3U) == 1U) {
        __asm__ volatile("dmb ishst" ::: "memory");
        w->write = wr;
    }

    c->batch_vtx_count = base + add_verts;
    c->batch_idx_count = icur + add_idxs;
    c->frame_draws++;
    c->frame_verts += vcount;
    if (prof_f2 && c->profile_this_frame)
        c->prof_vtx_us += (sceKernelGetProcessTimeWide() - tv0);
}

static __attribute__((noinline)) void handle_prim_native_slow(GxmGeCtx *c, uint32_t arg)
{
    handle_prim_impl(c, arg, 0, 0);
    const GeState       *ge = &c->ge;
    const GeVtypeLayout *lp = &ge->cached_vlayout;
    c->prim_fast_ok = (c->batch_active &&
                       c->batch_writer == 1U &&
                       c->batch_dirty_cnt == 0U &&
                       c->ram_cached_ok &&
                       c->vjob_cur_ptr != NULL &&
                       (ge->regs[GE_CMD_CMODE] & 1U) == 0U &&
                       lp->stride > 0U &&
                       lp->vtx_step <= 128U &&
                       lp->idx_fmt == 0U &&
                       lp->mrp_cnt == 1U &&
                       lp->through == 0U &&
                       (ge->bone_dirty_mask & lp->need_bmask) == 0U &&
                       c->batch_key == (GE_BATCH_TRIS | lp->bkey_hi)) ? 1U : 0U;
}

/*
 * Ultra-lean zero-NEON, zero-spill fast path for steady-state 3D TRIANGLE_STRIP draws (~98% of draws!).
 * Handles both cached Main RAM and valid eDRAM vram_shadow vertices (e.g. GoW streaming buffers).
 */
static __attribute__((noinline, optimize("no-tree-slp-vectorize"))) void handle_prim_fast_native(
    GxmGeCtx * restrict c, uint32_t arg)
{
    uint32_t vcount = arg & 0xFFFFU;
    if (__builtin_expect(c->prim_fast_ok != 0U && !GE_DEBUG_RECORDING() && !GE_DEBUG_SKIPPING() &&
                         (arg >> 16) == GE_PRIM_TRIANGLE_STRIP &&
                         vcount >= 3U && vcount <= 256U, 1)) {
        GeState *ge    = &c->ge;
        uint32_t base  = c->batch_vtx_count;
        uint32_t icur  = c->batch_idx_count;
        uint32_t aidx  = (vcount - 2U) * 3U;
        uint32_t vaddr = ge->vaddr;
        uint32_t vphys = vaddr & GE_ADDR_MASK;

        if (__builtin_expect((base + vcount) <= GE_BATCH_MAX_VERTS &&
                             (icur + aidx)   <= GE_BATCH_MAX_IDXS, 1)) {
            uint32_t       step = ge->cached_vlayout.vtx_step;
            const uint8_t *src_ptr;
            uint32_t       vtf;

            if (__builtin_expect((vphys - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE - 65536U), 1)) {
                src_ptr = (const uint8_t *)(uintptr_t)(vphys + c->ram_vaddr_bias);
                vtf     = ge->cached_prim_strip_vtf;
            } else if ((vphys - PSP_VRAM_BASE) < (PSP_VRAM_END - PSP_VRAM_BASE) &&
                       c->vram_shadow != NULL) {
                uint32_t off      = vphys & PSP_VRAM_MASK;
                uint32_t req_byte = vcount * step;
                if (__builtin_expect(req_byte > (PSP_VRAM_SIZE - off), 0))
                    goto slow_fallback;
                uint32_t end_o = off + req_byte;
                if (__builtin_expect(off >= c->xov_fast_off && end_o <= c->xov_fast_end, 1)) {
                    src_ptr = c->xov_fast_ptr + (off - c->xov_fast_off);
                    vtf     = ge->cached_prim_strip_vtf;
                } else {
                    uint32_t p0 = off >> 16;
                    uint32_t p1 = (end_o - 1U) >> 16;
                    uint32_t pm = (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);
                    if (__builtin_expect((c->xstart_ov_pages & pm) != 0U ||
                                         (c->vram_page_valid & pm) != pm, 0))
                        goto slow_fallback;
                    c->vram_dynamic_pages |= pm & ~c->vram_xstart_pages;
                    c->vjob_vram_pages    |= pm;
                    src_ptr = c->vram_shadow + off;
                    vtf     = ge->cached_prim_strip_vtf & ~GE_VJOB_FLAG_SRC_RAM;
                }
            } else {
                goto slow_fallback;
            }

            ge->vaddr = vaddr + vcount * step;

            GeVjobWorker *w = (__builtin_expect((icur & 15U) == 0U && c->vjob_num_workers > 1U, 0))
                            ? ge_vjob_pick_worker(c)
                            : c->vjob_cur_ptr;
            uint32_t wr = w->local_wr;
            if (__builtin_expect((wr - w->cached_rd) >= GE_VJOB_RING_CAP, 0))
                ge_vjob_wait_space(c, w, wr);

            GeVjob  *j       = &w->ring[wr & GE_VJOB_RING_MASK];
            uint32_t need_bm = ge->cached_vlayout.need_bmask;
            if (need_bm != 0U) {
                if (__builtin_expect((need_bm & 0xF0U) == 0U, 1))
                    __builtin_memcpy(j->bone_idx, ge->bone_pub_slot, 8U);
                else
                    __builtin_memcpy(j->bone_idx, ge->bone_pub_slot, 16U);
            }
            w->wc_dirty    = 1U;
            j->src         = src_ptr;
            j->vdst        = c->batch_gpu_v + base;
            j->iw          = c->batch_gpu_i + icur;
            j->vtype_flags = vtf | c->batch_flip;
            j->def_col     = ge->cached_def_col;
            j->mem_epoch   = c->mem_epoch;
            if (__builtin_expect((vtf & GE_VJOB_FLAG_UV_ID) == 0U, 0)) {
                j->us = ge->uscale;
                j->vs = ge->vscale;
                j->uo = ge->uoffset;
                j->vo = ge->voffset;
            }
            uint32_t p_vc  = vcount | (vcount << 16);
            uint32_t p_bi  = base   | (aidx   << 16);
            __builtin_memcpy(&j->vcount, &p_vc, 4U);
            __builtin_memcpy(&j->base,   &p_bi, 4U);

            wr++;
            w->local_wr = wr;
            if ((wr & 3U) == 1U) {
                __asm__ volatile("dmb ishst" ::: "memory");
                w->write = wr;
            }
            c->batch_vtx_count = base + vcount;
            c->batch_idx_count = icur + aidx;
            c->frame_draws++;
            c->frame_verts += vcount;
            return;
        }
    }
slow_fallback:
    GE_DEBUG_MARK2(3U);
    handle_prim_native_slow(c, arg);
}

static __attribute__((noinline)) void handle_prim_fast(GxmGeCtx *c, uint32_t arg, int trace_only)
{
    handle_prim_impl(c, arg, trace_only, 0);
}

static __attribute__((noinline)) void handle_prim_prof(GxmGeCtx *c, uint32_t arg, int trace_only)
{
    handle_prim_impl(c, arg, trace_only, 1);
}

/* Cubic Bernstein basis for PSP BEZIER patches */
static void bernstein3(float t, float b[4])
{
    float u = 1.0f - t;
    b[0] = u * u * u;
    b[1] = 3.0f * t * u * u;
    b[2] = 3.0f * t * t * u;
    b[3] = t * t * t;
}

static void handle_bezier_or_spline(GxmGeCtx *c, uint32_t arg, int is_spline, int trace_only)
{
    GeState *ge   = &c->ge;
    uint32_t ucnt = (arg >> 0) & 0xFFU;
    uint32_t vcnt = (arg >> 8) & 0xFFU;
    if (ucnt < 4U || vcnt < 4U)
        return;

    GeVtypeLayout l = *ge_get_vtype_layout(ge);
    if (l.stride == 0)
        return;

    uint32_t ctrl_total = ucnt * vcnt;
    uint32_t vaddr = ge->vaddr;
    uint32_t iaddr = ge->iaddr;
    if (l.idx_fmt == 0U)
        ge->vaddr += ctrl_total * l.stride * l.mrp_cnt;
    else
        ge->iaddr += ctrl_total * ((l.idx_fmt == 1U) ? 1U : 2U);

    if (trace_only) {
        c->frame_draws++;
        return;
    }

    uint32_t vavail = 0U, iavail = 0U;
    uint32_t vreq   = ctrl_total * l.stride * l.mrp_cnt;
    uint32_t ireq   = ctrl_total * ((l.idx_fmt == 1U) ? 1U : 2U);
    const uint8_t *vptr = (const uint8_t *)gePspDataPtr(c, vaddr, vreq, &vavail);
    const uint8_t *iptr = l.idx_fmt ? (const uint8_t *)gePspDataPtr(c, iaddr, ireq, &iavail) : NULL;
    if (!vptr || (l.idx_fmt && (!iptr || ireq > iavail)) || ctrl_total > 1024U)
        return;

    if (l.need_bmask != 0U && ge->bone_in_vjob_mask != 0U)
        ge_materialize_bones(c);

    GeRawVert ctrl[1024];
    uint32_t  def_col = ((ge->regs[GE_CMD_AMA] & 0xFFU) << 24)
                      | (ge->regs[GE_CMD_AMC] & 0x00FFFFFFU);
    int rev_nrm = (ge->regs[GE_CMD_RNORM] & 1U) != 0;

    for (uint32_t i = 0; i < ctrl_total; ++i) {
        uint32_t vi = i;
        if (l.idx_fmt == 1U)      vi = iptr[i];
        else if (l.idx_fmt == 2U) vi = ((const uint16_t *)iptr)[i];
        decode_vertex_full_raw(ge, vptr, &l, vi, def_col, rev_nrm, 1, &ctrl[i]);
    }

    uint32_t udiv = ge->regs[GE_CMD_PSUB] & 0xFFU;
    uint32_t vdiv = (ge->regs[GE_CMD_PSUB] >> 8) & 0xFFU;
    if (udiv < 1U) udiv = 1U;
    if (vdiv < 1U) vdiv = 1U;
    if (udiv > 16U) udiv = 16U;
    if (vdiv > 16U) vdiv = 16U;

    uint32_t upatches = is_spline ? (ucnt - 3U) : ((ucnt - 1U) / 3U);
    uint32_t vpatches = is_spline ? (vcnt - 3U) : ((vcnt - 1U) / 3U);
    uint32_t step     = is_spline ? 1U : 3U;

    uint32_t out_tris = upatches * vpatches * udiv * vdiv * 6U;
    if (!ensure_scratch_verts(c, out_tris))
        return;

    uint32_t out_n = 0;
    for (uint32_t vp = 0; vp < vpatches; ++vp) {
        for (uint32_t up = 0; up < upatches; ++up) {
            GeRawVert grid[17][17];
            for (uint32_t iv = 0; iv <= vdiv; ++iv) {
                float tv = (float)iv / (float)vdiv;
                float bv[4];
                bernstein3(tv, bv);
                for (uint32_t iu = 0; iu <= udiv; ++iu) {
                    float tu = (float)iu / (float)udiv;
                    float bu[4];
                    bernstein3(tu, bu);

                    GeRawVert acc;
                    sceClibMemset(&acc, 0, sizeof(acc));
                    float col[4] = { 0 };

                    for (int j = 0; j < 4; ++j) {
                        for (int i = 0; i < 4; ++i) {
                            float w = bu[i] * bv[j];
                            const GeRawVert *cv = &ctrl[(vp * step + (uint32_t)j) * ucnt + (up * step + (uint32_t)i)];
                            acc.pos[0] += cv->pos[0] * w;
                            acc.pos[1] += cv->pos[1] * w;
                            acc.pos[2] += cv->pos[2] * w;
                            acc.nrm[0] += cv->nrm[0] * w;
                            acc.nrm[1] += cv->nrm[1] * w;
                            acc.nrm[2] += cv->nrm[2] * w;
                            acc.uv[0]  += cv->uv[0]  * w;
                            acc.uv[1]  += cv->uv[1]  * w;
                            col[0] += (float)((cv->col >>  0) & 0xFFU) * w;
                            col[1] += (float)((cv->col >>  8) & 0xFFU) * w;
                            col[2] += (float)((cv->col >> 16) & 0xFFU) * w;
                            col[3] += (float)((cv->col >> 24) & 0xFFU) * w;
                        }
                    }
                    uint32_t r = col[0] > 255.0f ? 255U : (uint32_t)(col[0] + 0.5f);
                    uint32_t g = col[1] > 255.0f ? 255U : (uint32_t)(col[1] + 0.5f);
                    uint32_t b = col[2] > 255.0f ? 255U : (uint32_t)(col[2] + 0.5f);
                    uint32_t a = col[3] > 255.0f ? 255U : (uint32_t)(col[3] + 0.5f);
                    acc.col = (a << 24) | (b << 16) | (g << 8) | r;
                    grid[iv][iu] = acc;
                }
            }

            for (uint32_t iv = 0; iv < vdiv; ++iv) {
                for (uint32_t iu = 0; iu < udiv; ++iu) {
                    ge_pack_raw_vert_wc(&c->scratch_verts[out_n++], &grid[iv    ][iu    ]);
                    ge_pack_raw_vert_wc(&c->scratch_verts[out_n++], &grid[iv    ][iu + 1]);
                    ge_pack_raw_vert_wc(&c->scratch_verts[out_n++], &grid[iv + 1][iu    ]);
                    ge_pack_raw_vert_wc(&c->scratch_verts[out_n++], &grid[iv + 1][iu    ]);
                    ge_pack_raw_vert_wc(&c->scratch_verts[out_n++], &grid[iv    ][iu + 1]);
                    ge_pack_raw_vert_wc(&c->scratch_verts[out_n++], &grid[iv + 1][iu + 1]);
                }
            }
        }
    }

    if (out_n > 0)
        submit_draw(c, GE_PRIM_TRIANGLES, c->scratch_verts, out_n, (int)l.through,
                    (l.col_fmt >= 4U) ? 1 : 0, ge_valpha_class(&l));
}

static __attribute__((noinline)) void handle_bbox(GxmGeCtx *c, uint32_t count)
{
    GeState *ge = &c->ge;
    ge->bbox_result = 1;
    if (count == 0)
        return;

    const GeVtypeLayout *lp = ge_get_vtype_layout(ge);
    if (lp->stride == 0 || lp->through)
        return;

    uint32_t vtx_step = lp->stride * lp->mrp_cnt;
    uint32_t vaddr    = ge->vaddr;
    uint32_t iaddr    = ge->iaddr;
    uint32_t idx_fmt  = lp->idx_fmt;
    if (idx_fmt == 0U)
        ge->vaddr += count * vtx_step;
    else
        ge->iaddr += count * ((idx_fmt == 1U) ? 1U : 2U);

    const uint8_t *idx_src = NULL;
    uint32_t       max_vi  = count - 1U;
    if (__builtin_expect(idx_fmt != 0U, 0)) {
        uint32_t iavail = 0U;
        uint32_t ireq   = count * ((idx_fmt == 1U) ? 1U : 2U);
        const uint8_t *iptr = (const uint8_t *)gePspDataPtr(c, iaddr, ireq, &iavail);
        if (!iptr || ireq > iavail)
            return;
        idx_src = iptr;
        int idx_cached = (ge_is_psp_ram(iaddr) && c->ram_cached_ok) ||
                         (ge_is_psp_vram(iaddr) && c->vram_shadow != NULL);
        if (!idx_cached && ireq <= 64U * 1024U) {
            uint8_t *ci = ensure_raw_buf(&c->raw_idx_buf, &c->raw_idx_cap, ireq);
            if (ci) {
                sceClibMemcpy(ci, iptr, ireq);
                idx_src = ci;
            }
        }
        max_vi = 0U;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t vi = (idx_fmt == 1U) ? (uint32_t)idx_src[i] : (uint32_t)ge_read_u16(idx_src + i * 2U);
            if (vi > max_vi)
                max_vi = vi;
        }
    }

    /* Inline fast vertex pointer lookup (avoids gePspDataPtr & uidiv on valid RAM/VRAM) */
    uint32_t       vreq     = (max_vi + 1U) * vtx_step;
    uint32_t       vphys    = vaddr & GE_ADDR_MASK;
    uint32_t       vavail   = 0U;
    uint32_t       max_vidx = 0U;
    const uint8_t *vsrc     = NULL;

    if (vphys >= PSP_VRAM_BASE && vphys < PSP_VRAM_END && c->vram_shadow != NULL) {
        uint32_t off = vphys & PSP_VRAM_MASK;
        vavail = PSP_VRAM_SIZE - off;
        if (__builtin_expect(vreq <= vavail, 1)) {
            uint32_t p0 = off >> 16;
            uint32_t p1 = (off + vreq - 1U) >> 16;
            uint32_t pm = (0xFFFFFFFFU >> (31U - p1)) & (0xFFFFFFFFU << p0);
            if (__builtin_expect((c->xstart_ov_pages & pm) != 0U, 0))
                geVramShadowCommitRange(c, off, off + vreq);
            if ((c->vram_page_valid & pm) == pm) {
                c->vram_dynamic_pages |= pm & ~c->vram_xstart_pages;
                vsrc     = c->vram_shadow + off;
                max_vidx = max_vi + 1U;
            }
        }
    } else if (vphys >= PSP_RAM_BASE && vphys < PSP_RAM_END && c->ram_cached_ok) {
        vavail = PSP_RAM_END - vphys;
        if (__builtin_expect(vreq <= vavail, 1)) {
            vsrc     = (const uint8_t *)(uintptr_t)(c->ram_cached_base + (vphys - PSP_RAM_BASE));
            max_vidx = max_vi + 1U;
        }
    }

    if (!vsrc) {
        const uint8_t *vptr = (const uint8_t *)gePspDataPtr(c, vaddr, vreq, &vavail);
        if (!vptr || vavail < vtx_step)
            return;
        max_vidx = (vreq <= vavail) ? (max_vi + 1U) : (vavail / vtx_step);
        vsrc     = vptr;
        int vtx_cached = (ge_is_psp_ram(vaddr) && c->ram_cached_ok) ||
                         (ge_is_psp_vram(vaddr) && c->vram_shadow != NULL);
        if (!vtx_cached && vreq <= 64U * 1024U && vreq <= vavail) {
            uint8_t *cv = ensure_raw_buf(&c->raw_vtx_buf, &c->raw_vtx_cap, vreq);
            if (cv) {
                sceClibMemcpy(cv, vptr, vreq);
                vsrc = cv;
            }
        }
    }

    if (ge->world_view_dirty) {
        float w44[16], v44[16];
        mtx43_to_44_col(ge->world, w44);
        mtx43_to_44_col(ge->view,  v44);
        mtx44_mul_col(ge->world_view, v44, w44);
        ge->world_view_dirty = 0;
        ge->mvp_dirty        = 1;
    }
    if (ge->mvp_dirty) {
        mtx44_mul_col(ge->mvp, ge->proj, ge->world_view);
        ge->mvp_dirty = 0;
    }

    float32x4_t m0 = vld1q_f32(&ge->mvp[ 0]);
    float32x4_t m1 = vld1q_f32(&ge->mvp[ 4]);
    float32x4_t m2 = vld1q_f32(&ge->mvp[ 8]);
    float32x4_t m3 = vld1q_f32(&ge->mvp[12]);

    /*
     * Homogeneous clip-space BBOX test (handles behind-camera w <= 0 safely!).
     * Only cull if ALL corners lie strictly behind w <= 0, or ALL corners have cw > 0
     * and share a single outside frustum plane.
     */
    uint32_t all_out    = 0x3FU;
    int      all_behind = 1;
    int      any_behind = 0;

    if (lp->need_bmask != 0U && ge->bone_in_vjob_mask != 0U)
        ge_materialize_bones(c);

    if (__builtin_expect(lp->mrp_cnt == 1U && lp->wgt_fmt == 0U &&
                         (lp->pos_fmt == 2U || lp->pos_fmt == 3U), 1)) {
        /* Position-only NEON fast path (skips UV/color/normal/memset completely!) */
        uint32_t    step    = lp->stride;
        uint32_t    off_pos = lp->off_pos;
        int         p_f32   = (lp->pos_fmt == 3U);
        float32x4_t v_pscl  = vdupq_n_f32(1.0f / 32768.0f);

        for (uint32_t i = 0; i < count; ++i) {
            uint32_t vi = i;
            if (idx_fmt == 1U)      vi = (uint32_t)idx_src[i];
            else if (idx_fmt == 2U) vi = (uint32_t)ge_read_u16(idx_src + i * 2U);
            if (vi >= max_vidx)
                return;

            const uint8_t *pp = vsrc + vi * step + off_pos;
            float32x4_t    vp;
            if (p_f32) {
                float tmp_p[4] = {
                    ge_read_f32(pp + 0U),
                    ge_read_f32(pp + 4U),
                    ge_read_f32(pp + 8U),
                    0.0f
                };
                vp = vld1q_f32(tmp_p);
            } else {
                vp = ge_neon_load_s16x3(pp, (vi + 1U) < max_vidx, v_pscl);
            }

            float32x2_t vplo = vget_low_f32(vp);
            float32x2_t vphi = vget_high_f32(vp);
            float32x4_t clip = vmlaq_lane_f32(m3, m0, vplo, 0);
            clip = vmlaq_lane_f32(clip, m1, vplo, 1);
            clip = vmlaq_lane_f32(clip, m2, vphi, 0);

            float cw = vgetq_lane_f32(clip, 3);
            if (cw <= 0.0f) {
                any_behind = 1;
                continue;
            }
            all_behind = 0;

            float    cx  = vgetq_lane_f32(clip, 0);
            float    cy  = vgetq_lane_f32(clip, 1);
            float    cz  = vgetq_lane_f32(clip, 2);
            uint32_t out = 0;
            if (cx < -cw) out |= (1U << 0);
            if (cx >  cw) out |= (1U << 1);
            if (cy < -cw) out |= (1U << 2);
            if (cy >  cw) out |= (1U << 3);
            if (cz < -cw) out |= (1U << 4);
            if (cz >  cw) out |= (1U << 5);
            all_out &= out;
            if (all_out == 0U && !all_behind)
                break;  /* Early-out: already proven inside frustum! */
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t vi = i;
            if (idx_fmt == 1U)      vi = (uint32_t)idx_src[i];
            else if (idx_fmt == 2U) vi = (uint32_t)ge_read_u16(idx_src + i * 2U);
            if (vi >= max_vidx)
                return;

            GeVertex gv;
            decode_vertex_full(ge, vsrc, lp, vi, 0xFFFFFFFFU, 0, 0, &gv);

            float32x4_t clip = vmlaq_n_f32(m3, m0, gv.pos[0]);
            clip = vmlaq_n_f32(clip, m1, gv.pos[1]);
            clip = vmlaq_n_f32(clip, m2, gv.pos[2]);

            float cw = vgetq_lane_f32(clip, 3);
            if (cw <= 0.0f) {
                any_behind = 1;
                continue;
            }
            all_behind = 0;

            float    cx  = vgetq_lane_f32(clip, 0);
            float    cy  = vgetq_lane_f32(clip, 1);
            float    cz  = vgetq_lane_f32(clip, 2);
            uint32_t out = 0;
            if (cx < -cw) out |= (1U << 0);
            if (cx >  cw) out |= (1U << 1);
            if (cy < -cw) out |= (1U << 2);
            if (cy >  cw) out |= (1U << 3);
            if (cz < -cw) out |= (1U << 4);
            if (cz >  cw) out |= (1U << 5);
            all_out &= out;
            if (all_out == 0U && !all_behind)
                break;
        }
    }

    if (all_behind)
        ge->bbox_result = 0;
    else if (any_behind)
        ge->bbox_result = 1;
    else
        ge->bbox_result = (all_out == 0U) ? 1 : 0;

    c->frame_bbox_calls++;
    if (!ge->bbox_result)
        c->frame_bbox_culled++;
}

/* ---- Allegrex Callback Signaling (for SIGNAL / FINISH) ---- */

/* How to raise a callback that suspends the list until its handler returned */
#define GE_SUSPEND              1
#define GE_SUSPEND_KEEP_SCENE   2

/* The handler usually returns within this time: too short to go to sleep */
#define GE_SUSPEND_SPIN_US      400ULL

static int raise_ge_callback_cbid(GxmGeCtx *c, GxmGeListSlot *slot, int32_t cbid,
                                  uint32_t kind, uint32_t sig_arg, uint32_t pc, int suspend)
{
    GxmGeShared *s = c->shm;
    if (!s || cbid < 0 || cbid >= 16)
        return 0;

    /* Skip virtual IRQ completely if game did not register this callback kind */
    if (s->cb_tracking_ready) {
        uint32_t bit  = 1U << (uint32_t)cbid;
        uint32_t mask = (kind == GXM_GE_SIG_FINISH) ? s->cb_has_finish_mask : s->cb_has_signal_mask;
        if ((mask & bit) == 0U)
            return 0;
    }

    static int s_cb_logged = 0;
    if (s_cb_logged < 1) {
        geBootLog("[gxm_ge] raise_cb cbid=%d kind=%u arg=0x%X pc=0x%08X susp=%d\n",
                  (int)cbid, (unsigned)kind, (unsigned)sig_arg, (unsigned)pc, suspend);
        s_cb_logged++;
    }

    /* Push onto lockless FIFO callback ring (drains cleanly without IRQ re-entry!) */
    uint64_t tcb0 = sceKernelGetProcessTimeWide();
    uint32_t w = s->cb_write;
    if ((w - s->cb_read) < GXM_GE_CB_RING_CAP) {
        GxmGeCbEvent *ev = &s->cb_ring[w & GXM_GE_CB_RING_MASK];
        ev->cbid = (uint32_t)cbid;
        ev->kind = kind;
        ev->arg  = sig_arg;
        ev->pc   = pc;
        __sync_synchronize();
        s->cb_write = w + 1U;
    }

    uint32_t seq = 0;
    if (suspend && slot != NULL) {
        seq = slot->sig_pending + 1U;
        slot->sig_pending = seq;
        if (c->in_scene && suspend != GE_SUSPEND_KEEP_SCENE)
            geVfbEndScene(c);
    }
    __sync_synchronize();

    /*
     * Dekker guard: ONLY call sceCompatInterrupt(12) if Allegrex is NOT
     * already draining cb_ring (irq_pending == 0). Prevents compatInterrupt()
     * from ever spinning on gCompatMutex and starving ScePspemu audio/IO!
     */
    int irq_sent = 0;
    if (s->irq_pending == 0U) {
        s->irq_pending = 1U;
        __sync_synchronize();
        int irc = sceCompatInterrupt(GXM_GE_VIRTUAL_INTR);
        if (irc != 0)
            geBootLog("[gxm_ge] sceCompatInterrupt(%d) -> 0x%08X\n",
                      GXM_GE_VIRTUAL_INTR, (unsigned)irc);
        irq_sent = 1;
    }

    if (suspend && slot != NULL) {
        uint64_t t0 = sceKernelGetProcessTimeWide();
        while (slot->sig_ack != seq && c->running) {
            if (s->mode == GXM_GE_MODE_OFF || c->state_park_req)
                break;
            uint64_t dt = sceKernelGetProcessTimeWide() - t0;
            if (dt > 200000ULL)
                break;  /* 200ms watchdog */
            if (dt < GE_SUSPEND_SPIN_US) {
                __asm__ volatile("yield" ::: "memory");
                continue;
            }
            /* Core 0 may be waiting for the scene to end */
            if (c->in_scene && c->core0_wants_scene)
                geVfbEndScene(c);
            sceKernelDelayThread(100);
        }
    }
    c->prof_cb_us += (sceKernelGetProcessTimeWide() - tcb0);
    return irq_sent;
}

static void raise_ge_callback(GxmGeCtx *c, GxmGeListSlot *slot, uint32_t kind,
                              uint32_t sig_arg, uint32_t pc, int suspend)
{
    if (!slot)
        return;
    raise_ge_callback_cbid(c, slot, slot->cbid, kind, sig_arg, pc, suspend);
}

/*
 * O(1) 256-byte register-change flush classifier for geParserExecuteSlot():
 *   0 = always flush on change
 *   1 = never flush (CPU-only / mip 1..7 / dither)
 *   2 = skip during 2D THROUGH batches (3D-only)
 *   3 = skip during 2D THROUGH or when !LTE && TMAP != 2 (light params)
 *   4 = skip during 2D THROUGH or when !FGE (fog params)
 *   5 = skip when !ATE (ATEST)
 *   6 = skip when !CTE (CTEST/CREF/CMSK)
 *   7 = skip when !STE (STEST/SOP)
 *   8 = skip when !ZTE (ZTEST/ZMSK)
 *   9 = skip when !ABE (ALPHA/SFIX/DFIX)
 *  10 = skip when !LOE (LOP)
 */
static uint8_t s_cmd_flush_class[256];
static int     s_cmd_flush_init = 0;

static void init_cmd_flush_table(void)
{
    if (s_cmd_flush_init)
        return;
    sceClibMemset(s_cmd_flush_class, 0, sizeof(s_cmd_flush_class));

    s_cmd_flush_class[GE_CMD_VTYPE] = 1;
    s_cmd_flush_class[GE_CMD_RNORM] = 1;
    s_cmd_flush_class[GE_CMD_TSYNC] = 1;
    s_cmd_flush_class[GE_CMD_CBP]   = 1;
    s_cmd_flush_class[GE_CMD_CBPH]  = 1;
    for (uint32_t o = GE_CMD_TBP1;   o <= GE_CMD_TBP7;   ++o) s_cmd_flush_class[o] = 1;
    for (uint32_t o = GE_CMD_TBW1;   o <= GE_CMD_TBW7;   ++o) s_cmd_flush_class[o] = 1;
    for (uint32_t o = GE_CMD_TSIZE1; o <= GE_CMD_TSIZE7; ++o) s_cmd_flush_class[o] = 1;
    for (uint32_t o = GE_CMD_DTH0;   o <= GE_CMD_DTH3;   ++o) s_cmd_flush_class[o] = 1;

    /* Only choose among mip levels. Gran Turismo sets a new bias for every few triangles */
    s_cmd_flush_class[GE_CMD_TLEVEL] = 1;
    s_cmd_flush_class[GE_CMD_TSLOPE] = 1;

    for (uint32_t o = GE_CMD_LTE;    o <= GE_CMD_BCE;    ++o) s_cmd_flush_class[o] = 2;
    s_cmd_flush_class[GE_CMD_FGE]     = 2;
    for (uint32_t o = GE_CMD_XSCALE; o <= GE_CMD_ZPOS;   ++o) s_cmd_flush_class[o] = 2;
    s_cmd_flush_class[GE_CMD_OFFSETX] = 2;
    s_cmd_flush_class[GE_CMD_OFFSETY] = 2;
    s_cmd_flush_class[GE_CMD_SHADE]   = 2;
    s_cmd_flush_class[GE_CMD_FFACE]   = 2;
    s_cmd_flush_class[GE_CMD_MINZ]    = 2;
    s_cmd_flush_class[GE_CMD_MAXZ]    = 2;

    /* Lighting-only state: skipped when through-mode OR (!LTE && tmap != 2) */
    s_cmd_flush_class[GE_CMD_CMAT]    = 3;
    s_cmd_flush_class[GE_CMD_EMC]     = 3;
    s_cmd_flush_class[GE_CMD_DMC]     = 3;
    s_cmd_flush_class[GE_CMD_SMC]     = 3;
    s_cmd_flush_class[GE_CMD_SPOW]    = 3;
    for (uint32_t o = GE_CMD_ALC;    o <= GE_CMD_SLC3;   ++o) s_cmd_flush_class[o] = 3;

    s_cmd_flush_class[GE_CMD_FOG1]  = 4;
    s_cmd_flush_class[GE_CMD_FOG2]  = 4;
    s_cmd_flush_class[GE_CMD_FC]    = 4;
    s_cmd_flush_class[GE_CMD_ATEST] = 5;
    s_cmd_flush_class[GE_CMD_CTEST] = 6;
    s_cmd_flush_class[GE_CMD_CREF]  = 6;
    s_cmd_flush_class[GE_CMD_CMSK]  = 6;
    s_cmd_flush_class[GE_CMD_STEST] = 7;
    s_cmd_flush_class[GE_CMD_SOP]   = 7;
    s_cmd_flush_class[GE_CMD_ZTEST] = 8;
    s_cmd_flush_class[GE_CMD_ZMSK]  = 8;
    s_cmd_flush_class[GE_CMD_ALPHA] = 9;
    s_cmd_flush_class[GE_CMD_SFIX]  = 9;
    s_cmd_flush_class[GE_CMD_DFIX]  = 9;
    s_cmd_flush_class[GE_CMD_LOP]   = 10;

    /* Texture-only state: skipped when TME == 0 */
    s_cmd_flush_class[GE_CMD_TBP0]   = 11;
    s_cmd_flush_class[GE_CMD_TBW0]   = 11;
    s_cmd_flush_class[GE_CMD_TSIZE0] = 11;
    s_cmd_flush_class[GE_CMD_TMODE]  = 11;
    s_cmd_flush_class[GE_CMD_TPSM]   = 11;
    s_cmd_flush_class[GE_CMD_CLUT]   = 11;
    s_cmd_flush_class[GE_CMD_TFUNC]  = 11;
    s_cmd_flush_class[GE_CMD_TEC]    = 11;
    s_cmd_flush_class[GE_CMD_TFILTER] = 11;
    s_cmd_flush_class[GE_CMD_TWRAP]   = 11;

    for (uint32_t i = 0; i < 256U; ++i)
        s_u8_div128[i] = (float)i * (1.0f / 128.0f);

    s_cmd_flush_init = 1;
}

/* ---- Cold Out-of-Line Helpers for Zero-Spill geParserExecuteSlot() ---- */

static inline void ge_invalidate_call_ptrs(GeState *ge)
{
    uint32_t d = ge->call_depth;
    for (uint32_t i = 0; i < d; ++i) {
        ge->call_frames[i].ptr = NULL;
        ge->call_frames[i].end = NULL;
    }
}

static inline int ge_dirty_cls_skip(const GeState *ge, int batch_through, uint8_t cls)
{
    switch (cls) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return batch_through;
    case 3:  return batch_through ||
                    (!(ge->regs[GE_CMD_LTE] & 1U) && ((ge->regs[GE_CMD_TMAP] & 3U) != 2U));
    case 4:  return batch_through || !(ge->regs[GE_CMD_FGE] & 1U);
    case 5:  return !(ge->regs[GE_CMD_ATE] & 1U);
    case 6:  return !(ge->regs[GE_CMD_CTE] & 1U);
    case 7:  return !(ge->regs[GE_CMD_STE] & 1U);
    case 8:  return !(ge->regs[GE_CMD_ZTE] & 1U);
    case 9:  return !(ge->regs[GE_CMD_ABE] & 1U);
    case 10: return !(ge->regs[GE_CMD_LOE] & 1U);
    case 11: return !(ge->regs[GE_CMD_TME] & 1U);
    default: return 0;
    }
}

static __attribute__((noinline)) void ge_batch_check_dirty(GxmGeCtx *c)
{
    if (__builtin_expect(c->telem != NULL && c->telem->capturing_f2, 0))
        c->telem->f2_dirty_chk++;
    GeState *ge         = &c->ge;
    uint32_t dcnt       = c->batch_dirty_cnt;
    int      need_flush = 0;
    int      has_cload  = 0;
    int      has_tflush = 0;
    uint32_t flush_op   = 0xF1U;

    for (uint32_t i = 0; i < dcnt; ++i) {
        uint8_t op = c->batch_dirty[i].op;
        if (op == GE_CMD_CLOAD) {
            has_cload = 1;
            continue;
        }
        if (op == GE_CMD_TFLUSH) {
            has_tflush = 1;
            continue;
        }
        /*
         * Monster Hunter Portable 3rd changes the front face 600 times per frame. The vertex
         * workers wind such triangles the other way round instead, which keeps the batch.
         */
        if (op == GE_CMD_FFACE && c->vjob_cur_ptr != NULL && c->batch_kind == GE_BATCH_TRIS)
            continue;
        uint32_t sv = c->batch_dirty[i].saved;
        if (ge->regs[op] != sv && !ge_dirty_cls_skip(ge, c->batch_through, s_cmd_flush_class[op])) {
            need_flush = 1;
            flush_op   = op;
            break;
        }
    }

    if (need_flush) {
        c->last_flush_op = flush_op;
        geParserFlushBatch(c);
        return;
    }

    for (uint32_t i = 0; i < dcnt; ++i) {
        uint8_t op = c->batch_dirty[i].op;
        c->batch_dirty_mask[op >> 5] &= ~(1U << (op & 31U));
    }
    c->batch_dirty_cnt = 0U;
    c->batch_flip      = 0U;
    if (((ge->regs[GE_CMD_FFACE] ^ c->batch_fface) & 1U) != 0U &&
        (ge->regs[GE_CMD_BCE] & 1U) != 0U && !c->batch_through)
        c->batch_flip = GE_VJOB_FLAG_FLIP;

    /* Lazy CLOAD check: skip hash/flush when !TME, non-indexed PSM, or identical CLUT hash */
    if (has_cload && ge->clut_pend_load != 0U &&
        (ge->regs[GE_CMD_TME] & 1U) != 0U && ge_tpsm_is_indexed(ge->regs[GE_CMD_TPSM])) {
        int      prof = c->profile_this_frame;
        uint64_t tc0  = prof ? sceKernelGetProcessTimeWide() : 0ULL;
        uint32_t cbp  = ge->clut_pend_cbp;
        uint32_t blk  = ge->clut_pend_blocks;
        uint32_t nh   = 0U;
        uint32_t ep   = 1U;
        int      rc   = ge_resolve_clut_hash(c, cbp, blk, &nh, &ep);
        if (rc == 1 && (nh != ge->clut_hash || blk != ge->clut_blocks)) {
            if (prof) {
                c->prof_clut_us += (sceKernelGetProcessTimeWide() - tc0);
                tc0 = 0ULL;
            }
            c->last_flush_op = GE_CMD_CLOAD;
            geParserFlushBatch(c);
            ge_commit_clut_resolved(ge, cbp, blk, nh, ep);
        } else {
            if (rc == 1) {
                ge->clut_cbp       = cbp;
                ge->clut_val_epoch = ep;
            }
            ge->clut_pend_load = 0U;
        }
        if (prof && tc0 != 0ULL)
            c->prof_clut_us += (sceKernelGetProcessTimeWide() - tc0);
    }

    /*
     * Lazy TFLUSH check: within an uninterrupted mem_epoch (no XSTART/DMAC/STALL/SIGNAL),
     * Main RAM and swizzled/paletted eDRAM textures cannot change between draws of the
     * same open batch! Still bump tex_flush_gen so any subsequent different texture sees
     * the TFLUSH, and eagerly flush ONLY for linear direct-color VRAM (self-RTT/canvas)
     * or DMAC-dirtied eDRAM.
     */
    if (has_tflush && ge->tex_flush_pending != 0U) {
        if (c->batch_active && (ge->regs[GE_CMD_TME] & 1U) != 0U) {
            uint32_t tbp         = (ge->regs[GE_CMD_TBP0] & 0x00FFFFF0U)
                                 | ((ge->regs[GE_CMD_TBW0] & 0x00FF0000U) << 8);
            uint32_t tbw         = ge->regs[GE_CMD_TBW0] & 0x7FFU;
            uint32_t psm         = ge->regs[GE_CMD_TPSM] & 0xFU;
            uint32_t swz         = ((psm >= GE_PSM_DXT1 && psm <= GE_PSM_DXT5) || tbw == 0U)
                                 ? 0U : (ge->regs[GE_CMD_TMODE] & 1U);
            int      is_vram_lin = ge_is_psp_vram(tbp) && !swz && psm <= GE_PSM_8888;
            int      vram_dirty  = (c->shm != NULL && c->shm->vram_dirty_mask != 0U);
            if (is_vram_lin || vram_dirty) {
                c->last_flush_op = GE_CMD_TFLUSH;
                geParserFlushBatch(c);
            }
        }
        ge_commit_pending_tflush(c);
    }
}

static __attribute__((noinline)) void ge_exec_default_changed(
    GxmGeCtx *c, uint32_t op, uint32_t arg, uint32_t prev_val)
{
    if (__builtin_expect(c->telem != NULL && c->telem->capturing_f2, 0))
        c->telem->f2_def_chg++;
    c->prim_fast_ok = 0U;
    GeState *ge = &c->ge;
    if (op >= GE_CMD_LT0 && op <= GE_CMD_SLC3) {
        ge->light_cache_dirty = 1;
        ge->light_full_dirty  = 1;
        ge->env_cache_dirty   = 1;
        ge->vuni_reg_gen++;
    } else if (op >= GE_CMD_EMC && op <= GE_CMD_ALA) {
        ge->mat_cache_dirty = 1;
        ge->vuni_reg_gen++;
        if (op == GE_CMD_AMC || op == GE_CMD_AMA)
            ge_update_vjob_cache(ge);
    } else if (op == GE_CMD_TEXTURE_ENV) {
        ge->env_cache_dirty = 1;
        ge->vuni_reg_gen++;
    } else if (op == GE_CMD_LTE || op == GE_CMD_RNORM || op == GE_CMD_TMAP) {
        ge_update_vjob_cache(ge);
    }

    if (!c->batch_active)
        return;

    uint8_t cls = s_cmd_flush_class[op];
    if (cls == 1U)
        return;

    /* Record into lazy undo log so epilogue/prologue A->B->A reg toggles never break batching! */
    uint32_t widx = op >> 5;
    uint32_t bit  = 1U << (op & 31U);
    if ((c->batch_dirty_mask[widx] & bit) == 0U) {
        if (c->batch_dirty_cnt < GE_BATCH_DIRTY_MAX) {
            c->batch_dirty_mask[widx]         |= bit;
            c->batch_dirty[c->batch_dirty_cnt].op    = (uint8_t)op;
            c->batch_dirty[c->batch_dirty_cnt].saved = prev_val;
            c->batch_dirty_cnt++;
        } else {
            /* Overflow (>32 distinct state regs dirtied without PRIM): flush eagerly with exact state */
            ge->regs[op]     = prev_val;
            c->last_flush_op = op;
            geParserFlushBatch(c);
            ge->regs[op]     = arg;
        }
    }
}

typedef struct {
    uint32_t        pc;
    uint32_t        stall;
    const uint32_t *ptr;
    const uint32_t *end;
    uint32_t        word;
} GeExecRefill;

/*
 * Locate display-list words at eDRAM offset `off` without merging overlays.
 * Returns the live overlay pointer when an XSTART overlay covers `off`, or NULL when
 * canonical vram_shadow holds them. *rem_out receives the bytes readable before the
 * enclosing overlay ends, the next overlay begins, or the 64 KiB page ends.
 */
static __attribute__((noinline)) const uint32_t *ge_dl_overlay_span(
    GxmGeCtx *c, uint32_t off, uint32_t *rem_out)
{
    uint32_t limit = ((off >> 16) + 1U) << 16;

    if (__builtin_expect((c->xstart_ov_pages & (1U << (off >> 16))) != 0U, 0)) {
        for (uint32_t i = 0; i < c->xstart_ov_cnt; ++i) {
            const GeXstartOv *ov = &c->xstart_ov[i];
            if (off >= ov->off && off < ov->end) {
                const uint8_t *p   = ov->ptr + (off - ov->off);
                uint32_t       rem = (ov->end - off) & ~3U;
                if (rem == 0U || ((uintptr_t)p & 3U) != 0U) {
                    /* Command word straddles the overlay edge or is misaligned */
                    geVramShadowCommitRange(c, off, off + 4U);
                    return ge_dl_overlay_span(c, off, rem_out);
                }
                *rem_out = rem;
                return (const uint32_t *)p;
            }
            if (ov->off > off && ov->off < limit)
                limit = ov->off;
        }
        if (limit - off < 4U) {
            geVramShadowCommitRange(c, off, off + 4U);
            return ge_dl_overlay_span(c, off, rem_out);
        }
    }

    *rem_out = limit - off;
    return NULL;
}

/*
 * Refill stream cursor or wait on stall_addr.
 * Passed via a cold-only struct so cur_ptr/cur_end/pc/stall/word are NEVER
 * address-taken in the hot command loop (true zero-spill ARM register allocation!).
 * Returns: 1 = word fetched, 0 = yielded/stalled, -1 = invalid pc.
 */
static __attribute__((noinline)) int ge_exec_refill_or_stall(
    GxmGeCtx *c, GxmGeListSlot *slot, int trace_only, GeExecRefill *rf)
{
    GxmGeShared *s     = c->shm;
    uint32_t     pc    = rf->pc;
    uint32_t     stall = rf->stall;

    c->frame_refills++;

    for (;;) {
        if (stall != 0U && pc == stall) {
            uint32_t live_stall = slot->stall_addr & GE_ADDR_MASK_WORD;
            if (live_stall != stall) {
                stall = live_stall;
                geInvalidateCachedPspRam(c);
                if (++c->mem_epoch == 0U)
                    c->mem_epoch = 1U;
                ge_invalidate_call_ptrs(&c->ge);
                c->vram_page_valid &= ~c->vram_dynamic_pages;
                c->spad_valid       = 0;
                rf->stall = stall;
                rf->ptr   = NULL;
                rf->end   = NULL;
                continue;
            }

            if (trace_only) {
                slot->list_addr = pc;
                return 0;
            }

            /* The game may recycle streamed RAM once it observes the stall */
            geVramShadowCommitOverlays(c);
            ge_vjob_publish_all(c);
            slot->state = GXM_GE_LIST_STALL_REACHED;
            __sync_synchronize();
            uint64_t wait_t0     = sceKernelGetProcessTimeWide();
            int      ended_scene = 0;
            int      unstalled   = 0;
            while (c->running && slot->in_use) {
                if (s->mode == GXM_GE_MODE_OFF)
                    return 0;
                if (c->state_park_req) {
                    slot->list_addr = pc;
                    return 0;
                }
                uint32_t new_stall = slot->stall_addr & GE_ADDR_MASK_WORD;
                if (new_stall != stall) {
                    stall = new_stall;
                    geInvalidateCachedPspRam(c);
                    if (++c->mem_epoch == 0U)
                        c->mem_epoch = 1U;
                    ge_invalidate_call_ptrs(&c->ge);
                    c->vram_page_valid &= ~c->vram_dynamic_pages;
                    c->spad_valid       = 0;
                    rf->stall = stall;
                    rf->ptr   = NULL;
                    rf->end   = NULL;
                    unstalled = 1;
                    break;
                }
                if (s->ring_read != s->ring_write) {
                    if (c->profile_this_frame)
                        c->prof_stall_us += (sceKernelGetProcessTimeWide() - wait_t0);
                    slot->list_addr = pc;
                    return 0;
                }
                uint64_t dt = sceKernelGetProcessTimeWide() - wait_t0;
                if (!ended_scene && (c->core0_wants_scene || dt > 500ULL)) {
                    geParserFlushBatch(c);
                    if (c->in_scene)
                        geVfbEndScene(c);
                    ended_scene = 1;
                }
                if (dt > 2000ULL) {
                    if (c->profile_this_frame)
                        c->prof_stall_us += dt;
                    slot->list_addr = pc;
                    return 0;
                }
                if (dt <= 500ULL) {
                    __asm__ volatile("yield" ::: "memory");
                } else {
                    c->vjob_list_active = 0;
                    sceKernelDelayThread(50);
                }
            }
            if (c->profile_this_frame)
                c->prof_stall_us += (sceKernelGetProcessTimeWide() - wait_t0);
            slot->state = GXM_GE_LIST_QUEUED;
            if (!unstalled)
                return 0;
            if (!trace_only)
                c->vjob_list_active = 1;
            continue;
        }

        if ((pc - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE) && c->ram_cached_ok) {
            uint32_t page_rem = PSP_RAM_END - pc;
            if (stall != 0U && stall > pc && (stall - pc) < page_rem)
                page_rem = stall - pc;
            const uint32_t *p = (const uint32_t *)(uintptr_t)(c->ram_cached_base + (pc - PSP_RAM_BASE));
            const uint32_t *e = p + (page_rem >> 2);
            if (p >= e)
                return -1;
            rf->word = *p++;
            rf->ptr  = p;
            rf->end  = e;
            return 1;
        }

        if ((pc - PSP_VRAM_BASE) < (PSP_VRAM_END - PSP_VRAM_BASE) && c->vram_shadow != NULL) {
            uint32_t off      = pc & PSP_VRAM_MASK;
            uint32_t p0       = off >> 16;
            uint32_t pmask    = 1U << p0;
            uint32_t page_rem = 0U;

            /* Display list streamed by XSTART: execute it straight from its overlay */
            const uint32_t *p = ge_dl_overlay_span(c, off, &page_rem);
            if (p != NULL) {
                if (stall != 0U && stall > pc && (stall - pc) < page_rem)
                    page_rem = stall - pc;
                rf->word = *p++;
                rf->ptr  = p;
                rf->end  = p - 1U + (page_rem >> 2);
                return 1;
            }
            if ((c->vram_page_valid & pmask) == 0U) {
                uint32_t avail = 0U;
                if (!gePspDataPtr(c, pc, 4U, &avail) || avail < 4U)
                    return -1;
            } else {
                c->vram_dynamic_pages |= pmask & ~c->vram_xstart_pages;
            }
            if (stall != 0U && stall > pc && (stall - pc) < page_rem)
                page_rem = stall - pc;
            p = (const uint32_t *)(c->vram_shadow + off);
            const uint32_t *e = p + (page_rem >> 2);
            if (p >= e)
                return -1;
            rf->word = *p++;
            rf->ptr  = p;
            rf->end  = e;
            return 1;
        }

        if (c->dl_cache_mem != NULL) {
            uint32_t  cslot = (pc >> 8) & 63U;
            uint32_t *cbuf  = c->dl_cache_mem + (cslot << 6);
            if (c->dl_line_epoch[cslot] == c->mem_epoch &&
                pc >= c->dl_line_base[cslot] && pc < c->dl_line_end[cslot]) {
                uint32_t end_pc = c->dl_line_end[cslot];
                if (stall != 0U && stall > pc && stall < end_pc)
                    end_pc = stall;
                const uint32_t *p = &cbuf[(pc - c->dl_line_base[cslot]) >> 2];
                const uint32_t *e = &cbuf[(end_pc - c->dl_line_base[cslot]) >> 2];
                rf->word = *p++;
                rf->ptr  = p;
                rf->end  = e;
                return 1;
            }

            uint32_t        avail    = 0U;
            uint32_t        fetch_pc = pc;
            const uint32_t *cmd_ptr  = NULL;

            if ((pc - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE)) {
                fetch_pc = pc & ~255U;
                if (fetch_pc < PSP_RAM_BASE)
                    fetch_pc = PSP_RAM_BASE;
                if (stall != 0U && stall > fetch_pc && stall <= pc)
                    fetch_pc = pc;
                avail   = PSP_RAM_END - fetch_pc;
                cmd_ptr = (const uint32_t *)(uintptr_t)(VITA_PSP_RAM_UNCACHED + (fetch_pc - PSP_RAM_BASE));
            } else {
                cmd_ptr = (const uint32_t *)gePspDataPtr(c, fetch_pc, 256U, &avail);
            }

            if (!cmd_ptr || avail < (pc - fetch_pc) + 4U)
                return -1;

            uint32_t chunk = (avail < 256U) ? (avail & ~3U) : 256U;
            if (stall != 0U && stall > fetch_pc && (stall - fetch_pc) < chunk)
                chunk = stall - fetch_pc;

            if (chunk < (pc - fetch_pc) + 4U) {
                rf->word = cmd_ptr[(pc - fetch_pc) >> 2];
                rf->ptr  = NULL;
                rf->end  = NULL;
            } else {
                sceClibMemcpy(cbuf, cmd_ptr, chunk);
                c->dl_line_base[cslot]  = fetch_pc;
                c->dl_line_end[cslot]   = fetch_pc + chunk;
                c->dl_line_epoch[cslot] = c->mem_epoch;
                const uint32_t *p = &cbuf[(pc - fetch_pc) >> 2];
                const uint32_t *e = &cbuf[chunk >> 2];
                rf->word = *p++;
                rf->ptr  = p;
                rf->end  = e;
            }
            return 1;
        }

        uint32_t avail = 0U;
        const uint32_t *cmd_ptr = (const uint32_t *)gePspDataPtr(c, pc, 4U, &avail);
        if (!cmd_ptr || avail < 4U)
            return -1;
        rf->word = *cmd_ptr;
        rf->ptr  = NULL;
        rf->end  = NULL;
        return 1;
    }
}

/*
 * May the game go on while Core 3 still works on draws it already sent? Their vertices are
 * decoded by then; this is about textures, which must not be in the middle of a change.
 *
 * A few new ones per frame are fine: racing games load scenery all the time. A video uploads
 * its picture every frame and a font cache is rewritten in place, both keep the game waiting.
 */
static int ge_can_run_behind(const GxmGeCtx *c, const GxmGeListSlot *slot)
{
    const uint32_t max_uploads   = 4U;
    const uint32_t settle_frames = 60U;

    uint32_t changed = c->dyn_ram_tex_frame;
    int      settled = (changed == 0U || c->frame_no + 1U - changed > settle_frames);

    return c->sub_active &&
           c->frame_lists <= 1U &&
           c->prev_frame_lists <= 2U &&
           c->frame_tex_uploads <= max_uploads && settled &&
           slot->ctx_addr == 0U &&
           c->list_queue_len <= 1U;
}

/*
 * Let the game's signal handler run while the list is suspended. Crisis Core does this 8 times
 * per frame: waiting for Core 3 every time took a quarter of the frame.
 */
static void ge_signal_suspend(GxmGeCtx *c, GxmGeListSlot *slot, uint32_t sig_arg, uint32_t sig_pc)
{
    int behind = ge_can_run_behind(c, slot);

    if (behind) {
        /* What the handler may change: vertices, display lists and the palette */
        geVramShadowCommitOverlays(c);
        geVjobWaitWorkers(c);
        if (c->ge.clut_raw_pending && !ge_is_psp_vram(c->ge.clut_cbp))
            geClutMaterialize(c, &c->ge);
    } else {
        geInvalidateCachedPspRam(c);
    }

    raise_ge_callback(c, slot, GXM_GE_SIG_SIGNAL, sig_arg, sig_pc, behind ? GE_SUSPEND_KEEP_SCENE : GE_SUSPEND);

    /* The other cores drop their cached PSP RAM with the first work of the new epoch */
    if (behind)
        kuCleanInvalidateLocalL1Dcache();
    else
        geInvalidateCachedPspRam(c);
    if (++c->mem_epoch == 0U)
        c->mem_epoch = 1U;
    ge_invalidate_call_ptrs(&c->ge);
    c->vram_page_valid &= ~c->vram_dynamic_pages;
    c->spad_valid       = 0;
}

static __attribute__((noinline)) uint32_t ge_exec_signal(
    GxmGeCtx *c, GxmGeListSlot *slot, uint32_t arg, int trace_only, uint32_t pc)
{
    GxmGeShared *s  = c->shm;
    GeState     *ge = &c->ge;

    if (c->batch_active) {
        c->last_flush_op = GE_CMD_SIGNAL;
        geParserFlushBatch(c);
    }
    if (trace_only || ((arg >> 16) & 0xFFU) != GE_SIG_HANDLER_SUSPEND) {
        geInvalidateCachedPspRam(c);
        if (++c->mem_epoch == 0U)
            c->mem_epoch = 1U;
        ge_invalidate_call_ptrs(ge);
    }

    /* Look ahead at the END command that belongs to it */
    uint32_t        sig_op  = (arg >> 16) & 0xFFU;
    uint32_t        sig_arg = arg & 0xFFFFU;
    uint32_t        eavail  = 0U;
    const uint32_t *end_p   = (const uint32_t *)gePspDataPtr(c, pc, 4U, &eavail);
    uint32_t        end_w   = (end_p && eavail >= 4U) ? *end_p : 0U;
    uint32_t        end_arg = end_w & 0x00FFFFFFU;
    uint32_t        sig_pc  = pc - 4U;

    if (end_p && eavail >= 4U && ((end_w >> 24) == GE_CMD_END))
        pc += 4U;

    uint32_t target28 = ((sig_arg << 16) | (end_arg & 0xFFFFU)) & GE_ADDR_MASK_WORD;

    switch (sig_op) {
    case GE_SIG_HANDLER_SUSPEND:
        if (!trace_only)
            ge_signal_suspend(c, slot, sig_arg, sig_pc);
        break;

    case GE_SIG_HANDLER_CONTINUE:
    case GE_SIG_HANDLER_PAUSE:
        if (!trace_only)
            raise_ge_callback(c, slot, GXM_GE_SIG_SIGNAL, sig_arg, sig_pc, 0);
        break;

    case GE_SIG_SYNC:
        if (!trace_only) {
            geVfbEndScene(c);
            sceGxmFinish(c->gxm);
        }
        break;

    case GE_SIG_JUMP:
        pc = target28;
        break;

    case GE_SIG_RJUMP:
        pc = (sig_pc + target28) & GE_ADDR_MASK_WORD;
        break;

    case GE_SIG_OJUMP:
        pc = (ge->offset_addr + target28) & GE_ADDR_MASK_WORD;
        break;

    case GE_SIG_CALL:
    case GE_SIG_RCALL:
    case GE_SIG_OCALL:
        if (ge->call_depth < GE_MAX_CALL_DEPTH) {
            uint32_t     d = ge->call_depth;
            GeCallFrame *f = &ge->call_frames[d];
            f->ret_pc             = pc;
            f->offset_addr        = ge->offset_addr;
            f->ptr                = NULL;
            f->end                = NULL;
            ge->call_saved_base[d] = ge->base;
            ge->call_depth        = d + 1U;
        }
        if      (sig_op == GE_SIG_CALL)  pc = target28;
        else if (sig_op == GE_SIG_RCALL) pc = (sig_pc + target28) & GE_ADDR_MASK_WORD;
        else                             pc = (ge->offset_addr + target28) & GE_ADDR_MASK_WORD;
        break;

    case GE_SIG_RET:
        if (ge->call_depth > 0U) {
            uint32_t d      = ge->call_depth - 1U;
            ge->call_depth  = d;
            pc              = ge->call_frames[d].ret_pc;
            ge->offset_addr = ge->call_frames[d].offset_addr;
            ge->base        = ge->call_saved_base[d];
        }
        break;

    case GE_SIG_RTBP0: case GE_SIG_RTBP1: case GE_SIG_RTBP2: case GE_SIG_RTBP3:
    case GE_SIG_RTBP4: case GE_SIG_RTBP5: case GE_SIG_RTBP6: case GE_SIG_RTBP7:
    case GE_SIG_OTBP0: case GE_SIG_OTBP1: case GE_SIG_OTBP2: case GE_SIG_OTBP3:
    case GE_SIG_OTBP4: case GE_SIG_OTBP5: case GE_SIG_OTBP6: case GE_SIG_OTBP7: {
        uint32_t lvl  = sig_op & 7U;
        uint32_t base = (sig_op >= GE_SIG_OTBP0) ? ge->offset_addr : sig_pc;
        uint32_t addr = (base + target28) & GE_ADDR_MASK;
        ge->regs[GE_CMD_TBP0 + lvl] = addr & 0x00FFFFFFU;
        ge->regs[GE_CMD_TBW0 + lvl] = (ge->regs[GE_CMD_TBW0 + lvl] & 0xFFFFU)
                                    | ((addr >> 8) & 0x00FF0000U);
        if (s) s->stat_patches++;
        break;
    }

    case GE_SIG_RCBP:
    case GE_SIG_OCBP: {
        uint32_t base = (sig_op == GE_SIG_OCBP) ? ge->offset_addr : sig_pc;
        uint32_t addr = (base + target28) & GE_ADDR_MASK;
        ge->regs[GE_CMD_CBP]  = addr & 0x00FFFFFFU;
        ge->regs[GE_CMD_CBPH] = (addr >> 8) & 0x00FF0000U;
        if (s) s->stat_patches++;
        break;
    }

    case GE_SIG_BREAK1:
    case GE_SIG_BREAK2:
    default:
        break;
    }

    return pc;
}

static __attribute__((noinline)) uint32_t ge_exec_finish(
    GxmGeCtx *c, GxmGeListSlot *slot, uint32_t arg, int trace_only, uint32_t pc)
{
    if (c->batch_active) {
        c->last_flush_op = GE_CMD_FINISH;
        geParserFlushBatch(c);
    }
    uint32_t fin_arg = arg & 0xFFFFU;
    uint32_t eavail  = 0U;
    const uint32_t *end_p = (const uint32_t *)gePspDataPtr(c, pc, 4U, &eavail);
    if (end_p && eavail >= 4U && ((*end_p >> 24) == GE_CMD_END))
        pc += 4U;

    if (!trace_only) {
        c->pending_fin_valid = 1;
        c->pending_fin_cbid  = slot->cbid;
        c->pending_fin_arg   = fin_arg;
    }
    return pc;
}

static __attribute__((noinline)) void ge_exec_slot_prologue(
    GxmGeCtx *c, GxmGeListSlot *slot, uint32_t slot_idx, int trace_only)
{
    GeState *ge = &c->ge;
    c->slot_started[slot_idx] = 1;
    c->prim_fast_ok           = 0U;
    ge->call_depth            = 0;
    if (!trace_only && slot->ctx_addr != 0U) {
        if (ge_is_psp_ram(slot->ctx_addr)) {
            geParserSaveContext(c, slot->ctx_addr);
        } else {
            if (ge->bone_in_vjob_mask != 0U)
                ge_materialize_bones(c);
            c->saved_ctx       = *ge;
            c->saved_ctx_valid = 1;
            c->saved_ctx_slot  = slot_idx;
        }
    }

    /*
     * OFFSETADDR never carries over from the previous list. System dialogs rely on
     * that: with the game's offset still applied, all their vertices land outside RAM.
     */
    ge->offset_addr = 0U;
}

static __attribute__((noinline)) void ge_exec_slot_epilogue(
    GxmGeCtx *c, GxmGeListSlot *slot, uint32_t slot_idx, int trace_only,
    uint32_t start_pc, uint32_t pc, uint32_t exit_why, uint32_t cmds_run, uint32_t start_draws)
{
    GxmGeShared *s  = c->shm;
    GeState     *ge = &c->ge;

    geDebugList(start_pc, pc, slot->stall_addr, exit_why, cmds_run, c->frame_draws - start_draws);
    geDebugLagList(c);
    if (!trace_only && c->batch_active)
        geParserFlushBatch(c);
    /* Commit any pending lazy TFLUSH / CLOAD before mem_epoch advances or Allegrex reuses RAM */
    if (!trace_only && ge->tex_flush_pending != 0U)
        ge_commit_pending_tflush(c);
    if (!trace_only && ge->clut_pend_load != 0U)
        ge_commit_pending_clut(c);
    /*
     * Ensure vertex workers finish reading PSP RAM before exposing draw_done_seq to Allegrex.
     * When Core 3 is active on frames of one or two lists (e.g. Tekken 6, GTA) with no texture
     * uploads / dynamic RAM textures / context save-restore, wait ONLY for vertex workers so
     * Core 3 overlaps its tail draws with Allegrex during f2fb (drained at DISPLAY_SET_FB).
     * On multi-list frames (e.g. Project DIVA L == 43), drain Core 3 at every FINISH so
     * Allegrex cannot overwrite a shared glyph/UI texture buffer before Core 3 decodes it!
     */
    if (!trace_only && ge_can_run_behind(c, slot))
        geVjobWaitWorkers(c);
    else
        geVjobDrain(c);
    /* Merge overlays aliasing PSP RAM before Allegrex is told it may reuse that RAM */
    geVramShadowCommitOverlays(c);
    if (++c->mem_epoch == 0U)
        c->mem_epoch = 1U;

    uint32_t n_prims = c->frame_draws - start_draws;
    if (!trace_only && n_prims <= 2U) {
        geTelemRecordAnom(c, "LOW_LIST pc=0x%08X..0x%08X why=%u cmds=%u prims=%u",
                          (unsigned)start_pc, (unsigned)pc, (unsigned)exit_why,
                          (unsigned)cmds_run, (unsigned)n_prims);
    }

    if (!trace_only && c->in_scene && c->in_scene_owner != 3 && c->core0_wants_scene) {
        geVfbEndScene(c);
        sceKernelDelayThread(0);
    }

    if (!trace_only && slot->ctx_addr != 0U) {
        if (ge_is_psp_ram(slot->ctx_addr)) {
            geParserRestoreContext(c, slot->ctx_addr);
        } else if (c->saved_ctx_valid && c->saved_ctx_slot == slot_idx) {
            *ge = c->saved_ctx;
            ge->world_view_dirty  = 1;
            ge->mvp_dirty         = 1;
            ge->light_cache_dirty = 1;
            ge->light_full_dirty  = 1;
            ge->mat_cache_dirty   = 1;
            ge->env_cache_dirty   = 1;
            ge->vuni_mtx_gen++;
            ge->vuni_reg_gen++;
            ge->bone_dirty_mask   = 0xFFU;
            ge->bone_in_vjob_mask = 0U;
            ge->clut_val_epoch    = 0xFFFFFFFFU;
            ge->clut_pend_load    = 0U;
            ge->tex_flush_pending = 0U;
            ge_update_vjob_cache(ge);
            c->saved_ctx_valid    = 0;
            geSubmitDrain(c);
            c->last_tex_valid     = 0;
            c->last_tex_entry     = NULL;
        }
    }

    c->slot_started[slot_idx] = 0;
    slot->list_addr = pc;
    slot->state     = GXM_GE_LIST_DONE;
    slot->done_seq  = slot->submit_seq;
    slot->in_use    = 0;
    __sync_synchronize();

    c->frame_lists++;
    c->frame_cmds += cmds_run;

    if (s && !trace_only) {
        if ((int32_t)(slot->submit_seq - c->max_finished_seq) > 0)
            c->max_finished_seq = slot->submit_seq;
        if (c->list_queue_len <= 1U)
            s->draw_done_seq = c->max_finished_seq;
        __sync_synchronize();
        c->frame_last_fin_us = sceKernelGetProcessTimeWide();

        /*
         * Deliver FINISH callback AFTER slot->state == DONE and draw_done_seq are
         * published so a single Allegrex IRQ runs both the finish callback AND wakes
         * sceGeDrawSync/sceGeListSync with zero 1ms lost-wakeup window!
         */
        int irq_sent = 0;
        if (c->pending_fin_valid) {
            int32_t  fcbid = c->pending_fin_cbid;
            uint32_t farg  = c->pending_fin_arg;
            c->pending_fin_valid = 0;
            irq_sent = raise_ge_callback_cbid(c, NULL, fcbid, GXM_GE_SIG_FINISH, farg, pc, 0);
        }
        if (!irq_sent && s->psp_waiting_sync != 0U && s->irq_pending == 0U) {
            s->irq_pending = 1U;
            __sync_synchronize();
            sceCompatInterrupt(GXM_GE_VIRTUAL_INTR);
        }
    } else {
        c->pending_fin_valid = 0;
    }
}

/* F2-only CALL target histogram/reuse tracker (zero cost when record_hist == 0!) */
static __attribute__((noinline)) void telem_record_call(GxmGeCtx *c, uint32_t target_pc, int chained)
{
    GeTelemCtx *t = c->telem;
    if (!t || !t->capturing_f2)
        return;
    t->f2_call_total++;
    if (chained)
        t->f2_call_chained++;
    uint32_t key  = target_pc | 1U;
    uint32_t slot = ((target_pc >> 2) * 2654435761U) >> 23; /* 512 slots */
    for (uint32_t p = 0; p < 8U; ++p) {
        uint32_t idx = (slot + p) & 511U;
        uint32_t cur = t->f2_call_ht[idx];
        if (cur == key) {
            t->f2_call_repeat++;
            return;
        }
        if (cur == 0U) {
            t->f2_call_ht[idx] = key;
            t->f2_call_unique++;
            return;
        }
    }
    t->f2_call_unique++;
}

/* Out-of-line NEON-accelerated WORLD/VIEW/PROJ burst uploads */
static __attribute__((noinline)) const uint32_t *ge_burst_world_at0(
    GxmGeCtx *c, const uint32_t *cur_ptr, const uint32_t *lim)
{
    GeState  *ge = &c->ge;
    uint32_t *wu = (uint32_t *)ge->world;

    if (__builtin_expect((cur_ptr + 12U) <= lim, 1)) {
        uint32x4_t tag  = vdupq_n_u32((uint32_t)GE_CMD_WORLD << 24);
        uint32x4_t v0   = vld1q_u32(cur_ptr + 0U);
        uint32x4_t v1   = vld1q_u32(cur_ptr + 4U);
        uint32x4_t v2   = vld1q_u32(cur_ptr + 8U);
        uint32x4_t diff = vorrq_u32(vorrq_u32(veorq_u32(v0, tag), veorq_u32(v1, tag)),
                                    veorq_u32(v2, tag));
        uint32x2_t d2   = vorr_u32(vget_low_u32(diff), vget_high_u32(diff));
        if (((vget_lane_u32(d2, 0) | vget_lane_u32(d2, 1)) >> 24) == 0U) {
            uint32x4_t s0  = vshlq_n_u32(v0, 8);
            uint32x4_t s1  = vshlq_n_u32(v1, 8);
            uint32x4_t s2  = vshlq_n_u32(v2, 8);
            uint32x4_t neq = vorrq_u32(vorrq_u32(veorq_u32(s0, vld1q_u32(wu + 0U)),
                                                 veorq_u32(s1, vld1q_u32(wu + 4U))),
                                       veorq_u32(s2, vld1q_u32(wu + 8U)));
            uint32x2_t n2  = vorr_u32(vget_low_u32(neq), vget_high_u32(neq));
            if ((vget_lane_u32(n2, 0) | vget_lane_u32(n2, 1)) != 0U) {
                if (c->batch_active && !c->batch_through) {
                    c->last_flush_op = GE_CMD_WORLD;
                    geParserFlushBatch(c);
                }
                vst1q_u32(wu + 0U, s0);
                vst1q_u32(wu + 4U, s1);
                vst1q_u32(wu + 8U, s2);
                ge->world_view_dirty = 1;
                ge->mvp_dirty        = 1;
                ge->vuni_mtx_gen++;
            }
            ge->world_idx = 0U;
            return cur_ptr + 12U;
        }
    }
    return cur_ptr;
}

static __attribute__((noinline)) const uint32_t *ge_burst_view_at0(
    GxmGeCtx *c, const uint32_t *cur_ptr, const uint32_t *lim)
{
    GeState  *ge = &c->ge;
    uint32_t *vu = (uint32_t *)ge->view;

    if (__builtin_expect((cur_ptr + 12U) <= lim, 1)) {
        uint32x4_t tag  = vdupq_n_u32((uint32_t)GE_CMD_VIEW << 24);
        uint32x4_t v0   = vld1q_u32(cur_ptr + 0U);
        uint32x4_t v1   = vld1q_u32(cur_ptr + 4U);
        uint32x4_t v2   = vld1q_u32(cur_ptr + 8U);
        uint32x4_t diff = vorrq_u32(vorrq_u32(veorq_u32(v0, tag), veorq_u32(v1, tag)),
                                    veorq_u32(v2, tag));
        uint32x2_t d2   = vorr_u32(vget_low_u32(diff), vget_high_u32(diff));
        if (((vget_lane_u32(d2, 0) | vget_lane_u32(d2, 1)) >> 24) == 0U) {
            uint32x4_t s0  = vshlq_n_u32(v0, 8);
            uint32x4_t s1  = vshlq_n_u32(v1, 8);
            uint32x4_t s2  = vshlq_n_u32(v2, 8);
            uint32x4_t neq = vorrq_u32(vorrq_u32(veorq_u32(s0, vld1q_u32(vu + 0U)),
                                                 veorq_u32(s1, vld1q_u32(vu + 4U))),
                                       veorq_u32(s2, vld1q_u32(vu + 8U)));
            uint32x2_t n2  = vorr_u32(vget_low_u32(neq), vget_high_u32(neq));
            if ((vget_lane_u32(n2, 0) | vget_lane_u32(n2, 1)) != 0U) {
                if (c->batch_active && !c->batch_through) {
                    c->last_flush_op = GE_CMD_VIEW;
                    geParserFlushBatch(c);
                }
                vst1q_u32(vu + 0U, s0);
                vst1q_u32(vu + 4U, s1);
                vst1q_u32(vu + 8U, s2);
                ge->world_view_dirty  = 1;
                ge->mvp_dirty         = 1;
                ge->light_cache_dirty = 1;
                ge->light_full_dirty  = 1;
                ge->env_cache_dirty   = 1;
                ge->vuni_mtx_gen++;
            }
            ge->view_idx = 0U;
            return cur_ptr + 12U;
        }
    }
    return cur_ptr;
}

static __attribute__((noinline)) const uint32_t *ge_burst_world(
    GxmGeCtx *c, uint32_t first_word, const uint32_t *cur_ptr, const uint32_t *lim)
{
    GeState  *ge      = &c->ge;
    uint32_t  mi      = ge->world_idx;
    uint32_t *wu      = (uint32_t *)ge->world;
    int       changed = 0;

    if (mi >= 12U)
        return cur_ptr;

    uint32_t nbits = first_word << 8;
    if (wu[mi] != nbits) {
        if (c->batch_active && !c->batch_through) {
            c->last_flush_op = GE_CMD_WORLD;
            geParserFlushBatch(c);
        }
        wu[mi]  = nbits;
        changed = 1;
    }
    if (++mi >= 12U)
        mi = 0U;

    while (cur_ptr < lim) {
        uint32_t ww = *cur_ptr;
        if ((ww >> 24) != GE_CMD_WORLD)
            break;
        cur_ptr++;
        uint32_t nb = ww << 8;
        if (wu[mi] != nb) {
            if (!changed && c->batch_active && !c->batch_through) {
                c->last_flush_op = GE_CMD_WORLD;
                geParserFlushBatch(c);
            }
            wu[mi]  = nb;
            changed = 1;
        }
        if (++mi >= 12U)
            mi = 0U;
    }

    if (changed) {
        ge->world_view_dirty = 1;
        ge->mvp_dirty        = 1;
        ge->vuni_mtx_gen++;
    }
    ge->world_idx = mi;
    return cur_ptr;
}

static __attribute__((noinline)) const uint32_t *ge_burst_view(
    GxmGeCtx *c, uint32_t first_word, const uint32_t *cur_ptr, const uint32_t *lim)
{
    GeState  *ge      = &c->ge;
    uint32_t  mi      = ge->view_idx;
    uint32_t *vu      = (uint32_t *)ge->view;
    int       changed = 0;

    if (mi >= 12U)
        return cur_ptr;

    uint32_t nbits = first_word << 8;
    if (vu[mi] != nbits) {
        if (c->batch_active && !c->batch_through) {
            c->last_flush_op = GE_CMD_VIEW;
            geParserFlushBatch(c);
        }
        vu[mi]  = nbits;
        changed = 1;
    }
    if (++mi >= 12U)
        mi = 0U;

    while (cur_ptr < lim) {
        uint32_t vw = *cur_ptr;
        if ((vw >> 24) != GE_CMD_VIEW)
            break;
        cur_ptr++;
        uint32_t nb = vw << 8;
        if (vu[mi] != nb) {
            if (!changed && c->batch_active && !c->batch_through) {
                c->last_flush_op = GE_CMD_VIEW;
                geParserFlushBatch(c);
            }
            vu[mi]  = nb;
            changed = 1;
        }
        if (++mi >= 12U)
            mi = 0U;
    }

    if (changed) {
        ge->world_view_dirty  = 1;
        ge->mvp_dirty         = 1;
        ge->light_cache_dirty = 1;
        ge->light_full_dirty  = 1;
        ge->env_cache_dirty   = 1;
        ge->vuni_mtx_gen++;
    }
    ge->view_idx = mi;
    return cur_ptr;
}

static __attribute__((noinline)) const uint32_t *ge_burst_proj(
    GxmGeCtx *c, uint32_t first_word, const uint32_t *cur_ptr, const uint32_t *lim)
{
    GeState  *ge      = &c->ge;
    uint32_t  pi      = ge->proj_idx & 15U;
    uint32_t *pu      = (uint32_t *)ge->proj;
    int       changed = 0;
    uint32_t  nbits   = first_word << 8;

    if (pu[pi] != nbits) {
        if (c->batch_active && !c->batch_through) {
            c->last_flush_op = GE_CMD_PROJ;
            geParserFlushBatch(c);
        }
        pu[pi]  = nbits;
        changed = 1;
    }
    pi = (pi + 1U) & 15U;

    while (cur_ptr < lim) {
        uint32_t pw = *cur_ptr;
        if ((pw >> 24) != GE_CMD_PROJ)
            break;
        cur_ptr++;
        uint32_t nb = pw << 8;
        if (pu[pi] != nb) {
            if (!changed && c->batch_active && !c->batch_through) {
                c->last_flush_op = GE_CMD_PROJ;
                geParserFlushBatch(c);
            }
            pu[pi]  = nb;
            changed = 1;
        }
        pi = (pi + 1U) & 15U;
    }

    if (changed) {
        ge->mvp_dirty = 1;
        ge->vuni_mtx_gen++;
    }
    ge->proj_idx = pi;
    return cur_ptr;
}

/* Maps 12-aligned bone_idx (0, 12, ..., 84) -> bone matrix 0..7; all others -> 0xFF */
static const uint8_t s_bone_aligned_lut[96] = {
    0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    1, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    2, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    3, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    4, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    5, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    6, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    7, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255
};

/* Cold bone-slab wrap helper (keeps ge_burst_bone stack-free and register-resident!) */
static __attribute__((noinline)) void ge_bone_wrap_slow(
    GxmGeCtx *c, uint32_t head, uint32_t dmask, uint32_t vmask)
{
    GeState *ge = &c->ge;
    c->vjob_bone_head     = head;
    ge->bone_dirty_mask   = dmask;
    ge->bone_in_vjob_mask = vmask;
    ge_materialize_bones(c);
    geVjobDrain(c);
    c->vjob_bone_head     = 0U;
    ge->bone_dirty_mask   = 0xFFU;
    ge->bone_in_vjob_mask = 0U;
    c->prim_fast_ok       = 0U;
}

/*
 * Out-of-line single-load NEON 12-word bone matrix burst: writes full 12-aligned
 * matrices directly into c->vjob_bones[head++] (zero double-load, zero loop spills,
 * cold wrap out-of-line in ge_bone_wrap_slow!).
 */
static __attribute__((noinline)) const uint32_t *ge_burst_bone(
    GxmGeCtx * restrict c, const uint32_t *cur_ptr, const uint32_t *lim)
{
    GeState *ge = &c->ge;
    uint32_t bi = ge->bone_idx;

    if (__builtin_expect(bi >= 96U, 0))
        return cur_ptr;

    uint32x4_t  tag     = vdupq_n_u32(0x2B000000U);
    float     (*vb)[12] = c->vjob_bones;
    uint32_t    b       = s_bone_aligned_lut[bi];

    if (__builtin_expect(vb != NULL && b < 8U, 1)) {
        uint32_t head  = c->vjob_bone_head;
        uint32_t dmask = ge->bone_dirty_mask;
        uint32_t vmask = ge->bone_in_vjob_mask;

        while ((cur_ptr + 12U) <= lim) {
            uint32x4_t v0   = vld1q_u32(cur_ptr + 0U);
            uint32x4_t v1   = vld1q_u32(cur_ptr + 4U);
            uint32x4_t v2   = vld1q_u32(cur_ptr + 8U);
            uint32x4_t diff = vorrq_u32(vorrq_u32(veorq_u32(v0, tag), veorq_u32(v1, tag)),
                                        veorq_u32(v2, tag));
            uint32x2_t d2   = vorr_u32(vget_low_u32(diff), vget_high_u32(diff));
            if (((vget_lane_u32(d2, 0) | vget_lane_u32(d2, 1)) >> 24) != 0U)
                break;
            if (__builtin_expect(head >= GE_VJOB_MAX_BONES, 0)) {
                ge_bone_wrap_slow(c, head, dmask, vmask);
                head  = 0U;
                dmask = 0xFFU;
                vmask = 0U;
            }
            if ((cur_ptr + 16U) < lim)
                __builtin_prefetch(cur_ptr + 16U, 0, 0);
            uint32_t *bd = (uint32_t *)vb[head];
            vst1q_u32(bd + 0U, vshlq_n_u32(v0, 8));
            vst1q_u32(bd + 4U, vshlq_n_u32(v1, 8));
            vst1q_u32(bd + 8U, vshlq_n_u32(v2, 8));
            ge->bone_pub_slot[b] = (uint16_t)head;
            uint32_t bit = 1U << b;
            dmask &= ~bit;
            vmask |= bit;
            head++;
            cur_ptr += 12U;
            if (++b == 8U)
                b = 0U;
        }
        c->vjob_bone_head     = head;
        ge->bone_dirty_mask   = dmask;
        ge->bone_in_vjob_mask = vmask;
        bi = b * 12U;
        if (__builtin_expect(cur_ptr >= lim || (*cur_ptr >> 24) != GE_CMD_BONE, 1)) {
            ge->bone_idx = bi;
            return cur_ptr;
        }
    }

    if (__builtin_expect(ge->bone_in_vjob_mask != 0U, 0))
        ge_materialize_bones(c);

    uint32_t *bu    = (uint32_t *)&ge->bone[0][0];
    uint32_t  dmask = 0U;

    while (bi <= 84U && (cur_ptr + 12U) <= lim) {
        uint32x4_t v0   = vld1q_u32(cur_ptr + 0U);
        uint32x4_t v1   = vld1q_u32(cur_ptr + 4U);
        uint32x4_t v2   = vld1q_u32(cur_ptr + 8U);
        uint32x4_t diff = vorrq_u32(vorrq_u32(veorq_u32(v0, tag), veorq_u32(v1, tag)),
                                    veorq_u32(v2, tag));
        uint32x2_t d2   = vorr_u32(vget_low_u32(diff), vget_high_u32(diff));
        if (((vget_lane_u32(d2, 0) | vget_lane_u32(d2, 1)) >> 24) != 0U)
            break;
        if ((cur_ptr + 16U) < lim)
            __builtin_prefetch(cur_ptr + 16U, 0, 0);
        vst1q_u32(bu + bi + 0U, vshlq_n_u32(v0, 8));
        vst1q_u32(bu + bi + 4U, vshlq_n_u32(v1, 8));
        vst1q_u32(bu + bi + 8U, vshlq_n_u32(v2, 8));
        dmask   |= s_bone_bit_lut[bi] | s_bone_bit_lut[bi + 11U];
        cur_ptr += 12U;
        bi      += 12U;
        if (bi >= 96U)
            bi = 0U;
    }

    while (cur_ptr < lim) {
        uint32_t bw = *cur_ptr;
        if ((bw >> 24) != GE_CMD_BONE)
            break;
        cur_ptr++;
        dmask |= s_bone_bit_lut[bi];
        bu[bi] = bw << 8;
        if (++bi >= 96U)
            bi = 0U;
    }

    ge->bone_dirty_mask |= dmask;
    ge->bone_idx         = bi;
    c->prim_fast_ok      = 0U;
    return cur_ptr;
}

typedef struct {
    const uint32_t *ptr;
    const uint32_t *end;
    uint32_t        pc_delta;
} GeSeekRes;

/* Out-of-line cold VRAM/uncached seek fallback (keeps ge_exec_slot_fast small & register-resident) */
static __attribute__((noinline)) void ge_exec_seek_slow(
    GxmGeCtx *c, uint32_t target_pc, uint32_t stall, GeSeekRes *out)
{
    if (target_pc != stall &&
        (target_pc - PSP_VRAM_BASE) < (PSP_VRAM_END - PSP_VRAM_BASE) &&
        c->vram_shadow != NULL) {
        uint32_t off = target_pc & PSP_VRAM_MASK;
        uint32_t p0  = off >> 16;
        uint32_t pm  = 1U << p0;
        uint32_t page_rem = 0U;

        const uint32_t *p = ge_dl_overlay_span(c, off, &page_rem);
        if (p != NULL || (c->vram_page_valid & pm) != 0U) {
            if (p == NULL) {
                c->vram_dynamic_pages |= pm & ~c->vram_xstart_pages;
                p = (const uint32_t *)(c->vram_shadow + off);
            }
            if (stall != 0U && stall > target_pc && (stall - target_pc) < page_rem)
                page_rem = stall - target_pc;
            out->ptr      = p;
            out->end      = p + (page_rem >> 2);
            out->pc_delta = target_pc - (uint32_t)(uintptr_t)p;
            __builtin_prefetch(p, 0, 0);
            if (page_rem >= 36U)
                __builtin_prefetch(p + 8U, 0, 0);
            return;
        }
    }
    out->ptr      = NULL;
    out->end      = NULL;
    out->pc_delta = target_pc;
}

/*
 * Zero-spill hot display-list execution core.
 * Instantiated twice via record_hist (0 = steady-state fast path, 1 = F2 telemetry).
 * Tracks pc lazily via pc_delta = cur_pc - (uintptr_t)cur_ptr so zero pc+=4 updates
 * occur in the hot loop and cur_ptr/cur_end stay register-resident across commands.
 */
static inline __attribute__((always_inline)) void ge_exec_loop_impl(
    GxmGeCtx * restrict c, GxmGeListSlot *slot, uint32_t slot_idx, int trace_only, int record_hist)
{
    GeState        * restrict ge           = &c->ge;
    uint32_t                  start_pc     = slot->list_addr & GE_ADDR_MASK_WORD;
    uint32_t                  start_draws  = c->frame_draws;
    uint32_t                  pc_delta     = start_pc;  /* cur_pc == (uint32_t)(uintptr_t)cur_ptr + pc_delta */
    uint32_t                  stall        = slot->stall_addr & GE_ADDR_MASK_WORD;
    const uint32_t            total_budget = 250000U;
    uint32_t                  rem          = total_budget;
    uint32_t                  exit_why     = 0U;
    uint32_t                  target_pc    = start_pc;
    const uint32_t           *cur_ptr      = NULL;
    const uint32_t           *cur_end      = NULL;
    const uint32_t            ram_base     = c->ram_cached_ok ? c->ram_cached_base : 0U;
    const uint32_t           *ram_end_ptr  = (const uint32_t *)(uintptr_t)(ram_base + (PSP_RAM_END - PSP_RAM_BASE));
    const uint32_t            ram_bias     = c->ram_vaddr_bias;
    const uint32_t            ram_pc_delta = (uint32_t)(0U - ram_bias);
    uint32_t                 *op_hist      = record_hist ? c->telem->op_counts : NULL;

    while (rem > 0U) {
        uint32_t word;
        if (__builtin_expect(cur_ptr < cur_end, 1)) {
            word = *cur_ptr++;
        } else {
            if (__builtin_expect(!c->running, 0))
                goto done_list;
            uint32_t cur_pc = (uint32_t)(uintptr_t)cur_ptr + pc_delta;
            GeExecRefill tmp = { cur_pc, stall, NULL, NULL, 0U };
            GE_DEBUG_MARK2(5U);
            int rf = ge_exec_refill_or_stall(c, slot, trace_only, &tmp);
            GE_DEBUG_MARK2(1U);
            if (__builtin_expect(rf <= 0, 0)) {
                if (rf == 0)
                    return;
                exit_why = 1U;
                goto done_list;
            }
            stall    = tmp.stall;
            cur_ptr  = tmp.ptr;
            cur_end  = tmp.end;
            pc_delta = (tmp.pc + 4U) - (uint32_t)(uintptr_t)tmp.ptr;
            word     = tmp.word;
        }

        rem--;

        uint32_t op  = word >> 24;
        uint32_t arg = word & 0x00FFFFFFU;

        if (record_hist)
            op_hist[op]++;

        switch (op) {
        case GE_CMD_NOP:
        case 0xFF: /* SCE_GE_CMD_DUMMY */
            break;

        case GE_CMD_BASE:
        do_base:
            ge->base = (arg & 0x000F0000U) << 8;
            if (__builtin_expect(cur_ptr < cur_end && rem > 0U, 1)) {
                uint32_t nw  = *cur_ptr;
                uint32_t nop = nw >> 24;
                if (nop == GE_CMD_CALL) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_CALL]++;
                    arg = nw & 0x00FFFFFFU;
                    goto do_call;
                }
                if (nop == GE_CMD_VADDR) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_VADDR]++;
                    ge->vaddr = (ge->base | (nw & 0x00FFFFFFU)) + ge->offset_addr;
                    goto after_vaddr;
                }
                if (nop == GE_CMD_IADDR) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_IADDR]++;
                    ge->iaddr = (ge->base | (nw & 0x00FFFFFFU)) + ge->offset_addr;
                    break;
                }
                if (nop == GE_CMD_JUMP) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_JUMP]++;
                    target_pc = ((ge->base | (nw & 0x00FFFFFFU)) + ge->offset_addr) & GE_ADDR_MASK_WORD;
                    goto seek_target;
                }
            }
            break;

        case GE_CMD_OFFSETADDR:
            ge->offset_addr = arg << 8;
            break;

        case GE_CMD_ORIGIN:
            ge->offset_addr = ((uint32_t)(uintptr_t)cur_ptr + pc_delta) - 4U;
            break;

        case GE_CMD_VADDR:
            ge->vaddr = (ge->base | arg) + ge->offset_addr;
        after_vaddr:
            if (__builtin_expect(cur_ptr < cur_end && rem > 0U, 1)) {
                uint32_t nw  = *cur_ptr;
                uint32_t nop = nw >> 24;
                if (nop == GE_CMD_PRIM) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_PRIM]++;
                    arg = nw & 0x00FFFFFFU;
                    goto do_prim;
                }
                if (nop == GE_CMD_VTYPE) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_VTYPE]++;
                    ge_set_vtype(c, nw & 0x00FFFFFFU);
                    goto after_vtype;
                }
            }
            break;

        case GE_CMD_IADDR:
            ge->iaddr = (ge->base | arg) + ge->offset_addr;
            break;

        case GE_CMD_JUMP:
            target_pc = ((ge->base | arg) + ge->offset_addr) & GE_ADDR_MASK_WORD;
            goto seek_target;

        case GE_CMD_BJUMP:
            if (!ge->bbox_result) {
                target_pc = ((ge->base | arg) + ge->offset_addr) & GE_ADDR_MASK_WORD;
                goto seek_target;
            }
            break;

        case GE_CMD_CALL:
        do_call: {
            uint32_t off_a     = ge->offset_addr;
            uint32_t new_depth = ge->call_depth;
            target_pc = ((ge->base | arg) + off_a) & GE_ADDR_MASK_WORD;
            if (__builtin_expect(new_depth < GE_MAX_CALL_DEPTH, 1)) {
                GeCallFrame *f = &ge->call_frames[new_depth];
                f->ret_pc      = (uint32_t)(uintptr_t)cur_ptr + pc_delta;
                f->offset_addr = off_a;
                f->ptr         = cur_ptr;
                f->end         = cur_end;
                new_depth++;
                ge->call_depth = new_depth;
            }
            /*
             * Lean 2-PLD chained CALL lookahead (never overflows Cortex-A9's 4-entry LFB!):
             *   - When chained: prefetch C1 (+0B) and C2 (+0B) -> 2 LFBs used, 2 free for demand loads!
             *   - When unchained: prefetch C1 (+0B and +32B) -> 2 LFBs used.
             */
            if (__builtin_expect(ram_base != 0U && (cur_ptr + 2U) <= cur_end, 1)) {
                uint32_t w0  = cur_ptr[0];
                uint32_t op0 = w0 >> 24;
                uint32_t npc = 0U;
                uint32_t adv = 0U;
                uint32_t nb  = ge->base;
                if (op0 == GE_CMD_BASE) {
                    uint32_t w1 = cur_ptr[1];
                    if ((w1 >> 24) == GE_CMD_CALL) {
                        nb  = (w0 & 0x000F0000U) << 8;
                        npc = ((nb | (w1 & 0x00FFFFFFU)) + off_a) & GE_ADDR_MASK_WORD;
                        adv = 2U;
                    }
                } else if (op0 == GE_CMD_CALL) {
                    npc = ((nb | (w0 & 0x00FFFFFFU)) + off_a) & GE_ADDR_MASK_WORD;
                    adv = 1U;
                }
                if (adv != 0U && (npc - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE)) {
                    const uint32_t *np = (const uint32_t *)(uintptr_t)(npc + ram_bias);
                    __builtin_prefetch(np, 0, 0);
                    uint32_t npc2 = 0U;
                    if ((cur_ptr + adv + 2U) <= cur_end) {
                        uint32_t w2  = cur_ptr[adv];
                        uint32_t op2 = w2 >> 24;
                        if (op2 == GE_CMD_BASE) {
                            uint32_t w3 = cur_ptr[adv + 1U];
                            if ((w3 >> 24) == GE_CMD_CALL)
                                npc2 = ((((w2 & 0x000F0000U) << 8) | (w3 & 0x00FFFFFFU)) + off_a) & GE_ADDR_MASK_WORD;
                        } else if (op2 == GE_CMD_CALL) {
                            npc2 = ((nb | (w2 & 0x00FFFFFFU)) + off_a) & GE_ADDR_MASK_WORD;
                        }
                    }
                    if ((npc2 - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE))
                        __builtin_prefetch((const void *)(uintptr_t)(npc2 + ram_bias), 0, 0);
                    else if ((PSP_RAM_END - npc) >= 36U)
                        __builtin_prefetch(np + 8U, 0, 0);
                }
                if (record_hist)
                    telem_record_call(c, target_pc, adv != 0U);
            } else if (record_hist) {
                telem_record_call(c, target_pc, 0);
            }

            if (__builtin_expect(stall == 0U && ram_base != 0U &&
                                 (target_pc - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE), 1)) {
                cur_ptr  = (const uint32_t *)(uintptr_t)(target_pc + ram_bias);
                cur_end  = ram_end_ptr;
                pc_delta = ram_pc_delta;
                continue;
            }
            goto seek_target;
        }

        case GE_CMD_RET:
        do_ret:
            if (__builtin_expect(ge->call_depth > 0U, 1)) {
                uint32_t           d      = ge->call_depth - 1U;
                const GeCallFrame *f      = &ge->call_frames[d];
                uint32_t           ret_pc = f->ret_pc;
                const uint32_t    *rp     = f->ptr;
                const uint32_t    *re     = f->end;
                ge->call_depth  = d;
                ge->offset_addr = f->offset_addr;
                if (__builtin_expect(rp != NULL, 1)) {
                    cur_ptr  = rp;
                    cur_end  = re;
                    pc_delta = ret_pc - (uint32_t)(uintptr_t)rp;
                    if (__builtin_expect((cur_ptr + 8U) < cur_end, 1))
                        __builtin_prefetch(cur_ptr + 8U, 0, 0);
                    if (__builtin_expect(cur_ptr < cur_end && rem > 0U, 1)) {
                        uint32_t nw  = *cur_ptr;
                        uint32_t nop = nw >> 24;
                        if (nop == GE_CMD_BASE) {
                            cur_ptr++; rem--;
                            if (record_hist) op_hist[GE_CMD_BASE]++;
                            arg = nw & 0x00FFFFFFU;
                            goto do_base;
                        }
                        if (nop == GE_CMD_CALL) {
                            cur_ptr++; rem--;
                            if (record_hist) op_hist[GE_CMD_CALL]++;
                            arg = nw & 0x00FFFFFFU;
                            goto do_call;
                        }
                    }
                } else {
                    cur_ptr  = cur_end = NULL;
                    pc_delta = ret_pc;
                }
            }
            break;

        case GE_CMD_BBOX:
            if (__builtin_expect(c->profile_this_frame, 0)) {
                uint64_t tb0 = sceKernelGetProcessTimeWide();
                handle_bbox(c, arg & 0xFFFFU);
                c->prof_bbox_us += (sceKernelGetProcessTimeWide() - tb0);
            } else {
                handle_bbox(c, arg & 0xFFFFU);
            }
            break;

        case GE_CMD_PRIM:
        do_prim:
#if GE_DEBUG_DRAWS
            if (trace_only && ((c->frame_draws >= g_ge_debug_cut_from && c->frame_draws < g_ge_debug_cut_to) ||
                               GE_DEBUG_SKIP(ge->regs)))
            {
                /* Past the cache: the console's GE is about to read it */
                uint32_t  pc = (uint32_t)(uintptr_t)cur_ptr + pc_delta - 4U;
                uint32_t *w  = (uint32_t *)ge_psp_ram_ptr(pc);
                if (w != NULL)
                    *(volatile uint32_t *)w = (uint32_t)GE_CMD_PRIM << 24;
            }
#endif
            /* Texture is the target itself: this draw may read what the last one wrote */
            if (__builtin_expect(c->batch_self_read && c->batch_active, 0)) {
                c->last_flush_op = GE_CMD_PRIM;
                geParserFlushBatch(c);
            }
            GE_DEBUG_MARK2(2U);
            if (record_hist)
                handle_prim_prof(c, arg, trace_only);
            else if (!trace_only)
                handle_prim_fast_native(c, arg);
            else
                handle_prim_fast(c, arg, 1);
            GE_DEBUG_MARK2(1U);
            if (__builtin_expect(cur_ptr < cur_end && rem > 0U, 1)) {
                uint32_t nw  = *cur_ptr;
                uint32_t nop = nw >> 24;
                if (nop == GE_CMD_PRIM) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_PRIM]++;
                    arg = nw & 0x00FFFFFFU;
                    goto do_prim;
                }
                if (nop == GE_CMD_RET) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_RET]++;
                    goto do_ret;
                }
                if (nop == GE_CMD_VADDR) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_VADDR]++;
                    ge->vaddr = (ge->base | (nw & 0x00FFFFFFU)) + ge->offset_addr;
                    goto after_vaddr;
                }
                if (nop == GE_CMD_BASE) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_BASE]++;
                    arg = nw & 0x00FFFFFFU;
                    goto do_base;
                }
            }
            break;

        case GE_CMD_BEZIER:
            if (c->batch_active) { c->last_flush_op = op; geParserFlushBatch(c); }
            handle_bezier_or_spline(c, arg, 0, trace_only);
            break;

        case GE_CMD_SPLINE:
            if (c->batch_active) { c->last_flush_op = op; geParserFlushBatch(c); }
            handle_bezier_or_spline(c, arg, 1, trace_only);
            break;

        case GE_CMD_VTYPE:
            ge_set_vtype(c, arg);
        after_vtype:
            if (__builtin_expect(cur_ptr < cur_end && rem > 0U, 1)) {
                uint32_t nw = *cur_ptr;
                if ((nw >> 24) == GE_CMD_PRIM) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_PRIM]++;
                    arg = nw & 0x00FFFFFFU;
                    goto do_prim;
                }
            }
            break;

        case GE_CMD_USCALE:
            ge->regs[GE_CMD_USCALE] = arg;
            ge->uscale = ge_f24(word);
            ge_update_uv_id(ge);
            c->prim_fast_ok = 0U;
            break;

        case GE_CMD_VSCALE:
            ge->regs[GE_CMD_VSCALE] = arg;
            ge->vscale = ge_f24(word);
            ge_update_uv_id(ge);
            c->prim_fast_ok = 0U;
            break;

        case GE_CMD_UOFFSET:
            ge->regs[GE_CMD_UOFFSET] = arg;
            ge->uoffset = ge_f24(word);
            ge_update_uv_id(ge);
            c->prim_fast_ok = 0U;
            break;

        case GE_CMD_VOFFSET:
            ge->regs[GE_CMD_VOFFSET] = arg;
            ge->voffset = ge_f24(word);
            ge_update_uv_id(ge);
            c->prim_fast_ok = 0U;
            break;

        case GE_CMD_BOFS: {
            uint32_t bi = arg & 0x7FU;
            if (bi >= 96U) bi -= 96U;
            ge->bone_idx = bi;
            if (__builtin_expect(cur_ptr < cur_end && rem > 0U, 1) &&
                (*cur_ptr >> 24) == GE_CMD_BONE) {
                const uint32_t *lim = ((uint32_t)(cur_end - cur_ptr) > rem) ? (cur_ptr + rem) : cur_end;
                const uint32_t *np  = ge_burst_bone(c, cur_ptr, lim);
                uint32_t        bn  = (uint32_t)(np - cur_ptr);
                cur_ptr = np;
                rem    -= bn;
                if (record_hist)
                    op_hist[GE_CMD_BONE] += bn;
                /* Prefetch immediately following BASE+CALL or CALL target in L1-only CDRAM! */
                if (__builtin_expect(ram_base != 0U && (cur_ptr + 2U) <= cur_end, 1)) {
                    uint32_t w0  = cur_ptr[0];
                    uint32_t op0 = w0 >> 24;
                    uint32_t npc = 0U;
                    if (op0 == GE_CMD_BASE && (cur_ptr[1] >> 24) == GE_CMD_CALL)
                        npc = ((((w0 & 0x000F0000U) << 8) | (cur_ptr[1] & 0x00FFFFFFU)) + ge->offset_addr) & GE_ADDR_MASK_WORD;
                    else if (op0 == GE_CMD_CALL)
                        npc = ((ge->base | (w0 & 0x00FFFFFFU)) + ge->offset_addr) & GE_ADDR_MASK_WORD;
                    if ((npc - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE))
                        __builtin_prefetch((const void *)(uintptr_t)(npc + ram_bias), 0, 0);
                }
            }
            break;
        }

        case GE_CMD_BONE: {
            uint32_t  bi = ge->bone_idx;
            uint32_t *bu = (uint32_t *)&ge->bone[0][0];
            if (bi < 96U) {
                if (__builtin_expect(ge->bone_in_vjob_mask != 0U, 0))
                    ge_materialize_bones(c);
                ge->bone_dirty_mask |= s_bone_bit_lut[bi];
                c->prim_fast_ok      = 0U;
                bu[bi] = word << 8;
                if (++bi >= 96U) bi = 0U;
                ge->bone_idx = bi;
                if (cur_ptr < cur_end && rem > 0U && (*cur_ptr >> 24) == GE_CMD_BONE) {
                    const uint32_t *lim = ((uint32_t)(cur_end - cur_ptr) > rem) ? (cur_ptr + rem) : cur_end;
                    const uint32_t *np  = ge_burst_bone(c, cur_ptr, lim);
                    uint32_t        bn  = (uint32_t)(np - cur_ptr);
                    cur_ptr = np;
                    rem    -= bn;
                    if (record_hist)
                        op_hist[GE_CMD_BONE] += bn;
                }
            }
            break;
        }

        case GE_CMD_MW0: case GE_CMD_MW1: case GE_CMD_MW2: case GE_CMD_MW3:
        case GE_CMD_MW4: case GE_CMD_MW5: case GE_CMD_MW6: case GE_CMD_MW7:
            ge->regs[op] = arg;
            ge->morph[op - GE_CMD_MW0] = ge_f24(word);
            break;

        case GE_CMD_WMS: {
            uint32_t mi = arg & 0x0FU;
            if (mi >= 12U) mi -= 12U;
            ge->world_idx = mi;
            if (__builtin_expect(cur_ptr < cur_end && rem > 0U, 1)) {
                if (mi == 0U && rem >= 12U && (cur_ptr + 12U) <= cur_end &&
                    (*cur_ptr >> 24) == GE_CMD_WORLD) {
                    const uint32_t *lim = ((uint32_t)(cur_end - cur_ptr) > rem) ? (cur_ptr + rem) : cur_end;
                    const uint32_t *np  = ge_burst_world_at0(c, cur_ptr, lim);
                    if (np != cur_ptr) {
                        uint32_t wn = (uint32_t)(np - cur_ptr);
                        cur_ptr = np;
                        rem    -= wn;
                        if (record_hist) op_hist[GE_CMD_WORLD] += wn;
                        break;
                    }
                }
                uint32_t nw = *cur_ptr;
                if ((nw >> 24) == GE_CMD_WORLD) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_WORLD]++;
                    word = nw;
                    goto do_world;
                }
            }
            break;
        }

        case GE_CMD_WORLD:
        do_world: {
            const uint32_t *lim = ((uint32_t)(cur_end - cur_ptr) > rem) ? (cur_ptr + rem) : cur_end;
            const uint32_t *np  = ge_burst_world(c, word, cur_ptr, lim);
            uint32_t        wn  = (uint32_t)(np - cur_ptr);
            cur_ptr = np;
            rem    -= wn;
            if (record_hist)
                op_hist[GE_CMD_WORLD] += wn;
            break;
        }

        case GE_CMD_VMS: {
            uint32_t mi = arg & 0x0FU;
            if (mi >= 12U) mi -= 12U;
            ge->view_idx = mi;
            if (__builtin_expect(cur_ptr < cur_end && rem > 0U, 1)) {
                if (mi == 0U && rem >= 12U && (cur_ptr + 12U) <= cur_end &&
                    (*cur_ptr >> 24) == GE_CMD_VIEW) {
                    const uint32_t *lim = ((uint32_t)(cur_end - cur_ptr) > rem) ? (cur_ptr + rem) : cur_end;
                    const uint32_t *np  = ge_burst_view_at0(c, cur_ptr, lim);
                    if (np != cur_ptr) {
                        uint32_t vn = (uint32_t)(np - cur_ptr);
                        cur_ptr = np;
                        rem    -= vn;
                        if (record_hist) op_hist[GE_CMD_VIEW] += vn;
                        break;
                    }
                }
                uint32_t nw = *cur_ptr;
                if ((nw >> 24) == GE_CMD_VIEW) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_VIEW]++;
                    word = nw;
                    goto do_view;
                }
            }
            break;
        }

        case GE_CMD_VIEW:
        do_view: {
            const uint32_t *lim = ((uint32_t)(cur_end - cur_ptr) > rem) ? (cur_ptr + rem) : cur_end;
            const uint32_t *np  = ge_burst_view(c, word, cur_ptr, lim);
            uint32_t        vn  = (uint32_t)(np - cur_ptr);
            cur_ptr = np;
            rem    -= vn;
            if (record_hist)
                op_hist[GE_CMD_VIEW] += vn;
            break;
        }

        case GE_CMD_PMS:
            ge->proj_idx = arg & 15U;
            if (__builtin_expect(cur_ptr < cur_end && rem > 0U, 1)) {
                uint32_t nw = *cur_ptr;
                if ((nw >> 24) == GE_CMD_PROJ) {
                    cur_ptr++; rem--;
                    if (record_hist) op_hist[GE_CMD_PROJ]++;
                    word = nw;
                    goto do_proj;
                }
            }
            break;

        case GE_CMD_PROJ:
        do_proj: {
            const uint32_t *lim = ((uint32_t)(cur_end - cur_ptr) > rem) ? (cur_ptr + rem) : cur_end;
            const uint32_t *np  = ge_burst_proj(c, word, cur_ptr, lim);
            uint32_t        pn  = (uint32_t)(np - cur_ptr);
            cur_ptr = np;
            rem    -= pn;
            if (record_hist)
                op_hist[GE_CMD_PROJ] += pn;
            break;
        }

        case GE_CMD_TMS: {
            uint32_t mi = arg & 0x0FU;
            if (mi >= 12U) mi -= 12U;
            ge->tgen_idx = mi;
            break;
        }

        case GE_CMD_TGEN: {
            uint32_t  mi = ge->tgen_idx;
            uint32_t *tu = (uint32_t *)ge->tgen;
            if (mi < 12U) {
                uint32_t nbits = word << 8;
                if (tu[mi] != nbits) {
                    if (c->batch_active && !c->batch_through) { c->last_flush_op = op; geParserFlushBatch(c); }
                    tu[mi] = nbits;
                    ge->vuni_mtx_gen++;
                }
                if (++mi >= 12U) mi = 0U;
                ge->tgen_idx = mi;
            }
            break;
        }

        case GE_CMD_CLOAD:
            ge->regs[GE_CMD_CLOAD] = arg;
            if (!trace_only)
                ge_queue_cload(c, arg);
            break;

        case GE_CMD_TFLUSH:
            if (!trace_only)
                ge_queue_tflush(c);
            break;

        case GE_CMD_XSTART: {
            uint32_t cur_pc   = (uint32_t)(uintptr_t)cur_ptr + pc_delta;
            uint32_t dst_addr = (ge->regs[GE_CMD_TRXDBP] & 0x00FFFFFFU)
                              | ((ge->regs[GE_CMD_TRXDBW] & 0x00FF0000U) << 8);
            ge->regs[GE_CMD_XSTART] = arg;
            if (c->batch_active) { c->last_flush_op = op; geParserFlushBatch(c); }
            if (!trace_only && ge->tex_flush_pending != 0U)
                ge_commit_pending_tflush(c);
            if (!trace_only && ge->clut_pend_load != 0U)
                ge_commit_pending_clut(c);
            if (!trace_only)
                geVfbHandleXstart(c, arg);
            else
                c->frame_xstarts++;
            /* Only flush L1 D-cache & bump mem_epoch when XSTART modifies Main RAM! */
            if (!ge_is_psp_vram(dst_addr)) {
                geInvalidateCachedPspRam(c);
                if (++c->mem_epoch == 0U)
                    c->mem_epoch = 1U;
            }
            ge_invalidate_call_ptrs(ge);
            cur_ptr  = cur_end = NULL;
            pc_delta = cur_pc;
            break;
        }

        case GE_CMD_SIGNAL: {
            uint32_t cur_pc  = (uint32_t)(uintptr_t)cur_ptr + pc_delta;
            uint32_t next_pc = ge_exec_signal(c, slot, arg, trace_only, cur_pc);
            cur_ptr  = cur_end = NULL;
            pc_delta = next_pc;
            break;
        }

        case GE_CMD_FINISH: {
            uint32_t cur_pc = (uint32_t)(uintptr_t)cur_ptr + pc_delta;
            uint32_t fin_pc = ge_exec_finish(c, slot, arg, trace_only, cur_pc);
            cur_ptr  = cur_end = NULL;
            pc_delta = fin_pc;
            exit_why = 3U;
            goto done_list;
        }

        case GE_CMD_END:
            if (c->batch_active) { c->last_flush_op = op; geParserFlushBatch(c); }
            exit_why = 2U;
            goto done_list;

        default: {
            uint32_t prev_val = ge->regs[op];
            if (arg != prev_val) {
                ge->regs[op] = arg;
                if ((c->batch_active && s_cmd_flush_class[op] != 1U) ||
                    (op - GE_CMD_EMC) <= (GE_CMD_SLC3 - GE_CMD_EMC) ||
                    op == GE_CMD_TEXTURE_ENV ||
                    op == GE_CMD_LTE || op == GE_CMD_RNORM || op == GE_CMD_TMAP)
                {
                    GE_DEBUG_MARK2(4U);
                    ge_exec_default_changed(c, op, arg, prev_val);
                    GE_DEBUG_MARK2(1U);
                }
            }
            break;
        }
        }
        continue;

    seek_target:
        if (__builtin_expect(target_pc != stall &&
                             (target_pc - PSP_RAM_BASE) < (PSP_RAM_END - PSP_RAM_BASE) &&
                             ram_base != 0U, 1)) {
            cur_ptr  = (const uint32_t *)(uintptr_t)(target_pc + ram_bias);
            pc_delta = ram_pc_delta;
            if (__builtin_expect(stall == 0U, 1)) {
                cur_end = ram_end_ptr;
            } else {
                uint32_t page_rem = PSP_RAM_END - target_pc;
                if (stall > target_pc && (stall - target_pc) < page_rem)
                    page_rem = stall - target_pc;
                cur_end = cur_ptr + (page_rem >> 2);
            }
            continue;
        }
        {
            GeSeekRes sr;
            ge_exec_seek_slow(c, target_pc, stall, &sr);
            cur_ptr  = sr.ptr;
            cur_end  = sr.end;
            pc_delta = sr.pc_delta;
        }
    }

done_list:
    ge_exec_slot_epilogue(c, slot, slot_idx, trace_only,
                          start_pc, (uint32_t)(uintptr_t)cur_ptr + pc_delta,
                          exit_why, total_budget - rem, start_draws);
}

static __attribute__((noinline)) void ge_exec_slot_native_fast(
    GxmGeCtx *c, GxmGeListSlot *slot, uint32_t slot_idx)
{
    ge_exec_loop_impl(c, slot, slot_idx, 0, 0);
}

static __attribute__((noinline)) void ge_exec_slot_trace(
    GxmGeCtx *c, GxmGeListSlot *slot, uint32_t slot_idx)
{
    ge_exec_loop_impl(c, slot, slot_idx, 1, 0);
}

static __attribute__((noinline)) void ge_exec_slot_hist(
    GxmGeCtx *c, GxmGeListSlot *slot, uint32_t slot_idx, int trace_only)
{
    ge_exec_loop_impl(c, slot, slot_idx, trace_only, 1);
}

/* ---- Execute a Display List Slot until FINISH or STALL ---- */

void geParserExecuteSlot(GxmGeCtx *c, uint32_t slot_idx, int trace_only)
{
    GxmGeListSlot *slot = &c->shm->slots[slot_idx];

    if (!slot->in_use)
        return;

    if (__builtin_expect(!s_cmd_flush_init, 0))
        init_cmd_flush_table();

    geInvalidateCachedPspRam(c);
    if (++c->mem_epoch == 0U)
        c->mem_epoch = 1U;
    ge_invalidate_call_ptrs(&c->ge);

    if (!c->slot_started[slot_idx])
        ge_exec_slot_prologue(c, slot, slot_idx, trace_only);

    if (!trace_only)
        c->vjob_list_active = 1;

    if (__builtin_expect(c->telem != NULL && c->telem->capturing_f2, 0))
        ge_exec_slot_hist(c, slot, slot_idx, trace_only);
    else if (!trace_only)
        ge_exec_slot_native_fast(c, slot, slot_idx);
    else
        ge_exec_slot_trace(c, slot, slot_idx);

    c->vjob_list_active = 0;
}
