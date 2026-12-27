/* Mali-G610 (Valhall Gen 10) compositor effect compute kernels:
 *   - mali_glass_{bgra8,rgba16f}: Liquid Glass (MFWS_OP_GLASS_TEX + analytic MFWS_OP_GLASS)
 *   - mali_vcm_{bgra8,rgba16f}:   QuartzCore Vibrancy (MFWS_OP_VCM, MFWS_OP_BVC, MFWS_BLEND_VCM)
 *   - mali_blur_{bgra8,rgba16f}:  Multi-tap Gaussian / downsample blur (MFWS_OP_BLUR)
 *
 * Formulas match malum-metal/compositor/mfws.c and malum-metal/plugin/raster_triangle.inc.
 */

#include <cstddef>
#include <cstdint>

#include "mali_comp_abi.h"
#include "mali_shader_builders.hpp"

namespace malum_mali_nir {
namespace {

nir_def *vec4_with_alpha(nir_builder *b, nir_def *rgb, nir_def *a) {
    return nir_vec4(b, nir_channel(b, rgb, 0), nir_channel(b, rgb, 1), nir_channel(b, rgb, 2), a);
}

nir_def *q8_scalar(nir_builder *b, nir_def *v) {
    return nir_fmul_imm(b, nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, nir_fsat(b, v), 255.0), 0.5)), 1.0 / 255.0);
}

nir_def *load_pc_vec4(nir_builder *b, uint32_t byte_off) {
    return nir_vec4(b, load_pc_f32(b, byte_off), load_pc_f32(b, byte_off + 4u), load_pc_f32(b, byte_off + 8u),
                    load_pc_f32(b, byte_off + 12u));
}

void store_dst_pixel(nir_builder *b, nir_def *c, nir_def *daddr, nir_def *dst_swap, nir_def *is_unbounded,
                     bool dst_is_16f) {
    if (dst_is_16f) {
        nir_def *out16 = nir_bcsel(b, is_unbounded, c, nir_fsat(b, c));
        nir_store_global(b, pack_rgba16f(b, out16), daddr, .align_mul = 8);
    } else {
        nir_store_global(b, pack_u8x4(b, c, dst_swap), daddr, .align_mul = 4);
    }
}

/* QuartzCore vibrant_color_matrix of premultiplied src scaled by k2 (mfws.c:1317-1344). */
nir_def *eval_vcm(nir_builder *b, nir_def *src, nir_def *k2, bool clamp_rgb) {
    const uint32_t base = offsetof(MaliVcmArgs, vcm);
    nir_def *a = nir_channel(b, src, 3);
    nir_def *ia = nir_frcp(b, nir_fmax(b, a, nir_imm_float(b, 1e-6f)));
    nir_def *o = load_pc_vec4(b, base + 64u);
    for (uint32_t i = 0u; i < 4u; ++i) {
        nir_def *x = (i == 3u) ? a : nir_fmul(b, nir_channel(b, src, i), ia);
        o = nir_fadd(b, o, nir_fmul(b, load_pc_vec4(b, base + i * 16u), x));
    }
    nir_def *fa = nir_fmul(b, nir_fsat(b, nir_channel(b, o, 3)), k2);
    nir_def *rgb = nir_fmul(b, nir_channels(b, o, 0x7u), fa);
    nir_def *p0 = load_pc_f32(b, offsetof(MaliVcmArgs, vcm_p));
    nir_def *p1 = load_pc_f32(b, offsetof(MaliVcmArgs, vcm_p) + 4u);
    nir_def *u = nir_fdiv(b, rgb, nir_fmax(b, fa, nir_imm_float(b, 1e-6f)));
    nir_def *m = nir_fmax(b, nir_channel(b, u, 0), nir_fmax(b, nir_channel(b, u, 1), nir_channel(b, u, 2)));
    nir_def *scaled = nir_bcsel(b, nir_flt(b, p0, m), nir_fmul(b, u, nir_fdiv(b, p0, m)), u);
    nir_def *clamped = nir_fmin(b, nir_fmax(b, u, nir_imm_float(b, -0.75f)), p0);
    nir_def *u2 = nir_bcsel(b, nir_fgt_imm(b, p1, 0.0), scaled, clamped);
    rgb = nir_bcsel(b, nir_fgt_imm(b, p0, 0.0), nir_fmul(b, u2, fa), rgb);
    if (clamp_rgb) {
        nir_def *cap = nir_fmin(b, fa, nir_imm_float(b, 1.0f));
        rgb = nir_fmin(b, nir_fmax(b, rgb, nir_imm_float(b, 0.0f)), cap);
        return vec4_with_alpha(b, rgb, nir_fsat(b, fa));
    }
    return vec4_with_alpha(b, rgb, fa);
}

