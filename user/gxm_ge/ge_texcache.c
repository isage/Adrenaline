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
 * PSP GE Texture & CLUT Cache (SceGxm / SGX543).
 *
 * Supports all 11 PSP texture formats:
 *   5650, 5551, 4444, 8888, T4, T8, T16, T32, DXT1, DXT3, DXT5
 *
 * Key architectural guarantees:
 *   - Never calls sceGxmTextureSetMinFilter() on SCE_GXM_TEXTURE_LINEAR_STRIDED
 *     (SceGxm rejects it; strided textures use mag filter for both).
 *   - Caches eDRAM textures in LPDDR across frames and only re-bounces/re-hashes
 *     when TFLUSH fires or Allegrex DMAC/XSTART dirties overlapping 64 KiB pages.
 *   - Handles TBW==0 (1D row-repeat), 11-bit TBW masking, 16-byte TBP alignment,
 *     and clamps rows cleanly at RAM/VRAM end instead of dropping to dummy_tex.
 *   - Restricts VFB RTT matching to linear direct-color formats so swizzled or
 *     paletted textures in VRAM are never mistaken for stale framebuffers.
 */

#include <stdlib.h>
#include "ge_internal.h"

/* ---- Fast Sampled FNV-1a Hash ---- */

uint32_t geTexHashBytes(const uint8_t *data, uint32_t len)
{
    if (!data || len == 0U)
        return 0U;

    uint32_t h = 2166136261U;
    if (((uintptr_t)data & 3U) == 0U && len >= 16U) {
        const uint32_t *w      = (const uint32_t *)data;
        uint32_t        nwords = len >> 2;
        /* Sample up to ~64 words with odd stride (4x unrolled for uncached CDRAM!) */
        uint32_t        step   = (nwords > 64U) ? ((nwords >> 6) | 1U) : 1U;
        uint32_t        step4  = step * 4U;
        uint32_t        i      = 0U;

        while (i + step4 <= nwords) {
            if (i + step4 + step * 2U < nwords) {
                __builtin_prefetch(&w[i + step4], 0, 0);
                __builtin_prefetch(&w[i + step4 + step * 2U], 0, 0);
            }
            uint32_t w0 = w[i];
            uint32_t w1 = w[i + step];
            uint32_t w2 = w[i + step * 2U];
            uint32_t w3 = w[i + step * 3U];
            h ^= w0; h *= 16777619U;
            h ^= w1; h *= 16777619U;
            h ^= w2; h *= 16777619U;
            h ^= w3; h *= 16777619U;
            i += step4;
        }
        for (; i < nwords; i += step) {
            h ^= w[i];
            h *= 16777619U;
        }
        h ^= w[nwords - 1U]; h *= 16777619U;
        h ^= w[nwords >> 1]; h *= 16777619U;
        return h;
    }

    uint32_t step = (len > 64U) ? ((len >> 6) | 1U) : 1U;
    for (uint32_t i = 0; i < len; i += step) {
        h ^= data[i];
        h *= 16777619U;
    }
    if (len >= 4U) {
        h ^= data[len - 1U]; h *= 16777619U;
        h ^= data[len >> 1]; h *= 16777619U;
    }
    return h;
}

/*
 * Dense hash for unswizzled textures: 1024 words catch a single glyph written to a font atlas.
 * Beyond 256 KiB it takes 4096. A decoded video frame (Prince of Persia Revelations) often
 * matched the one before it in a mere 64 bytes, and was dropped.
 */
static uint32_t ge_tex_hash_dense(const uint8_t *data, uint32_t len)
{
    if (!data || len == 0U)
        return 0U;

    uint32_t h = 2166136261U;
    if (((uintptr_t)data & 3U) == 0U && len >= 16U) {
        const uint32_t *w      = (const uint32_t *)data;
        uint32_t        nwords = len >> 2;
        uint32_t        shift  = (len > 262144U) ? 12U : 10U;
        uint32_t        step   = (nwords >> shift) | 1U;
        uint32_t        step4  = step * 4U;
        uint32_t        i      = 0U;

        while (i + step4 <= nwords) {
            uint32_t w0 = w[i];
            uint32_t w1 = w[i + step];
            uint32_t w2 = w[i + step * 2U];
            uint32_t w3 = w[i + step * 3U];
            h ^= w0; h *= 16777619U;
            h ^= w1; h *= 16777619U;
            h ^= w2; h *= 16777619U;
            h ^= w3; h *= 16777619U;
            i += step4;
        }
        for (; i < nwords; i += step) {
            h ^= w[i];
            h *= 16777619U;
        }
        h ^= w[nwords - 1U]; h *= 16777619U;
        h ^= w[nwords >> 1]; h *= 16777619U;
        return h;
    }
    return geTexHashBytes(data, len);
}

static inline uint32_t ge_tex_hash_for(const uint8_t *data, uint32_t len, uint32_t eff_swz)
{
    if (!eff_swz)
        return ge_tex_hash_dense(data, len);
    return geTexHashBytes(data, len);
}

/*
 * Hash one eighth of a texture completely: one 32-byte line of every 256 bytes.
 *
 * The hashes above only sample. Monster Hunter Portable 3rd draws rare kanji into spare font
 * pages when a text needs them, and a single new glyph often fell between the samples. All
 * slices together see every byte, so nothing stays unnoticed for more than eight frames.
 */
static uint32_t tex_slice_hash(const uint8_t *data, uint32_t len, uint32_t slice)
{
    uint32_t h = 2166136261U;
    for (uint32_t off = slice * 32U; off + 32U <= len; off += GE_TEX_SLICES * 32U) {
        uint32_t w[8];
        __builtin_memcpy(w, data + off, sizeof(w));
        h = (h ^ w[0] ^ (w[4] << 7 | w[4] >> 25)) * 16777619U;
        h = (h ^ w[1] ^ (w[5] << 7 | w[5] >> 25)) * 16777619U;
        h = (h ^ w[2] ^ (w[6] << 7 | w[6] >> 25)) * 16777619U;
        h = (h ^ w[3] ^ (w[7] << 7 | w[7] >> 25)) * 16777619U;
    }
    return h;
}

/*
 * Is this still what the entry was made from? The slices are compared once per frame: Miku
 * validates her font atlas for each of 41 lists. Swizzled textures known to change get all
 * slices at once; linear ones already have a much denser sample.
 */
static int tex_content_same(const GeTexEntry *e, const uint8_t *data, uint32_t len,
                            uint32_t eff_swz, uint32_t frame)
{
    if (ge_tex_hash_for(data, len, eff_swz) != e->content_hash)
        return 0;
    if (len > GE_TEX_SLICE_MAX || e->last_val_frame == frame)
        return 1;

    int      whole = e->is_dynamic && eff_swz;
    uint32_t first = whole ? 0U : (frame % GE_TEX_SLICES);
    uint32_t count = whole ? GE_TEX_SLICES : 1U;
    for (uint32_t i = first; i < first + count; ++i) {
        if (tex_slice_hash(data, len, i) != e->slice_hash[i])
            return 0;
    }
    return 1;
}

static void tex_remember_content(GeTexEntry *e, const uint8_t *data, uint32_t len, uint32_t eff_swz)
{
    e->content_hash = ge_tex_hash_for(data, len, eff_swz);
    if (len > GE_TEX_SLICE_MAX)
        return;
    for (uint32_t i = 0; i < GE_TEX_SLICES; ++i)
        e->slice_hash[i] = tex_slice_hash(data, len, i);
}

/* ---- CLUT Helpers (1024-byte wrap for <=32 blocks, 2048-byte for 64-block loads) ---- */

static inline uint32_t clut_read_entry(const GeState *ge, uint32_t fmt, uint32_t idx)
{
    const uint8_t *raw = ge->clut_raw;

    if (fmt == GE_PSM_8888) {
        uint32_t m32 = (ge->clut_blocks > 32U) ? 511U : 255U;
        return ((const uint32_t *)raw)[idx & m32];
    }

    uint32_t m16 = (ge->clut_blocks > 32U) ? 1023U : 511U;
    uint16_t p   = ((const uint16_t *)raw)[idx & m16];

    if (fmt == GE_PSM_5650) {
        uint32_t r = (p & 0x1FU);
        uint32_t g = (p >> 5) & 0x3FU;
        uint32_t b = (p >> 11) & 0x1FU;
        r = (r << 3) | (r >> 2);
        g = (g << 2) | (g >> 4);
        b = (b << 3) | (b >> 2);
        return 0xFF000000U | (b << 16) | (g << 8) | r;
    } else if (fmt == GE_PSM_5551) {
        uint32_t r = (p & 0x1FU);
        uint32_t g = (p >> 5) & 0x1FU;
        uint32_t b = (p >> 10) & 0x1FU;
        uint32_t a = (p >> 15) ? 0xFFU : 0x00U;
        r = (r << 3) | (r >> 2);
        g = (g << 3) | (g >> 2);
        b = (b << 3) | (b >> 2);
        return (a << 24) | (b << 16) | (g << 8) | r;
    } else {
        uint32_t r = (p & 0x0FU) * 0x11U;
        uint32_t g = ((p >> 4) & 0x0FU) * 0x11U;
        uint32_t b = ((p >> 8) & 0x0FU) * 0x11U;
        uint32_t a = ((p >> 12) & 0x0FU) * 0x11U;
        return (a << 24) | (b << 16) | (g << 8) | r;
    }
}

