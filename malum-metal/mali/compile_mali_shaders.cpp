/* Offline NIR -> ARM Mali-G610 (Valhall Gen 10) compute compositor shader compiler.
 *
 * Uses Mesa 26.3.2 libpanfrost_compiler (pan_preprocess_nir / pan_postprocess_nir /
 * pan_shader_compile) targeting Mali-G610 MP4 (GPU_ID 0xA8670005, arch 10) to emit a
 * self-contained C header (malum_mali_programs.h) with Valhall binaries & SPD metadata.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "mali_comp_abi.h"

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"
extern "C" {
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/model/pan_model.h"
}

namespace {

constexpr uint64_t kMaliG610GpuId = 0xA8670005ULL;
constexpr unsigned kMaliG610Arch = 10u;

nir_def *load_pc_u32(nir_builder *b, uint32_t byte_off) {
    return nir_load_push_constant(b, 1, 32, nir_imm_int(b, static_cast<int>(byte_off)), .base = 0, .range = 0);
}

nir_def *load_pc_u64(nir_builder *b, uint32_t byte_off) {
    nir_def *lo = load_pc_u32(b, byte_off);
    nir_def *hi = load_pc_u32(b, byte_off + 4u);
    return nir_pack_64_2x32_split(b, lo, hi);
}

nir_def *load_pc_f32(nir_builder *b, uint32_t byte_off) { return load_pc_u32(b, byte_off); }

nir_def *pixel_addr(nir_builder *b, nir_def *base_va, nir_def *pitch_px, nir_def *x, nir_def *y, uint32_t bpp) {
    nir_def *idx = nir_iadd(b, nir_imul(b, y, pitch_px), x);
    nir_def *byte_off = nir_imul_imm(b, nir_u2u64(b, idx), bpp);
    return nir_iadd(b, base_va, byte_off);
}

/* Unpack 32-bit BGRA8 (or RGBA8 when swap_rb != 0) into float4 (R, G, B, A) in [0, 1]. */
nir_def *unpack_u8x4(nir_builder *b, nir_def *word, nir_def *swap_rb) {
    nir_def *c0 = nir_fmul_imm(b, nir_u2f32(b, nir_iand_imm(b, word, 0xFFu)), 1.0 / 255.0);
    nir_def *c1 = nir_fmul_imm(b, nir_u2f32(b, nir_iand_imm(b, nir_ushr_imm(b, word, 8u), 0xFFu)), 1.0 / 255.0);
    nir_def *c2 = nir_fmul_imm(b, nir_u2f32(b, nir_iand_imm(b, nir_ushr_imm(b, word, 16u), 0xFFu)), 1.0 / 255.0);
    nir_def *c3 = nir_fmul_imm(b, nir_u2f32(b, nir_ushr_imm(b, word, 24u)), 1.0 / 255.0);
    nir_def *r = nir_bcsel(b, swap_rb, c0, c2);
    nir_def *b_ch = nir_bcsel(b, swap_rb, c2, c0);
    return nir_vec4(b, r, c1, b_ch, c3);
}

/* Pack float4 (R, G, B, A) clamped to [0, 1] into 32-bit BGRA8 (or RGBA8 when swap_rb != 0). */
nir_def *pack_u8x4(nir_builder *b, nir_def *rgba, nir_def *swap_rb) {
    nir_def *clamped = nir_fsat(b, rgba);
    nir_def *scaled = nir_fadd_imm(b, nir_fmul_imm(b, clamped, 255.0), 0.5);
    nir_def *u = nir_f2u32(b, scaled);
    nir_def *r = nir_channel(b, u, 0);
    nir_def *g = nir_channel(b, u, 1);
    nir_def *bl = nir_channel(b, u, 2);
    nir_def *a = nir_channel(b, u, 3);
    nir_def *ch0 = nir_bcsel(b, swap_rb, r, bl);
    nir_def *ch2 = nir_bcsel(b, swap_rb, bl, r);
    return nir_ior(b, nir_ior(b, ch0, nir_ishl_imm(b, g, 8u)),
                   nir_ior(b, nir_ishl_imm(b, ch2, 16u), nir_ishl_imm(b, a, 24u)));
}

