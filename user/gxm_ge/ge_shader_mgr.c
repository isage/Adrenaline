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
 * Shader Patcher & Specialized Program Cache (SceGxm / SGX543).
 *
 * Registers all 16 programs of compile_shaders.py:
 *   Vertex   : ge_v_through, ge_v_3d_unlit, ge_v_3d_lit_dir, ge_v_3d_lit, ge_v_point
 *   Fragment : ge_f_untex, ge_f_tex_fast, ge_f_tex_gen, ge_f_blend_at,
 *              ge_f_discard_fast, ge_f_discard, ge_f_native (__nativecolor DECLARED)
 *   Variants : ge_f_var (per-state fragment programs), ge_v_lit_dir (per light count)
 *   Utility  : ge_clear_v / ge_clear_f (RGBA/RGB/A/NONE), ge_blit_v / ge_blit_f
 */

#include <stdlib.h>

#include "ge_internal.h"
#include "ge_shaders_gxp.h"

#define PATCHER_BUF_SIZE        (512U * 1024U)
#define PATCHER_VUSSE_SIZE      (256U * 1024U)
#define PATCHER_FUSSE_SIZE      (512U * 1024U)

static void *patcher_host_alloc(void *user_data, uint32_t size)
{
    (void)user_data;
    return malloc(size);
}

static void patcher_host_free(void *user_data, void *mem)
{
    (void)user_data;
    free(mem);
}

static uint32_t pack_frag_key(enum GeFragProg kind, const SceGxmBlendInfo *bi)
{
    uint32_t kbits = ((uint32_t)kind & 0x07U) << 28;
    if (bi == NULL)
        return 0x80000000U | kbits;

    return kbits
         | ((uint32_t)(bi->colorMask & 0x0FU) <<  0)
         | ((uint32_t)(bi->colorFunc & 0x0FU) <<  4)
         | ((uint32_t)(bi->alphaFunc & 0x0FU) <<  8)
         | ((uint32_t)(bi->colorSrc  & 0x0FU) << 12)
         | ((uint32_t)(bi->colorDst  & 0x0FU) << 16)
         | ((uint32_t)(bi->alphaSrc  & 0x0FU) << 20)
         | ((uint32_t)(bi->alphaDst  & 0x0FU) << 24);
}

/* Unlit layouts with a texture coordinate, an RGBA8888 colour and a position */
const GeRawFormat g_ge_raw_formats[GE_RAW_FORMATS] = {
    /* vtype    stride col pos uv_u16 pos_s16 */
    { 0x00011FU, 20U,  8U, 12U, 0U, 1U },
    { 0x00011EU, 16U,  4U,  8U, 1U, 1U },
    { 0x00019FU, 24U,  8U, 12U, 0U, 0U },
    { 0x00019EU, 20U,  4U,  8U, 1U, 0U },
};

