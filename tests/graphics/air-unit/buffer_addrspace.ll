; air2nir unit cases: air.buffer arguments whose metadata has no air.address_space entry, as in the
; older AIR (metallib 2.4) of the iOS Simulator's runtime libraries. The address space comes from
; the argument's pointer type instead.
;  @bas_vertex:      a constant buffer (ptr addrspace(2)) in a vertex function
;  @bas_fragment:    a constant and a device buffer in a fragment function
;  @bas_kernel:      a device buffer that is written (ptr addrspace(1), an SSBO) and a constant
;                    buffer in a compute kernel
;  @bas_threadgroup: a threadgroup buffer (ptr addrspace(3)) in a compute kernel
;  @bas_not_pointer: an air.buffer argument that is not a pointer (must fail)
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define <4 x float> @bas_vertex(<4 x float> %p, ptr addrspace(2) %scale) {
  %s = load <4 x float>, ptr addrspace(2) %scale, align 16
  %r = fmul <4 x float> %p, %s
  ret <4 x float> %r
}

define <4 x float> @bas_fragment(<4 x float> %pos, ptr addrspace(2) %colour, ptr addrspace(1) %alpha) {
  %c = load <4 x float>, ptr addrspace(2) %colour, align 16
  %ap = getelementptr inbounds float, ptr addrspace(1) %alpha, i64 2
  %a = load float, ptr addrspace(1) %ap, align 4
  %r = insertelement <4 x float> %c, float %a, i64 3
  ret <4 x float> %r
}

define void @bas_kernel(ptr addrspace(1) %out, ptr addrspace(2) %k, i32 %tid) {
  %t = zext i32 %tid to i64
  %kv = load float, ptr addrspace(2) %k, align 4
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  %v = load float, ptr addrspace(1) %po, align 4
  %s = fmul float %v, %kv
  store float %s, ptr addrspace(1) %po, align 4
  ret void
}

define void @bas_threadgroup(ptr addrspace(1) %out, ptr addrspace(3) %tg, i32 %tid) {
  %t = zext i32 %tid to i64
  %t2 = and i64 %t, 63
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  %v = load float, ptr addrspace(1) %po, align 4
  %pg = getelementptr inbounds float, ptr addrspace(3) %tg, i64 %t2
  store float %v, ptr addrspace(3) %pg, align 4
  %w = load float, ptr addrspace(3) %tg, align 4
  store float %w, ptr addrspace(1) %po, align 4
  ret void
}

define void @bas_not_pointer(ptr addrspace(1) %out, i32 %n, i32 %tid) {
  %t = zext i32 %tid to i64
  %f = uitofp i32 %n to float
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %f, ptr addrspace(1) %po, align 4
  ret void
}

!air.vertex = !{!0}
!0 = !{ptr @bas_vertex, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4"}
!3 = !{!4, !5}
!4 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4"}
!5 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"scale"}
!air.fragment = !{!6}
!6 = !{ptr @bas_fragment, !7, !9}
!7 = !{!8}
!8 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!9 = !{!10, !11, !12}
!10 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!11 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"colour"}
!12 = !{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"alpha"}
!air.kernel = !{!13, !14, !15}
!13 = !{ptr @bas_kernel, !16, !17}
!14 = !{ptr @bas_threadgroup, !16, !21}
!15 = !{ptr @bas_not_pointer, !16, !24}
!16 = !{}
!17 = !{!18, !19, !20}
!18 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!19 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"k"}
!20 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!21 = !{!18, !22, !20}
!22 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"tg"}
!24 = !{!18, !25, !20}
!25 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
