// SPDX-License-Identifier: MIT
#pragma once
/* An Intel I210 next to the USB controller on Apple's PCI bridge: 00:02.0, for Apple's AppleEthernetE1000. */

#include <stdint.h>

namespace malum::i210_altra {

/* IOPCIAddressSpace: register bits 8 to 11, bus, device, function */
constexpr bool ours(uint32_t space) noexcept {
    return (space >> 8 & 0xFFFFu) == 2u << 3;
}

/* All ones if there is no such port, as for any empty slot */
uint32_t read(uint32_t space, uint32_t offset, uint32_t width) noexcept;
void write(uint32_t space, uint32_t offset, uint32_t width, uint32_t value) noexcept;

} // namespace malum::i210_altra