/* Unpack RGBA16Float (2 x uint32) into float4 (R, G, B, A). */
nir_def *unpack_rgba16f(nir_builder *b, nir_def *u2) {
    nir_def *rg = nir_unpack_half_2x16(b, nir_channel(b, u2, 0));
    nir_def *ba = nir_unpack_half_2x16(b, nir_channel(b, u2, 1));
    return nir_vec4(b, nir_channel(b, rg, 0), nir_channel(b, rg, 1), nir_channel(b, ba, 0), nir_channel(b, ba, 1));
}

/* Pack float4 (R, G, B, A) into RGBA16Float (2 x uint32). */
nir_def *pack_rgba16f(nir_builder *b, nir_def *rgba) {
    nir_def *rg = nir_pack_half_2x16(b, nir_vec2(b, nir_channel(b, rgba, 0), nir_channel(b, rgba, 1)));
    nir_def *ba = nir_pack_half_2x16(b, nir_vec2(b, nir_channel(b, rgba, 2), nir_channel(b, rgba, 3)));
    return nir_vec2(b, rg, ba);
}

/* Exact IEC 61966-2-1 linear -> sRGB transfer for one float scalar, clamped to [0, 1]. */
nir_def *linear_to_srgb_scalar(nir_builder *b, nir_def *x) {
    nir_def *c = nir_fsat(b, x);
    nir_def *lo = nir_fmul_imm(b, c, 12.92);
    /* pow(c, 1/2.4) = exp2(log2(max(c, 1e-6)) * (1/2.4)) avoids log2(0) NaNs. */
    nir_def *safe = nir_fmax(b, c, nir_imm_float(b, 1e-6f));
    nir_def *hi = nir_fadd_imm(b, nir_fmul_imm(b, nir_fexp2(b, nir_fmul_imm(b, nir_flog2(b, safe), 1.0 / 2.4)), 1.055),
                               -0.055);
    return nir_bcsel(b, nir_fle_imm(b, c, 0.0031308), lo, hi);
}

/* Exact IEC 61966-2-1 sRGB -> linear transfer for one float scalar, clamped to [0, 1]. */
nir_def *srgb_to_linear_scalar(nir_builder *b, nir_def *x) {
    nir_def *c = nir_fsat(b, x);
    nir_def *lo = nir_fmul_imm(b, c, 1.0 / 12.92);
    nir_def *base = nir_fmax(b, nir_fmul_imm(b, nir_fadd_imm(b, c, 0.055), 1.0 / 1.055), nir_imm_float(b, 1e-6f));
    nir_def *hi = nir_fexp2(b, nir_fmul_imm(b, nir_flog2(b, base), 2.4));
    return nir_bcsel(b, nir_fle_imm(b, c, 0.04045), lo, hi);
}

nir_builder make_cs_builder(const char *name, const nir_shader_compiler_options *opts) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "%s", name);
    b.shader->info.workgroup_size[0] = MALI_COMP_WG_X;
    b.shader->info.workgroup_size[1] = MALI_COMP_WG_Y;
    b.shader->info.workgroup_size[2] = MALI_COMP_WG_Z;
    return b;
}

/* Kernel 1: mali_clear_bgra8 */
nir_shader *build_clear_bgra8(const nir_shader_compiler_options *opts) {
    nir_builder b = make_cs_builder("mali_clear_bgra8", opts);
    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *lx = nir_channel(&b, gid, 0);
    nir_def *ly = nir_channel(&b, gid, 1);

    nir_def *w = load_pc_u32(&b, offsetof(MaliClearBgra8Args, w));
    nir_def *h = load_pc_u32(&b, offsetof(MaliClearBgra8Args, h));
    nir_push_if(&b, nir_iand(&b, nir_ult(&b, lx, w), nir_ult(&b, ly, h)));
    {
        nir_def *dst_va = load_pc_u64(&b, offsetof(MaliClearBgra8Args, dst_va));
        nir_def *pitch = load_pc_u32(&b, offsetof(MaliClearBgra8Args, dst_pitch_px));
        nir_def *x0 = load_pc_u32(&b, offsetof(MaliClearBgra8Args, x0));
        nir_def *y0 = load_pc_u32(&b, offsetof(MaliClearBgra8Args, y0));
        nir_def *bgra = load_pc_u32(&b, offsetof(MaliClearBgra8Args, bgra));
        nir_def *addr = pixel_addr(&b, dst_va, pitch, nir_iadd(&b, x0, lx), nir_iadd(&b, y0, ly), 4u);
        nir_store_global(&b, bgra, addr, .align_mul = 4);
    }
    nir_pop_if(&b, nullptr);
    return b.shader;
}

