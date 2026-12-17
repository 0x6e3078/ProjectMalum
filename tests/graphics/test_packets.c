// Exercise the exact freestanding encoder used by the Metal device.
#include <assert.h>
#include <stdio.h>
#include "renderer/packets.h"

static void viewport(void) {
    uint8_t bytes[V3D71_VIEWPORT_OFFSET_length];
    struct V3D71_VIEWPORT_OFFSET offset = {
        V3D71_VIEWPORT_OFFSET_header,
        .coarse_x = -1, .fine_x = 1.5f,
        .coarse_y = 2, .fine_y = 1.0f / 512,
    };
    V3D71_VIEWPORT_OFFSET_pack(NULL, bytes, &offset);
    const uint8_t expected[] = {108, 0x80, 1, 0xc0, 0xff, 1, 0, 0x80, 0};
    _Static_assert(sizeof(bytes) == sizeof(expected), "viewport packet length");
    assert(!memcmp(expected, bytes, sizeof(bytes)));
}

static void sampler(void) {
    struct V3D71_SAMPLER_STATE s = {
        .min_level_of_detail = 1.25f, .max_level_of_detail = 2.5f,
        .fixed_bias = -1.0f / 512, .border_color_word_3 = 0xffaabbcc,
    };
    uint8_t bytes[V3D71_SAMPLER_STATE_length];
    V3D71_SAMPLER_STATE_pack(NULL, bytes, &s);
    const uint8_t expected[24] = {
        0, 0x40, 1, 0x28, 0xff, 0xff, [20] = 0xcc, 0xbb, 0xaa, 0xff
    };
    _Static_assert(sizeof(bytes) == sizeof(expected), "sampler packet length");
    assert(!memcmp(expected, bytes, sizeof(bytes)));
}

int main(void) {
    assert(fui(-0.0f) == 0x80000000u);
    assert(util_bitpack_ufixed(-0.5f, 0, 11, 8) == 0);
    for (unsigned first = 0; first < 64; first++) {
        uint64_t expected = 0;
        for (unsigned last = first; last < 64; last++) {
            expected |= UINT64_C(1) << last;
            assert(util_bitpack_uint(UINT64_MAX, first, last) == expected);
            assert(util_bitpack_sint(-1, first, last) == expected);
        }
    }
    viewport();
    sampler();
    puts("PASS Metal packet fields, viewport and sampler bytes");
}