/* Sample stage for VCM/BVC without RG8/XR10 branches to keep Valhall register pressure TLS-free. */
nir_def *eval_vcm_stage(nir_builder *b, nir_def *src_va, nir_def *src_pitch, nir_def *src_w, nir_def *src_h,
                        nir_def *flags, nir_def *u, nir_def *v) {
    nir_variable *res = nir_local_variable_create(b->impl, glsl_vec4_type(), "vcm_st");
    nir_def *swiz = nir_iand_imm(b, nir_ushr_imm(b, flags, MALI_QUAD_F_SWIZ_SHIFT), 0xFu);
    nir_def *is_solid = nir_ine_imm(b, nir_iand_imm(b, flags, MALI_QUAD_F_SOLID), 0u);
    nir_push_if(b, is_solid);
    {
        nir_def *c = nir_imm_vec4(b, 1.0f, 1.0f, 1.0f, 1.0f);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, 1u), nir_imm_vec4(b, 0.0f, 0.0f, 0.0f, 1.0f), c);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, 2u), nir_imm_vec4(b, 0.0f, 0.0f, 0.0f, 0.0f), c);
        nir_store_var(b, res, c, 0xFu);
    }
    nir_push_else(b, nullptr);
    {
        nir_def *t = sample_texture_2d(b, src_va, src_pitch, src_w, src_h, flags, u, v, false);
        nir_def *r = nir_channel(b, t, 0), *g = nir_channel(b, t, 1);
        nir_def *bl = nir_channel(b, t, 2), *a = nir_channel(b, t, 3);
        nir_def *one = nir_imm_float(b, 1.0f);
        nir_def *c = t;
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_XRG), nir_vec4(b, r, g, bl, one), c);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_AAAA), nir_vec4(b, a, a, a, a), c);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_RRRR), nir_vec4(b, r, r, r, r), c);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_GGGG), nir_vec4(b, g, g, g, g), c);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_BBBB), nir_vec4(b, bl, bl, bl, bl), c);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_RRRG), nir_vec4(b, r, r, r, g), c);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_INV), nir_fsub(b, nir_imm_vec4(b, 1, 1, 1, 1), t), c);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_AAA1), nir_vec4(b, a, a, a, one), c);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_RRR1), nir_vec4(b, r, r, r, one), c);
        c = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_SXR), nir_vec4(b, g, r, a, one), c);
        nir_store_var(b, res, c, 0xFu);
    }
    nir_pop_if(b, nullptr);
    return nir_load_var(b, res);
}

} // namespace

