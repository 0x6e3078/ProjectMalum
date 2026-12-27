#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Block dimensions and compressed bytes-per-block for BC1-BC7, ETC2, EAC, ASTC, and PVRTC.
 * Ported from Pectin (github.com/Cosmo/pectin, 0235b232, 6932d9a9) by Cosmo; MIT license. */
static inline void malum_block_dims(size_t format, size_t *bw, size_t *bh) {
    static const uint8_t astc[14][2] = {
        {4, 4}, {5, 4},  {5, 5},  {6, 5},  {6, 6},   {8, 5},   {8, 6},
        {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12},
    };
    if ((format >= 130 && format <= 135) || (format >= 140 && format <= 143) ||
        (format >= 150 && format <= 153) || (format >= 170 && format <= 183)) {
        *bw = 4;
        *bh = 4;
        return;
    }
    if (format >= 160 && format <= 167) {
        /* PVRTC 2bpp (even: 8x4) and 4bpp (odd: 4x4) */
        *bw = (format & 1u) ? 4 : 8;
        *bh = 4;
        return;
    }
    if (format >= 186 && format <= 200 && format != 191) {
        const size_t idx = (format < 191) ? (format - 186) : (format - 187);
        *bw = astc[idx][0];
        *bh = astc[idx][1];
        return;
    }
    if (format >= 204 && format <= 218 && format != 209) {
        const size_t idx = (format < 209) ? (format - 204) : (format - 205);
        *bw = astc[idx][0];
        *bh = astc[idx][1];
        return;
    }
    *bw = 1;
    *bh = 1;
}

/* Compressed pixel formats wired end-to-end through mfcs/formats.inc, texture_tmu.inc, and mfv3d_job.c.
 * Currently only MTLPixelFormatASTC_8x8_sRGB (194) and MTLPixelFormatASTC_8x8_LDR (212). */
static inline bool malum_compressed_supported(size_t format) {
    return format == 194 || format == 212;
}

static inline size_t malum_block_side(size_t format) {
    size_t bw = 1, bh = 1;
    malum_block_dims(format, &bw, &bh);
    return bw;
}

static inline size_t malum_blocks(size_t extent, size_t side) {
    return extent / side + (extent % side != 0);
}

// CPU row access for the Metal plug-in. The format is the numeric
// MTLPixelFormat. The YCbCr widths describe plane zero only.
static inline size_t malum_bpp(size_t format) {
    if ((format >= 10 && format <= 14) || format == 1 || format == 253 || format == 500 || format == 502 ||
        format == 503)
        return 1;
    if (format == 20 || (format >= 22 && format <= 25) || (format >= 30 && format <= 34) ||
        (format >= 40 && format <= 43) || format == 240 || format == 241 || format == 250 || format == 501 ||
        (format >= 505 && format <= 507) || format == 543 || format == 562)
        return 2;
    /* 8-byte compressed blocks: BC1 (130-131), BC4 (140-141), PVRTC (160-167), EAC_R11 (170,172), ETC2_RGB8/A1 (180-183) */
    if (format == 130 || format == 131 || format == 140 || format == 141 ||
        (format >= 160 && format <= 167) || format == 170 || format == 172 ||
        (format >= 180 && format <= 183))
        return 8;
    /* 16-byte compressed blocks: BC2/3 (132-135), BC5 (142-143), BC6H/BC7 (150-153), EAC_RG11/RGBA8 (174,176,178-179), ASTC (186-199, 204-217) */
    if (malum_block_side(format) > 1) return 16;
    if ((format >= 103 && format <= 105) || format == 110 || (format >= 112 && format <= 115) ||
        format == 260 || format == 261 || format == 552 || format == 553)
        return 8;
    if (format >= 123 && format <= 125) return 16;
    return 4;
}

// Byte width alone does not establish that the CPU rasterizer can sample
// a texture. Integer and half RGBA16 also use the separate four-lane path.
static inline bool malum_can_read(size_t f) {
    return f == 1 || f == 10 || f == 11 || f == 30 || f == 31 || f == 70 || f == 71 || f == 80 || f == 81 ||
           f == 90 || f == 94 || f == 110 || (f >= 113 && f <= 115) || (f >= 550 && f <= 555);
}

static inline uint32_t malum_bgra(unsigned b, unsigned g, unsigned r, unsigned a) {
    return b | (g << 8) | (r << 16) | (a << 24);
}

static inline uint32_t malum_swap_rb(uint32_t color) {
    return (color & 0xff00ff00u) | ((color >> 16) & 255) | ((color & 255) << 16);
}

// WindowServer supplies encoded values. Do not apply a second gamma curve.
// Negative values clamp to zero and positive nonfinite values to white.
static inline uint32_t malum_half_byte(uint16_t h) {
    if (h & 0x8000) return 0;
    if (h >= 0x3c00) return 255;
    const unsigned shift = 25 - (h >> 10);
    const unsigned significand = 1024 + (h & 1023);
    return (significand * 255 + (1u << (shift - 1))) >> shift;
}

