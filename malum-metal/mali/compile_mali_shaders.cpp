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
#include "mali_shader_builders.hpp"

#include "util/ralloc.h"
#include "util/u_dynarray.h"
extern "C" {
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/model/pan_model.h"
}

namespace malum_mali_nir {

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

/* Kernel 3: mali_blit_16f_to_bgra8 (macOS extended-sRGB RGBA16F -> clamped BGRA8 scanout blit).
 * WindowServer stores already-gamma-encoded extended sRGB in pf=115 swapchains (matching mfws.c). */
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
        nir_def *c = unpack_rgba16f(&b, raw);
        nir_def *opaque = nir_vec4(&b, nir_channel(&b, c, 0), nir_channel(&b, c, 1), nir_channel(&b, c, 2),
                                   nir_imm_float(&b, 1.0f));
        nir_def *packed = pack_u8x4(&b, opaque, nir_imm_false(&b));

        nir_def *daddr = pixel_addr(&b, dst_va, dst_pitch, x, y, 4u);
        nir_store_global(&b, packed, daddr, .align_mul = 4);
    }
    nir_pop_if(&b, nullptr);
    return b.shader;
}

/* Fetch one clamped texel. When extended==true, also supports RG8 (2 bpp) and BGR10_XR (4 bpp). */
nir_def *fetch_texel(nir_builder *b, nir_def *src_va, nir_def *src_pitch, nir_def *tx, nir_def *ty,
                     nir_def *src_w, nir_def *src_h, nir_def *flags, bool extended) {
    nir_def *cx = nir_iclamp(b, tx, nir_imm_int(b, 0), nir_iadd_imm(b, src_w, -1));
    nir_def *cy = nir_iclamp(b, ty, nir_imm_int(b, 0), nir_iadd_imm(b, src_h, -1));

    nir_def *is_r8 = nir_ine_imm(b, nir_iand_imm(b, flags, MALI_QUAD_F_SRC_R8), 0u);
    nir_def *is_16f = nir_ine_imm(b, nir_iand_imm(b, flags, MALI_QUAD_F_SRC_16F), 0u);
    nir_def *is_raw = nir_ine_imm(b, nir_iand_imm(b, flags, MALI_QUAD_F_SRC_RAW), 0u);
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
            nir_def *c = unpack_rgba16f(b, raw);
            nir_def *clamped = nir_fsat(b, c);
            nir_store_var(b, res, nir_bcsel(b, is_raw, c, clamped), 0xFu);
        }
        nir_push_else(b, nullptr);
        {
            if (extended) {
                nir_def *is_rg8 = nir_ine_imm(b, nir_iand_imm(b, flags, MALI_QUAD_F_SRC_RG8), 0u);
                nir_push_if(b, is_rg8);
                {
                    nir_def *boff = nir_ishl_imm(b, nir_iadd(b, nir_imul(b, cy, src_pitch), cx), 1u);
                    nir_def *word_off = nir_iand_imm(b, boff, ~3u);
                    nir_def *shift = nir_ishl_imm(b, nir_iand_imm(b, boff, 3u), 3u);
                    nir_def *w32 =
                        nir_load_global(b, 1, 32, nir_iadd(b, src_va, nir_u2u64(b, word_off)), .align_mul = 4);
                    nir_def *bits = nir_ushr(b, w32, shift);
                    nir_def *r = nir_fmul_imm(b, nir_u2f32(b, nir_iand_imm(b, bits, 0xFFu)), 1.0 / 255.0);
                    nir_def *g =
                        nir_fmul_imm(b, nir_u2f32(b, nir_iand_imm(b, nir_ushr_imm(b, bits, 8u), 0xFFu)), 1.0 / 255.0);
                    nir_store_var(b, res, nir_vec4(b, r, r, r, g), 0xFu);
                }
                nir_push_else(b, nullptr);
                {
                    nir_def *w32 =
                        nir_load_global(b, 1, 32, pixel_addr(b, src_va, src_pitch, cx, cy, 4u), .align_mul = 4);
                    nir_def *is_xr10 = nir_ine_imm(b, nir_iand_imm(b, flags, MALI_QUAD_F_SRC_XR10), 0u);
                    nir_def *u8_rgba = unpack_u8x4(b, w32, swap_rb);
                    auto xr10_ch = [&](unsigned sh) {
                        nir_def *c10 = nir_iand_imm(b, nir_ushr_imm(b, w32, sh), 0x3FFu);
                        nir_def *v = nir_ushr_imm(b, nir_imax(b, nir_iadd_imm(b, c10, -384), nir_imm_int(b, 0)), 1u);
                        return nir_fmul_imm(b, nir_u2f32(b, nir_umin(b, v, nir_imm_int(b, 255))), 1.0 / 255.0);
                    };
                    nir_def *xr10_rgba =
                        nir_vec4(b, xr10_ch(20u), xr10_ch(10u), xr10_ch(0u), nir_imm_float(b, 1.0f));
                    nir_store_var(b, res, nir_bcsel(b, is_xr10, xr10_rgba, u8_rgba), 0xFu);
                }
                nir_pop_if(b, nullptr);
            } else {
                nir_def *w32 = nir_load_global(b, 1, 32, pixel_addr(b, src_va, src_pitch, cx, cy, 4u), .align_mul = 4);
                nir_store_var(b, res, unpack_u8x4(b, w32, swap_rb), 0xFu);
            }
        }
        nir_pop_if(b, nullptr);
    }
    nir_pop_if(b, nullptr);
    return nir_load_var(b, res);
}

