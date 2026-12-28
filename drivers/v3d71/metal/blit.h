#pragma once
#include "pixels.h"

typedef struct {
    uint8_t *base;
    size_t pitch, length, width, height, format;
} MalumBitmap;

typedef struct {
    const uint8_t *base;
    size_t pitch, length;
} MalumCoverage;

typedef struct {
    size_t x, y, width, height;
} MalumLayer;
typedef struct {
    size_t left, top, right, bottom;
} MalumClip;

static inline bool malum_bitmap_bounds(MalumBitmap *b) {
    const size_t bytes = malum_bpp(b->format);
    if (!b->base || !b->pitch || bytes > 8) return false;
    const size_t columns = b->pitch / bytes, rows = b->length / b->pitch;
    if (b->width > columns) b->width = columns;
    if (b->height > rows) b->height = rows;
    return b->width && b->height;
}

static inline const uint8_t *malum_coverage_row(MalumCoverage a, size_t y, size_t end) {
    if (!a.base || end > a.length || (y && a.pitch > (a.length - end) / y)) return NULL;
    return a.base + y * a.pitch;
}

// Premultiplied source-over. The compositor uses a denominator of 256
// for partial opacity. Keep fully transparent and opaque pixels exact.
static inline uint32_t malum_over(uint32_t src, uint32_t dst) {
    const unsigned opacity = src >> 24;
    if (!opacity) return dst;
    if (opacity == 255) return src;
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        const unsigned background = ((dst >> shift) & 255) * (255 - opacity);
        const unsigned sum = ((src >> shift) & 255) + (background >> 8);
        result |= (sum > 255 ? 255u : sum) << shift;
    }
    return result;
}

typedef struct {
    size_t first, second;
    unsigned fraction;
} MalumSample;

// Pixel centers in 16.16 fixed point. Only the upper eight fractional
// bits participate in the bilinear filter.
static inline MalumSample malum_sample_pair(uint64_t center, size_t limit) {
    const uint64_t fixed = center < 32768 ? 0 : center - 32768;
    const size_t first = fixed >> 16;
    if (first >= limit) return (MalumSample){limit - 1, limit - 1, 0};
    // Keep the fraction at the right/bottom edge even when both taps
    // use the same texel. Each product is rounded independently.
    const size_t second = first + 1 < limit ? first + 1 : first;
    return (MalumSample){first, second, (unsigned)(fixed >> 8) & 255};
}

typedef struct {
    const uint8_t *top, *bottom, *a, *b;
    unsigned weight;
    size_t width, format;
} MalumRows;

static inline MalumRows malum_rows(MalumBitmap src, MalumCoverage alpha, uint64_t center, size_t required) {
    MalumSample y = malum_sample_pair(center, src.height);
    return (MalumRows){src.base + src.pitch * y.first,
                       src.base + src.pitch * y.second,
                       malum_coverage_row(alpha, y.first, required),
                       malum_coverage_row(alpha, y.second, required),
                       y.fraction,
                       src.width,
                       src.format};
}

static inline uint32_t malum_filter(MalumRows rows, uint64_t center) {
    MalumSample x = malum_sample_pair(center, rows.width);
    return malum_bilerp(malum_read_alpha(rows.top, rows.a, x.first, rows.format),
                        malum_read_alpha(rows.top, rows.a, x.second, rows.format),
                        malum_read_alpha(rows.bottom, rows.b, x.first, rows.format),
                        malum_read_alpha(rows.bottom, rows.b, x.second, rows.format), x.fraction,
                        rows.weight);
}

// RGB diagnostic output samples the same centers and alpha plane as the
// desktop blit. The caller validates the source and supplies 3 bytes/pixel.
static inline void malum_rgb_row(uint8_t *output, MalumBitmap src, MalumCoverage alpha, size_t width,
                                 size_t height, size_t row) {
    const uint64_t dx = (src.width << 16) / width;
    const uint64_t dy = (src.height << 16) / height;
    const MalumRows rows = malum_rows(src, alpha, row * dy + dy / 2, src.width);
    const bool direct = width == src.width && height == src.height;
    for (size_t x = 0; x < width; ++x) {
        uint32_t pixel =
            direct ? malum_read_alpha(rows.top, rows.a, x, src.format) : malum_filter(rows, x * dx + dx / 2);
        output[3 * x] = pixel >> 16;
        output[3 * x + 1] = pixel >> 8;
        output[3 * x + 2] = pixel;
    }
}

