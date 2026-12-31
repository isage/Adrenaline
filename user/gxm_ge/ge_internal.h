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
 * Internal data structures and helpers for the Vita GXM 960x544 GE Engine.
 */

#ifndef GE_INTERNAL_H
#define GE_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>

#include "gxm_ge.h"
#include "ge_cmds.h"

/* Resolution scale: 2x native PSP (480x272 -> 960x544) */
#define GE_SCALE_FACTOR         2U
#define GE_NATIVE_W             960U
#define GE_NATIVE_H             544U
#define GE_NATIVE_STRIDE        960U

/* VRAM, Scratchpad & RAM address windows (PSP side) */
/*
 * The GE has 28 address bits. Sums of BASE and OFFSET wrap around at that size, and games
 * count on it: Winning Eleven 2014 reaches its players in eDRAM with a negative BASE.
 */
#define GE_ADDR_MASK            0x0FFFFFFFU
#define GE_ADDR_MASK_WORD       0x0FFFFFFCU

#define PSP_SPAD_BASE           0x00010000U
#define PSP_SPAD_END            0x00014000U     /* 16 KiB Scratchpad */
#define PSP_VRAM_BASE           0x04000000U
#define PSP_VRAM_END            0x04800000U
#define PSP_VRAM_MASK           0x001FFFFFU     /* 2 MiB eDRAM */
#define PSP_VRAM_SIZE           0x00200000U
#define PSP_RAM_BASE            0x08000000U
#define PSP_RAM_END             0x0C000000U     /* 64 MiB */

/* Uncached & L1WBWA-cached Vita VAs for PSP RAM & the bounce windows */
#define VITA_PSP_RAM_CACHED     0x60000000U     /* 64 MiB L1WBWA (compatAllocCdramWithHole) */
#define VITA_PSP_RAM_UNCACHED   0x70000000U
#define VITA_PSP_SPAD_BOUNCE    0x73D00000U     /* 16 KiB Scratchpad bounce */
#define VITA_PSP_VRAM_BOUNCE    0x73E00000U     /* 2 MiB eDRAM bounce */

/* Limits */
#define GE_MAX_CALL_DEPTH       32U
#define GE_MAX_VFBS             24U
#define GE_MAX_DEPTH_BUFS       8U
#define GE_TRIM_FRAMES          300     /* depth unused for longer is given back unasked */
#define GE_IDLE_BUFFER_FRAMES   4U      /* unused for longer: given back when memory runs out */
#define GE_MAX_RTS              24U
#define GE_MAX_BLEND_PROGS      256U    /* 32 sets x 8 ways */
#define GE_TEX_SET_BITS         8U  /* GTA: Vice City Stories shows 480 textures at once */
#define GE_TEX_SET_COUNT        (1U << GE_TEX_SET_BITS)
#define GE_TEX_SET_WAYS         8U
#define GE_MAX_TEX_ENTRIES      (GE_TEX_SET_COUNT * GE_TEX_SET_WAYS)
#define GE_MAX_CLUT_ENTRIES     128U
#define GE_SINGLE_FB_US         200000ULL   /* no flip for this long: single screen buffer */
#define GE_PRESENT_BUFS         4U      /* on screen, about to be, finished, being drawn */
#define GE_RING_BUFS            2U      /* Double-buffered geometry rings */

/* Consecutive same-state primitive batching limits */
#define GE_BATCH_MAX_VERTS      4096U
#define GE_BATCH_MAX_IDXS       12288U

/* Quad/Tri-core lockless SPSC vertex-decode workers + async Core 3 GXM submit thread */
#define GE_VJOB_WORKERS         3U      /* Max vertex workers (2 when Core 3 runs GXM submit, 2 on stock 3-core) */
#define GE_VJOB_RING_CAP        512U    /* Power of 2 per worker (32 KiB in USER_RW) */
#define GE_VJOB_RING_MASK       (GE_VJOB_RING_CAP - 1U)
#define GE_VJOB_MAX_BONES       4096U   /* Linear per-frame bone slab (192 KiB; zero mid-frame wrap!) */
#define GE_SUB_RING_CAP         512U    /* power of 2; a 500 draw frame must fit, or the parser stalls */
#define GE_SUB_RING_MASK        (GE_SUB_RING_CAP - 1U)

#define GE_VJOB_FLAG_FLIP       (1U << 12)  /* swap the winding. Jobs keep no index format in VTYPE bits 11..12 */
#define GE_VJOB_FLAG_REV_NRM    (1U << 24)
#define GE_VJOB_FLAG_NEED_NRM   (1U << 25)
#define GE_VJOB_FLAG_UV_ID      (1U << 26)
#define GE_VJOB_FLAG_SRC_RAM    (1U << 27)
#define GE_VJOB_PTYPE_SHIFT     28U     /* bits 28..30: prim_type (0..7) */
#define GE_VJOB_FLAG_INDEXED    (1U << 31)  /* bone_idx[4..7] hold a GeVjobIndices */

enum GeBatchKind {
    GE_BATCH_TRIS   = 0,    /* TRIANGLES, TRIANGLE_STRIP, TRIANGLE_FAN */
    GE_BATCH_RECTS  = 1,    /* RECTANGLES (always CULL_NONE) */
    GE_BATCH_LINES  = 2,    /* LINES, LINE_STRIP */
    GE_BATCH_POINTS = 3,    /* POINTS */
};

/* Specialized vertex programs (identical TEXCOORD0/1/2 varying layout) */
enum GeVertProg {
    GE_VP_THROUGH    = 0,   /* parallel: 2D through-mode */
    GE_VP_3D_UNLIT   = 1,   /* parallel: 3D unlit (tmap=0) */
    GE_VP_3D_LIT_DIR = 2,   /* parallel: 3D directional-lit (tmap=0, brefs=0) */
    GE_VP_3D_LIT     = 3,   /* full fallback: point/spot lights or texgen (tmap=1/2) */
    GE_VP_POINT      = 4,   /* parallel: outputs PSIZE */
    GE_VP_COUNT      = 5,
};

/* Specialized fragment programs */
enum GeFragProg {
    GE_FP_UNTEX        = 0, /* 19.50 cyc parallel: TME=0 */
    GE_FP_TEX_FAST     = 1, /* 28.75 cyc parallel: non-dep tex2D, MODULATE/REPLACE */
    GE_FP_TEX_GEN      = 2, /* 37.75 cyc parallel: all 5 TFUNCs / projective UV */
    GE_FP_BLEND_AT     = 3, /* 105 cyc parallel: non-dep tex2D, zero-discard blended AT/CT */
    GE_FP_DISCARD_FAST = 4, /* fast non-dep tex2D, tr=0 float-range cutout discard */
    GE_FP_DISCARD      = 5, /* full fallback cutout discard (CTEST / masked ATEST / tmap=1) */
    GE_FP_NATIVE       = 6, /* __nativecolor DECLARED: FIXA/B, 2*A, ABS, LOP, bitmask */
    GE_FP_COUNT        = 7,
};

/*
 * Copy of a render target, for draws whose texture is the picture they draw into. MotorStorm:
 * Arctic Edge squeezes its picture in place, strip by strip: every strip has to see pixels as
 * they were before, but SGX543 finishes tiles in any order. Rectangles are in PSP pixels.
 */
typedef struct {
    float x0, y0, x1, y1;
} GeRectF;

typedef struct {
    SceUID             uid;
    void              *mem;
    uint32_t           gxm_w;
    uint32_t           gxm_h;
    SceGxmColorSurface surf;
    SceGxmTexture      tex;
    uint32_t           vram_off;    /* target it was taken from */
    uint32_t           have_x;      /* copied width / height in PSP pixels */
    uint32_t           have_y;
    int                valid;
    int                active;      /* the current draw reads the copy */
    uint32_t           last_frame;
    GeRectF            dirty;       /* written to the target since */
} GeSelfCopy;

/* Per-state fragment variants of ge_f_var.cg (compiled by compile_shaders.py) */
enum GeFragVarKind {
    GE_FVK_PLAIN   = 0, /* opaque or HW blended */
    GE_FVK_DISCARD = 1, /* ATEST GREATER / GEQUAL cutout */
    GE_FVK_CUTOUT  = 2, /* blended ATEST GREATER / GEQUAL, zero discard */
    GE_FVK_FIX     = 3, /* src * FIXA + dst * gray FIXB */
    GE_FVK_TINT    = 4, /* dst *= RGB FIXB (first half of an RGB FIXB blend) */
    GE_FVK_PREMUL  = 5, /* alpha and 2 * alpha mixed in one blend */
    GE_FVK_DEPTH   = 6, /* depth buffer sampled through a palette */
    GE_FVK_INDEX   = 7, /* one channel of a render target sampled through a palette */
    GE_FVK_ABSDIFF = 8, /* |src - dst|, reads the colour register itself */
    GE_FVK_CTEST   = 9, /* CTEST EQUAL / NOTEQUAL cutout, all colour bits */
    GE_FVK_EXACT   = 10,    /* MODULATE in whole numbers, cut off like the PSP does */
    GE_FVK_INDEX16 = 11,    /* a whole 16-bit render target sampled through a palette */
    GE_FVK_EDGES   = 12,    /* GE_FVK_ABSDIFF of a picture that GE_FVK_INDEX looks up */
};

#define GE_FVAR_KEY(kind, tex, repl, tcc, cd2, lvl, asc, ate) \
    (((uint32_t)(kind) & 7U) | (((uint32_t)(kind) >> 3) << 11) | ((uint32_t)(tex) << 3) | ((uint32_t)(repl) << 4) | \
     ((uint32_t)(tcc) << 5) | ((uint32_t)(cd2) << 6) | ((uint32_t)(lvl) << 7) | \
     ((uint32_t)(asc) << 9) | ((uint32_t)(ate) << 10))
