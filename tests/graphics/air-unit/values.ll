; Values of AIR intrinsics, read back by test_air_values.c: each kernel reads x from buffer 0 and writes
; its results one after another into buffer 1.
;  @bits_*: ctz(x), clz(x), popcount(x), each of x's own type. Metal: ctz(0) and clz(0) are the width.
;  @round_*: round(x), halves away from zero; a zero result is +0.0, also for a negative x.
;  @pow_*: x and y in, pow(x, y) and powr(x, y) out.
;  @fmod_*: x and y in, fmod(x, y) out.
;  @frexp_*: x in, its fraction and exponent out.
;  @narrow_*: x as short, ushort, char, uchar: towards zero, the nearest value outside the range, 0 for NaN.
;  @srgb_pack: pack_float_to_srgb_unorm4x8(x), pack_half_to_srgb_unorm4x8(half4(x)); alpha stays linear.
;  @srgb_unpack: unpack_unorm4x8_srgb_to_float(x).
;  @bool_index: bool b = n > 5; v[b], then float2 w = v.xy; w[b] = 50.
;  @cas_*: expected and desired from buffer 0, atomic_compare_exchange_weak_explicit on out[4] or threadgroup
;    memory; its result, then expected. The AIR call returns what it found; Apple's compiler compares that.
;  @cas_loop, @cas_lock: exchanges repeated until one succeeds.
;  @funnel_*: x, y and n in; llvm.fshl(x, y, n), llvm.fshr(x, y, n) and both with x twice out. Values from LLVM's
;    language reference.
;  @funnel_constant: the same of i32 with the counts 0, 7, 32 and 39.
; Apple's GPU gives the values the test expects of the others (measured on an M1 with macOS 27).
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

define void @narrow_f32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load float, ptr addrspace(2) %in, align 4
  %r0 = call i16 @air.convert.s.i16.f.f32(float %x)
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store i16 %r0, ptr addrspace(1) %p0, align 2
  %r1 = call i16 @air.convert.u.i16.f.f32(float %x)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 2
  store i16 %r1, ptr addrspace(1) %p1, align 2
  %r2 = call i8 @air.convert.s.i8.f.f32(float %x)
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store i8 %r2, ptr addrspace(1) %p2, align 1
  %r3 = call i8 @air.convert.u.i8.f.f32(float %x)
  %p3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 5
  store i8 %r3, ptr addrspace(1) %p3, align 1
  ret void
}

define void @narrow_v4f16(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <4 x half>, ptr addrspace(2) %in, align 8
  %r0 = call <4 x i16> @air.convert.s.v4i16.f.v4f16(<4 x half> %x)
  %p0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store <4 x i16> %r0, ptr addrspace(1) %p0, align 8
  %r1 = call <4 x i16> @air.convert.u.v4i16.f.v4f16(<4 x half> %x)
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store <4 x i16> %r1, ptr addrspace(1) %p1, align 8
  %r2 = call <4 x i8> @air.convert.s.v4i8.f.v4f16(<4 x half> %x)
  %p2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store <4 x i8> %r2, ptr addrspace(1) %p2, align 4
  %r3 = call <4 x i8> @air.convert.u.v4i8.f.v4f16(<4 x half> %x)
  %p3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 20
  store <4 x i8> %r3, ptr addrspace(1) %p3, align 4
  ret void
}

define void @srgb_pack(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <4 x float>, ptr addrspace(2) %in, align 16
  %r = call i32 @air.pack.unorm4x8.srgb.v4f32(<4 x float> %x)
  store i32 %r, ptr addrspace(1) %out, align 4
  %h = call <4 x half> @air.convert.f.v4f16.f.v4f32(<4 x float> %x)
  %rh = call i32 @air.pack.unorm4x8.srgb.v4f16(<4 x half> %h)
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i64 1
  store i32 %rh, ptr addrspace(1) %p, align 4
  ret void
}

define void @srgb_unpack(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load i32, ptr addrspace(2) %in, align 4
  %r = call <4 x float> @air.unpack.unorm4x8.srgb.v4f32(i32 %x)
  store <4 x float> %r, ptr addrspace(1) %out, align 16
  ret void
}

