/* Mali-G610 compositor effect dispatchers:
 *   - Liquid Glass (MFWS_OP_GLASS_TEX, MFWS_OP_GLASS)
 *   - QuartzCore Vibrancy (MFWS_OP_VCM, MFWS_OP_BVC, MFWS_BLEND_VCM)
 *   - Multi-tap Gaussian / downsample blur (MFWS_OP_BLUR)
 *
 * Called from mfws_mali.c under g_mali_lock.
 */

#include <string.h>

#include "mfws_mali_internal.h"

static inline float absf_m(float x) { return x < 0.0f ? -x : x; }

int mali_extract_draw_quads(const struct mfws_draw *d, int need_uv0, uint32_t tex0_w, uint32_t tex0_h, int norm0,
                            int need_uv1, uint32_t tex1_w, uint32_t tex1_h, int norm1, MaliRectQuad *quads,
                            uint32_t *out_nquads) {
    uint32_t nquads = 0u;
    if (d->strip) {
        if (d->count != 4u) {
            mali_record_quad_decline(0x80000000u | d->count);
            return 0;
        }
        const int qrc = mfws_mali_extract_quad2(d->verts, d->vok, 4u, 1, need_uv0, tex0_w, tex0_h, norm0,
                                                need_uv1, tex1_w, tex1_h, norm1, d->dst.width, d->dst.height,
                                                d->clip_x0, d->clip_y0, d->clip_x1, d->clip_y1, &quads[0]);
        if (qrc == 0) { mali_record_quad_decline(0x80000004u); return 0; }
        if (qrc == 1) nquads = 1u;
    } else {
        if (d->count < 6u || (d->count % 6u) != 0u || (d->count / 6u) > MALI_MAX_MULTI_QUADS) {
            mali_record_quad_decline(d->count);
            return 0;
        }
        const uint32_t total_q = d->count / 6u;
        for (uint32_t qi = 0u; qi < total_q; ++qi) {
            const uint32_t base = qi * 6u;
            const int qrc = mfws_mali_extract_quad2(
                d->verts + base, d->vok ? (d->vok + base) : NULL, 6u, 0, need_uv0, tex0_w, tex0_h, norm0,
                need_uv1, tex1_w, tex1_h, norm1, d->dst.width, d->dst.height, d->clip_x0, d->clip_y0,
                d->clip_x1, d->clip_y1, &quads[nquads]);
            if (qrc == 0) { mali_record_quad_decline(d->count); return 0; }
            if (qrc == 1) ++nquads;
        }
    }
    *out_nquads = nquads;
    return nquads ? 1 : 2;
}

int mali_map_quad2_input(int in_kind, uint32_t *flags_out, int *need_tex_out) {
    uint32_t swiz = 0u;
    if (in_kind == MFWS_IN_WHT) {
        *flags_out |= MALI_QUAD_F_SOLID | (0u << MALI_QUAD_F_SWIZ_SHIFT);
        *need_tex_out = 0;
        return 1;
    }
    if (in_kind == MFWS_IN_BLK) {
        *flags_out |= MALI_QUAD_F_SOLID | (1u << MALI_QUAD_F_SWIZ_SHIFT);
        *need_tex_out = 0;
        return 1;
    }
    if (in_kind == MFWS_IN_ZERO) {
        *flags_out |= MALI_QUAD_F_SOLID | (2u << MALI_QUAD_F_SWIZ_SHIFT);
        *need_tex_out = 0;
        return 1;
    }
    if (mali_map_swizzle(in_kind, &swiz)) {
        *flags_out |= (swiz & 0xFu) << MALI_QUAD_F_SWIZ_SHIFT;
        *need_tex_out = 1;
        return 1;
    }
    return 0;
}

