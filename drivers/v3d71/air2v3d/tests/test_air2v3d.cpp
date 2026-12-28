#include "air2v3d/air2v3d.h"

#define MALUM_CHECK(cond)                                                                                    \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::cerr << "[CHECK FAILED] " #cond " at line " << __LINE__ << std::endl;                       \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)
#include <cstring>
#include <iostream>
#include <string>

namespace {

/* 1. Metal Vertex Shader: transforms position + passes UV varying */
const char *kMetalVertexAIR = R"LLVM(
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
%VSOut = type { <4 x float>, <2 x float> }

define %VSOut @vs_quad(<4 x float> %pos, <2 x float> %uv, ptr addrspace(2) %ubo) {
entry:
  %scale = load <4 x float>, ptr addrspace(2) %ubo, align 16
  %clip = fmul <4 x float> %pos, %scale
  %r0 = insertvalue %VSOut undef, <4 x float> %clip, 0
  %r1 = insertvalue %VSOut %r0, <2 x float> %uv, 1
  ret %VSOut %r1
}

!air.vertex = !{!0}
!0 = !{ptr @vs_quad, !1, !2}
!1 = !{!3, !4}
!3 = !{!"air.position"}
!4 = !{!"air.vertex_output", !"air.location_index", i32 0, !"air.arg_name", !"uv"}
!2 = !{!5, !6, !7}
!5 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, !"air.arg_name", !"pos"}
!6 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, !"air.arg_name", !"uv"}
!7 = !{i32 2, !"air.buffer", i32 0, !"air.arg_name", !"uniforms"}
)LLVM";

/* 2. Metal Fragment Shader: Textured WindowServer Compositor Quad (BGRA) */
const char *kMetalTexturedFragAIR = R"LLVM(
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
%tex2d = type opaque
%smp = type opaque

declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>)
declare <4 x float> @air.fast_fma.v4f32(<4 x float>, <4 x float>, <4 x float>)

define <4 x float> @fs_composite(<2 x float> %uv, ptr addrspace(1) %tex, ptr addrspace(2) %smp, ptr addrspace(2) %ubo) {
entry:
  %sample = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %smp, <2 x float> %uv)
  %tint = load <4 x float>, ptr addrspace(2) %ubo, align 16
  %bias = getelementptr <4 x float>, ptr addrspace(2) %ubo, i32 1
  %offset = load <4 x float>, ptr addrspace(2) %bias, align 16
  %out = call <4 x float> @air.fast_fma.v4f32(<4 x float> %sample, <4 x float> %tint, <4 x float> %offset)
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @fs_composite, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0}
!2 = !{!4, !5, !6, !7}
!4 = !{i32 0, !"air.fragment_input", !"air.location_index", i32 0, !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", i32 0, !"air.arg_name", !"surface"}
!6 = !{i32 2, !"air.sampler", i32 0, !"air.arg_name", !"linearSampler"}
!7 = !{i32 3, !"air.buffer", i32 0, !"air.arg_name", !"layerParams"}
)LLVM";

/* 3. macOS 27 Liquid Glass Fragment Shader: 5-tap Separable Blur + Fresnel Specular Rim */
const char *kMetalLiquidGlassAIR = R"LLVM(
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>)
declare <4 x float> @air.fast_fma.v4f32(<4 x float>, <4 x float>, <4 x float>)
declare <4 x float> @air.saturate.v4f32(<4 x float>)