define void @bool_index(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %v = load <4 x float>, ptr addrspace(2) %in, align 16
  %pn = getelementptr inbounds i32, ptr addrspace(2) %in, i64 4
  %n = load i32, ptr addrspace(2) %pn, align 4
  %b = icmp ugt i32 %n, 5
  %r = extractelement <4 x float> %v, i1 %b
  store float %r, ptr addrspace(1) %out, align 4
  %w = shufflevector <4 x float> %v, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %i = insertelement <2 x float> %w, float 5.000000e+01, i1 %b
  %p = getelementptr inbounds <2 x float>, ptr addrspace(1) %out, i64 1
  store <2 x float> %i, ptr addrspace(1) %p, align 8
  ret void
}

@const_u8 = internal addrspace(2) global i8 0, align 1
@const_s8 = internal addrspace(2) global i8 0, align 1
@const_v2s8 = internal addrspace(2) global <2 x i8> zeroinitializer, align 2
@const_u16 = internal addrspace(2) global i16 0, align 2
@const_s16 = internal addrspace(2) global i16 0, align 2
@const_s32 = internal addrspace(2) global i32 0, align 4
@const_u32 = internal addrspace(2) global i32 0, align 4
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @init, ptr null }]

; constant uchar const_u8 = uchar(300.0f); and so on: 300, -300, half2(200, NaN), -5, 40000, 3e9, 5e9
define internal void @init() section "air.static_init" {
  %a = call i8 @air.convert.u.i8.f.f32(float 3.000000e+02)
  store i8 %a, ptr addrspace(2) @const_u8, align 1
  %b = call i8 @air.convert.s.i8.f.f32(float -3.000000e+02)
  store i8 %b, ptr addrspace(2) @const_s8, align 1
  %c = call <2 x i8> @air.convert.s.v2i8.f.v2f16(<2 x half> <half 0xH6A40, half 0xH7E00>)
  store <2 x i8> %c, ptr addrspace(2) @const_v2s8, align 2
  %d = call i16 @air.convert.u.i16.f.f32(float -5.000000e+00)
  store i16 %d, ptr addrspace(2) @const_u16, align 2
  %e = call i16 @air.convert.s.i16.f.f32(float 4.000000e+04)
  store i16 %e, ptr addrspace(2) @const_s16, align 2
  %f = call i32 @air.convert.s.i32.f.f32(float 3.000000e+09)
  store i32 %f, ptr addrspace(2) @const_s32, align 4
  %g = call i32 @air.convert.u.i32.f.f32(float 5.000000e+09)
  store i32 %g, ptr addrspace(2) @const_u32, align 4
  ret void
}

define void @narrow_constant(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %a = load i8, ptr addrspace(2) @const_u8, align 1
  store i8 %a, ptr addrspace(1) %out, align 1
  %b = load i8, ptr addrspace(2) @const_s8, align 1
  %pb = getelementptr inbounds i8, ptr addrspace(1) %out, i64 1
  store i8 %b, ptr addrspace(1) %pb, align 1
  %c = load <2 x i8>, ptr addrspace(2) @const_v2s8, align 2
  %pc = getelementptr inbounds i8, ptr addrspace(1) %out, i64 2
  store <2 x i8> %c, ptr addrspace(1) %pc, align 2
  %d = load i16, ptr addrspace(2) @const_u16, align 2
  %pd = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store i16 %d, ptr addrspace(1) %pd, align 2
  %e = load i16, ptr addrspace(2) @const_s16, align 2
  %pe = getelementptr inbounds i8, ptr addrspace(1) %out, i64 6
  store i16 %e, ptr addrspace(1) %pe, align 2
  %f = load i32, ptr addrspace(2) @const_s32, align 4
  %pf = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store i32 %f, ptr addrspace(1) %pf, align 4
  %g = load i32, ptr addrspace(2) @const_u32, align 4
  %pg = getelementptr inbounds i8, ptr addrspace(1) %out, i64 12
  store i32 %g, ptr addrspace(1) %pg, align 4
  ret void
}

