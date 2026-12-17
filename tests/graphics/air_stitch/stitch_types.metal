#include <metal_stdlib>
using namespace metal;
struct Inner { float2 a; int b; };
struct Outer { float4 v; Inner in; uint arr[3]; };
[[stitchable]] float f_scalars(float a, half b, int c, uint d, short e, ushort f, char g, uchar h, bool i, long j, ulong k) { return a + b + c + d + e + f + g + h + i + j + k; }
[[stitchable]] float4 f_vectors(float2 a, float3 b, half2 c, half3 d, half4 e, int2 f, int3 g, int4 h, uint4 i, bool2 j, short4 k) { return float4(a.x + b.x + c.x + d.x + e.x + f.x + g.x + h.x + i.x + j.x + k.x); }
[[stitchable]] float4x4 f_mats(float2x2 a, float3x3 b, float4x4 c, half4x4 d, float2x4 e) { return c + float4x4(d) + float4x4(a[0].x) + float4x4(b[0].x) + float4x4(e[0].x); }
[[stitchable]] float f_struct(Outer o, Inner i) { return o.v.x + o.in.a.x + o.arr[2] + i.b; }
[[stitchable]] float f_ptrs(device float *p, constant float4 *q, thread float *r, device const Inner *s) { return p[0] + q[0].x + r[0] + s->a.x; }
[[stitchable]] float4 f_tex(texture2d<float> t, sampler s, texture2d<half, access::read> h, texture2d<float, access::write> w, depth2d<float> dp, texture3d<float> t3, texturecube<float> tc, texture2d_array<float> ta, texture2d<uint> tu) { return t.sample(s, float2(0)) + float4(h.read(uint2(0))) + dp.sample(s, float2(0)) + t3.sample(s, float3(0)) + tc.sample(s, float3(0)) + ta.sample(s, float2(0), 0) + float4(tu.read(uint2(0))); }
[[stitchable]] void f_void(device float *p, float v) { p[0] = v; }
[[stitchable]] float2 f_ret2(float2 a) { return a; }
[[stitchable]] Inner f_retstruct(float x) { Inner i; i.a = float2(x); i.b = 1; return i; }
[[stitchable]] int f_refs(thread int &r, thread const float4 &c) { return r + int(c.x); }
[[stitchable]] float f_arrays(array<float, 4> a, float2 b) { return a[0] + b.x; }