// Unlike a source blit, a fill may touch the final partial row when
// the entire requested span exists. Clip against both pitch and length.
static inline void malum_fill(MalumBitmap dst, MalumLayer area, uint32_t value, bool blend) {
    if (!dst.base || !dst.pitch || !area.width || !area.height || (blend && !(value >> 24))) return;
    const size_t unit = malum_bpp(dst.format);
    if (unit > 8) return;
    size_t columns = dst.pitch / unit;
    if (columns > dst.width) columns = dst.width;
    if (area.x >= columns || area.y >= dst.height) return;
    if (area.width > columns - area.x) area.width = columns - area.x;
    const size_t right = area.x + area.width, extent = right * unit;
    if (extent > dst.length) return;
    size_t rows = (dst.length - extent) / dst.pitch + 1;
    if (rows > dst.height) rows = dst.height;
    if (rows <= area.y) return;
    if (area.height > rows - area.y) area.height = rows - area.y;
    const bool composite = blend && (value >> 24) != 255;
    for (size_t y = 0; y < area.height; ++y) {
        uint8_t *row = dst.base + (area.y + y) * dst.pitch;
        for (size_t x = area.x; x < right; ++x) {
            uint32_t pixel = composite ? malum_over(value, malum_read(row, x, dst.format)) : value;
            malum_write(row, x, dst.format, pixel);
        }
    }
}

static inline void malum_blit(MalumBitmap dst, MalumBitmap src, MalumCoverage alpha, MalumLayer layer,
                              MalumClip clip, bool blend) {
    if (!malum_bitmap_bounds(&dst) || !malum_bitmap_bounds(&src)) return;
    if (layer.x >= dst.width || layer.y >= dst.height || !layer.width || !layer.height) return;
    if (layer.width > (size_t)-1 - layer.x || layer.height > (size_t)-1 - layer.y) return;
    const size_t x = clip.left > layer.x ? clip.left : layer.x;
    const size_t y = clip.top > layer.y ? clip.top : layer.y;
    size_t end = layer.x + layer.width, bottom = layer.y + layer.height;
    if (end > clip.right) end = clip.right;
    if (end > dst.width) end = dst.width;
    if (bottom > clip.bottom) bottom = clip.bottom;
    if (bottom > dst.height) bottom = dst.height;
    if (end <= x || bottom <= y) return;

    const bool direct = src.width == layer.width && src.height == layer.height;
    const bool copy =
        direct && !blend && !alpha.base && dst.format == 80 && (src.format == 80 || src.format == 81);
    const uint64_t du = (src.width << 16) / layer.width;
    const uint64_t dv = (src.height << 16) / layer.height;
    const uint64_t origin = (x - layer.x) * du + du / 2;
    uint64_t v = (y - layer.y) * dv + dv / 2;
    for (size_t row = y; row < bottom; ++row, v += dv) {
        uint8_t *output = dst.base + dst.pitch * row;
        const size_t required = direct ? end - layer.x : src.width;
        const MalumRows rows = malum_rows(src, alpha, v, required);
        if (copy) {
            memcpy(output + 4 * x, rows.top + 4 * (x - layer.x), 4 * (end - x));
            continue;
        }
        uint64_t u = origin;
        for (size_t column = x; column < end; ++column, u += du) {
            uint32_t color = direct ? malum_read_alpha(rows.top, rows.a, column - layer.x, src.format)
                                    : malum_filter(rows, u);
            if (blend) {
                if (!(color >> 24)) continue;
                if ((color >> 24) != 255) color = malum_over(color, malum_read(output, column, dst.format));
            }
            malum_write(output, column, dst.format, color);
        }
    }
}