declare <2 x i8> @air.convert.s.v2i8.f.v2f16(<2 x half>)
declare i32 @air.convert.s.i32.f.f32(float)
declare i32 @air.convert.u.i32.f.f32(float)
declare i8 @air.ctz.i8(i8, i1)
declare i16 @air.convert.s.i16.f.f32(float)
declare i16 @air.convert.u.i16.f.f32(float)
declare i8 @air.convert.s.i8.f.f32(float)
declare i8 @air.convert.u.i8.f.f32(float)
declare <4 x i16> @air.convert.s.v4i16.f.v4f16(<4 x half>)
declare <4 x i16> @air.convert.u.v4i16.f.v4f16(<4 x half>)
declare <4 x i8> @air.convert.s.v4i8.f.v4f16(<4 x half>)
declare <4 x i8> @air.convert.u.v4i8.f.v4f16(<4 x half>)
declare <4 x half> @air.convert.f.v4f16.f.v4f32(<4 x float>)
declare i32 @air.pack.unorm4x8.srgb.v4f32(<4 x float>)
declare i32 @air.pack.unorm4x8.srgb.v4f16(<4 x half>)
declare <4 x float> @air.unpack.unorm4x8.srgb.v4f32(i32)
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

define void @cas_u32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %e = alloca i32, align 4
  %expected = load i32, ptr addrspace(2) %in, align 4
  %pd = getelementptr inbounds i32, ptr addrspace(2) %in, i64 1
  %desired = load i32, ptr addrspace(2) %pd, align 4
  store i32 %expected, ptr %e, align 4
  %mem = getelementptr inbounds i32, ptr addrspace(1) %out, i64 4
  %old = call i32 @air.atomic.global.cmpxchg.weak.i32(ptr addrspace(1) %mem, ptr %e, i32 %desired, i32 0, i32 0, i32 2, i32 0, i1 false)
  %ok = icmp eq i32 %old, %expected
  %r = zext i1 %ok to i32
  store i32 %r, ptr addrspace(1) %out, align 4
  %after = load i32, ptr %e, align 4
  %p1 = getelementptr inbounds i32, ptr addrspace(1) %out, i64 1
  store i32 %after, ptr addrspace(1) %p1, align 4
  ret void
}
define void @cas_f32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %e = alloca float, align 4
  %expected = load float, ptr addrspace(2) %in, align 4
  %pd = getelementptr inbounds float, ptr addrspace(2) %in, i64 1
  %desired = load float, ptr addrspace(2) %pd, align 4
  store float %expected, ptr %e, align 4
  %mem = getelementptr inbounds float, ptr addrspace(1) %out, i64 4
  %old = call float @air.atomic.global.cmpxchg.weak.f32(ptr addrspace(1) %mem, ptr %e, float %desired, i32 0, i32 0, i32 2, i32 0, i1 false)
  %a = bitcast float %expected to i32
  %b = bitcast float %old to i32
  %ok = icmp eq i32 %a, %b
  %r = zext i1 %ok to i32
  store i32 %r, ptr addrspace(1) %out, align 4
  %after = load float, ptr %e, align 4
  %p1 = getelementptr inbounds float, ptr addrspace(1) %out, i64 1
  store float %after, ptr addrspace(1) %p1, align 4
  ret void
}
@cas_shared = internal unnamed_addr addrspace(3) global [8 x i32] undef, align 4
define void @cas_local(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %e = alloca i32, align 4
  %expected = load i32, ptr addrspace(2) %in, align 4
  %pd = getelementptr inbounds i32, ptr addrspace(2) %in, i64 1
  %desired = load i32, ptr addrspace(2) %pd, align 4
  store i32 %expected, ptr %e, align 4
  %old = call i32 @air.atomic.local.cmpxchg.weak.i32(ptr addrspace(3) @cas_shared, ptr %e, i32 %desired, i32 0, i32 0, i32 1, i32 0, i1 false)
  %ok = icmp eq i32 %old, %expected
  %r = zext i1 %ok to i32
  store i32 %r, ptr addrspace(1) %out, align 4
  %after = load i32, ptr %e, align 4
  %p1 = getelementptr inbounds i32, ptr addrspace(1) %out, i64 1
  store i32 %after, ptr addrspace(1) %p1, align 4
  ret void
}
define void @cas_loop(ptr addrspace(2) %in, ptr addrspace(1) %out) {
entry:
  %e = alloca i32, align 4
  %first = load i32, ptr addrspace(2) %in, align 4
  %pd = getelementptr inbounds i32, ptr addrspace(2) %in, i64 1
  %add = load i32, ptr addrspace(2) %pd, align 4
  %mem = getelementptr inbounds i32, ptr addrspace(1) %out, i64 4
  br label %again
again:
  %expected = phi i32 [ %first, %entry ], [ %after, %again ]
  %desired = add i32 %expected, %add
  store i32 %expected, ptr %e, align 4
  %old = call i32 @air.atomic.global.cmpxchg.weak.i32(ptr addrspace(1) %mem, ptr %e, i32 %desired, i32 0, i32 0, i32 2, i32 0, i1 false)
  %ok = icmp eq i32 %expected, %old
  %after = load i32, ptr %e, align 4
  br i1 %ok, label %done, label %again
done:
  store i32 %after, ptr addrspace(1) %out, align 4
  ret void
}
define void @cas_lock(ptr addrspace(2) %in, ptr addrspace(1) %out) {
entry:
  %e = alloca i32, align 4
  %mem = getelementptr inbounds i32, ptr addrspace(1) %out, i64 4
  br label %again
again:
  store i32 0, ptr %e, align 4
  %old = call i32 @air.atomic.global.cmpxchg.weak.i32(ptr addrspace(1) %mem, ptr %e, i32 1, i32 0, i32 0, i32 2, i32 0, i1 false)
  %taken = icmp eq i32 %old, 0
  %after = load i32, ptr %e, align 4
  br i1 %taken, label %done, label %again
done:
  store i32 %after, ptr addrspace(1) %out, align 4
  ret void
}
declare i32 @air.atomic.global.cmpxchg.weak.i32(ptr addrspace(1), ptr, i32, i32, i32, i32, i32, i1)
declare float @air.atomic.global.cmpxchg.weak.f32(ptr addrspace(1), ptr, float, i32, i32, i32, i32, i1)
declare i32 @air.atomic.local.cmpxchg.weak.i32(ptr addrspace(3), ptr, i32, i32, i32, i32, i32, i1)