nir_def *apply_swizzle(nir_builder *b, nir_def *t, nir_def *swiz) {
    nir_def *r = nir_channel(b, t, 0), *g = nir_channel(b, t, 1);
    nir_def *bl = nir_channel(b, t, 2), *a = nir_channel(b, t, 3);
    nir_def *one = nir_imm_float(b, 1.0f);
    nir_def *res = t;
    res = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_XRG), nir_vec4(b, r, g, bl, one), res);
    res = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_AAAA), nir_vec4(b, a, a, a, a), res);
    res = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_RRRR), nir_vec4(b, r, r, r, r), res);
    res = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_GGGG), nir_vec4(b, g, g, g, g), res);
    res = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_BBBB), nir_vec4(b, bl, bl, bl, bl), res);
    res = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_RRRG), nir_vec4(b, r, r, r, g), res);
    res = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_INV), nir_fsub(b, nir_imm_vec4(b, 1, 1, 1, 1), t), res);
    res = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_AAA1), nir_vec4(b, a, a, a, one), res);
    res = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_RRR1), nir_vec4(b, r, r, r, one), res);
    res = nir_bcsel(b, nir_ieq_imm(b, swiz, MALI_SWIZ_SXR), nir_vec4(b, g, r, a, one), res);
    return res;
}

/* Metal MTLBlendFactor (0..10) & MTLBlendOperation (0..4), matching mfws.c:1257-1283. */
nir_def *eval_blend_factor(nir_builder *b, nir_def *f, nir_def *sc, nir_def *dc, nir_def *sa, nir_def *da) {
    nir_def *one = nir_imm_float(b, 1.0f);
    nir_def *v[11] = {
        nir_imm_float(b, 0.0f), one, sc, nir_fsub(b, one, sc), sa, nir_fsub(b, one, sa),
        dc, nir_fsub(b, one, dc), da, nir_fsub(b, one, da), nir_fmin(b, sa, nir_fsub(b, one, da)),
    };
    nir_def *r = one;
    for (int i = 10; i >= 0; --i) {
        r = nir_bcsel(b, nir_ieq_imm(b, f, i), v[i], r);
    }
    return r;
}

nir_def *eval_blend_op(nir_builder *b, nir_def *op, nir_def *s, nir_def *d) {
    nir_def *r = nir_fadd(b, s, d);
    r = nir_bcsel(b, nir_ieq_imm(b, op, 1), nir_fsub(b, s, d), r);
    r = nir_bcsel(b, nir_ieq_imm(b, op, 2), nir_fsub(b, d, s), r);
    r = nir_bcsel(b, nir_ieq_imm(b, op, 3), nir_fmin(b, s, d), r);
    r = nir_bcsel(b, nir_ieq_imm(b, op, 4), nir_fmax(b, s, d), r);
    return nir_fsat(b, r);
}

/* f32 -> f16 -> f32 rounding matching malum-metal/compositor/mfws.c:1456-1465. */
nir_def *round_half(nir_builder *b, nir_def *v) {
    return nir_channel(b, nir_unpack_half_2x16(b, nir_pack_half_2x16_split(b, v, nir_imm_float(b, 0.0f))), 0);
}

