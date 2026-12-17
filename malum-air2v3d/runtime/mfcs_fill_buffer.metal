#include <metal_stdlib>
using namespace metal;
// -[MTLBlitCommandEncoder fillBuffer:range:value:] on the GPU. Buffer 0 is bound at the 4-byte
// word that holds the range's first byte; p.x = that byte's offset in the word (0..3), p.y = the
// range's length in bytes, p.z = the value in all four bytes of a word. Thread i writes word i:
// whole words with a store, the partly covered first and last words only in their covered bytes
// (atomic and/or: the bytes outside the range keep what they hold). Same bytes as Apple's
// fillBuffer: for 378 ranges (tests/graphics/mfcs/fill_check.m). AIR: tests/graphics/mfcs/mip_air_gen.m -> mfcs_fill_buffer_air.h.
kernel void pectin_fill_buffer(device atomic_uint *dst [[buffer(0)]],
                               constant uint4 &p [[buffer(1)]],
                               uint i [[thread_position_in_grid]]) {
    const uint first = p.x, end = p.x + p.y;   // byte range [first, end) from the bound word
    const uint w0 = i * 4u;
    if (w0 >= end) return;
    const uint lo = max(first, w0) - w0, hi = min(end, w0 + 4u) - w0;   // covered bytes [lo, hi)
    if (lo == 0u && hi == 4u) {
        atomic_store_explicit(&dst[i], p.z, memory_order_relaxed);
        return;
    }
    const uint mask = (hi == 4u ? 0xffffffffu : ((1u << (hi * 8u)) - 1u)) & ~((1u << (lo * 8u)) - 1u);
    atomic_fetch_and_explicit(&dst[i], ~mask, memory_order_relaxed);
    atomic_fetch_or_explicit(&dst[i], p.z & mask, memory_order_relaxed);
}