// Preserve truncation to ten fraction bits for the intermediate RGBA16F
// surface. A native half conversion would round some components up.
static inline uint16_t malum_byte_half(uint8_t value) {
    if (!value) return 0;
    if (value == 255) return 0x3c00;
    const unsigned bit = 31 - __builtin_clz((unsigned)value);
    const unsigned normalized = ((unsigned)value << (18 - bit)) / 255;
    return (uint16_t)(((7 + bit) << 10) | (normalized & 1023));
}

static inline uint32_t malum_xr_byte(uint32_t bits) {
    const unsigned code = bits & 1023;
    return code < 384 ? 0 : code > 894 ? 255 : (code - 384) >> 1;
}

static inline uint32_t malum_byte_xr(uint32_t bits) {
    return 384 + 2 * (bits & 255);
}

static inline uint32_t malum_read_alpha(const uint8_t *row, const uint8_t *alpha, size_t x, size_t format) {
    switch (malum_bpp(format)) {
    case 1:
        return row[x] * 0x01010101u;
    case 2:
        return row[2 * x] * 0x010101u | ((uint32_t)row[2 * x + 1] << 24);
    case 8: {
        uint16_t v[4];
        memcpy(v, row + x * 8, sizeof v);
        if (format == 552 || format == 553)
            return malum_bgra(malum_xr_byte(v[0] >> 6), malum_xr_byte(v[1] >> 6), malum_xr_byte(v[2] >> 6),
                              malum_xr_byte(v[3] >> 6));
        unsigned rgba[4];
        for (unsigned i = 0; i < 4; i++)
            rgba[i] = format == 115 ? malum_half_byte(v[i]) : v[i] >> 8;
        return malum_bgra(rgba[2], rgba[1], rgba[0], rgba[3]);
    }
    default:
        break;
    }

    uint32_t word;
    memcpy(&word, row + x * 4, sizeof word);
    switch (format) {
    case 70:
    case 71:
        return malum_swap_rb(word);
    case 90:
    case 94: {
        const uint32_t c =
            malum_bgra((word >> 2) & 255, (word >> 12) & 255, (word >> 22) & 255, (word >> 30) * 85);
        return format == 90 ? malum_swap_rb(c) : c;
    }
    case 550:
    case 551:
    case 554:
    case 555: {
        // 550/551 have a separate coverage plane. Without it, preserve
        // the compositor convention for near-black transparent texels.
        const bool planar = format < 552;
        const unsigned a = planar && alpha ? alpha[x] : 255;
        const unsigned b = malum_xr_byte(word);
        const unsigned g = malum_xr_byte(word >> 10);
        const unsigned r = malum_xr_byte(word >> 20);
        if (!a || (planar && !alpha && (b | g | r) < 4)) return 0;
        return malum_bgra(b, g, r, a);
    }
    default:
        return word;
    }
}

static inline uint32_t malum_read(const uint8_t *row, size_t x, size_t format) {
    return malum_read_alpha(row, NULL, x, format);
}

static inline void malum_write(uint8_t *row, size_t x, size_t format, uint32_t color) {
    switch (malum_bpp(format)) {
    case 1:
        row[x] = color >> 24;
        return;
    case 2:
        row[2 * x] = color >> 16;
        row[2 * x + 1] = color >> 24;
        return;
    case 8: {
        const bool xr = format == 552 || format == 553;
        const uint32_t packed = xr ? color : malum_swap_rb(color);
        uint16_t v[4];
        for (unsigned i = 0; i < 4; i++) {
            const uint8_t c = packed >> (8 * i);
            v[i] = xr ? malum_byte_xr(c) << 6 : format == 115 ? malum_byte_half(c) : c * 257;
        }
        memcpy(row + 8 * x, v, sizeof v);
        return;
    }
    default:
        break;
    }
    uint32_t word = color;
    if (format == 70 || format == 71) word = malum_swap_rb(color);
    if (format == 90 || format == 94) {
        const uint32_t packed = format == 90 ? malum_swap_rb(color) : color;
        word = (((packed >> 24) * 3u + 127u) / 255u) << 30;
        for (unsigned i = 0; i < 3; ++i) {
            const unsigned v = (packed >> (8 * i)) & 255;
            word |= ((v * 1023u + 127u) / 255u) << (10 * i);
        }
    }
    if (format == 550 || format == 551 || format == 554 || format == 555) {
        word = malum_byte_xr(color) | (malum_byte_xr(color >> 8) << 10) | (malum_byte_xr(color >> 16) << 20);
        if (format < 552 && !(color >> 24)) word = 0;
    }
    memcpy(row + 4 * x, &word, sizeof word);
}

// Two disjoint 16-bit lanes hold the two weighted sums. Truncate each
// weight independently to eight fractional bits before accumulating it.
static inline uint32_t malum_bilerp(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t x, uint32_t y) {
    const uint32_t pixels[] = {a, b, c, d};
    const uint32_t mask = 0x00ff00ff;
    uint32_t br = 0x00800080, ga = 0x00800080;
    for (unsigned i = 0; i < 4; i++) {
        const unsigned weight = ((i & 1 ? x : 256 - x) * (i & 2 ? y : 256 - y)) >> 8;
        br += (pixels[i] & mask) * weight;
        ga += ((pixels[i] >> 8) & mask) * weight;
    }
    return ((br >> 8) & mask) | (ga & ~mask);
}
