#include <metal_stdlib>
using namespace metal;
static uint mix(uint2 p, uint c) { uint v = p.x * 73856093u ^ p.y * 19349663u ^ c * 83492791u; v ^= v >> 13; return v * 1664525u; }
kernel void wu(texture2d<uint, access::write> t [[texture(0)]], constant uint &m [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { t.write(uint4(mix(p, 1), mix(p, 2), mix(p, 3), mix(p, 4)) & m, p); }
kernel void ws(texture2d<int, access::write> t [[texture(0)]], constant uint &m [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { t.write(int4(uint4(mix(p, 1), mix(p, 2), mix(p, 3), mix(p, 4)) & m) - int(m / 2), p); }
kernel void ru(texture2d<uint> t [[texture(0)]], device uint4 *o [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
  constexpr sampler a(filter::nearest, address::repeat), b(filter::nearest, address::clamp_to_zero), c(coord::pixel, address::clamp_to_edge);
  uint i = (p.y * 64 + p.x) * 4; float2 q = (float2(p) - 11.7f) / float2(19.3f, 17.9f);
  o[i] = t.read(p % uint2(37, 23)); o[i + 1] = t.sample(a, q); o[i + 2] = t.sample(b, q); o[i + 3] = t.sample(c, float2(p) - 5.5f); }
kernel void rs(texture2d<int> t [[texture(0)]], device int4 *o [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
  constexpr sampler a(filter::nearest, address::repeat), b(filter::nearest, address::clamp_to_zero), c(coord::pixel, address::clamp_to_edge);
  uint i = (p.y * 64 + p.x) * 4; float2 q = (float2(p) - 11.7f) / float2(19.3f, 17.9f);
  o[i] = t.read(p % uint2(37, 23)); o[i + 1] = t.sample(a, q); o[i + 2] = t.sample(b, q); o[i + 3] = t.sample(c, float2(p) - 5.5f); }