#define GE_FVAR_KIND(key)       (((key) & 7U) | ((((key) >> 11) & 1U) << 3))
#define GE_FVAR_KEY_COUNT       4096U
#define GE_FVAR_MAX             192U
#define GE_FVAR_NONE            0xFFFFFFFFU

#define GE_EXTENT_ALL           0xFFFFFFFFU

#define GE_VP_LIT_DIR_VARS      10U     /* (0..4 active lights) x (specular off / on) */
#define GE_VP_TG_SOURCES        6U      /* UV, 4 texture matrix sources, environment map */
#define GE_VP_LIT_CLASSES       4U      /* lighting off, 1, 2 or 4 light slots */
#define GE_VP_LIT_TG_VARS       (GE_VP_TG_SOURCES * GE_VP_LIT_CLASSES)
#define GE_VP_CLIP_THROUGH      GE_VP_LIT_TG_VARS   /* 2D twin, after the lit ones */
#define GE_VP_CLIP_VARS         (GE_VP_LIT_TG_VARS + 1U)

/* Dynamic double-buffered geometry rings (2 x (3 MiB verts + 1 MiB indices)) */
#define GE_VTX_RING_SIZE        (3U * 1024U * 1024U)
#define GE_IDX_RING_SIZE        (1U * 1024U * 1024U)

/* Texture cache LPDDR slab (16 MiB in USER_RW_UNCACHE, mapped to SGX) */
/* Separate blocks: after loading a state from the menu no 16 MiB gap is left in one piece */
#define GE_TEX_BLOCK_SIZE       (4U * 1024U * 1024U)
#define GE_TEX_BLOCKS           3U
#define GE_TEX_CDRAM_BLOCKS     1U      /* leaves room there for the screen-size targets */
/* Old textures make room for new ones region by region */
#define GE_TEX_REGION_SIZE      (1024U * 1024U)
#define GE_TEX_REGIONS          (GE_TEX_BLOCKS * (GE_TEX_BLOCK_SIZE / GE_TEX_REGION_SIZE))

/* 32-byte cache-line-aligned unified GPU vertex (exact Cortex-A9 WC burst; F16 normal unpacked in SGX HW) */
typedef struct {
    float    pos[3];    /* offset  0..11 (12 B) */
    uint32_t col;       /* offset 12..15 ( 4 B): ABGR8888 (R in low byte -> U8N RGBA in GXM) */
    float    uv[2];     /* offset 16..23 ( 8 B) */
    uint16_t nrm[4];    /* offset 24..31 ( 8 B): IEEE-754 F16x3 normal + pad */
} GeVertex;

_Static_assert(sizeof(GeVertex) == 32U, "GeVertex must be 32 bytes");

/* 16-byte clear vertex for ge_clear_v */
typedef struct {
    float    pos[3];
    uint32_t col;
} GeClearVertex;

/* 16-byte blit vertex for ge_blit_v */
typedef struct {
    float pos[2];
    float uv[2];
} GeBlitVertex;

/* Decoded PSP VTYPE attribute layout (cached across same-VTYPE draws) */
typedef struct {
    uint32_t tex_fmt;
    uint32_t col_fmt;
    uint32_t nrm_fmt;
    uint32_t pos_fmt;
    uint32_t wgt_fmt;
    uint32_t idx_fmt;
    uint32_t wgt_cnt;
    uint32_t mrp_cnt;
    uint32_t through;

    uint32_t off_tex;
    uint32_t off_col;
    uint32_t off_nrm;
    uint32_t off_pos;
    uint32_t stride;
    uint32_t vtx_step;      /* stride * mrp_cnt */
    uint32_t need_bmask;    /* (1U << wgt_cnt) - 1U when skinned & !through, else 0 */
    uint32_t bkey_hi;       /* (through<<2) | (has_vcol<<3) | (has_valpha<<4) */
} GeVtypeLayout;

/* 2-way set-associative CLUT hash cache (128 sets x 2 ways = 4 KiB; cross-frame eDRAM, per-epoch RAM) */
#define GE_CLUT_SRC_SETS        128U
#define GE_CLUT_SRC_CACHE_SZ    (GE_CLUT_SRC_SETS * 2U)

/* Lazy dirty-register undo log capacity (avoids flushing on epilogue/prologue A->B->A toggles!) */
#define GE_BATCH_DIRTY_MAX  32U

typedef struct {
    uint8_t  op;
    uint8_t  pad[3];
    uint32_t saved;
} GeBatchDirtyReg;

/* Unified 16-byte software/hardware CALL frame (single L1 cache line per CALL/RET!) */
typedef struct {
    uint32_t        ret_pc;
    uint32_t        offset_addr;
    const uint32_t *ptr;
    const uint32_t *end;
} GeCallFrame;

typedef struct {
    uint32_t cbp;
    uint32_t blocks;
    uint32_t epoch;
    uint32_t hash;
} GeClutSrcEntry;

/* Complete PSP GE hardware register + matrix + call-stack state (hot scalars packed right after regs[]) */
typedef struct {
    uint32_t regs[256];

    /* Hot DL & vertex scalars (offset 1024..1280: 1-cycle [ge, #imm] loads/stores!) */
    uint32_t      base;         /* shifted left by 8 (bits 27..24) */
    uint32_t      offset_addr;
    uint32_t      vaddr;
    uint32_t      iaddr;
    uint32_t      cached_vjob_flags;    /* precomputed REV_NRM | NEED_NRM | UV_ID_BASE */
    uint32_t      cached_def_col;       /* precomputed (AMA << 24) | AMC */
    uint32_t      cached_vtype;
    uint32_t      cached_prim_strip_vtf;    /* precomputed TRIANGLE_STRIP RAM vtype_flags (1 load!) */
    GeVtypeLayout cached_vlayout;
    uint32_t      bone_idx;
    uint32_t      bone_dirty_mask;
    uint32_t      bone_in_vjob_mask;    /* bits 0..7: latest bone[b] lives directly in vjob_bones[bone_pub_slot[b]] */
    uint16_t      bone_pub_slot[8];
    uint32_t      call_depth;
    uint32_t      call_epoch;       /* mem_epoch when call_frames[].ptr/end were captured */
    int           uv_id;
    float         uscale;
    float         vscale;
    float         uoffset;
    float         voffset;
    int           bbox_result;
    uint32_t      world_idx;
    uint32_t      view_idx;
    uint32_t      proj_idx;
    uint32_t      tgen_idx;
    int           world_view_dirty;
    int           mvp_dirty;

    /* Unified 16-byte CALL/RET stack (512 B, right inside [ge, #imm] range!) */
    GeCallFrame   call_frames[GE_MAX_CALL_DEPTH];
    uint32_t      call_saved_base[GE_MAX_CALL_DEPTH];   /* only for rare GE_SIG_CALL/RET */

    /* Matrices (PSP column-major layout matching sceGeGetMtx) */
    float    bone[8][12];
    float    bone_pad;      /* 1-float guard so NEON vld1q_f32(&bone[7][9]) stays in-bounds */
    float    world[12];
    float    view[12];
    float    proj[16];
    float    tgen[12];
    float    world_view[16];
    float    mvp[16];

    /* Morph weights */
    float    morph[8];

    /* Cached view-space lighting, material, and envmap uniforms */
    int      light_cache_dirty;
    int      light_full_dirty;
    int      mat_cache_dirty;
    int      env_cache_dirty;
    uint32_t vuni_mtx_gen;
    uint32_t vuni_reg_gen;
    uint32_t cached_lmask;
    uint32_t cached_lmask_full;
    uint32_t cached_tenv;
    float    cached_mat[5][4]   __attribute__((aligned(16)));   /* ga, ma, me, md, ms */
    float    cached_env_mtx[16] __attribute__((aligned(16)));
    float    cached_lp[16]      __attribute__((aligned(16)));
    float    cached_lamb[16]    __attribute__((aligned(16)));
    float    cached_ldiff[16]   __attribute__((aligned(16)));
    float    cached_lspec[16]   __attribute__((aligned(16)));
    uint16_t cached_lamb_h[16]  __attribute__((aligned(16)));
    uint16_t cached_ldiff_h[16] __attribute__((aligned(16)));
    uint16_t cached_lspec_h[16] __attribute__((aligned(16)));
    float    cached_flp[16]     __attribute__((aligned(16)));
    float    cached_fld[16]     __attribute__((aligned(16)));
    float    cached_fla[16]     __attribute__((aligned(16)));
    float    cached_flamb[16]   __attribute__((aligned(16)));
    float    cached_fldiff[16]  __attribute__((aligned(16)));
    float    cached_flspec[16]  __attribute__((aligned(16)));

    /* CLUT storage (lazy CLOAD + lazy clut_raw copy on texture miss; cross-frame eDRAM hash cache!) */
    uint32_t       clut_blocks;
    uint32_t       clut_hash;
    uint32_t       clut_cbp;
    uint32_t       clut_val_epoch;
    uint32_t       clut_dirty;
    uint32_t       clut_vram_epoch;
    uint32_t       clut_raw_pending;
    uint32_t       clut_pend_load;
    uint32_t       clut_pend_cbp;
    uint32_t       clut_pend_blocks;
    GeClutSrcEntry clut_src_cache[GE_CLUT_SRC_CACHE_SZ];
    uint8_t        clut_raw[4096] __attribute__((aligned(16)));

    /* Active texture flush generation & lazy TFLUSH state */
    uint32_t tex_flush_gen;
    uint32_t tex_flush_pending;
} GeState;

/* Direct default-uniform-buffer slot */
typedef struct {
    const SceGxmProgramParameter *param;
    int32_t  word_off;      /* resourceIndex (>= 0), or -1 if absent */
    uint8_t  is_f16;        /* 1 if F16 vec4 */
    uint8_t  direct;        /* 1 if direct buffer write is valid */
    uint16_t pad;
} GeUniSlot;

