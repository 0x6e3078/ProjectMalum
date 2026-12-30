/* SPDX-License-Identifier: MIT */
/* Pure deterministic Metal -> Gallium Panfrost format, blend, depth/stencil, primitive,
 * and sampler (including AIR inline constexpr sampler) translators.
 */
#include "mali_gallium_ctx.h"

#include <math.h>
#include <string.h>

#include "util/format/u_format.h"
#include "util/half_float.h"

enum pipe_format mali_mtl_to_pipe_format(uint32_t mtl_pf) {
    switch (mtl_pf) {
    case 1u:
        return PIPE_FORMAT_A8_UNORM;
    case 10u:
        return PIPE_FORMAT_R8_UNORM;
    case 11u:
        return PIPE_FORMAT_R8_SRGB;
    case 12u:
        return PIPE_FORMAT_R8_SNORM;
    case 13u:
        return PIPE_FORMAT_R8_UINT;
    case 14u:
        return PIPE_FORMAT_R8_SINT;
    case 20u:
        return PIPE_FORMAT_R16_UNORM;
    case 22u:
        return PIPE_FORMAT_R16_SNORM;
    case 23u:
        return PIPE_FORMAT_R16_UINT;
    case 24u:
        return PIPE_FORMAT_R16_SINT;
    case 25u:
        return PIPE_FORMAT_R16_FLOAT;
    case 30u:
        return PIPE_FORMAT_R8G8_UNORM;
    case 31u:
        return PIPE_FORMAT_R8G8_SRGB;
    case 32u:
        return PIPE_FORMAT_R8G8_SNORM;
    case 33u:
        return PIPE_FORMAT_R8G8_UINT;
    case 34u:
        return PIPE_FORMAT_R8G8_SINT;
    case 40u:
        return PIPE_FORMAT_B5G6R5_UNORM;
    case 41u:
        return PIPE_FORMAT_A1B5G5R5_UNORM;
    case 42u:
        return PIPE_FORMAT_A4B4G4R4_UNORM;
    case 43u:
        return PIPE_FORMAT_B5G5R5A1_UNORM;
    case 53u:
        return PIPE_FORMAT_R32_UINT;
    case 54u:
        return PIPE_FORMAT_R32_SINT;
    case 55u:
        return PIPE_FORMAT_R32_FLOAT;
    case 60u:
        return PIPE_FORMAT_R16G16_UNORM;
    case 62u:
        return PIPE_FORMAT_R16G16_SNORM;
    case 63u:
        return PIPE_FORMAT_R16G16_UINT;
    case 64u:
        return PIPE_FORMAT_R16G16_SINT;
    case 65u:
        return PIPE_FORMAT_R16G16_FLOAT;
    case 70u:
        return PIPE_FORMAT_R8G8B8A8_UNORM;
    case 71u:
        return PIPE_FORMAT_R8G8B8A8_SRGB;
    case 72u:
        return PIPE_FORMAT_R8G8B8A8_SNORM;
    case 73u:
        return PIPE_FORMAT_R8G8B8A8_UINT;
    case 74u:
        return PIPE_FORMAT_R8G8B8A8_SINT;
    case 80u:
        return PIPE_FORMAT_B8G8R8A8_UNORM;
    case 81u:
        return PIPE_FORMAT_B8G8R8A8_SRGB;
    case 90u:
        return PIPE_FORMAT_R10G10B10A2_UNORM;
    case 91u:
        return PIPE_FORMAT_R10G10B10A2_UINT;
    case 92u:
        return PIPE_FORMAT_R11G11B10_FLOAT;
    case 93u:
        return PIPE_FORMAT_R9G9B9E5_FLOAT;
    case 94u:
        return PIPE_FORMAT_B10G10R10A2_UNORM;
    case 103u:
        return PIPE_FORMAT_R32G32_UINT;
    case 104u:
        return PIPE_FORMAT_R32G32_SINT;
    case 105u:
        return PIPE_FORMAT_R32G32_FLOAT;
    case 110u:
        return PIPE_FORMAT_R16G16B16A16_UNORM;
    case 112u:
        return PIPE_FORMAT_R16G16B16A16_SNORM;
    case 113u:
        return PIPE_FORMAT_R16G16B16A16_UINT;
    case 114u:
        return PIPE_FORMAT_R16G16B16A16_SINT;
    case 115u:
        return PIPE_FORMAT_R16G16B16A16_FLOAT;
    case 123u:
        return PIPE_FORMAT_R32G32B32A32_UINT;
    case 124u:
        return PIPE_FORMAT_R32G32B32A32_SINT;
    case 125u:
        return PIPE_FORMAT_R32G32B32A32_FLOAT;
    /* BC / ETC2 / ASTC mappings. Check texture feature bits through the screen. */
    case 130u:
        return PIPE_FORMAT_DXT1_RGBA;
    case 131u:
        return PIPE_FORMAT_DXT1_SRGBA;
    case 132u:
        return PIPE_FORMAT_DXT3_RGBA;
    case 133u:
        return PIPE_FORMAT_DXT3_SRGBA;
    case 134u:
        return PIPE_FORMAT_DXT5_RGBA;
    case 135u:
        return PIPE_FORMAT_DXT5_SRGBA;
    case 140u:
        return PIPE_FORMAT_RGTC1_UNORM;
    case 141u:
        return PIPE_FORMAT_RGTC1_SNORM;
    case 142u:
        return PIPE_FORMAT_RGTC2_UNORM;
    case 143u:
        return PIPE_FORMAT_RGTC2_SNORM;
    case 150u:
        return PIPE_FORMAT_BPTC_RGB_FLOAT;
    case 151u:
        return PIPE_FORMAT_BPTC_RGB_UFLOAT;
    case 152u:
        return PIPE_FORMAT_BPTC_RGBA_UNORM;
    case 153u:
        return PIPE_FORMAT_BPTC_SRGBA;
    case 170u:
        return PIPE_FORMAT_ETC2_R11_UNORM;
    case 172u:
        return PIPE_FORMAT_ETC2_R11_SNORM;
    case 174u:
        return PIPE_FORMAT_ETC2_RG11_UNORM;
    case 176u:
        return PIPE_FORMAT_ETC2_RG11_SNORM;
    case 178u:
        return PIPE_FORMAT_ETC2_RGBA8;
    case 179u:
        return PIPE_FORMAT_ETC2_SRGBA8;
    case 180u:
        return PIPE_FORMAT_ETC2_RGB8;
    case 181u:
        return PIPE_FORMAT_ETC2_SRGB8;
    case 182u:
        return PIPE_FORMAT_ETC2_RGB8A1;
    case 183u:
        return PIPE_FORMAT_ETC2_SRGB8A1;
    case 186u:
        return PIPE_FORMAT_ASTC_4x4_SRGB;
    case 204u:
        return PIPE_FORMAT_ASTC_4x4;
    case 208u:
        return PIPE_FORMAT_ASTC_6x6;
    case 212u:
        return PIPE_FORMAT_ASTC_8x8;
    /* Depth & Stencil */
    case 250u:
        return PIPE_FORMAT_Z16_UNORM;
    case 252u:
        return PIPE_FORMAT_Z32_FLOAT;
    case 253u:
        return PIPE_FORMAT_S8_UINT;
    case 255u:
        return PIPE_FORMAT_Z24_UNORM_S8_UINT;
    case 260u:
        return PIPE_FORMAT_Z32_FLOAT_S8X24_UINT;
    case 261u:
        return PIPE_FORMAT_X32_S8X24_UINT;
    case 262u:
        return PIPE_FORMAT_X24S8_UINT;
    default:
        return PIPE_FORMAT_NONE;
    }
}