/* raw: layout of the PSP vertices the program reads, NULL for GeVertex */
static int create_ge_vertex_prog(SceGxmShaderPatcher *patcher,
                                 SceGxmShaderPatcherId prog_id,
                                 const SceGxmProgram *prog,
                                 const GeRawFormat *raw,
                                 SceGxmVertexProgram **out_vp)
{
    const SceGxmProgramParameter *a_pos = sceGxmProgramFindParameterByName(prog, "input.pos");
    const SceGxmProgramParameter *a_nrm = sceGxmProgramFindParameterByName(prog, "input.nrm");
    const SceGxmProgramParameter *a_uv  = sceGxmProgramFindParameterByName(prog, "input.uv");
    const SceGxmProgramParameter *a_col = sceGxmProgramFindParameterByName(prog, "input.col");

    SceGxmVertexAttribute attrs[4];
    uint32_t n = 0;

    if (a_pos) {
        attrs[n].streamIndex    = 0;
        attrs[n].offset         = offsetof(GeVertex, pos);
        attrs[n].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
        attrs[n].componentCount = 3;
        attrs[n].regIndex       = sceGxmProgramParameterGetResourceIndex(a_pos);
        n++;
    }
    if (a_nrm) {
        attrs[n].streamIndex    = 0;
        attrs[n].offset         = offsetof(GeVertex, nrm);
        attrs[n].format         = SCE_GXM_ATTRIBUTE_FORMAT_F16;
        attrs[n].componentCount = 3;
        attrs[n].regIndex       = sceGxmProgramParameterGetResourceIndex(a_nrm);
        n++;
    }
    if (a_uv) {
        attrs[n].streamIndex    = 0;
        attrs[n].offset         = offsetof(GeVertex, uv);
        attrs[n].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
        attrs[n].componentCount = 2;
        attrs[n].regIndex       = sceGxmProgramParameterGetResourceIndex(a_uv);
        n++;
    }
    if (a_col) {
        attrs[n].streamIndex    = 0;
        attrs[n].offset         = offsetof(GeVertex, col);
        attrs[n].format         = SCE_GXM_ATTRIBUTE_FORMAT_U8N;
        attrs[n].componentCount = 4;
        attrs[n].regIndex       = sceGxmProgramParameterGetResourceIndex(a_col);
        n++;
    }

    SceGxmVertexStream stream;
    stream.stride      = sizeof(GeVertex);
    stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

    if (raw != NULL) {
        stream.stride = raw->stride;
        for (uint32_t i = 0; i < n; ++i) {
            switch (attrs[i].offset) {
            case offsetof(GeVertex, pos):
                attrs[i].offset = raw->off_pos;
                attrs[i].format = raw->pos_s16 ? SCE_GXM_ATTRIBUTE_FORMAT_S16 : SCE_GXM_ATTRIBUTE_FORMAT_F32;
                break;
            case offsetof(GeVertex, uv):
                attrs[i].offset = 0U;
                attrs[i].format = raw->uv_u16 ? SCE_GXM_ATTRIBUTE_FORMAT_U16 : SCE_GXM_ATTRIBUTE_FORMAT_F32;
                break;
            default:
                /* The colour. Raw vertices are unlit: whatever stands in for a normal has no effect */
                attrs[i].offset = raw->off_col;
                attrs[i].format = SCE_GXM_ATTRIBUTE_FORMAT_U8N;
                break;
            }
        }
    }

    return sceGxmShaderPatcherCreateVertexProgram(patcher, prog_id,
                                                  attrs, n, &stream, 1, out_vp);
}

static GeUniSlot init_uni_slot(const SceGxmProgram *p, const char *name)
{
    GeUniSlot s;
    s.param    = sceGxmProgramFindParameterByName(p, name);
    s.word_off = -1;
    s.is_f16   = 0U;
    s.direct   = 0U;
    s.pad      = 0U;
    if (!s.param)
        return s;

    SceGxmParameterCategory cat = sceGxmProgramParameterGetCategory(s.param);
    SceGxmParameterType     typ = sceGxmProgramParameterGetType(s.param);
    uint32_t                cc  = sceGxmProgramParameterGetComponentCount(s.param);
    if (cat == SCE_GXM_PARAMETER_CATEGORY_UNIFORM) {
        if (typ == SCE_GXM_PARAMETER_TYPE_F32 && (cc == 1U || cc == 2U || cc == 4U)) {
            s.word_off = (int32_t)sceGxmProgramParameterGetResourceIndex(s.param);
            s.is_f16   = 0U;
            s.direct   = 1U;
        } else if (typ == SCE_GXM_PARAMETER_TYPE_F16 && cc == 4U) {
            s.word_off = (int32_t)sceGxmProgramParameterGetResourceIndex(s.param);
            s.is_f16   = 1U;
            s.direct   = 1U;
        }
    }
    return s;
}

static void cache_vert_uniforms(const SceGxmProgram *p, GeVertUniforms *u)
{
    u->world_view   = init_uni_slot(p, "uWorldView");
    u->proj         = init_uni_slot(p, "uProj");
    u->tex_mtx      = init_uni_slot(p, "uTexMtx");
    u->screen       = init_uni_slot(p, "uScreen");
    u->clip_x       = init_uni_slot(p, "uClipX");
    u->clip_y       = init_uni_slot(p, "uClipY");
    u->uv_scale_off = init_uni_slot(p, "uUvScaleOff");
    u->flags        = init_uni_slot(p, "uFlags");
    u->fog_params   = init_uni_slot(p, "uFogParams");
    u->z_remap      = init_uni_slot(p, "uZRemap");
    u->global_amb   = init_uni_slot(p, "uGlobalAmb");
    u->mat_ambient  = init_uni_slot(p, "uMatAmbient");
    u->mat_emissive = init_uni_slot(p, "uMatEmissive");
    u->mat_diffuse  = init_uni_slot(p, "uMatDiffuse");
    u->mat_specular = init_uni_slot(p, "uMatSpecular");
    u->light_pos    = init_uni_slot(p, "uLightPos");
    u->light_dir    = init_uni_slot(p, "uLightDir");
    u->light_att    = init_uni_slot(p, "uLightAtt");
    u->light_amb    = init_uni_slot(p, "uLightAmb");
    u->light_diff   = init_uni_slot(p, "uLightDiff");
    u->light_spec   = init_uni_slot(p, "uLightSpec");
}

