#include "integral.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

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

static uint64_t rng = 0x9e3779b97f4a7c15u;

static uint32_t next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

static size_t pick(size_t n) {
    return n ? next() % n : 0;
}

// malum_integral_rect against malum_integral: the window's cells bit for bit,
// every other cell untouched.
static void check_rect(int half) {
    static const uint16_t specials[] = {0x7c00, 0xfc00, 0x7e00, 0x7c01, 0xfe00, 0x0001, 0x8001,
                                        0x8000, 0x7bff, 0xfbff, 0x3c00, 0x03ff, 0x0000};
    size_t rects = 0;
    for (int round = 0; round < 300; ++round) {
        const size_t W = 1 + pick(round < 200 ? 24 : 300), H = 1 + pick(round < 200 ? 24 : 200);
        const size_t pixel = half ? 8 : 4, pitch = W * pixel + pick(3) * 4 + (round & 1 ? 2 : 0);
        const size_t cells = (W + 1) * (H + 1) * 4, total = H * pitch + 1;
        uint8_t *data = malloc(total);
        float *full = malloc(cells * sizeof(float)), *part = malloc(cells * sizeof(float));
        assert(data && full && part);
        for (size_t i = 0; i < total; ++i) data[i] = (uint8_t)next();
        if (half) {
            // Plenty of NaNs, infinities, subnormals, signed zeros and large values
            for (size_t i = 0; i + 1 < total; i += 2)
                if (!pick(4)) memcpy(data + i, &specials[pick(sizeof specials / sizeof *specials)], 2);
        }
        const size_t len = round % 5 == 0 ? pick(H * pitch + 1) : H * pitch;
        const uint8_t *base = round % 37 == 5 ? NULL : data + 1; // unaligned rows
        malum_integral(full, base, len, pitch, W, H, half);
        for (int k = 0; k < 24; ++k, ++rects) {
            size_t cx0 = pick(W + 1), cx1 = pick(W + 1), cy0 = pick(H + 1), cy1 = pick(H + 1);
            if (k == 0) cx0 = cy0 = 0, cx1 = W, cy1 = H;
            if (k == 1) cx0 = cx1 = W, cy0 = cy1 = H;
            if (k == 2) cx0 = cy0 = cx1 = cy1 = 0;
            if (k == 3) cx0 = 0, cy0 = H, cx1 = W, cy1 = H;
            if (cx0 > cx1) { size_t t = cx0; cx0 = cx1; cx1 = t; }
            if (cy0 > cy1) { size_t t = cy0; cy0 = cy1; cy1 = t; }
            memset(part, 0xa5, cells * sizeof(float));
            malum_integral_rect(part, base, len, pitch, W, H, half, cx0, cy0, cx1, cy1);
            for (size_t y = 0; y <= H; ++y)
                for (size_t x = 0; x <= W; ++x) {
                    const size_t at = (y * (W + 1) + x) * 4;
                    const int inside = x >= cx0 && x <= cx1 && y >= cy0 && y <= cy1;
                    uint8_t sentinel[16];
                    memset(sentinel, 0xa5, sizeof sentinel);
                    if (inside ? memcmp(part + at, full + at, 16) : memcmp(part + at, sentinel, 16)) {
                        fprintf(stderr, "half=%d %zux%zu len=%zu rect=[%zu,%zu..%zu,%zu] cell (%zu,%zu) %s\n", half,
                                W, H, len, cx0, cy0, cx1, cy1, x, y, inside ? "differs" : "was written");
                        abort();
                    }
                }
        }
        // An inverted or out-of-range window writes nothing.
        memset(part, 0xa5, cells * sizeof(float));
        malum_integral_rect(part, base, len, pitch, W, H, half, 1, 0, 0, H);
        malum_integral_rect(part, base, len, pitch, W, H, half, 0, 0, W + 1, H);
        malum_integral_rect(part, base, len, pitch, W, H, half, 0, 0, W, H + 1);
        for (size_t i = 0; i < cells * sizeof(float); ++i) assert(((uint8_t *)part)[i] == 0xa5);
        free(data);
        free(full);
        free(part);
    }
    printf("PASS %zu %s windows match the full table bit for bit\n", rects, half ? "half-float" : "BGRA8");
}

int main(void) {
    check_half();
    check_table(1);
    check_table(0);
    puts("PASS all half encodings and unaligned, padded, truncated integral images");
    check_rect(1);
    check_rect(0);
    return 0;
}
