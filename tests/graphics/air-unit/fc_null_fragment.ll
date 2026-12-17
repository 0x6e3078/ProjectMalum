; air2nir unit case: a [[function_constant(has_tables)]] device buffer that is absent but
; still referenced under a run-time condition (RenderBox's 'tables'), a select / phi mixing it with a
; null pointer (pointer that may be null, with and without the buffer bound), a pointer null test, and a [[color(expr)]] output whose
; index is a function-constant expression (@rt_expr, stored by the air.static_init constructor).
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

@rt_expr = internal addrspace(2) global i32 0, align 4
@pred_tables = internal addrspace(2) global i8 0, align 1
@has_tables.MTL_FC_INIT_0_b = internal unnamed_addr addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @init, ptr null }]
@llvm.compiler.used = appending global [2 x ptr] [ptr addrspacecast (ptr addrspace(2) @rt_expr to ptr), ptr addrspacecast (ptr addrspace(2) @pred_tables to ptr)], section "llvm.metadata"

declare i8 @air.normalize_function_constant_predicate.i8(i8)

define internal void @init() section "air.static_init" {
  %v = load i8, ptr addrspace(2) @has_tables.MTL_FC_INIT_0_b, align 1
  %b = and i8 %v, 1
  %n = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %b)
  store i8 %n, ptr addrspace(2) @pred_tables, align 1
  %z = zext i8 %b to i32
  store i32 %z, ptr addrspace(2) @rt_expr, align 4
  ret void
}

define <4 x float> @fc_null_fragment(<4 x float> %pos, ptr addrspace(2) %g, ptr addrspace(1) %tables, ptr addrspace(1) %other) {
entry:
  %mode = load i32, ptr addrspace(2) %g, align 4
  %use = icmp eq i32 %mode, 7
  br i1 %use, label %tab, label %join

tab:                                     ; reached only when the uniform says so
  %tp = getelementptr inbounds float, ptr addrspace(1) %tables, i64 3
  %tv = load float, ptr addrspace(1) %tp, align 4
  br label %join

join:
  %r = phi float [ 0.0, %entry ], [ %tv, %tab ]
  %pp = phi ptr addrspace(1) [ null, %entry ], [ %tables, %tab ]
  %pv = load float, ptr addrspace(1) %pp, align 4
  %c2 = icmp sgt i32 %mode, 2
  %sp = select i1 %c2, ptr addrspace(1) %tables, ptr addrspace(1) null
  %sq = getelementptr inbounds float, ptr addrspace(1) %sp, i64 1
  %sv = load float, ptr addrspace(1) %sq, align 4
  %isnull = icmp eq ptr addrspace(1) %sp, null
  %nf = select i1 %isnull, float 1.0, float 0.0
  %o0 = insertelement <4 x float> poison, float %r, i64 0
  %o1 = insertelement <4 x float> %o0, float %sv, i64 1
  %o2 = insertelement <4 x float> %o1, float %nf, i64 2
  %ov = load float, ptr addrspace(1) %other, align 4
  %pw = fadd float %pv, %ov
  %o3 = insertelement <4 x float> %o2, float %pw, i64 3
  ret <4 x float> %o3
}

!air.fragment = !{!0}
!air.function_constants = !{!9}
!0 = !{ptr @fc_null_fragment, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", ptr addrspace(2) @rt_expr, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!3 = !{!4, !5, !6, !8}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint4", !"air.arg_name", !"g"}
!6 = !{i32 2, !"air.function_constant", !7, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 64, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"tables"}
!7 = !{ptr addrspace(2) @pred_tables, !"bool", !"has_tables"}
!8 = !{i32 3, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 64, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"other"}
!9 = !{ptr addrspace(2) @has_tables.MTL_FC_INIT_0_b, !"bool", !"has_tables", i32 0, i1 true}
