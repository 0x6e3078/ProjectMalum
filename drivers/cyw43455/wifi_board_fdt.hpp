#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "firmware_fdt.hpp"

namespace malum::wifi_native {

using malum::firmware::FdtValue;
using malum::firmware::find_fdt_property;
using malum::firmware::kFirmwareFdtHeader;
using malum::firmware::kFirmwareFdtMax;
using malum::firmware::load_be32;

constexpr bool wifi_mac_valid(const uint8_t (&mac)[6]) noexcept {
    return !(mac[0] & 1u) && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
}

inline bool wifi_mac_from_fdt(const uint8_t *fdt, uint32_t size, uint8_t (&out)[6]) noexcept {
    const FdtValue alias = find_fdt_property(fdt, size, "/aliases", "wifi0");
    if (alias.size < 2 || alias.size > 256 || alias.bytes[0] != '/' || alias.bytes[alias.size - 1])
        return false;
    for (unsigned i = 0; i + 1 < alias.size; ++i)
        if (!alias.bytes[i]) return false;
    const FdtValue value =
        find_fdt_property(fdt, size, reinterpret_cast<const char *>(alias.bytes), "local-mac-address");
    if (value.size != 6) return false;
    uint8_t mac[6]{};
    for (unsigned i = 0; i < 6; ++i)
        mac[i] = value.bytes[i];
    if (!wifi_mac_valid(mac)) return false;
    for (unsigned i = 0; i < 6; ++i)
        out[i] = mac[i];
    return true;
}

} // namespace malum::wifi_native
