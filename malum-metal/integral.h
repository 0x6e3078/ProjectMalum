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
