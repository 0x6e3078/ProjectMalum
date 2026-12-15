#pragma once

#include <stdint.h>

namespace ravyn::board {

/* Raspberry Pi firmware wiki, Mailbox property interface. Unknown tags can be
 * ignored even on a successful call. Later formats may return a longer length. */
constexpr bool has_reply(uint32_t code, uint32_t bytes) noexcept {
    return (code & 0x80000000u) && (code & 0x7fffffffu) >= bytes;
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

} // namespace ravyn::board
