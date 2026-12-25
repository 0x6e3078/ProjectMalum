; Offsets into arrays and structures of a module whose data layout does not name i32, read back by test_air_values.c:
; LLVM leaves out entries that equal its defaults, so i32 has 4 bytes here as everywhere. Each value is a word of
; buffer 0 (struct { uchar c; uint a[4]; ushort s; uint b; }, then uint tail[2][3]), copied to buffer 1.
target datalayout = "e-p:64:64:64-i64:64:64-v96:128:128-v128:128:128-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%mixed = type { i8, [4 x i32], i16, i32 }
%all = type { %mixed, [2 x [3 x i32]] }

define void @short_layout(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %a3 = getelementptr inbounds %all, ptr addrspace(2) %in, i64 0, i32 0, i32 1, i64 3
  %v0 = load i32, ptr addrspace(2) %a3, align 4
  store i32 %v0, ptr addrspace(1) %out, align 4
  %b = getelementptr inbounds %all, ptr addrspace(2) %in, i64 0, i32 0, i32 3
  %v1 = load i32, ptr addrspace(2) %b, align 4
  %p1 = getelementptr inbounds [4 x i32], ptr addrspace(1) %out, i64 0, i64 1
  store i32 %v1, ptr addrspace(1) %p1, align 4
  %t = getelementptr inbounds %all, ptr addrspace(2) %in, i64 0, i32 1, i64 1, i64 1
  %v2 = load i32, ptr addrspace(2) %t, align 4
  %p2 = getelementptr inbounds [4 x i32], ptr addrspace(1) %out, i64 0, i64 2
  store i32 %v2, ptr addrspace(1) %p2, align 4
  ret void
}

!air.kernel = !{!10}
!10 = !{ptr @short_layout, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
