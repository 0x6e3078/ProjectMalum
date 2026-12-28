#pragma once
/* The Bluetooth address the Pi's own firmware assigns to this board, from the device tree it hands over.
 * Linux on the same Pi uses this value too, so the two agree on who the Pi is. */

#include "firmware_fdt.hpp"

namespace malum::bt {

/* `out` is least significant byte first, in the property and in HCI alike. False if the firmware left the
 * address empty, or the tree has none. */
inline bool address_from_fdt(const uint8_t *fdt, uint32_t size, uint8_t (&out)[6]) noexcept {
    const auto alias = firmware::find_fdt_property(fdt, size, "/aliases", "bluetooth");
    if (alias.size < 2u || alias.size > 256u || alias.bytes[0] != '/' || alias.bytes[alias.size - 1u])
        return false;
    for (uint32_t i = 0; i + 1u < alias.size; ++i)
        if (!alias.bytes[i]) return false;
    const auto value = firmware::find_fdt_property(fdt, size, reinterpret_cast<const char *>(alias.bytes),
                                                   "local-bd-address");
    if (value.size != 6u) return false;
    uint8_t any = 0u, all = 0xffu;
    for (uint32_t i = 0; i < 6u; ++i) {
        any |= value.bytes[i];
        all &= value.bytes[i];
    }
    if (!any || all == 0xffu) return false;
    for (uint32_t i = 0; i < 6u; ++i)
        out[i] = value.bytes[i];
    return true;
}

} // namespace malum::bt