enum pipe_format mali_mtl_vertex_format(uint8_t vf) {
    switch (vf) {
    case 1u:
        return PIPE_FORMAT_R8G8_UINT;
    case 2u:
        return PIPE_FORMAT_R8G8B8_UINT;
    case 3u:
        return PIPE_FORMAT_R8G8B8A8_UINT;
    case 4u:
        return PIPE_FORMAT_R8G8_SINT;
    case 5u:
        return PIPE_FORMAT_R8G8B8_SINT;
    case 6u:
        return PIPE_FORMAT_R8G8B8A8_SINT;
    case 7u:
        return PIPE_FORMAT_R8G8_UNORM;
    case 8u:
        return PIPE_FORMAT_R8G8B8_UNORM;
    case 9u:
        return PIPE_FORMAT_R8G8B8A8_UNORM;
    case 10u:
        return PIPE_FORMAT_R8G8_SNORM;
    case 11u:
        return PIPE_FORMAT_R8G8B8_SNORM;
    case 12u:
        return PIPE_FORMAT_R8G8B8A8_SNORM;
    case 13u:
        return PIPE_FORMAT_R16G16_UINT;
    case 14u:
        return PIPE_FORMAT_R16G16B16_UINT;
    case 15u:
        return PIPE_FORMAT_R16G16B16A16_UINT;
    case 16u:
        return PIPE_FORMAT_R16G16_SINT;
    case 17u:
        return PIPE_FORMAT_R16G16B16_SINT;
    case 18u:
        return PIPE_FORMAT_R16G16B16A16_SINT;
    case 19u:
        return PIPE_FORMAT_R16G16_UNORM;
    case 20u:
        return PIPE_FORMAT_R16G16B16_UNORM;
    case 21u:
        return PIPE_FORMAT_R16G16B16A16_UNORM;
    case 22u:
        return PIPE_FORMAT_R16G16_SNORM;
    case 23u:
        return PIPE_FORMAT_R16G16B16_SNORM;
    case 24u:
        return PIPE_FORMAT_R16G16B16A16_SNORM;
    case 25u:
        return PIPE_FORMAT_R16G16_FLOAT;
    case 26u:
        return PIPE_FORMAT_R16G16B16_FLOAT;
    case 27u:
        return PIPE_FORMAT_R16G16B16A16_FLOAT;
    case 28u:
        return PIPE_FORMAT_R32_FLOAT;
    case 29u:
        return PIPE_FORMAT_R32G32_FLOAT;
    case 30u:
        return PIPE_FORMAT_R32G32B32_FLOAT;
    case 31u:
        return PIPE_FORMAT_R32G32B32A32_FLOAT;
    case 32u:
        return PIPE_FORMAT_R32_SINT;
    case 33u:
        return PIPE_FORMAT_R32G32_SINT;
    case 34u:
        return PIPE_FORMAT_R32G32B32_SINT;
    case 35u:
        return PIPE_FORMAT_R32G32B32A32_SINT;
    case 36u:
        return PIPE_FORMAT_R32_UINT;
    case 37u:
        return PIPE_FORMAT_R32G32_UINT;
    case 38u:
        return PIPE_FORMAT_R32G32B32_UINT;
    case 39u:
        return PIPE_FORMAT_R32G32B32A32_UINT;
    case 40u:
        return PIPE_FORMAT_R10G10B10A2_SNORM;
    case 41u:
        return PIPE_FORMAT_R10G10B10A2_UNORM;
    case 42u:
        return PIPE_FORMAT_B8G8R8A8_UNORM;
    case 45u:
        return PIPE_FORMAT_R8_UINT;
    case 46u:
        return PIPE_FORMAT_R8_SINT;
    case 47u:
        return PIPE_FORMAT_R8_UNORM;
    case 48u:
        return PIPE_FORMAT_R8_SNORM;
    case 49u:
        return PIPE_FORMAT_R16_UINT;
    case 50u:
        return PIPE_FORMAT_R16_SINT;
    case 51u:
        return PIPE_FORMAT_R16_UNORM;
    case 52u:
        return PIPE_FORMAT_R16_SNORM;
    case 53u:
        return PIPE_FORMAT_R16_FLOAT;
    default:
        return PIPE_FORMAT_NONE;
    }
}