static uint8_t *ensure_tex_scratch(GxmGeCtx *c, uint32_t need)
{
    if (need <= c->tex_scratch_cap && c->tex_scratch_buf != NULL)
        return c->tex_scratch_buf;
    uint32_t ncap = ge_align_up(need, 16384U);
    uint8_t *nb   = (uint8_t *)realloc(c->tex_scratch_buf, ncap);
    if (!nb)
        return NULL;
    c->tex_scratch_buf = nb;
    c->tex_scratch_cap = ncap;
    return nb;
}

static void build_clut_lut16(const GeState *ge, uint16_t lut[256], uint32_t entries)
{
    uint32_t reg   = ge->regs[GE_CMD_CLUT];
    uint32_t shift = (reg >> 2) & 0x1FU;
    uint32_t mask  = (reg >> 8) & 0xFFU;
    uint32_t off   = ((reg >> 16) & 0x1FU) << 4;
    uint32_t m16 = (ge->clut_blocks > 32U) ? 1023U : 511U;
    const uint16_t *raw16 = (const uint16_t *)ge->clut_raw;

    for (uint32_t i = 0; i < entries; ++i) {
        uint32_t ci = (((i >> shift) & mask) | off) & m16;
        lut[i] = raw16[ci];
    }
}

static void build_clut_lut32(const GeState *ge, uint32_t lut[256], uint32_t entries)
{
    uint32_t reg   = ge->regs[GE_CMD_CLUT];
    uint32_t shift = (reg >> 2) & 0x1FU;
    uint32_t mask  = (reg >> 8) & 0xFFU;
    uint32_t off   = ((reg >> 16) & 0x1FU) << 4;
    uint32_t m32   = (ge->clut_blocks > 32U) ? 511U : 255U;
    const uint32_t *raw32 = (const uint32_t *)ge->clut_raw;

    for (uint32_t i = 0; i < entries; ++i) {
        uint32_t ci = (((i >> shift) & mask) | off) & m32;
        lut[i] = raw32[ci];
    }
}

/* Lowest alpha (0..255) among the palette colours a texture can use */
static uint32_t lut_min_alpha(uint32_t cfmt, const uint16_t *lut16, const uint32_t *lut32, uint32_t entries)
{
    uint32_t lowest = 255U;

    for (uint32_t i = 0; i < entries; ++i) {
        uint32_t a = (cfmt == GE_PSM_8888) ? (lut32[i] >> 24)
                   : (cfmt == GE_PSM_4444) ? (uint32_t)(lut16[i] >> 12) * 17U
                   : (cfmt == GE_PSM_5551) ? ((lut16[i] >> 15) ? 255U : 0U) : 255U;
        if (a < lowest)
            lowest = a;
    }
    return lowest;
}

/* ---- PSP 16-byte x 8-row Tile Deswizzler ---- */

static void deswizzle_bytes(uint8_t *dst, uint32_t dst_row_bytes,
                            const uint8_t *src, uint32_t src_row_bytes,
                            uint32_t copy_row_bytes, uint32_t copy_h, uint32_t total_h)
{
    uint32_t row_blocks = src_row_bytes >> 4;
    if (row_blocks == 0U)
        row_blocks = 1U;

    uint32_t valid_bytes = (copy_row_bytes < src_row_bytes) ? copy_row_bytes : src_row_bytes;
    uint32_t copy_blocks = (valid_bytes + 15U) >> 4;
    if (copy_blocks > row_blocks)
        copy_blocks = row_blocks;

    /* Stage each deswizzled row in L1 cache, then burst-write to uncached tex_pool */
    uint8_t row_tmp[2048];
    int     use_row_buf = (dst_row_bytes <= sizeof(row_tmp));

    for (uint32_t y = 0; y < copy_h; ++y) {
        uint32_t       by       = y >> 3;
        uint32_t       iy       = y & 7U;
        uint8_t       *dst_row  = dst + y * dst_row_bytes;
        uint8_t       *out_row  = use_row_buf ? row_tmp : dst_row;
        const uint8_t *blk_base = src + by * row_blocks * 128U + iy * 16U;

        for (uint32_t bx = 0; bx < copy_blocks; ++bx) {
            uint32_t remain = valid_bytes - (bx << 4);
            uint32_t n      = (remain < 16U) ? remain : 16U;
            sceClibMemcpy(out_row + (bx << 4), blk_base + (bx << 7), n);
        }
        if (valid_bytes < dst_row_bytes)
            sceClibMemset(out_row + valid_bytes, 0, dst_row_bytes - valid_bytes);
        if (use_row_buf)
            sceClibMemcpy(dst_row, row_tmp, dst_row_bytes);
    }
    if (copy_h < total_h)
        sceClibMemset(dst + copy_h * dst_row_bytes, 0, (total_h - copy_h) * dst_row_bytes);
}

/* ---- PSP DXT1 / DXT3 / DXT5 Decoders -> ABGR8888 ---- */

static inline uint32_t dxt_rgb565_to_8888(uint16_t c)
{
    uint32_t r = (c >> 11) & 0x1FU;
    uint32_t g = (c >>  5) & 0x3FU;
    uint32_t b = (c >>  0) & 0x1FU;
    r = (r << 3) | (r >> 2);
    g = (g << 2) | (g >> 4);
    b = (b << 3) | (b >> 2);
    return 0xFF000000U | (b << 16) | (g << 8) | r;
}

static inline uint32_t dxt_lerp(uint32_t c0, uint32_t c1, uint32_t w0, uint32_t w1, uint32_t div)
{
    uint32_t r = (((c0 >>  0) & 0xFFU) * w0 + ((c1 >>  0) & 0xFFU) * w1) / div;
    uint32_t g = (((c0 >>  8) & 0xFFU) * w0 + ((c1 >>  8) & 0xFFU) * w1) / div;
    uint32_t b = (((c0 >> 16) & 0xFFU) * w0 + ((c1 >> 16) & 0xFFU) * w1) / div;
    return 0xFF000000U | (b << 16) | (g << 8) | r;
}

static void decode_dxt_block_color(uint32_t out_col[4], uint16_t c0, uint16_t c1, int allow_trans)
{
    out_col[0] = dxt_rgb565_to_8888(c0);
    out_col[1] = dxt_rgb565_to_8888(c1);
    if (!allow_trans || c0 > c1) {
        out_col[2] = dxt_lerp(out_col[0], out_col[1], 2U, 1U, 3U);
        out_col[3] = dxt_lerp(out_col[0], out_col[1], 1U, 2U, 3U);
    } else {
        out_col[2] = dxt_lerp(out_col[0], out_col[1], 1U, 1U, 2U);
        out_col[3] = 0x00000000U;
    }
}

static void decode_psp_dxt(uint32_t *dst, uint32_t dst_stride,
                           const uint8_t *src, uint32_t src_stride_px,
                           uint32_t w, uint32_t h, uint32_t avail_bytes, uint32_t psm)
{
    uint32_t bw  = (w + 3U) >> 2;
    uint32_t bh  = (h + 3U) >> 2;
    uint32_t sbw = (src_stride_px + 3U) >> 2;
    if (sbw == 0U)
        sbw = bw;

    uint32_t copy_bw   = (bw < sbw) ? bw : sbw;
    uint32_t blk_bytes = (psm == GE_PSM_DXT1) ? 8U : 16U;
    uint32_t row_bytes = sbw * blk_bytes;
    uint32_t max_bh    = (row_bytes > 0U) ? (avail_bytes / row_bytes) : 0U;
    uint32_t copy_bh   = (bh < max_bh) ? bh : max_bh;

    if (copy_bw < bw || copy_bh < bh)
        sceClibMemset(dst, 0, dst_stride * h * 4U);

    for (uint32_t by = 0; by < copy_bh; ++by) {
        for (uint32_t bx = 0; bx < copy_bw; ++bx) {
            const uint8_t *blk = src + (by * sbw + bx) * blk_bytes;

            /* PSP stores color block FIRST (indices at +0..+3, colors at +4..+7) */
            uint32_t c_idx = (uint32_t)blk[0] | ((uint32_t)blk[1] << 8)
                           | ((uint32_t)blk[2] << 16) | ((uint32_t)blk[3] << 24);
            uint16_t c0 = (uint16_t)(blk[4] | (blk[5] << 8));
            uint16_t c1 = (uint16_t)(blk[6] | (blk[7] << 8));

            uint32_t pal[4];
            decode_dxt_block_color(pal, c0, c1, psm == GE_PSM_DXT1);

            uint8_t  a_pal[8];
            uint64_t a_bits = 0;
            if (psm == GE_PSM_DXT3) {
                const uint8_t *ab = blk + 8;
                for (int k = 0; k < 8; ++k)
                    a_bits |= ((uint64_t)ab[k]) << (k * 8);
            } else if (psm == GE_PSM_DXT5) {
                const uint8_t *ab = blk + 8;
                for (int k = 0; k < 6; ++k)
                    a_bits |= ((uint64_t)ab[k]) << (k * 8);
                uint32_t a0 = ab[6];
                uint32_t a1 = ab[7];
                a_pal[0] = (uint8_t)a0;
                a_pal[1] = (uint8_t)a1;
                if (a0 > a1) {
                    for (uint32_t k = 1; k <= 6; ++k)
                        a_pal[k + 1] = (uint8_t)(((7U - k) * a0 + k * a1) / 7U);
                } else {
                    for (uint32_t k = 1; k <= 4; ++k)
                        a_pal[k + 1] = (uint8_t)(((5U - k) * a0 + k * a1) / 5U);
                    a_pal[6] = 0;
                    a_pal[7] = 255;
                }
            }

            for (uint32_t iy = 0; iy < 4U; ++iy) {
                uint32_t py = by * 4U + iy;
                if (py >= h) break;
                uint32_t *row = dst + py * dst_stride + bx * 4U;
                for (uint32_t ix = 0; ix < 4U; ++ix) {
                    uint32_t px = bx * 4U + ix;
                    if (px >= w) break;
                    uint32_t pi  = iy * 4U + ix;
                    uint32_t col = pal[(c_idx >> (pi * 2U)) & 3U];
                    if (psm == GE_PSM_DXT3) {
                        uint32_t a4 = (uint32_t)((a_bits >> (pi * 4U)) & 0xFU);
                        col = (col & 0x00FFFFFFU) | ((a4 * 0x11U) << 24);
                    } else if (psm == GE_PSM_DXT5) {
                        uint32_t ai = (uint32_t)((a_bits >> (pi * 3U)) & 7U);
                        col = (col & 0x00FFFFFFU) | ((uint32_t)a_pal[ai] << 24);
                    }
                    row[ix] = col;
                }
            }
        }
    }
}

