; mix() in every form the Metal compiler emits: vectors with a factor for each component, with one factor and with a
; constant one, and scalars. V3D has no such instruction, so the V3D compiler has to take it apart.
;
; SPDX-License-Identifier: MIT
;
;     template <typename T> void mix4(device float4 *out [[buffer(0)]], constant float4 *in [[buffer(1)]],
;                                     uint3 g [[thread_position_in_grid]]) {
;         vec<T, 4> a = vec<T, 4>(in[g.x * 3]), b = vec<T, 4>(in[g.x * 3 + 1]), t = vec<T, 4>(in[g.x * 3 + 2]);
;         out[g.x * 4] = float4(mix(a, b, t)); out[g.x * 4 + 1] = float4(mix(a, b, t.x));
;         out[g.x * 4 + 2] = float4(mix(a, b, T(0.3125))); out[g.x * 4 + 3] = float4(mix(a.x, b.x, t.y), mix(a.y, b.y, T(0.3125)), 0, 0); }
;     kernel void mix_float = mix4<float>, mix_half = mix4<half>
source_filename = "mix"
target triple = "air64-apple-darwin16.5.0"

declare float @air.mix.f32(float, float, float)
declare <4 x float> @air.mix.v4f32(<4 x float>, <4 x float>, <4 x float>)
declare half @air.mix.f16(half, half, half)
declare <4 x half> @air.mix.v4f16(<4 x half>, <4 x half>, <4 x half>)

define void @mix_float(ptr addrspace(1) %out, ptr addrspace(2) %in, <3 x i32> %g) {
  %x = extractelement <3 x i32> %g, i32 0
  %x3 = mul i32 %x, 3
  %x4 = shl i32 %x, 2
  %ia = add i32 %x3, 0
  %ja = zext i32 %ia to i64
  %pa = getelementptr <4 x float>, ptr addrspace(2) %in, i64 %ja
  %a = load <4 x float>, ptr addrspace(2) %pa, align 16
  %ib = add i32 %x3, 1
  %jb = zext i32 %ib to i64
  %pb = getelementptr <4 x float>, ptr addrspace(2) %in, i64 %jb
  %b = load <4 x float>, ptr addrspace(2) %pb, align 16
  %it = add i32 %x3, 2
  %jt = zext i32 %it to i64
  %pt = getelementptr <4 x float>, ptr addrspace(2) %in, i64 %jt
  %t = load <4 x float>, ptr addrspace(2) %pt, align 16
  %tx = extractelement <4 x float> %t, i32 0
  %ty = extractelement <4 x float> %t, i32 1
  %one = insertelement <4 x float> poison, float %tx, i32 0
  %all = shufflevector <4 x float> %one, <4 x float> poison, <4 x i32> zeroinitializer
  %r0 = call fast <4 x float> @air.mix.v4f32(<4 x float> %a, <4 x float> %b, <4 x float> %t)
  %r1 = call fast <4 x float> @air.mix.v4f32(<4 x float> %a, <4 x float> %b, <4 x float> %all)
  %r2 = call fast <4 x float> @air.mix.v4f32(<4 x float> %a, <4 x float> %b, <4 x float> <float 3.125000e-01, float 3.125000e-01, float 3.125000e-01, float 3.125000e-01>)
  %ax = extractelement <4 x float> %a, i32 0
  %ay = extractelement <4 x float> %a, i32 1
  %bx = extractelement <4 x float> %b, i32 0
  %by = extractelement <4 x float> %b, i32 1
  %m0 = call fast float @air.mix.f32(float %ax, float %bx, float %ty)
  %m1 = call fast float @air.mix.f32(float %ay, float %by, float 3.125000e-01)
  %q = insertelement <4 x float> zeroinitializer, float %m0, i32 0
  %r3 = insertelement <4 x float> %q, float %m1, i32 1
  %o0 = add i32 %x4, 0
  %n0 = zext i32 %o0 to i64
  %s0 = getelementptr <4 x float>, ptr addrspace(1) %out, i64 %n0
  store <4 x float> %r0, ptr addrspace(1) %s0, align 16
  %o1 = add i32 %x4, 1
  %n1 = zext i32 %o1 to i64
  %s1 = getelementptr <4 x float>, ptr addrspace(1) %out, i64 %n1
  store <4 x float> %r1, ptr addrspace(1) %s1, align 16
  %o2 = add i32 %x4, 2
  %n2 = zext i32 %o2 to i64
  %s2 = getelementptr <4 x float>, ptr addrspace(1) %out, i64 %n2
  store <4 x float> %r2, ptr addrspace(1) %s2, align 16
  %o3 = add i32 %x4, 3
  %n3 = zext i32 %o3 to i64
  %s3 = getelementptr <4 x float>, ptr addrspace(1) %out, i64 %n3
  store <4 x float> %r3, ptr addrspace(1) %s3, align 16
  ret void
}

