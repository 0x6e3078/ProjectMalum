#include <metal_stdlib>
using namespace metal;
// like a ray walking a tree: every thread follows links until its data says stop
kernel void walk(device uint *o [[buffer(0)]], device const uint *next [[buffer(1)]], device const uint *rounds [[buffer(2)]], uint i [[thread_position_in_grid]])
{ uint n = i & 4095u, v = i, left = rounds[i]; while (left != 0) { v = v * 1664525u + next[n] + 1013904223u; n = (next[n] ^ (v >> 20)) & 4095u; left--; } o[i] = v; }
