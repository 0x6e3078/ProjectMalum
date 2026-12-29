// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

namespace malum::link {

/* IOKit IONetworkController IOLinkStatus bits: bit 0 = kIONetworkLinkValid (1),
 * bit 1 = kIONetworkLinkActive (2). */
struct RegistryLinkProps {
    uint64_t status;
    uint64_t speed_bps;
};

constexpr RegistryLinkProps registry_link_props(bool up, uint32_t speed_mbps) noexcept {
    if (!up) return {1ULL, 0ULL};
    return {3ULL, static_cast<uint64_t>(speed_mbps) * 1000000ULL};
}

/* Poll quickly (200 ms) while link is negotiating after reset, then twice a second. */
inline constexpr uint64_t kPollIntervalNegotiatingUs = 200000ULL;
inline constexpr uint64_t kPollIntervalUpUs = 500000ULL;

constexpr uint64_t poll_interval_us(bool up) noexcept {
    return up ? kPollIntervalUpUs : kPollIntervalNegotiatingUs;
}

} // namespace malum::link