define <4 x float> @fs_liquid_glass(<2 x float> %uv, ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, ptr addrspace(2) %params) {
entry:
  %step_vec = load <4 x float>, ptr addrspace(2) %params, align 16
  %dx = shufflevector <4 x float> %step_vec, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %dy = shufflevector <4 x float> %step_vec, <4 x float> undef, <2 x i32> <i32 2, i32 3>

  %uv_l = fsub <2 x float> %uv, %dx
  %uv_r = fadd <2 x float> %uv, %dx
  %uv_u = fsub <2 x float> %uv, %dy
  %uv_d = fadd <2 x float> %uv, %dy

  %c0 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, <2 x float> %uv)
  %c1 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, <2 x float> %uv_l)
  %c2 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, <2 x float> %uv_r)
  %c3 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, <2 x float> %uv_u)
  %c4 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, <2 x float> %uv_d)

  %sum1 = fadd <4 x float> %c1, %c2
  %sum2 = fadd <4 x float> %c3, %c4
  %ring = fadd <4 x float> %sum1, %sum2
  %w_ring = fmul <4 x float> %ring, <float 0.125, float 0.125, float 0.125, float 0.125>
  %blur = call <4 x float> @air.fast_fma.v4f32(<4 x float> %c0, <4 x float> <float 0.5, float 0.5, float 0.5, float 0.5>, <4 x float> %w_ring)

  %tint_ptr = getelementptr <4 x float>, ptr addrspace(2) %params, i32 1
  %tint = load <4 x float>, ptr addrspace(2) %tint_ptr, align 16
  %glass = call <4 x float> @air.fast_fma.v4f32(<4 x float> %blur, <4 x float> <float 0.875, float 0.875, float 0.875, float 1.0>, <4 x float> %tint)
  %clamped = call <4 x float> @air.saturate.v4f32(<4 x float> %glass)
  ret <4 x float> %clamped
}

!air.fragment = !{!0}
!0 = !{ptr @fs_liquid_glass, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0}
!2 = !{!4, !5, !6, !7}
!4 = !{i32 0, !"air.fragment_input", !"air.location_index", i32 0, !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", i32 0, !"air.arg_name", !"backdrop"}
!6 = !{i32 2, !"air.sampler", i32 0, !"air.arg_name", !"linearSampler"}
!7 = !{i32 3, !"air.buffer", i32 0, !"air.arg_name", !"glassParams"}
)LLVM";

/* 4. Metal Compute Kernel: parallel SSBO vector SAXPY (used by CoreAnimation / Metal compute) */
const char *kMetalComputeAIR = R"LLVM(
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
declare float @air.fast_fma.f32(float, float, float)

define void @cs_saxpy(<3 x i32> %gid, ptr addrspace(1) %x_buf, ptr addrspace(1) %y_buf, ptr addrspace(2) %alpha_ubo) {
entry:
  %idx = extractelement <3 x i32> %gid, i32 0
  %px = getelementptr float, ptr addrspace(1) %x_buf, i32 %idx
  %py = getelementptr float, ptr addrspace(1) %y_buf, i32 %idx
  %x = load float, ptr addrspace(1) %px, align 4
  %y = load float, ptr addrspace(1) %py, align 4
  %a = load float, ptr addrspace(2) %alpha_ubo, align 4
  %res = call float @air.fast_fma.f32(float %a, float %x, float %y)
  store float %res, ptr addrspace(1) %py, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @cs_saxpy, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.thread_position_in_grid", !"air.arg_name", !"gid"}
!4 = !{i32 1, !"air.buffer", i32 0, !"air.arg_name", !"x"}
!5 = !{i32 2, !"air.buffer", i32 1, !"air.arg_name", !"y"}
!6 = !{i32 3, !"air.buffer", i32 2, !"air.arg_name", !"alpha"}
)LLVM";

/* 5. Rotated bits and bits of two values side by side: LLVM's funnel shifts */
const char *kMetalFunnelShiftAIR = R"LLVM(
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
declare i32 @llvm.fshl.i32(i32, i32, i32)
declare <2 x i32> @llvm.fshr.v2i32(<2 x i32>, <2 x i32>, <2 x i32>)

define void @cs_funnel(<3 x i32> %gid, ptr addrspace(1) %buf) {
entry:
  %idx = extractelement <3 x i32> %gid, i32 0
  %p = getelementptr i32, ptr addrspace(1) %buf, i32 %idx
  %x = load i32, ptr addrspace(1) %p, align 4
  %rotated = call i32 @llvm.fshl.i32(i32 %x, i32 %x, i32 %idx)
  %a = insertelement <2 x i32> zeroinitializer, i32 %rotated, i32 0
  %b = insertelement <2 x i32> %a, i32 %x, i32 1
  %both = call <2 x i32> @llvm.fshr.v2i32(<2 x i32> %b, <2 x i32> %a, <2 x i32> <i32 7, i32 40>)
  %lo = extractelement <2 x i32> %both, i32 0
  %hi = extractelement <2 x i32> %both, i32 1
  %sum = add i32 %lo, %hi
  store i32 %sum, ptr addrspace(1) %p, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @cs_funnel, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.thread_position_in_grid", !"air.arg_name", !"gid"}
!4 = !{i32 1, !"air.buffer", i32 0, !"air.arg_name", !"buf"}
)LLVM";

