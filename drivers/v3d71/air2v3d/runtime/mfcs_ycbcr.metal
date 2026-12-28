#include <metal_stdlib>
using namespace metal;
// Render targets with two Y'CbCr planes (pixel formats 500, 502, 503 and 505 to 507 over an IOSurface). V3D
// cannot draw into them, so the Metal plug-in draws RGB into a picture of half floats and these two kernels
// move it to and from the planes, as Apple's GPUs do when they store and load such a target: RGB limited to
// 0..1, the matrix and range of the surface, a chroma sample the plain mean of the pixels it covers, 10-bit
// samples in the high bits of 16. Measured on an M1; tests/graphics/mfcs/ycbcr_check.m compares both with the
// GPU it runs on.
//
// A pixel of the picture that was not drawn has the alpha the plug-in cleared it to, the least half float (a
// filter's alpha can be a little below 0): its luma, and chroma of which nothing was drawn, keep their bits.
constant float NOT_DRAWN = -65504.0f;
struct Planes {
    uint4 size;           // width, height, 32-bit words from one row of the picture to the next, chroma columns
                          // a sample covers (1 or 2)
    uint4 rows;           // words from one row of luma to the next, of chroma, chroma rows a sample covers, 1: 10 bits | 2: load all
    float4 luma, cb, cr;  // sample = dot(xyz, RGB) + w
    float4 red, green, blue; // colour = dot(xyz, (Y', Cb, Cr) samples) + w
};
static float4 half_pixel(uint2 v) {
    return float4(float2(as_type<half2>(v.x)), float2(as_type<half2>(v.y)));
}
// two samples of 16 bits, or four of 8, of which 'drawn' ones replace those in 'old'
static uint put10(uint old, float2 v, bool2 drawn) {
    const uint2 s = uint2(floor(clamp(v, 0.0f, 1023.0f) + 0.5f)) << 6u;
    return (drawn.x ? s.x : (old & 0xffffu)) | (drawn.y ? s.y << 16u : (old & 0xffff0000u));
}
static uint put8(uint old, float4 v, bool4 drawn) {
    const uint4 at = uint4(0u, 8u, 16u, 24u);
    const uint4 s = select((uint4(old) >> at) & 0xffu, uint4(floor(clamp(v, 0.0f, 255.0f) + 0.5f)), drawn) << at;
    return s.x | s.y | s.z | s.w;
}
static float2 get10(uint v) {
    return float2(uint2(v >> 6u, v >> 22u) & 1023u);
}
static float4 get8(uint v) {
    return float4((uint4(v) >> uint4(0u, 8u, 16u, 24u)) & 0xffu);
}