int mfws_mali_draw_glass(const struct mfws_draw *d, int dst_16f, int dst_rgba8, uint32_t blend_cfg) {
    const uint32_t dst_bpp = dst_16f ? 8u : 4u;
    const uint32_t base_dst_flags =
        (dst_rgba8 ? MALI_QUAD_F_DST_SWAP_RB : 0u) | ((dst_16f && d->unbounded) ? MALI_QUAD_F_UNBOUNDED : 0u);
    const int is_analytic = (d->op == MFWS_OP_GLASS);

    uint32_t flags0 = base_dst_flags;
    uint32_t flags1 = 0u;
    int has_t0 = 0;
    int has_t1 = 0;
    uint32_t src0_w = 1u, src0_h = 1u, src1_w = 1u, src1_h = 1u;
    int norm0 = 0, norm1 = 0;

    if (!is_analytic) {
        has_t1 = 1;
        if (!mali_tex_flags_basic(&d->tex[1], &flags1)) return 0;
        src1_w = d->tex[1].width;
        src1_h = d->tex[1].height;
        norm1 = d->tex[1].normalized;
        if (d->in[0] == MFWS_IN_TEX && d->tex[0].width && d->tex[0].height) {
            has_t0 = 1;
            if (!mali_tex_flags_basic(&d->tex[0], &flags0)) return 0;
            src0_w = d->tex[0].width;
            src0_h = d->tex[0].height;
            norm0 = d->tex[0].normalized;
        }
    }

    MaliRectQuad quads[MALI_MAX_MULTI_QUADS];
    uint32_t nquads = 0u;
    const int need_uv0 = is_analytic ? 1 : has_t0;
    const int qrc = mali_extract_draw_quads(d, need_uv0, src0_w, src0_h, norm0, has_t1, src1_w, src1_h, norm1,
                                            quads, &nquads);
    if (qrc == 0) return 0;
    if (qrc == 2 || nquads == 0u) return 1;

    uint64_t src0_va = 0ULL, src1_va = 0ULL;
    uint32_t src0_handle = 0u, src0_pitch_px = 0u;
    uint32_t src1_handle = 0u, src1_pitch_px = 0u;
    if (!mali_reserve_batch(nquads, 1u + (uint32_t)has_t0 + (uint32_t)has_t1)) return 0;
    if (has_t0 && !mali_stage_surface(&d->tex[0], &src0_va, &src0_handle, &src0_pitch_px)) return 0;
    if (has_t1 && !mali_stage_surface(&d->tex[1], &src1_va, &src1_handle, &src1_pitch_px)) return 0;

    const uint8_t cmask = (uint8_t)((d->dst.gpu_clean ? 1u : 0u) |
                                    ((has_t0 && d->tex[0].gpu_clean) ? 2u : 0u) |
                                    ((has_t1 && d->tex[1].gpu_clean) ? 4u : 0u));
    const int prog = dst_16f ? MALI_PROG_GLASS_RGBA16F : MALI_PROG_GLASS_BGRA8;
    for (uint32_t qi = 0u; qi < nquads; ++qi) {
        const MaliRectQuad *q = &quads[qi];
        MaliGlassArgs ga;
        memset(&ga, 0, sizeof(ga));
        ga.dst_va = (uint64_t)d->dst.va + d->dst.bo_offset;
        ga.src0_va = src0_va;
        ga.src1_va = src1_va;
        ga.dst_pitch_px = d->dst.pitch / dst_bpp;
        ga.src0_pitch_px = src0_pitch_px;
        ga.src1_pitch_px = src1_pitch_px;
        ga.x0 = q->x0;
        ga.y0 = q->y0;
        ga.w = q->w;
        ga.h = q->h;
        ga.src0_w = src0_w;
        ga.src0_h = src0_h;
        ga.src1_w = src1_w;
        ga.src1_h = src1_h;
        ga.flags0 = flags0;
        ga.flags1 = flags1;
        ga.blend_cfg = blend_cfg;
        ga.u0 = q->u0;
        ga.v0 = q->v0;
        ga.du0_dx = q->du_dx;
        ga.dv0_dy = q->dv_dy;
        ga.u1 = q->u1;
        ga.v1 = q->v1;
        ga.du1_dx = q->du1_dx;
        ga.dv1_dy = q->dv1_dy;

        if (is_analytic) {
            const float sx = absf_m(q->du_dx), sy = absf_m(q->dv_dy);
            float aa = sx > sy ? sx : sy;
            if (aa < 1e-3f) aa = 1e-3f;
            ga.aa = aa;
            ga.glass_flags = MALI_GLASS_F_ANALYTIC | (d->glass_ok ? MALI_GLASS_F_OK : 0u);
            ga.glass_cm[0] = d->glass[0];
            ga.glass_cm[1] = d->glass[1];
            ga.glass_cm[2] = d->glass[2];
        } else {
            const float sx = absf_m(q->du1_dx), sy = absf_m(q->dv1_dy);
            float aa = sx > sy ? sx : sy;
            if (aa < 0.5f) aa = 0.5f;
            ga.aa = aa;
            ga.glass_flags = (has_t0 ? MALI_GLASS_F_HAS_T0 : 0u) | (d->glass_cm_ok ? MALI_GLASS_F_CM_OK : 0u);
            ga.glass_op = d->glass_op;
            ga.glass_mlc = d->glass_mlc;
            memcpy(ga.glass_cm, d->glass_cm, sizeof(ga.glass_cm));
        }
        if (!mali_queue_dispatch(prog, &ga, sizeof(ga), q->w, q->h, d->dst.handle, src0_handle, src1_handle, cmask)) {
            return 0;
        }
    }
    mali_record_draw();
    return 1;
}