/* ---- Texture Pool Ring Allocator ---- */

static void tex_region_evict(GxmGeCtx *c, uint32_t region)
{
    uint32_t lo = region * GE_TEX_REGION_SIZE;
    uint32_t hi = lo + GE_TEX_REGION_SIZE;

    for (uint32_t i = 0; i < GE_MAX_TEX_ENTRIES; ++i) {
        GeTexEntry *e = &c->tex_entries[i];
        if (e->in_use && !e->zero_copy && e->pool_off < hi && e->pool_off + e->pool_size > lo)
            e->in_use = 0;
    }
    c->last_tex_valid           = 0;
    c->last_tex_entry           = NULL;
    c->tex_region_empty[region] = 1U;
    if (c->tex_region_frame[region] != 0U)
        c->tex_region_frame[region] = c->frame_no + 1U;
}

/*
 * Get regions first..last ready to be written. The one after them is emptied early: by the time
 * it is needed the GPU is done with it, and nobody has to wait. Emptying the whole pool at once
 * made racing games stop for 150 ms, to decode every visible texture again.
 */
static void tex_regions_open(GxmGeCtx *c, uint32_t first, uint32_t last)
{
    const uint32_t gpu_frames = 4U; /* more than the GPU is ever behind */

    int must_wait = 0;
    for (uint32_t r = first; r <= last; ++r) {
        if (r == c->tex_region)
            continue;
        if (!c->tex_region_empty[r])
            tex_region_evict(c, r);
        uint32_t emptied = c->tex_region_frame[r];
        if (emptied != 0U && c->frame_no + 1U - emptied < gpu_frames)
            must_wait = 1;
        c->tex_region_empty[r] = 0U;
        c->tex_region_frame[r] = c->frame_no + 1U;
    }
    c->tex_region = last;

    uint32_t next = (last + 1U) % (c->tex_pool_blocks * (GE_TEX_BLOCK_SIZE / GE_TEX_REGION_SIZE));
    if (!c->tex_region_empty[next] && (next < first || next > last))
        tex_region_evict(c, next);

    if (must_wait) {
        geVfbEndSceneSubmit(c);
        sceGxmFinish(c->gxm);
    }
}

static uint8_t *tex_pool_alloc(GxmGeCtx *c, uint32_t bytes, uint32_t *off_out)
{
    bytes = ge_align_up(bytes, 64U);
    if (bytes > GE_TEX_BLOCK_SIZE)
        return NULL;

    /* A texture never straddles two blocks */
    uint32_t head = c->tex_pool_head;
    if (head / GE_TEX_BLOCK_SIZE != (head + bytes - 1U) / GE_TEX_BLOCK_SIZE)
        head = ge_align_up(head, GE_TEX_BLOCK_SIZE);

    if (head + bytes > c->tex_pool_blocks * GE_TEX_BLOCK_SIZE)
        head = 0U;

    uint32_t first = head / GE_TEX_REGION_SIZE;
    uint32_t last  = (head + bytes - 1U) / GE_TEX_REGION_SIZE;
    if (first != c->tex_region || last != c->tex_region)
        tex_regions_open(c, first, last);

    c->tex_pool_head = head + bytes;
    *off_out         = head;
    return c->tex_pool[head / GE_TEX_BLOCK_SIZE] + head % GE_TEX_BLOCK_SIZE;
}

/* ---- Apply PSP Sampler Modes (Filter & Wrap) ---- */

static void apply_psp_sampler(SceGxmTexture *tex, const GeState *ge, int is_strided)
{
    uint32_t tflt  = ge->regs[GE_CMD_TFILTER];
    uint32_t twrap = ge->regs[GE_CMD_TWRAP];

    SceGxmTextureFilter min_f = (tflt & 1U) ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT;
    SceGxmTextureFilter mag_f = ((tflt >> 8) & 1U) ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT;

    if (is_strided) {
        /*
         * SGX543 LINEAR_STRIDED shares controlWords[0] bits 10..11 with
         * STRIDE_LOW, uses MAG filter for both min & mag, and only supports CLAMP.
         */
        sceGxmTextureSetMagFilter(tex, mag_f);
        sceGxmTextureSetUAddrMode(tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    } else {
        sceGxmTextureSetMinFilter(tex, min_f);
        sceGxmTextureSetMagFilter(tex, mag_f);
        SceGxmTextureAddrMode um = (twrap & 1U) ? SCE_GXM_TEXTURE_ADDR_CLAMP : SCE_GXM_TEXTURE_ADDR_REPEAT;
        SceGxmTextureAddrMode vm = ((twrap >> 8) & 1U) ? SCE_GXM_TEXTURE_ADDR_CLAMP : SCE_GXM_TEXTURE_ADDR_REPEAT;
        sceGxmTextureSetUAddrMode(tex, um);
        sceGxmTextureSetVAddrMode(tex, vm);
    }
}

/* ---- Lifecycle ---- */

int geTexCacheInit(GxmGeCtx *c)
{
    c->clut_pool_uid = -1;
    c->dummy_uid     = -1;

    c->tex_pool_blocks = 0U;
    for (uint32_t i = 0; i < GE_TEX_BLOCKS; ++i) {
        uint8_t **block = &c->tex_pool[c->tex_pool_blocks];
        SceUID   *uid   = &c->tex_pool_uid[c->tex_pool_blocks];

        /*
         * All uncached main memory shares one 47 MiB address window, and that window fills
         * up long before memory does: opening the menu takes 4 MiB of it, and then render
         * targets could not be made any more. Video memory has a window of its own.
         */
        static const SceKernelMemBlockType types[] = {
            SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
            SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,
            SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
        };
        *block = NULL;
        for (uint32_t k = (i < GE_TEX_CDRAM_BLOCKS) ? 0U : 1U; k < 3U && *block == NULL; ++k)
            *block = (uint8_t *)geGpuAlloc(types[k], GE_TEX_BLOCK_SIZE, 256,
                                           SCE_GXM_MEMORY_ATTRIB_READ, uid);
        if (*block != NULL)
            c->tex_pool_blocks++;
    }
    if (c->tex_pool_blocks < GE_TEX_BLOCKS)
        geBootLog("[gxm_ge] only %u of %u texture blocks\n",
                  (unsigned)c->tex_pool_blocks, (unsigned)GE_TEX_BLOCKS);
    c->dummy_white = (uint32_t *)geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                            4096U, 64,
                                            SCE_GXM_MEMORY_ATTRIB_READ,
                                            &c->dummy_uid);
    if (c->tex_pool_blocks == 0U || !c->dummy_white)
        return -1;

    for (uint32_t i = 0; i < 64U; ++i)
        c->dummy_white[i] = 0xFFFFFFFFU;

    /* Static fullscreen NDC blit quad + indices in unused tail of 4 KiB dummy block */
    c->fs_blit_verts = (GeBlitVertex *)((uint8_t *)c->dummy_white + 512U);
    c->fs_blit_idx   = (uint16_t *)((uint8_t *)c->dummy_white + 640U);
    c->fs_blit_verts[0] = (GeBlitVertex){ { -1.0f,  1.0f }, { 0.0f, 0.0f } };
    c->fs_blit_verts[1] = (GeBlitVertex){ {  1.0f,  1.0f }, { 1.0f, 0.0f } };
    c->fs_blit_verts[2] = (GeBlitVertex){ { -1.0f, -1.0f }, { 0.0f, 1.0f } };
    c->fs_blit_verts[3] = (GeBlitVertex){ {  1.0f, -1.0f }, { 1.0f, 1.0f } };
    c->fs_blit_idx[0] = 0; c->fs_blit_idx[1] = 1; c->fs_blit_idx[2] = 2;
    c->fs_blit_idx[3] = 2; c->fs_blit_idx[4] = 1; c->fs_blit_idx[5] = 3;

    sceGxmTextureInitLinear(&c->dummy_tex, c->dummy_white,
                            SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 8, 8, 0);
    sceGxmTextureSetMinFilter(&c->dummy_tex, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&c->dummy_tex, SCE_GXM_TEXTURE_FILTER_POINT);

    c->tex_pool_head  = 0;
    c->tex_region     = GE_TEX_REGIONS;
    sceClibMemset(c->tex_region_empty, 1, sizeof(c->tex_region_empty));
    sceClibMemset(c->tex_region_frame, 0, sizeof(c->tex_region_frame));
    c->tex_lru        = 0;
    c->clut_lru       = 0;
    c->last_tex_valid = 0;
    c->last_tex_entry = NULL;
    sceClibMemset(c->tex_entries, 0, sizeof(c->tex_entries));
    sceClibMemset(c->clut_entries, 0, sizeof(c->clut_entries));
    return 0;
}

