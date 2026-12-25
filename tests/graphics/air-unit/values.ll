; Values of AIR intrinsics, read back by test_air_values.c: each kernel reads x from buffer 0 and writes
; its results one after another into buffer 1.
;  @bits_*: ctz(x), clz(x), popcount(x), each of x's own type. Metal: ctz(0) and clz(0) are the width.
;  @round_*: round(x), halves away from zero; a zero result is +0.0, also for a negative x.
;  @pow_*: x and y in, pow(x, y) and powr(x, y) out.
; Apple's GPU gives the values the test expects of all (measured on an M1 with macOS 27).
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define void @bits_i8(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load i8, ptr addrspace(2) %in, align 1
  %ctz = call i8 @air.ctz.i8(i8 %x, i1 false)
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store i8 %ctz, ptr addrspace(1) %p0, align 1
  %clz = call i8 @air.clz.i8(i8 %x, i1 false)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 1
  store i8 %clz, ptr addrspace(1) %p1, align 1
  %popcount = call i8 @air.popcount.i8(i8 %x)
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 2
  store i8 %popcount, ptr addrspace(1) %p2, align 1
  ret void
}

define void @bits_i16(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load i16, ptr addrspace(2) %in, align 2
  %ctz = call i16 @air.ctz.i16(i16 %x, i1 false)
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store i16 %ctz, ptr addrspace(1) %p0, align 2
  %clz = call i16 @air.clz.i16(i16 %x, i1 false)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 2
  store i16 %clz, ptr addrspace(1) %p1, align 2
  %popcount = call i16 @air.popcount.i16(i16 %x)
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store i16 %popcount, ptr addrspace(1) %p2, align 2
  ret void
}

define void @bits_i32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load i32, ptr addrspace(2) %in, align 4
  %ctz = call i32 @air.ctz.i32(i32 %x, i1 false)
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store i32 %ctz, ptr addrspace(1) %p0, align 4
  %clz = call i32 @air.clz.i32(i32 %x, i1 false)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store i32 %clz, ptr addrspace(1) %p1, align 4
  %popcount = call i32 @air.popcount.i32(i32 %x)
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store i32 %popcount, ptr addrspace(1) %p2, align 4
  ret void
}

define void @bits_i64(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load i64, ptr addrspace(2) %in, align 8
  %ctz = call i64 @air.ctz.i64(i64 %x, i1 false)
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store i64 %ctz, ptr addrspace(1) %p0, align 8
  %clz = call i64 @air.clz.i64(i64 %x, i1 false)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store i64 %clz, ptr addrspace(1) %p1, align 8
  %popcount = call i64 @air.popcount.i64(i64 %x)
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store i64 %popcount, ptr addrspace(1) %p2, align 8
  ret void
}

define void @bits_v4i8(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <4 x i8>, ptr addrspace(2) %in, align 4
  %ctz = call <4 x i8> @air.ctz.v4i8(<4 x i8> %x, i1 false)
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store <4 x i8> %ctz, ptr addrspace(1) %p0, align 4
  %clz = call <4 x i8> @air.clz.v4i8(<4 x i8> %x, i1 false)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store <4 x i8> %clz, ptr addrspace(1) %p1, align 4
  %popcount = call <4 x i8> @air.popcount.v4i8(<4 x i8> %x)
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store <4 x i8> %popcount, ptr addrspace(1) %p2, align 4
  ret void
}

define void @bits_v4i16(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <4 x i16>, ptr addrspace(2) %in, align 8
  %ctz = call <4 x i16> @air.ctz.v4i16(<4 x i16> %x, i1 false)
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store <4 x i16> %ctz, ptr addrspace(1) %p0, align 8
  %clz = call <4 x i16> @air.clz.v4i16(<4 x i16> %x, i1 false)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store <4 x i16> %clz, ptr addrspace(1) %p1, align 8
  %popcount = call <4 x i16> @air.popcount.v4i16(<4 x i16> %x)
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store <4 x i16> %popcount, ptr addrspace(1) %p2, align 8
  ret void
}

define void @bits_v2i32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <2 x i32>, ptr addrspace(2) %in, align 8
  %ctz = call <2 x i32> @air.ctz.v2i32(<2 x i32> %x, i1 false)
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store <2 x i32> %ctz, ptr addrspace(1) %p0, align 8
  %clz = call <2 x i32> @air.clz.v2i32(<2 x i32> %x, i1 false)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store <2 x i32> %clz, ptr addrspace(1) %p1, align 8
  %popcount = call <2 x i32> @air.popcount.v2i32(<2 x i32> %x)
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store <2 x i32> %popcount, ptr addrspace(1) %p2, align 8
  ret void
}

define void @bits_v2i64(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <2 x i64>, ptr addrspace(2) %in, align 16
  %ctz = call <2 x i64> @air.ctz.v2i64(<2 x i64> %x, i1 false)
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store <2 x i64> %ctz, ptr addrspace(1) %p0, align 16
  %clz = call <2 x i64> @air.clz.v2i64(<2 x i64> %x, i1 false)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store <2 x i64> %clz, ptr addrspace(1) %p1, align 16
  %popcount = call <2 x i64> @air.popcount.v2i64(<2 x i64> %x)
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 32
  store <2 x i64> %popcount, ptr addrspace(1) %p2, align 16
  ret void
}

