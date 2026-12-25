; Arguments behind a float and a half function constant, as Apple's compiler writes them:
;   constant float f [[function_constant(0)]];
;   constant half h [[function_constant(1)]];
;   kernel void fc_float(device uint *out [[buffer(0)]], device uint *a [[buffer(1), function_constant(f)]],
;                        device uint *b [[buffer(2), function_constant(h)]])
; The predicate has the constant's own type. test_air_values.c looks at which buffers the kernel has.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

@pred_f = internal addrspace(2) global float 0.0, align 4
@pred_h = internal addrspace(2) global half 0.0, align 2
@f.MTL_FC_INIT_0_f = internal unnamed_addr addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4
@h.MTL_FC_INIT_1_Dh = internal unnamed_addr addrspace(2) externally_initialized constant half undef, section "air.fc_initializer", align 2
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @init, ptr null }]
@llvm.compiler.used = appending global [2 x ptr] [ptr addrspacecast (ptr addrspace(2) @pred_f to ptr), ptr addrspacecast (ptr addrspace(2) @pred_h to ptr)], section "llvm.metadata"

declare float @air.normalize_function_constant_predicate.f32(float)
declare half @air.normalize_function_constant_predicate.f16(half)

define internal void @init() section "air.static_init" {
  %f = load float, ptr addrspace(2) @f.MTL_FC_INIT_0_f, align 4
  %nf = tail call fast float @air.normalize_function_constant_predicate.f32(float %f)
  store float %nf, ptr addrspace(2) @pred_f, align 4
  %h = load half, ptr addrspace(2) @h.MTL_FC_INIT_1_Dh, align 2
  %nh = tail call fast half @air.normalize_function_constant_predicate.f16(half %h)
  store half %nh, ptr addrspace(2) @pred_h, align 2
  ret void
}

define void @fc_float(ptr addrspace(1) %out, ptr addrspace(1) %a, ptr addrspace(1) %b) {
  %va = load i32, ptr addrspace(1) %a, align 4
  %vb = load i32, ptr addrspace(1) %b, align 4
  %sum = add i32 %va, %vb
  store i32 %sum, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0}
!air.function_constants = !{!8, !9}
!0 = !{ptr @fc_float, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.function_constant", !6, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"a"}
!5 = !{i32 2, !"air.function_constant", !7, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!6 = !{ptr addrspace(2) @pred_f, !"float", !"f"}
!7 = !{ptr addrspace(2) @pred_h, !"half", !"h"}
!8 = !{ptr addrspace(2) @f.MTL_FC_INIT_0_f, !"float", !"f", i32 0, i1 true}
!9 = !{ptr addrspace(2) @h.MTL_FC_INIT_1_Dh, !"half", !"h", i32 1, i1 true}