unsigned mali_mtl_blend_factor(uint8_t f) {
    switch (f) {
    case 0u:
        return PIPE_BLENDFACTOR_ZERO;
    case 1u:
        return PIPE_BLENDFACTOR_ONE;
    case 2u:
        return PIPE_BLENDFACTOR_SRC_COLOR;
    case 3u:
        return PIPE_BLENDFACTOR_INV_SRC_COLOR;
    case 4u:
        return PIPE_BLENDFACTOR_SRC_ALPHA;
    case 5u:
        return PIPE_BLENDFACTOR_INV_SRC_ALPHA;
    case 6u:
        return PIPE_BLENDFACTOR_DST_COLOR;
    case 7u:
        return PIPE_BLENDFACTOR_INV_DST_COLOR;
    case 8u:
        return PIPE_BLENDFACTOR_DST_ALPHA;
    case 9u:
        return PIPE_BLENDFACTOR_INV_DST_ALPHA;
    case 10u:
        return PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE;
    case 11u:
        return PIPE_BLENDFACTOR_CONST_COLOR;
    case 12u:
        return PIPE_BLENDFACTOR_INV_CONST_COLOR;
    case 13u:
        return PIPE_BLENDFACTOR_CONST_ALPHA;
    case 14u:
        return PIPE_BLENDFACTOR_INV_CONST_ALPHA;
    case 15u:
        return PIPE_BLENDFACTOR_SRC1_COLOR;
    case 16u:
        return PIPE_BLENDFACTOR_INV_SRC1_COLOR;
    case 17u:
        return PIPE_BLENDFACTOR_SRC1_ALPHA;
    case 18u:
        return PIPE_BLENDFACTOR_INV_SRC1_ALPHA;
    default:
        return PIPE_BLENDFACTOR_ONE;
    }
}