nir_def *round_rgba(nir_builder *b, nir_def *v) {
    nir_def *lo = nir_unpack_half_2x16(b, nir_pack_half_2x16(b, nir_channels(b, v, 3)));
    nir_def *hi = nir_unpack_half_2x16(b, nir_pack_half_2x16(b, nir_channels(b, v, 12)));
    return nir_vec4(b, nir_channel(b, lo, 0), nir_channel(b, lo, 1), nir_channel(b, hi, 0), nir_channel(b, hi, 1));
}

nir_def *sample_texture_2d(nir_builder *b, nir_def *src_va, nir_def *src_pitch, nir_def *src_w, nir_def *src_h,
                           nir_def *flags, nir_def *u, nir_def *v, bool extended) {
    nir_def *is_bilin = nir_ine_imm(b, nir_iand_imm(b, flags, MALI_QUAD_F_BILINEAR), 0u);
    nir_variable *sampled = nir_local_variable_create(b->impl, glsl_vec4_type(), "sampled");
    nir_push_if(b, is_bilin);
    {
        nir_def *uf = nir_fadd_imm(b, u, -0.5);
        nir_def *vf = nir_fadd_imm(b, v, -0.5);
        nir_def *fl_u = nir_ffloor(b, uf);
        nir_def *fl_v = nir_ffloor(b, vf);
        nir_def *fx = nir_fsub(b, uf, fl_u);
        nir_def *fy = nir_fsub(b, vf, fl_v);
        nir_def *ix0 = nir_f2i32(b, fl_u);
        nir_def *iy0 = nir_f2i32(b, fl_v);
        nir_def *ix1 = nir_iadd_imm(b, ix0, 1);
        nir_def *iy1 = nir_iadd_imm(b, iy0, 1);
        nir_def *t00 = fetch_texel(b, src_va, src_pitch, ix0, iy0, src_w, src_h, flags, extended);
        nir_def *t10 = fetch_texel(b, src_va, src_pitch, ix1, iy0, src_w, src_h, flags, extended);
        nir_def *t01 = fetch_texel(b, src_va, src_pitch, ix0, iy1, src_w, src_h, flags, extended);
        nir_def *t11 = fetch_texel(b, src_va, src_pitch, ix1, iy1, src_w, src_h, flags, extended);
        nir_def *top = nir_flrp(b, t00, t10, fx);
        nir_def *bot = nir_flrp(b, t01, t11, fx);
        nir_store_var(b, sampled, nir_flrp(b, top, bot, fy), 0xFu);
    }
    nir_push_else(b, nullptr);
    {
        nir_def *ix = nir_f2i32(b, nir_ffloor(b, u));
        nir_def *iy = nir_f2i32(b, nir_ffloor(b, v));
        nir_store_var(b, sampled, fetch_texel(b, src_va, src_pitch, ix, iy, src_w, src_h, flags, extended), 0xFu);
    }
    nir_pop_if(b, nullptr);
    return nir_load_var(b, sampled);
}

/* Sample stage for quad2: supports SOLID (swiz 0=white, 1=black, 2=zero) or textured + full swizzle. */
nir_def *eval_quad2_stage(nir_builder *b, nir_def *src_va, nir_def *src_pitch, nir_def *src_w, nir_def *src_h,
                          nir_def *flags, nir_def *u, nir_def *v) {
    nir_variable *res = nir_local_variable_create(b->impl, glsl_vec4_type(), "st_res");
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
        nir_def *t = sample_texture_2d(b, src_va, src_pitch, src_w, src_h, flags, u, v, true);
        nir_store_var(b, res, apply_swizzle(b, t, swiz), 0xFu);
    }
    nir_pop_if(b, nullptr);
    return nir_load_var(b, res);
}