static void cache_frag_uniforms(const SceGxmProgram *p, GeFragUniforms *u)
{
    u->tex_env     = init_uni_slot(p, "uTexEnv");
    u->modes       = init_uni_slot(p, "uModes");
    u->alpha_test  = init_uni_slot(p, "uAlphaTest");
    u->alpha_mask  = init_uni_slot(p, "uAlphaMask");
    u->color_test  = init_uni_slot(p, "uColorTest");
    u->color_ref   = init_uni_slot(p, "uColorRef");
    u->color_step  = init_uni_slot(p, "uColorStep");
    u->color_top   = init_uni_slot(p, "uColorTop");
    u->fog_color   = init_uni_slot(p, "uFogColor");
    u->uv_max      = init_uni_slot(p, "uUvMax");
    u->alpha_scale = init_uni_slot(p, "uAlphaScale");
    u->blend_mode  = init_uni_slot(p, "uBlendMode");
    u->fix_a       = init_uni_slot(p, "uFixA");
    u->fix_b       = init_uni_slot(p, "uFixB");
    u->logic_op    = init_uni_slot(p, "uLogicOp");
    u->logic_mask  = init_uni_slot(p, "uLogicMask");
    u->pixel_mask  = init_uni_slot(p, "uPixelMask");
}

/* Exact-scissor vertex program (see shaders/ge_clip.cgh), or NULL when it cannot be made */
SceGxmVertexProgram *geShaderMgrGetClipVert(GxmGeCtx *c, uint32_t idx, const GeVertUniforms **vu)
{
    GeShaderMgr *sm = &c->sh;

    if (sm->clip_vp[idx] == NULL && (sm->clip_failed & (1U << idx)) == 0U) {
        const SceGxmProgram *prog = (const SceGxmProgram *)g_ge_v_clip_vars[idx];
        if (sceGxmShaderPatcherRegisterProgram(sm->patcher, prog, &sm->clip_id[idx]) < 0 ||
            create_ge_vertex_prog(sm->patcher, sm->clip_id[idx], prog, NULL, &sm->clip_vp[idx]) < 0) {
            sm->clip_vp[idx] = NULL;
            sm->clip_failed |= 1U << idx;
            geBootLog("[gxm_ge] no clip program %u\n", (unsigned)idx);
        } else {
            cache_vert_uniforms(prog, &sm->clip_vu[idx]);
        }
    }

    *vu = &sm->clip_vu[idx];
    return sm->clip_vp[idx];
}

/*
 * The same program for PSP vertices of layout raw. clip_idx: which exact-scissor program (it
 * must exist already), or -1 for the plain unlit one. NULL when it cannot be made.
 */
SceGxmVertexProgram *geShaderMgrGetRawVert(GxmGeCtx *c, uint32_t raw, int clip_idx)
{
    GeShaderMgr          *sm   = &c->sh;
    SceGxmVertexProgram **slot = (clip_idx < 0) ? &sm->raw_vp[raw] : &sm->raw_clip_vp[raw][clip_idx];
    if (*slot != NULL)
        return *slot;

    SceGxmShaderPatcherId id   = (clip_idx < 0) ? sm->vp_id[GE_VP_3D_UNLIT] : sm->clip_id[clip_idx];
    const void           *prog = (clip_idx < 0) ? (const void *)g_ge_v_3d_unlit_gxp
                                                : (const void *)g_ge_v_clip_vars[clip_idx];
    if (create_ge_vertex_prog(sm->patcher, id, (const SceGxmProgram *)prog, &g_ge_raw_formats[raw], slot) < 0) {
        *slot = NULL;
        geBootLog("[gxm_ge] no raw vertex program %u/%d\n", (unsigned)raw, clip_idx);
    }
    return *slot;
}

