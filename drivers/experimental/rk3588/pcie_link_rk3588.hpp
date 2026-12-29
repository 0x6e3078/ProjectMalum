// SPDX-License-Identifier: MIT
#pragma once
/* What a PCI Express device says of its link in its configuration space, the same for all of them. `read` gets the 32 bits at an
 * offset. Without I/O, so that tests/pcie_link_rk3588_driver.cpp can run it. */

#include <stdint.h>

namespace malum::pcie {

struct Link {
    uint8_t gen, width; /* both 0: no link, or no PCI Express device */
};

template <class Read> constexpr Link link_of(Read read) noexcept {
    constexpr uint32_t kCommandStatus = 0x04u, kFirstCapability = 0x34u, kHasCapabilities = 1u << 20,
                       kPciExpress = 0x10u, kLinkControlStatus = 0x10u, kActive = 1u << 13;
    if (read(0u) == 0xFFFFFFFFu || (read(kCommandStatus) & kHasCapabilities) == 0u) return {0u, 0u};
    uint32_t at = read(kFirstCapability) & 0xFCu;
    for (uint32_t n = 0u; n < 48u && at >= 0x40u; ++n) { /* there is room for no more */
        const uint32_t head = read(at);
        if ((head & 0xFFu) == kPciExpress) {
            const uint32_t status = read(at + kLinkControlStatus) >> 16;
            /* Data Link Layer Link Active. Without a link the speed and the width may say anything. */
            if ((status & kActive) == 0u) return {0u, 0u};
            return {static_cast<uint8_t>(status & 0xFu), static_cast<uint8_t>(status >> 4 & 0x3Fu)};
        }
        at = head >> 8 & 0xFCu;
    }
    return {0u, 0u};
}

} // namespace malum::pcie