unsigned mali_mtl_blend_op(uint8_t op) {
    switch (op) {
    case 0u:
        return PIPE_BLEND_ADD;
    case 1u:
        return PIPE_BLEND_SUBTRACT;
    case 2u:
        return PIPE_BLEND_REVERSE_SUBTRACT;
    case 3u:
        return PIPE_BLEND_MIN;
    case 4u:
        return PIPE_BLEND_MAX;
    default:
        return PIPE_BLEND_ADD;
    }
}

unsigned mali_mtl_compare(uint8_t c) {
    switch (c) {
    case 0u:
        return PIPE_FUNC_NEVER;
    case 1u:
        return PIPE_FUNC_LESS;
    case 2u:
        return PIPE_FUNC_EQUAL;
    case 3u:
        return PIPE_FUNC_LEQUAL;
    case 4u:
        return PIPE_FUNC_GREATER;
    case 5u:
        return PIPE_FUNC_NOTEQUAL;
    case 6u:
        return PIPE_FUNC_GEQUAL;
    case 7u:
        return PIPE_FUNC_ALWAYS;
    default:
        return PIPE_FUNC_ALWAYS;
    }
}

unsigned mali_mtl_stencil_op(uint8_t op) {
    switch (op) {
    case 0u:
        return PIPE_STENCIL_OP_KEEP;
    case 1u:
        return PIPE_STENCIL_OP_ZERO;
    case 2u:
        return PIPE_STENCIL_OP_REPLACE;
    case 3u:
        return PIPE_STENCIL_OP_INCR;
    case 4u:
        return PIPE_STENCIL_OP_DECR;
    case 5u:
        return PIPE_STENCIL_OP_INVERT;
    case 6u:
        return PIPE_STENCIL_OP_INCR_WRAP;
    case 7u:
        return PIPE_STENCIL_OP_DECR_WRAP;
    default:
        return PIPE_STENCIL_OP_KEEP;
    }
}