/* Kernel 2: mali_clear_rgba16f */
nir_shader *build_clear_rgba16f(const nir_shader_compiler_options *opts) {
    nir_builder b = make_cs_builder("mali_clear_rgba16f", opts);
    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *lx = nir_channel(&b, gid, 0);
    nir_def *ly = nir_channel(&b, gid, 1);

    nir_def *w = load_pc_u32(&b, offsetof(MaliClearRgba16fArgs, w));
    nir_def *h = load_pc_u32(&b, offsetof(MaliClearRgba16fArgs, h));
    nir_push_if(&b, nir_iand(&b, nir_ult(&b, lx, w), nir_ult(&b, ly, h)));
    {
        nir_def *dst_va = load_pc_u64(&b, offsetof(MaliClearRgba16fArgs, dst_va));
        nir_def *pitch = load_pc_u32(&b, offsetof(MaliClearRgba16fArgs, dst_pitch_px));
        nir_def *x0 = load_pc_u32(&b, offsetof(MaliClearRgba16fArgs, x0));
        nir_def *y0 = load_pc_u32(&b, offsetof(MaliClearRgba16fArgs, y0));
        nir_def *rg = load_pc_u32(&b, offsetof(MaliClearRgba16fArgs, rg16f));
        nir_def *ba = load_pc_u32(&b, offsetof(MaliClearRgba16fArgs, ba16f));
        nir_def *addr = pixel_addr(&b, dst_va, pitch, nir_iadd(&b, x0, lx), nir_iadd(&b, y0, ly), 8u);
        nir_store_global(&b, nir_vec2(&b, rg, ba), addr, .align_mul = 8);
    }
    nir_pop_if(&b, nullptr);
    return b.shader;
}

/* Kernel 3: mali_blit_16f_to_bgra8 (RGBA16F linear -> sRGB BGRA8 scanout blit) */
nir_shader *build_blit_16f_to_bgra8(const nir_shader_compiler_options *opts) {
    nir_builder b = make_cs_builder("mali_blit_16f_to_bgra8", opts);
    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *lx = nir_channel(&b, gid, 0);
    nir_def *ly = nir_channel(&b, gid, 1);

    nir_def *w = load_pc_u32(&b, offsetof(MaliBlit16fToBgra8Args, w));
    nir_def *h = load_pc_u32(&b, offsetof(MaliBlit16fToBgra8Args, h));
    nir_push_if(&b, nir_iand(&b, nir_ult(&b, lx, w), nir_ult(&b, ly, h)));
    {
        nir_def *dst_va = load_pc_u64(&b, offsetof(MaliBlit16fToBgra8Args, dst_va));
        nir_def *src_va = load_pc_u64(&b, offsetof(MaliBlit16fToBgra8Args, src_va));
        nir_def *dst_pitch = load_pc_u32(&b, offsetof(MaliBlit16fToBgra8Args, dst_pitch_px));
        nir_def *src_pitch = load_pc_u32(&b, offsetof(MaliBlit16fToBgra8Args, src_pitch_px));
        nir_def *x = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliBlit16fToBgra8Args, x0)), lx);
        nir_def *y = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliBlit16fToBgra8Args, y0)), ly);

        nir_def *saddr = pixel_addr(&b, src_va, src_pitch, x, y, 8u);
        nir_def *raw = nir_load_global(&b, 2, 32, saddr, .align_mul = 8);
        nir_def *lin = unpack_rgba16f(&b, raw);
        nir_def *sr = linear_to_srgb_scalar(&b, nir_channel(&b, lin, 0));
        nir_def *sg = linear_to_srgb_scalar(&b, nir_channel(&b, lin, 1));
        nir_def *sb = linear_to_srgb_scalar(&b, nir_channel(&b, lin, 2));
        nir_def *srgb = nir_vec4(&b, sr, sg, sb, nir_imm_float(&b, 1.0f));
        nir_def *packed = pack_u8x4(&b, srgb, nir_imm_false(&b));

        nir_def *daddr = pixel_addr(&b, dst_va, dst_pitch, x, y, 4u);
        nir_store_global(&b, packed, daddr, .align_mul = 4);
    }
    nir_pop_if(&b, nullptr);
    return b.shader;
}