/* Extended compositor blend matching mfws.c:1471-1543 (NONE, SOVER, PLUS_DARKER, CDG, DRK, ADC, STATE). */
void emit_extended_blend(nir_builder *b, nir_def *s, nir_def *daddr, nir_def *blend_cfg, nir_def *dst_swap,
                         nir_def *is_unbounded, bool dst_is_16f, nir_variable *out_col) {
    nir_def *bmode = nir_iand_imm(b, nir_ushr_imm(b, blend_cfg, 22u), 0xFu);
    nir_push_if(b, nir_ieq_imm(b, bmode, MALI_BLEND_NONE));
    {
        nir_store_var(b, out_col, s, 0xFu);
    }
    nir_push_else(b, nullptr);
    {
        nir_def *d = dst_is_16f ? unpack_rgba16f(b, nir_load_global(b, 2, 32, daddr, .align_mul = 8))
                                : unpack_u8x4(b, nir_load_global(b, 1, 32, daddr, .align_mul = 4), dst_swap);
        nir_def *sa = nir_channel(b, s, 3);
        nir_def *da = nir_channel(b, d, 3);
        nir_def *one = nir_imm_float(b, 1.0f);

        nir_push_if(b, nir_ieq_imm(b, bmode, MALI_BLEND_SOVER));
        {
            nir_def *inv_a = nir_fsub(b, one, nir_fsat(b, sa));
            nir_store_var(b, out_col, nir_ffma(b, d, inv_a, s), 0xFu);
        }
        nir_push_else(b, nullptr);
        {
            nir_push_if(b, nir_ieq_imm(b, bmode, MALI_BLEND_ADC));
            {
                /* mfws.c:1521-1531: peak-limited addition (Badc, blend_function 61). */
                nir_def *sum = round_rgba(b, nir_fadd(b, round_rgba(b, s), d));
                if (dst_is_16f) {
                    nir_def *peak = nir_fmax(b, nir_channel(b, d, 0),
                                             nir_fmax(b, nir_channel(b, d, 1), nir_channel(b, d, 2)));
                    nir_def *limit = nir_fmax(b, nir_imm_float(b, 1.1591796875f),
                                              round_half(b, nir_fadd_imm(b, peak, 0.1590576171875f)));
                    nir_def *rgb = nir_fmin(b, nir_channels(b, sum, 0x7u), limit);
                    nir_def *raw = nir_vec4(b, nir_channel(b, rgb, 0), nir_channel(b, rgb, 1),
                                            nir_channel(b, rgb, 2), nir_fsat(b, nir_channel(b, sum, 3)));
                    nir_store_var(b, out_col, nir_bcsel(b, is_unbounded, raw, nir_fsat(b, sum)), 0xFu);
                } else {
                    nir_store_var(b, out_col, nir_fsat(b, sum), 0xFu);
                }
            }
            nir_push_else(b, nullptr);
            {
                nir_push_if(b, nir_ieq_imm(b, bmode, MALI_BLEND_PLUS_DARKER));
                {
                    nir_def *sad = nir_fmul(b, d, sa);
                    nir_def *t = nir_fmax(b, nir_fadd(b, nir_fsub(b, s, nir_vec4(b, sa, sa, sa, sa)), sad),
                                          nir_imm_float(b, 0.0f));
                    nir_def *o = nir_fmin(b, nir_fadd(b, nir_fsub(b, d, sad), t), one);
                    nir_def *oa = nir_fsat(b, nir_fsub(b, nir_fadd(b, sa, da), nir_fmul(b, sa, da)));
                    nir_def *pd = nir_vec4(b, nir_channel(b, o, 0), nir_channel(b, o, 1), nir_channel(b, o, 2), oa);
                    nir_store_var(b, out_col, nir_bcsel(b, nir_feq_imm(b, sa, 0.0), d, pd), 0xFu);
                }
                nir_push_else(b, nullptr);
                {
                    nir_push_if(b, nir_ieq_imm(b, bmode, MALI_BLEND_DRK));
                    {
                        /* mfws.c:1532-1543: UberShader Darken premultiplied (Bdrk). */
                        nir_def *srgb = nir_channels(b, s, 0x7u), *drgb = nir_channels(b, d, 0x7u);
                        nir_def *m = nir_fmin(b, nir_fmul(b, srgb, nir_vec3(b, da, da, da)),
                                              nir_fmul(b, drgb, nir_vec3(b, sa, sa, sa)));
                        nir_def *rgb = nir_fadd(b, m,
                                                nir_fadd(b, nir_fmul(b, srgb, nir_fsub(b, one, da)),
                                                         nir_fmul(b, drgb, nir_fsub(b, one, sa))));
                        nir_def *oa = nir_fsat(b, nir_fsub(b, nir_fadd(b, sa, da), nir_fmul(b, sa, da)));
                        nir_def *rgb_c = dst_is_16f ? nir_bcsel(b, is_unbounded, rgb, nir_fsat(b, rgb)) : nir_fsat(b, rgb);
                        nir_store_var(b, out_col,
                                      nir_vec4(b, nir_channel(b, rgb_c, 0), nir_channel(b, rgb_c, 1),
                                               nir_channel(b, rgb_c, 2), oa),
                                      0xFu);
                    }
                    nir_push_else(b, nullptr);
                    {
                        nir_push_if(b, nir_ieq_imm(b, bmode, MALI_BLEND_CDG));
                        {
                            /* mfws.c:1509-1520: ColorDodge premultiplied (Bcdg). */
                            nir_def *inv_s = nir_fsub(b, one, sa), *inv_d = nir_fsub(b, one, da);
                            nir_def *sa2 = nir_fmul(b, sa, sa);
                            nir_def *srgb = nir_channels(b, s, 0x7u), *drgb = nir_channels(b, d, 0x7u);
                            nir_def *base = nir_fadd(b, nir_fmul(b, drgb, inv_s), nir_fmul(b, srgb, inv_d));
                            nir_def *den = nir_fmax(b, nir_fsub(b, nir_vec3(b, sa, sa, sa), srgb),
                                                    nir_imm_float(b, 1e-4f));
                            nir_def *bb = nir_fmin(b, nir_fdiv(b, nir_fmul(b, drgb, sa2), den), sa);
                            nir_def *rgb = nir_fadd(b, base, bb);
                            nir_def *oa = nir_fadd(b, nir_fadd(b, nir_fmul(b, da, inv_s), nir_fmul(b, sa, inv_d)),
                                                   nir_fmul(b, sa, da));
                            nir_store_var(b, out_col,
                                          nir_fsat(b, nir_vec4(b, nir_channel(b, rgb, 0), nir_channel(b, rgb, 1),
                                                               nir_channel(b, rgb, 2), oa)),
                                          0xFu);
                        }
                        nir_push_else(b, nullptr);
                        {
                            /* Full Metal MTLBlendState (src/dst RGB/A factors 0..10 + ops 0..4). */
                            nir_def *srgb_f = nir_iand_imm(b, blend_cfg, 0xFu);
                            nir_def *drgb_f = nir_iand_imm(b, nir_ushr_imm(b, blend_cfg, 4u), 0xFu);
                            nir_def *oprgb = nir_iand_imm(b, nir_ushr_imm(b, blend_cfg, 8u), 0x7u);
                            nir_def *sa_f = nir_iand_imm(b, nir_ushr_imm(b, blend_cfg, 11u), 0xFu);
                            nir_def *da_f = nir_iand_imm(b, nir_ushr_imm(b, blend_cfg, 15u), 0xFu);
                            nir_def *opa = nir_iand_imm(b, nir_ushr_imm(b, blend_cfg, 19u), 0x7u);
                            nir_def *ch[4];
                            for (int i = 0; i < 4; ++i) {
                                nir_def *sc = nir_channel(b, s, i), *dc = nir_channel(b, d, i);
                                nir_def *fs = eval_blend_factor(b, i == 3 ? sa_f : srgb_f, sc, dc, sa, da);
                                nir_def *fd = eval_blend_factor(b, i == 3 ? da_f : drgb_f, sc, dc, sa, da);
                                ch[i] = eval_blend_op(b, i == 3 ? opa : oprgb, nir_fmul(b, sc, fs),
                                                      nir_fmul(b, dc, fd));
                            }
                            nir_store_var(b, out_col, nir_vec4(b, ch[0], ch[1], ch[2], ch[3]), 0xFu);
                        }
                        nir_pop_if(b, nullptr);
                    }
                    nir_pop_if(b, nullptr);
                }
                nir_pop_if(b, nullptr);
            }
            nir_pop_if(b, nullptr);
        }
        nir_pop_if(b, nullptr);
    }
    nir_pop_if(b, nullptr);
}

