#include "display_edid.hpp"
#include <cassert>
#include <cstring>
#include <utility>

static void checksum(uint8_t *block) {
    block[127] = 0;
    for (unsigned i = 0; i < 127; ++i) block[127] -= block[i];
}

// The name and the serial number as text.
static void identity() {
    using namespace malum::mbox;
    EdidMode mode{};
    uint8_t data[128] = {0, 255, 255, 255, 255, 255, 255, 0};
    data[35] = 0x20; // one mode, 640x480
    checksum(data);
    assert(parse_edid_full(data, sizeof data, mode) && !mode.serial_text[0]);

    std::memcpy(data + 54, "\0\0\0\xff\0SN 0042 \n   ", 18);
    std::memcpy(data + 72, "\0\0\0\xfc\0Thirteen char", 18);
    std::memcpy(data + 90, "\0\0\0\xff\0second one\n  ", 18);
    checksum(data);
    assert(parse_edid_full(data, sizeof data, mode));
    assert(!std::strcmp(mode.serial_text, "SN 0042") && !std::strcmp(mode.monitor_name, "Thirteen char"));
}

// What macOS keeps a display's settings under. A change of any of these numbers loses the settings of every user.
static void settings_key() {
    using namespace malum::mbox;
    const auto same = [](const ProductIdentity &i, const char *maker, uint32_t vendor, uint32_t product,
                         uint32_t serial, uint32_t week, uint32_t year) {
        return !std::strcmp(i.maker, maker) && i.vendor == vendor && i.product == product &&
               i.serial == serial && i.week == week && i.year == year;
    };
    EdidMode mode{};
    uint8_t data[128] = {0,    255,  255,  255,  255,  255,  255,  0, 0x04,
                         0x43, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12, 7, 30};
    data[35] = 0x20;
    checksum(data);
    assert(parse_edid_full(data, sizeof data, mode));
    assert(same(product_identity(&mode, data), "ABC", 0x0443, 0x1234, 0x12345678, 7, 2020));

    // Other modes, size, colours and names: the same display.
    data[36] = 0x40;
    data[21] = 60;
    data[24] = 0x0a;
    std::memcpy(data + 72, "\0\0\0\xfc\0Other name\n  ", 18);
    checksum(data);
    assert(parse_edid_full(data, sizeof data, mode));
    assert(same(product_identity(&mode, data), "ABC", 0x0443, 0x1234, 0x12345678, 7, 2020));

    // A TV without a serial number and with week 255, the year of the model.
    std::memset(data + 12, 0, 4);
    data[16] = 255;
    data[17] = 17;
    checksum(data);
    assert(parse_edid_full(data, sizeof data, mode));
    assert(same(product_identity(&mode, data), "ABC", 0x0443, 0x1234, 1, 255, 2007));

    // Without an EDID there is no vendor number to publish.
    assert(same(product_identity(nullptr, data), "RPI", 0, 0x2712, 1, 1, 2025));
    assert(same(product_identity(&mode, nullptr), "RPI", 0, 0x2712, 1, 1, 2025));
}

static bool is_srgb(const malum::mbox::PublishedColors &c) {
    // What main has always published: red, green, blue, white.
    static constexpr uint32_t kSrgb[8] = {41943, 21627, 19661, 39322, 9830, 3932, 20493, 21561};
    return c.srgb && !std::memcmp(c.xy, kSrgb, sizeof kSrgb);
}