/* Fetch one clamped texel from BGRA8/RGBA8, R8, or RGBA16F source into float4 in destination color space. */
nir_def *fetch_texel(nir_builder *b, nir_def *src_va, nir_def *src_pitch, nir_def *tx, nir_def *ty,
                     nir_def *src_w, nir_def *src_h, nir_def *flags, bool dst_is_16f) {
    nir_def *cx = nir_iclamp(b, tx, nir_imm_int(b, 0), nir_iadd_imm(b, src_w, -1));
    nir_def *cy = nir_iclamp(b, ty, nir_imm_int(b, 0), nir_iadd_imm(b, src_h, -1));

    nir_def *is_r8 = nir_ine_imm(b, nir_iand_imm(b, flags, MALI_QUAD_F_SRC_R8), 0u);
    nir_def *is_16f = nir_ine_imm(b, nir_iand_imm(b, flags, MALI_QUAD_F_SRC_16F), 0u);
    nir_def *swap_rb = nir_ine_imm(b, nir_iand_imm(b, flags, MALI_QUAD_F_SWAP_RB), 0u);

    nir_variable *res = nir_local_variable_create(b->impl, glsl_vec4_type(), "texel");
    nir_push_if(b, is_r8);
    {
        /* Read aligned 32-bit word and extract byte so we never emit unaligned 8-bit global loads. */
        nir_def *boff = nir_iadd(b, nir_imul(b, cy, src_pitch), cx);
        nir_def *word_off = nir_iand_imm(b, boff, ~3u);
        nir_def *shift = nir_ishl_imm(b, nir_iand_imm(b, boff, 3u), 3u);
        nir_def *w32 = nir_load_global(b, 1, 32, nir_iadd(b, src_va, nir_u2u64(b, word_off)), .align_mul = 4);
        nir_def *v = nir_fmul_imm(b, nir_u2f32(b, nir_iand_imm(b, nir_ushr(b, w32, shift), 0xFFu)), 1.0 / 255.0);
        nir_store_var(b, res, nir_vec4(b, v, v, v, v), 0xFu);
    }
    nir_push_else(b, nullptr);
    {
        nir_push_if(b, is_16f);
        {
            nir_def *raw = nir_load_global(b, 2, 32, pixel_addr(b, src_va, src_pitch, cx, cy, 8u), .align_mul = 8);
            nir_def *lin = unpack_rgba16f(b, raw);
            if (!dst_is_16f) {
                lin = nir_vec4(b, linear_to_srgb_scalar(b, nir_channel(b, lin, 0)),
                               linear_to_srgb_scalar(b, nir_channel(b, lin, 1)),
                               linear_to_srgb_scalar(b, nir_channel(b, lin, 2)), nir_fsat(b, nir_channel(b, lin, 3)));
            }
            nir_store_var(b, res, lin, 0xFu);
        }
        nir_push_else(b, nullptr);
        {
            nir_def *w32 = nir_load_global(b, 1, 32, pixel_addr(b, src_va, src_pitch, cx, cy, 4u), .align_mul = 4);
            nir_def *c = unpack_u8x4(b, w32, swap_rb);
            if (dst_is_16f) {
                c = nir_vec4(b, srgb_to_linear_scalar(b, nir_channel(b, c, 0)),
                             srgb_to_linear_scalar(b, nir_channel(b, c, 1)),
                             srgb_to_linear_scalar(b, nir_channel(b, c, 2)), nir_channel(b, c, 3));
            }
            nir_store_var(b, res, c, 0xFu);
        }
        nir_pop_if(b, nullptr);
    }
    nir_pop_if(b, nullptr);
    return nir_load_var(b, res);
}

