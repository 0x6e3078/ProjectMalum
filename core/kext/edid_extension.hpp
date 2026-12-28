// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

namespace edid {

inline constexpr unsigned block_size = 128;
inline constexpr unsigned max_blocks = 4;

// Number of blocks a display offers, the first one included. HDMI displays with
// more than one extension may still announce one, for old readers, and give the
// real number at the start of that extension (HDMI Forum override block).
// A null extension is one that could not be read.
[[nodiscard]] constexpr unsigned block_count(const uint8_t *base, const uint8_t *extension) noexcept {
    unsigned extensions = base[126];
    if (extensions && extension && extension[0] == 0x02 && extension[2] >= 7 && (extension[4] >> 5) == 7 &&
        (extension[4] & 31) >= 2 && extension[5] == 0x78 && extension[6])
        extensions = extension[6];
    return extensions < max_blocks ? extensions + 1 : max_blocks;
}

struct ExtensionTiming {
    uint32_t clock_khz;
    uint16_t width, h_blank, h_front, h_sync;
    uint16_t height, v_blank, v_front, v_sync;
    bool h_positive, v_positive, preferred;
};

struct NativeSize {
    uint16_t width, height;
};

// Reads a DisplayID extension: the native size of the panel, if it is given, and
// every progressive detailed timing. The caller has verified the checksum.
constexpr void read_display_id(const uint8_t *block, NativeSize &native, auto &&timing) noexcept {
    if (block[0] != 0x70) return;
    const auto pair = [](const uint8_t *p) { return static_cast<uint16_t>(p[0] | p[1] << 8); };
    const bool second = block[1] >= 0x20; // DisplayID 2 has other tags for the same content.
    const unsigned size_tag = second ? 0x21 : 0x01;
    const unsigned timing_tag = second ? 0x22 : 0x03;
    const unsigned end = block[2] <= 121 ? 5u + block[2] : 126u;

    for (unsigned at = 5; at + 3 <= end;) {
        const unsigned tag = block[at], length = block[at + 2];
        const uint8_t *data = block + at + 3;
        at += 3 + length;
        if ((!tag && !length) || at > end) return;
        if (tag == size_tag && length >= 8 && pair(data + 4) && pair(data + 6))
            native = {pair(data + 4), pair(data + 6)};
        if (tag != timing_tag) continue;
        for (unsigned i = 0; i + 20 <= length; i += 20) {
            const uint8_t *p = data + i;
            if (p[3] & 0x10) // interlaced
                continue;
            const uint32_t clock = (p[0] | p[1] << 8 | p[2] << 16) + 1u;
            const auto count = [&](unsigned k) { return static_cast<uint16_t>(pair(p + k) + 1); };
            const auto porch = [&](unsigned k) { return static_cast<uint16_t>((pair(p + k) & 0x7fff) + 1); };
            timing(ExtensionTiming{second ? clock : clock * 10, count(4), count(6), porch(8), count(10),
                                   count(12), count(14), porch(16), count(18), (p[9] & 0x80) != 0,
                                   (p[17] & 0x80) != 0, (p[3] & 0x80) != 0});
        }
    }
}

} // namespace edid