/* Kernels 10..11: mali_glass_{bgra8,rgba16f} (MFWS_OP_GLASS_TEX + analytic MFWS_OP_GLASS). */
nir_shader *build_glass_kernel(const char *name, const nir_shader_compiler_options *opts, bool dst_is_16f) {
    nir_builder b = make_cs_builder(name, opts);
    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *lx = nir_channel(&b, gid, 0);
    nir_def *ly = nir_channel(&b, gid, 1);

    nir_def *w = load_pc_u32(&b, offsetof(MaliGlassArgs, w));
    nir_def *h = load_pc_u32(&b, offsetof(MaliGlassArgs, h));
    nir_push_if(&b, nir_iand(&b, nir_ult(&b, lx, w), nir_ult(&b, ly, h)));
    {
        nir_def *dst_va = load_pc_u64(&b, offsetof(MaliGlassArgs, dst_va));
        nir_def *dst_pitch = load_pc_u32(&b, offsetof(MaliGlassArgs, dst_pitch_px));
        nir_def *x = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliGlassArgs, x0)), lx);
        nir_def *y = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliGlassArgs, y0)), ly);
        nir_def *flags0 = load_pc_u32(&b, offsetof(MaliGlassArgs, flags0));
        nir_def *flags1 = load_pc_u32(&b, offsetof(MaliGlassArgs, flags1));
        nir_def *blend_cfg = load_pc_u32(&b, offsetof(MaliGlassArgs, blend_cfg));
        nir_def *gflags = load_pc_u32(&b, offsetof(MaliGlassArgs, glass_flags));
        nir_def *aa = load_pc_f32(&b, offsetof(MaliGlassArgs, aa));
        nir_def *flx = nir_u2f32(&b, lx);
        nir_def *fly = nir_u2f32(&b, ly);
        nir_def *u0 = nir_ffma(&b, flx, load_pc_f32(&b, offsetof(MaliGlassArgs, du0_dx)),
                               load_pc_f32(&b, offsetof(MaliGlassArgs, u0)));
        nir_def *v0 = nir_ffma(&b, fly, load_pc_f32(&b, offsetof(MaliGlassArgs, dv0_dy)),
                               load_pc_f32(&b, offsetof(MaliGlassArgs, v0)));
        nir_def *one = nir_imm_float(&b, 1.0f);
        nir_def *zero = nir_imm_float(&b, 0.0f);
        nir_def *one3 = nir_imm_vec3(&b, 1.0f, 1.0f, 1.0f);

        nir_variable *src_var = nir_local_variable_create(b.impl, glsl_vec4_type(), "glass_s");
        nir_variable *skip_var = nir_local_variable_create(b.impl, glsl_bool_type(), "glass_skip");
        nir_store_var(&b, skip_var, nir_imm_false(&b), 0x1u);

        nir_def *is_analytic = nir_ine_imm(&b, nir_iand_imm(&b, gflags, MALI_GLASS_F_ANALYTIC), 0u);
        nir_push_if(&b, is_analytic);
        {
            /* Analytic rounded-rect frosted platter (MFWS_OP_GLASS, mfws.c:1745-1769). */
            nir_def *hx = load_pc_f32(&b, offsetof(MaliGlassArgs, glass_cm));
            nir_def *hy = load_pc_f32(&b, offsetof(MaliGlassArgs, glass_cm) + 4u);
            nir_def *gr = load_pc_f32(&b, offsetof(MaliGlassArgs, glass_cm) + 8u);
            nir_def *qx = nir_fsub(&b, nir_fabs(&b, u0), nir_fsub(&b, hx, gr));
            nir_def *qy = nir_fsub(&b, nir_fabs(&b, v0), nir_fsub(&b, hy, gr));
            nir_def *ox = nir_fmax(&b, qx, zero), *oy = nir_fmax(&b, qy, zero);
            nir_def *in = nir_fmin(&b, nir_fmax(&b, qx, qy), zero);
            nir_def *d = nir_fsub(&b, nir_fadd(&b, nir_fsqrt(&b, nir_fadd(&b, nir_fmul(&b, ox, ox), nir_fmul(&b, oy, oy))), in), gr);
            nir_def *d_aa = nir_fdiv(&b, d, aa);
            nir_def *ok = nir_ine_imm(&b, nir_iand_imm(&b, gflags, MALI_GLASS_F_OK), 0u);
            nir_def *cov = nir_bcsel(&b, ok, nir_fsat(&b, nir_fsub(&b, nir_imm_float(&b, 0.5f), d_aa)), one);
            nir_def *rim = nir_bcsel(&b, ok, nir_fmax(&b, nir_fsub(&b, one, nir_fabs(&b, nir_fadd(&b, d_aa, one))), zero), zero);
            nir_def *q = q8_scalar(&b, nir_fmul(&b, nir_fadd_imm(&b, nir_fmul_imm(&b, rim, 0.30), 0.16), cov));
            nir_store_var(&b, src_var, nir_vec4(&b, q, q, q, q), 0xFu);
        }
        nir_push_else(&b, nullptr);
        {
            /* Texture-backed Liquid Glass (MFWS_OP_GLASS_TEX, mfws.c:2022-2135). */
            nir_def *src1_va = load_pc_u64(&b, offsetof(MaliGlassArgs, src1_va));
            nir_def *src1_pitch = load_pc_u32(&b, offsetof(MaliGlassArgs, src1_pitch_px));
            nir_def *src1_w = load_pc_u32(&b, offsetof(MaliGlassArgs, src1_w));
            nir_def *src1_h = load_pc_u32(&b, offsetof(MaliGlassArgs, src1_h));
            nir_def *u1 = nir_ffma(&b, flx, load_pc_f32(&b, offsetof(MaliGlassArgs, du1_dx)),
                                   load_pc_f32(&b, offsetof(MaliGlassArgs, u1)));
            nir_def *v1 = nir_ffma(&b, fly, load_pc_f32(&b, offsetof(MaliGlassArgs, dv1_dy)),
                                   load_pc_f32(&b, offsetof(MaliGlassArgs, v1)));
            nir_def *sd = sample_texture_2d(&b, src1_va, src1_pitch, src1_w, src1_h, flags1, u1, v1, false);
            nir_def *d_aa = nir_fdiv(&b, nir_channel(&b, sd, 0), aa);
            nir_def *cov = nir_fmul(&b, nir_fsat(&b, nir_fsub(&b, nir_imm_float(&b, 0.5f), d_aa)),
                                    nir_fsat(&b, nir_channel(&b, sd, 3)));
            nir_def *bmode = nir_iand_imm(&b, nir_ushr_imm(&b, blend_cfg, 22u), 0xFu);

            nir_push_if(&b, nir_fge(&b, zero, cov));
            {
                nir_store_var(&b, src_var, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f), 0xFu);
                nir_store_var(&b, skip_var, nir_ieq_imm(&b, bmode, MALI_BLEND_SOVER), 0x1u);
            }
            nir_push_else(&b, nullptr);
            {
                nir_def *rim = nir_fsat(&b, nir_fsub(&b, one, nir_fabs(&b, nir_fadd(&b, d_aa, one))));
                nir_def *has_t0 = nir_ine_imm(&b, nir_iand_imm(&b, gflags, MALI_GLASS_F_HAS_T0), 0u);
                nir_def *cm_ok = nir_ine_imm(&b, nir_iand_imm(&b, gflags, MALI_GLASS_F_CM_OK), 0u);
                nir_def *gop = load_pc_f32(&b, offsetof(MaliGlassArgs, glass_op));
                nir_def *mlc = load_pc_f32(&b, offsetof(MaliGlassArgs, glass_mlc));
                nir_def *cm0 = load_pc_vec4(&b, offsetof(MaliGlassArgs, glass_cm));
                nir_def *cm1 = load_pc_vec4(&b, offsetof(MaliGlassArgs, glass_cm) + 16u);
                nir_def *cm2 = load_pc_vec4(&b, offsetof(MaliGlassArgs, glass_cm) + 32u);

                nir_push_if(&b, has_t0);
                {
                    nir_def *src0_va = load_pc_u64(&b, offsetof(MaliGlassArgs, src0_va));
                    nir_def *src0_pitch = load_pc_u32(&b, offsetof(MaliGlassArgs, src0_pitch_px));
                    nir_def *src0_w = load_pc_u32(&b, offsetof(MaliGlassArgs, src0_w));
                    nir_def *src0_h = load_pc_u32(&b, offsetof(MaliGlassArgs, src0_h));
                    nir_def *c0 = sample_texture_2d(&b, src0_va, src0_pitch, src0_w, src0_h, flags0, u0, v0, false);

                    /* 4 diagonal taps at (u0 +- 1.5, v0 +- 1.5) in texels (raster_triangle.inc:475-480). */
                    nir_variable *vk = nir_local_variable_create(b.impl, glsl_int_type(), "gt_k");
                    nir_variable *vs4 = nir_local_variable_create(b.impl, glsl_vec4_type(), "gt_s4");
                    nir_store_var(&b, vk, nir_imm_int(&b, 0), 0x1u);
                    nir_store_var(&b, vs4, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f), 0xFu);
                    nir_loop *lp = nir_push_loop(&b);
                    {
                        nir_def *k = nir_load_var(&b, vk);
                        nir_break_if(&b, nir_ige_imm(&b, k, 4));
                        nir_def *su = nir_bcsel(&b, nir_ine_imm(&b, nir_iand_imm(&b, k, 1), 0),
                                                nir_fadd_imm(&b, u0, 1.5), nir_fadd_imm(&b, u0, -1.5));
                        nir_def *sv = nir_bcsel(&b, nir_ine_imm(&b, nir_iand_imm(&b, k, 2), 0),
                                                nir_fadd_imm(&b, v0, 1.5), nir_fadd_imm(&b, v0, -1.5));
                        nir_def *ck = sample_texture_2d(&b, src0_va, src0_pitch, src0_w, src0_h, flags0, su, sv, false);
                        nir_store_var(&b, vs4, nir_fadd(&b, nir_load_var(&b, vs4), ck), 0xFu);
                        nir_store_var(&b, vk, nir_iadd_imm(&b, k, 1), 0x1u);
                    }
                    nir_pop_loop(&b, lp);

                    nir_def *bg4 = nir_fadd(&b, nir_fmul_imm(&b, c0, 0.4), nir_fmul_imm(&b, nir_load_var(&b, vs4), 0.15));
                    nir_def *a0 = nir_channel(&b, bg4, 3);
                    nir_def *unpre = nir_iand(&b, nir_fgt_imm(&b, a0, 1e-4), nir_flt_imm(&b, a0, 0.999));
                    nir_def *rgb0 = nir_channels(&b, bg4, 0x7u);
                    nir_def *rgb = nir_bcsel(&b, unpre, nir_fdiv(&b, rgb0, nir_fmax(&b, a0, nir_imm_float(&b, 1e-4f))), rgb0);

                    /* cm_ok path (optional max_luma_complement + 3x4 face_cm + rimLift). */
                    nir_def *luma = nir_fadd(&b,
                                             nir_fadd(&b, nir_fmul_imm(&b, nir_channel(&b, rgb, 0), 0.212646),
                                                      nir_fmul_imm(&b, nir_channel(&b, rgb, 1), 0.715332)),
                                             nir_fmul_imm(&b, nir_channel(&b, rgb, 2), 0.0722046));
                    nir_def *s_l = nir_fsat(&b, nir_fsub(&b, one, nir_fmul(&b, luma, mlc)));
                    nir_def *k2 = nir_fadd(&b, one, nir_fmul_imm(&b, nir_fsub(&b, one, s_l), 0.300049));
                    nir_def *sl = nir_fmul(&b, s_l, luma);
                    nir_def *sl3 = nir_vec3(&b, sl, sl, sl);
                    nir_def *c_mlc = nir_fadd(&b, sl3, nir_fmul(&b, nir_fsub(&b, nir_fmul(&b, rgb, s_l), sl3), k2));
                    nir_def *c_in = nir_bcsel(&b, nir_flt(&b, zero, mlc), c_mlc, rgb);

                    nir_def *mr = nir_fadd(&b, nir_fdot3(&b, nir_channels(&b, cm0, 0x7u), c_in), nir_channel(&b, cm0, 3));
                    nir_def *mg = nir_fadd(&b, nir_fdot3(&b, nir_channels(&b, cm1, 0x7u), c_in), nir_channel(&b, cm1, 3));
                    nir_def *mb = nir_fadd(&b, nir_fdot3(&b, nir_channels(&b, cm2, 0x7u), c_in), nir_channel(&b, cm2, 3));
                    nir_def *gop_pos = nir_fmax(&b, gop, zero);
                    nir_def *rgb_cm = nir_fadd(&b, rgb, nir_fmul(&b, nir_fsub(&b, nir_vec3(&b, mr, mg, mb), rgb), gop_pos));
                    nir_def *rim_lift = nir_fmul_imm(&b, rim, 0.22);
                    nir_def *col_cm = vec4_with_alpha(
                        &b, nir_fmul(&b, nir_fsat(&b, nir_fadd(&b, rgb_cm, nir_fmul(&b, nir_fsub(&b, one3, rgb_cm), rim_lift))), cov),
                        cov);

                    nir_def *frost = nir_fadd_imm(&b, nir_fmul_imm(&b, rim, 0.25), 0.12);
                    nir_def *col_fr = vec4_with_alpha(
                        &b, nir_fmul(&b, nir_fsat(&b, nir_fadd(&b, rgb, nir_fmul(&b, nir_fsub(&b, one3, rgb), frost))), cov),
                        cov);
                    nir_store_var(&b, src_var, nir_bcsel(&b, cm_ok, col_cm, col_fr), 0xFu);
                }
                nir_push_else(&b, nullptr);
                {
                    nir_def *bias = nir_fsat(&b, nir_vec3(&b, nir_channel(&b, cm0, 3), nir_channel(&b, cm1, 3), nir_channel(&b, cm2, 3)));
                    nir_def *rim_lift = nir_fmul_imm(&b, rim, 0.25);
                    nir_def *a1 = nir_fmul(&b, cov, nir_fmax(&b, gop, nir_imm_float(&b, 0.35f)));
                    nir_def *c1 = vec4_with_alpha(
                        &b, nir_fmul(&b, nir_fsat(&b, nir_fadd(&b, bias, nir_fmul(&b, nir_fsub(&b, one3, bias), rim_lift))), a1), a1);
                    nir_def *q = q8_scalar(&b, nir_fmul(&b, nir_fadd_imm(&b, nir_fmul_imm(&b, rim, 0.30), 0.16), cov));
                    nir_def *c2 = nir_vec4(&b, q, q, q, q);
                    nir_store_var(&b, src_var, nir_bcsel(&b, nir_iand(&b, cm_ok, nir_flt(&b, zero, gop)), c1, c2), 0xFu);
                }
                nir_pop_if(&b, nullptr);
            }
            nir_pop_if(&b, nullptr);
        }
        nir_pop_if(&b, nullptr);

        nir_push_if(&b, nir_inot(&b, nir_load_var(&b, skip_var)));
        {
            nir_def *s = nir_load_var(&b, src_var);
            nir_def *daddr = pixel_addr(&b, dst_va, dst_pitch, x, y, dst_is_16f ? 8u : 4u);
            nir_def *dst_swap = nir_ine_imm(&b, nir_iand_imm(&b, flags0, MALI_QUAD_F_DST_SWAP_RB), 0u);
            nir_def *is_unbounded =
                dst_is_16f ? nir_ine_imm(&b, nir_iand_imm(&b, flags0, MALI_QUAD_F_UNBOUNDED), 0u) : nullptr;
            nir_variable *out_col = nir_local_variable_create(b.impl, glsl_vec4_type(), "out_col");
            emit_extended_blend(&b, s, daddr, blend_cfg, dst_swap, is_unbounded, dst_is_16f, out_col);
            store_dst_pixel(&b, nir_load_var(&b, out_col), daddr, dst_swap, is_unbounded, dst_is_16f);
        }
        nir_pop_if(&b, nullptr);
    }
    nir_pop_if(&b, nullptr);
    return b.shader;
}