/* Kernel 4 & 5: mali_quad_bgra8 / mali_quad_rgba16f (unified solid/textured quad + SOVER blend) */
nir_shader *build_quad_kernel(const char *name, const nir_shader_compiler_options *opts, bool dst_is_16f) {
    nir_builder b = make_cs_builder(name, opts);
    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *lx = nir_channel(&b, gid, 0);
    nir_def *ly = nir_channel(&b, gid, 1);

    nir_def *w = load_pc_u32(&b, offsetof(MaliQuadArgs, w));
    nir_def *h = load_pc_u32(&b, offsetof(MaliQuadArgs, h));
    nir_push_if(&b, nir_iand(&b, nir_ult(&b, lx, w), nir_ult(&b, ly, h)));
    {
        nir_def *dst_va = load_pc_u64(&b, offsetof(MaliQuadArgs, dst_va));
        nir_def *src_va = load_pc_u64(&b, offsetof(MaliQuadArgs, src_va));
        nir_def *dst_pitch = load_pc_u32(&b, offsetof(MaliQuadArgs, dst_pitch_px));
        nir_def *src_pitch = load_pc_u32(&b, offsetof(MaliQuadArgs, src_pitch_px));
        nir_def *x = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliQuadArgs, x0)), lx);
        nir_def *y = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliQuadArgs, y0)), ly);
        nir_def *src_w = load_pc_u32(&b, offsetof(MaliQuadArgs, src_w));
        nir_def *src_h = load_pc_u32(&b, offsetof(MaliQuadArgs, src_h));
        nir_def *flags = load_pc_u32(&b, offsetof(MaliQuadArgs, flags));

        nir_def *col = nir_vec4(&b, load_pc_f32(&b, offsetof(MaliQuadArgs, col_r)),
                                load_pc_f32(&b, offsetof(MaliQuadArgs, col_g)),
                                load_pc_f32(&b, offsetof(MaliQuadArgs, col_b)),
                                load_pc_f32(&b, offsetof(MaliQuadArgs, col_a)));

        nir_variable *src_col = nir_local_variable_create(b.impl, glsl_vec4_type(), "src_col");
        nir_def *is_solid = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_SOLID), 0u);
        nir_push_if(&b, is_solid);
        {
            nir_store_var(&b, src_col, col, 0xFu);
        }
        nir_push_else(&b, nullptr);
        {
            nir_def *u = nir_ffma(&b, nir_u2f32(&b, lx), load_pc_f32(&b, offsetof(MaliQuadArgs, du_dx)),
                                  load_pc_f32(&b, offsetof(MaliQuadArgs, u0)));
            nir_def *v = nir_ffma(&b, nir_u2f32(&b, ly), load_pc_f32(&b, offsetof(MaliQuadArgs, dv_dy)),
                                  load_pc_f32(&b, offsetof(MaliQuadArgs, v0)));
            nir_def *is_bilin = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_BILINEAR), 0u);
            nir_variable *sampled = nir_local_variable_create(b.impl, glsl_vec4_type(), "sampled");

            nir_push_if(&b, is_bilin);
            {
                nir_def *uf = nir_fadd_imm(&b, u, -0.5);
                nir_def *vf = nir_fadd_imm(&b, v, -0.5);
                nir_def *fl_u = nir_ffloor(&b, uf);
                nir_def *fl_v = nir_ffloor(&b, vf);
                nir_def *fx = nir_fsub(&b, uf, fl_u);
                nir_def *fy = nir_fsub(&b, vf, fl_v);
                nir_def *ix0 = nir_f2i32(&b, fl_u);
                nir_def *iy0 = nir_f2i32(&b, fl_v);
                nir_def *ix1 = nir_iadd_imm(&b, ix0, 1);
                nir_def *iy1 = nir_iadd_imm(&b, iy0, 1);

                nir_def *t00 = fetch_texel(&b, src_va, src_pitch, ix0, iy0, src_w, src_h, flags, dst_is_16f);
                nir_def *t10 = fetch_texel(&b, src_va, src_pitch, ix1, iy0, src_w, src_h, flags, dst_is_16f);
                nir_def *t01 = fetch_texel(&b, src_va, src_pitch, ix0, iy1, src_w, src_h, flags, dst_is_16f);
                nir_def *t11 = fetch_texel(&b, src_va, src_pitch, ix1, iy1, src_w, src_h, flags, dst_is_16f);
                nir_def *top = nir_flrp(&b, t00, t10, fx);
                nir_def *bot = nir_flrp(&b, t01, t11, fx);
                nir_store_var(&b, sampled, nir_flrp(&b, top, bot, fy), 0xFu);
            }
            nir_push_else(&b, nullptr);
            {
                nir_def *ix = nir_f2i32(&b, nir_ffloor(&b, u));
                nir_def *iy = nir_f2i32(&b, nir_ffloor(&b, v));
                nir_store_var(&b, sampled,
                              fetch_texel(&b, src_va, src_pitch, ix, iy, src_w, src_h, flags, dst_is_16f), 0xFu);
            }
            nir_pop_if(&b, nullptr);

            nir_def *t = nir_load_var(&b, sampled);
            nir_def *is_xrg = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_SRC_XRG), 0u);
            nir_def *ta = nir_bcsel(&b, is_xrg, nir_imm_float(&b, 1.0f), nir_channel(&b, t, 3));
            nir_def *t_adj = nir_vec4(&b, nir_channel(&b, t, 0), nir_channel(&b, t, 1), nir_channel(&b, t, 2), ta);
            nir_store_var(&b, src_col, nir_fmul(&b, t_adj, col), 0xFu);
        }
        nir_pop_if(&b, nullptr);

        nir_def *s = nir_load_var(&b, src_col);
        nir_def *is_sover = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_SOVER), 0u);
        nir_def *daddr = pixel_addr(&b, dst_va, dst_pitch, x, y, dst_is_16f ? 8u : 4u);
        nir_def *dst_swap = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_DST_SWAP_RB), 0u);

        nir_variable *out_col = nir_local_variable_create(b.impl, glsl_vec4_type(), "out_col");
        nir_push_if(&b, is_sover);
        {
            nir_def *d = dst_is_16f ? unpack_rgba16f(&b, nir_load_global(&b, 2, 32, daddr, .align_mul = 8))
                                    : unpack_u8x4(&b, nir_load_global(&b, 1, 32, daddr, .align_mul = 4), dst_swap);
            nir_def *inv_a = nir_fsub(&b, nir_imm_float(&b, 1.0f), nir_fsat(&b, nir_channel(&b, s, 3)));
            nir_store_var(&b, out_col, nir_ffma(&b, d, inv_a, s), 0xFu);
        }
        nir_push_else(&b, nullptr);
        {
            nir_store_var(&b, out_col, s, 0xFu);
        }
        nir_pop_if(&b, nullptr);

        nir_def *final_c = nir_load_var(&b, out_col);
        if (dst_is_16f) {
            nir_store_global(&b, pack_rgba16f(&b, final_c), daddr, .align_mul = 8);
        } else {
            nir_store_global(&b, pack_u8x4(&b, final_c, dst_swap), daddr, .align_mul = 4);
        }
    }
    nir_pop_if(&b, nullptr);
    return b.shader;
}