int geShaderMgrInit(GxmGeCtx *c)
{
    GeShaderMgr *sm = &c->sh;
    sceClibMemset(sm, 0, sizeof(*sm));
    sm->buf_uid   = -1;
    sm->vusse_uid = -1;
    sm->fusse_uid = -1;

    uint32_t vusse_off = 0, fusse_off = 0;

    void *pbuf = geGpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                            PATCHER_BUF_SIZE, 4,
                            SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
                            &sm->buf_uid);
    void *vusse = geVertexUsseAlloc(PATCHER_VUSSE_SIZE, &sm->vusse_uid, &vusse_off);
    void *fusse = geFragmentUsseAlloc(PATCHER_FUSSE_SIZE, &sm->fusse_uid, &fusse_off);

    if (!pbuf || !vusse || !fusse)
        return -1;

    SceGxmShaderPatcherParams pp;
    sceClibMemset(&pp, 0, sizeof(pp));
    pp.hostAllocCallback   = patcher_host_alloc;
    pp.hostFreeCallback    = patcher_host_free;
    pp.bufferMem           = pbuf;
    pp.bufferMemSize       = PATCHER_BUF_SIZE;
    pp.vertexUsseMem       = vusse;
    pp.vertexUsseMemSize   = PATCHER_VUSSE_SIZE;
    pp.vertexUsseOffset    = vusse_off;
    pp.fragmentUsseMem     = fusse;
    pp.fragmentUsseMemSize = PATCHER_FUSSE_SIZE;
    pp.fragmentUsseOffset  = fusse_off;

    int err = sceGxmShaderPatcherCreate(&pp, &sm->patcher);
    if (err < 0)
        return err;

    const SceGxmProgram *vp_bin[GE_VP_COUNT] = {
        (const SceGxmProgram *)g_ge_v_through_gxp,
        (const SceGxmProgram *)g_ge_v_3d_unlit_gxp,
        (const SceGxmProgram *)g_ge_v_3d_lit_dir_gxp,
        (const SceGxmProgram *)g_ge_v_3d_lit_gxp,
        (const SceGxmProgram *)g_ge_v_point_gxp,
    };
    const SceGxmProgram *fp_bin[GE_FP_COUNT] = {
        (const SceGxmProgram *)g_ge_f_untex_gxp,
        (const SceGxmProgram *)g_ge_f_tex_fast_gxp,
        (const SceGxmProgram *)g_ge_f_tex_gen_gxp,
        (const SceGxmProgram *)g_ge_f_blend_at_gxp,
        (const SceGxmProgram *)g_ge_f_discard_fast_gxp,
        (const SceGxmProgram *)g_ge_f_discard_gxp,
        (const SceGxmProgram *)g_ge_f_native_gxp,
    };

    const SceGxmProgram *p_clear_v = (const SceGxmProgram *)g_ge_clear_v_gxp;
    const SceGxmProgram *p_clear_f = (const SceGxmProgram *)g_ge_clear_f_gxp;
    const SceGxmProgram *p_blit_v  = (const SceGxmProgram *)g_ge_blit_v_gxp;
    const SceGxmProgram *p_blit_f  = (const SceGxmProgram *)g_ge_blit_f_gxp;
    const SceGxmProgram *p_lookup  = (const SceGxmProgram *)g_ge_lookup_f_gxp;

    for (uint32_t i = 0; i < GE_VP_COUNT; ++i)
        err |= sceGxmShaderPatcherRegisterProgram(sm->patcher, vp_bin[i], &sm->vp_id[i]);
    for (uint32_t i = 0; i < GE_FP_COUNT; ++i)
        err |= sceGxmShaderPatcherRegisterProgram(sm->patcher, fp_bin[i], &sm->fp_id[i]);

    err |= sceGxmShaderPatcherRegisterProgram(sm->patcher, p_clear_v, &sm->clear_v_id);
    err |= sceGxmShaderPatcherRegisterProgram(sm->patcher, p_clear_f, &sm->clear_f_id);
    err |= sceGxmShaderPatcherRegisterProgram(sm->patcher, p_blit_v,  &sm->blit_v_id);
    err |= sceGxmShaderPatcherRegisterProgram(sm->patcher, p_blit_f,  &sm->blit_f_id);
    err |= sceGxmShaderPatcherRegisterProgram(sm->patcher, p_lookup,  &sm->lookup_f_id);
    if (err < 0)
        return err;

    /* ---- Create all 5 specialized vertex programs ---- */
    for (uint32_t i = 0; i < GE_VP_COUNT; ++i) {
        err = create_ge_vertex_prog(sm->patcher, sm->vp_id[i], vp_bin[i], NULL, &sm->vp[i]);
        if (err < 0)
            return err;
        cache_vert_uniforms(vp_bin[i], &sm->vu[i]);
    }

    for (uint32_t i = 0; i < GE_RAW_FORMATS; ++i)
        (void)geShaderMgrGetRawVert(c, i, -1);

    /* Directional-lit variants fall back to the generic 4-light program individually */
    for (uint32_t i = 0; i < GE_VP_LIT_DIR_VARS; ++i) {
        const SceGxmProgram *prog = (const SceGxmProgram *)g_ge_v_lit_dir_vars[i];
        if (sceGxmShaderPatcherRegisterProgram(sm->patcher, prog, &sm->lit_dir_id[i]) < 0 ||
            create_ge_vertex_prog(sm->patcher, sm->lit_dir_id[i], prog, NULL, &sm->lit_dir_vp[i]) < 0) {
            sm->lit_dir_vp[i] = NULL;
            continue;
        }
        cache_vert_uniforms(prog, &sm->lit_dir_vu[i]);
    }

    /* Texture matrix & environment map draws need their own program: no generic one covers them */
    for (uint32_t i = 0; i < GE_VP_LIT_TG_VARS; ++i) {
        const SceGxmProgram *prog = (const SceGxmProgram *)g_ge_v_lit_tg_vars[i];
        err = sceGxmShaderPatcherRegisterProgram(sm->patcher, prog, &sm->lit_tg_id[i]);
        if (err < 0)
            return err;
        err = create_ge_vertex_prog(sm->patcher, sm->lit_tg_id[i], prog, NULL, &sm->lit_tg_vp[i]);
        if (err < 0)
            return err;
        cache_vert_uniforms(prog, &sm->lit_tg_vu[i]);
    }

    /* Fragment variants are registered & patched on first use */
    for (uint32_t i = 0; i < sizeof(g_ge_f_vars) / sizeof(g_ge_f_vars[0]); ++i)
        sm->fvar_slot[g_ge_f_vars[i].key] = (uint8_t)(i + 1U);

    /* ---- Cache fragment uniform handles ---- */
    for (uint32_t i = 0; i < GE_FP_COUNT; ++i)
        cache_frag_uniforms(fp_bin[i], &sm->fu[i]);

    /*
     * Native programmable-blend fragment program (__nativecolor __regformat unsigned char4).
     * Such a program needs the DECLARED output format.
     */
    const SceGxmProgram *ref_vp = vp_bin[GE_VP_3D_LIT];
    err = sceGxmShaderPatcherCreateFragmentProgram(sm->patcher, sm->fp_id[GE_FP_NATIVE],
                                                   SCE_GXM_OUTPUT_REGISTER_FORMAT_DECLARED,
                                                   SCE_GXM_MULTISAMPLE_NONE,
                                                   NULL, ref_vp, &sm->native_fp);
    if (err < 0) {
        /* Defensive fallback to UCHAR4 if firmware rejects DECLARED */
        err = sceGxmShaderPatcherCreateFragmentProgram(sm->patcher, sm->fp_id[GE_FP_NATIVE],
                                                       SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                       SCE_GXM_MULTISAMPLE_NONE,
                                                       NULL, ref_vp, &sm->native_fp);
        if (err < 0)
            return err;
    }

    /* ---- Clear programs (RGBA / RGB / A / NONE matching PSP CMODE masks) ---- */
    const SceGxmProgramParameter *c_pos = sceGxmProgramFindParameterByName(p_clear_v, "input.pos");
    const SceGxmProgramParameter *c_col = sceGxmProgramFindParameterByName(p_clear_v, "input.col");

    SceGxmVertexAttribute c_attr[2];
    c_attr[0].streamIndex    = 0;
    c_attr[0].offset         = offsetof(GeClearVertex, pos);
    c_attr[0].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    c_attr[0].componentCount = 3;
    c_attr[0].regIndex       = sceGxmProgramParameterGetResourceIndex(c_pos);

    c_attr[1].streamIndex    = 0;
    c_attr[1].offset         = offsetof(GeClearVertex, col);
    c_attr[1].format         = SCE_GXM_ATTRIBUTE_FORMAT_U8N;
    c_attr[1].componentCount = 4;
    c_attr[1].regIndex       = sceGxmProgramParameterGetResourceIndex(c_col);

    SceGxmVertexStream c_stream;
    c_stream.stride      = sizeof(GeClearVertex);
    c_stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

    err |= sceGxmShaderPatcherCreateVertexProgram(sm->patcher, sm->clear_v_id,
                                                  c_attr, 2, &c_stream, 1, &sm->clear_vp);
    err |= sceGxmShaderPatcherCreateFragmentProgram(sm->patcher, sm->clear_f_id,
                                                    SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                    SCE_GXM_MULTISAMPLE_NONE,
                                                    NULL, p_clear_v, &sm->clear_rgba_fp);

    SceGxmBlendInfo cbi;
    sceClibMemset(&cbi, 0, sizeof(cbi));
    cbi.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
    cbi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;

    cbi.colorMask = SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B;
    err |= sceGxmShaderPatcherCreateFragmentProgram(sm->patcher, sm->clear_f_id,
                                                    SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                    SCE_GXM_MULTISAMPLE_NONE,
                                                    &cbi, p_clear_v, &sm->clear_rgb_fp);

    cbi.colorMask = SCE_GXM_COLOR_MASK_A;
    err |= sceGxmShaderPatcherCreateFragmentProgram(sm->patcher, sm->clear_f_id,
                                                    SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                    SCE_GXM_MULTISAMPLE_NONE,
                                                    &cbi, p_clear_v, &sm->clear_a_fp);

    cbi.colorMask = SCE_GXM_COLOR_MASK_NONE;
    err |= sceGxmShaderPatcherCreateFragmentProgram(sm->patcher, sm->clear_f_id,
                                                    SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                    SCE_GXM_MULTISAMPLE_NONE,
                                                    &cbi, p_clear_v, &sm->clear_nocol_fp);

    /* ---- Blit programs (GeBlitVertex, 16 bytes) ---- */
    const SceGxmProgramParameter *b_pos = sceGxmProgramFindParameterByName(p_blit_v, "input.pos");
    const SceGxmProgramParameter *b_uv  = sceGxmProgramFindParameterByName(p_blit_v, "input.uv");

    SceGxmVertexAttribute b_attr[2];
    b_attr[0].streamIndex    = 0;
    b_attr[0].offset         = offsetof(GeBlitVertex, pos);
    b_attr[0].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    b_attr[0].componentCount = 2;
    b_attr[0].regIndex       = sceGxmProgramParameterGetResourceIndex(b_pos);

    b_attr[1].streamIndex    = 0;
    b_attr[1].offset         = offsetof(GeBlitVertex, uv);
    b_attr[1].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    b_attr[1].componentCount = 2;
    b_attr[1].regIndex       = sceGxmProgramParameterGetResourceIndex(b_uv);

    SceGxmVertexStream b_stream;
    b_stream.stride      = sizeof(GeBlitVertex);
    b_stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

    err |= sceGxmShaderPatcherCreateVertexProgram(sm->patcher, sm->blit_v_id,
                                                  b_attr, 2, &b_stream, 1, &sm->blit_vp);
    err |= sceGxmShaderPatcherCreateFragmentProgram(sm->patcher, sm->blit_f_id,
                                                    SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                    SCE_GXM_MULTISAMPLE_NONE,
                                                    NULL, p_blit_v, &sm->blit_fp);
    err |= sceGxmShaderPatcherCreateFragmentProgram(sm->patcher, sm->lookup_f_id,
                                                    SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                    SCE_GXM_MULTISAMPLE_NONE,
                                                    NULL, p_blit_v, &sm->lookup_fp);
    if (err < 0)
        return err;

    sm->c_screen = sceGxmProgramFindParameterByName(p_clear_v, "uScreen");
    sm->l_part   = sceGxmProgramFindParameterByName(p_lookup, "uPart");
    sm->l_steps  = sceGxmProgramFindParameterByName(p_lookup, "uSteps");
    sm->l_to_pal = sceGxmProgramFindParameterByName(p_lookup, "uToPal");

    /* Pre-warm common opaque fast fragment programs */
    (void)geShaderMgrGetFrag(c, GE_FP_UNTEX, NULL);
    (void)geShaderMgrGetFrag(c, GE_FP_TEX_FAST, NULL);
    (void)geShaderMgrGetFragVariant(c, GE_FVAR_KEY(GE_FVK_PLAIN, 0, 0, 0, 0, 0, 0, 0), NULL);
    (void)geShaderMgrGetFragVariant(c, GE_FVAR_KEY(GE_FVK_PLAIN, 1, 0, 1, 0, 0, 0, 0), NULL);

    return 0;
}