void geTexCacheTerm(GxmGeCtx *c)
{
    for (uint32_t i = 0; i < c->tex_pool_blocks; ++i) {
        geGpuFree(c->tex_pool_uid[i], c->tex_pool[i]);
        c->tex_pool_uid[i] = -1;
        c->tex_pool[i]     = NULL;
    }
    c->tex_pool_blocks = 0U;

    if (c->dummy_white) {
        geGpuFree(c->dummy_uid, c->dummy_white);
        c->dummy_white = NULL;
        c->dummy_uid   = -1;
    }
}

void geTexCacheFlush(GxmGeCtx *c)
{
    c->ge.tex_flush_gen++;
}

void geTexCacheInvalidateVramRange(GxmGeCtx *c, uint32_t vram_off, uint32_t bytes)
{
    if (bytes == 0U)
        return;
    uint32_t s0 = vram_off & PSP_VRAM_MASK;
    uint32_t s1 = s0 + bytes;
    if (s1 > PSP_VRAM_SIZE)
        s1 = PSP_VRAM_SIZE;

    for (uint32_t i = 0; i < GE_MAX_TEX_ENTRIES; ++i) {
        GeTexEntry *e = &c->tex_entries[i];
        if (!e->in_use || !ge_is_psp_vram(e->tbp))
            continue;
        uint32_t e0  = e->tbp & PSP_VRAM_MASK;
        uint32_t bpp = (e->psm == GE_PSM_T4 || e->psm == GE_PSM_DXT1) ? 4U
                     : (e->psm == GE_PSM_T8 || e->psm == GE_PSM_DXT3 || e->psm == GE_PSM_DXT5) ? 8U
                     : (e->psm == GE_PSM_8888 || e->psm == GE_PSM_T32) ? 32U : 16U;
        uint32_t stride = ((e->tbw ? e->tbw : e->w) * bpp) >> 3;
        uint32_t elen   = stride * e->h;
        if (elen < 64U) elen = 64U;
        uint32_t e1 = e0 + elen;
        if (e0 < s1 && e1 > s0) {
            if (c->last_tex_entry == e) {
                c->last_tex_valid = 0;
                c->last_tex_entry = NULL;
            }
            e->in_use = 0;
        }
    }
}

/* ---- Main Texture Resolution & Bind ---- */

static SceGxmTextureFormat direct_gxm_fmt(uint32_t psm)
{
    switch (psm) {
    case GE_PSM_5650: return SCE_GXM_TEXTURE_FORMAT_U5U6U5_BGR;
    case GE_PSM_5551: return SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ABGR;
    case GE_PSM_4444: return SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ABGR;
    default:          return SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    }
}

static uint32_t psm_bits_per_pixel(uint32_t psm)
{
    switch (psm) {
    case GE_PSM_T4:   return 4U;
    case GE_PSM_T8:   return 8U;
    case GE_PSM_5650:
    case GE_PSM_5551:
    case GE_PSM_4444:
    case GE_PSM_T16:  return 16U;
    case GE_PSM_8888:
    case GE_PSM_T32:  return 32U;
    case GE_PSM_DXT1: return 4U;
    case GE_PSM_DXT3:
    case GE_PSM_DXT5: return 8U;
    default:          return 32U;
    }
}

static inline uint32_t vram_page_mask_for(uint32_t tbp, uint32_t len)
{
    uint32_t off = tbp & PSP_VRAM_MASK;
    if (len == 0U)
        len = 4U;
    uint32_t end = off + len;
    if (end > PSP_VRAM_SIZE)
        end = PSP_VRAM_SIZE;
    uint32_t p0 = off >> 16;
    uint32_t p1 = (end - 1U) >> 16;
    uint32_t m  = 0U;
    for (uint32_t p = p0; p <= p1; ++p)
        m |= (1U << p);
    return m;
}

/* What each 8-bit index gives */
static void read_palette(GxmGeCtx *c, GeState *ge, uint32_t pal[256])
{
    /* Mask and offset are applied here, so that the fragment program does not have to */
    uint32_t clut  = ge->regs[GE_CMD_CLUT];
    uint32_t mask  = (clut >> 8) & 0xFFU;
    uint32_t start = ((clut >> 16) & 0x1FU) << 4;

    geClutMaterialize(c, ge);
    for (uint32_t i = 0; i < 256U; ++i)
        pal[i] = clut_read_entry(ge, clut & 0x3U, (i & mask) | start);
}

/* The same as a 256 x 1 texture, for lookups in the fragment program */
static int bind_palette_texture(GxmGeCtx *c, GeState *ge)
{
    uint32_t  pool_off = 0U;
    uint32_t *pal      = (uint32_t *)tex_pool_alloc(c, 256U * sizeof(uint32_t), &pool_off);
    if (pal == NULL)
        return 0;

    read_palette(c, ge, pal);
    if (sceGxmTextureInitLinear(&c->bound_palette, pal, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                                256U, 1U, 0U) < 0)
        return 0;
    sceGxmTextureSetMinFilter(&c->bound_palette, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&c->bound_palette, SCE_GXM_TEXTURE_FILTER_POINT);
    return 1;
}