struct EmittedProgram {
    std::string name;
    std::vector<uint64_t> qwords;
    uint16_t preload = 0;
    uint16_t work_regs = 0;
    uint32_t tls_size = 0;
    uint32_t fau_slots = 0;
    uint8_t reg_alloc = 0;
};

EmittedProgram compile_one(const struct pan_model *model, nir_shader *nir, uint32_t push_bytes) {
    struct pan_compile_inputs inputs{};
    inputs.arch = kMaliG610Arch;
    inputs.model = model;
    inputs.fau.reserved = push_bytes / 4u;
    inputs.fau.pushable_ubos = 0u;
    inputs.fau.promote_immediates = false;

    struct pan_shader_info info{};
    struct util_dynarray binary = UTIL_DYNARRAY_INIT;

    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    pan_preprocess_nir(nir, kMaliG610Arch);
    pan_postprocess_nir(nir, &inputs, &info);
    pan_shader_compile(nir, &inputs, &binary, &info);

    const std::string name = nir->info.name ? nir->info.name : "unnamed";
    ralloc_free(nir);

    if (binary.size == 0 || (binary.size % 8u) != 0u) {
        std::fprintf(stderr, "ERROR: %s produced invalid binary size %u\n", name.c_str(), binary.size);
        std::exit(1);
    }
    if (info.tls_size != 0u) {
        std::fprintf(stderr, "ERROR: %s spilled to TLS (%u B); keep compositor shaders TLS-free\n",
                     name.c_str(), info.tls_size);
        std::exit(1);
    }

    EmittedProgram out;
    out.name = name;
    out.qwords.resize(binary.size / 8u);
    std::memcpy(out.qwords.data(), binary.data, binary.size);
    out.preload = static_cast<uint16_t>((info.preload >> 48) & 0xFFFFULL);
    out.work_regs = static_cast<uint16_t>(info.work_reg_count);
    out.tls_size = info.tls_size;
    /* Account for any extra FAU words beyond reserved push constants (should equal reserved). */
    const uint32_t total_words = (info.fau.count > inputs.fau.reserved) ? info.fau.count : inputs.fau.reserved;
    out.fau_slots = (total_words + 1u) / 2u;
    out.reg_alloc = (info.work_reg_count <= 32u) ? 2u : 0u; /* v10.xml: 2 = 32/thread, 0 = 64/thread */

    util_dynarray_fini(&binary);
    return out;
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <out_header.h>\n", argv[0]);
        return 1;
    }

    const struct pan_model *model = pan_get_model(kMaliG610GpuId, 0u, 4u, 0ULL);
    if (!model) {
        std::fprintf(stderr, "ERROR: pan_get_model(0x%llx) failed\n", (unsigned long long)kMaliG610GpuId);
        return 1;
    }
    const nir_shader_compiler_options *opts =
        pan_get_nir_shader_compiler_options(kMaliG610Arch, MESA_SHADER_COMPUTE, false);

    std::vector<EmittedProgram> progs;
    progs.push_back(compile_one(model, build_clear_bgra8(opts), sizeof(MaliClearBgra8Args)));
    progs.push_back(compile_one(model, build_clear_rgba16f(opts), sizeof(MaliClearRgba16fArgs)));
    progs.push_back(compile_one(model, build_blit_16f_to_bgra8(opts), sizeof(MaliBlit16fToBgra8Args)));
    progs.push_back(compile_one(model, build_quad_kernel("mali_quad_bgra8", opts, false), sizeof(MaliQuadArgs)));
    progs.push_back(compile_one(model, build_quad_kernel("mali_quad_rgba16f", opts, true), sizeof(MaliQuadArgs)));

    FILE *fp = std::fopen(argv[1], "w");
    if (!fp) {
        std::perror(argv[1]);
        return 1;
    }
    std::fprintf(fp, "#pragma once\n");
    std::fprintf(fp, "/* AUTO-GENERATED by malum-metal/mali/compile_mali_shaders.cpp (Mesa 26.3.2 Valhall v10). */\n");
    std::fprintf(fp, "#include \"mali_comp_abi.h\"\n\n");

    for (const auto &p : progs) {
        std::fprintf(fp, "static const uint64_t k_%s_code[%zu] = {\n", p.name.c_str(), p.qwords.size());
        for (size_t i = 0; i < p.qwords.size(); ++i) {
            std::fprintf(fp, "%s0x%016llxULL,%s", (i % 4u == 0u) ? "    " : " ",
                         (unsigned long long)p.qwords[i], (i % 4u == 3u || i + 1u == p.qwords.size()) ? "\n" : "");
        }
        std::fprintf(fp, "};\n");
        std::fprintf(fp,
                     "static const MaliCompiledProgram k_%s_prog = {\n"
                     "    \"%s\", k_%s_code, %zuu, 0x%04xu, %uu, %uu, %uu, %uu, %uu, %uu, %uu\n"
                     "};\n\n",
                     p.name.c_str(), p.name.c_str(), p.name.c_str(), p.qwords.size(), p.preload, p.work_regs,
                     p.tls_size, p.fau_slots, MALI_COMP_WG_X, MALI_COMP_WG_Y, MALI_COMP_WG_Z, p.reg_alloc);
        std::printf("[MALI-VALHALL] %-24s %3zu insns (%4zu B) | regs=%2u (alloc=%u) | preload=0x%04x | fau=%u slots\n",
                    p.name.c_str(), p.qwords.size(), p.qwords.size() * 8u, p.work_regs, p.reg_alloc, p.preload,
                    p.fau_slots);
    }

    std::fclose(fp);
    return 0;
}