void geShaderMgrTerm(GxmGeCtx *c)
{
    GeShaderMgr *sm = &c->sh;
    if (!sm->patcher)
        return;

    for (uint32_t i = 0; i < GE_MAX_BLEND_PROGS; ++i) {
        if (sm->frag_cache[i].prog) {
            sceGxmShaderPatcherReleaseFragmentProgram(sm->patcher, sm->frag_cache[i].prog);
            sm->frag_cache[i].prog = NULL;
        }
    }

    for (uint32_t i = 0; i < GE_VP_COUNT; ++i) {
        if (sm->vp[i])
            sceGxmShaderPatcherReleaseVertexProgram(sm->patcher, sm->vp[i]);
    }

    for (uint32_t i = 0; i < GE_VP_LIT_DIR_VARS; ++i) {
        if (sm->lit_dir_vp[i])
            sceGxmShaderPatcherReleaseVertexProgram(sm->patcher, sm->lit_dir_vp[i]);
    }

    for (uint32_t i = 0; i < GE_VP_LIT_TG_VARS; ++i) {
        if (sm->lit_tg_vp[i])
            sceGxmShaderPatcherReleaseVertexProgram(sm->patcher, sm->lit_tg_vp[i]);
    }
    for (uint32_t i = 0; i < GE_VP_CLIP_VARS; ++i) {
        if (sm->clip_vp[i])
            sceGxmShaderPatcherReleaseVertexProgram(sm->patcher, sm->clip_vp[i]);
    }

    if (sm->native_fp)      sceGxmShaderPatcherReleaseFragmentProgram(sm->patcher, sm->native_fp);
    if (sm->clear_vp)       sceGxmShaderPatcherReleaseVertexProgram(sm->patcher, sm->clear_vp);
    if (sm->clear_rgba_fp)  sceGxmShaderPatcherReleaseFragmentProgram(sm->patcher, sm->clear_rgba_fp);
    if (sm->clear_rgb_fp)   sceGxmShaderPatcherReleaseFragmentProgram(sm->patcher, sm->clear_rgb_fp);
    if (sm->clear_a_fp)     sceGxmShaderPatcherReleaseFragmentProgram(sm->patcher, sm->clear_a_fp);
    if (sm->clear_nocol_fp) sceGxmShaderPatcherReleaseFragmentProgram(sm->patcher, sm->clear_nocol_fp);
    if (sm->blit_vp)        sceGxmShaderPatcherReleaseVertexProgram(sm->patcher, sm->blit_vp);
    if (sm->blit_fp)        sceGxmShaderPatcherReleaseFragmentProgram(sm->patcher, sm->blit_fp);
    if (sm->lookup_fp)      sceGxmShaderPatcherReleaseFragmentProgram(sm->patcher, sm->lookup_fp);

    sceGxmShaderPatcherDestroy(sm->patcher);
    sm->patcher = NULL;

    if (sm->buf_uid   >= 0) sceKernelFreeMemBlock(sm->buf_uid);
    if (sm->vusse_uid >= 0) sceKernelFreeMemBlock(sm->vusse_uid);
    if (sm->fusse_uid >= 0) sceKernelFreeMemBlock(sm->fusse_uid);
}