/* Cached GXM fragment program entry (keyed by frag_kind + SceGxmBlendInfo) */
typedef struct {
    uint32_t                key;
    uint32_t                var;    /* fragment variant key or GE_FVAR_NONE */
    SceGxmFragmentProgram  *prog;
    uint32_t                last_use;
} GeFragCacheEntry;

/* Uniform slots for each vertex program */
typedef struct {
    GeUniSlot world_view;
    GeUniSlot proj;
    GeUniSlot tex_mtx;
    GeUniSlot screen;
    GeUniSlot clip_x;
    GeUniSlot clip_y;
    GeUniSlot uv_scale_off;
    GeUniSlot flags;
    GeUniSlot fog_params;
    GeUniSlot z_remap;
    GeUniSlot global_amb;
    GeUniSlot mat_ambient;
    GeUniSlot mat_emissive;
    GeUniSlot mat_diffuse;
    GeUniSlot mat_specular;
    GeUniSlot light_pos;
    GeUniSlot light_dir;
    GeUniSlot light_att;
    GeUniSlot light_amb;
    GeUniSlot light_diff;
    GeUniSlot light_spec;
} GeVertUniforms;

/* Uniform slots for each fragment program */
typedef struct {
    GeUniSlot tex_env;
    GeUniSlot modes;
    GeUniSlot alpha_test;
    GeUniSlot alpha_mask;
    GeUniSlot color_test;
    GeUniSlot color_ref;
    GeUniSlot color_step;
    GeUniSlot color_top;
    GeUniSlot fog_color;
    GeUniSlot alpha_scale;
    GeUniSlot blend_mode;
    GeUniSlot fix_a;
    GeUniSlot fix_b;
    GeUniSlot logic_op;
    GeUniSlot logic_mask;
    GeUniSlot pixel_mask;
    GeUniSlot uv_max;
} GeFragUniforms;

/* One lazily registered fragment variant */
typedef struct {
    SceGxmShaderPatcherId id;
    uint8_t               registered;
    uint8_t               failed;
    uint8_t               has_uniforms;
    GeUniSlot             fog_color;
    GeUniSlot             alpha_scale;
    GeUniSlot             alpha_test;
    GeUniSlot             alpha_mask;
    GeUniSlot             fix_a;
    GeUniSlot             fix_b;
} GeFragVariant;

/* All compiled/patched shader objects and cached uniform parameter handles */
/*
 * Vertex layouts the GPU can fetch straight from PSP memory. Used for unlit 3D geometry which
 * stays unchanged for a few frames, like the levels of Crisis Core.
 */
#define GE_RAW_FORMATS          4U
#define GE_RAW_SEEN_SLOTS       1024U
#define GE_RAW_MIN_VERTS        64U
#define GE_RAW_MIN_FRAMES       4U

typedef struct {
    uint32_t vtype;
    uint8_t  stride;
    uint8_t  off_col;
    uint8_t  off_pos;
    uint8_t  uv_u16;    /* else two floats, always at offset 0 */
    uint8_t  pos_s16;   /* else three floats */
} GeRawFormat;

/* One vertex array: how long has it looked the same? */
typedef struct {
    uint32_t vaddr;
    uint32_t vcount;
    uint32_t hash;
    uint32_t last_frame;
    uint32_t frames;
} GeRawSeen;

extern const GeRawFormat g_ge_raw_formats[GE_RAW_FORMATS];

typedef struct {
    SceGxmShaderPatcher    *patcher;
    SceUID                  buf_uid;
    SceUID                  vusse_uid;
    SceUID                  fusse_uid;

    SceGxmShaderPatcherId   vp_id[GE_VP_COUNT];
    SceGxmShaderPatcherId   fp_id[GE_FP_COUNT];
    SceGxmShaderPatcherId   clear_v_id;
    SceGxmShaderPatcherId   clear_f_id;
    SceGxmShaderPatcherId   blit_v_id;
    SceGxmShaderPatcherId   blit_f_id;
    SceGxmShaderPatcherId   lookup_f_id;

    SceGxmVertexProgram    *vp[GE_VP_COUNT];
    SceGxmFragmentProgram  *native_fp;

    /* CMODE clear programs matching PSP (clr_col, clr_stencil) channel masks */
    SceGxmVertexProgram    *clear_vp;
    SceGxmFragmentProgram  *clear_rgba_fp;
    SceGxmFragmentProgram  *clear_rgb_fp;
    SceGxmFragmentProgram  *clear_a_fp;
    SceGxmFragmentProgram  *clear_nocol_fp;

    SceGxmVertexProgram    *blit_vp;
    SceGxmFragmentProgram  *blit_fp;
    SceGxmFragmentProgram  *lookup_fp;
    const SceGxmProgramParameter *l_part;
    const SceGxmProgramParameter *l_steps;
    const SceGxmProgramParameter *l_to_pal;

    GeFragCacheEntry        frag_cache[GE_MAX_BLEND_PROGS];
    uint32_t                frag_lru;
    uint32_t                last_frag_key;
    uint32_t                last_frag_var;
    SceGxmFragmentProgram  *last_frag_prog;

    GeVertUniforms          vu[GE_VP_COUNT];
    GeFragUniforms          fu[GE_FP_COUNT];

    /* Directional-lit vertex programs indexed by (active lights * 2 + specular) */
    SceGxmShaderPatcherId   lit_dir_id[GE_VP_LIT_DIR_VARS];
    SceGxmVertexProgram    *lit_dir_vp[GE_VP_LIT_DIR_VARS];
    GeVertUniforms          lit_dir_vu[GE_VP_LIT_DIR_VARS];
    SceGxmShaderPatcherId   lit_tg_id[GE_VP_LIT_TG_VARS];
    SceGxmVertexProgram    *lit_tg_vp[GE_VP_LIT_TG_VARS];
    GeVertUniforms          lit_tg_vu[GE_VP_LIT_TG_VARS];
    SceGxmShaderPatcherId   clip_id[GE_VP_CLIP_VARS];   /* created on first use */
    SceGxmVertexProgram    *clip_vp[GE_VP_CLIP_VARS];
    SceGxmVertexProgram    *raw_vp[GE_RAW_FORMATS];                     /* 3D unlit, PSP vertices */
    SceGxmVertexProgram    *raw_clip_vp[GE_RAW_FORMATS][GE_VP_CLIP_VARS];
    GeVertUniforms          clip_vu[GE_VP_CLIP_VARS];
    uint32_t                clip_failed;

    /* Fragment variants: key -> (slot + 1), 0 when that combination was not compiled */
    uint8_t                 fvar_slot[GE_FVAR_KEY_COUNT];
    GeFragVariant           fvar[GE_FVAR_MAX];
    const SceGxmProgramParameter *c_screen;
} GeShaderMgr;

/* Pooled SceGxmRenderTarget keyed by (width, height) */
typedef struct {
    int                  in_use;
    uint32_t             w;
    uint32_t             h;
    SceGxmRenderTarget  *rt;
} GeRtEntry;

/*
 * Copy of a screen area that the game put in PSP RAM, kept on the GPU. Naruto Shippuden: Ultimate
 * Ninja Impact draws each shadow into a corner of the screen, copies it out as a texture and
 * puts the corner back: writing it to RAM means waiting for the GPU 4 times per frame.
 *
 * It replaces the data in RAM only while the same copy is made every frame, the GE is seen to
 * use it, and the game leaves that memory alone.
 */
#define GE_RAM_COPIES       4U
#define GE_RAM_COPY_SIZE    256U    /* largest width and height */
#define GE_RAM_COPY_FRAMES  4U      /* how often it is made the slow way first */

typedef struct {
    uint32_t           addr;        /* in PSP RAM, 0 = free */
    uint32_t           stride;
    uint32_t           w;
    uint32_t           h;
    uint32_t           fmt;
    uint32_t           seen;        /* frames in a row that made this copy */
    uint32_t           last_frame;
    uint32_t           used_frame;  /* frame_no + 1 when the GE last read it */
    uint32_t           drawn_frame; /* frame_no + 1 when it was last used as a texture */
    uint32_t           check;       /* what RAM held after the last real copy */
    volatile int       live;        /* the GPU has it, RAM is outdated */

    SceUID             uid;
    void              *mem;
    uint32_t           scale;       /* pixels per PSP pixel, see ram_copy_scale() */
    uint32_t           gxm_w;
    uint32_t           gxm_h;
    SceGxmColorSurface surf;
    SceGxmTexture      tex;
} GeRamCopy;

/*
 * Small part of a 16-bit render target that the game reads through a palette, already looked up.
 * Dragon Ball Z Tenkaichi Tag Team keeps the shadow of each fighter in one bit of a 64x64 picture
 * and lays it over the whole ground: as a normal texture, the GPU smooths and clamps it for free.
 */
#define GE_LOOKUP_PICS      4U
#define GE_LOOKUP_SIZE      128U    /* largest width and height */
#define GE_LOOKUP_PALS      4U      /* palettes per picture: the GPU may still read an older one */

typedef struct {
    uint32_t           vram_off;    /* the render target it comes from */
    uint32_t           w;           /* 0 = free */
    uint32_t           h;
    uint32_t           clut;        /* CLUT register */
    uint32_t           palette[256];
    uint32_t           made_frame;  /* frame_no + 1 */
    uint32_t           made_scene;  /* scene_count of the render target back then */
    uint32_t           used_frame;

    SceUID             uid;
    void              *mem;
    uint32_t           pal_slot;
    SceGxmColorSurface surf;
    SceGxmTexture      tex;
} GeLookupPic;

/* Coplanar tie ranks, indexed by the low bits of the 16-bit PSP depth (see flat_tie_bias) */
#define GE_TIE_SLOTS    1024U
#define GE_TIE_MAX_RANK 192U