!air.kernel = !{!0, !1, !2, !3, !4, !5, !6, !7, !8, !9, !10, !15, !16, !17, !18, !19, !20, !21, !22, !23, !24, !25, !90, !91, !92, !93, !94, !95, !96, !97, !98, !30, !31, !32, !33, !34, !35, !36, !37, !38, !39}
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
!15 = !{ptr @narrow_f32, !11, !12}
!16 = !{ptr @narrow_v4f16, !11, !12}
!17 = !{ptr @srgb_pack, !11, !12}
!18 = !{ptr @srgb_unpack, !11, !12}
!19 = !{ptr @bool_index, !11, !12}
!20 = !{ptr @narrow_constant, !11, !12}
!21 = !{ptr @cas_u32, !11, !12}
!22 = !{ptr @cas_f32, !11, !12}
!23 = !{ptr @cas_local, !11, !12}
!24 = !{ptr @cas_loop, !11, !12}
!25 = !{ptr @cas_lock, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!90 = !{ptr @pow_f32, !11, !12}
!91 = !{ptr @pow_fast_f32, !11, !12}
!92 = !{ptr @pow_f16, !11, !12}
!93 = !{ptr @fmod_f32, !11, !12}
!94 = !{ptr @fmod_fast_f32, !11, !12}
!95 = !{ptr @fmod_f16, !11, !12}
!96 = !{ptr @frexp_f32, !11, !12}
!97 = !{ptr @frexp_fast_f32, !11, !12}
!98 = !{ptr @frexp_f16, !11, !12}

define void @fmod_f32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load float, ptr addrspace(2) %in, align 4
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 4
  %y = load float, ptr addrspace(2) %py, align 4
  %mod = call float @air.fmod.f32(float %x, float %y)
  store float %mod, ptr addrspace(1) %out, align 4
  ret void
}

define void @fmod_fast_f32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load float, ptr addrspace(2) %in, align 4
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 4
  %y = load float, ptr addrspace(2) %py, align 4
  %mod = call float @air.fast_fmod.f32(float %x, float %y)
  store float %mod, ptr addrspace(1) %out, align 4
  ret void
}

define void @fmod_f16(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load half, ptr addrspace(2) %in, align 2
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 2
  %y = load half, ptr addrspace(2) %py, align 2
  %mod = call half @air.fmod.f16(half %x, half %y)
  store half %mod, ptr addrspace(1) %out, align 2
  ret void
}