define void @mix_half(ptr addrspace(1) %out, ptr addrspace(2) %in, <3 x i32> %g) {
  %x = extractelement <3 x i32> %g, i32 0
  %x3 = mul i32 %x, 3
  %x4 = shl i32 %x, 2
  %ia = add i32 %x3, 0
  %ja = zext i32 %ia to i64
  %pa = getelementptr <4 x float>, ptr addrspace(2) %in, i64 %ja
  %la = load <4 x float>, ptr addrspace(2) %pa, align 16
  %a = fptrunc <4 x float> %la to <4 x half>
  %ib = add i32 %x3, 1
  %jb = zext i32 %ib to i64
  %pb = getelementptr <4 x float>, ptr addrspace(2) %in, i64 %jb
  %lb = load <4 x float>, ptr addrspace(2) %pb, align 16
  %b = fptrunc <4 x float> %lb to <4 x half>
  %it = add i32 %x3, 2
  %jt = zext i32 %it to i64
  %pt = getelementptr <4 x float>, ptr addrspace(2) %in, i64 %jt
  %lt = load <4 x float>, ptr addrspace(2) %pt, align 16
  %t = fptrunc <4 x float> %lt to <4 x half>
  %tx = extractelement <4 x half> %t, i32 0
  %ty = extractelement <4 x half> %t, i32 1
  %one = insertelement <4 x half> poison, half %tx, i32 0
  %all = shufflevector <4 x half> %one, <4 x half> poison, <4 x i32> zeroinitializer
  %r0 = call fast <4 x half> @air.mix.v4f16(<4 x half> %a, <4 x half> %b, <4 x half> %t)
  %r1 = call fast <4 x half> @air.mix.v4f16(<4 x half> %a, <4 x half> %b, <4 x half> %all)
  %r2 = call fast <4 x half> @air.mix.v4f16(<4 x half> %a, <4 x half> %b, <4 x half> <half 3.125000e-01, half 3.125000e-01, half 3.125000e-01, half 3.125000e-01>)
  %ax = extractelement <4 x half> %a, i32 0
  %ay = extractelement <4 x half> %a, i32 1
  %bx = extractelement <4 x half> %b, i32 0
  %by = extractelement <4 x half> %b, i32 1
  %m0 = call fast half @air.mix.f16(half %ax, half %bx, half %ty)
  %m1 = call fast half @air.mix.f16(half %ay, half %by, half 3.125000e-01)
  %q = insertelement <4 x half> zeroinitializer, half %m0, i32 0
  %r3 = insertelement <4 x half> %q, half %m1, i32 1
  %w0 = fpext <4 x half> %r0 to <4 x float>
  %o0 = add i32 %x4, 0
  %n0 = zext i32 %o0 to i64
  %s0 = getelementptr <4 x float>, ptr addrspace(1) %out, i64 %n0
  store <4 x float> %w0, ptr addrspace(1) %s0, align 16
  %w1 = fpext <4 x half> %r1 to <4 x float>
  %o1 = add i32 %x4, 1
  %n1 = zext i32 %o1 to i64
  %s1 = getelementptr <4 x float>, ptr addrspace(1) %out, i64 %n1
  store <4 x float> %w1, ptr addrspace(1) %s1, align 16
  %w2 = fpext <4 x half> %r2 to <4 x float>
  %o2 = add i32 %x4, 2
  %n2 = zext i32 %o2 to i64
  %s2 = getelementptr <4 x float>, ptr addrspace(1) %out, i64 %n2
  store <4 x float> %w2, ptr addrspace(1) %s2, align 16
  %w3 = fpext <4 x half> %r3 to <4 x float>
  %o3 = add i32 %x4, 3
  %n3 = zext i32 %o3 to i64
  %s3 = getelementptr <4 x float>, ptr addrspace(1) %out, i64 %n3
  store <4 x float> %w3, ptr addrspace(1) %s3, align 16
  ret void
}

!air.kernel = !{!3, !4}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @mix_float, !5, !6}
!4 = !{ptr @mix_half, !5, !6}
!5 = !{}
!6 = !{!7, !8, !9}
!7 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!8 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"in"}
!9 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"g"}