/* Kernel 4..7: mali_quad_{bgra8,rgba16f} (fast 32-reg path) & mali_quad_ext_{bgra8,rgba16f} (full blend/swiz/fmt) */
nir_shader *build_quad_kernel(const char *name, const nir_shader_compiler_options *opts, bool dst_is_16f,
                              bool extended) {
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
        nir_def *blend_cfg = extended ? load_pc_u32(&b, offsetof(MaliQuadArgs, blend_cfg)) : nullptr;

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
            nir_def *t = sample_texture_2d(&b, src_va, src_pitch, src_w, src_h, flags, u, v, extended);
            if (extended) {
                nir_def *swiz = nir_iand_imm(&b, nir_ushr_imm(&b, flags, MALI_QUAD_F_SWIZ_SHIFT), 0xFu);
                nir_def *ts = apply_swizzle(&b, t, swiz);
                nir_def *tsa = nir_channel(&b, ts, 3);
                nir_def *out_t = nir_fmul(&b, ts, col);

                nir_def *is_shadow = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_OP_SHADOW), 0u);
                nir_def *z = nir_imm_float(&b, 0.0f);
                out_t = nir_bcsel(&b, is_shadow, nir_vec4(&b, z, z, z, tsa), out_t);

                nir_def *is_spl = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_OP_SPL), 0u);
                out_t = nir_bcsel(&b, is_spl, nir_fmul(&b, col, nir_vec4(&b, tsa, tsa, tsa, tsa)), out_t);

                nir_def *is_s1a = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_OP_S1A), 0u);
                nir_def *oma = nir_fsub(&b, nir_imm_float(&b, 1.0f), tsa);
                out_t = nir_bcsel(&b, is_s1a, nir_fmul(&b, col, nir_vec4(&b, oma, oma, oma, oma)), out_t);

                nir_def *is_gain = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_TF_GAIN), 0u);
                nir_def *g = nir_channel(&b, col, 0);
                nir_def *ga_rgb = nir_fmin(&b, nir_fmul(&b, nir_channels(&b, ts, 0x7u), g), tsa);
                out_t = nir_bcsel(&b, is_gain,
                                  nir_vec4(&b, nir_channel(&b, ga_rgb, 0), nir_channel(&b, ga_rgb, 1),
                                           nir_channel(&b, ga_rgb, 2), tsa),
                                  out_t);
                nir_store_var(&b, src_col, out_t, 0xFu);
            } else {
                nir_def *is_xrg = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_SRC_XRG), 0u);
                nir_def *ta = nir_bcsel(&b, is_xrg, nir_imm_float(&b, 1.0f), nir_channel(&b, t, 3));
                nir_def *t_adj = nir_vec4(&b, nir_channel(&b, t, 0), nir_channel(&b, t, 1), nir_channel(&b, t, 2), ta);
                nir_store_var(&b, src_col, nir_fmul(&b, t_adj, col), 0xFu);
            }
        }
        nir_pop_if(&b, nullptr);

        nir_def *s = nir_load_var(&b, src_col);
        nir_def *daddr = pixel_addr(&b, dst_va, dst_pitch, x, y, dst_is_16f ? 8u : 4u);
        nir_def *dst_swap = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_DST_SWAP_RB), 0u);

        nir_variable *out_col = nir_local_variable_create(b.impl, glsl_vec4_type(), "out_col");
        if (!extended) {
            nir_def *is_sover = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_SOVER), 0u);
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
        } else {
            nir_def *is_unbounded =
                dst_is_16f ? nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_UNBOUNDED), 0u) : nullptr;
            emit_extended_blend(&b, s, daddr, blend_cfg, dst_swap, is_unbounded, dst_is_16f, out_col);
        }

        nir_def *final_c = nir_load_var(&b, out_col);
        if (dst_is_16f) {
            nir_def *is_unbounded = nir_ine_imm(&b, nir_iand_imm(&b, flags, MALI_QUAD_F_UNBOUNDED), 0u);
            nir_def *out16 = nir_bcsel(&b, is_unbounded, final_c, nir_fsat(&b, final_c));
            nir_store_global(&b, pack_rgba16f(&b, out16), daddr, .align_mul = 8);
        } else {
            nir_store_global(&b, pack_u8x4(&b, final_c, dst_swap), daddr, .align_mul = 4);
        }
    }
    nir_pop_if(&b, nullptr);
    return b.shader;
}

