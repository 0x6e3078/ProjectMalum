; An OpenCL kernel as Apple's OpenCL compiles it, for test_opencl.c: its arguments' air.location_index counts from 0.
target triple = "air64_v29-apple-macosx27.2.0"

declare i32 @air.get_global_offset.i32(i32)
declare i32 @air.get_work_dim.i32()
declare i32 @air.get_channel_order_texture_2d(ptr addrspace(1))
declare float @air.calculate_unclamped_lod_texture_2d(ptr addrspace(1), ptr addrspace(2), <2 x float>, i32)

define void @__entry_words(ptr addrspace(1) %out, ptr addrspace(2) %by_value, ptr addrspace(1) %image) {
  %offset = call i32 @air.get_global_offset.i32(i32 1)
  store i32 %offset, ptr addrspace(1) %out, align 4
  %dims = call i32 @air.get_work_dim.i32()
  %p1 = getelementptr i32, ptr addrspace(1) %out, i64 1
  store i32 %dims, ptr addrspace(1) %p1, align 4
  %order = call i32 @air.get_channel_order_texture_2d(ptr addrspace(1) %image)
  %p2 = getelementptr i32, ptr addrspace(1) %out, i64 2
  store i32 %order, ptr addrspace(1) %p2, align 4
  %value = load i32, ptr addrspace(2) %by_value, align 4
  %p3 = getelementptr i32, ptr addrspace(1) %out, i64 3
  store i32 %value, ptr addrspace(1) %p3, align 4
  ret void
}

define void @lod(ptr addrspace(1) %out, ptr addrspace(1) %image, ptr addrspace(2) %sampler) {
  %l = call float @air.calculate_unclamped_lod_texture_2d(ptr addrspace(1) %image, ptr addrspace(2) %sampler, <2 x float> <float 5.000000e-01, float 2.500000e-01>, i32 0)
  store float %l, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0, !6}

!0 = !{ptr @__entry_words, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"by_value"}
!5 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<unknown, read>", !"air.arg_name", !"image"}
!6 = !{ptr @lod, !1, !7}
!7 = !{!3, !8, !9}
!8 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"image"}
!9 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"sampler"}