define void @frexp_f32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %e = alloca i32, align 4
  %x = load float, ptr addrspace(2) %in, align 4
  %sig = call float @air.frexp.f32.i32(float %x, ptr %e)
  store float %sig, ptr addrspace(1) %out, align 4
  %exp = load i32, ptr %e, align 4
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store i32 %exp, ptr addrspace(1) %p1, align 4
  ret void
}

define void @frexp_fast_f32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %e = alloca i32, align 4
  %x = load float, ptr addrspace(2) %in, align 4
  %sig = call float @air.fast_frexp.f32.i32(float %x, ptr %e)
  store float %sig, ptr addrspace(1) %out, align 4
  %exp = load i32, ptr %e, align 4
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store i32 %exp, ptr addrspace(1) %p1, align 4
  ret void
}

define void @frexp_f16(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %e = alloca i32, align 4
  %x = load half, ptr addrspace(2) %in, align 2
  %sig = call half @air.frexp.f16.i32(half %x, ptr %e)
  store half %sig, ptr addrspace(1) %out, align 2
  %exp = load i32, ptr %e, align 4
  %p1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store i32 %exp, ptr addrspace(1) %p1, align 4
  ret void
}

declare float @air.fmod.f32(float, float)
declare float @air.fast_fmod.f32(float, float)
declare half @air.fmod.f16(half, half)
declare float @air.frexp.f32.i32(float, ptr)
declare float @air.fast_frexp.f32.i32(float, ptr)
declare half @air.frexp.f16.i32(half, ptr)

define void @funnel_i8(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %px = getelementptr inbounds i8, ptr addrspace(2) %in, i64 0
  %x = load i8, ptr addrspace(2) %px, align 1
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 1
  %y = load i8, ptr addrspace(2) %py, align 1
  %pn = getelementptr inbounds i8, ptr addrspace(2) %in, i64 2
  %n = load i8, ptr addrspace(2) %pn, align 1
  %r0 = call i8 @llvm.fshl.i8(i8 %x, i8 %y, i8 %n)
  %q0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store i8 %r0, ptr addrspace(1) %q0, align 1
  %r1 = call i8 @llvm.fshr.i8(i8 %x, i8 %y, i8 %n)
  %q1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 1
  store i8 %r1, ptr addrspace(1) %q1, align 1
  %r2 = call i8 @llvm.fshl.i8(i8 %x, i8 %x, i8 %n)
  %q2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 2
  store i8 %r2, ptr addrspace(1) %q2, align 1
  %r3 = call i8 @llvm.fshr.i8(i8 %x, i8 %x, i8 %n)
  %q3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 3
  store i8 %r3, ptr addrspace(1) %q3, align 1
  ret void
}

define void @funnel_i16(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %px = getelementptr inbounds i8, ptr addrspace(2) %in, i64 0
  %x = load i16, ptr addrspace(2) %px, align 2
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 2
  %y = load i16, ptr addrspace(2) %py, align 2
  %pn = getelementptr inbounds i8, ptr addrspace(2) %in, i64 4
  %n = load i16, ptr addrspace(2) %pn, align 2
  %r0 = call i16 @llvm.fshl.i16(i16 %x, i16 %y, i16 %n)
  %q0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store i16 %r0, ptr addrspace(1) %q0, align 2
  %r1 = call i16 @llvm.fshr.i16(i16 %x, i16 %y, i16 %n)
  %q1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 2
  store i16 %r1, ptr addrspace(1) %q1, align 2
  %r2 = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 %n)
  %q2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store i16 %r2, ptr addrspace(1) %q2, align 2
  %r3 = call i16 @llvm.fshr.i16(i16 %x, i16 %x, i16 %n)
  %q3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 6
  store i16 %r3, ptr addrspace(1) %q3, align 2
  ret void
}

define void @funnel_i32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %px = getelementptr inbounds i8, ptr addrspace(2) %in, i64 0
  %x = load i32, ptr addrspace(2) %px, align 4
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 4
  %y = load i32, ptr addrspace(2) %py, align 4
  %pn = getelementptr inbounds i8, ptr addrspace(2) %in, i64 8
  %n = load i32, ptr addrspace(2) %pn, align 4
  %r0 = call i32 @llvm.fshl.i32(i32 %x, i32 %y, i32 %n)
  %q0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store i32 %r0, ptr addrspace(1) %q0, align 4
  %r1 = call i32 @llvm.fshr.i32(i32 %x, i32 %y, i32 %n)
  %q1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store i32 %r1, ptr addrspace(1) %q1, align 4
  %r2 = call i32 @llvm.fshl.i32(i32 %x, i32 %x, i32 %n)
  %q2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store i32 %r2, ptr addrspace(1) %q2, align 4
  %r3 = call i32 @llvm.fshr.i32(i32 %x, i32 %x, i32 %n)
  %q3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 12
  store i32 %r3, ptr addrspace(1) %q3, align 4
  ret void
}

