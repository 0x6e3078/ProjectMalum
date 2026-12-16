#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "cyw43455_control.hpp"
#include "wifi_board_fdt.hpp"

namespace ravyn::wifi_native {

inline constexpr uint32_t kNvramCapacity = 4096u;

// Pack the Raspberry Pi single-board NVRAM format required by the chip's boot ROM.
// Replace the template MAC with the board address and preserve ordered calibration entries.
[[clang::minsize]] inline uint32_t pack_nvram(uint8_t *out, uint32_t cap, const uint8_t *input,
                                              uint32_t length, const uint8_t (&mac)[6]) noexcept {
    if (!out || !input || !wifi_mac_valid(mac) || cap < 8 || cap > kNvramCapacity || length > kNvramCapacity)
        return 0;
    constexpr char key[] = "macaddr=";
    constexpr char hex[] = "0123456789abcdef";
    uint32_t cursor = 0, used = 0;
    bool replaced = false;
    while (cursor < length) {
        while (cursor < length && (input[cursor] == ' ' || input[cursor] == '\t'))
            ++cursor;
        const uint32_t start = cursor;
        while (cursor < length && input[cursor] != '\n' && input[cursor] != '\r' && input[cursor] != '#') {
            if (input[cursor] < ' ' || input[cursor] > '~') return 0;
            ++cursor;
        }
        const uint32_t end = cursor;
        if (cursor < length && input[cursor] == '#') {
            while (cursor < length && input[cursor] != '\r' && input[cursor] != '\n')
                ++cursor;
        }
        while (cursor < length && (input[cursor] == '\r' || input[cursor] == '\n'))
            ++cursor;
        if (start == end) continue;

        uint32_t equals = start;
        while (equals < end && input[equals] != '=') {
            if (input[equals] == ' ') return 0;
            ++equals;
        }
        if (equals == start || equals == end) return 0;
        bool is_mac = equals - start == sizeof(key) - 2u;
        for (unsigned i = 0; is_mac && i < sizeof(key) - 1u; ++i)
            is_mac = input[start + i] == key[i];
        if (is_mac) {
            if (replaced || cap - used < sizeof(key) + 17u) return 0;
            for (unsigned i = 0; i < sizeof(key) - 1; ++i)
                out[used++] = key[i];
            for (unsigned i = 0; i < 6; ++i) {
                if (i) out[used++] = ':';
                out[used++] = hex[mac[i] >> 4];
                out[used++] = hex[mac[i] & 15u];
            }
            replaced = true;
        } else {
            if (cap - used <= end - start) return 0;
            for (uint32_t i = start; i < end; ++i)
                out[used++] = input[i];
        }
        out[used++] = 0;
    }
    const uint32_t aligned = (used + 4u) & ~3u; // End marker plus padding.
    if (!replaced || aligned + 4u > cap) return 0;
    while (used < aligned)
        out[used++] = 0;
    const uint32_t words = aligned / 4u;
    store_le32(out + aligned, (~words << 16) | words);
    return aligned + 4u;
}

} // namespace ravyn::wifi_native
