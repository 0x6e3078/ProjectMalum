#include <metal_stdlib>
using namespace metal;
struct In2 { float x; };
struct Mid { In2 a; float4 v; };
struct WithArr { In2 items[2]; half h; };
struct WithPtr { device float *p; constant Mid *m; };
struct Deep { Mid m; WithArr w; };
[[stitchable]] float g_nested(Deep d, Mid m) { return d.m.a.x + d.w.items[1].x + m.v.x; }
[[stitchable]] float g_ptrstruct(WithPtr w, device Mid *dm, constant Deep &cd) { return w.p[0] + w.m->a.x + dm->v.y + cd.m.v.z; }
[[stitchable]] float4 g_tex2(texture1d<float> a, texture1d_array<float> b, texture2d_ms<float> c, texturecube_array<float> d, texture_buffer<float> e, depth2d_array<float> f, depthcube<float> g, depth2d_ms<float> h, texture2d<float, access::read_write> i, texture2d<int> j, texture2d<short> k, texture2d<ushort> l, texture3d<half, access::write> m) { return a.read(0u) + b.read(0u, 0u) + c.read(uint2(0), 0) + e.read(0u) + float4(j.read(uint2(0))) + float4(k.read(uint2(0))) + float4(l.read(uint2(0))) + i.read(uint2(0)) + f.read(uint2(0), 0) + h.read(uint2(0), 0); }
[[stitchable]] float4 g_vecs(short2 a, short3 b, ushort3 c, ushort4 d, char2 e, char4 f, uchar2 g, uchar3 h, uchar4 i, bool3 j, bool4 k, long2 l, ulong4 m, uint2 n, uint3 o, int3 p, float3 q) { return float4(a.x + b.x + c.x + d.x + e.x + f.x + g.x + h.x + i.x + j.x + k.x + l.x + m.x + n.x + o.x + p.x + q.x); }
[[stitchable]] half4x4 g_mats2(float3x2 a, float4x2 b, float4x3 c, float2x3 d, float3x4 e, half2x2 f, half3x3 g, half2x3 h, half4x2 i) { return half4x4(half(a[0].x + b[0].x + c[0].x + d[0].x + e[0].x) + f[0].x + g[0].x + h[0].x + i[0].x); }
[[stitchable]] float g_bf(bfloat a, bfloat2 b, bfloat4 c) { return float(a) + float(b.x) + float(c.w); }
[[stitchable]] float g_refstruct(thread const Mid &m, device WithArr &w) { return m.v.x + w.items[0].x; }
[[stitchable]] Mid g_retmid(float x) { Mid m; m.a.x = x; m.v = float4(x); return m; }
[[stitchable]] float3 g_packed(packed_float3 a, packed_half4 b) { return float3(a) + float3(float4(b).xyz); }
[[stitchable]] float g_atomic(device atomic_uint *a, threadgroup float *t) { return float(atomic_load_explicit(a, memory_order_relaxed)) + t[0]; }
