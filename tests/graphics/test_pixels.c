#include <assert.h>
#include <stdio.h>
#include "pixels.h"

static void half_components(void) {
    for (unsigned h = 0; h <= 0xffff; h++) {
        __fp16 value;
        const uint16_t bits = h;
        memcpy(&value, &bits, sizeof value);
        const uint32_t expected = h >= 0x8000 ? 0 : h >= 0x3c00 ? 255 :
                                  (uint32_t)((float)value * 255.f + .5f);
        assert(malum_half_byte(bits) == expected);
    }
    for (unsigned i = 0; i <= 255; i++) {
        const uint16_t h = malum_byte_half(i);
        assert(malum_half_byte(h) == i);
        const float f = i * (1.f / 255.f);
        uint32_t bits;
        memcpy(&bits, &f, sizeof f);
        assert(h == (i ? (bits >> 13) - (112u << 10) : 0));
        assert(malum_xr_byte(malum_byte_xr(i)) == i);
    }
}

static void rows(void) {
    uint8_t bytes[36] = {0};
    uint8_t *row = bytes + 1; // deliberately unaligned
    const uint32_t color = 0xae12ff58;
    const unsigned formats[] = {70, 71, 80, 81, 110, 115, 552, 553};
    for (unsigned i = 0; i < sizeof formats / sizeof *formats; ++i) {
        const unsigned f = formats[i];
        malum_write(row, 2, f, color);
        assert(malum_read(row, 2, f) == color);
    }
    // Native Metal clears of red with two-thirds alpha.
    for (unsigned f = 90; f <= 94; f += 4) {
        malum_write(row, 1, f, 0xaaff0000u);
        uint32_t packed;
        memcpy(&packed, row + 4, sizeof packed);
        assert(packed == (f == 90 ? 0x800003ffu : 0xbff00000u));
        assert(malum_read(row, 1, f) == 0xaaff0000u);
    }
    malum_write(row, 1, 1, color);
    assert(malum_read(row, 1, 1) == 0xaeaeaeae);
    malum_write(row, 1, 30, color);
    assert(malum_read(row, 1, 30) == 0xae121212);
    const uint8_t alpha[] = {0, 174};
    malum_write(row, 0, 550, color);
    malum_write(row, 1, 550, color);
    assert(!malum_read_alpha(row, alpha, 0, 550));
    assert(malum_read_alpha(row, alpha, 1, 550) == color);
    assert(malum_read(row, 1, 550) == 0xff12ff58);
    malum_write(row, 0, 551, 0xff030303);
    assert(!malum_read(row, 0, 551));
    assert(malum_read(row, 0, 554) == 0xff030303);
    assert(malum_can_read(553) && !malum_can_read(562));
    assert(malum_bpp(501) == 2 && malum_bpp(500) == 1 && malum_bpp(123) == 16);
    assert(bytes[0] == 0 && bytes[35] == 0);
}

static void filtering(void) {
    const uint32_t colors[] = { 0x10203040, 0x44556677, 0x80e8ecfa, 0xffffffff };
    for (unsigned y = 0; y <= 256; y++) {
        for (unsigned x = 0; x <= 256; x++) {
            const unsigned weights[] = {
                (256 - x) * (256 - y) / 256, x * (256 - y) / 256,
                (256 - x) * y / 256, x * y / 256
            };
            uint32_t expected = 0;
            for (unsigned shift = 0; shift < 32; shift += 8) {
                unsigned sum = 128;
                for (unsigned i = 0; i < 4; i++) sum += ((colors[i] >> shift) & 255) * weights[i];
                expected |= (sum / 256) << shift;
            }
            assert(malum_bilerp(colors[0], colors[1], colors[2], colors[3], x, y) == expected);
        }
    }
}

int main(void) {
    half_components();
    rows();
    filtering();
    puts("PASS CPU pixel conversion, XR alpha planes, half values and bilinear rounding");
}