void verify_shader(Air2V3DContext *ctx, const char *label, const char *air_ir, Air2V3DStage expected_stage,
                   bool bgra, uint32_t min_tmu, bool print_disasm) {
    Air2V3DCompileOptions opts = air2v3d_default_options();
    opts.swap_color_rb = bgra;
    opts.emit_disassembly = true;
    opts.emit_nir_text = false;

    Air2V3DProgram *prog = nullptr;
    char err[1024]{};
    Air2V3DStatus st = air2v3d_compile(ctx, air_ir, std::strlen(air_ir), &opts, &prog, err, sizeof(err));
    if (st != AIR2V3D_OK) {
        std::cerr << "[FAIL] " << label << ": [" << air2v3d_status_string(st) << "] " << err << "\n";
        std::exit(1);
    }

    MALUM_CHECK(prog != nullptr);
    MALUM_CHECK(prog->stage == expected_stage);
    MALUM_CHECK(prog->qpu_code != nullptr);
    MALUM_CHECK(prog->qpu_inst_count > 0);
    MALUM_CHECK(prog->qpu_code_bytes == prog->qpu_inst_count * sizeof(uint64_t));
    MALUM_CHECK(prog->disassembly != nullptr);
    MALUM_CHECK(prog->threads >= 1 && prog->threads <= 4);
    MALUM_CHECK(prog->tmu_count >= min_tmu);

    std::cout << "[PASS] " << label << " (" << prog->entry_name << "): " << prog->qpu_inst_count
              << " V3D 7.1.7 QPU insns (" << prog->qpu_code_bytes << " B), "
              << static_cast<unsigned>(prog->threads) << "x threads, " << prog->uniform_count << " uniforms, "
              << prog->tmu_count << " TMU ops, " << prog->binding_count << " bindings\n";

    if (print_disasm) {
        std::cout << prog->disassembly << "\n";
    }

    air2v3d_program_destroy(prog);
}

} // namespace

/* 6. Real AIR 2.9 style fragment shader with Function Constants, structured if/else + phi,
 *    constexpr sampler, constant global LUT, and { <4 x float>, i8 } sparse sample return. */
static const char *kAir29BlurComposite = R"IR(
target triple = "air64_v29-apple-macosx27.2.0"

@enable_tint.MTL_FC_INIT_0_b = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_init"
@g_enable_tint = internal addrspace(2) global i8 undef, align 1
@g_weights = internal addrspace(2) constant [2 x float] [float 0.625, float 0.5], align 4
@__air_sampler_state = internal addrspace(2) constant [2 x i64] [i64 0, i64 0], align 8

declare i8 @air.normalize_function_constant_predicate.i8(i8)
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
declare <4 x float> @air.fast_saturate.v4f32(<4 x float>)

define internal void @_GLOBAL__sub_I_test() section "air.static_init" {
  %fc = load i8, ptr addrspace(2) @enable_tint.MTL_FC_INIT_0_b, align 1
  %n = call i8 @air.normalize_function_constant_predicate.i8(i8 %fc)
  store i8 %n, ptr addrspace(2) @g_enable_tint, align 1
  ret void
}

define <4 x float> @fs_air29_fc(<2 x float> %uv, ptr addrspace(1) %tex, ptr addrspace(2) %ubo) {
entry:
  %s0_pair = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) @__air_sampler_state, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %s0 = extractvalue { <4 x float>, i8 } %s0_pair, 0
  %w0_ptr = getelementptr inbounds [2 x float], ptr addrspace(2) @g_weights, i64 0, i64 0
  %w0 = load float, ptr addrspace(2) %w0_ptr, align 4
  %w0v = insertelement <4 x float> undef, float %w0, i32 0
  %w0s = shufflevector <4 x float> %w0v, <4 x float> undef, <4 x i32> zeroinitializer
  %scaled = fmul fast <4 x float> %s0, %w0s
  %flag = load i8, ptr addrspace(2) @g_enable_tint, align 1
  %cond = icmp ne i8 %flag, 0
  br i1 %cond, label %do_tint, label %merge