/* Pooled Depth/Stencil surface keyed by PSP ZBP offset */
typedef struct {
    int                         in_use;
    uint32_t                    zbp_off;
    uint32_t                    w;
    uint32_t                    h;
    SceUID                      mem_uid;
    void                       *mem;
    SceGxmDepthStencilSurface   surf;
    int                         z_clean_valid;
    float                       z_clean_val;
    uint32_t                    last_frame; /* frame_no of the last scene that used it */
    uint8_t                     tie_rank[GE_TIE_SLOTS];
} GeDepthBuf;

/* Virtual Framebuffer (960x544 display FB or 2x RTT) */
typedef struct {
    int                  in_use;
    uint32_t             vram_off;      /* offset within 2 MiB eDRAM */
    uint32_t             psp_stride;    /* PSP stride in pixels */
    uint32_t             psp_w;         /* logical PSP width (<= 512) */
    uint32_t             psp_h;         /* logical PSP height (<= 512) */
    uint32_t             psp_fmt;       /* GE_PSM_5650..8888 */
    uint32_t             scale;         /* 2 for 2x native, 1 for 1x */
    uint32_t             gxm_w;         /* actual GXM surface width */
    uint32_t             gxm_h;         /* actual GXM surface height */
    uint32_t             gxm_stride;    /* actual GXM stride in pixels */

    SceUID               mem_uid;
    void                *mem;
    int                  in_cdram;
    int                  is_tiled;
    int                  needs_restore_slot;    /* >=0 if zero-copy swapped & needs restore on non-clear draw */
    uint32_t             full_clear_count;      /* fullscreen color clears seen */
    volatile uint32_t   *notif_ptr;         /* per-VFB GPU fragment completion word */
    uint32_t             notif_seq;         /* sequence armed on last scene ended on this VFB */

    SceGxmColorSurface   color_surf;
    SceGxmTexture        tex;
    GeRtEntry           *rt_entry;

    uint32_t             last_draw_frame;
    uint32_t             scene_count;   /* scenes ended on it */
    uint32_t             last_use;
    int                  drawn_this_frame;
    int                  has_ever_drawn;
    int                  dirty_for_present;
    int                  foreign;       /* 0, or how far foreign_write_check() got, see there */
    uint32_t             foreign_frame; /* frame_no of its last check */
    uint32_t             depth_frame;   /* frame_no + 1 when last drawn with depth or stencil */
    uint32_t             sampled_frame; /* frame_no + 1 when last sampled as a texture */
    uint32_t             grown_x;       /* small passes drawn strip by strip got this large, in */
    uint32_t             grown_y;       /* PSP pixels: they start with room for that */
} GeVfb;

/* Every frame checks another eighth of a texture word by word, on top of a sparse hash */
#define GE_TEX_SLICES           8U
#define GE_TEX_SLICE_MAX        (256U * 1024U)

/* Lowest alpha of a texture: 255, or almost (1% off, but common in converted assets) */
#define GE_TEX_SOLID            255U
#define GE_TEX_NEARLY_SOLID     252U

/* Cached decoded texture entry */
typedef struct {
    int            in_use;
    uint32_t       tbp;             /* PSP source address */
    uint32_t       tbw;             /* PSP stride in pixels */
    uint32_t       w;
    uint32_t       h;
    uint32_t       psm;
    uint32_t       swizzled;
    uint32_t       clut_hash;
    uint32_t       content_hash;
    uint32_t       slice_hash[GE_TEX_SLICES];   /* see tex_slice_hash() */
    uint32_t       flush_gen;
    uint32_t       last_val_frame;
    uint32_t       last_val_epoch;
    uint16_t       stable_frames;
    uint32_t       last_use;

    int            zero_copy;       /* points directly into mapped PSP CDRAM */
    int            is_strided;      /* SCE_GXM_TEXTURE_LINEAR_STRIDED (CLAMP only) */
    int            is_paletted;     /* P4/P8 hardware palette */
    int            is_dynamic;      /* observed mutating across TFLUSH -> keep in LPDDR pool */
    uint32_t       pool_off;
    uint32_t       pool_size;

    uint32_t       min_alpha;       /* lowest alpha any texel can have, 0 if not known */

    SceGxmTexture  tex;
} GeTexEntry;

/* Cached 256-entry ABGR8888 hardware palette (for native P4/P8 point textures) */
typedef struct {
    int            in_use;
    uint32_t       hash;
    uint32_t       clut_reg;
    uint32_t       last_use;
    uint32_t      *rgba_mem;        /* 256 * 4 bytes, 64-byte aligned in mapped LPDDR */
} GeClutEntry;

/* Compact structured telemetry (ux0:data/gxm_telemetry.txt, ~3-5 KiB/game) */
#define GE_TELEM_MAX_STATES     48U
#define GE_TELEM_MAX_VTYPES     24U
#define GE_TELEM_MAX_VPS        12U
#define GE_TELEM_MAX_CLEARS     12U
#define GE_TELEM_MAX_FRAMES     5U
#define GE_TELEM_MAX_ANOM       16U

typedef struct {
    uint64_t hash;
    uint32_t count;
    uint32_t total_ic;
    uint8_t  through;
    uint8_t  is_rects;
    uint8_t  tex_en;
    uint8_t  psm;
    uint8_t  swz;
    uint8_t  ate;
    uint8_t  cte;
    uint8_t  abe;
    uint8_t  zte;
    uint8_t  zfunc;
    uint8_t  zmsk;
    uint8_t  bce;
    uint8_t  fface;
    uint8_t  ste;
    uint8_t  lte;
    uint8_t  vp_kind;
    uint8_t  fp_kind;
    uint8_t  pass_type;
    uint8_t  is_2pass;
    uint8_t  fpf;
    uint8_t  alpha_2x;
    uint32_t fbp;
    uint32_t tfunc;
    uint32_t atest;
    uint32_t alpha_reg;
    uint32_t stest;
    uint32_t sop;
    uint32_t pmsk1;
    uint32_t pmsk2;
    uint32_t clut_reg;
    uint32_t ex_tbp;
    uint16_t ex_tw;
    uint16_t ex_th;
    uint32_t ex_vtype;
    uint32_t ex_col;
    float    ex_pos[3];
    float    ex_uv[2];
} GeTelemState;

typedef struct {
    uint32_t vtype;
    uint32_t draws;
    uint32_t verts;
} GeTelemVtype;

typedef struct {
    uint32_t fbp;
    uint32_t zbp;
    uint8_t  fpf;
    uint8_t  through;
    uint16_t minz;
    uint16_t maxz;
    uint16_t clip[4];
    float    zs;
    float    zp;
    float    p10;
    float    p14;
    uint32_t count;
} GeTelemVp;

typedef struct {
    uint32_t cmode;
    uint32_t col;
    uint32_t fbp;
    uint32_t zbp;
    uint16_t z;
    uint16_t clip[4];
} GeTelemClear;

typedef struct {
    char     tag[4];
    uint32_t disp_top;
    uint32_t lists;
    uint32_t draws;
    uint32_t batches;
    uint32_t verts;
    uint32_t splits;
    uint32_t rtts;
    uint32_t xstarts;
    uint32_t tex_uploads;
    uint32_t vram_bounces;
    uint32_t dropped_prims;
    uint32_t split2p;
    uint32_t bbox_calls;
    uint32_t bbox_culled;
    uint32_t parse_us;
    uint32_t vtx_us;
    uint32_t tex_us;
    uint32_t draw_us;
    uint32_t scene_us;
    uint32_t bounce_us;
    uint32_t cb_us;
    uint32_t cache_us;
    uint32_t stall_us;
    uint32_t flush_us;
    uint32_t vjob_busy_us[GE_VJOB_WORKERS];
    uint32_t vjob_wait_us;
    uint32_t refills;
    uint32_t clut_us;
    uint32_t bbox_us;
    uint32_t cmds;
    uint32_t gxm_us;
    uint32_t gxm_wait_us;
    uint32_t fb2e_us;
    uint32_t e2f_us;
    uint32_t f2fb_us;
    uint32_t dt_us;
    int      valid;
} GeTelemFrame;

/* 64-byte cache-aligned SPSC vertex decode job (CL0: header; CL1: bones + optional UV scale/off) */
typedef struct __attribute__((aligned(64))) {
    const uint8_t *src;         /* +0:  cached RAM or vram_shadow source */
    GeVertex      *vdst;        /* +4:  exclusive slice in vtx_pool (WC) */
    uint16_t      *iw;          /* +8:  exclusive slice in idx_pool (WC) */
    uint32_t       vtype_flags; /* +12: [0..23]=VTYPE, [24..27]=flags, [28..30]=ptype */
    uint32_t       def_col;     /* +16: default ABGR8888 vertex color */
    uint32_t       mem_epoch;   /* +20: epoch for worker L1 DCCISW coherence */
    uint16_t       vcount;      /* +24: input primitive vertex count */
    uint16_t       add_verts;   /* +26: output vertex count written to vdst */
    uint16_t       base;        /* +28: batch base vertex index */
    uint16_t       add_idxs;    /* +30: output index count written to iw */
    uint16_t       bone_idx[8]; /* +32..47: slots into c->vjob_bones[0..4095] */
    float          us;          /* +48 */
    float          vs;          /* +52 */
    float          uo;          /* +56 */
    float          vo;          /* +60 */
} GeVjob;

_Static_assert(sizeof(GeVjob) == 64U, "GeVjob must be 64 bytes");

/* Where an indexed job finds its indices. Takes the place of the last four bones */
#define GE_VJOB_INDEXED_BONES   4U

/* Morph weights of a job without bones, stored in their place */
#define GE_VJOB_MORPH_TARGETS   4U

/* Largest indexed draw whose vertices a worker collects */
#define GE_VJOB_GATHER_BYTES    (8U * 1024U)

typedef struct {
    const uint8_t *src;
    uint16_t       first;   /* lowest index: the vertex GeVjob.src points at */
    uint8_t        wide;    /* 16-bit indices */
    uint8_t        gather;  /* 0, or the vertex size: collect the scattered vertices first */
} GeVjobIndices;

