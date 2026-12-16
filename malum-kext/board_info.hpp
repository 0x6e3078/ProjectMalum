#pragma once

#include <stdint.h>

namespace ravyn::board {

/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 * The BCM2712 D0 pin controller has fewer registers (0x20 bytes vs 0x30 on C0). Use the
 * model and PCB revision fields of the firmware board revision, independent of RAM size. */
constexpr bool is_bcm2712_d0(uint32_t revision) noexcept {
    switch ((revision >> 4) & 255u) {
    case 0x17u:
        return (revision & 15u) != 0u; // Pi 5 rev 1.1 and later
    case 0x18u:                        // CM5
    case 0x19u:                        // Pi 500 / Pi 500+
    case 0x1au:
        return true; // CM5 Lite
    default:
        return false;
    }
}

/* Raspberry Pi firmware wiki, Mailbox property interface. Unknown tags can be
 * ignored even on a successful call. Later formats may return a longer length. */
constexpr bool has_reply(uint32_t code, uint32_t bytes) noexcept {
    return (code & 0x80000000u) && (code & 0x7fffffffu) >= bytes;
}

/* Raspberry Pi firmware wiki, Mailbox property interface: replies echo the
 * tag and value-buffer size; bit 31 marks the response length. Future firmware
 * may return a longer value than requested (has_reply checks the minimum). */
constexpr bool tag_reply(uint32_t code, uint32_t bytes, uint32_t tag, uint32_t echo_tag, uint32_t size,
                         uint32_t echo_size) noexcept {
    return has_reply(code, bytes) && echo_tag == tag && echo_size == size;
}

/* Pi 5 firmware 1793277666 returns zero in the first word of measured
 * ARM/V3D replies. Other id/value tags still have to echo their id. */
constexpr bool id_reply(uint32_t code, uint32_t id, uint32_t echo, bool measured) noexcept {
    return has_reply(code, 8u) && (echo == id || (measured && echo == 0));
}

/* Linux drivers/rtc/rtc-rpi.c consumes word 1. Pi 5 firmware 1793277666
 * fills it but reports four bytes and returns zero in word 0. */
constexpr bool rtc_reply(uint32_t code, uint32_t reg, uint32_t echo) noexcept {
    if (code == 0x80000004u) return echo == 0;
    return id_reply(code, reg, echo, false);
}

/* GET_BOARD_SERIAL returns a little-endian u64. Preserve all 16 hex digits. */
inline bool format_serial(uint32_t lo, uint32_t hi, char (&out)[17]) noexcept {
    if (!(lo | hi)) return false;
    uint64_t serial = (static_cast<uint64_t>(hi) << 32) | lo;
    out[16] = 0;
    for (unsigned i = 16; i; --i) {
        out[i - 1] = "0123456789abcdef"[serial & 15u];
        serial >>= 4;
    }
    return true;
}

/* raspberrypi/utils vcgencmd(1), get_throttled. Bits 0..3 describe now,
 * 16..19 report history. Keep local history across firmware clears. */
struct Throttle {
    uint32_t raw;
    uint32_t sticky;

    // One transition per condition, even when both bits rise in the same poll.
    uint32_t update(uint32_t sample) noexcept {
        const uint32_t seen = (sample | (sample >> 16)) & 15u;
        const uint32_t changed = ((raw ^ sample) & 15u) | (seen & ~sticky);
        sticky |= seen;
        raw = sample;
        return changed;
    }
};

struct Reading {
    uint32_t value;
    bool published;
    constexpr bool changed(uint32_t next) const noexcept { return !published || value != next; }
};

} // namespace ravyn::board