_Static_assert(sizeof(g_ge_f_vars) / sizeof(g_ge_f_vars[0]) <= GE_FVAR_MAX,
               "GE_FVAR_MAX is too small for the compiled fragment variants");

const GeFragVariant *geShaderMgrFindVariant(const GxmGeCtx *c, uint32_t var_key)
{
    uint32_t slot = (var_key < GE_FVAR_KEY_COUNT) ? c->sh.fvar_slot[var_key] : 0U;
    return (slot != 0U) ? &c->sh.fvar[slot - 1U] : NULL;
}

/* Register one fragment variant with the patcher on first use */
static GeFragVariant *frag_variant_acquire(GeShaderMgr *sm, uint32_t var_key)
{
    uint32_t slot = (var_key < GE_FVAR_KEY_COUNT) ? sm->fvar_slot[var_key] : 0U;
    if (slot == 0U)
        return NULL;

    GeFragVariant *v = &sm->fvar[slot - 1U];
    if (v->failed)
        return NULL;
    if (v->registered)
        return v;

    const SceGxmProgram *prog = (const SceGxmProgram *)g_ge_f_vars[slot - 1U].gxp;
    if (sceGxmShaderPatcherRegisterProgram(sm->patcher, prog, &v->id) < 0) {
        v->failed = 1U;
        return NULL;
    }

    v->fog_color    = init_uni_slot(prog, "uFogColor");
    v->alpha_scale  = init_uni_slot(prog, "uAlphaScale");
    v->alpha_test   = init_uni_slot(prog, "uAlphaTest");
    v->alpha_mask   = init_uni_slot(prog, "uAlphaMask");
    v->fix_a        = init_uni_slot(prog, "uFixA");
    v->fix_b        = init_uni_slot(prog, "uFixB");
    v->has_uniforms = (sceGxmProgramGetDefaultUniformBufferSize(prog) != 0U) ? 1U : 0U;
    v->registered   = 1U;
    return v;
}