int mfws_mali_draw_blur(const struct mfws_draw *d, int dst_16f, int dst_rgba8, uint32_t blend_cfg) {
    if (d->blur_taps < 1 || d->blur_taps > 8 || d->blur_sym < 0 || d->blur_sym > 2) {
        mali_record_op_decline(MFWS_OP_BLUR,
                               ((uint32_t)MFWS_OP_BLUR << 16) | ((uint32_t)(d->blur_taps & 0xFF) << 8) |
                                   (uint32_t)(d->blur_sym & 0xFF));
        return 0;
    }
    const uint32_t dst_bpp = dst_16f ? 8u : 4u;
    /* MFWS_OP_BLUR writes unclamped values on RGBA16F targets (raw_out in mfws.c:1671). */
    uint32_t flags = (dst_rgba8 ? MALI_QUAD_F_DST_SWAP_RB : 0u) | (dst_16f ? MALI_QUAD_F_UNBOUNDED : 0u);
    if (!mali_tex_flags_basic(&d->tex[0], &flags)) return 0;
    const uint32_t src_w = d->tex[0].width;
    const uint32_t src_h = d->tex[0].height;

    MaliRectQuad quads[MALI_MAX_MULTI_QUADS];
    uint32_t nquads = 0u;
    const int qrc =
        mali_extract_draw_quads(d, 1, src_w, src_h, d->tex[0].normalized, 0, 1u, 1u, 0, quads, &nquads);
    if (qrc == 0) return 0;
    if (qrc == 2 || nquads == 0u) return 1;

    uint64_t src_va = 0ULL;
    uint32_t src_handle = 0u, src_pitch_px = 0u;
    if (!mali_reserve_batch(nquads, 2u)) return 0;
    if (!mali_stage_surface(&d->tex[0], &src_va, &src_handle, &src_pitch_px)) return 0;

    const float sx_scale = d->tex[0].normalized ? (float)src_w : 1.0f;
    const float sy_scale = d->tex[0].normalized ? (float)src_h : 1.0f;
    const uint32_t blur_flags =
        (d->blur_div_a ? MALI_BLUR_F_DIV_A : 0u) | (((uint32_t)d->blur_sym & 3u) << MALI_BLUR_F_SYM_SHIFT);
    const uint8_t cmask = (uint8_t)((d->dst.gpu_clean ? 1u : 0u) | (d->tex[0].gpu_clean ? 2u : 0u));
    const int prog = dst_16f ? MALI_PROG_BLUR_RGBA16F : MALI_PROG_BLUR_BGRA8;

    for (uint32_t qi = 0u; qi < nquads; ++qi) {
        const MaliRectQuad *q = &quads[qi];
        MaliBlurArgs ba;
        memset(&ba, 0, sizeof(ba));
        ba.dst_va = (uint64_t)d->dst.va + d->dst.bo_offset;
        ba.src_va = src_va;
        ba.dst_pitch_px = d->dst.pitch / dst_bpp;
        ba.src_pitch_px = src_pitch_px;
        ba.x0 = q->x0;
        ba.y0 = q->y0;
        ba.w = q->w;
        ba.h = q->h;
        ba.src_w = src_w;
        ba.src_h = src_h;
        ba.flags = flags;
        ba.blend_cfg = blend_cfg;
        ba.u0 = q->u0;
        ba.v0 = q->v0;
        ba.du_dx = q->du_dx;
        ba.dv_dy = q->dv_dy;
        ba.taps = (uint32_t)d->blur_taps;
        ba.blur_flags = blur_flags;
        ba.edr = d->blur_edr;
        for (int k = 0; k < d->blur_taps; ++k) {
            ba.off[2 * k] = d->blur_off[2 * k] * sx_scale;
            ba.off[2 * k + 1] = d->blur_off[2 * k + 1] * sy_scale;
            ba.weight[k] = d->blur_w[k];
        }
        if (!mali_queue_dispatch(prog, &ba, sizeof(ba), q->w, q->h, d->dst.handle, src_handle, 0u, cmask)) return 0;
    }
    mali_record_draw();
    return 1;
}

