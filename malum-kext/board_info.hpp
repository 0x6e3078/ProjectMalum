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

} // namespace ravyn::board