// One thread per four pixels across and one row of chroma: the words it writes are its own.
kernel void malum_store_ycbcr(device const uint2 *picture [[buffer(0)]], device uint *luma [[buffer(1)]],
                              device uint *chroma [[buffer(2)]], constant Planes &p [[buffer(3)]],
                              uint2 gid [[thread_position_in_grid]]) {
    const bool wide = p.size.w == 2u, ten = (p.rows.w & 1u) != 0u;
    const uint x0 = gid.x * 4u;
    if (x0 >= p.size.x) return;
    float4 cb = 0.0f, cr = 0.0f, count = 0.0f, rows = 0.0f;
    for (uint j = 0u; j < 2u; ++j) {
        const uint y = gid.y * p.rows.z + j;
        if (j >= p.rows.z || y >= p.size.y) break;
        const uint at = y * (p.size.z >> 1u) + x0;
        float4 l = 0.0f;
        bool4 drawn = false;
        rows += 1.0f;
        for (uint i = 0u; i < 4u; ++i) {
            if (x0 + i >= p.size.x) break;
            const float4 c = half_pixel(picture[at + i]);
            if (c.w == NOT_DRAWN) continue;
            const float4 q = float4(clamp(c.xyz, 0.0f, 1.0f), 1.0f);
            const float4 here = float4(uint4(i) == uint4(0u, 1u, 2u, 3u));
            l += here * dot(p.luma, q);
            cb += here * dot(p.cb, q);
            cr += here * dot(p.cr, q);
            count += here;
            drawn = drawn || (here > 0.0f);
        }
        if (!any(drawn)) continue;
        if (ten) {
            const uint w = y * p.rows.x + gid.x * 2u;
            if (any(drawn.xy)) luma[w] = put10(all(drawn.xy) ? 0u : luma[w], l.xy, drawn.xy);
            if (any(drawn.zw)) luma[w + 1u] = put10(all(drawn.zw) ? 0u : luma[w + 1u], l.zw, drawn.zw);
        } else {
            const uint w = y * p.rows.x + gid.x;
            luma[w] = put8(all(drawn) ? 0u : luma[w], l, drawn);
        }
    }
    float4 full = rows; // pixels a sample covers
    if (wide) {
        cb.xy = cb.xz + cb.yw;
        cr.xy = cr.xz + cr.yw;
        count.xy = count.xz + count.yw;
        full *= 2.0f;
        cb.zw = 0.0f, cr.zw = 0.0f, count.zw = 0.0f;
    }
    if (!any(count > 0.0f)) return;
    // the words of these samples: 8 bits hold two of them in one, 10 bits one
    const uint row = gid.y * p.rows.y, per = (wide ? 1u : 2u) * (ten ? 2u : 1u), w = row + gid.x * per;
    uint4 word = 0u;
    for (uint k = 0u; k < 4u; ++k)
        if (k < per) word = select(word, uint4(chroma[w + k]), uint4(k) == uint4(0u, 1u, 2u, 3u));
    float4 ocb, ocr;
    if (ten) {
        const float2 a = get10(word.x), b = get10(word.y), c = get10(word.z), d = get10(word.w);
        ocb = float4(a.x, b.x, c.x, d.x);
        ocr = float4(a.y, b.y, c.y, d.y);
    } else {
        const float4 a = get8(word.x), b = get8(word.y);
        ocb = float4(a.xz, b.xz);
        ocr = float4(a.yw, b.yw);
    }
    cb = (cb + (full - count) * ocb) / full;
    cr = (cr + (full - count) * ocr) / full;
    const bool4 d = count > 0.0f;
    if (ten) {
        if (d.x) chroma[w] = put10(0u, float2(cb.x, cr.x), bool2(true));
        if (d.y) chroma[w + 1u] = put10(0u, float2(cb.y, cr.y), bool2(true));
        if (d.z) chroma[w + 2u] = put10(0u, float2(cb.z, cr.z), bool2(true));
        if (d.w) chroma[w + 3u] = put10(0u, float2(cb.w, cr.w), bool2(true));
    } else {
        if (any(d.xy)) chroma[w] = put8(word.x, float4(cb.x, cr.x, cb.y, cr.y), d.xxyy);
        if (any(d.zw)) chroma[w + 1u] = put8(word.y, float4(cb.z, cr.z, cb.w, cr.w), d.zzww);
    }
}

// The pixels nothing was drawn into yet, for a draw that blends with them; or all, of a surface a draw reads.
// One thread per pixel.
kernel void malum_load_ycbcr(device uint2 *picture [[buffer(0)]], device const uint *luma [[buffer(1)]],
                             device const uint *chroma [[buffer(2)]], constant Planes &p [[buffer(3)]],
                             uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= p.size.x || gid.y >= p.size.y) return;
    const uint at = gid.y * (p.size.z >> 1u) + gid.x;
    if ((p.rows.w & 2u) == 0u && half_pixel(picture[at]).w != NOT_DRAWN) return;
    const uint cx = gid.x / p.size.w, cy = gid.y / p.rows.z;
    float4 s;
    if ((p.rows.w & 1u) != 0u) {
        const float2 l = get10(luma[gid.y * p.rows.x + (gid.x >> 1u)]);
        s = float4(gid.x & 1u ? l.y : l.x, get10(chroma[cy * p.rows.y + cx]), 1.0f);
    } else {
        const uint l = luma[gid.y * p.rows.x + (gid.x >> 2u)] >> ((gid.x & 3u) * 8u);
        const float4 c = get8(chroma[cy * p.rows.y + (cx >> 1u)]);
        s = float4(float(l & 0xffu), cx & 1u ? c.zw : c.xy, 1.0f);
    }
    const float3 rgb = clamp(float3(dot(p.red, s), dot(p.green, s), dot(p.blue, s)), 0.0f, 1.0f);
    picture[at] = uint2(as_type<uint>(half2(rgb.xy)), as_type<uint>(half2(half(rgb.z), 1.0h)));
}
