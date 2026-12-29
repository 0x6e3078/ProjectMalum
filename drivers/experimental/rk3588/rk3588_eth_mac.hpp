/* SPDX-License-Identifier: MIT */
#pragma once
/* Ethernet MAC addresses for the RK3588 drivers. No KPI calls, so host tests can use it. */

#include <stdint.h>

namespace malum::rk3588_eth {

constexpr bool is_valid_unicast_mac(const uint8_t mac[6]) noexcept {
    if (!mac) return false;
    if ((mac[0] & 0x01u) != 0u)
        return false; /* reject multicast/broadcast (also rejects ff:ff:ff:ff:ff:ff) */
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0u;
}

} // namespace malum::rk3588_eth
