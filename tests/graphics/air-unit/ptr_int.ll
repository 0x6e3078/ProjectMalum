; air2nir unit cases: pointers converted to integers and back (ptrtoint / inttoptr).
;  @ptr_int_tg_null:     the address of a threadgroup pointer that may be null, tested for alignment
;                        (the clean-up passes move the select past the ptrtoint)
;  @ptr_int_device:      the address of a device pointer (must fail: V3D shaders have no buffer addresses)
;  @ptr_int_tg_align:    a threadgroup pointer rounded up to 16 bytes with integer arithmetic and converted
;                        back, the shape of ggml's mxfp4 mul_mv
;  @ptr_int_unrelated:   inttoptr of an integer that comes from no pointer (must fail)
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

@tg = internal addrspace(3) global [80 x float] undef, align 16

define void @ptr_int_tg_null(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %t = zext i32 %tid to i64
  %t2 = and i64 %t, 63
  %g = getelementptr inbounds float, ptr addrspace(3) @tg, i64 %t2
  %bit = and i32 %tid, 1
  %odd = icmp ne i32 %bit, 0
  %p = select i1 %odd, ptr addrspace(3) %g, ptr addrspace(3) null
  %pi = ptrtoint ptr addrspace(3) %p to i64
  %lo = and i64 %pi, 15
  %ok = icmp eq i64 %lo, 0
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i64 %t
  %pb = getelementptr inbounds float, ptr addrspace(1) %b, i64 %t
  %va = load float, ptr addrspace(1) %pa, align 4
  %vb = load float, ptr addrspace(1) %pb, align 4
  %v = select i1 %ok, float %va, float %vb
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %v, ptr addrspace(1) %po, align 4
  ret void
}

define void @ptr_int_device(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %t = zext i32 %tid to i64
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i64 %t
  %pi = ptrtoint ptr addrspace(1) %pa to i64
  %lo = and i64 %pi, 15
  %ok = icmp eq i64 %lo, 0
  %pb = getelementptr inbounds float, ptr addrspace(1) %b, i64 %t
  %vb = load float, ptr addrspace(1) %pb, align 4
  %v = select i1 %ok, float 1.0, float %vb
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %v, ptr addrspace(1) %po, align 4
  ret void
}

define void @ptr_int_tg_align(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %t = zext i32 %tid to i64
  %t2 = and i64 %t, 63
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i64 %t
  %pb = getelementptr inbounds float, ptr addrspace(1) %b, i64 %t
  %va = load float, ptr addrspace(1) %pa, align 4
  %vb = load float, ptr addrspace(1) %pb, align 4
  %s = fadd float %va, %vb
  %g = getelementptr inbounds float, ptr addrspace(3) @tg, i64 %t2
  %gi = ptrtoint ptr addrspace(3) %g to i64
  %up = add i64 %gi, 15
  %al = and i64 %up, -16
  %q = inttoptr i64 %al to ptr addrspace(3)
  store float %s, ptr addrspace(3) %q, align 16
  %w = load float, ptr addrspace(3) %q, align 16
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %w, ptr addrspace(1) %po, align 4
  ret void
}

define void @ptr_int_unrelated(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %t = zext i32 %tid to i64
  %q = inttoptr i64 %t to ptr addrspace(1)
  %v = load float, ptr addrspace(1) %q, align 4
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i64 %t
  %pb = getelementptr inbounds float, ptr addrspace(1) %b, i64 %t
  %va = load float, ptr addrspace(1) %pa, align 4
  %vb = load float, ptr addrspace(1) %pb, align 4
  %s = fadd float %va, %vb
  %s2 = fadd float %s, %v
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %s2, ptr addrspace(1) %po, align 4
  ret void
}

!air.kernel = !{!0, !1, !2, !3}
!0 = !{ptr @ptr_int_tg_null, !4, !5}
!1 = !{ptr @ptr_int_device, !4, !5}
!2 = !{ptr @ptr_int_tg_align, !4, !5}
!3 = !{ptr @ptr_int_unrelated, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!8 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!9 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