unsigned mali_mtl_addr_mode(uint8_t m) {
    switch (m) {
    case MFCS_ADDR_CLAMP_EDGE:
        return PIPE_TEX_WRAP_CLAMP_TO_EDGE;
    case MFCS_ADDR_MIRROR_CLAMP_EDGE:
        return PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE;
    case MFCS_ADDR_REPEAT:
        return PIPE_TEX_WRAP_REPEAT;
    case MFCS_ADDR_MIRROR_REPEAT:
        return PIPE_TEX_WRAP_MIRROR_REPEAT;
    case MFCS_ADDR_CLAMP_ZERO:
    case MFCS_ADDR_CLAMP_BORDER:
        return PIPE_TEX_WRAP_CLAMP_TO_BORDER;
    default:
        return PIPE_TEX_WRAP_CLAMP_TO_EDGE;
    }
}

enum mesa_prim mali_mtl_primitive(uint8_t pt) {
    switch (pt) {
    case 0u:
        return MESA_PRIM_POINTS;
    case 1u:
        return MESA_PRIM_LINES;
    case 2u:
        return MESA_PRIM_LINE_STRIP;
    case 3u:
        return MESA_PRIM_TRIANGLES;
    case 4u:
        return MESA_PRIM_TRIANGLE_STRIP;
    default:
        return MESA_PRIM_TRIANGLES;
    }
}

enum pipe_texture_target mali_mtl_tex_target(uint8_t kind) {
    switch (kind) {
    case MFCS_TEX_1D:
        return PIPE_TEXTURE_1D;
    case MFCS_TEX_1D_ARRAY:
        return PIPE_TEXTURE_1D_ARRAY;
    case MFCS_TEX_2D_ARRAY:
        return PIPE_TEXTURE_2D_ARRAY;
    case MFCS_TEX_3D:
        return PIPE_TEXTURE_3D;
    case MFCS_TEX_CUBE:
        return PIPE_TEXTURE_CUBE;
    case MFCS_TEX_CUBE_ARRAY:
        return PIPE_TEXTURE_CUBE_ARRAY;
    case MFCS_TEX_2D_MS:
    case MFCS_TEX_2D:
    default:
        return PIPE_TEXTURE_2D;
    }
}

void mali_decode_inline_sampler(uint64_t bits, struct mfcs_sampler *out) {
    static const uint8_t addr[8] = {
        MFCS_ADDR_CLAMP_ZERO,   MFCS_ADDR_CLAMP_EDGE,        MFCS_ADDR_REPEAT,     MFCS_ADDR_MIRROR_REPEAT,
        MFCS_ADDR_CLAMP_BORDER, MFCS_ADDR_MIRROR_CLAMP_EDGE, MFCS_ADDR_CLAMP_EDGE, MFCS_ADDR_CLAMP_EDGE,
    };
    static const uint8_t cmp[16] = {0, 1, 3, 4, 6, 2, 5, 7, 0};

    memset(out, 0, sizeof(*out));
    out->valid = 1u;
    out->addr_s = addr[bits & 7u];
    out->addr_t = addr[(bits >> 3) & 7u];
    out->addr_r = addr[(bits >> 6) & 7u];
    out->mag_linear = (uint8_t)((bits >> 9) & 1u);
    out->min_linear = (uint8_t)((bits >> 11) & 1u);
    out->mip = (uint8_t)((bits >> 13) & 3u);
    out->normalized = (uint8_t) !((bits >> 15) & 1u);
    out->compare = cmp[(bits >> 16) & 15u];
    out->max_aniso = (uint8_t)(((bits >> 20) & 15u) + 1u);
    out->lod_clamp = 1u;
    out->lod_min = _mesa_half_to_float((uint16_t)(bits >> 24));
    out->lod_max = _mesa_half_to_float((uint16_t)(bits >> 40));
    out->border = (uint8_t)((bits >> 56) & 3u);
}

