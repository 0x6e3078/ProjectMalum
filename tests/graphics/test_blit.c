#include "blit.h"
#include <assert.h>
#include <stdio.h>

static void opacity(void) {
    for (unsigned a = 0; a <= 255; ++a) {
        for (unsigned fg = 0; fg <= 255; ++fg) {
            for (unsigned bg = 0; bg <= 255; ++bg) {
                unsigned v = a ? fg + bg * (255 - a) / 256 : bg;
                if (v > 255) v = 255;
                unsigned alpha = a ? a + bg * (255 - a) / 256 : bg;
                const uint32_t src = (a << 24) | (fg * 0x10101);
                assert(malum_over(src, bg * 0x1010101u) == ((alpha << 24) | v * 0x10101));
            }
        }
    }
}

static void edges(void) {
    uint8_t bytes[64], source[32];
    memset(bytes, 33, sizeof bytes);
    memset(source, 255, sizeof source);
    MalumBitmap dst = {bytes + 1, 13, 39, 3, 5, 80}, src = {source + 1, 4, 4, 1, 1, 80};
    const MalumCoverage none = {0};
    MalumClip clip = {1, 1, 3, 5};
    malum_blit(dst, src, none, (MalumLayer){0, 0, 3, 3}, clip, false);
    assert(bytes[0] == 33 && bytes[17] == 33 && bytes[18] == 255);
    assert(bytes[39] == 33 && bytes[40] == 33);
    // With four equal samples, truncating each weight before summation
    // can still lose two units at the bottom right corner of an upscale.
    const MalumSample edge = malum_sample_pair(2 * (65536 / 3) + 65536 / 6, 1);
    assert(!edge.first && !edge.second && edge.fraction == 85);
    assert(bytes[35] == 253);
    src.length = 3;
    memset(bytes, 11, sizeof bytes);
    malum_blit(dst, src, none, (MalumLayer){1, 1, 1, 1}, clip, false);
    for (unsigned i = 0; i < sizeof bytes; ++i) assert(bytes[i] == 11);
    src.length = 4;
    malum_blit(dst, src, none, (MalumLayer){1, 1, 1, 1}, clip, false);
    for (unsigned i = 0; i < sizeof bytes; ++i)
        assert(bytes[i] == (i >= 18 && i <= 21 ? 255 : 11));
    const MalumCoverage alpha = {source, 4, 7};
    assert(malum_coverage_row(alpha, 1, 3) == source + 4);
    assert(!malum_coverage_row(alpha, 1, 4));
    assert(!malum_coverage_row(alpha, (size_t)-1, 3));
}

static void fill_and_sample(void) {
    uint8_t pixels[48] = {0};
    MalumBitmap dst = {pixels, 16, 24, 4, 3, 80};
    malum_fill(dst, (MalumLayer){1, 0, 1, 3}, 0xff123456, false);
    assert(malum_read(pixels, 1, 80) == 0xff123456);
    assert(malum_read(pixels + 16, 1, 80) == 0xff123456);
    assert(!malum_read(pixels + 32, 1, 80));
    malum_fill(dst, (MalumLayer){2, 0, SIZE_MAX, SIZE_MAX}, 0x80404040, true);
    assert(malum_read(pixels, 3, 80) == 0x80404040);
    assert(!malum_read(pixels + 16, 2, 80));
    uint8_t rgb[12];
    malum_rgb_row(rgb, dst, (MalumCoverage){0}, 4, 3, 0);
    assert(rgb[3] == 0x12 && rgb[4] == 0x34 && rgb[5] == 0x56);
    dst.length = sizeof pixels;
    malum_fill(dst, (MalumLayer){0, 0, 4, 3}, 0xffffffff, false);
    malum_rgb_row(rgb, dst, (MalumCoverage){0}, 3, 2, 1);
    uint8_t scaled[24] = {0};
    MalumBitmap image = {scaled, 12, 24, 3, 2, 80};
    malum_blit(image, dst, (MalumCoverage){0}, (MalumLayer){0,0,3,2}, (MalumClip){0,0,3,2}, false);
    for (unsigned x = 0; x < 3; ++x) assert(rgb[3*x] == scaled[12+4*x+2]);
}

int main(void) {
    fill_and_sample();
    edges();
    opacity();
    puts("PASS clipped blits, bilinear edge weights and all premultiplied channel combinations");
}