/* Kernels 8..9: mali_quad2_{bgra8,rgba16f} (2-texture masked quads: MUA, M1A, PNC, ADD, LRP). */
nir_shader *build_quad2_kernel(const char *name, const nir_shader_compiler_options *opts, bool dst_is_16f) {
    nir_builder b = make_cs_builder(name, opts);
    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *lx = nir_channel(&b, gid, 0);
    nir_def *ly = nir_channel(&b, gid, 1);

    nir_def *w = load_pc_u32(&b, offsetof(MaliQuad2Args, w));
    nir_def *h = load_pc_u32(&b, offsetof(MaliQuad2Args, h));
    nir_push_if(&b, nir_iand(&b, nir_ult(&b, lx, w), nir_ult(&b, ly, h)));
    {
        nir_def *dst_va = load_pc_u64(&b, offsetof(MaliQuad2Args, dst_va));
        nir_def *src0_va = load_pc_u64(&b, offsetof(MaliQuad2Args, src0_va));
        nir_def *src1_va = load_pc_u64(&b, offsetof(MaliQuad2Args, src1_va));
        nir_def *dst_pitch = load_pc_u32(&b, offsetof(MaliQuad2Args, dst_pitch_px));
        nir_def *src0_pitch = load_pc_u32(&b, offsetof(MaliQuad2Args, src0_pitch_px));
        nir_def *src1_pitch = load_pc_u32(&b, offsetof(MaliQuad2Args, src1_pitch_px));
        nir_def *x = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliQuad2Args, x0)), lx);
        nir_def *y = nir_iadd(&b, load_pc_u32(&b, offsetof(MaliQuad2Args, y0)), ly);
        nir_def *src0_w = load_pc_u32(&b, offsetof(MaliQuad2Args, src0_w));
        nir_def *src0_h = load_pc_u32(&b, offsetof(MaliQuad2Args, src0_h));
        nir_def *src1_w = load_pc_u32(&b, offsetof(MaliQuad2Args, src1_w));
        nir_def *src1_h = load_pc_u32(&b, offsetof(MaliQuad2Args, src1_h));
        nir_def *flags0 = load_pc_u32(&b, offsetof(MaliQuad2Args, flags0));
        nir_def *flags1 = load_pc_u32(&b, offsetof(MaliQuad2Args, flags1));
        nir_def *blend_cfg = load_pc_u32(&b, offsetof(MaliQuad2Args, blend_cfg));

        nir_def *flx = nir_u2f32(&b, lx);
        nir_def *fly = nir_u2f32(&b, ly);
        nir_def *u0 = nir_ffma(&b, flx, load_pc_f32(&b, offsetof(MaliQuad2Args, du0_dx)),
                               load_pc_f32(&b, offsetof(MaliQuad2Args, u0)));
        nir_def *v0 = nir_ffma(&b, fly, load_pc_f32(&b, offsetof(MaliQuad2Args, dv0_dy)),
                               load_pc_f32(&b, offsetof(MaliQuad2Args, v0)));
        nir_def *u1 = nir_ffma(&b, flx, load_pc_f32(&b, offsetof(MaliQuad2Args, du1_dx)),
                               load_pc_f32(&b, offsetof(MaliQuad2Args, u1)));
        nir_def *v1 = nir_ffma(&b, fly, load_pc_f32(&b, offsetof(MaliQuad2Args, dv1_dy)),
                               load_pc_f32(&b, offsetof(MaliQuad2Args, v1)));

        nir_def *in0 = eval_quad2_stage(&b, src0_va, src0_pitch, src0_w, src0_h, flags0, u0, v0);
        nir_def *in1 = eval_quad2_stage(&b, src1_va, src1_pitch, src1_w, src1_h, flags1, u1, v1);

        nir_def *col = nir_vec4(&b, load_pc_f32(&b, offsetof(MaliQuad2Args, col_r)),
                                load_pc_f32(&b, offsetof(MaliQuad2Args, col_g)),
                                load_pc_f32(&b, offsetof(MaliQuad2Args, col_b)),
                                load_pc_f32(&b, offsetof(MaliQuad2Args, col_a)));
        nir_def *one = nir_imm_float(&b, 1.0f);
        nir_def *a0 = nir_channel(&b, in0, 3);
        nir_def *a1 = nir_channel(&b, in1, 3);
        nir_def *oma1 = nir_fsub(&b, one, a1);
        nir_def *op2 = nir_iand_imm(&b, nir_ushr_imm(&b, flags1, MALI_Q2_OP_SHIFT), 0x7u);
        nir_def *bmode = nir_iand_imm(&b, nir_ushr_imm(&b, blend_cfg, 22u), 0xFu);

        /* MUA / M1A: tinted = in0 * col (rounded to fp16 when blend==ADC, mfws.c:1716) * (a1 or 1-a1). */
        nir_def *tinted = nir_fmul(&b, in0, col);
        nir_def *tinted_q = nir_bcsel(&b, nir_ieq_imm(&b, bmode, MALI_BLEND_ADC), round_rgba(&b, tinted), tinted);
        nir_def *m_mask = nir_bcsel(&b, nir_ieq_imm(&b, op2, MALI_Q2_OP_M1A), oma1, a1);
        nir_def *s = nir_fmul(&b, tinted_q, nir_vec4(&b, m_mask, m_mask, m_mask, m_mask));

        /* PNC: col * a0 * (1 - a1). */
        nir_def *pnc_m = nir_fmul(&b, a0, oma1);
        s = nir_bcsel(&b, nir_ieq_imm(&b, op2, MALI_Q2_OP_PNC),
                      nir_fmul(&b, col, nir_vec4(&b, pnc_m, pnc_m, pnc_m, pnc_m)), s);
        /* ADD: in1 + in0. */
        s = nir_bcsel(&b, nir_ieq_imm(&b, op2, MALI_Q2_OP_ADD), nir_fadd(&b, in1, in0), s);
        /* LRP: mix(in1, in0, col.a). */
        s = nir_bcsel(&b, nir_ieq_imm(&b, op2, MALI_Q2_OP_LRP), nir_flrp(&b, in1, in0, nir_channel(&b, col, 3)), s);

        nir_def *daddr = pixel_addr(&b, dst_va, dst_pitch, x, y, dst_is_16f ? 8u : 4u);
        nir_def *dst_swap = nir_ine_imm(&b, nir_iand_imm(&b, flags0, MALI_QUAD_F_DST_SWAP_RB), 0u);
        nir_def *is_unbounded =
            dst_is_16f ? nir_ine_imm(&b, nir_iand_imm(&b, flags0, MALI_QUAD_F_UNBOUNDED), 0u) : nullptr;
        nir_variable *out_col = nir_local_variable_create(b.impl, glsl_vec4_type(), "out_col");
        emit_extended_blend(&b, s, daddr, blend_cfg, dst_swap, is_unbounded, dst_is_16f, out_col);

        nir_def *final_c = nir_load_var(&b, out_col);
        if (dst_is_16f) {
            nir_def *out16 = nir_bcsel(&b, is_unbounded, final_c, nir_fsat(&b, final_c));
            nir_store_global(&b, pack_rgba16f(&b, out16), daddr, .align_mul = 8);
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

} // namespace malum_mali_nir