_Static_assert(sizeof(GeVjobIndices) == 8U, "GeVjobIndices must fit four bone slots");

/* Compact 128-byte (power-of-2!) per-worker SPSC queue (zero cross-worker cache-line sharing) */
typedef struct __attribute__((aligned(32))) {
    /* Cache line 0 (bytes 0..31): producer-hot pointers & local cursors (read/written ONLY by GE parser) */
    GeVjob           *ring;         /* +0 */
    uint32_t          pad_cl0;      /* +4 */
    uint32_t          local_wr;     /* +8 */
    uint32_t          cached_rd;    /* +12 */
    uint32_t          wc_dirty;     /* +16 */
    SceUID            thid;         /* +20 */
    uint32_t          core_epoch;   /* +24: worker-private */
    volatile uint32_t busy_us;      /* +28: F2/F3 profiling only */
    /* Cache line 1 (bytes 32..63): producer -> consumer write cursor */
    volatile uint32_t write     __attribute__((aligned(32)));
    /* Cache line 2 (bytes 64..95): consumer -> producer read cursor */
    volatile uint32_t read      __attribute__((aligned(32)));
    /* Cache line 3 (bytes 96..127): drain handshake (target watermark + req/ack) */
    volatile uint32_t drain_req    __attribute__((aligned(32)));
    volatile uint32_t drain_target;
    volatile uint32_t l1_flush_req; /* parser asks for the L1 flush described at geL1FlushLocal() */
    uint32_t          pad_drain;
    volatile uint32_t drain_ack;
    volatile uint32_t flushed_rd;   /* rd value already visible after dsb sy on this worker */
    volatile uint32_t l1_dirty;     /* this core may hold PSP Main RAM lines */
    uint32_t          pad_tail;
} GeVjobWorker;

_Static_assert(sizeof(GeVjobWorker) == 128U, "GeVjobWorker must be 128 bytes");

/* Async Core 3 GXM draw submission packet (~1.4 KiB in L2-resident USER_RW ring) */
#define GE_SUB_OP_DRAW          0U
#define GE_SUB_OP_END_SCENE     1U
#define GE_SUB_OP_CLEAR         2U

typedef struct __attribute__((aligned(64))) {
    uint32_t             op;
    const GeVertex      *gpu_v;
    const uint16_t      *gpu_i;
    uint32_t             icount;
    SceGxmPrimitiveType  gxm_prim;
    int                  is_rects;
    int                  through;
    int                  has_vcol;
    int                  has_valpha;
    float                clear_bg_depth;
    uint32_t             mem_epoch;
    uint32_t             vuni_mtx_gen;
    uint32_t             vuni_reg_gen;
    uint32_t             tex_flush_gen;
    uint32_t             clut_hash;
    uint32_t             clut_cbp;
    uint32_t             clut_blocks;
    uint32_t             clut_val_epoch;
    uint32_t             clut_vram_epoch;
    uint32_t             vjob_target[GE_VJOB_WORKERS];
    uint32_t             raw;           /* as batch_raw */
    float                raw_uv[4];
    uint32_t             mtx_copied;
    uint64_t             regs_sent;     /* bit n: regs[4n] to regs[4n + 3] changed since the last packet */
    uint32_t             regs[256];
    float                world[12];
    float                view[12];
    float                proj[16];
    float                tgen[12];
} GeSubPkt;

typedef struct {
    int          capturing_f2;
    int          f2_done;
    uint32_t     frames_logged;
    uint32_t     fop_counts[256];
    uint32_t     op_counts[256];
    GeTelemVtype vtypes[GE_TELEM_MAX_VTYPES];
    uint32_t     vtype_cnt;
    GeTelemVp    vps[GE_TELEM_MAX_VPS];
    uint32_t     vp_cnt;
    GeTelemClear clears[GE_TELEM_MAX_CLEARS];
    uint32_t     clear_cnt;
    GeTelemState states[GE_TELEM_MAX_STATES];
    uint32_t     state_cnt;
    uint32_t     state_overflow;
    GeTelemFrame frames[GE_TELEM_MAX_FRAMES];
    uint32_t     f2_vuni_hits;
    uint32_t     f2_vuni_total;
    uint32_t     f2_funi_hits;
    uint32_t     f2_funi_total;
    uint32_t     f2_call_total;
    uint32_t     f2_call_unique;
    uint32_t     f2_call_repeat;
    uint32_t     f2_call_chained;
    uint32_t     f2_def_chg;
    uint32_t     f2_dirty_chk;
    uint32_t     f2_call_ht[512];
    char         seed_line[256];
    char         boot_line[160];
    char         bench_line[192];
    char         anom[GE_TELEM_MAX_ANOM][128];
    uint32_t     anom_cnt;
} GeTelemCtx;

/* Exact deduplication keys for default uniform buffers */
#define GE_XSTART_SLAB_SIZE     (2U * 1024U * 1024U)
#define GE_XSTART_MAX_OVS       64U

/* Non-blocking eDRAM XSTART vertex overlay span (eliminates 132x/frame worker stalls!) */
typedef struct {
    uint32_t       off;         /* eDRAM start offset (0..2 MiB) */
    uint32_t       end;         /* eDRAM end offset (exclusive) */
    const uint8_t *ptr;         /* live PSP RAM mirror (zero-copy) or xstart_slab copy */
} GeXstartOv;

typedef struct {
    uint32_t vp_kind;
    uint32_t flags_a;
    uint32_t uv_so[4];
    uint32_t scr_wh;
    uint32_t scale_f;
    uint32_t z_mul;
    uint32_t z_add;
    uint32_t fog1;
    uint32_t fog2;
    uint32_t tenv;
    uint32_t mtx_gen;
    uint32_t reg_gen;
    uint32_t clip[6];
} GeVertUniKey;

typedef struct {
    uint32_t fp_kind;
    uint32_t flags_a;
    uint32_t at_packed;
    uint32_t ct_func;
    uint32_t alpha_scale;
    uint32_t fc_reg;
    uint32_t tec_reg;
    uint32_t cref_reg;
    uint32_t cmsk_reg;
    uint32_t uv_max[2];
} GeFragUniKey;

