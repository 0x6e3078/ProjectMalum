// SPDX-License-Identifier: MIT
#pragma once
#include "display_modes.hpp"

namespace malum::rk3588_hdmi {

// CTA-861 VIC 16, in pixels, lines, millihertz and Hz. The only timing we emit or advertise.
inline constexpr uint8_t kVic = 16;
inline constexpr display::modes::TimingEntry kMode{display::modes::kTimingIdBase,
                                                   1920,
                                                   1080,
                                                   60000,
                                                   280,
                                                   88,
                                                   44,
                                                   45,
                                                   4,
                                                   5,
                                                   148500000,
                                                   true,
                                                   true,
                                                   true,
                                                   true};
inline constexpr uint32_t kBankBytes = 8u << 20;
inline constexpr uint64_t kFrameNs =
    uint64_t(kMode.width + kMode.h_blank) * (kMode.height + kMode.v_blank) * 1000000000u / kMode.pclk_hz;
inline constexpr uint32_t kStride = kMode.width * 4;
inline constexpr uint32_t kFrameBytes = kStride * kMode.height;
inline constexpr uint32_t kSide = 128;
inline constexpr uint32_t kPointerOffset = kBankBytes - 4 * kSide * kSide;
static_assert(kFrameBytes <= kPointerOffset);

inline bool detailed(const uint8_t *d) noexcept {
    display::modes::TimingEntry t{};
    return display::modes::parse_dtd(d, t) && t.width == kMode.width && t.height == kMode.height &&
           t.h_blank == kMode.h_blank && t.v_blank == kMode.v_blank && t.h_fp == kMode.h_fp &&
           t.v_fp == kMode.v_fp && t.h_sw == kMode.h_sw && t.v_sw == kMode.v_sw &&
           t.pclk_hz == kMode.pclk_hz && t.h_positive && t.v_positive;
}

enum class Edid { advertised, absent, invalid, timeout, nack, disconnected, limit };

inline Edid parse_block(const uint8_t (&block)[128], bool base) noexcept {
    unsigned sum = 0;
    for (auto v : block)
        sum += v;
    if (sum & 255) return Edid::invalid;
    unsigned start = 54;
    bool match = false;
    if (base) {
        constexpr uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0};
        for (unsigned i = 0; i < 8; i++)
            if (block[i] != header[i]) return Edid::invalid;
    } else {
        if (block[0] != 2 || !block[2]) return Edid::absent;
        start = block[2];
        if (start < 4 || start > 127) return Edid::invalid;
        if (block[1] >= 3) {
            for (unsigned i = 4; i < start;) {
                const unsigned tag = block[i] >> 5, len = block[i] & 31;
                if (++i + len > start) return Edid::invalid;
                if (tag == 2)
                    for (unsigned j = i; j < i + len; j++)
                        match |= (block[j] & 127) == kVic;
                i += len;
            }
        }
    }
    for (unsigned i = start; i + 18 <= 127; i += 18)
        match |= detailed(block + i);
    return match ? Edid::advertised : Edid::absent;
}

// Only the second bank has a gray ramp. Seeing it confirms the address change.
inline void pattern(uint32_t *out, bool ramp) noexcept {
    constexpr uint32_t bars[] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0};
    for (unsigned y = 0; y < kMode.height; ++y)
        for (unsigned x = 0; x < kMode.width; ++x)
            *out++ = 0xff000000u | (ramp && y + 16 >= kMode.height ? 255 * x / (kMode.width - 1) * 0x10101
                                                                   : bars[8 * x / kMode.width]);
}
} // namespace malum::rk3588_hdmi
