// SPDX-License-Identifier: MIT
/* Radxa ROCK 5B (RK3588) ARM Mali-G610 MP4 (Valhall Gen 10) 3D format, clear-color,
 * stencil, primitive, and fixed-function blend equation encoders.
 *
 * Verified against Mesa 26.3.2 (MIT):
 *   - src/panfrost/genxml/v10.xml
 *   - src/panfrost/lib/pan_format.c & pan_blend.c
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "mfrp_mali_internal.h"
#include "util/format/u_formats.h"
#include "util/half_float.h"

namespace {

inline uint32_t pack_conv_fmt(uint32_t pixfmt, bool srgb) {
    return ((pixfmt & 0xFFu) << 12) | (srgb ? (1u << 20) : 0u);
}

inline uint8_t f32_to_u8(double v) {
    if (v <= 0.0) return 0u;
    if (v >= 1.0) return 255u;
    return static_cast<uint8_t>(v * 255.0 + 0.5);
}

inline double linear_to_srgb(double c) {
    if (c <= 0.0) return 0.0;
    if (c >= 1.0) return 1.0;
    return (c <= 0.0031308) ? (c * 12.92) : (1.055 * pow(c, 1.0 / 2.4) - 0.055);
}

inline uint32_t f32_to_u10(double v) {
    if (v <= 0.0) return 0u;
    if (v >= 1.0) return 1023u;
    return static_cast<uint32_t>(v * 1023.0 + 0.5);
}

inline uint32_t f32_to_u2(double v) {
    if (v <= 0.0) return 0u;
    if (v >= 1.0) return 3u;
    return static_cast<uint32_t>(v * 3.0 + 0.5);
}

inline uint32_t f32_to_uf11(float v) {
    if (v <= 0.0f) return 0u;
    const uint16_t h = _mesa_float_to_half(v);
    if ((h & 0x8000u) != 0u) return 0u;
    return static_cast<uint32_t>((h >> 4) & 0x7FFu);
}

inline uint32_t f32_to_uf10(float v) {
    if (v <= 0.0f) return 0u;
    const uint16_t h = _mesa_float_to_half(v);
    if ((h & 0x8000u) != 0u) return 0u;
    return static_cast<uint32_t>((h >> 5) & 0x3FFu);
}

bool bf_is_inv(uint8_t f) { return (f == 3u || f == 5u || f == 7u || f == 9u || f == 11u || f == 13u); }

uint8_t bf_base(uint8_t f) {
    if (f == 0u || f == 1u) return 1u;
    if (f == 2u || f == 3u) return 2u;
    if (f == 4u || f == 5u) return 4u;
    if (f == 6u || f == 7u) return 6u;
    if (f == 8u || f == 9u) return 8u;
    if (f == 10u || f == 11u) return 10u;
    if (f == 12u || f == 13u) return 12u;
    return f;
}

uint32_t bf_to_mali_c(uint8_t f) {
    switch (bf_base(f)) {
    case 1u: return MALI_BLEND_C_ZERO;
    case 2u: return MALI_BLEND_C_SRC;
    case 4u: return MALI_BLEND_C_DEST;
    case 6u: return MALI_BLEND_C_SRC_ALPHA;
    case 8u: return MALI_BLEND_C_DEST_ALPHA;
    case 10u:
    case 12u: return MALI_BLEND_C_CONSTANT;
    default: return MALI_BLEND_C_ZERO;
    }
}

} // namespace

extern "C" {

Mali3dRtFmtInfo mali_3d_rt_fmt_info(enum mf_format fmt) {
    Mali3dRtFmtInfo i{};
    i.supported = true;
    i.num_comps = 4u;
    switch (fmt) {
    case MF_FORMAT_BGRA8_UNORM:
        i.internal_fmt = MALI_CB_INT_R8G8B8A8;
        i.writeback_fmt = MALI_WB_R8G8B8A8;
        i.swizzle = MALI_SWIZZLE_BGRA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RGBA8_TB, false);
        i.cpp = 4u;
        return i;
    case MF_FORMAT_BGRA8_SRGB:
        i.internal_fmt = MALI_CB_INT_R8G8B8A8;
        i.writeback_fmt = MALI_WB_R8G8B8A8;
        i.swizzle = MALI_SWIZZLE_BGRA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RGBA8_TB, true);
        i.cpp = 4u;
        i.srgb = true;
        return i;
    case MF_FORMAT_RGBA8_UNORM:
        i.internal_fmt = MALI_CB_INT_R8G8B8A8;
        i.writeback_fmt = MALI_WB_R8G8B8A8;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RGBA8_TB, false);
        i.cpp = 4u;
        return i;
    case MF_FORMAT_RGBA8_SRGB:
        i.internal_fmt = MALI_CB_INT_R8G8B8A8;
        i.writeback_fmt = MALI_WB_R8G8B8A8;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RGBA8_TB, true);
        i.cpp = 4u;
        i.srgb = true;
        return i;
    case MF_FORMAT_R8_UNORM:
        i.internal_fmt = MALI_CB_INT_R8G8B8A8;
        i.writeback_fmt = MALI_WB_R8;
        i.swizzle = MALI_SWIZZLE_R001;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RGBA8_TB, false);
        i.cpp = 1u;
        i.num_comps = 1u;
        return i;
    case MF_FORMAT_RG8_UNORM:
        i.internal_fmt = MALI_CB_INT_R8G8B8A8;
        i.writeback_fmt = MALI_WB_R8G8;
        i.swizzle = MALI_SWIZZLE_RG01;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RGBA8_TB, false);
        i.cpp = 2u;
        i.num_comps = 2u;
        return i;
    case MF_FORMAT_RGB10A2_UNORM:
        i.internal_fmt = MALI_CB_INT_R10G10B10A2;
        i.writeback_fmt = MALI_WB_R10G10B10A2;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RGB10_A2_TB, false);
        i.cpp = 4u;
        return i;
    case MF_FORMAT_BGR10A2_UNORM:
        i.internal_fmt = MALI_CB_INT_R10G10B10A2;
        i.writeback_fmt = MALI_WB_R10G10B10A2;
        i.swizzle = MALI_SWIZZLE_BGRA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RGB10_A2_TB, false);
        i.cpp = 4u;
        return i;
    case MF_FORMAT_R16F:
        i.internal_fmt = MALI_CB_INT_R16F;
        i.writeback_fmt = MALI_WB_R16F;
        i.swizzle = MALI_SWIZZLE_R001;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_R16F, false);
        i.cpp = 2u;
        i.num_comps = 1u;
        i.is_float = true;
        return i;
    case MF_FORMAT_RG16F:
        i.internal_fmt = MALI_CB_INT_RG16F;
        i.writeback_fmt = MALI_WB_RG16F;
        i.swizzle = MALI_SWIZZLE_RG01;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RG16F, false);
        i.cpp = 4u;
        i.num_comps = 2u;
        i.is_float = true;
        return i;
    case MF_FORMAT_RGBA16F:
        i.internal_fmt = MALI_CB_INT_RGBA16F;
        i.writeback_fmt = MALI_WB_RGBA16F;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RGBA16F, false);
        i.cpp = 8u;
        i.is_float = true;
        return i;
    case MF_FORMAT_R11G11B10F:
        i.internal_fmt = MALI_CB_INT_RG11F_B10F;
        i.writeback_fmt = MALI_WB_RG11F_B10F;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_R11F_G11F_B10F, false);
        i.cpp = 4u;
        i.num_comps = 3u;
        i.is_float = true;
        return i;
    case MF_FORMAT_R32F:
        i.internal_fmt = MALI_CB_INT_RAW32;
        i.writeback_fmt = MALI_WB_RAW32;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_R32F, false);
        i.cpp = 4u;
        i.num_comps = 1u;
        i.is_raw = true;
        i.is_float = true;
        return i;
    case MF_FORMAT_RG32F:
        i.internal_fmt = MALI_CB_INT_RAW64;
        i.writeback_fmt = MALI_WB_RAW64;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RG32F, false);
        i.cpp = 8u;
        i.num_comps = 2u;
        i.is_raw = true;
        i.is_float = true;
        return i;
    case MF_FORMAT_RGBA32F:
        i.internal_fmt = MALI_CB_INT_RAW128;
        i.writeback_fmt = MALI_WB_RAW128;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(MALI_PIXFMT_RGBA32F, false);
        i.cpp = 16u;
        i.is_raw = true;
        i.is_float = true;
        return i;
    case MF_FORMAT_R8_UINT:
    case MF_FORMAT_R8_SINT:
        i.internal_fmt = MALI_CB_INT_RAW8;
        i.writeback_fmt = MALI_WB_RAW8;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(fmt == MF_FORMAT_R8_UINT ? MALI_PIXFMT_R8UI : MALI_PIXFMT_R8I, false);
        i.cpp = 1u;
        i.num_comps = 1u;
        i.is_raw = true;
        i.is_int = true;
        return i;
    case MF_FORMAT_RG8_UINT:
    case MF_FORMAT_RG8_SINT:
        i.internal_fmt = MALI_CB_INT_RAW16;
        i.writeback_fmt = MALI_WB_RAW16;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(fmt == MF_FORMAT_RG8_UINT ? MALI_PIXFMT_RG8UI : MALI_PIXFMT_RG8I, false);
        i.cpp = 2u;
        i.num_comps = 2u;
        i.is_raw = true;
        i.is_int = true;
        return i;
    case MF_FORMAT_RGBA8_UINT:
    case MF_FORMAT_RGBA8_SINT:
        i.internal_fmt = MALI_CB_INT_RAW32;
        i.writeback_fmt = MALI_WB_RAW32;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt =
            pack_conv_fmt(fmt == MF_FORMAT_RGBA8_UINT ? MALI_PIXFMT_RGBA8UI : MALI_PIXFMT_RGBA8I, false);
        i.cpp = 4u;
        i.is_raw = true;
        i.is_int = true;
        return i;
    case MF_FORMAT_R16_UINT:
    case MF_FORMAT_R16_SINT:
        i.internal_fmt = MALI_CB_INT_RAW16;
        i.writeback_fmt = MALI_WB_RAW16;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(fmt == MF_FORMAT_R16_UINT ? MALI_PIXFMT_R16UI : MALI_PIXFMT_R16I, false);
        i.cpp = 2u;
        i.num_comps = 1u;
        i.is_raw = true;
        i.is_int = true;
        return i;
    case MF_FORMAT_RG16_UINT:
    case MF_FORMAT_RG16_SINT:
        i.internal_fmt = MALI_CB_INT_RAW32;
        i.writeback_fmt = MALI_WB_RAW32;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(fmt == MF_FORMAT_RG16_UINT ? MALI_PIXFMT_RG16UI : MALI_PIXFMT_RG16I, false);
        i.cpp = 4u;
        i.num_comps = 2u;
        i.is_raw = true;
        i.is_int = true;
        return i;
    case MF_FORMAT_RGBA16_UINT:
    case MF_FORMAT_RGBA16_SINT:
        i.internal_fmt = MALI_CB_INT_RAW64;
        i.writeback_fmt = MALI_WB_RAW64;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt =
            pack_conv_fmt(fmt == MF_FORMAT_RGBA16_UINT ? MALI_PIXFMT_RGBA16UI : MALI_PIXFMT_RGBA16I, false);
        i.cpp = 8u;
        i.is_raw = true;
        i.is_int = true;
        return i;
    case MF_FORMAT_R32_UINT:
    case MF_FORMAT_R32_SINT:
    case MF_FORMAT_BGR10_XR:
        i.internal_fmt = MALI_CB_INT_RAW32;
        i.writeback_fmt = MALI_WB_RAW32;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(fmt == MF_FORMAT_R32_SINT ? MALI_PIXFMT_R32I : MALI_PIXFMT_R32UI, false);
        i.cpp = 4u;
        i.num_comps = 1u;
        i.is_raw = true;
        i.is_int = true;
        return i;
    case MF_FORMAT_RG32_UINT:
    case MF_FORMAT_RG32_SINT:
        i.internal_fmt = MALI_CB_INT_RAW64;
        i.writeback_fmt = MALI_WB_RAW64;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt = pack_conv_fmt(fmt == MF_FORMAT_RG32_UINT ? MALI_PIXFMT_RG32UI : MALI_PIXFMT_RG32I, false);
        i.cpp = 8u;
        i.num_comps = 2u;
        i.is_raw = true;
        i.is_int = true;
        return i;
    case MF_FORMAT_RGBA32_UINT:
    case MF_FORMAT_RGBA32_SINT:
        i.internal_fmt = MALI_CB_INT_RAW128;
        i.writeback_fmt = MALI_WB_RAW128;
        i.swizzle = MALI_SWIZZLE_RGBA;
        i.conv_mem_fmt =
            pack_conv_fmt(fmt == MF_FORMAT_RGBA32_UINT ? MALI_PIXFMT_RGBA32UI : MALI_PIXFMT_RGBA32I, false);
        i.cpp = 16u;
        i.is_raw = true;
        i.is_int = true;
        return i;
    default:
        i.supported = false;
        return i;
    }
}

void mali_3d_pack_clear_color(enum mf_format fmt, const double clear[4], uint32_t out[4]) {
    memset(out, 0, 16u);
    const Mali3dRtFmtInfo fi = mali_3d_rt_fmt_info(fmt);
    if (!fi.supported) return;

    if (fi.internal_fmt == MALI_CB_INT_R8G8B8A8) {
        const double r = fi.srgb ? linear_to_srgb(clear[0]) : clear[0];
        const double g = fi.srgb ? linear_to_srgb(clear[1]) : clear[1];
        const double b = fi.srgb ? linear_to_srgb(clear[2]) : clear[2];
        out[0] = static_cast<uint32_t>(f32_to_u8(r)) | (static_cast<uint32_t>(f32_to_u8(g)) << 8) |
                 (static_cast<uint32_t>(f32_to_u8(b)) << 16) | (static_cast<uint32_t>(f32_to_u8(clear[3])) << 24);
    } else if (fi.internal_fmt == MALI_CB_INT_R10G10B10A2) {
        out[0] = f32_to_u10(clear[0]) | (f32_to_u10(clear[1]) << 10) | (f32_to_u10(clear[2]) << 20) |
                 (f32_to_u2(clear[3]) << 30);
    } else if (fi.internal_fmt == MALI_CB_INT_R16F || fi.internal_fmt == MALI_CB_INT_RG16F ||
               fi.internal_fmt == MALI_CB_INT_RGBA16F) {
        const uint16_t h0 = _mesa_float_to_half(static_cast<float>(clear[0]));
        const uint16_t h1 = _mesa_float_to_half(static_cast<float>(clear[1]));
        const uint16_t h2 = _mesa_float_to_half(static_cast<float>(clear[2]));
        const uint16_t h3 = _mesa_float_to_half(static_cast<float>(clear[3]));
        out[0] = static_cast<uint32_t>(h0) | (static_cast<uint32_t>(h1) << 16);
        out[1] = static_cast<uint32_t>(h2) | (static_cast<uint32_t>(h3) << 16);
    } else if (fi.internal_fmt == MALI_CB_INT_RG11F_B10F) {
        out[0] = f32_to_uf11(static_cast<float>(clear[0])) | (f32_to_uf11(static_cast<float>(clear[1])) << 11) |
                 (f32_to_uf10(static_cast<float>(clear[2])) << 22);
    } else if (fi.is_float) {
        for (unsigned c = 0; c < fi.num_comps && c < 4u; ++c) out[c] = mali_f32_bits(static_cast<float>(clear[c]));
    } else if (fi.is_int) {
        if (fi.cpp == 1u) {
            out[0] = static_cast<uint32_t>(static_cast<int32_t>(clear[0])) & 0xFFu;
        } else if (fi.cpp == 2u && fi.num_comps == 2u) {
            out[0] = (static_cast<uint32_t>(static_cast<int32_t>(clear[0])) & 0xFFu) |
                     ((static_cast<uint32_t>(static_cast<int32_t>(clear[1])) & 0xFFu) << 8);
        } else if (fi.cpp == 2u) {
            out[0] = static_cast<uint32_t>(static_cast<int32_t>(clear[0])) & 0xFFFFu;
        } else if (fi.cpp == 4u && fi.num_comps == 4u) {
            out[0] = (static_cast<uint32_t>(static_cast<int32_t>(clear[0])) & 0xFFu) |
                     ((static_cast<uint32_t>(static_cast<int32_t>(clear[1])) & 0xFFu) << 8) |
                     ((static_cast<uint32_t>(static_cast<int32_t>(clear[2])) & 0xFFu) << 16) |
                     ((static_cast<uint32_t>(static_cast<int32_t>(clear[3])) & 0xFFu) << 24);
        } else if (fi.cpp == 4u && fi.num_comps == 2u) {
            out[0] = (static_cast<uint32_t>(static_cast<int32_t>(clear[0])) & 0xFFFFu) |
                     ((static_cast<uint32_t>(static_cast<int32_t>(clear[1])) & 0xFFFFu) << 16);
        } else if (fi.cpp == 8u && fi.num_comps == 4u) {
            out[0] = (static_cast<uint32_t>(static_cast<int32_t>(clear[0])) & 0xFFFFu) |
                     ((static_cast<uint32_t>(static_cast<int32_t>(clear[1])) & 0xFFFFu) << 16);
            out[1] = (static_cast<uint32_t>(static_cast<int32_t>(clear[2])) & 0xFFFFu) |
                     ((static_cast<uint32_t>(static_cast<int32_t>(clear[3])) & 0xFFFFu) << 16);
        } else {
            for (unsigned c = 0; c < fi.num_comps && c < 4u; ++c)
                out[c] = static_cast<uint32_t>(static_cast<int64_t>(clear[c]));
        }
    }
}

uint8_t mali_3d_v3d_stencil(uint8_t op) {
    switch (op) {
    case MF_STENCIL_ZERO: return MALI_STENCIL_ZERO;
    case MF_STENCIL_KEEP: return MALI_STENCIL_KEEP;
    case MF_STENCIL_REPLACE: return MALI_STENCIL_REPLACE;
    case MF_STENCIL_INCR: return MALI_STENCIL_INCR_SAT;
    case MF_STENCIL_DECR: return MALI_STENCIL_DECR_SAT;
    case MF_STENCIL_INVERT: return MALI_STENCIL_INVERT;
    case MF_STENCIL_INCWRAP: return MALI_STENCIL_INCR_WRAP;
    case MF_STENCIL_DECWRAP: return MALI_STENCIL_DECR_WRAP;
    default: return MALI_STENCIL_KEEP;
    }
}

uint32_t mali_3d_v3d_prim(uint8_t prim) {
    switch (prim) {
    case MF_PRIM_POINTS: return MALI_DRAW_POINTS;
    case MF_PRIM_LINES: return MALI_DRAW_LINES;
    case MF_PRIM_LINE_STRIP: return MALI_DRAW_LINE_STRIP;
    case MF_PRIM_TRIANGLES: return MALI_DRAW_TRIANGLES;
    case MF_PRIM_TRIANGLE_STRIP: return MALI_DRAW_TRIANGLE_STRIP;
    default: return MALI_DRAW_NONE;
    }
}

uint32_t mali_3d_pack_v3d_blend_chan(uint8_t mode, uint8_t src_f, uint8_t dst_f, bool is_alpha) {
    if (mode > 2u) mode = 0u;
    const bool src_inv = bf_is_inv(src_f) ^ (src_f == 1u);
    const bool dst_inv = bf_is_inv(dst_f) ^ (dst_f == 1u);

    uint32_t a = MALI_BLEND_A_ZERO, b = MALI_BLEND_B_SRC, c = MALI_BLEND_C_ZERO;
    bool neg_a = false, neg_b = false, inv_c = true;

    if (src_f == 0u) {
        a = MALI_BLEND_A_ZERO;
        b = MALI_BLEND_B_DEST;
        neg_b = (mode == 1u);
        c = bf_to_mali_c(dst_f);
        inv_c = dst_inv;
    } else if (src_f == 1u) {
        a = MALI_BLEND_A_SRC;
        b = MALI_BLEND_B_DEST;
        neg_b = (mode == 1u);
        neg_a = (mode == 2u);
        c = bf_to_mali_c(dst_f);
        inv_c = dst_inv;
    } else if (dst_f == 0u) {
        a = MALI_BLEND_A_ZERO;
        b = MALI_BLEND_B_SRC;
        neg_b = (mode == 2u);
        c = bf_to_mali_c(src_f);
        inv_c = src_inv;
    } else if (dst_f == 1u) {
        a = MALI_BLEND_A_DEST;
        b = MALI_BLEND_B_SRC;
        neg_a = (mode == 1u);
        neg_b = (mode == 2u);
        c = bf_to_mali_c(src_f);
        inv_c = src_inv;
    } else if (src_f == dst_f) {
        a = MALI_BLEND_A_ZERO;
        c = bf_to_mali_c(src_f);
        inv_c = src_inv;
        if (mode == 0u) {
            b = MALI_BLEND_B_SRC_PLUS_DEST;
        } else {
            b = MALI_BLEND_B_SRC_MINUS_DEST;
            neg_b = (mode == 2u);
        }
    } else if (mode == 0u && ((src_f == 4u && dst_f == 2u) || (is_alpha && src_f == 8u && dst_f == 6u))) {
        a = MALI_BLEND_A_ZERO;
        b = MALI_BLEND_B_DEST;
        c = MALI_BLEND_C_SRC_X_2;
        inv_c = false;
    } else if (bf_base(src_f) == bf_base(dst_f) && src_inv != dst_inv) {
        a = MALI_BLEND_A_DEST;
        c = bf_to_mali_c(src_f);
        inv_c = src_inv;
        if (mode == 0u) {
            b = MALI_BLEND_B_SRC_MINUS_DEST;
        } else if (mode == 1u) {
            b = MALI_BLEND_B_SRC_PLUS_DEST;
            neg_a = true;
        } else {
            b = MALI_BLEND_B_SRC_PLUS_DEST;
            neg_b = true;
        }
    } else {
        a = MALI_BLEND_A_DEST;
        b = MALI_BLEND_B_SRC_MINUS_DEST;
        c = MALI_BLEND_C_SRC_ALPHA;
        inv_c = false;
    }
    return mali_pack_blend_fn(a, neg_a, b, neg_b, c, inv_c);
}

bool mali_3d_blend_can_ff(enum mf_format fmt, uint8_t mode, uint8_t src_f, uint8_t dst_f, bool is_alpha) {
    /* Valhall fixed-function blend (A + B*C) supports ADD/SUB/REV_SUB only; MIN(3)/MAX(4) need shader blend.
     * Matches Mesa pan_blend.c can_fixed_function_equation() (MIT). */
    if (mode > 2u) return false;
    if (src_f == 14u || dst_f == 14u) return false; /* SRC_ALPHA_SATURATE */
    const Mali3dRtFmtInfo fi = mali_3d_rt_fmt_info(fmt);
    if (!fi.supported || fi.is_raw) return false;
    if (fi.is_float) {
        if (mode == 0u && src_f == 0u && (dst_f == 3u || dst_f == 8u)) return true;
        auto ok_f = [](uint8_t f) { return f == 0u || f == 1u || f == 6u || f == 7u; };
        return ok_f(src_f) && ok_f(dst_f);
    }
    /* Multi-channel CONST_COLOR (10/11) needs full RGBA blend_color in shader; CONST_ALPHA (12/13) is scalar. */
    if (src_f == 10u || src_f == 11u || dst_f == 10u || dst_f == 11u) return false;
    if (src_f == 0u || src_f == 1u || dst_f == 0u || dst_f == 1u) return true;
    if (src_f == dst_f) return true;
    if (mode == 0u && ((src_f == 4u && dst_f == 2u) || (is_alpha && src_f == 8u && dst_f == 6u))) return true;
    if (bf_base(src_f) == bf_base(dst_f) && bf_is_inv(src_f) != bf_is_inv(dst_f)) return true;
    return false;
}

