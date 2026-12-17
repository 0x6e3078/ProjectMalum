#include <metal_stdlib>
using namespace metal;
// The Metal plug-in's blit copies on the GPU: -copyFromBuffer:...toBuffer:, and the texture copies
// (texture to texture, buffer to texture, texture to buffer). The plug-in's textures are raster
// memory (rows of bytes 'pitch' apart), so every copy is rows of bytes from one piece of GPU
// memory to another, whatever the pixel format - a copy of the bits, as a blit is.
//
// Buffer 0 (destination) and buffer 1 (source) are bound at the 4-byte words holding their first
// byte. p[0]: x = the destination's first byte from its bound word (0..3), y = the same for the
// source, z = bytes per row, w = rows; p[1]: x = destination bytes from one row to the next,
// y = the same for the source, z = threads per row (words a row can touch). Thread (i, r) writes
// the i-th word of destination row r: a whole word with a store, a partly covered one in its
// covered bytes only (atomic and/or: the bytes around keep what they hold - rows closer than 4
// bytes apart share words). Same bytes as Apple's blits: tests/graphics/mfcs/copy_check.m.
// AIR: tests/graphics/mfcs/mip_air_gen.m -> mfcs_copy_bytes_air.h.
kernel void pectin_copy_bytes(device atomic_uint *dst [[buffer(0)]],
                              device const uint *src [[buffer(1)]],
                              constant uint4 *p [[buffer(2)]],
                              uint2 gid [[thread_position_in_grid]]) {
    const uint4 a = p[0], b = p[1];
    if (gid.y >= a.w || gid.x >= b.z) return;
    const uint rs = a.x + gid.y * b.x, re = rs + a.z;       // destination row: bytes [rs, re)
    const uint w = (rs >> 2) + gid.x, wb = w * 4u;
    if (wb >= re) return;
    const uint ss = a.y + gid.y * b.y;                       // source row's first byte
    if (wb >= rs && wb + 4u <= re) {
        const uint s = ss + (wb - rs), sh = (s & 3u) * 8u, k = s >> 2;
        const uint v = sh ? (src[k] >> sh) | (src[k + 1u] << (32u - sh)) : src[k];
        atomic_store_explicit(&dst[w], v, memory_order_relaxed);
        return;
    }
    uint v = 0u, mask = 0u;
    for (uint i = 0u; i < 4u; ++i) {
        const uint o = wb + i;
        if (o < rs || o >= re) continue;
        const uint s = ss + (o - rs);
        v |= ((src[s >> 2] >> ((s & 3u) * 8u)) & 0xffu) << (i * 8u);
        mask |= 0xffu << (i * 8u);
    }
    atomic_fetch_and_explicit(&dst[w], ~mask, memory_order_relaxed);
    atomic_fetch_or_explicit(&dst[w], v, memory_order_relaxed);
}
