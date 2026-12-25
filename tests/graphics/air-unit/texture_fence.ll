; A kernel that reads a texel, writes it, fences and reads it again.
; expected: every texel ends as (2 * old + 1) + old, component by component.
;
; SPDX-License-Identifier: MIT
; Eight lines (six AIR declarations, two fence calls) are the same as in
; aco/test/textures.ll of geerlingguy/windfall, which is under the MIT license.
;
;     kernel void fence_twice(texture2d<uint, access::read_write> t [[texture(0)]],
;                             uint2 gid [[thread_position_in_grid]]) {
;         uint4 old = t.read(gid); t.write(2 * old + 1, gid); t.fence();
;         t.write(t.read(gid) + old, gid); }
source_filename = "texture_fence"
target triple = "air64-apple-darwin16.5.0"

declare ptr addrspace(2) @air.get_read_sampler()
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
declare void @air.fence_texture_2d(ptr addrspace(1))

define void @fence_twice(ptr addrspace(1) %t, <2 x i32> %gid) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r0 = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 3)
  %old = extractvalue { <4 x i32>, i8 } %r0, 0
  %twice = shl <4 x i32> %old, <i32 1, i32 1, i32 1, i32 1>
  %new = add <4 x i32> %twice, <i32 1, i32 1, i32 1, i32 1>
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %t, <2 x i32> %gid, <4 x i32> %new, i32 0, i32 3)
  call void @air.fence_texture_2d(ptr addrspace(1) %t)
  %r1 = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 3)
  %back = extractvalue { <4 x i32>, i8 } %r1, 0
  %sum = add <4 x i32> %back, %old
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %t, <2 x i32> %gid, <4 x i32> %sum, i32 0, i32 3)
  ret void
}

; The same in a loop over a private array, which the translator unrolls. w is 3, 5, 7, 9 here.
; expected: every texel ends as old * w[0] * w[1] * w[2] * w[3].
;     kernel void fence_loop(texture2d<uint, access::read_write> t [[texture(0)]],
;                            constant uint *w [[buffer(1)]], uint2 gid [[thread_position_in_grid]]) {
;         uint a[4]; for (uint i = 0; i < 4; ++i) a[i] = w[i];
;         for (uint i = 0; i < 4; ++i) { t.write(t.read(gid) * a[(i + gid.x) & 3], gid); t.fence(); } }
define void @fence_loop(ptr addrspace(1) %t, ptr addrspace(2) %w, <2 x i32> %gid) {
entry:
  %a = alloca [4 x i32], align 4
  br label %copy

copy:
  %i = phi i32 [ 0, %entry ], [ %i1, %copy ]
  %wi = zext i32 %i to i64
  %from = getelementptr inbounds i32, ptr addrspace(2) %w, i64 %wi
  %word = load i32, ptr addrspace(2) %from, align 4
  %to = getelementptr inbounds [4 x i32], ptr %a, i64 0, i64 %wi
  store i32 %word, ptr %to, align 4
  %i1 = add nuw nsw i32 %i, 1
  %copied = icmp eq i32 %i1, 4
  br i1 %copied, label %start, label %copy

start:
  %x = extractelement <2 x i32> %gid, i64 0
  br label %step

step:
  %j = phi i32 [ 0, %start ], [ %j1, %step ]
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 3)
  %old = extractvalue { <4 x i32>, i8 } %r, 0
  %k = add i32 %j, %x
  %k3 = and i32 %k, 3
  %wk = zext i32 %k3 to i64
  %ap = getelementptr inbounds [4 x i32], ptr %a, i64 0, i64 %wk
  %m = load i32, ptr %ap, align 4
  %m1 = insertelement <4 x i32> poison, i32 %m, i64 0
  %m4 = shufflevector <4 x i32> %m1, <4 x i32> poison, <4 x i32> zeroinitializer
  %new = mul <4 x i32> %m4, %old
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %t, <2 x i32> %gid, <4 x i32> %new, i32 0, i32 3)
  call void @air.fence_texture_2d(ptr addrspace(1) %t)
  %j1 = add nuw nsw i32 %j, 1
  %done = icmp eq i32 %j1, 4
  br i1 %done, label %end, label %step

end:
  ret void
}

; The number of levels and the size of a texture that is only written, which has no view to ask.
; expected: every texel is 100 * levels + width.
;     kernel void written_levels(texture2d<uint, access::write> t [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {
;         t.write(t.get_num_mip_levels() * 100 + t.get_width(), gid); }
declare i32 @air.get_num_mip_levels_texture_2d(ptr addrspace(1))
declare i32 @air.get_width_texture_2d(ptr addrspace(1), i32)
define void @written_levels(ptr addrspace(1) %t, <2 x i32> %gid) {
  %levels = call i32 @air.get_num_mip_levels_texture_2d(ptr addrspace(1) %t)
  %width = call i32 @air.get_width_texture_2d(ptr addrspace(1) %t, i32 0)
  %hundreds = mul i32 %levels, 100
  %n = add i32 %hundreds, %width
  %n1 = insertelement <4 x i32> poison, i32 %n, i64 0
  %n4 = shufflevector <4 x i32> %n1, <4 x i32> poison, <4 x i32> zeroinitializer
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %t, <2 x i32> %gid, <4 x i32> %n4, i32 0, i32 2)
  ret void
}

!air.kernel = !{!3, !8, !12}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @fence_twice, !4, !5}
!4 = !{}
!12 = !{ptr @written_levels, !4, !13}
!13 = !{!14, !7}
!14 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<uint, write>", !"air.arg_name", !"t"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_name", !"texture2d<uint, read_write>", !"air.arg_name", !"t"}
!7 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!8 = !{ptr @fence_loop, !4, !9}
!9 = !{!6, !10, !11}
!10 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"w"}
!11 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