/* Master GXM GE renderer context (hot DL/PRIM fields packed at offset 0..2048 for 1-base-reg ARM!) */
typedef struct {
    /* ---- Ultra-hot DL & handle_prim fields (offset 0..144: single [c, #imm] addressing!) ---- */
    volatile int           running;
    uint8_t               *vtx_pool;        /* active ring pointer = vtx_pool_buf[ring_idx] */
    uint8_t               *idx_pool;        /* active ring pointer = idx_pool_buf[ring_idx] */
    int                    ram_cached_ok;
    uint32_t               ram_cached_base;
    uint32_t               ram_vaddr_bias;      /* ram_cached_base - PSP_RAM_BASE (1-add VA!) */
    uint8_t               *vram_shadow;
    uint32_t               vram_page_valid;
    uint32_t               vram_dynamic_pages;  /* eDRAM pages read as DLs/verts/idxs/CLUTs */
    uint32_t               xov_fast_off;        /* MRU XSTART overlay [off, end) for O(1) PRIM hit */
    uint32_t               xov_fast_end;
    const uint8_t         *xov_fast_ptr;
    uint32_t               xstart_ov_pages;     /* 64 KiB eDRAM pages with uncommitted overlays */
    uint32_t               xstart_ov_cnt;
    uint32_t               mem_epoch;
    int                    batch_active;
    uint32_t               prim_fast_ok;        /* 1 when all hot TRIANGLE_STRIP RAM/batch invariants hold */
    uint32_t               batch_key;       /* Packed (kind | through<<2 | has_vcol<<3 | has_valpha<<4) */
    uint32_t               batch_kind;
    int                    batch_through;
    int                    batch_has_vcol;
    int                    batch_has_valpha;
    uint32_t               batch_raw;           /* GE_RAW_FORMATS table index + 1: the GPU reads PSP vertices */
    const uint8_t         *batch_raw_src;       /* index 0 of a raw batch */
    float                  batch_raw_uv[4];
    int                    batch_self_read; /* the texture is the render target */
    uint32_t               batch_fface;     /* FFACE the open batch is drawn with */
    uint32_t               batch_flip;          /* GE_VJOB_FLAG_FLIP while FFACE differs from it */
    GeVertex              *batch_gpu_v;     /* Direct write-combining ptr into vtx_pool */
    uint16_t              *batch_gpu_i;     /* Direct write-combining ptr into idx_pool */
    uint32_t               batch_vtx_count;
    uint32_t               batch_idx_count;
    uint32_t               batch_dirty_cnt;
    uint8_t                batch_writer;        /* 0=none, 1=vjob workers, 2=Core 2 direct */
    uint8_t                c2_wc_dirty;     /* 1 if Core 2 wrote WC vtx/idx ring since last dsb */
    uint16_t               batch_pad;
    uint32_t               last_flush_op;
    uint32_t               vjob_num_workers;
    uint32_t               vjob_cur_w;
    GeVjobWorker          *vjob_cur_ptr;
    float                (*vjob_bones)[12];
    uint32_t               vjob_bone_head;
    uint32_t               vjob_bone_repub_head;
    volatile int           vjob_active_hint;
    volatile int           vjob_list_active;
    uint32_t               frame_draws;
    uint32_t               frame_verts;
    int                    profile_this_frame;
    GeTelemCtx            *telem;
    GxmGeShared           *shm;

    /* Lazy dirty-register undo log (within [c, #imm] range) */
    uint32_t               batch_dirty_mask[8];
    GeBatchDirtyReg        batch_dirty[GE_BATCH_DIRTY_MAX];

    /* Tri-core lockless SPSC vertex decode workers (64B cache-line aligned, within [c, #imm]!) */
    GeVjobWorker           vjob_w[GE_VJOB_WORKERS];

    /* Active GE register & pipeline state (right after workers so ge = c + small_imm!) */
    GeState                ge;

    /* ---- Warm/Cold Renderer, GPU Pools, Shaders & Telemetry ---- */
    int                    initialized;
    int                    gpu_ready;
    int                    gpu_failed;
    int                    ge_on_core3;
    SceUID                 worker_thid;
    SceKernelLwMutexWork   scene_mtx;
    int                    scene_mtx_init;
    SceKernelLwMutexWork   vram_bounce_mtx;
    int                    vram_bounce_mtx_init;
    volatile int           core0_wants_scene;
    int                    clocks_boosted;

    /* Async Core 3 GXM Submit Thread (CapUnlocker: offloads drw+scn+tex+vjw off Core 2!) */
    SceUID                 sub_thid;
    SceUID                 sub_mem_uid;
    GeSubPkt              *sub_ring;
    GeState               *sub_ge;
    volatile int           sub_active;
    uint32_t               sub_local_wr;
    uint32_t               sub_cached_rd;
    uint32_t               sub_last_mtx_gen;
    uint32_t               sub_sent_regs[256];      /* registers as Core 3 has them after all packets */
    int                    sub_sent_valid;
    uint32_t               sub_core_epoch;
    uint32_t               sub_exec_mem_epoch;
    const uint32_t        *sub_exec_targets;
    volatile uint32_t      dyn_ram_tex_frame;   /* frame_no + 1 when a Main RAM texture last changed in place */
    volatile uint32_t      sub_busy_us;
    volatile uint32_t      sub_wait_us;
    volatile uint32_t      sub_write     __attribute__((aligned(32)));
    volatile uint32_t      sub_read      __attribute__((aligned(32)));
    volatile uint32_t      sub_drain_req __attribute__((aligned(32)));
    volatile uint32_t      sub_drain_ack;
    volatile uint32_t      sub_l1_flush_req;    /* same handshake as GeVjobWorker */
    volatile uint32_t      sub_l1_dirty;

    /* Dedicated immediate SceGxmContext (independent from vita2d) */
    SceGxmContext         *gxm;
    void                  *ctx_host_mem;
    SceUID                 vdm_uid;
    SceUID                 vtx_ring_gxm_uid;
    SceUID                 frag_ring_gxm_uid;
    SceUID                 frag_usse_uid;

    /* Shaders */
    GeShaderMgr            sh;

    /* Double-buffered dynamic geometry ring buffers */
    SceUID                 vtx_pool_uid[GE_RING_BUFS];
    uint8_t               *vtx_pool_buf[GE_RING_BUFS];
    uint32_t               vtx_head;

    SceUID                 idx_pool_uid[GE_RING_BUFS];
    uint8_t               *idx_pool_buf[GE_RING_BUFS];
    uint32_t               idx_head;

    uint32_t               ring_idx;
    volatile uint32_t     *ring_notif_ptr[GE_RING_BUFS];
    uint32_t               ring_notif_val[GE_RING_BUFS];

    /* Pre-filled static 0..65535 identity index buffer */
    SceUID                 id_idx_uid;
    uint16_t              *id_idx_buf;

    /* Scratch decode buffers (CPU-only, L1-cached, reused per draw) */
    GeVertex              *scratch_verts;
    uint32_t               scratch_verts_cap;
    uint16_t              *scratch_idx;
    uint32_t               scratch_idx_cap;
    GeVertex              *scratch_rect_verts;
    uint32_t               scratch_rect_cap;
    uint8_t               *raw_vtx_buf;
    uint32_t               raw_vtx_cap;
    uint8_t               *raw_idx_buf;
    uint32_t               raw_idx_cap;
    uint8_t               *tex_scratch_buf;
    uint32_t               tex_scratch_cap;
    char                  *dump_buf;
    uint32_t               dump_len;
    uint32_t               dump_cap;
    uint32_t               dump_draws_idx;
    uint32_t               dump_at_logged;
    uint32_t               dump_nfp_logged;
    uint32_t               dump_draws_active;
    uint32_t               dump_draws_done;

    /* Texture cache pool in LPDDR */
    SceUID                 tex_pool_uid[GE_TEX_BLOCKS];
    uint32_t               tex_pool_blocks; /* how many could be had */
    uint8_t               *tex_pool[GE_TEX_BLOCKS];
    uint32_t               tex_pool_head;
    uint32_t               tex_region;      /* the one being filled */
    uint8_t                tex_region_empty[GE_TEX_REGIONS];
    uint32_t               tex_region_frame[GE_TEX_REGIONS];    /* frame_no + 1 when emptied, 0 = never used */
    GeTexEntry             tex_entries[GE_MAX_TEX_ENTRIES];
    uint32_t               tex_tags[GE_MAX_TEX_ENTRIES];    /* hash of what each entry is, to find it quickly */
    uint32_t               tex_lru;

    /* Last-bound texture O(1) fast-path cache */
    int                    last_tex_valid;
    GeTexEntry            *last_tex_entry;
    uint32_t               bound_tex_min_alpha; /* of the texture geTexCacheResolve() found, 0 = not known */
    float                  uv_max[4];   /* projective UVs stop here (edge of a render-to-texture) */
    uint32_t               bound_tex_lookup;    /* ... or a target to be read through bound_palette: */
                                        /* GE_FVK_DEPTH, GE_FVK_INDEX, GE_FVK_INDEX16 or 0 */
    int                    bound_tex_is_4444;   /* format behind GE_FVK_INDEX16: 4444, else 5650 */
    uint32_t               bound_tex_area[4];   /* its size in the target, then the target's, in pixels */
    SceGxmTexture          bound_palette;
    uint32_t               last_tex_tbp;
    uint32_t               last_tex_tbw;
    uint32_t               last_tex_ts0;
    uint32_t               last_tex_psm;
    uint32_t               last_tex_swz;
    uint32_t               last_tex_chash;
    uint32_t               last_tex_fgen;
    uint32_t               last_tex_flt;
    uint32_t               last_tex_wrap;
    uint32_t               last_tex_w;
    uint32_t               last_tex_h;
    SceGxmTexture          last_tex_gxm;

    /* Legacy work_mem_base batch slices */
    GeVertex              *batch_l1_verts;
    uint16_t              *batch_l1_idx;

    /* L1/L2-cached 16x4 KiB (64 KiB) direct-mapped Main RAM vertex prefetch cache */
    uint8_t               *vtx_pf_mem;
    uint32_t               vtx_pf_base[16];
    uint32_t               vtx_pf_end[16];
    uint32_t               vtx_pf_epoch[16];

    /* L1/L2-cached 64x2 KiB (128 KiB) direct-mapped display-list command cache */
    uint32_t              *dl_cache_mem;
    uint32_t               dl_line_base[64];
    uint32_t               dl_line_end[64];
    uint32_t               dl_line_epoch[64];

    /* 2 MiB L1/L2-cached Vita shadow copy of PSP eDRAM bounce + batch, prefetch & XSTART slab */
    SceUID                 work_mem_uid;
    uint8_t               *work_mem_base;
    uint32_t               vram_shadow_valid;
    uint8_t               *xstart_slab;
    uint32_t               xstart_slab_head;
    GeXstartOv             xstart_ov[GE_XSTART_MAX_OVS];

    /* Vertex worker memory block & wait timers (c2 = Core 2 parser wait, c3 = Core 3 submit wait) */
    SceUID                 vjob_mem_uid;
    uint64_t               prof_vjob_wait_us;
    uint64_t               prof_vjob_wait_c3_us;

    /* L1WBWA cached PSP Main RAM metadata & bench log */
    int                    ram_cache_any_dirty;
    uint32_t               ram_cache_dirty[128];
    int                    bench_logged;
    char                   bench_line[192];

    /* Per-scene GXM pipeline state shadow (skips redundant sceGxmSet* calls) */
    int                    gxm_state_valid;
    float                  st_vp[6];
    uint32_t               st_clip[5];
    SceGxmCullMode         st_cull;
    SceGxmPolygonMode      st_poly_mode;
    uint32_t               st_line_width;
    SceGxmDepthFunc        st_zfunc;
    SceGxmDepthWriteMode   st_zwrite;
    uint32_t               st_stencil_key[3];
    SceGxmVertexProgram   *st_vp_prog;
    SceGxmFragmentProgram *st_fp_prog;
    uint32_t               st_tex0_words[4];
    int                    st_vuni_valid;
    int                    st_funi_valid;
    GeVertUniKey           st_vuni_key;
    GeFragUniKey           st_funi_key;

    /* Coarse ARM watchdog breadcrumb (updated at outer boundaries only; zero hot cost) */
    volatile uint32_t      dbg_stage;

    /* CLUT palette table (128 x 256 x 4 = 128 KiB in mapped LPDDR) */
    SceUID                 clut_pool_uid;
    uint32_t              *clut_pool;
    GeClutEntry            clut_entries[GE_MAX_CLUT_ENTRIES];
    uint32_t               clut_lru;

    /* 8x8 white fallback texture + static fullscreen blit quad (inside same 4 KiB GPU block) */
    SceUID                 dummy_uid;
    uint32_t              *dummy_white;
    SceGxmTexture          dummy_tex;
    GeBlitVertex          *fs_blit_verts;
    uint16_t              *fs_blit_idx;

    /* Downscale / readback scratch surface (480x272 stride 512 x 4 = 544 KiB) */
    SceUID                 readback_uid;
    uint8_t               *readback_mem;

    /* Virtual Framebuffer Manager */
    GeRtEntry              rts[GE_MAX_RTS];
    const GeRtEntry       *rt_keep;     /* just made, must survive reclaim_idle_buffer() */
    GeDepthBuf             depths[GE_MAX_DEPTH_BUFS];
    GeVfb                  vfbs[GE_MAX_VFBS];
    uint32_t               vfb_lru;
    GeVfb                 *cur_vfb;
    GeDepthBuf            *cur_depth;
    int                    in_scene;
    volatile int           in_scene_owner;  /* 0=none, 2=Core 2 parser, 3=Core 3 submit thread */
    int                    skip_depth_load;
    float                  clear_bg_depth;
    uint8_t                clear_bg_stencil;
    uint32_t               scene_draw_count;
    uint32_t               scene_max_pass;  /* 0=OPAQUE, 1=DISCARD, 2=TRANSLUCENT */
    int                    scene_2p_active; /* 1 while consecutive 2-pass cutout draws share 1 scene */
    int                    scene_clear_only;/* 1 while current scene contains only CMODE clear strips */
    float                  scene_clr_cov_x; /* cumulative vertical-strip clear X coverage (PSP px) */
    float                  scene_clr_cov_y; /* cumulative horizontal-strip clear Y coverage (PSP px) */
    float                  scene_clr_area;  /* cumulative color-clear pixel area (PSP px^2) */
    int                    scene_clr_full_counted;
    int                    scene_has_discard;
    int                    scene_zwrite_blend;
    int                    scene_has_2d_overlay;
    int                    scene_stencil_read;  /* a draw depends on what the stencil holds */
    GeSelfCopy             self;                /* what draws read that sample their own target */
    GeRamCopy              ram_copies[GE_RAM_COPIES];
    GeLookupPic            lookup_pics[GE_LOOKUP_PICS];
    uint32_t               bind_ext_x;      /* next bind: drawn width / height in PSP pixels (~0 = all) */
    uint32_t               bind_ext_y;
    uint32_t               scene_ext_x;     /* open scene: valid width / height in PSP pixels (~0 = all) */
    uint32_t               scene_ext_y;
    uint32_t               scene_splits;
    uint32_t               frame_scenes;
    uint32_t               frame_clears_skipped;
    uint32_t               frame_zc_present;
    uint32_t               last_disp_top;
    uint32_t               known_disp_fbs[4];
    uint32_t               known_disp_fb_cnt;
    uint32_t               large_fbs[4];    /* rendered larger than the screen */
    uint32_t               large_fb_cnt;

    /* Triple-buffered async 960x544 presentation buffers (zero sceGxmFinish stall!) */
    SceUID                 present_uid[GE_PRESENT_BUFS];
    void                  *present_mem[GE_PRESENT_BUFS];
    SceGxmColorSurface     present_surf[GE_PRESENT_BUFS];
    SceGxmTexture          present_tex[GE_PRESENT_BUFS];
    GeRtEntry             *present_rt;
    volatile uint32_t     *present_notif[GE_PRESENT_BUFS];
    volatile uint32_t      present_sub_seq[GE_PRESENT_BUFS];
    uint32_t               present_next_seq;
    uint32_t               present_write_idx;
    volatile uint32_t     *geom_notif_ptr;      /* fallback monotonic fence for non-CDRAM / RTT scenes */
    volatile uint32_t     *last_gpu_notif_ptr;  /* exact fence of the latest sceGxmEndScene submitted */
    uint32_t               last_gpu_notif_seq;
    volatile int           present_front;
    volatile int           present_pending; /* handed to the display, on screen at the next vblank */
    volatile int           present_valid;
    volatile uint32_t      present_frame_id;

    /* Saved GE context & display-list queue */
    GeState                saved_ctx;
    int                    saved_ctx_valid;
    uint32_t               saved_ctx_slot;
    int                    pending_fin_valid;
    int32_t                pending_fin_cbid;
    uint32_t               pending_fin_arg;
    uint32_t               max_finished_seq;
    uint8_t                slot_started[GXM_GE_MAX_LISTS];
    uint32_t               list_queue[GXM_GE_MAX_LISTS];
    uint32_t               list_queue_len;
    uint32_t               last_boot_gen;

    /* Save-state handshake (ge_state.c) */
    volatile int           state_park_req;
    volatile int           state_parked;
    volatile int           state_want_gpu;
    volatile int           state_result;

    uint32_t               frame_no;
    int                    trace_fd;
    uint32_t               trace_logged_frames;

    /* eDRAM texture page validity, XSTART shadow authorship & Scratchpad */
    uint32_t               vram_tex_pages;      /* eDRAM pages read as textures */
    uint32_t               vram_static_data_pages;  /* Reserved (live eDRAM DLs/verts never frozen) */
    uint32_t               vram_xstart_pages;   /* eDRAM pages written locally in shadow by GE XSTART */
    uint32_t               vjob_vram_pages;     /* eDRAM pages read by in-flight Core 0/1 vertex workers */
    uint32_t               sub_vram_pages;      /* eDRAM pages read by in-flight Core 3 textures/CLUTs */
    uint32_t               vram_hot_pages;      /* dynamic pages copied without the sampled hash */
    uint32_t               vram_audit_tick;
    uint32_t               vram_audit_page;
    uint16_t               vram_dyn_idle[32];       /* unchanged forced copies in a row */
    uint8_t                vram_dyn_changes[32];    /* content changes seen, up to GE_DYN_HOT_CHANGES */
    uint32_t               vram_tex_flushed_frame;
    uint32_t               vram_bounced_this_frame;
    int                    spad_valid;

    /* Real-time hybrid fallback & single-buffered VBlank presentation tracking */
    uint64_t               last_disp_set_us;
    volatile int           presented_early; /* present_single_buffer() ran this frame */
    uint64_t               last_ge_draw_us;
    uint64_t               last_present_us;
    uint64_t               frame_first_enq_us;
    uint64_t               frame_last_fin_us;
    uint32_t               last_vblank_seq;
    uint32_t               idle_flips;

    /* Per-frame counters & timers */
    uint32_t               frame_lists;
    uint32_t               prev_frame_lists;
    uint32_t               frame_batches;
    uint32_t               frame_native_batches;
    uint32_t               frame_at_batches;
    uint32_t               frame_vram_bounces;
    uint32_t               frame_dropped_prims;
    uint32_t               frame_vbuf_fails;
    uint32_t               frame_fbuf_fails;
    uint32_t               frame_split2p;
    uint32_t               frame_bbox_calls;
    uint32_t               frame_bbox_culled;
    uint32_t               frame_cmds;
    uint32_t               frame_refills;
    uint32_t               frame_rtts;
    uint32_t               frame_xstarts;
    uint32_t               frame_tex_uploads;
    uint32_t               frame_ov_commits;    /* XSTART overlays merged into vram_shadow */
    uint32_t               frame_ov_bytes;
    uint64_t               frame_parse_us;
    uint64_t               frame_gxm_us;
    uint64_t               frame_gxm_wait_us;
    uint64_t               prof_vtx_us;
    uint64_t               prof_tex_us;
    uint64_t               prof_draw_us;
    uint64_t               prof_scene_us;
    uint64_t               prof_bounce_us;
    uint64_t               prof_cb_us;
    uint64_t               prof_cache_us;
    uint64_t               prof_stall_us;
    uint64_t               prof_flush_us;
    uint64_t               prof_clut_us;
    uint64_t               prof_bbox_us;
} GxmGeCtx;