/* Kernels 12..13: mali_vcm_{bgra8,rgba16f} (MFWS_OP_VCM, MFWS_OP_BVC, MFWS_BLEND_VCM). */
nir_shader *build_vcm_kernel(const char *name, const nir_shader_compiler_options *opts, bool dst_is_16f) {
    nir_builder b = make_cs_builder(name, opts);
    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *lx = nir_channel(&b, gid, 0);
    nir_def *ly = nir_channel(&b, gid, 1);

    nir_def *w = load_pc_u32(&b, offsetof(MaliVcmArgs, w));
    nir_def *h = load_pc_u32(&b, offsetof(MaliVcmArgs, h));
    nir_push_if(&b, nir_iand(&b, nir_ult(&b, lx, w), nir_ult(&b, ly, h)));
    {
        nir_def *dst_va = load_pc_u64(&b, offsetof(MaliVcmArgs, dst_va));
        nir_def *src0_va = load_pc_u64(&b, offsetof(MaliVcmArgs, src0_va));
        nir_def *src1_va = load_pc_u64(&b, offsetof(MaliVcmArgs, src1_va));
        nir_def *dst_pitch = load_pc_u32(&b, offsetof(MaliVcmArgs, dst_pitch_px));
        nir_def *src0_pitch = load_pc_u32(&b, offsetof(MaliVcmArgs, src0_pitch_px));
        nir_def *src1_pitch = load_pc_u32(&b, offsetof(MaliVcmArgs, src1_pitch_px));
        nir_def *x = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliVcmArgs, x0)), lx);
        nir_def *y = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliVcmArgs, y0)), ly);
        nir_def *src0_w = load_pc_u32(&b, offsetof(MaliVcmArgs, src0_w));
        nir_def *src0_h = load_pc_u32(&b, offsetof(MaliVcmArgs, src0_h));
        nir_def *src1_w = load_pc_u32(&b, offsetof(MaliVcmArgs, src1_w));
        nir_def *src1_h = load_pc_u32(&b, offsetof(MaliVcmArgs, src1_h));
        nir_def *flags0 = load_pc_u32(&b, offsetof(MaliVcmArgs, flags0));
        nir_def *flags1 = load_pc_u32(&b, offsetof(MaliVcmArgs, flags1));
        nir_def *blend_cfg = load_pc_u32(&b, offsetof(MaliVcmArgs, blend_cfg));
        nir_def *vcm_cfg = load_pc_u32(&b, offsetof(MaliVcmArgs, vcm_cfg));

        nir_def *flx = nir_u2f32(&b, lx);
        nir_def *fly = nir_u2f32(&b, ly);
        nir_def *u0 = nir_ffma(&b, flx, load_pc_f32(&b, offsetof(MaliVcmArgs, du0_dx)),
                               load_pc_f32(&b, offsetof(MaliVcmArgs, u0)));
        nir_def *v0 = nir_ffma(&b, fly, load_pc_f32(&b, offsetof(MaliVcmArgs, dv0_dy)),
                               load_pc_f32(&b, offsetof(MaliVcmArgs, v0)));
        nir_def *u1 = nir_ffma(&b, flx, load_pc_f32(&b, offsetof(MaliVcmArgs, du1_dx)),
                               load_pc_f32(&b, offsetof(MaliVcmArgs, u1)));
        nir_def *v1 = nir_ffma(&b, fly, load_pc_f32(&b, offsetof(MaliVcmArgs, dv1_dy)),
                               load_pc_f32(&b, offsetof(MaliVcmArgs, v1)));
        nir_def *col_a = load_pc_f32(&b, offsetof(MaliVcmArgs, col_a));

        nir_def *in0 = eval_vcm_stage(&b, src0_va, src0_pitch, src0_w, src0_h, flags0, u0, v0);
        nir_def *daddr = pixel_addr(&b, dst_va, dst_pitch, x, y, dst_is_16f ? 8u : 4u);
        nir_def *dst_swap = nir_ine_imm(&b, nir_iand_imm(&b, flags0, MALI_QUAD_F_DST_SWAP_RB), 0u);
        nir_def *is_unbounded =
            dst_is_16f ? nir_ine_imm(&b, nir_iand_imm(&b, flags0, MALI_QUAD_F_UNBOUNDED), 0u) : nullptr;
        nir_def *mode = nir_iand_imm(&b, vcm_cfg, MALI_VCM_MODE_MASK);
        nir_def *vcm_ok = nir_ine_imm(&b, nir_iand_imm(&b, vcm_cfg, MALI_VCM_F_OK), 0u);
        nir_def *one = nir_imm_float(&b, 1.0f);

        nir_variable *out_col = nir_local_variable_create(b.impl, glsl_vec4_type(), "vcm_out");
        nir_push_if(&b, nir_ult_imm(&b, mode, MALI_VCM_MODE_BLEND_SINGLE));
        {
            /* OP_VCM (0) or OP_BVC (1): vcm(dst or in1, in0.a * sat(col.a), clamp_rgb=true) + extended blend. */
            nir_variable *vsrc = nir_local_variable_create(b.impl, glsl_vec4_type(), "vsrc");
            nir_push_if(&b, nir_ieq_imm(&b, mode, MALI_VCM_MODE_OP_BVC));
            {
                nir_store_var(&b, vsrc, eval_vcm_stage(&b, src1_va, src1_pitch, src1_w, src1_h, flags1, u1, v1), 0xFu);
            }
            nir_push_else(&b, nullptr);
            {
                nir_def *d = dst_is_16f ? unpack_rgba16f(&b, nir_load_global(&b, 2, 32, daddr, .align_mul = 8))
                                        : unpack_u8x4(&b, nir_load_global(&b, 1, 32, daddr, .align_mul = 4), dst_swap);
                nir_store_var(&b, vsrc, d, 0xFu);
            }
            nir_pop_if(&b, nullptr);
            nir_def *x_col = nir_load_var(&b, vsrc);
            nir_def *k2 = nir_fmul(&b, nir_channel(&b, in0, 3), nir_fsat(&b, col_a));
            nir_def *faint_src = nir_bcsel(&b, nir_ieq_imm(&b, mode, MALI_VCM_MODE_OP_BVC), x_col, in0);
            nir_def *faint = nir_fmul_imm(&b, faint_src, 51.0 / 256.0);
            nir_def *s = nir_bcsel(&b, vcm_ok, eval_vcm(&b, x_col, k2, true), faint);
            emit_extended_blend(&b, s, daddr, blend_cfg, dst_swap, is_unbounded, dst_is_16f, out_col);
        }
        nir_push_else(&b, nullptr);
        {
            /* MFWS_BLEND_VCM (mode 2 = single-stage, mode 3 = 2-stage quad2): v = vcm(dst, sa, false), sover. */
            nir_def *a0 = nir_channel(&b, in0, 3);
            nir_variable *sa_var = nir_local_variable_create(b.impl, glsl_float_type(), "vcm_sa");
            nir_push_if(&b, nir_ieq_imm(&b, mode, MALI_VCM_MODE_BLEND_SINGLE));
            {
                nir_def *sa = nir_fmul(&b, a0, col_a);
                nir_def *is_sh = nir_ine_imm(&b, nir_iand_imm(&b, flags0, MALI_QUAD_F_OP_SHADOW), 0u);
                nir_def *is_s1a = nir_ine_imm(&b, nir_iand_imm(&b, flags0, MALI_QUAD_F_OP_S1A), 0u);
                nir_def *is_gain = nir_ine_imm(&b, nir_iand_imm(&b, flags0, MALI_QUAD_F_TF_GAIN), 0u);
                sa = nir_bcsel(&b, nir_ior(&b, is_sh, is_gain), a0, sa);
                sa = nir_bcsel(&b, is_s1a, nir_fmul(&b, col_a, nir_fsub(&b, one, a0)), sa);
                nir_store_var(&b, sa_var, sa, 0x1u);
            }
            nir_push_else(&b, nullptr);
            {
                nir_def *in1 = eval_vcm_stage(&b, src1_va, src1_pitch, src1_w, src1_h, flags1, u1, v1);
                nir_def *a1 = nir_channel(&b, in1, 3);
                nir_def *oma1 = nir_fsub(&b, one, a1);
                nir_def *op2 = nir_iand_imm(&b, nir_ushr_imm(&b, flags1, MALI_Q2_OP_SHIFT), 0x7u);
                nir_def *sa = nir_fmul(&b, nir_fmul(&b, a0, col_a),
                                       nir_bcsel(&b, nir_ieq_imm(&b, op2, MALI_Q2_OP_M1A), oma1, a1));
                sa = nir_bcsel(&b, nir_ieq_imm(&b, op2, MALI_Q2_OP_PNC),
                               nir_fmul(&b, col_a, nir_fmul(&b, a0, oma1)), sa);
                sa = nir_bcsel(&b, nir_ieq_imm(&b, op2, MALI_Q2_OP_ADD), nir_fsat(&b, nir_fadd(&b, a1, a0)), sa);
                sa = nir_bcsel(&b, nir_ieq_imm(&b, op2, MALI_Q2_OP_LRP), nir_flrp(&b, a1, a0, nir_fsat(&b, col_a)), sa);
                nir_store_var(&b, sa_var, sa, 0x1u);
            }
            nir_pop_if(&b, nullptr);

            nir_def *d = dst_is_16f ? unpack_rgba16f(&b, nir_load_global(&b, 2, 32, daddr, .align_mul = 8))
                                    : unpack_u8x4(&b, nir_load_global(&b, 1, 32, daddr, .align_mul = 4), dst_swap);
            nir_def *v = eval_vcm(&b, d, nir_load_var(&b, sa_var), false);
            nir_def *o = nir_fadd(&b, v, nir_fmul(&b, d, nir_fsub(&b, one, nir_channel(&b, v, 3))));
            nir_def *o_clamped = dst_is_16f
                                     ? nir_bcsel(&b, is_unbounded,
                                                 vec4_with_alpha(&b, nir_channels(&b, o, 0x7u),
                                                                 nir_fsat(&b, nir_channel(&b, o, 3))),
                                                 nir_fsat(&b, o))
                                     : nir_fsat(&b, o);
            nir_store_var(&b, out_col, nir_bcsel(&b, vcm_ok, o_clamped, d), 0xFu);
        }
        nir_pop_if(&b, nullptr);

        store_dst_pixel(&b, nir_load_var(&b, out_col), daddr, dst_swap, is_unbounded, dst_is_16f);
    }
    nir_pop_if(&b, nullptr);
    return b.shader;
}

