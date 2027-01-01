// SPDX-License-Identifier: MIT
#pragma once
/* The configuration space that Apple's PCI bridge shows for an xHCI controller (docs/APPLE-USB-STACK.md): one function, 00:00.0,
 * without capabilities. Without I/O, so that tests/usb_bridge_altra_driver.cpp can run it. PCI Local Bus Specification 3.0, 6.1;
 * xHCI 1.2, 5.2. */

#include <stdint.h>

namespace malum::usb_altra {

inline constexpr uint32_t kBarMask = 0xFFF00000u; /* 1 MiB, as altra_boot_data.py maps */
inline constexpr uint32_t kReleaseNumber = 0x60u / 4u;

struct Bridge {
    uint32_t word[16] = {0u, 0u, 0x0C033000u, 0u, 0u, 0u, 0u, 0u,
                         0u, 0u, 0u,          0u, 0u, 0u, 0u, 0x0100u /* INTA */};

    constexpr void describe(uint32_t id, uint32_t revision, uint32_t bar, uint32_t subsystem) noexcept {
        word[0] = id;
        word[2] |= revision & 0xFFu;
        word[4] = bar;
        word[11] = subsystem;
    }

    /* IOPCIAddressSpace: register bits 8 to 11, bus, device, function. The accessors get the lower 8 bits separately. */
    static constexpr bool ours(uint32_t space) noexcept { return (space >> 8 & 0xFFFFu) == 0u; }
    static constexpr uint32_t at(uint32_t space, uint32_t offset) noexcept {
        return (space >> 16 & 0xF00u) | (offset & 0xFFu);
    }
    static constexpr uint32_t ones(uint32_t width) noexcept {
        return width == 4u ? 0xFFFFFFFFu : (1u << 8u * width) - 1u;
    }

    constexpr uint32_t read(uint32_t space, uint32_t offset, uint32_t width) const noexcept {
        if (!ours(space)) return ones(width);
        const uint32_t reg = at(space, offset), index = reg / 4u;
        const uint32_t all = index < 16u ? word[index] : index == kReleaseNumber ? 0x2030u : 0u;
        return all >> 8u * (reg & 3u) & ones(width);
    }

    constexpr void write(uint32_t space, uint32_t offset, uint32_t width, uint32_t value) noexcept {
        const uint32_t reg = at(space, offset), index = reg / 4u, shift = 8u * (reg & 3u);
        if (!ours(space) || index >= 16u) return;
        /* command; cache line and latency; BAR 0; interrupt line */
        const uint32_t may = index == 1u    ? 0x0546u
                             : index == 3u  ? 0xFFFFu
                             : index == 4u  ? kBarMask
                             : index == 15u ? 0xFFu
                                            : 0u;
        const uint32_t mask = may & ones(width) << shift;
        word[index] = (word[index] & ~mask) | (value << shift & mask);
    }
};

/* Apple's driver acknowledges IMAN.IP but leaves USBSTS.EINT, so only the first says that there is something new. */
constexpr bool wants_interrupt(uint32_t command, uint32_t iman) noexcept {
    return command != 0xFFFFFFFFu && iman != 0xFFFFFFFFu && (command & 4u) != 0u && (iman & 3u) == 3u;
}

} // namespace malum::usb_altra
