#pragma once
/* Internal declarations shared between compile_mali_shaders.cpp and compile_mali_effects.cpp. */

#include <cstdint>
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

namespace malum_mali_nir {

nir_def *load_pc_u32(nir_builder *b, uint32_t byte_off);
nir_def *load_pc_u64(nir_builder *b, uint32_t byte_off);
nir_def *load_pc_f32(nir_builder *b, uint32_t byte_off);
nir_def *pixel_addr(nir_builder *b, nir_def *base_va, nir_def *pitch_px, nir_def *x, nir_def *y, uint32_t bpp);
nir_def *unpack_u8x4(nir_builder *b, nir_def *word, nir_def *swap_rb);
nir_def *pack_u8x4(nir_builder *b, nir_def *rgba, nir_def *swap_rb);
nir_def *unpack_rgba16f(nir_builder *b, nir_def *u2);
nir_def *pack_rgba16f(nir_builder *b, nir_def *rgba);
nir_builder make_cs_builder(const char *name, const nir_shader_compiler_options *opts);
nir_def *sample_texture_2d(nir_builder *b, nir_def *src_va, nir_def *src_pitch, nir_def *src_w, nir_def *src_h,
                           nir_def *flags, nir_def *u, nir_def *v, bool extended);
nir_def *eval_quad2_stage(nir_builder *b, nir_def *src_va, nir_def *src_pitch, nir_def *src_w, nir_def *src_h,
                          nir_def *flags, nir_def *u, nir_def *v);
void emit_extended_blend(nir_builder *b, nir_def *s, nir_def *daddr, nir_def *blend_cfg, nir_def *dst_swap,
                         nir_def *is_unbounded, bool dst_is_16f, nir_variable *out_col);

/* Effect compute kernels implemented in compile_mali_effects.cpp */
nir_shader *build_glass_kernel(const char *name, const nir_shader_compiler_options *opts, bool dst_is_16f);
nir_shader *build_vcm_kernel(const char *name, const nir_shader_compiler_options *opts, bool dst_is_16f);
nir_shader *build_blur_kernel(const char *name, const nir_shader_compiler_options *opts, bool dst_is_16f);

} // namespace malum_mali_nir