extern GxmGeCtx g_ge_ctx;

/* ---- Inline Helpers ---- */

static inline uint32_t ge_align_up(uint32_t v, uint32_t a)
{
    return (v + a - 1U) & ~(a - 1U);
}

static inline uint32_t ge_clz32(uint32_t x)
{
    return x ? (uint32_t)__builtin_clz(x) : 32U;
}

/* Decode 24-bit PSP GE float (top 24 bits of IEEE-754 float32) */
static inline float ge_f24(uint32_t cmd_word)
{
    union {
        uint32_t u;
        float    f;
    } cvt;
    cvt.u = (cmd_word & 0x00FFFFFFU) << 8;
    return cvt.f;
}

static inline uint32_t ge_is_psp_ram(uint32_t psp_addr)
{
    uint32_t phys = psp_addr & GE_ADDR_MASK;
    return (phys >= PSP_RAM_BASE && phys < PSP_RAM_END);
}

static inline uint32_t ge_is_psp_spad(uint32_t psp_addr)
{
    uint32_t phys = psp_addr & GE_ADDR_MASK;
    return (phys >= PSP_SPAD_BASE && phys < PSP_SPAD_END);
}

static inline uint32_t ge_is_psp_vram(uint32_t psp_addr)
{
    uint32_t phys = psp_addr & GE_ADDR_MASK;
    return (phys >= PSP_VRAM_BASE && phys < PSP_VRAM_END);
}

/* Convert PSP main RAM address -> uncached Vita VA (always coherent with Allegrex) */
static inline void *ge_psp_ram_ptr(uint32_t psp_addr)
{
    uint32_t phys = psp_addr & GE_ADDR_MASK;
    if (phys < PSP_RAM_BASE || phys >= PSP_RAM_END)
        return NULL;
    return (void *)(uintptr_t)(VITA_PSP_RAM_UNCACHED + (phys - PSP_RAM_BASE));
}

/* Convert PSP main RAM address -> L1WBWA-cached Vita VA (0x61000000, flushed via 15us DCCISW) */
static inline const void *ge_psp_ram_read_ptr(GxmGeCtx *c, uint32_t phys, uint32_t len)
{
    (void)len;
    uint32_t off = phys - PSP_RAM_BASE;
    if (c->ram_cached_ok)
        return (const void *)(uintptr_t)(c->ram_cached_base + off);
    return (const void *)(uintptr_t)(VITA_PSP_RAM_UNCACHED + off);
}

int kuCleanInvalidateLocalL1Dcache(void);

/*
 * PSP RAM is read through an L1-only shareable mapping, so the SCU answers one core's miss
 * with another core's cached line. A core that flushes alone can therefore be handed back
 * the stale bytes (Project DIVA rebuilds one vertex buffer for each of ~41 lists a frame).
 * Before a new mem_epoch, every core that read PSP RAM has to drop its lines first.
 */
