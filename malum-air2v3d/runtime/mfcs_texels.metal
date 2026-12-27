/* Ported from Pectin (github.com/Cosmo/pectin, 6932d9a9) by Cosmo; MIT license. */
#include <metal_stdlib>
using namespace metal;
#include "pvrtc.h"
// Compressed blocks to texels, for the uncompressed copy that shaders read (PectinV3DTexture._rvTexels). A thread makes
// one texel of a 2D image.
// AIR: tests/graphics/mfcs/mip_air_gen.m -> mfcs_texels_air.h, mfcs_pvrtc_air.h.

// ETC and ASTC, decoded by the texture unit. 'encoded': the blocks are read as sRGB, the texels take the encoded values.
kernel void pectin_texels(texture2d<float> blocks [[texture(0)]],
                          texture2d<float, access::write> texels [[texture(1)]],
                          constant uint &encoded [[buffer(0)]],
                          uint2 at [[thread_position_in_grid]]) {
    float4 c = blocks.read(at);
    if (encoded) c.rgb = select(1.055f * pow(c.rgb, 1.0f / 2.4f) - 0.055f, c.rgb * 12.92f, c.rgb <= 0.0031308f);
    texels.write(c, at);
}

// PVRTC. m: columns and rows of blocks, words from one row to the next, 1 for blocks of 8 x 4 texels. 'opaque': no alpha
kernel void pectin_decode_pvrtc(device const uint *blocks [[buffer(0)]],
                                texture2d<float, access::write> texels [[texture(0)]],
                                constant uint4 &m [[buffer(1)]],
                                constant uint &opaque [[buffer(2)]],
                                uint2 at [[thread_position_in_grid]]) {
    const PvrtcImage image = { m.x, m.y, m.z, m.w };
    const float4 c = unpack_unorm4x8_to_float(pvrtc_texel(blocks, image, at.x, at.y));
    texels.write(opaque ? float4(c.rgb, 1.0f) : c, at);
}
