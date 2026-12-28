#pragma once
/* Keyboard report descriptors with a signed 1-byte Logical Maximum on the key array.
 *
 * Some USB HID keyboard gadgets (Linux configfs ones among them) describe the 6-key array as
 * `15 00 25 e7 05 07 19 00 29 e7`: Logical Minimum 0, Logical Maximum as the 1-byte item 25 e7.
 * HID 1.11 section 6.2.2.7 makes 1-byte data signed, so that maximum is -25, and macOS
 * sign-extends array values when the logical maximum is negative: every key code from 0x80 up
 * arrives negative. Rewrite exactly that pattern, for any maximum 0x80..0xff, to the 2-byte
 * item `26 <max> 00`. Ported from Pectin (github.com/Cosmo/pectin, 3d9cc19,
 * drivers/usb/xhci_rp1.cpp fixup_kbd_report_desc) by Cosmo; used with permission.
 */

#include <stdint.h>

namespace malum::hid {

/* desc holds len valid bytes in a buffer of cap. Returns true when it grew by one byte. */
inline bool fix_keyboard_logical_max(uint8_t *desc, uint16_t &len, uint16_t cap) noexcept {
    if (!desc || len < 10u || len >= cap) return false;
    for (uint16_t i = 0u; i + 10u <= len; ++i) {
        const uint8_t max = desc[i + 3u];
        if (max >= 0x80u && desc[i] == 0x15u && desc[i + 1u] == 0x00u && desc[i + 2u] == 0x25u &&
            desc[i + 4u] == 0x05u && desc[i + 5u] == 0x07u && desc[i + 6u] == 0x19u &&
            desc[i + 7u] == 0x00u && desc[i + 8u] == 0x29u && desc[i + 9u] == max) {
            for (uint16_t j = len; j > i + 4u; --j)
                desc[j] = desc[j - 1u];
            desc[i + 2u] = 0x26u;
            desc[i + 4u] = 0x00u;
            ++len;
            return true;
        }
    }
    return false;
}

} // namespace malum::hid
