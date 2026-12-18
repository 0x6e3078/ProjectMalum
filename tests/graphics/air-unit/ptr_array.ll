; air2nir unit cases: buffer pointers kept in thread-private arrays, the shape of ggml's mul_mv
; kernels (llama.cpp's Metal backend keeps row pointers in 'ax[NR0]').
;  @ptr_array_device:    two device buffers' pointers in one array, read back at a run-time index
;  @ptr_array_null:      a null pointer and a pointer that may be null in one array
;  @ptr_array_two_kinds: device pointers in one array, threadgroup pointers in another
;  @ptr_array_mixed:     device and threadgroup pointers in the same array (must fail)
; Every array is read at a run-time index, so the cleanup passes (SROA) cannot fold it away.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

@tg = internal addrspace(3) global [64 x float] undef, align 4

define void @ptr_array_device(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %arr = alloca [2 x ptr addrspace(1)], align 8
  %t = zext i32 %tid to i64
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i64 %t
  %pb = getelementptr inbounds float, ptr addrspace(1) %b, i64 %t
  store ptr addrspace(1) %pa, ptr %arr, align 8
  %s1 = getelementptr inbounds [2 x ptr addrspace(1)], ptr %arr, i64 0, i64 1
  store ptr addrspace(1) %pb, ptr %s1, align 8
  %i = and i64 %t, 1
  %si = getelementptr inbounds [2 x ptr addrspace(1)], ptr %arr, i64 0, i64 %i
  %p = load ptr addrspace(1), ptr %si, align 8
  %v = load float, ptr addrspace(1) %p, align 4
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %v, ptr addrspace(1) %po, align 4
  ret void
}

define void @ptr_array_null(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %arr = alloca [3 x ptr addrspace(1)], align 8
  %t = zext i32 %tid to i64
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i64 %t
  store ptr addrspace(1) %pa, ptr %arr, align 8
  %s1 = getelementptr inbounds [3 x ptr addrspace(1)], ptr %arr, i64 0, i64 1
  store ptr addrspace(1) null, ptr %s1, align 8
  %odd = icmp ne i32 %tid, 0
  %maybe = select i1 %odd, ptr addrspace(1) %b, ptr addrspace(1) null
  %s2 = getelementptr inbounds [3 x ptr addrspace(1)], ptr %arr, i64 0, i64 2
  store ptr addrspace(1) %maybe, ptr %s2, align 8
  %i = urem i64 %t, 3
  %si = getelementptr inbounds [3 x ptr addrspace(1)], ptr %arr, i64 0, i64 %i
  %p = load ptr addrspace(1), ptr %si, align 8
  %v = load float, ptr addrspace(1) %p, align 4
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %v, ptr addrspace(1) %po, align 4
  ret void
}

define void @ptr_array_two_kinds(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %dev = alloca [2 x ptr addrspace(1)], align 8
  %shr = alloca [2 x ptr addrspace(3)], align 8
  %t = zext i32 %tid to i64
  %t2 = and i64 %t, 63
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i64 %t
  %pb = getelementptr inbounds float, ptr addrspace(1) %b, i64 %t
  store ptr addrspace(1) %pa, ptr %dev, align 8
  %d1 = getelementptr inbounds [2 x ptr addrspace(1)], ptr %dev, i64 0, i64 1
  store ptr addrspace(1) %pb, ptr %d1, align 8
  %g0 = getelementptr inbounds [64 x float], ptr addrspace(3) @tg, i64 0, i64 %t2
  %g1 = getelementptr inbounds [64 x float], ptr addrspace(3) @tg, i64 0, i64 0
  store ptr addrspace(3) %g0, ptr %shr, align 8
  %h1 = getelementptr inbounds [2 x ptr addrspace(3)], ptr %shr, i64 0, i64 1
  store ptr addrspace(3) %g1, ptr %h1, align 8
  %i = and i64 %t, 1
  %di = getelementptr inbounds [2 x ptr addrspace(1)], ptr %dev, i64 0, i64 %i
  %p = load ptr addrspace(1), ptr %di, align 8
  %v = load float, ptr addrspace(1) %p, align 4
  %hi = getelementptr inbounds [2 x ptr addrspace(3)], ptr %shr, i64 0, i64 %i
  %q = load ptr addrspace(3), ptr %hi, align 8
  store float %v, ptr addrspace(3) %q, align 4
  %w = load float, ptr addrspace(3) %g0, align 4
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %w, ptr addrspace(1) %po, align 4
  ret void
}

define void @ptr_array_mixed(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %arr = alloca [2 x ptr], align 8
  %t = zext i32 %tid to i64
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i64 %t
  store ptr addrspace(1) %pa, ptr %arr, align 8
  %s1 = getelementptr inbounds [2 x ptr], ptr %arr, i64 0, i64 1
  store ptr addrspace(3) @tg, ptr %s1, align 8
  %i = and i64 %t, 1
  %si = getelementptr inbounds [2 x ptr], ptr %arr, i64 0, i64 %i
  %p = load ptr addrspace(1), ptr %si, align 8
  %v = load float, ptr addrspace(1) %p, align 4
  store float %v, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0, !1, !2, !3}
!0 = !{ptr @ptr_array_device, !4, !5}
!1 = !{ptr @ptr_array_null, !4, !5}
!2 = !{ptr @ptr_array_two_kinds, !4, !5}
!3 = !{ptr @ptr_array_mixed, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!8 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!9 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
