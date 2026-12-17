#include "integral.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

static void check_half(void) {
    for (unsigned i = 0; i < 65536; i += 4) {
        uint16_t values[4] = {i, i+1, i+2, i+3};
        MalumRGBA result = malum_finite_half_pixel((uint8_t *)values);
        for (unsigned j = 0; j < 4; ++j) {
            _Float16 half;
            memcpy(&half, &values[j], 2);
            float want = isfinite(half) ? (float)half : 0;
            assert(result[j] == want && signbit(result[j]) == signbit(want));
        }
    }
}

static void check_table(int half) {
    enum { W = 19, H = 23, cells = (W + 1) * (H + 1) * 4 };
    const size_t pixel = half ? 8 : 4, pitch = W * pixel + 3;
    uint8_t data[H * (8 * W + 3) + 1];
    float actual[cells], reference[cells];
    for (size_t i = 0; i < sizeof data; ++i) data[i] = (uint8_t)(i * 197 + i / 3);
    for (size_t len = 0; len <= H * pitch; len += 7) {
        memset(reference, 0, sizeof reference);
        memset(actual, 0xff, sizeof actual);
        for (size_t y = 0; y < H; ++y) {
            for (int c = 0; c < 4; ++c) {
                float sum = 0;
                for (size_t x = 0; x < W; ++x) {
                    const size_t offset = y * pitch + x * pixel;
                    if (offset + pixel <= len) {
                        const uint8_t *src = data + 1 + offset;
                        if (half) {
                            _Float16 v;
                            memcpy(&v, src + c * 2, 2);
                            if (isfinite(v)) sum += (float)v;
                        } else {
                            const float scaled = src[c == 3 ? 3 : 2-c] * (1.f / 255.f);
                            sum += scaled;
                        }
                    }
                    size_t above = (y * (W+1) + x+1) * 4 + c;
                    reference[above + 4*(W+1)] = reference[above] + sum;
                }
            }
        }
        malum_integral(actual, data + 1, len, pitch, W, H, half);
        for (size_t j=0; j<cells; j++) if (reference[j] != actual[j]) {
            fprintf(stderr, "half=%d len=%zu index=%zu expected=%a got=%a\n",half,len,j,reference[j],actual[j]);
            break;
        }
        assert(!memcmp(reference, actual, sizeof actual));
    }
}

int main(void) {
    check_half();
    check_table(1);
    check_table(0);
    puts("PASS all half encodings and unaligned, padded, truncated integral images");
    return 0;
}