// The colours macOS is told, with malum_edid_colors off and on.
static void colors() {
    using namespace malum::mbox;
    EdidMode mode{};
    uint8_t data[128] = {0, 255, 255, 255, 255, 255, 255, 0};
    data[35] = 0x20;
    checksum(data);
    assert(parse_edid_full(data, sizeof data, mode)); // no colours at all
    const auto published = [](const EdidMode *m, bool own) { return published_colors(m, own, false); };
    assert(is_srgb(published(&mode, false)) && is_srgb(published(&mode, true)));
    assert(is_srgb(published(nullptr, false)) && is_srgb(published(nullptr, true)));

    // Display P3: red .680 .320, green .265 .690, blue .150 .060, white .3127 .3290.
    const uint8_t p3[10] = {0x0f, 0x91, 0xae, 0x52, 0x43, 0xb0, 0x26, 0x0f, 0x50, 0x54};
    std::memcpy(data + 25, p3, sizeof p3);
    data[24] = 0x02;
    checksum(data);
    assert(parse_edid_full(data, sizeof data, mode) && edid_colors_ok(mode));
    assert(is_srgb(published(&mode, false)));
    // With HDR macOS gets the same colours, whatever the display reports.
    const uint32_t want[8] = {680, 320, 265, 690, 150, 60, 313, 329};
    for (const PublishedColors &c : {published(&mode, true), published_colors(&mode, true, true),
                                     published_colors(nullptr, false, true)}) {
        for (unsigned i = 0; i < 8; ++i)
            assert((c.xy[i] * 1000 + 32768) / 65536 == want[i]);
        assert(!c.srgb);
    }
    data[24] = 0x06;
    checksum(data);
    assert(parse_edid_full(data, sizeof data, mode) && published(&mode, true).srgb);

    for (unsigned at = 27; at < 35; ++at) { // one coordinate missing
        uint8_t other[128];
        std::memcpy(other, data, sizeof other);
        other[at] = 0;
        other[25] = other[26] = 0;
        checksum(other);
        assert(parse_edid_full(other, sizeof other, mode) && is_srgb(published(&mode, true)));
    }
    std::swap(data[27], data[29]); // red and green the wrong way round
    checksum(data);
    assert(parse_edid_full(data, sizeof data, mode) && is_srgb(published(&mode, true)));
}

// A third block with the size of the panel and two timings: one fits through the port.
static void display_id() {
    using namespace malum::mbox;
    EdidMode mode{};
    uint8_t data[384] = {0, 255, 255, 255, 255, 255, 255, 0};
    data[35] = 0x20; // 640x480
    data[126] = 2;
    checksum(data);
    data[128] = 2;
    data[129] = 3;
    checksum(data + 128);
    const uint8_t section[] = {
        0x70, 0x20, 58, 0, 0, 0x21, 0, 12, 0x4a, 0x24, 0x50, 0x0f, 0x00, 0x14, 0x70, 0x08, 0, 0, 0, 0, // size
        0x22, 0, 40,                                                                                   //
        0x05, 0xe1, 0x04, 0x00, 0x6f, 0x0d, 0x9f, 0x00, 0x2f, 0x80, 0x1f, 0x00,                        //
        0x9f, 0x05, 0x28, 0x00, 0x02, 0x00, 0x09, 0x00,                         // 3440x1440, 319.75 MHz
        0xff, 0xff, 0x0f, 0x80, 0xff, 0x13, 0x9f, 0x00, 0x2f, 0x80, 0x1f, 0x00, //
        0x6f, 0x08, 0x28, 0x00, 0x02, 0x00, 0x09, 0x00,                         // 5120x2160, 1048 MHz
    };
    std::memcpy(data + 256, section, sizeof section);
    checksum(data + 256);
    const auto wide = [&] {
        const EdidTiming *found = nullptr;
        for (unsigned i = 0; i < mode.timing_count; ++i) {
            assert(mode.timings[i].width != 5120);
            if (mode.timings[i].width == 3440) found = &mode.timings[i];
        }
        return found;
    };
    assert(parse_edid_full(data, sizeof data, mode));
    assert(mode.native_w == 5120 && mode.native_h == 2160 && mode.width == 3440);
    const auto *t = wide();
    assert(t && t->height == 1440 && t->pclk_hz == 319750000 && t->refresh_mhz == 59972);
    assert(t->h_blank == 160 && t->h_fp == 48 && t->h_sw == 32 && t->v_blank == 41 && t->v_fp == 3 &&
           t->v_sw == 10 && t->flags == (kEdidFlagHasDtd | kEdidFlagHPos));

    // Not given, or damaged.
    assert(parse_edid_full(data, 256, mode) && !mode.native_w && !wide());
    data[300] ^= 1;
    assert(parse_edid_full(data, sizeof data, mode) && !mode.native_w && !wide());
}

int main() {
    identity();
    settings_key();
    colors();
    display_id();
    using namespace malum::mbox;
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
