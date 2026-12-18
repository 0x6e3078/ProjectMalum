#include "display_edid.hpp"
#include <cassert>

static void checksum(uint8_t *block) {
    block[127] = 0;
    for (unsigned i = 0; i < 127; ++i) block[127] -= block[i];
}

int main() {
    using namespace ravyn::mbox;
    EdidMode mode{};
    uint8_t data[256] = {0, 255, 255, 255, 255, 255, 255, 0};
    data[126] = 1;
    checksum(data);
    auto *cea = data + 128;
    cea[0] = 2;
    cea[1] = 3;
    cea[2] = 6;
    cea[4] = 0x41; // One short video descriptor, 1080p60.
    cea[5] = 16;
    checksum(cea);
    assert(parse_edid_full(data, sizeof data, mode));
    assert(mode.valid && mode.width == 1920 && mode.height == 1080 && mode.refresh_mhz == 60000);
    assert(mode.timing_count == 1 && mode.timings[0].pclk_hz == 148500000);
    assert(!parse_edid_full(data, 127, mode) && !mode.valid);
    assert(!parse_edid_full(data, 255, mode));
    data[126] = 0;
    checksum(data);
    assert(!parse_edid_full(data, sizeof data, mode));
    data[126] = 1;
    checksum(data);
    cea[127] ^= 1;
    assert(!parse_edid_full(data, sizeof data, mode));
    cea[4] = 0x43;
    checksum(cea);
    assert(!parse_edid_full(data, sizeof data, mode));
    data[35] = 0x20;
    checksum(data);
    assert(parse_edid_full(data, sizeof data, mode) && mode.width == 640 && mode.height == 480);
    // CTA-861 SVDs 129..192 carry the native bit: 0x90 is native VIC 16 (1080p60).
    cea[4] = 0x41;
    cea[5] = 0x90;
    checksum(cea);
    assert(parse_edid_full(data, sizeof data, mode));
    bool found_1080p = false;
    for (unsigned i = 0; i < mode.timing_count; ++i)
        found_1080p |= mode.timings[i].width == 1920 && mode.timings[i].height == 1080 &&
                       mode.timings[i].vic == 16;
    assert(found_1080p);
    // SVDs 193..253 are extended VICs, not native ones: 217 must not alias VIC 89 (2560x1080@50).
    cea[5] = 217;
    checksum(cea);
    assert(parse_edid_full(data, sizeof data, mode));
    for (unsigned i = 0; i < mode.timing_count; ++i)
        assert(mode.timings[i].width != 2560 && mode.timings[i].vic != 89);
    data[0] = 1;
    checksum(data);
    assert(!parse_edid_full(data, sizeof data, mode));
}