static void set_point_clamp(SceGxmTexture *tex)
{
    sceGxmTextureSetMinFilter(tex, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(tex, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetUAddrMode(tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
}

/*
 * Sample a depth buffer. The PSP reads its 16-bit depth as palette indices: Prince of Persia
 * Revelations turns distance into haze that way.
 */
static int resolve_depth_texture(GxmGeCtx *c, GeState *ge, uint32_t zbp_off, uint32_t w, uint32_t h,
                                 SceGxmTexture *out_tex, float out_rtt_uv_scale[2])
{
    GeDepthBuf *d = geDepthFind(c, zbp_off);
    if (d == NULL || !bind_palette_texture(c, ge))
        return 0;

    /* Depth only reaches memory when its scene ends */
    if (c->in_scene && c->cur_depth == d)
        geVfbEndSceneSubmit(c);

    SceGxmTexture t;
    if (sceGxmTextureInitTiled(&t, d->mem, SCE_GXM_TEXTURE_FORMAT_F32M_RRRR, d->w, d->h, 1U) < 0)
        return 0;
    set_point_clamp(&t);

    *out_tex            = t;
    d->last_frame       = c->frame_no;
    out_rtt_uv_scale[0] = (float)(w * GE_SCALE_FACTOR) / (float)d->w;
    out_rtt_uv_scale[1] = (float)(h * GE_SCALE_FACTOR) / (float)d->h;
    c->bound_tex_lookup = GE_FVK_DEPTH;
    return 1;
}

/* The stencil of a render target, which for the PSP is the alpha channel of the picture */
static int stencil_texture(GxmGeCtx *c, const GeState *ge, const GeVfb *v, uint32_t w, uint32_t h,
                           SceGxmTexture *out_tex, float out_rtt_uv_scale[2])
{
    GeDepthBuf *d = (v->depth_frame != 0U) ? geDepthFind(c, ge->regs[GE_CMD_ZBP] & PSP_VRAM_MASK) : NULL;
    if (d == NULL)
        return 0;

    /* Stencil only reaches memory when its scene ends */
    if (c->in_scene && c->cur_depth == d)
        geVfbEndSceneSubmit(c);

    uint32_t depth_bytes = ge_align_up(d->w * d->h * (uint32_t)sizeof(float),
                                       SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT);
    if (sceGxmTextureInitTiled(out_tex, (const uint8_t *)d->mem + depth_bytes,
                               SCE_GXM_TEXTURE_FORMAT_U8_RRRR, d->w, d->h, 1U) < 0)
        return 0;
    set_point_clamp(out_tex);

    d->last_frame       = c->frame_no;
    out_rtt_uv_scale[0] = (float)(w * GE_SCALE_FACTOR) / (float)d->w;
    out_rtt_uv_scale[1] = (float)(h * GE_SCALE_FACTOR) / (float)d->h;
    return 1;
}

/*
 * Sample one 8-bit channel of an RGBA8888 render target as palette indices (T32). The same
 * game grades its finished picture like this, once per colour channel. Dragon Ball Z Tenkaichi
 * Tag Team numbers its characters in the stencil and finds their outlines from that.
 */
static int resolve_indexed_target(GxmGeCtx *c, GeState *ge, uint32_t tbp, uint32_t tbw,
                                  uint32_t w, uint32_t h,
                                  SceGxmTexture *out_tex, float out_rtt_uv_scale[2])
{
    if (((ge->regs[GE_CMD_CLUT] >> 2) & 7U) != 0U)
        return 0;   /* bits of two channels */

    GeVfb *v = geVfbFindTexture(c, tbp, tbw, w, h);
    if (v == NULL || v->psp_fmt != GE_PSM_8888 || !bind_palette_texture(c, ge))
        return 0;

    c->bound_tex_lookup = GE_FVK_INDEX;
    if (((ge->regs[GE_CMD_CLUT] >> 5) & 3U) == 3U &&
        stencil_texture(c, ge, v, w, h, out_tex, out_rtt_uv_scale))
        return 1;

    *out_tex = *geVfbTexture(c, v);
    if (v->is_tiled)
        set_point_clamp(out_tex);
    out_rtt_uv_scale[0] = (float)w / (float)v->psp_w;
    out_rtt_uv_scale[1] = (float)h / (float)v->psp_h;
    return 1;
}

/*
 * Sample a 16-bit render target as palette indices (T16). Dragon Ball Z Tenkaichi Tag Team draws
 * its outlines from a 5650 picture that way, and its shadows from single bits of a 4444 one.
 */
static int resolve_indexed16_target(GxmGeCtx *c, GeState *ge, uint32_t tbp, uint32_t tbw,
                                    uint32_t w, uint32_t h,
                                    SceGxmTexture *out_tex, float out_rtt_uv_scale[2])
{
    GeVfb *v = geVfbFindTexture(c, tbp, tbw, w, h);
    if (v == NULL || !v->has_ever_drawn)
        return 0;

    /* The alpha bits of 4444 are in the stencil, and nothing was seen to look at them here */
    uint32_t clut = ge->regs[GE_CMD_CLUT];
    uint32_t bits = ((clut >> 8) & 0xFFU) << ((clut >> 2) & 0x1FU);
    if (v->psp_fmt != GE_PSM_5650 && (v->psp_fmt != GE_PSM_4444 || (bits & 0xF000U) != 0U))
        return 0;

    if (w <= GE_LOOKUP_SIZE && h <= GE_LOOKUP_SIZE && w <= v->psp_w && h <= v->psp_h) {
        uint32_t pal[256];
        read_palette(c, ge, pal);
        const SceGxmTexture *pic = geVfbLookupPicture(c, v, w, h, clut, pal);
        if (pic != NULL) {
            *out_tex = *pic;
            apply_psp_sampler(out_tex, ge, 0);
            return 1;
        }
    }
    if (!bind_palette_texture(c, ge))
        return 0;

    *out_tex = *geVfbTexture(c, v);
    if (v->is_tiled)
        set_point_clamp(out_tex);
    else
        sceGxmTextureSetMagFilter(out_tex, SCE_GXM_TEXTURE_FILTER_POINT);
    out_rtt_uv_scale[0]  = (float)w / (float)v->psp_w;
    out_rtt_uv_scale[1]  = (float)h / (float)v->psp_h;
    c->bound_tex_lookup  = GE_FVK_INDEX16;
    c->bound_tex_is_4444 = (v->psp_fmt == GE_PSM_4444);
    c->bound_tex_area[0] = (w < v->psp_w) ? w * v->scale : v->gxm_w;
    c->bound_tex_area[1] = (h < v->psp_h) ? h * v->scale : v->gxm_h;
    c->bound_tex_area[2] = v->gxm_w;
    c->bound_tex_area[3] = v->gxm_h;
    return 1;
}

void geTexCacheResolve(GxmGeCtx *c, GeState *ge, SceGxmTexture *out_tex,
                       uint32_t *out_tex_w, uint32_t *out_tex_h,
                       float out_rtt_uv_scale[2])
{
    *out_tex            = c->dummy_tex;
    c->bound_tex_min_alpha = 0U;
    c->bound_tex_lookup = 0U;
    out_rtt_uv_scale[0] = 1.0f;
    out_rtt_uv_scale[1] = 1.0f;

    /* PSP TBP ignores low 4 bits; TBW is an 11-bit field (0..1024) */
    uint32_t tbp = (ge->regs[GE_CMD_TBP0] & 0x00FFFFF0U)
                 | ((ge->regs[GE_CMD_TBW0] & 0x00FF0000U) << 8);
    uint32_t tbw = ge->regs[GE_CMD_TBW0] & 0x7FFU;
    uint32_t ts0 = ge->regs[GE_CMD_TSIZE0];
    uint32_t w   = 1U << (ts0 & 0xFU);
    uint32_t h   = 1U << ((ts0 >> 8) & 0xFU);
    uint32_t psm = ge->regs[GE_CMD_TPSM] & 0xFU;
    uint32_t swz = ge->regs[GE_CMD_TMODE] & 1U;

    if (w > 512U) w = 512U;
    if (h > 512U) h = 512U;

    *out_tex_w = w;
    *out_tex_h = h;

    uint32_t is_dxt  = (psm >= GE_PSM_DXT1 && psm <= GE_PSM_DXT5) ? 1U : 0U;
    uint32_t eff_swz = (is_dxt || tbw == 0U) ? 0U : swz;

    /* 1. Render-To-Texture (VRAM) fast path -> sample native 2x VFB directly!
     *    Only linear direct-color formats can be hardware-rendered VFBs. */
    int is_vram_tex = ge_is_psp_vram(tbp) ? 1 : 0;
    if (is_vram_tex && !eff_swz && !is_dxt && psm <= GE_PSM_8888) {
        GeVfb *rtt = geVfbFindTexture(c, tbp, tbw, w, h);
        if (rtt != NULL) {
            SceGxmTexture t = *geVfbTexture(c, rtt);
            apply_psp_sampler(&t, ge, !rtt->is_tiled);
            *out_tex            = t;
            out_rtt_uv_scale[0] = (float)w / (float)rtt->psp_w;
            out_rtt_uv_scale[1] = (float)h / (float)rtt->psp_h;
            return;
        }
    }

    /* 1b. A piece of the screen the game copied to RAM, still on the GPU */
    if (!is_vram_tex && !eff_swz && !is_dxt && psm <= GE_PSM_8888) {
        const GeRamCopy *r = geRamCopyUse(c, tbp, tbw, psm, 1);
        if (r != NULL) {
            SceGxmTexture t = r->tex;
            apply_psp_sampler(&t, ge, 0);
            *out_tex            = t;
            out_rtt_uv_scale[0] = (float)(w * r->scale) / (float)r->gxm_w;
            out_rtt_uv_scale[1] = (float)(h * r->scale) / (float)r->gxm_h;
            return;
        }
    }

    /* 1c. eDRAM from 0x04600000 on mirrors the depth buffer in linear order */
    if (is_vram_tex && psm == GE_PSM_T16 && (tbp & 0x00600000U) == 0x00600000U &&
        resolve_depth_texture(c, ge, tbp & PSP_VRAM_MASK, w, h, out_tex, out_rtt_uv_scale))
        return;

    if (is_vram_tex && psm == GE_PSM_T32 && !eff_swz &&
        resolve_indexed_target(c, ge, tbp, tbw, w, h, out_tex, out_rtt_uv_scale))
        return;

    if (is_vram_tex && psm == GE_PSM_T16 && !eff_swz &&
        resolve_indexed16_target(c, ge, tbp, tbw, w, h, out_tex, out_rtt_uv_scale))
        return;

    uint32_t bpp        = psm_bits_per_pixel(psm);
    uint32_t eff_tbw    = (tbw == 0U) ? w : tbw;
    uint32_t src_stride = (tbw == 0U) ? 0U : ((tbw * bpp) >> 3);
    uint32_t row_bytes  = (eff_tbw * bpp) >> 3;
    if (row_bytes == 0U)
        row_bytes = 1U;

    uint32_t src_bytes;
    if (tbw == 0U) {
        src_bytes = row_bytes;  /* 1D row-repeat texture: only row 0 exists! */
    } else if (is_dxt) {
        uint32_t sbw  = (tbw + 3U) >> 2;
        uint32_t bh   = (h + 3U) >> 2;
        uint32_t blkb = (psm == GE_PSM_DXT1) ? 8U : 16U;
        if (sbw == 0U) sbw = 1U;
        if (bh  == 0U) bh  = 1U;
        src_bytes = sbw * bh * blkb;
    } else if (eff_swz) {
        uint32_t swz_row_blk = (src_stride >> 4) ? (src_stride >> 4) : 1U;
        src_bytes = ((h + 7U) >> 3) * swz_row_blk * 128U;
    } else {
        src_bytes = src_stride * h;
    }

    /* Pull any Allegrex DMAC/CPU eDRAM dirty bits into our local bounce validity */
    uint32_t vram_pages_dirty = 0U;
    if (is_vram_tex) {
        uint32_t pm = vram_page_mask_for(tbp, src_bytes);
        if (c->shm && (c->shm->vram_dirty_mask & pm) != 0U) {
            uint32_t dm = c->shm->vram_dirty_mask;
            c->shm->vram_dirty_mask = dm & ~pm;
            geVramBounceInvalidatePages(c, dm);
            vram_pages_dirty = 1U;
        }
    }

    uint32_t cur_epoch       = (c->sub_exec_targets != NULL) ? c->sub_exec_mem_epoch : c->mem_epoch;
    uint32_t need_baked_clut = (psm >= GE_PSM_T4 && psm <= GE_PSM_T32);
    uint32_t c_hash          = need_baked_clut
                             ? (ge->clut_hash ^ (ge->regs[GE_CMD_CLUT] * 2654435761U))
                             : 0U;
    uint32_t tflt            = ge->regs[GE_CMD_TFILTER];
    uint32_t twrap           = ge->regs[GE_CMD_TWRAP];
    int      clamp_both      = ((twrap & 1U) != 0) && (((twrap >> 8) & 1U) != 0);

    /* 1b. O(1) last-bound texture fast path (also skips redundant same-epoch TFLUSH!) */
    int is_vram_lin = (is_vram_tex && !eff_swz);
    int is_ram_lin  = (!is_vram_tex && !eff_swz);
    if (!vram_pages_dirty &&
        !is_vram_lin &&
        c->last_tex_valid &&
        c->last_tex_entry != NULL &&
        c->last_tex_entry->in_use &&
        c->last_tex_tbp   == tbp &&
        c->last_tex_tbw   == tbw &&
        c->last_tex_ts0   == ts0 &&
        c->last_tex_psm   == psm &&
        c->last_tex_swz   == eff_swz &&
        c->last_tex_chash == c_hash &&
        c->last_tex_flt   == tflt &&
        c->last_tex_wrap  == twrap) {
        GeTexEntry *le = c->last_tex_entry;
        /* Unswizzled Main RAM atlases (e.g. Miku font atlas) may mutate across list epochs without TFLUSH */
        int lin_epoch_ok = (!is_ram_lin || le->last_val_epoch == cur_epoch);
        int fgen_ok      = lin_epoch_ok &&
                           ((c->last_tex_fgen == ge->tex_flush_gen) ||
                            (is_vram_tex && eff_swz) ||
                            (!le->is_dynamic &&
                             (le->last_val_epoch == cur_epoch ||
                              (eff_swz && le->stable_frames >= 3U && le->last_val_frame == c->frame_no))));
        if (fgen_ok) {
            le->flush_gen    = ge->tex_flush_gen;
            c->last_tex_fgen = ge->tex_flush_gen;
            *out_tex            = c->last_tex_gxm;
            c->bound_tex_min_alpha = le->min_alpha;
            return;
        }
    }

    /* 2. 32-set x 8-way set-associative O(1) texture cache lookup
     *    Checked BEFORE gePspDataPtr so cached eDRAM textures avoid bounces! */
    uint32_t set_idx  = (((tbp >> 4) * 2654435761U) ^ (ts0 * 40503U) ^ c_hash) >> (32U - GE_TEX_SET_BITS);
    uint32_t set_base = (set_idx & (GE_TEX_SET_COUNT - 1U)) * GE_TEX_SET_WAYS;
    uint32_t pick     = set_base;
    uint32_t oldest   = 0xFFFFFFFFU;
    GeTexEntry *hit   = NULL;

    const uint8_t *src         = NULL;
    uint32_t       ram_avail   = 0U;
    int            was_dynamic = 0;

    /* First only the entry whose tag fits: each one looked at costs a trip to main memory */
    uint32_t tag   = ((tbp * 2654435761U) ^ (ts0 * 40503U) ^ c_hash ^ (tbw << 20) ^ (psm << 8) ^ eff_swz) | 1U;
    uint32_t first = GE_TEX_SET_WAYS;
    for (uint32_t way = 0; way < GE_TEX_SET_WAYS && first == GE_TEX_SET_WAYS; ++way) {
        if (c->tex_tags[set_base + way] == tag)
            first = way;
    }

    /* Then all of them, unless that was it */
    uint32_t last = first + 1U;
    if (first == GE_TEX_SET_WAYS) {
        first = 0U;
        last  = GE_TEX_SET_WAYS;
    }

search_ways:
    for (uint32_t way = first; way < last; ++way) {
        uint32_t    i = set_base + way;
        GeTexEntry *e = &c->tex_entries[i];
        if (e->in_use && e->tbp == tbp && e->tbw == tbw &&
            e->w == w && e->h == h && e->psm == psm &&
            e->swizzled == eff_swz && e->clut_hash == c_hash &&
            (!e->is_strided || clamp_both)) {
            int vram_lin_recheck = (is_vram_lin && e->last_val_frame != c->frame_no);
            int ram_lin_recheck  = (is_ram_lin  && e->last_val_epoch != cur_epoch);
            if (!vram_pages_dirty && !vram_lin_recheck && !ram_lin_recheck &&
                e->flush_gen == ge->tex_flush_gen) {
                hit = e;
                break;
            }
            /*
             * Hardware-faithful TFLUSH validation policy:
             *   - Swizzled eDRAM textures are only re-bounced when DMAC/XSTART
             *     dirties their pages.
             *   - Unswizzled eDRAM textures (CPU canvases & dynamic T4/T8 glyph
             *     atlases) re-bounce & re-hash on TFLUSH across mem_epochs (skipping
             *     re-bounce for pages authored locally in vram_shadow by GE XSTART!).
             *   - Unswizzled Main RAM textures (dynamic font atlases updated without
             *     TFLUSH across display lists) re-hash whenever cur_epoch advances.
             *   - Static swizzled main-RAM textures cannot change within the same
             *     mem_epoch, and proven static ones (>=3 frames) re-hash once/frame.
             */
            if (!vram_pages_dirty && is_vram_tex) {
                if (eff_swz) {
                    e->flush_gen      = ge->tex_flush_gen;
                    e->last_val_frame = c->frame_no;
                    e->last_val_epoch = cur_epoch;
                    hit = e;
                    break;
                }
                if (!e->is_dynamic && e->last_val_epoch == cur_epoch &&
                    e->last_val_frame == c->frame_no) {
                    e->flush_gen = ge->tex_flush_gen;
                    hit = e;
                    break;
                }
                uint32_t pm = vram_page_mask_for(tbp, src_bytes) & ~c->vram_xstart_pages;
                if (pm != 0U) {
                    geVramBounceInvalidatePages(c, pm);
                    c->vram_bounced_this_frame |= pm;
                }
            } else if (!vram_pages_dirty && !is_vram_tex && !ram_lin_recheck &&
                       (!e->is_dynamic || (eff_swz && e->last_val_epoch == cur_epoch)) &&
                       (e->last_val_epoch == cur_epoch ||
                        (eff_swz && e->stable_frames >= 3U && e->last_val_frame == c->frame_no))) {
                e->flush_gen = ge->tex_flush_gen;
                hit = e;
                break;
            }
            /* TFLUSH or dirty eDRAM page: fetch live bytes & compare content hash */
            if (!src)
                src = (const uint8_t *)gePspTexPtr(c, tbp, src_bytes, &ram_avail);
            if (!src || ram_avail == 0U)
                return;
            uint32_t hlen = (src_bytes < ram_avail) ? src_bytes : ram_avail;
            if (tex_content_same(e, src, hlen, eff_swz, c->frame_no)) {
                if (e->last_val_frame != c->frame_no && e->stable_frames < 60U)
                    e->stable_frames++;
                e->flush_gen      = ge->tex_flush_gen;
                e->last_val_frame = c->frame_no;
                e->last_val_epoch = cur_epoch;
                hit = e;
                break;
            }
            /* Content mutated in-place: demote out of zero-copy to LPDDR pool! */
            was_dynamic = 1;
            if (!is_vram_tex)
                c->dyn_ram_tex_frame = c->frame_no + 1U;
            pick        = i;
            oldest      = 0;
            if (c->last_tex_entry == e) {
                c->last_tex_valid = 0;
                c->last_tex_entry = NULL;
            }
            e->in_use   = 0;
            break;
        }
        if (!e->in_use && oldest != 0U) {
            pick   = i;
            oldest = 0U;
        } else if (e->in_use && e->last_use < oldest) {
            oldest = e->last_use;
            pick   = i;
        }
    }

    if (hit == NULL && was_dynamic == 0 && last - first < GE_TEX_SET_WAYS) {
        first = 0U;
        last  = GE_TEX_SET_WAYS;
        goto search_ways;
    }

    if (hit != NULL) {
        hit->last_use   = ++c->tex_lru;
        SceGxmTexture t = hit->tex;
        apply_psp_sampler(&t, ge, hit->is_strided);
        *out_tex          = t;
        c->bound_tex_min_alpha = hit->min_alpha;
        c->last_tex_valid = 1;
        c->last_tex_entry = hit;
        c->last_tex_tbp   = tbp;
        c->last_tex_tbw   = tbw;
        c->last_tex_ts0   = ts0;
        c->last_tex_psm   = psm;
        c->last_tex_swz   = eff_swz;
        c->last_tex_chash = c_hash;
        c->last_tex_fgen  = ge->tex_flush_gen;
        c->last_tex_flt   = tflt;
        c->last_tex_wrap  = twrap;
        c->last_tex_w     = w;
        c->last_tex_h     = h;
        c->last_tex_gxm   = t;
        return;
    }

    /* 3. Cache miss -> fetch live source pointer (fresh bounce once/frame for new eDRAM tex) */
    if (is_vram_tex && !src) {
        uint32_t pm    = vram_page_mask_for(tbp, src_bytes);
        uint32_t stale = pm & ~c->vram_bounced_this_frame & ~c->vram_xstart_pages;
        if (stale != 0U) {
            geVramBounceInvalidatePages(c, stale);
            c->vram_bounced_this_frame |= stale;
        }
    }
    if (!src)
        src = (const uint8_t *)gePspTexPtr(c, tbp, src_bytes, &ram_avail);
    if (!src || ram_avail == 0U)
        return;

    uint32_t avail_bytes = (src_bytes <= ram_avail) ? src_bytes : ram_avail;

    GeTexEntry *e = &c->tex_entries[pick];
    if (c->last_tex_entry == e) {
        c->last_tex_valid = 0;
        c->last_tex_entry = NULL;
    }
    if (e->tbp == tbp && e->is_dynamic)
        was_dynamic = 1;
    sceClibMemset(e, 0, sizeof(*e));
    c->tex_tags[pick] = tag;

    uint32_t dst_st  = ge_align_up(w, 8U);
    uint32_t valid_w = (eff_tbw < w) ? eff_tbw : w;

    /* 3a. Zero-copy direct from GPU-mapped uncached PSP RAM (0x70000000) for static unswizzled direct color */
    if (!was_dynamic && !is_vram_tex && !ge_is_psp_spad(tbp) && !eff_swz && tbw >= w &&
        psm <= GE_PSM_8888 && ((uintptr_t)src & 3U) == 0U && w >= 8U &&
        src_bytes <= ram_avail) {
        const void *gpu_src = ge_psp_ram_ptr(tbp);
        SceGxmTextureFormat gfmt = direct_gxm_fmt(psm);
        int ok = -1;
        int is_strided = 0;

        if (gpu_src != NULL) {
            if (tbw == dst_st) {
                ok = sceGxmTextureInitLinear(&e->tex, gpu_src, gfmt, w, h, 0);
            } else if (clamp_both && (src_stride & 3U) == 0U) {
                ok = sceGxmTextureInitLinearStrided(&e->tex, gpu_src, gfmt, w, h, src_stride);
                is_strided = 1;
            }
        }

        if (ok == 0) {
            e->in_use       = 1;
            e->zero_copy    = 1;
            e->is_strided   = is_strided;
            e->tbp          = tbp;
            e->tbw          = tbw;
            e->w            = w;
            e->h            = h;
            e->psm          = psm;
            e->swizzled     = eff_swz;
            e->clut_hash    = 0;
            tex_remember_content(e, src, avail_bytes, eff_swz);
            e->flush_gen      = ge->tex_flush_gen;
            e->last_val_frame = c->frame_no;
            e->last_val_epoch = cur_epoch;
            e->stable_frames  = 0U;
            e->last_use       = ++c->tex_lru;

            SceGxmTexture t = e->tex;
            apply_psp_sampler(&t, ge, is_strided);
            *out_tex          = t;
            c->last_tex_valid = 1;
            c->last_tex_entry = e;
            c->last_tex_tbp   = tbp;
            c->last_tex_tbw   = tbw;
            c->last_tex_ts0   = ts0;
            c->last_tex_psm   = psm;
            c->last_tex_swz   = eff_swz;
            c->last_tex_chash = 0;
            c->last_tex_fgen  = ge->tex_flush_gen;
            c->last_tex_flt   = tflt;
            c->last_tex_wrap  = twrap;
            c->last_tex_w     = w;
            c->last_tex_h     = h;
            c->last_tex_gxm   = t;
            return;
        }
    }

    /* 3b. Decode / Deswizzle into LPDDR texture pool */
    c->frame_tex_uploads++;

    /* Burst-copy only if source is uncached (skip when already L1-cached via 0x60000000 or vram_shadow!) */
    const uint8_t *dec_src = src;
    int src_already_cached = (is_vram_tex && c->vram_shadow != NULL) ||
                             (!is_vram_tex && !ge_is_psp_spad(tbp) && c->ram_cached_ok);
    if (!src_already_cached && avail_bytes <= 256U * 1024U) {
        uint8_t *l1 = ensure_tex_scratch(c, avail_bytes);
        if (l1) {
            sceClibMemcpy(l1, src, avail_bytes);
            dec_src = l1;
        }
    }

    /* Compute safe readable row count within avail_bytes */
    uint32_t copy_h = h;
    if (tbw == 0U) {
        copy_h = (avail_bytes >= row_bytes) ? h : 0U;
    } else if (!is_dxt) {
        if (eff_swz) {
            uint32_t swz_row_blk = (src_stride >> 4) ? (src_stride >> 4) : 1U;
            uint32_t max_blk_y   = avail_bytes / (swz_row_blk * 128U);
            uint32_t max_h       = max_blk_y * 8U;
            if (max_h < copy_h) copy_h = max_h;
        } else if (src_stride > 0U) {
            uint32_t max_h = avail_bytes / src_stride;
            if (max_h < copy_h) copy_h = max_h;
        }
    }

    uint32_t pool_off = 0U;
    int      init_rc  = -1;
    uint32_t min_a    = (psm == GE_PSM_5650) ? GE_TEX_SOLID : 0U;

    if (psm <= GE_PSM_8888) {
        uint32_t px_bytes = bpp >> 3;
        uint32_t dst_row  = dst_st * px_bytes;
        uint32_t copy_row = valid_w * px_bytes;
        uint32_t total    = dst_row * h;
        uint8_t *dst      = tex_pool_alloc(c, total, &pool_off);
        if (dst) {
            if (eff_swz) {
                deswizzle_bytes(dst, dst_row, dec_src, src_stride, copy_row, copy_h, h);
            } else {
                for (uint32_t y = 0; y < copy_h; ++y) {
                    uint8_t       *dr = dst + y * dst_row;
                    const uint8_t *sr = dec_src + ((tbw == 0U) ? 0U : (y * src_stride));
                    sceClibMemcpy(dr, sr, copy_row);
                    if (copy_row < dst_row)
                        sceClibMemset(dr + copy_row, 0, dst_row - copy_row);
                }
                if (copy_h < h)
                    sceClibMemset(dst + copy_h * dst_row, 0, (h - copy_h) * dst_row);
            }
            init_rc      = sceGxmTextureInitLinear(&e->tex, dst, direct_gxm_fmt(psm), w, h, 0);
            e->pool_off  = pool_off;
            e->pool_size = total;
        }
    } else if (psm == GE_PSM_T8 || psm == GE_PSM_T4) {
        uint32_t cfmt     = ge->regs[GE_CMD_CLUT] & 0x3U;
        int      is_32    = (cfmt == GE_PSM_8888);
        uint32_t px_bytes = is_32 ? 4U : 2U;
        uint32_t total    = dst_st * h * px_bytes;
        uint8_t *dst      = tex_pool_alloc(c, total, &pool_off);

        if (dst) {
            geClutMaterialize(c, ge);
            uint16_t lut16[256];
            uint32_t lut32[256];
            uint32_t n_ent = (psm == GE_PSM_T4) ? 16U : 256U;
            if (is_32)
                build_clut_lut32(ge, lut32, n_ent);
            else
                build_clut_lut16(ge, lut16, n_ent);
            min_a = lut_min_alpha(cfmt, lut16, lut32, n_ent);

            uint32_t row_blocks = src_stride >> 4;
            if (row_blocks == 0U)
                row_blocks = 1U;

            if (psm == GE_PSM_T8) {
                if (is_32) {
                    uint32_t *d32 = (uint32_t *)dst;
                    uint32_t  row32[512];
                    for (uint32_t y = 0; y < copy_h; ++y) {
                        if (!eff_swz) {
                            const uint8_t *sr = dec_src + ((tbw == 0U) ? 0U : (y * src_stride));
                            for (uint32_t x = 0; x < valid_w; ++x)
                                row32[x] = lut32[sr[x]];
                        } else {
                            const uint8_t *blk_row = dec_src + (y >> 3) * row_blocks * 128U + (y & 7U) * 16U;
                            for (uint32_t x = 0; x < valid_w; ++x)
                                row32[x] = lut32[blk_row[(x >> 4) * 128U + (x & 15U)]];
                        }
                        for (uint32_t x = valid_w; x < dst_st; ++x)
                            row32[x] = 0U;
                        sceClibMemcpy(d32 + y * dst_st, row32, dst_st * 4U);
                    }
                    if (copy_h < h)
                        sceClibMemset(d32 + copy_h * dst_st, 0, (h - copy_h) * dst_st * 4U);
                } else {
                    uint16_t *d16 = (uint16_t *)dst;
                    uint16_t  row16[512];
                    for (uint32_t y = 0; y < copy_h; ++y) {
                        if (!eff_swz) {
                            const uint8_t *sr = dec_src + ((tbw == 0U) ? 0U : (y * src_stride));
                            for (uint32_t x = 0; x < valid_w; ++x)
                                row16[x] = lut16[sr[x]];
                        } else {
                            const uint8_t *blk_row = dec_src + (y >> 3) * row_blocks * 128U + (y & 7U) * 16U;
                            for (uint32_t x = 0; x < valid_w; ++x)
                                row16[x] = lut16[blk_row[(x >> 4) * 128U + (x & 15U)]];
                        }
                        for (uint32_t x = valid_w; x < dst_st; ++x)
                            row16[x] = 0U;
                        sceClibMemcpy(d16 + y * dst_st, row16, dst_st * 2U);
                    }
                    if (copy_h < h)
                        sceClibMemset(d16 + copy_h * dst_st, 0, (h - copy_h) * dst_st * 2U);
                }
            } else {
                /* GE_PSM_T4 */
                if (is_32) {
                    uint32_t *d32 = (uint32_t *)dst;
                    uint32_t  row32[512];
                    for (uint32_t y = 0; y < copy_h; ++y) {
                        if (!eff_swz) {
                            const uint8_t *sr = dec_src + ((tbw == 0U) ? 0U : (y * src_stride));
                            for (uint32_t x = 0; x < valid_w; x += 2U) {
                                uint8_t b = sr[x >> 1];
                                row32[x] = lut32[b & 0x0FU];
                                if (x + 1U < valid_w)
                                    row32[x + 1U] = lut32[b >> 4];
                            }
                        } else {
                            const uint8_t *blk_row = dec_src + (y >> 3) * row_blocks * 128U + (y & 7U) * 16U;
                            for (uint32_t x = 0; x < valid_w; x += 2U) {
                                uint32_t bx = x >> 1;
                                uint8_t  b  = blk_row[(bx >> 4) * 128U + (bx & 15U)];
                                row32[x] = lut32[b & 0x0FU];
                                if (x + 1U < valid_w)
                                    row32[x + 1U] = lut32[b >> 4];
                            }
                        }
                        for (uint32_t x = valid_w; x < dst_st; ++x)
                            row32[x] = 0U;
                        sceClibMemcpy(d32 + y * dst_st, row32, dst_st * 4U);
                    }
                    if (copy_h < h)
                        sceClibMemset(d32 + copy_h * dst_st, 0, (h - copy_h) * dst_st * 4U);
                } else {
                    uint16_t *d16 = (uint16_t *)dst;
                    uint16_t  row16[512];
                    for (uint32_t y = 0; y < copy_h; ++y) {
                        if (!eff_swz) {
                            const uint8_t *sr = dec_src + ((tbw == 0U) ? 0U : (y * src_stride));
                            for (uint32_t x = 0; x < valid_w; x += 2U) {
                                uint8_t b = sr[x >> 1];
                                row16[x] = lut16[b & 0x0FU];
                                if (x + 1U < valid_w)
                                    row16[x + 1U] = lut16[b >> 4];
                            }
                        } else {
                            const uint8_t *blk_row = dec_src + (y >> 3) * row_blocks * 128U + (y & 7U) * 16U;
                            for (uint32_t x = 0; x < valid_w; x += 2U) {
                                uint32_t bx = x >> 1;
                                uint8_t  b  = blk_row[(bx >> 4) * 128U + (bx & 15U)];
                                row16[x] = lut16[b & 0x0FU];
                                if (x + 1U < valid_w)
                                    row16[x + 1U] = lut16[b >> 4];
                            }
                        }
                        for (uint32_t x = valid_w; x < dst_st; ++x)
                            row16[x] = 0U;
                        sceClibMemcpy(d16 + y * dst_st, row16, dst_st * 2U);
                    }
                    if (copy_h < h)
                        sceClibMemset(d16 + copy_h * dst_st, 0, (h - copy_h) * dst_st * 2U);
                }
            }

            init_rc      = sceGxmTextureInitLinear(&e->tex, dst, direct_gxm_fmt(cfmt), w, h, 0);
            e->pool_off  = pool_off;
            e->pool_size = total;
        }
    } else if (psm == GE_PSM_T16 || psm == GE_PSM_T32) {
        uint32_t  total = dst_st * h * 4U;
        uint32_t *dst   = (uint32_t *)tex_pool_alloc(c, total, &pool_off);
        if (dst) {
            geClutMaterialize(c, ge);
            uint32_t reg        = ge->regs[GE_CMD_CLUT];
            uint32_t cfmt       = reg & 0x3U;
            uint32_t shift      = (reg >> 2) & 0x1FU;
            uint32_t mask       = (reg >> 8) & 0xFFU;
            uint32_t off        = ((reg >> 16) & 0x1FU) << 4;
            uint32_t px_b       = (psm == GE_PSM_T16) ? 2U : 4U;
            uint32_t row_blocks = src_stride >> 4;
            if (row_blocks == 0U)
                row_blocks = 1U;

            uint32_t row32[512];
            for (uint32_t y = 0; y < copy_h; ++y) {
                for (uint32_t x = 0; x < valid_w; ++x) {
                    uint32_t raw_idx = 0U;
                    if (!eff_swz) {
                        const uint8_t *p = dec_src + ((tbw == 0U) ? 0U : (y * src_stride)) + x * px_b;
                        raw_idx = (px_b == 2U) ? *(const uint16_t *)p : *(const uint32_t *)p;
                    } else {
                        uint32_t bx = (x * px_b) >> 4;
                        uint32_t ix = (x * px_b) & 15U;
                        const uint8_t *p = dec_src + ((y >> 3) * row_blocks + bx) * 128U + (y & 7U) * 16U + ix;
                        raw_idx = (px_b == 2U) ? *(const uint16_t *)p : *(const uint32_t *)p;
                    }
                    uint32_t ci = ((raw_idx >> shift) & mask) | off;
                    row32[x] = clut_read_entry(ge, cfmt, ci);
                }
                for (uint32_t x = valid_w; x < dst_st; ++x)
                    row32[x] = 0U;
                sceClibMemcpy(dst + y * dst_st, row32, dst_st * 4U);
            }
            if (copy_h < h)
                sceClibMemset(dst + copy_h * dst_st, 0, (h - copy_h) * dst_st * 4U);

            init_rc      = sceGxmTextureInitLinear(&e->tex, dst, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, w, h, 0);
            e->pool_off  = pool_off;
            e->pool_size = total;
        }
    } else if (is_dxt) {
        uint32_t  total = dst_st * h * 4U;
        uint32_t *dst   = (uint32_t *)tex_pool_alloc(c, total, &pool_off);
        if (dst) {
            decode_psp_dxt(dst, dst_st, dec_src, eff_tbw, w, h, avail_bytes, psm);
            init_rc      = sceGxmTextureInitLinear(&e->tex, dst, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, w, h, 0);
            e->pool_off  = pool_off;
            e->pool_size = total;
        }
    }

    if (init_rc != 0)
        return;

    e->in_use       = 1;
    e->zero_copy    = 0;
    e->is_strided   = 0;
    e->is_dynamic   = was_dynamic;
    e->min_alpha    = (copy_h >= h && valid_w >= w) ? min_a : 0U;
    e->tbp          = tbp;
    e->tbw          = tbw;
    e->w            = w;
    e->h            = h;
    e->psm          = psm;
    e->swizzled     = eff_swz;
    e->clut_hash    = c_hash;
    tex_remember_content(e, dec_src, avail_bytes, eff_swz);
    e->flush_gen      = ge->tex_flush_gen;
    e->last_val_frame = c->frame_no;
    e->last_val_epoch = cur_epoch;
    e->stable_frames  = 0U;
    e->last_use       = ++c->tex_lru;

    SceGxmTexture t = e->tex;
    apply_psp_sampler(&t, ge, 0);
    *out_tex          = t;
    c->bound_tex_min_alpha = e->min_alpha;
    c->last_tex_valid = 1;
    c->last_tex_entry = e;
    c->last_tex_tbp   = tbp;
    c->last_tex_tbw   = tbw;
    c->last_tex_ts0   = ts0;
    c->last_tex_psm   = psm;
    c->last_tex_swz   = eff_swz;
    c->last_tex_chash = c_hash;
    c->last_tex_fgen  = ge->tex_flush_gen;
    c->last_tex_flt   = tflt;
    c->last_tex_wrap  = twrap;
    c->last_tex_w     = w;
    c->last_tex_h     = h;
    c->last_tex_gxm   = t;
}
