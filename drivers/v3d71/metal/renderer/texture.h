#pragma once
#include "draw.h"

#include <broadcom/common/v3d_tfu.h>

// Geometry shared by allocation, texture formatting and sampling of RGBA8.
// A UIF block contains four 4x4 utiles. A column spans four blocks.
typedef struct {
    uint32_t width, height, last_level;
    uint32_t rows;
    bool xor_rows;
} MalumTexture;

typedef struct {
    uint32_t base, bytes;
} MalumSurface;

static inline MalumTexture malum_texture(uint32_t width, uint32_t height, uint32_t level) {
    const uint32_t rows = (height + 7) / 8;
    return (MalumTexture){width, height, level, rows, rows % 16 == 0};
}

static inline uint32_t malum_mip_count(uint32_t width, uint32_t height) {
    if ((width & (width - 1)) || (height & (height - 1))) return 0;
    uint32_t side = width < height ? width : height;
    unsigned levels = 0;
    while (side > 16 && levels < 6) {
        side /= 2;
        levels++;
    }
    return levels;
}

static inline uint32_t malum_tex_align(uint32_t n, unsigned unit) {
    return (n + unit - 1) & ~(unit - 1);
}

static inline MalumSurface malum_surface(MalumTexture t) {
    // Smaller levels precede the page-aligned base image. Only the sum of
    // their footprints is needed here, since the TFU writes the chain.
    uint32_t prefix = 0, w = t.width, h = t.height;
    for (unsigned level = 1; level <= t.last_level; level++) {
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
        const bool utile = w <= 4 || h <= 4;
        const unsigned columns = utile ? 4 : w <= 8 ? 8 : w <= 16 ? 16 : 32;
        const uint32_t pitch = malum_tex_align(w, columns);
        const uint32_t height = malum_tex_align(h, utile ? 4 : 8);
        const uint32_t bytes = 4 * pitch * height;
        prefix += level == 1 && pitch > 32 && height > 116 ? malum_tex_align(bytes, 4096) : bytes;
    }
    const uint32_t base = malum_tex_align(prefix, 4096);
    const uint32_t image = 4 * malum_tex_align(t.width, 32) * t.rows * 8;
    return (MalumSurface){base, base + image + 4096};
}

static inline MalumTfuJob malum_transfer(MalumTexture t, uint32_t source, uint32_t destination,
                                         uint32_t pitch) {
    const uint32_t format = t.xor_rows ? V3D71_TFU_IOC_FORMAT_UIF_XOR : V3D71_TFU_IOC_FORMAT_UIF_NO_XOR;
    return (MalumTfuJob){
        .iia = source,
        .ioa = destination,
        .iis = pitch & 0xffff,
        .ios = (t.height << 16) | (t.width & 0xffff),
        .icfg = (V3D71_TFU_ICFG_FORMAT_RASTER << V3D71_TFU_ICFG_IFORMAT_SHIFT) |
                (TEXTURE_DATA_FORMAT_RGBA8 << V3D71_TFU_ICFG_OTYPE_SHIFT),
        .ioc = (t.rows << V3D71_TFU_IOC_STRIDE_SHIFT) | (format << V3D71_TFU_IOC_FORMAT_SHIFT) |
               ((t.last_level & 15) << V3D71_TFU_IOC_NUMMM_SHIFT),
    };
}

static inline bool malum_upload_texture(mach_port_t connection, MalumTexture t, uint32_t source,
                                        uint32_t destination, uint32_t pitch) {
    if (!connection || !source || !destination || !t.width || !t.height) return false;
    const MalumTfuJob request = malum_transfer(t, source, destination, pitch);
    uint64_t elapsed;
    uint32_t count = 1;
    return IOConnectCallMethod(connection, MALUM_SUBMIT_TFU, NULL, 0, &request, sizeof request, &elapsed,
                               &count, NULL, NULL) == KERN_SUCCESS;
}

static inline bool malum_sampler(MalumRenderer *ctx, MalumTexture t, uint32_t source, bool bgra, bool linear,
                                 bool clamp, uint32_t *image, uint32_t *filter) {
    if (!ctx || !source || !t.width || !t.height) return false;
    uint32_t address;
    uint8_t *pair = malum_indirect(ctx, 32, 64, &address);
    if (!pair) return false;

    const struct V3D71_TEXTURE_SHADER_STATE texture = {
        .texture_type = TEXTURE_DATA_FORMAT_RGBA8,
        .texture_base_pointer = source,
        .image_width = t.width,
        .image_height = t.height,
        .image_depth = 1,
        .extended = true,
        .max_level = t.last_level,
        .level_0_is_strictly_uif = true,
        .level_0_xor_enable = t.xor_rows,
        .r_b_swap = bgra,
        .swizzle_a = SWIZZLE_ALPHA,
        .swizzle_r = SWIZZLE_RED,
        .swizzle_g = SWIZZLE_GREEN,
        .swizzle_b = SWIZZLE_BLUE,
    };
    const struct V3D71_SAMPLER_STATE sampler = {
        .wrap_r = V3D_WRAP_MODE_CLAMP,
        .wrap_s = clamp ? V3D_WRAP_MODE_CLAMP : V3D_WRAP_MODE_REPEAT,
        .wrap_t = clamp ? V3D_WRAP_MODE_CLAMP : V3D_WRAP_MODE_REPEAT,
        .mag_filter_nearest = !linear,
        .min_filter_nearest = !linear,
        .mip_filter_nearest = !t.last_level,
        .max_level_of_detail = (float)t.last_level,
        .anisotropy_enable = linear && t.last_level,
        .maximum_anisotropy = 3,
    };
    V3D71_TEXTURE_SHADER_STATE_pack(NULL, pair, &texture);
    V3D71_SAMPLER_STATE_pack(NULL, pair + 32, &sampler);
    *image = address;
    *filter = address + 32;
    return true;
}