/* Kernels 14..15: mali_blur_{bgra8,rgba16f} (MFWS_OP_BLUR: 1..8 taps, sym 0/1/2, div_a, edr). */
nir_shader *build_blur_kernel(const char *name, const nir_shader_compiler_options *opts, bool dst_is_16f) {
    nir_builder b = make_cs_builder(name, opts);
    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *lx = nir_channel(&b, gid, 0);
    nir_def *ly = nir_channel(&b, gid, 1);

    nir_def *w = load_pc_u32(&b, offsetof(MaliBlurArgs, w));
    nir_def *h = load_pc_u32(&b, offsetof(MaliBlurArgs, h));
    nir_push_if(&b, nir_iand(&b, nir_ult(&b, lx, w), nir_ult(&b, ly, h)));
    {
        nir_def *dst_va = load_pc_u64(&b, offsetof(MaliBlurArgs, dst_va));
        nir_def *src_va = load_pc_u64(&b, offsetof(MaliBlurArgs, src_va));
        nir_def *dst_pitch = load_pc_u32(&b, offsetof(MaliBlurArgs, dst_pitch_px));
        nir_def *src_pitch = load_pc_u32(&b, offsetof(MaliBlurArgs, src_pitch_px));
        nir_def *x = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliBlurArgs, x0)), lx);
        nir_def *y = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliBlurArgs, y0)), ly);
        nir_def *src_w = load_pc_u32(&b, offsetof(MaliBlurArgs, src_w));
        nir_def *src_h = load_pc_u32(&b, offsetof(MaliBlurArgs, src_h));
        nir_def *flags = load_pc_u32(&b, offsetof(MaliBlurArgs, flags));
        nir_def *blend_cfg = load_pc_u32(&b, offsetof(MaliBlurArgs, blend_cfg));
        nir_def *taps = load_pc_u32(&b, offsetof(MaliBlurArgs, taps));
        nir_def *bflags = load_pc_u32(&b, offsetof(MaliBlurArgs, blur_flags));
        nir_def *edr = load_pc_f32(&b, offsetof(MaliBlurArgs, edr));

        nir_def *u0 = nir_ffma(&b, nir_u2f32(&b, lx), load_pc_f32(&b, offsetof(MaliBlurArgs, du_dx)),
                               load_pc_f32(&b, offsetof(MaliBlurArgs, u0)));
        nir_def *v0 = nir_ffma(&b, nir_u2f32(&b, ly), load_pc_f32(&b, offsetof(MaliBlurArgs, dv_dy)),
                               load_pc_f32(&b, offsetof(MaliBlurArgs, v0)));
        nir_def *sym = nir_iand_imm(&b, nir_ushr_imm(&b, bflags, MALI_BLUR_F_SYM_SHIFT), 3u);

        nir_variable *vk = nir_local_variable_create(b.impl, glsl_uint_type(), "bl_k");
        nir_variable *vacc = nir_local_variable_create(b.impl, glsl_vec4_type(), "bl_acc");
        nir_store_var(&b, vk, nir_imm_int(&b, 0), 0x1u);
        nir_store_var(&b, vacc, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f), 0xFu);

        nir_loop *lp = nir_push_loop(&b);
        {
            nir_def *k = nir_load_var(&b, vk);
            nir_break_if(&b, nir_uge(&b, k, taps));

            nir_def *ox = load_pc_f32(&b, offsetof(MaliBlurArgs, off));
            nir_def *oy = load_pc_f32(&b, offsetof(MaliBlurArgs, off) + 4u);
            nir_def *wk = load_pc_f32(&b, offsetof(MaliBlurArgs, weight));
            for (uint32_t i = 1u; i < 8u; ++i) {
                nir_def *eq = nir_ieq_imm(&b, k, i);
                ox = nir_bcsel(&b, eq, load_pc_f32(&b, offsetof(MaliBlurArgs, off) + i * 8u), ox);
                oy = nir_bcsel(&b, eq, load_pc_f32(&b, offsetof(MaliBlurArgs, off) + i * 8u + 4u), oy);
                wk = nir_bcsel(&b, eq, load_pc_f32(&b, offsetof(MaliBlurArgs, weight) + i * 4u), wk);
            }

            /* Inner sub-loop over 1 (sym=0), 2 (sym=1), or 4 (sym=2) symmetric mirror taps. */
            nir_def *n_sub = nir_bcsel(&b, nir_ieq_imm(&b, sym, 2u), nir_imm_int(&b, 4),
                                       nir_bcsel(&b, nir_ieq_imm(&b, sym, 1u), nir_imm_int(&b, 2), nir_imm_int(&b, 1)));
            nir_variable *vj = nir_local_variable_create(b.impl, glsl_uint_type(), "bl_j");
            nir_variable *vsum = nir_local_variable_create(b.impl, glsl_vec4_type(), "bl_sum");
            nir_store_var(&b, vj, nir_imm_int(&b, 0), 0x1u);
            nir_store_var(&b, vsum, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f), 0xFu);
            nir_loop *slp = nir_push_loop(&b);
            {
                nir_def *j = nir_load_var(&b, vj);
                nir_break_if(&b, nir_uge(&b, j, n_sub));
                /* sym=1: j=0 -> (+ox,+oy), j=1 -> (-ox,-oy).
                 * sym=2: j=0 -> (+,+), j=1 -> (+,-), j=2 -> (-,+), j=3 -> (-,-). */
                nir_def *neg_x = nir_bcsel(&b, nir_ieq_imm(&b, sym, 2u),
                                           nir_ine_imm(&b, nir_iand_imm(&b, j, 2u), 0u),
                                           nir_ieq_imm(&b, j, 1u));
                nir_def *neg_y = nir_bcsel(&b, nir_ieq_imm(&b, sym, 2u),
                                           nir_ine_imm(&b, nir_iand_imm(&b, j, 1u), 0u),
                                           nir_ieq_imm(&b, j, 1u));
                nir_def *tu = nir_bcsel(&b, neg_x, nir_fsub(&b, u0, ox), nir_fadd(&b, u0, ox));
                nir_def *tv = nir_bcsel(&b, neg_y, nir_fsub(&b, v0, oy), nir_fadd(&b, v0, oy));
                nir_def *c = sample_texture_2d(&b, src_va, src_pitch, src_w, src_h, flags, tu, tv, false);
                nir_store_var(&b, vsum, nir_fadd(&b, nir_load_var(&b, vsum), c), 0xFu);
                nir_store_var(&b, vj, nir_iadd_imm(&b, j, 1u), 0x1u);
            }
            nir_pop_loop(&b, slp);

            nir_store_var(&b, vacc, nir_ffma(&b, nir_load_var(&b, vsum), wk, nir_load_var(&b, vacc)), 0xFu);
            nir_store_var(&b, vk, nir_iadd_imm(&b, k, 1u), 0x1u);
        }
        nir_pop_loop(&b, lp);

        nir_def *acc = nir_load_var(&b, vacc);
        nir_def *div_a = nir_ine_imm(&b, nir_iand_imm(&b, bflags, MALI_BLUR_F_DIV_A), 0u);
        nir_def *inv_a = nir_fdiv(&b, nir_imm_float(&b, 1.0f),
                                  nir_fmax(&b, nir_channel(&b, acc, 3), nir_imm_float(&b, 0.001f)));
        acc = nir_bcsel(&b, div_a, nir_fmul(&b, acc, inv_a), acc);
        nir_def *s = vec4_with_alpha(&b, nir_fmul(&b, nir_channels(&b, acc, 0x7u), edr), nir_channel(&b, acc, 3));

        nir_def *daddr = pixel_addr(&b, dst_va, dst_pitch, x, y, dst_is_16f ? 8u : 4u);
        nir_def *dst_swap = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_DST_SWAP_RB), 0u);
        nir_def *is_unbounded =
            dst_is_16f ? nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_UNBOUNDED), 0u) : nullptr;
        nir_variable *out_col = nir_local_variable_create(b.impl, glsl_vec4_type(), "out_col");
        emit_extended_blend(&b, s, daddr, blend_cfg, dst_swap, is_unbounded, dst_is_16f, out_col);
        store_dst_pixel(&b, nir_load_var(&b, out_col), daddr, dst_swap, is_unbounded, dst_is_16f);
    }
    nir_pop_if(&b, nullptr);
    return b.shader;
}

} // namespace malum_mali_nir
