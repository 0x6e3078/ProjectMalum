#include <metal_stdlib>
using namespace metal;
kernel void put(device uint *b [[buffer(0)]], constant uint &step [[buffer(1)]], uint i [[thread_position_in_grid]]) { b[i * step] = i * 2654435761u + 7u; }