static inline void geL1FlushLocal(volatile uint32_t *l1_dirty)
{
    if (*l1_dirty == 0U)
        return;
    kuCleanInvalidateLocalL1Dcache();
    __asm__ volatile("dsb sy" ::: "memory");
    *l1_dirty = 0U;
}

/* Convert PSP 24-bit color (0x00BBGGRR) to float RGB (0..1) */
/*
 * Uniforms that turn a pixel of a 16-bit picture into the coordinate of its palette entry.
 *
 * The palette is 256 texels wide and point sampled: scaled so that the lowest index bit is one
 * texel, the bits below it need no cutting off and those above wrap around.
 */
static inline void ge_lookup16_uniforms(uint32_t clut, int is_4444, float steps[4], float to_pal[4])
{
    float bit = 1.0f / (256.0f * (float)(1U << ((clut >> 2) & 0x1FU)));

    /* Steps per channel, with a bit extra against rounding down */
    steps[0]  = is_4444 ? 255.0f / 16.0f : 255.0f / 8.0f;
    steps[1]  = is_4444 ? 255.0f / 16.0f : 255.0f / 4.0f;
    steps[2]  = is_4444 ? 255.0f / 16.0f : 255.0f / 8.0f;
    steps[3]  = 1.0f / 32.0f;

    to_pal[0] = bit;
    to_pal[1] = bit * (is_4444 ? 16.0f : 32.0f);
    to_pal[2] = bit * (is_4444 ? 256.0f : 2048.0f);
    to_pal[3] = bit * 0.5f;
}

static inline void ge_rgb24_to_f3(uint32_t reg, float out[3])
{
    out[0] = (float)(reg & 0xFFU) * (1.0f / 255.0f);
    out[1] = (float)((reg >> 8) & 0xFFU) * (1.0f / 255.0f);
    out[2] = (float)((reg >> 16) & 0xFFU) * (1.0f / 255.0f);
}

/* GPU memory allocation, bounce, boot log & compact telemetry helpers (ge_renderer.c) */
#if GE_DEBUG_DRAWS
void        geBootLog(const char *fmt, ...);
#else
#define geBootLog(...)  ((void)0)
#endif
int         geInitGpuLazy(GxmGeCtx *c);
void        geNativeDropLists(GxmGeCtx *c);
void        geNativeReset(GxmGeCtx *c);
void        geNativeStart(GxmGeCtx *c);
void        geStateParkPoint(GxmGeCtx *c);
void        geTelemReset(GxmGeCtx *c);
void        geTelemRecordAnom(GxmGeCtx *c, const char *fmt, ...);
void        geTelemFlushFile(GxmGeCtx *c);
void        geVramBounceInvalidate(GxmGeCtx *c);
void        geVramBounceInvalidatePages(GxmGeCtx *c, uint32_t page_mask);
void        geInvalidateCachedPspRam(GxmGeCtx *c);
const void *gePspDataPtr(GxmGeCtx *c, uint32_t psp_addr, uint32_t min_len, uint32_t *avail_out);
const void *gePspTexPtr(GxmGeCtx *c, uint32_t psp_addr, uint32_t min_len, uint32_t *avail_out);
const void *gePspVramFresh(GxmGeCtx *c, uint32_t vram_off, uint32_t len);
void       *geGpuAlloc(SceKernelMemBlockType type, uint32_t size, uint32_t align,
                       SceGxmMemoryAttribFlags attribs, SceUID *uid_out);
void        geGpuFree(SceUID uid, void *ptr);
void       *geVertexUsseAlloc(uint32_t size, SceUID *uid_out, uint32_t *offset_out);
void       *geFragmentUsseAlloc(uint32_t size, SceUID *uid_out, uint32_t *offset_out);
void        geEnsureRingSpace(GxmGeCtx *c, uint32_t vtx_bytes, uint32_t idx_bytes);
void       *geAllocVerts(GxmGeCtx *c, uint32_t bytes);
void       *geAllocIndices(GxmGeCtx *c, uint32_t bytes);
void        geFlushGpuRings(GxmGeCtx *c);
void        geSwapGeomRing(GxmGeCtx *c, volatile uint32_t *notif_ptr, uint32_t notif_val);

/* Module entry points */
int                     geShaderMgrInit(GxmGeCtx *c);
void                    geShaderMgrTerm(GxmGeCtx *c);
void        geVfbPrepareSelfRead(GxmGeCtx *c, const GeState *ge, const GeVertex *gpu_v,
                                 const uint16_t *draw_i, uint32_t i_count);
const SceGxmTexture *geVfbTexture(const GxmGeCtx *c, const GeVfb *v);
const SceGxmTexture *geVfbLookupPicture(GxmGeCtx *c, GeVfb *v, uint32_t w, uint32_t h, uint32_t clut,
                                        const uint32_t palette[256]);
const GeRamCopy *geRamCopyUse(GxmGeCtx *c, uint32_t addr, uint32_t stride, uint32_t fmt, int as_texture);
SceGxmVertexProgram *geShaderMgrGetRawVert(GxmGeCtx *c, uint32_t raw, int clip_idx);
SceGxmVertexProgram *geShaderMgrGetClipVert(GxmGeCtx *c, uint32_t idx,
                                            const GeVertUniforms **vu);
SceGxmFragmentProgram  *geShaderMgrGetFrag(GxmGeCtx *c, enum GeFragProg kind,
                                           const SceGxmBlendInfo *bi);
SceGxmFragmentProgram  *geShaderMgrGetFragVariant(GxmGeCtx *c, uint32_t var_key,
                                                  const SceGxmBlendInfo *bi);
const GeFragVariant    *geShaderMgrFindVariant(const GxmGeCtx *c, uint32_t var_key);

int         geVfbInit(GxmGeCtx *c);
void        geVfbTerm(GxmGeCtx *c);
GeVfb      *geVfbBindForDraw(GxmGeCtx *c, uint32_t fbp, uint32_t fbw, uint32_t psm,
                             uint32_t zbp, uint32_t zbw, uint32_t reg_w, uint32_t reg_h,
                             int need_depth);
void        geVramShadowCommitOverlays(GxmGeCtx *c);
void        geVramShadowCommitRange(GxmGeCtx *c, uint32_t off, uint32_t end);
void        geVfbEndScene(GxmGeCtx *c);
void        geVfbEndSceneSubmit(GxmGeCtx *c);
GeVfb      *geVfbFindByOff(GxmGeCtx *c, uint32_t vram_off);
void        geVfbNoteTarget(GxmGeCtx *c, uint32_t fbp, uint32_t reg_w, uint32_t reg_h,
                            float vp_half_h);
GeDepthBuf *geDepthFind(GxmGeCtx *c, uint32_t zbp_off);
uint32_t    gePspVramChanged(GxmGeCtx *c, uint32_t vram_off, uint32_t len);
void        geVfbForgetAll(GxmGeCtx *c);
int         geVfbIsRepeatedFlip(const GxmGeCtx *c, uint32_t disp_top);
int         geVfbIsLargeOff(const GxmGeCtx *c, uint32_t fbp);
int         geVfbIsMainOff(const GxmGeCtx *c, uint32_t fbp);
GeVfb      *geVfbFindTexture(GxmGeCtx *c, uint32_t vram_off, uint32_t tbw, uint32_t w, uint32_t h);
void        geVfbHandleXstart(GxmGeCtx *c, uint32_t xstart_arg);
void        geVfbHandleDmacToVram(GxmGeCtx *c, uint32_t dst_vram, uint32_t src_ram, uint32_t size);
void        geVfbHandleDmacFromVram(GxmGeCtx *c, uint32_t dst_ram, uint32_t src_vram, uint32_t size);
void        geVfbPresentDisplay(GxmGeCtx *c, uint32_t disp_top, uint32_t disp_stride,
                                uint32_t disp_fmt, uint32_t disp_w, uint32_t disp_h);

int         geTexCacheInit(GxmGeCtx *c);
void        geTexCacheTerm(GxmGeCtx *c);
void        geTexCacheResolve(GxmGeCtx *c, GeState *ge, SceGxmTexture *out_tex,
                              uint32_t *out_tex_w, uint32_t *out_tex_h,
                              float out_rtt_uv_scale[2]);
void        geTexCacheFlush(GxmGeCtx *c);
void        geTexCacheInvalidateVramRange(GxmGeCtx *c, uint32_t vram_off, uint32_t bytes);
uint32_t    geTexHashBytes(const uint8_t *data, uint32_t len);

void        geParserResetState(GeState *ge);
void        geParserSeedFromShm(GxmGeCtx *c);
void        geParserFlushBatch(GxmGeCtx *c);
void        geClutMaterialize(GxmGeCtx *c, GeState *ge);
void        geParserExecuteSlot(GxmGeCtx *c, uint32_t slot_idx, int trace_only);
void        geParserSyncShadowToShm(GxmGeCtx *c);
void        geParserSaveContext(GxmGeCtx *c, uint32_t ctx_guest_addr);
void        geParserRestoreContext(GxmGeCtx *c, uint32_t ctx_guest_addr);

/* Multi-core SPSC vertex workers + async Core 3 GXM submit worker (ge_parser.c) */
int         geVjobWorkerThread(SceSize args, void *argp);
void        geVjobWaitWorkers(GxmGeCtx *c);
void        geVjobDrain(GxmGeCtx *c);
void        geVjobDrainTarget(GxmGeCtx *c, const uint32_t *targets);
void        geVjobResetFrame(GxmGeCtx *c);
int         geSubmitWorkerThread(SceSize args, void *argp);
void        geSubmitDrain(GxmGeCtx *c);
void        geSubmitEndScene(GxmGeCtx *c);

#endif /* GE_INTERNAL_H */
