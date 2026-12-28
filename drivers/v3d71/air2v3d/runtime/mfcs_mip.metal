#include <metal_stdlib>
using namespace metal;
// -[MTLBlitCommandEncoder generateMipmapsForTexture:]: level l from level l - 1, each texel the
// bilinear sample of the level above at its normalised centre (what Apple's GPUs compute:
// a 2x2 box for even sizes; tests/graphics/mfcs/mip_capture.m, bit-exact on Apple GPUs for every format
// it covers). sRGB formats filter in linear space (sample decodes, write encodes), as Apple does.
// Compiled to AIR by tests/graphics/mfcs/mip_air_gen.m into mfcs_mip_air.h.
kernel void pectin_generate_mip(texture2d<float, access::sample> src [[texture(0)]],
                                texture2d<float, access::write> dst [[texture(1)]],
                                sampler s [[sampler(0)]],
                                uint2 gid [[thread_position_in_grid]]) {
    const uint w = dst.get_width(), h = dst.get_height();
    if (gid.x >= w || gid.y >= h) return;
    const float2 uv = (float2(gid) + 0.5f) / float2(w, h);
    dst.write(src.sample(s, uv, level(0.0f)), gid);
}
// 3D textures (2r): level l from level l - 1, each texel the trilinear sample of the level above
// at its normalised centre (a 2x2x2 box for even sizes) - bit-exact with Apple's
// generateMipmapsForTexture: on 3D textures (tests/graphics/mfcs/mip_capture.m, 3d_* cases). Its AIR:
// mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_mip.metal drivers/v3d71/air2v3d/runtime/mfcs_mip3d_air.h pectin_generate_mip3d MFCS_MIP3D.
kernel void pectin_generate_mip3d(texture3d<float, access::sample> src [[texture(0)]],
                                  texture3d<float, access::write> dst [[texture(1)]],
                                  sampler s [[sampler(0)]],
                                  uint3 gid [[thread_position_in_grid]]) {
    const uint w = dst.get_width(), h = dst.get_height(), d = dst.get_depth();
    if (gid.x >= w || gid.y >= h || gid.z >= d) return;
    const float3 uvw = (float3(gid) + 0.5f) / float3(w, h, d);
    dst.write(src.sample(s, uvw, level(0.0f)), gid);
}