define void @funnel_i64(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %px = getelementptr inbounds i8, ptr addrspace(2) %in, i64 0
  %x = load i64, ptr addrspace(2) %px, align 8
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 8
  %y = load i64, ptr addrspace(2) %py, align 8
  %pn = getelementptr inbounds i8, ptr addrspace(2) %in, i64 16
  %n = load i64, ptr addrspace(2) %pn, align 8
  %r0 = call i64 @llvm.fshl.i64(i64 %x, i64 %y, i64 %n)
  %q0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store i64 %r0, ptr addrspace(1) %q0, align 8
  %r1 = call i64 @llvm.fshr.i64(i64 %x, i64 %y, i64 %n)
  %q1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store i64 %r1, ptr addrspace(1) %q1, align 8
  %r2 = call i64 @llvm.fshl.i64(i64 %x, i64 %x, i64 %n)
  %q2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store i64 %r2, ptr addrspace(1) %q2, align 8
  %r3 = call i64 @llvm.fshr.i64(i64 %x, i64 %x, i64 %n)
  %q3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 24
  store i64 %r3, ptr addrspace(1) %q3, align 8
  ret void
}

define void @funnel_v4i8(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %px = getelementptr inbounds i8, ptr addrspace(2) %in, i64 0
  %x = load <4 x i8>, ptr addrspace(2) %px, align 4
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 4
  %y = load <4 x i8>, ptr addrspace(2) %py, align 4
  %pn = getelementptr inbounds i8, ptr addrspace(2) %in, i64 8
  %n = load <4 x i8>, ptr addrspace(2) %pn, align 4
  %r0 = call <4 x i8> @llvm.fshl.v4i8(<4 x i8> %x, <4 x i8> %y, <4 x i8> %n)
  %q0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store <4 x i8> %r0, ptr addrspace(1) %q0, align 4
  %r1 = call <4 x i8> @llvm.fshr.v4i8(<4 x i8> %x, <4 x i8> %y, <4 x i8> %n)
  %q1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store <4 x i8> %r1, ptr addrspace(1) %q1, align 4
  %r2 = call <4 x i8> @llvm.fshl.v4i8(<4 x i8> %x, <4 x i8> %x, <4 x i8> %n)
  %q2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store <4 x i8> %r2, ptr addrspace(1) %q2, align 4
  %r3 = call <4 x i8> @llvm.fshr.v4i8(<4 x i8> %x, <4 x i8> %x, <4 x i8> %n)
  %q3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 12
  store <4 x i8> %r3, ptr addrspace(1) %q3, align 4
  ret void
}

define void @funnel_v4i16(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %px = getelementptr inbounds i8, ptr addrspace(2) %in, i64 0
  %x = load <4 x i16>, ptr addrspace(2) %px, align 8
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 8
  %y = load <4 x i16>, ptr addrspace(2) %py, align 8
  %pn = getelementptr inbounds i8, ptr addrspace(2) %in, i64 16
  %n = load <4 x i16>, ptr addrspace(2) %pn, align 8
  %r0 = call <4 x i16> @llvm.fshl.v4i16(<4 x i16> %x, <4 x i16> %y, <4 x i16> %n)
  %q0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store <4 x i16> %r0, ptr addrspace(1) %q0, align 8
  %r1 = call <4 x i16> @llvm.fshr.v4i16(<4 x i16> %x, <4 x i16> %y, <4 x i16> %n)
  %q1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store <4 x i16> %r1, ptr addrspace(1) %q1, align 8
  %r2 = call <4 x i16> @llvm.fshl.v4i16(<4 x i16> %x, <4 x i16> %x, <4 x i16> %n)
  %q2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store <4 x i16> %r2, ptr addrspace(1) %q2, align 8
  %r3 = call <4 x i16> @llvm.fshr.v4i16(<4 x i16> %x, <4 x i16> %x, <4 x i16> %n)
  %q3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 24
  store <4 x i16> %r3, ptr addrspace(1) %q3, align 8
  ret void
}