void mali_fill_sampler_state(const struct mfcs_sampler *ms, struct pipe_sampler_state *ps) {
    memset(ps, 0, sizeof(*ps));
    if (!ms || !ms->valid) {
        ps->wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        ps->wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        ps->wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        ps->min_img_filter = PIPE_TEX_FILTER_NEAREST;
        ps->mag_img_filter = PIPE_TEX_FILTER_NEAREST;
        ps->min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
        ps->max_lod = 31.0f;
        return;
    }
    ps->wrap_s = mali_mtl_addr_mode(ms->addr_s);
    ps->wrap_t = mali_mtl_addr_mode(ms->addr_t);
    ps->wrap_r = mali_mtl_addr_mode(ms->addr_r);
    ps->min_img_filter = ms->min_linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
    ps->mag_img_filter = ms->mag_linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
    ps->min_mip_filter = (ms->mip == 1u)   ? PIPE_TEX_MIPFILTER_NEAREST
                         : (ms->mip == 2u) ? PIPE_TEX_MIPFILTER_LINEAR
                                           : PIPE_TEX_MIPFILTER_NONE;
    ps->unnormalized_coords = !ms->normalized;
    ps->seamless_cube_map = 1u;
    ps->max_anisotropy = ms->max_aniso > 1u ? ms->max_aniso : 0u;
    if (ms->compare != 0u) {
        ps->compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
        ps->compare_func = mali_mtl_compare(ms->compare);
    }
    if (ms->lod_clamp) {
        ps->min_lod = ms->lod_min;
        ps->max_lod = isfinite(ms->lod_max) && ms->lod_max < 31.0f ? ms->lod_max : 31.0f;
    } else {
        ps->min_lod = 0.0f;
        ps->max_lod = (ms->mip == 0u) ? 0.0f : 31.0f;
    }
    if (ms->addr_s == MFCS_ADDR_CLAMP_ZERO || ms->addr_t == MFCS_ADDR_CLAMP_ZERO ||
        ms->addr_r == MFCS_ADDR_CLAMP_ZERO || ms->border == MFCS_BORDER_TRANSPARENT_BLACK) {
        ps->border_color.f[0] = 0.0f;
        ps->border_color.f[1] = 0.0f;
        ps->border_color.f[2] = 0.0f;
        ps->border_color.f[3] = 0.0f;
    } else if (ms->border == MFCS_BORDER_OPAQUE_WHITE) {
        ps->border_color.f[0] = 1.0f;
        ps->border_color.f[1] = 1.0f;
        ps->border_color.f[2] = 1.0f;
        ps->border_color.f[3] = 1.0f;
    } else {
        ps->border_color.f[0] = 0.0f;
        ps->border_color.f[1] = 0.0f;
        ps->border_color.f[2] = 0.0f;
        ps->border_color.f[3] = 1.0f;
    }
}

uint32_t mfrp_zs_pitch(uint32_t width, uint32_t height) {
    (void)height;
    /* rv_tex_plane_move divides the row budget equally. Even a narrow S8 row takes 64 bytes. */
    if (width > (UINT32_MAX - 127u) / 8u) return 0;
    return (width * 8u + 127u) & ~127u;
}
uint32_t mfrp_s8_pitch(uint32_t width, uint32_t height) {
    (void)height;
    if (width > UINT32_MAX - 63u) return 0;
    return (width + 63u) & ~63u;
}
void mfrp_s8_move(void *image, uint32_t width, uint32_t height, uint32_t x, uint32_t y, uint32_t w,
                  uint32_t h, void *rows, uint32_t pitch, int load) {
    if (!image || !rows || x >= width || y >= height) return;
    if (w > width - x) w = width - x;
    if (h > height - y) h = height - y;
    const uint32_t img_pitch = mfrp_s8_pitch(width, height);
    if (!img_pitch || (h > 1u && pitch < w)) return;
    uint8_t *img = (uint8_t *)image;
    uint8_t *lin = (uint8_t *)rows;
    for (uint32_t r = 0u; r < h; ++r) {
        if (load)
            memcpy(img + (size_t)(y + r) * img_pitch + x, lin + (size_t)r * pitch, w);
        else
            memcpy(lin + (size_t)r * pitch, img + (size_t)(y + r) * img_pitch + x, w);
    }
}
