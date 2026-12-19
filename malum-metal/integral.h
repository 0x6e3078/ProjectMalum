#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// The integral image has a zero border on the top and left. Keep the
// horizontal sum in source order. Each vector lane is a separate channel.
typedef float MalumRGBA __attribute__((ext_vector_type(4)));

static inline MalumRGBA malum_finite_half_pixel(const uint8_t *pixel) {
    typedef uint16_t Bits __attribute__((ext_vector_type(4)));
    typedef _Float16 Half __attribute__((ext_vector_type(4)));
    Bits bits;
    __builtin_memcpy(&bits, pixel, sizeof bits);
    // Drop NaNs and infinities before converting, including signaling NaNs.
    bits &= (Bits)((bits & 0x7c00u) != 0x7c00u);
    return __builtin_convertvector((Half)bits, MalumRGBA);
}

static inline MalumRGBA malum_bgra_pixel(const uint8_t *pixel) {
    typedef uint8_t Bytes __attribute__((ext_vector_type(4)));
    Bytes bytes;
    __builtin_memcpy(&bytes, pixel, sizeof bytes);
    return __builtin_convertvector(bytes.zyxw, MalumRGBA) * (1.0f / 255.0f);
}

static inline void malum_integral(float *out, const uint8_t *base, size_t length, size_t pitch, size_t width,
                                  size_t height, int half) {
    const size_t stride = (width + 1) * 4;
    const size_t bytes = half ? 8 : 4;
    memset(out, 0, stride * sizeof(*out));
    for (size_t y = 0; y < height; ++y) {
        size_t offset;
        const size_t count = base && !__builtin_mul_overflow(y, pitch, &offset) && offset < length
                                 ? (length - offset) / bytes
                                 : 0;
        const size_t valid = count < width ? count : width;
        float *row = out + (y + 1) * stride;
        MalumRGBA sum = {0};
        __builtin_memcpy(row, &sum, sizeof sum);
        for (size_t x = 0; x < width; ++x) {
            if (x < valid) {
                const uint8_t *pixel = base + offset + x * bytes;
                sum += half ? malum_finite_half_pixel(pixel) : malum_bgra_pixel(pixel);
            }
            float *cell = row + (x + 1) * 4;
            MalumRGBA above;
            __builtin_memcpy(&above, cell - stride, sizeof above);
            MalumRGBA value = above + sum;
            __builtin_memcpy(cell, &value, sizeof value);
        }
    }
}

// Cells [cy0, cy1] x [cx0, cx1] (inclusive, 0 <= cx0 <= cx1 <= width and
// 0 <= cy0 <= cy1 <= height) of malum_integral's table, bit for bit, in the
// same layout; no other cell is written. Every float operation is the one
// malum_integral does for these cells, in the same order: each row sum still
// starts at column 0 and each column sum at row 0. Rows above the window
// accumulate in place in its first row, and nothing right of cx1 or below
// cy1 is read or computed.
static inline void malum_integral_rect(float *out, const uint8_t *base, size_t length, size_t pitch,
                                       size_t width, size_t height, int half, size_t cx0, size_t cy0,
                                       size_t cx1, size_t cy1) {
    if (cx0 > cx1 || cy0 > cy1 || cx1 > width || cy1 > height) return;
    const size_t stride = (width + 1) * 4;
    const size_t bytes = half ? 8 : 4;
    // Cell row 0 is the zero border; the first window row starts from it.
    float *top = out + cy0 * stride;
    memset(top + cx0 * 4, 0, (cx1 - cx0 + 1) * 4 * sizeof(*out));
    // Pixel x adds to cell x + 1, so pixels before cx0 - 1 only add to the sum.
    const size_t lead = cx0 ? cx0 - 1 : 0;
    for (size_t y = 0; y < cy1; ++y) {
        size_t offset;
        const size_t count = base && !__builtin_mul_overflow(y, pitch, &offset) && offset < length
                                 ? (length - offset) / bytes
                                 : 0;
        const size_t valid = count < width ? count : width;
        // Source row y gives cell row y + 1. Up to row cy0 that is the window's
        // first row, updated in place from its previous value.
        float *row = y < cy0 ? top : out + (y + 1) * stride;
        const float *upper = y < cy0 ? top : row - stride;
        MalumRGBA sum = {0};
        if (cx0 == 0) __builtin_memcpy(row, &sum, sizeof sum);
        size_t x = 0;
        for (; x < lead; ++x) {
            if (x < valid) {
                const uint8_t *pixel = base + offset + x * bytes;
                sum += half ? malum_finite_half_pixel(pixel) : malum_bgra_pixel(pixel);
            }
        }
        for (; x < cx1; ++x) {
            if (x < valid) {
                const uint8_t *pixel = base + offset + x * bytes;
                sum += half ? malum_finite_half_pixel(pixel) : malum_bgra_pixel(pixel);
            }
            MalumRGBA above;
            __builtin_memcpy(&above, upper + (x + 1) * 4, sizeof above);
            MalumRGBA value = above + sum;
            __builtin_memcpy(row + (x + 1) * 4, &value, sizeof value);
        }
    }
}