int mfws_mali_draw_vcm(const struct mfws_draw *d, int dst_16f, int dst_rgba8, uint32_t blend_cfg,
                       int is_blend_vcm) {
    const uint32_t dst_bpp = dst_16f ? 8u : 4u;
    uint32_t flags0 =
        (dst_rgba8 ? MALI_QUAD_F_DST_SWAP_RB : 0u) | ((dst_16f && d->unbounded) ? MALI_QUAD_F_UNBOUNDED : 0u);
    uint32_t flags1 = 0u;
    int need_tex0 = 0, need_tex1 = 0;
    int apply_cma = 0;
    uint32_t vcm_cfg = 0u;

    if (!is_blend_vcm) {
        if (!mali_map_quad2_input(d->in[0], &flags0, &need_tex0)) {
            mali_record_op_decline(d->op, ((uint32_t)d->op << 16) | ((uint32_t)(d->in[0] & 0xFF) << 8));
            return 0;
        }
        if (d->op == MFWS_OP_BVC) {
            if (!mali_map_quad2_input(d->in[1], &flags1, &need_tex1)) {
                mali_record_op_decline(d->op, ((uint32_t)d->op << 16) | ((uint32_t)(d->in[0] & 0xFF) << 8) |
                                                  (uint32_t)(d->in[1] & 0xFF));
                return 0;
            }
            vcm_cfg = MALI_VCM_MODE_OP_BVC | (d->vcm_ok ? MALI_VCM_F_OK : 0u);
        } else {
            vcm_cfg = MALI_VCM_MODE_OP_VCM | (d->vcm_ok ? MALI_VCM_F_OK : 0u);
        }
    } else {
        /* MFWS_BLEND_VCM paired with single-stage or 2-stage quad2 fragment. */
        if (d->fs != 0) {
            switch (d->fs) {
            case MFWS_FS_COLOR:
                flags0 |= MALI_QUAD_F_SOLID;
                vcm_cfg = MALI_VCM_MODE_BLEND_SINGLE;
                break;
            case MFWS_FS_TEX:
                need_tex0 = 1;
                vcm_cfg = MALI_VCM_MODE_BLEND_SINGLE;
                break;
            case MFWS_FS_TEX_ALPHA:
                need_tex0 = 1;
                flags0 |= MALI_SWIZ_AAAA << MALI_QUAD_F_SWIZ_SHIFT;
                vcm_cfg = MALI_VCM_MODE_BLEND_SINGLE;
                break;
            case MFWS_FS_TEX_MASK:
                need_tex0 = 1;
                need_tex1 = 1;
                flags1 |= (MALI_SWIZ_AAAA << MALI_QUAD_F_SWIZ_SHIFT) | (MALI_Q2_OP_MUA << MALI_Q2_OP_SHIFT);
                vcm_cfg = MALI_VCM_MODE_BLEND_QUAD2;
                break;
            case MFWS_FS_SHADOW_ALPHA:
                need_tex0 = 1;
                flags0 |= MALI_QUAD_F_OP_SHADOW;
                vcm_cfg = MALI_VCM_MODE_BLEND_SINGLE;
                break;
            default:
                return 0;
            }
        } else if (d->op == MFWS_OP_COLOR) {
            flags0 |= MALI_QUAD_F_SOLID;
            vcm_cfg = MALI_VCM_MODE_BLEND_SINGLE;
        } else if (d->op == MFWS_OP_IMG && d->texfn == MFWS_TF_CMA) {
            flags0 |= MALI_QUAD_F_SOLID;
            apply_cma = 1;
            vcm_cfg = MALI_VCM_MODE_BLEND_SINGLE;
        } else if ((d->op == MFWS_OP_IMG && (d->texfn == MFWS_TF_NONE || d->texfn == MFWS_TF_GAIN)) ||
                   d->op == MFWS_OP_SHADOW || d->op == MFWS_OP_SPL || d->op == MFWS_OP_S1A) {
            if (!mali_map_quad2_input(d->in[0], &flags0, &need_tex0)) return 0;
            if (d->op == MFWS_OP_SHADOW) flags0 |= MALI_QUAD_F_OP_SHADOW;
            else if (d->op == MFWS_OP_S1A) flags0 |= MALI_QUAD_F_OP_S1A;
            else if (d->texfn == MFWS_TF_GAIN) flags0 |= MALI_QUAD_F_TF_GAIN;
            vcm_cfg = MALI_VCM_MODE_BLEND_SINGLE;
        } else if (d->op == MFWS_OP_MUA || d->op == MFWS_OP_M1A || d->op == MFWS_OP_PNC ||
                   d->op == MFWS_OP_ADD || d->op == MFWS_OP_LRP) {
            uint32_t op2 = MALI_Q2_OP_MUA;
            if (d->op == MFWS_OP_M1A) op2 = MALI_Q2_OP_M1A;
            else if (d->op == MFWS_OP_PNC) op2 = MALI_Q2_OP_PNC;
            else if (d->op == MFWS_OP_ADD) op2 = MALI_Q2_OP_ADD;
            else if (d->op == MFWS_OP_LRP) op2 = MALI_Q2_OP_LRP;
            flags1 = op2 << MALI_Q2_OP_SHIFT;
            if (!mali_map_quad2_input(d->in[0], &flags0, &need_tex0) ||
                !mali_map_quad2_input(d->in[1], &flags1, &need_tex1)) {
                return 0;
            }
            vcm_cfg = MALI_VCM_MODE_BLEND_QUAD2;
        } else {
            return 0;
        }
        if (d->bvcm_ok) vcm_cfg |= MALI_VCM_F_OK;
    }

    uint32_t src0_w = 1u, src0_h = 1u, src1_w = 1u, src1_h = 1u;
    if (need_tex0) {
        if (!mali_tex_flags_basic(&d->tex[0], &flags0)) return 0;
        src0_w = d->tex[0].width;
        src0_h = d->tex[0].height;
    }
    if (need_tex1) {
        if (!mali_tex_flags_basic(&d->tex[1], &flags1)) return 0;
        src1_w = d->tex[1].width;
        src1_h = d->tex[1].height;
    }

    MaliRectQuad quads[MALI_MAX_MULTI_QUADS];
    uint32_t nquads = 0u;
    const int qrc = mali_extract_draw_quads(d, need_tex0, src0_w, src0_h, need_tex0 ? d->tex[0].normalized : 0,
                                            need_tex1, src1_w, src1_h, need_tex1 ? d->tex[1].normalized : 0,
                                            quads, &nquads);
    if (qrc == 0) return 0;
    if (qrc == 2 || nquads == 0u) return 1;

    uint64_t src0_va = 0ULL, src1_va = 0ULL;
    uint32_t src0_handle = 0u, src0_pitch_px = 0u;
    uint32_t src1_handle = 0u, src1_pitch_px = 0u;
    if (!mali_reserve_batch(nquads, 1u + (uint32_t)need_tex0 + (uint32_t)need_tex1)) return 0;
    if (need_tex0 && !mali_stage_surface(&d->tex[0], &src0_va, &src0_handle, &src0_pitch_px)) return 0;
    if (need_tex1 && !mali_stage_surface(&d->tex[1], &src1_va, &src1_handle, &src1_pitch_px)) return 0;

    const float *mat = is_blend_vcm ? d->bvcm : d->vcm;
    const float *vp = is_blend_vcm ? d->bvcm_p : d->vcm_p;
    const uint8_t cmask = (uint8_t)((d->dst.gpu_clean ? 1u : 0u) |
                                    ((need_tex0 && d->tex[0].gpu_clean) ? 2u : 0u) |
                                    ((need_tex1 && d->tex[1].gpu_clean) ? 4u : 0u));
    const int prog = dst_16f ? MALI_PROG_VCM_RGBA16F : MALI_PROG_VCM_BGRA8;

    for (uint32_t qi = 0u; qi < nquads; ++qi) {
        const MaliRectQuad *q = &quads[qi];
        float ca = q->a;
        if (apply_cma) {
            if (ca < 0.0f) ca = 0.0f;
            else if (ca > 1.0f) ca = 1.0f;
        }
        MaliVcmArgs va;
        memset(&va, 0, sizeof(va));
        va.dst_va = (uint64_t)d->dst.va + d->dst.bo_offset;
        va.src0_va = src0_va;
        va.src1_va = src1_va;
        va.dst_pitch_px = d->dst.pitch / dst_bpp;
        va.src0_pitch_px = src0_pitch_px;
        va.src1_pitch_px = src1_pitch_px;
        va.x0 = q->x0;
        va.y0 = q->y0;
        va.w = q->w;
        va.h = q->h;
        va.src0_w = src0_w;
        va.src0_h = src0_h;
        va.src1_w = src1_w;
        va.src1_h = src1_h;
        va.flags0 = flags0;
        va.flags1 = flags1;
        va.blend_cfg = blend_cfg;
        va.vcm_cfg = vcm_cfg;
        va.u0 = q->u0;
        va.v0 = q->v0;
        va.du0_dx = q->du_dx;
        va.dv0_dy = q->dv_dy;
        va.u1 = q->u1;
        va.v1 = q->v1;
        va.du1_dx = q->du1_dx;
        va.dv1_dy = q->dv1_dy;
        va.col_r = q->r;
        va.col_g = q->g;
        va.col_b = q->b;
        va.col_a = ca;
        memcpy(va.vcm, mat, sizeof(va.vcm));
        va.vcm_p[0] = vp[0];
        va.vcm_p[1] = vp[1];
        if (!mali_queue_dispatch(prog, &va, sizeof(va), q->w, q->h, d->dst.handle, src0_handle, src1_handle, cmask)) {
            return 0;
        }
    }
    mali_record_draw();
    return 1;
}
