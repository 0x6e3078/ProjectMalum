// Two-plane Y'CbCr surfaces as render targets: what the kernels of mfcs_ycbcr.metal need to know of one.
// Numbers measured on an M1 (tests/graphics/mfcs/ycbcr_check.m).
#ifndef MALUM_YCBCR_TARGET_H
#define MALUM_YCBCR_TARGET_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

struct malum_ycbcr_format {
    uint32_t surface;     // IOSurface pixel format
    uint16_t metal;       // MTLPixelFormat
    uint8_t across, down; // pixels a chroma sample covers
    bool ten, full;       // 10 bits in the high end of 16; the whole range of values
};
static const struct malum_ycbcr_format malum_ycbcr_formats[] = {
    {'420v', 500, 2, 2, false, false}, {'420f', 500, 2, 2, false, true},  {'422v', 502, 2, 1, false, false},
    {'422f', 502, 2, 1, false, true},  {'444v', 503, 1, 1, false, false}, {'444f', 503, 1, 1, false, true},
    {'x420', 505, 2, 2, true, false},  {'xf20', 505, 2, 2, true, true},   {'x422', 506, 2, 1, true, false},
    {'xf22', 506, 2, 1, true, true},   {'x444', 507, 1, 1, true, false},  {'xf44', 507, 1, 1, true, true},
};
static inline const struct malum_ycbcr_format *malum_ycbcr_format(uint32_t surface, uint64_t metal) {
    for (unsigned i = 0; i < sizeof malum_ycbcr_formats / sizeof *malum_ycbcr_formats; i++)
        if (malum_ycbcr_formats[i].surface == surface && malum_ycbcr_formats[i].metal == metal)
            return &malum_ycbcr_formats[i];
    return NULL;
}

static inline bool malum_ycbcr_metal(uint64_t metal) {
    return metal == 500 || metal == 502 || metal == 503 || (metal >= 505 && metal <= 507);
}

// struct Planes of the kernels
struct malum_ycbcr_planes {
    uint32_t size[4], rows[4];
    float luma[4], cb[4], cr[4], red[4], green[4], blue[4];
};
// Pitches in bytes; 'matrix' is the surface's IOSurfaceYCbCrMatrix, or NULL. As on the M1, SMPTE 240M is
// taken for BT.709, and a surface without a matrix, or with an unknown one, for BT.601.
static inline struct malum_ycbcr_planes malum_ycbcr_planes(const struct malum_ycbcr_format *f,
                                                           const char *matrix, uint32_t width,
                                                           uint32_t height, uint32_t picture, uint32_t luma,
                                                           uint32_t chroma) {
    double kr = 0.299, kb = 0.114;
    if (matrix && (!strcmp(matrix, "ITU_R_709_2") || !strcmp(matrix, "SMPTE_240M_1995")))
        kr = 0.2126, kb = 0.0722;
    else if (matrix && !strcmp(matrix, "ITU_R_2020"))
        kr = 0.2627, kb = 0.0593;
    const double kg = 1 - kr - kb, unit = f->ten ? 4 : 1, most = f->ten ? 1023 : 255;
    const double low = f->full ? 0 : 16 * unit, range = f->full ? most : 219 * unit, middle = 128 * unit,
                 spread = f->full ? most : 224 * unit;
    const double b = spread / (2 * (1 - kb)), r = spread / (2 * (1 - kr)); // of B - Y' and R - Y'
    const struct malum_ycbcr_planes p = {
        .size = {width, height, picture / 4, f->across},
        .rows = {luma / 4, chroma / 4, f->down, f->ten},
        .luma = {(float)(range * kr), (float)(range * kg), (float)(range * kb), (float)low},
        .cb = {(float)(-kr * b), (float)(-kg * b), (float)((1 - kb) * b), (float)middle},
        .cr = {(float)((1 - kr) * r), (float)(-kg * r), (float)(-kb * r), (float)middle},
        .red = {(float)(1 / range), 0, (float)(1 / r), (float)(-low / range - middle / r)},
        .green = {(float)(1 / range), (float)(-kb / kg / b), (float)(-kr / kg / r),
                  (float)(-low / range + middle * (kb / kg / b + kr / kg / r))},
        .blue = {(float)(1 / range), (float)(1 / b), 0, (float)(-low / range - middle / b)},
    };
    return p;
}
#endif