do_tint:
  %tint = load <4 x float>, ptr addrspace(2) %ubo, align 16
  %tinted = fadd fast <4 x float> %scaled, %tint
  br label %merge

merge:
  %out = phi <4 x float> [ %tinted, %do_tint ], [ %scaled, %entry ]
  %clamped = call <4 x float> @air.fast_saturate.v4f32(<4 x float> %out)
  ret <4 x float> %clamped
}

!air.fragment = !{!0}
!0 = !{ptr @fs_air29_fc, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0}
!3 = !{!4, !5, !6}
!4 = !{i32 0, !"air.fragment_input", !"air.location_index", i32 0, !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, !"air.arg_name", !"tex"}
!6 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, !"air.arg_name", !"ubo"}
)IR";

int main() {
    Air2V3DDeviceTarget pi5 = air2v3d_default_pi5_target();
    Air2V3DContext *ctx = air2v3d_context_create(&pi5);
    MALUM_CHECK(ctx != nullptr);

    verify_shader(ctx, "Vertex Quad + UBO", kMetalVertexAIR, AIR2V3D_STAGE_VERTEX, false, 0, false);
    verify_shader(ctx, "Textured WindowServer Compositor (BGRA)", kMetalTexturedFragAIR,
                  AIR2V3D_STAGE_FRAGMENT, true, 1, false);
    verify_shader(ctx, "macOS 27 Liquid Glass 5-Tap Blur + Tint", kMetalLiquidGlassAIR,
                  AIR2V3D_STAGE_FRAGMENT, true, 5, true);
    verify_shader(ctx, "Compute Kernel SAXPY (SSBO + UBO)", kMetalComputeAIR, AIR2V3D_STAGE_COMPUTE, false, 3,
                  false);

    verify_shader(ctx, "Compute Kernel Funnel Shifts", kMetalFunnelShiftAIR, AIR2V3D_STAGE_COMPUTE, false, 2,
                  false);

    /* Test 6: AIR 2.9 function constants (off vs on) + structured if/else + phi + sparse texture return */
    {
        Air2V3DCompileOptions opts = air2v3d_default_options();
        opts.entry_name = "fs_air29_fc";
        opts.emit_disassembly = true;
        Air2V3DProgram *prog_off = nullptr;
        char err[512]{};
        Air2V3DStatus st = air2v3d_compile(ctx, kAir29BlurComposite, std::strlen(kAir29BlurComposite), &opts,
                                           &prog_off, err, sizeof(err));
        MALUM_CHECK(st == AIR2V3D_OK);
        MALUM_CHECK(prog_off != nullptr);
        MALUM_CHECK(prog_off->qpu_inst_count > 4);
        MALUM_CHECK(prog_off->tmu_count >= 1);

        uint8_t fc_on = 1;
        Air2V3DFunctionConstant fcs[1] = {{0u, &fc_on, sizeof(fc_on)}};
        opts.function_constants = fcs;
        opts.function_constant_count = 1;
        Air2V3DProgram *prog_on = nullptr;
        st = air2v3d_compile(ctx, kAir29BlurComposite, std::strlen(kAir29BlurComposite), &opts, &prog_on, err,
                             sizeof(err));
        MALUM_CHECK(st == AIR2V3D_OK);
        MALUM_CHECK(prog_on != nullptr);
        MALUM_CHECK(prog_on->qpu_inst_count > prog_off->qpu_inst_count); /* Tint branch alive when FC0=1! */
        std::printf("[PASS] fs_air29_fc: FC0=0 -> %u QPU insns, FC0=1 -> %u QPU insns (tmu=%u)\n",
                    prog_off->qpu_inst_count, prog_on->qpu_inst_count, prog_on->tmu_count);
        air2v3d_program_destroy(prog_off);
        air2v3d_program_destroy(prog_on);
    }

    air2v3d_context_destroy(ctx);
    std::cout << "ALL 6 AIR2V3D V3D 7.1.7 QPU COMPILER TESTS PASSED!\n";
    return 0;
}
