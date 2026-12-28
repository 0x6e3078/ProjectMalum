/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
#include <metal_stdlib>
using namespace metal;
#include "bc67.h"
// BC6H and BC7 blocks to texels, for the uncompressed copy that shaders read (PectinV3DTexture._rvDecoded).
//
// Buffer 0: the texels' words (RGBA8 for BC7, RGBA16F for BC6H). Buffer 1: the blocks. p[0]: x and y = the first
// texel's and the first block's word, z and w = words from one row to the next of each. p[1]: x and y = texels per
// row and rows, z = 0 for BC7, 1 and 2 for BC6H unsigned and signed. A thread decodes one block.
// AIR: tests/graphics/mfcs/mip_air_gen.m -> mfcs_decode_bc_air.h.
kernel void pectin_decode_bc(device uint *dst [[buffer(0)]],
                             device const uint *src [[buffer(1)]],
                             constant uint4 *p [[buffer(2)]],
                             uint2 gid [[thread_position_in_grid]]) {
    const uint4 a = p[0], b = p[1];
    if (gid.x * 4u >= b.x || gid.y * 4u >= b.y) return;
    const uint at = a.y + gid.y * a.w + gid.x * 4u;
    uint block[4];
    for (uint i = 0u; i < 4u; ++i) block[i] = src[at + i];
    BcBlock o;
    if (b.z) bc6_open(block, b.z - 1u, &o);
    else bc7_open(block, &o);
    for (uint t = 0u; t < 16u; ++t) {
        const uint x = gid.x * 4u + (t & 3u), y = gid.y * 4u + (t >> 2);
        if (x >= b.x || y >= b.y) continue;
        uint v[2];
        bc_texel(block, &o, t, b.z, v);
        const uint to = a.x + y * a.z + (b.z ? x * 2u : x);
        dst[to] = v[0];
        if (b.z) dst[to + 1u] = v[1];
    }
}
