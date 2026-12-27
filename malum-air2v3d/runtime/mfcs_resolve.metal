/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
#include <metal_stdlib>
using namespace metal;
// Multisample resolve of the formats V3D's tile buffer cannot average (32-bit float, 16-bit normalized
// and signed normalized). Built into mfcs_resolve_air.h by tests/graphics/mfcs/mip_air_gen.m.
kernel void pectin_resolve(texture2d_ms<float, access::read> src [[texture(0)]],
                           texture2d<float, access::write> dst [[texture(1)]],
                           uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= src.get_width() || gid.y >= src.get_height()) return;
    dst.write((src.read(gid, 0) + src.read(gid, 1) + src.read(gid, 2) + src.read(gid, 3)) * 0.25f, gid);
}