/* 32-set x 8-way O(1) cache of patched programs keyed by (variant or generic kind, blend) */
static SceGxmFragmentProgram *frag_cache_get(GxmGeCtx *c, uint32_t key, uint32_t var,
                                             SceGxmShaderPatcherId prog_id,
                                             const SceGxmBlendInfo *bi)
{
    GeShaderMgr *sm = &c->sh;

    uint32_t set_base = (((key ^ (var * 0x9E3779B1U)) * 2654435761U) >> 27) * 8U;
    uint32_t lru_idx  = set_base;
    uint32_t oldest   = 0xFFFFFFFFU;

    for (uint32_t way = 0; way < 8U; ++way) {
        uint32_t          i = set_base + way;
        GeFragCacheEntry *e = &sm->frag_cache[i];
        if (e->prog != NULL && e->key == key && e->var == var) {
            e->last_use        = ++sm->frag_lru;
            sm->last_frag_key  = key;
            sm->last_frag_var  = var;
            sm->last_frag_prog = e->prog;
            return e->prog;
        }
        if (e->prog == NULL && oldest != 0U) {
            lru_idx = i;
            oldest  = 0U;
        } else if (e->prog != NULL && e->last_use < oldest) {
            oldest  = e->last_use;
            lru_idx = i;
        }
    }

    GeFragCacheEntry *slot = &sm->frag_cache[lru_idx];
    if (slot->prog != NULL) {
        geVfbEndSceneSubmit(c);
        sceGxmFinish(c->gxm);
        if (sm->last_frag_prog == slot->prog)
            sm->last_frag_prog = NULL;
        sceGxmShaderPatcherReleaseFragmentProgram(sm->patcher, slot->prog);
        slot->prog = NULL;
    }

    /* All GE vertex shaders share identical TEXCOORD0/1/2 varying register layout */
    const SceGxmProgram   *ref_vp = (const SceGxmProgram *)g_ge_v_3d_lit_dir_gxp;
    SceGxmFragmentProgram *fp     = NULL;

    /* Programs that read the colour register declare its format themselves */
    int native = (var != GE_FVAR_NONE &&
                  (GE_FVAR_KIND(var) == GE_FVK_ABSDIFF || GE_FVAR_KIND(var) == GE_FVK_EDGES));
    int err    = sceGxmShaderPatcherCreateFragmentProgram(sm->patcher, prog_id,
                                                       native ? SCE_GXM_OUTPUT_REGISTER_FORMAT_DECLARED
                                                              : SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                       SCE_GXM_MULTISAMPLE_NONE,
                                                       bi, ref_vp, &fp);
    if (err < 0 || !fp)
        return NULL;

    slot->key          = key;
    slot->var          = var;
    slot->prog         = fp;
    slot->last_use     = ++sm->frag_lru;
    sm->last_frag_key  = key;
    sm->last_frag_var  = var;
    sm->last_frag_prog = fp;
    return fp;
}

