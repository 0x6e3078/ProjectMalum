; Arithmetic of Metal's safe math mode, read back by test_air_values.c: x and y from buffer 0, the results one after
; another into buffer 1. Without fast-math flags NaNs, infinities, signed zeros and the order of operations count.
; @fast_math has the first two with the flags of the default mode: they are 0 there whatever x is.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define void @safe_math(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load float, ptr addrspace(2) %in, align 4
  %iny = getelementptr inbounds float, ptr addrspace(2) %in, i64 1
  %y = load float, ptr addrspace(2) %iny, align 4
  %r0 = fmul float %x, 0.0
  store float %r0, ptr addrspace(1) %out, align 4
  %r1 = fsub float %x, %x
  %p1 = getelementptr inbounds float, ptr addrspace(1) %out, i64 1
  store float %r1, ptr addrspace(1) %p1, align 4
  %r2 = fdiv float %x, %x
  %p2 = getelementptr inbounds float, ptr addrspace(1) %out, i64 2
  store float %r2, ptr addrspace(1) %p2, align 4
  %s = fadd float %x, %y
  %r3 = fsub float %s, %y
  %p3 = getelementptr inbounds float, ptr addrspace(1) %out, i64 3
  store float %r3, ptr addrspace(1) %p3, align 4
  %r4 = fadd float %x, 0.0
  %p4 = getelementptr inbounds float, ptr addrspace(1) %out, i64 4
  store float %r4, ptr addrspace(1) %p4, align 4
  %r5 = fsub float 0.0, %x
  %p5 = getelementptr inbounds float, ptr addrspace(1) %out, i64 5
  store float %r5, ptr addrspace(1) %p5, align 4
  %r6 = call float @air.fma.f32(float %x, float 0.0, float %y)
  %p6 = getelementptr inbounds float, ptr addrspace(1) %out, i64 6
  store float %r6, ptr addrspace(1) %p6, align 4
  %r7 = call float @air.mix.f32(float %x, float %y, float 0.0)
  %p7 = getelementptr inbounds float, ptr addrspace(1) %out, i64 7
  store float %r7, ptr addrspace(1) %p7, align 4
  %less = fcmp olt float %x, %y
  %r8 = select i1 %less, float 1.0, float 0.0
  %p8 = getelementptr inbounds float, ptr addrspace(1) %out, i64 8
  store float %r8, ptr addrspace(1) %p8, align 4
  %notless = fcmp uge float %x, %y
  %r9 = select i1 %notless, float 1.0, float 0.0
  %p9 = getelementptr inbounds float, ptr addrspace(1) %out, i64 9
  store float %r9, ptr addrspace(1) %p9, align 4
  %nan = fcmp une float %x, %x
  %r10 = select i1 %nan, float 1.0, float 0.0
  %p10 = getelementptr inbounds float, ptr addrspace(1) %out, i64 10
  store float %r10, ptr addrspace(1) %p10, align 4
  %twice = fmul float %x, 2.0
  %r11 = fsub float %twice, %x
  %p11 = getelementptr inbounds float, ptr addrspace(1) %out, i64 11
  store float %r11, ptr addrspace(1) %p11, align 4
  ret void
}

define void @fast_math(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load float, ptr addrspace(2) %in, align 4
  %r0 = fmul fast float %x, 0.0
  store float %r0, ptr addrspace(1) %out, align 4
  %r1 = fsub fast float %x, %x
  %p1 = getelementptr inbounds float, ptr addrspace(1) %out, i64 1
  store float %r1, ptr addrspace(1) %p1, align 4
  ret void
}

declare float @air.fma.f32(float, float, float)
declare float @air.mix.f32(float, float, float)

!air.kernel = !{!10, !15}
!10 = !{ptr @safe_math, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!15 = !{ptr @fast_math, !11, !12}