define void @round_f32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load float, ptr addrspace(2) %in, align 4
  %r = call float @air.round.f32(float %x)
  store float %r, ptr addrspace(1) %out, align 4
  ret void
}

define void @round_f16(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load half, ptr addrspace(2) %in, align 2
  %r = call half @air.round.f16(half %x)
  store half %r, ptr addrspace(1) %out, align 2
  ret void
}

define void @round_v4f16(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <4 x half>, ptr addrspace(2) %in, align 8
  %r = call <4 x half> @air.round.v4f16(<4 x half> %x)
  store <4 x half> %r, ptr addrspace(1) %out, align 8
  ret void
}

declare i8 @air.ctz.i8(i8, i1)
declare i8 @air.clz.i8(i8, i1)
declare i8 @air.popcount.i8(i8)
declare i16 @air.ctz.i16(i16, i1)
declare i16 @air.clz.i16(i16, i1)
declare i16 @air.popcount.i16(i16)
declare i32 @air.ctz.i32(i32, i1)
declare i32 @air.clz.i32(i32, i1)
declare i32 @air.popcount.i32(i32)
declare i64 @air.ctz.i64(i64, i1)
declare i64 @air.clz.i64(i64, i1)
declare i64 @air.popcount.i64(i64)
declare <4 x i8> @air.ctz.v4i8(<4 x i8>, i1)
declare <4 x i8> @air.clz.v4i8(<4 x i8>, i1)
declare <4 x i8> @air.popcount.v4i8(<4 x i8>)
declare <4 x i16> @air.ctz.v4i16(<4 x i16>, i1)
declare <4 x i16> @air.clz.v4i16(<4 x i16>, i1)
declare <4 x i16> @air.popcount.v4i16(<4 x i16>)
declare <2 x i32> @air.ctz.v2i32(<2 x i32>, i1)
declare <2 x i32> @air.clz.v2i32(<2 x i32>, i1)
declare <2 x i32> @air.popcount.v2i32(<2 x i32>)
declare <2 x i64> @air.ctz.v2i64(<2 x i64>, i1)
declare <2 x i64> @air.clz.v2i64(<2 x i64>, i1)
declare <2 x i64> @air.popcount.v2i64(<2 x i64>)
declare float @air.round.f32(float)
declare half @air.round.f16(half)
declare <4 x half> @air.round.v4f16(<4 x half>)

define void @pow_f32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load float, ptr addrspace(2) %in, align 4
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 4
  %y = load float, ptr addrspace(2) %py, align 4
  %pow = call float @air.pow.f32(float %x, float %y)
  store float %pow, ptr addrspace(1) %out, align 4
  %powr = call float @air.powr.f32(float %x, float %y)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store float %powr, ptr addrspace(1) %p1, align 4
  ret void
}

define void @pow_fast_f32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load float, ptr addrspace(2) %in, align 4
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 4
  %y = load float, ptr addrspace(2) %py, align 4
  %pow = call float @air.fast_pow.f32(float %x, float %y)
  store float %pow, ptr addrspace(1) %out, align 4
  %powr = call float @air.fast_powr.f32(float %x, float %y)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store float %powr, ptr addrspace(1) %p1, align 4
  ret void
}

define void @pow_f16(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load half, ptr addrspace(2) %in, align 2
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 2
  %y = load half, ptr addrspace(2) %py, align 2
  %pow = call half @air.pow.f16(half %x, half %y)
  store half %pow, ptr addrspace(1) %out, align 2
  %powr = call half @air.powr.f16(half %x, half %y)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 2
  store half %powr, ptr addrspace(1) %p1, align 2
  ret void
}

declare float @air.pow.f32(float, float)
declare float @air.powr.f32(float, float)
declare half @air.pow.f16(half, half)
declare half @air.powr.f16(half, half)
declare float @air.fast_pow.f32(float, float)
declare float @air.fast_powr.f32(float, float)

!air.kernel = !{!0, !1, !2, !3, !4, !5, !6, !7, !8, !9, !10, !15, !16, !17}
!0 = !{ptr @bits_i8, !11, !12}
!1 = !{ptr @bits_i16, !11, !12}
!2 = !{ptr @bits_i32, !11, !12}
!3 = !{ptr @bits_i64, !11, !12}
!4 = !{ptr @bits_v4i8, !11, !12}
!5 = !{ptr @bits_v4i16, !11, !12}
!6 = !{ptr @bits_v2i32, !11, !12}
!7 = !{ptr @bits_v2i64, !11, !12}
!8 = !{ptr @round_f32, !11, !12}
!9 = !{ptr @round_f16, !11, !12}
!10 = !{ptr @round_v4f16, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!15 = !{ptr @pow_f32, !11, !12}
!16 = !{ptr @pow_fast_f32, !11, !12}
!17 = !{ptr @pow_f16, !11, !12}