define void @funnel_v2i32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %px = getelementptr inbounds i8, ptr addrspace(2) %in, i64 0
  %x = load <2 x i32>, ptr addrspace(2) %px, align 8
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 8
  %y = load <2 x i32>, ptr addrspace(2) %py, align 8
  %pn = getelementptr inbounds i8, ptr addrspace(2) %in, i64 16
  %n = load <2 x i32>, ptr addrspace(2) %pn, align 8
  %r0 = call <2 x i32> @llvm.fshl.v2i32(<2 x i32> %x, <2 x i32> %y, <2 x i32> %n)
  %q0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store <2 x i32> %r0, ptr addrspace(1) %q0, align 8
  %r1 = call <2 x i32> @llvm.fshr.v2i32(<2 x i32> %x, <2 x i32> %y, <2 x i32> %n)
  %q1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store <2 x i32> %r1, ptr addrspace(1) %q1, align 8
  %r2 = call <2 x i32> @llvm.fshl.v2i32(<2 x i32> %x, <2 x i32> %x, <2 x i32> %n)
  %q2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store <2 x i32> %r2, ptr addrspace(1) %q2, align 8
  %r3 = call <2 x i32> @llvm.fshr.v2i32(<2 x i32> %x, <2 x i32> %x, <2 x i32> %n)
  %q3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 24
  store <2 x i32> %r3, ptr addrspace(1) %q3, align 8
  ret void
}

define void @funnel_v3i32(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %px = getelementptr inbounds i8, ptr addrspace(2) %in, i64 0
  %x = load <3 x i32>, ptr addrspace(2) %px, align 16
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 16
  %y = load <3 x i32>, ptr addrspace(2) %py, align 16
  %pn = getelementptr inbounds i8, ptr addrspace(2) %in, i64 32
  %n = load <3 x i32>, ptr addrspace(2) %pn, align 16
  %r0 = call <3 x i32> @llvm.fshl.v3i32(<3 x i32> %x, <3 x i32> %y, <3 x i32> %n)
  %q0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store <3 x i32> %r0, ptr addrspace(1) %q0, align 16
  %r1 = call <3 x i32> @llvm.fshr.v3i32(<3 x i32> %x, <3 x i32> %y, <3 x i32> %n)
  %q1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store <3 x i32> %r1, ptr addrspace(1) %q1, align 16
  %r2 = call <3 x i32> @llvm.fshl.v3i32(<3 x i32> %x, <3 x i32> %x, <3 x i32> %n)
  %q2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 32
  store <3 x i32> %r2, ptr addrspace(1) %q2, align 16
  %r3 = call <3 x i32> @llvm.fshr.v3i32(<3 x i32> %x, <3 x i32> %x, <3 x i32> %n)
  %q3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 48
  store <3 x i32> %r3, ptr addrspace(1) %q3, align 16
  ret void
}

define void @funnel_v2i64(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %px = getelementptr inbounds i8, ptr addrspace(2) %in, i64 0
  %x = load <2 x i64>, ptr addrspace(2) %px, align 16
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 16
  %y = load <2 x i64>, ptr addrspace(2) %py, align 16
  %pn = getelementptr inbounds i8, ptr addrspace(2) %in, i64 32
  %n = load <2 x i64>, ptr addrspace(2) %pn, align 16
  %r0 = call <2 x i64> @llvm.fshl.v2i64(<2 x i64> %x, <2 x i64> %y, <2 x i64> %n)
  %q0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store <2 x i64> %r0, ptr addrspace(1) %q0, align 16
  %r1 = call <2 x i64> @llvm.fshr.v2i64(<2 x i64> %x, <2 x i64> %y, <2 x i64> %n)
  %q1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store <2 x i64> %r1, ptr addrspace(1) %q1, align 16
  %r2 = call <2 x i64> @llvm.fshl.v2i64(<2 x i64> %x, <2 x i64> %x, <2 x i64> %n)
  %q2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 32
  store <2 x i64> %r2, ptr addrspace(1) %q2, align 16
  %r3 = call <2 x i64> @llvm.fshr.v2i64(<2 x i64> %x, <2 x i64> %x, <2 x i64> %n)
  %q3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 48
  store <2 x i64> %r3, ptr addrspace(1) %q3, align 16
  ret void
}