int main(int argc, char **argv) {
    using namespace malum_mali_nir;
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
    progs.push_back(compile_one(model, build_quad_kernel("mali_quad_bgra8", opts, false, false), sizeof(MaliQuadArgs)));
    progs.push_back(compile_one(model, build_quad_kernel("mali_quad_rgba16f", opts, true, false), sizeof(MaliQuadArgs)));
    progs.push_back(compile_one(model, build_quad_kernel("mali_quad_ext_bgra8", opts, false, true), sizeof(MaliQuadArgs)));
    progs.push_back(compile_one(model, build_quad_kernel("mali_quad_ext_rgba16f", opts, true, true), sizeof(MaliQuadArgs)));
    progs.push_back(compile_one(model, build_quad2_kernel("mali_quad2_bgra8", opts, false), sizeof(MaliQuad2Args)));
    progs.push_back(compile_one(model, build_quad2_kernel("mali_quad2_rgba16f", opts, true), sizeof(MaliQuad2Args)));
    progs.push_back(compile_one(model, build_glass_kernel("mali_glass_bgra8", opts, false), sizeof(MaliGlassArgs)));
    progs.push_back(compile_one(model, build_glass_kernel("mali_glass_rgba16f", opts, true), sizeof(MaliGlassArgs)));
    progs.push_back(compile_one(model, build_vcm_kernel("mali_vcm_bgra8", opts, false), sizeof(MaliVcmArgs)));
    progs.push_back(compile_one(model, build_vcm_kernel("mali_vcm_rgba16f", opts, true), sizeof(MaliVcmArgs)));
    progs.push_back(compile_one(model, build_blur_kernel("mali_blur_bgra8", opts, false), sizeof(MaliBlurArgs)));
    progs.push_back(compile_one(model, build_blur_kernel("mali_blur_rgba16f", opts, true), sizeof(MaliBlurArgs)));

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