uint32_t mali_3d_mf_to_pipe_format(enum mf_format fmt) {
    switch (fmt) {
    case MF_FORMAT_BGRA8_UNORM: return PIPE_FORMAT_B8G8R8A8_UNORM;
    case MF_FORMAT_BGRA8_SRGB: return PIPE_FORMAT_B8G8R8A8_SRGB;
    case MF_FORMAT_RGBA8_UNORM: return PIPE_FORMAT_R8G8B8A8_UNORM;
    case MF_FORMAT_RGBA8_SRGB: return PIPE_FORMAT_R8G8B8A8_SRGB;
    case MF_FORMAT_R8_UNORM: return PIPE_FORMAT_R8_UNORM;
    case MF_FORMAT_RG8_UNORM: return PIPE_FORMAT_R8G8_UNORM;
    case MF_FORMAT_RGB10A2_UNORM: return PIPE_FORMAT_R10G10B10A2_UNORM;
    case MF_FORMAT_BGR10A2_UNORM: return PIPE_FORMAT_B10G10R10A2_UNORM;
    case MF_FORMAT_R16F: return PIPE_FORMAT_R16_FLOAT;
    case MF_FORMAT_RG16F: return PIPE_FORMAT_R16G16_FLOAT;
    case MF_FORMAT_RGBA16F: return PIPE_FORMAT_R16G16B16A16_FLOAT;
    case MF_FORMAT_R11G11B10F: return PIPE_FORMAT_R11G11B10_FLOAT;
    case MF_FORMAT_R32F: return PIPE_FORMAT_R32_FLOAT;
    case MF_FORMAT_RG32F: return PIPE_FORMAT_R32G32_FLOAT;
    case MF_FORMAT_RGBA32F: return PIPE_FORMAT_R32G32B32A32_FLOAT;
    default: return PIPE_FORMAT_R8G8B8A8_UNORM;
    }
}

bool mali_3d_blend_reads_dest(const struct mf_draw_rt *rt) {
    if (rt->write_mask != 0xFu) return true;
    if (!rt->blend) return false;
    return !(rt->src_rgb == 1u && rt->dst_rgb == 0u && rt->mode_rgb == 0u && rt->src_a == 1u && rt->dst_a == 0u &&
             rt->mode_a == 0u);
}

} // extern "C"