define void @funnel_constant(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load i32, ptr addrspace(2) %in, align 4
  %py = getelementptr inbounds i8, ptr addrspace(2) %in, i64 4
  %y = load i32, ptr addrspace(2) %py, align 4
  %r0 = call i32 @llvm.fshl.i32(i32 %x, i32 %y, i32 0)
  %q0 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 0
  store i32 %r0, ptr addrspace(1) %q0, align 4
  %r1 = call i32 @llvm.fshr.i32(i32 %x, i32 %y, i32 0)
  %q1 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 4
  store i32 %r1, ptr addrspace(1) %q1, align 4
  %r2 = call i32 @llvm.fshl.i32(i32 %x, i32 %y, i32 7)
  %q2 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 8
  store i32 %r2, ptr addrspace(1) %q2, align 4
  %r3 = call i32 @llvm.fshr.i32(i32 %x, i32 %y, i32 7)
  %q3 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 12
  store i32 %r3, ptr addrspace(1) %q3, align 4
  %r4 = call i32 @llvm.fshl.i32(i32 %x, i32 %y, i32 32)
  %q4 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 16
  store i32 %r4, ptr addrspace(1) %q4, align 4
  %r5 = call i32 @llvm.fshr.i32(i32 %x, i32 %y, i32 32)
  %q5 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 20
  store i32 %r5, ptr addrspace(1) %q5, align 4
  %r6 = call i32 @llvm.fshl.i32(i32 %x, i32 %y, i32 39)
  %q6 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 24
  store i32 %r6, ptr addrspace(1) %q6, align 4
  %r7 = call i32 @llvm.fshr.i32(i32 %x, i32 %y, i32 39)
  %q7 = getelementptr inbounds i8, ptr addrspace(1) %out, i64 28
  store i32 %r7, ptr addrspace(1) %q7, align 4
  ret void
}

declare i8 @llvm.fshl.i8(i8, i8, i8)
declare i8 @llvm.fshr.i8(i8, i8, i8)
declare i16 @llvm.fshl.i16(i16, i16, i16)
declare i16 @llvm.fshr.i16(i16, i16, i16)
declare i32 @llvm.fshl.i32(i32, i32, i32)
declare i32 @llvm.fshr.i32(i32, i32, i32)
declare i64 @llvm.fshl.i64(i64, i64, i64)
declare i64 @llvm.fshr.i64(i64, i64, i64)
declare <4 x i8> @llvm.fshl.v4i8(<4 x i8>, <4 x i8>, <4 x i8>)
declare <4 x i8> @llvm.fshr.v4i8(<4 x i8>, <4 x i8>, <4 x i8>)
declare <4 x i16> @llvm.fshl.v4i16(<4 x i16>, <4 x i16>, <4 x i16>)
declare <4 x i16> @llvm.fshr.v4i16(<4 x i16>, <4 x i16>, <4 x i16>)
declare <2 x i32> @llvm.fshl.v2i32(<2 x i32>, <2 x i32>, <2 x i32>)
declare <2 x i32> @llvm.fshr.v2i32(<2 x i32>, <2 x i32>, <2 x i32>)
declare <3 x i32> @llvm.fshl.v3i32(<3 x i32>, <3 x i32>, <3 x i32>)
declare <3 x i32> @llvm.fshr.v3i32(<3 x i32>, <3 x i32>, <3 x i32>)
declare <2 x i64> @llvm.fshl.v2i64(<2 x i64>, <2 x i64>, <2 x i64>)
declare <2 x i64> @llvm.fshr.v2i64(<2 x i64>, <2 x i64>, <2 x i64>)

!30 = !{ptr @funnel_i8, !11, !12}
!31 = !{ptr @funnel_i16, !11, !12}
!32 = !{ptr @funnel_i32, !11, !12}
!33 = !{ptr @funnel_i64, !11, !12}
!34 = !{ptr @funnel_v4i8, !11, !12}
!35 = !{ptr @funnel_v4i16, !11, !12}
!36 = !{ptr @funnel_v2i32, !11, !12}
!37 = !{ptr @funnel_v3i32, !11, !12}
!38 = !{ptr @funnel_v2i64, !11, !12}
!39 = !{ptr @funnel_constant, !11, !12}