SceGxmFragmentProgram *geShaderMgrGetFrag(GxmGeCtx *c, enum GeFragProg kind,
                                          const SceGxmBlendInfo *bi)
{
    GeShaderMgr *sm = &c->sh;

    if (kind == GE_FP_NATIVE)
        return sm->native_fp;

    uint32_t key = pack_frag_key(kind, bi);
    if (sm->last_frag_prog != NULL && sm->last_frag_key == key &&
        sm->last_frag_var == GE_FVAR_NONE)
        return sm->last_frag_prog;

    SceGxmFragmentProgram *fp = frag_cache_get(c, key, GE_FVAR_NONE, sm->fp_id[kind], bi);
    return (fp != NULL) ? fp : sm->native_fp;
}

/* Returns NULL when the variant is unavailable; the caller then uses a generic program */
SceGxmFragmentProgram *geShaderMgrGetFragVariant(GxmGeCtx *c, uint32_t var_key,
                                                 const SceGxmBlendInfo *bi)
{
    GeShaderMgr *sm  = &c->sh;
    uint32_t     key = pack_frag_key((enum GeFragProg)0, bi);

    if (sm->last_frag_prog != NULL && sm->last_frag_key == key && sm->last_frag_var == var_key)
        return sm->last_frag_prog;

    GeFragVariant *v = frag_variant_acquire(sm, var_key);
    if (v == NULL)
        return NULL;

    SceGxmFragmentProgram *fp = frag_cache_get(c, key, var_key, v->id, bi);
    if (fp == NULL)
        v->failed = 1U;
    return fp;
}
