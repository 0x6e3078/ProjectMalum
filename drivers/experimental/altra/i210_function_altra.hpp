// SPDX-License-Identifier: MIT
#pragma once
/* The configuration space that macOS sees for an I210, and when to raise its interrupt. Without I/O, so that
 * tests/i210_function_altra_driver.cpp can run it. PCI Local Bus Specification 3.0, 6.1.
 *
 * Of the capabilities only PCI Express is shown. Nothing here would deliver an MSI, so Apple's driver has to take INTA, and with
 * power management macOS could put the chip to sleep. */

#include "pci_altra.hpp"
#include "usb_bridge_altra.hpp"

namespace malum::i210_altra {

inline constexpr uint32_t kId = 0x15338086u;
inline constexpr uint32_t kExpressWords = 15u; /* PCI Express Base Specification, 7.5.3 */
inline constexpr uint32_t kNoIntx = 1u << 10;

struct Function {
    usb_altra::Bridge head;
    uint32_t express = 0u;
    uint32_t capability[kExpressWords] = {};

    /* `read` gets the 32 bits at an offset in the chip's configuration space. */
    template <class Read> constexpr void describe(Read read, uint32_t express_at) noexcept {
        express = express_at;
        for (uint32_t i = 0u; i < kExpressWords; ++i)
            capability[i] = read(express + 4u * i);
        capability[0] &= ~0xFF00u; /* the last one */
        head.word[0] = read(0u);
        head.word[1] = 1u << 20 | pci_altra::kMemory; /* has capabilities */
        head.word[2] = read(0x08u);
        head.word[4] = read(0x10u) & ~0xFu;
        head.word[11] = read(0x2Cu);
        head.word[13] = express;
    }

    constexpr uint32_t read(uint32_t reg, uint32_t width) const noexcept {
        if (reg < 0x40u) return head.read(0u, reg, width);
        if (reg < express || reg >= express + 4u * kExpressWords) return 0u;
        return capability[(reg - express) / 4u] >> 8u * (reg & 3u) & usb_altra::Bridge::ones(width);
    }
    constexpr void write(uint32_t reg, uint32_t width, uint32_t value) noexcept {
        if (reg < 0x40u) head.write(0u, reg, width, value);
    }

    /* What the chip's own command register gets: macOS only decides about DMA. */
    constexpr uint32_t command() const noexcept {
        return kNoIntx | pci_altra::kMemory | (head.word[1] & pci_altra::kBusMaster);
    }
};

/* Apple's rings hold 127 frames, 1.5 ms of full-size ones, so a millisecond between interrupts is too long while frames flow. The
 * chip moves the rings' heads. Without frames an interrupt about every 10 ms is for the link. */
inline constexpr uint32_t kTickUs = 250u, kBusyTicks = 12u, kIdleTicks = 10u;

struct Pace {
    uint32_t heads = 0u, quiet = kBusyTicks;

    constexpr bool busy() const noexcept { return quiet < kBusyTicks; }

    /* Whether to raise the interrupt now */
    constexpr bool next(uint32_t receive, uint32_t send) noexcept {
        if (receive == 0xFFFFFFFFu || send == 0xFFFFFFFFu) {
            quiet = kBusyTicks; /* In reset, or gone: wait for it asleep. */
            return false;
        }
        const uint32_t now = (receive & 0xFFFFu) | send << 16;
        if (now != heads) {
            heads = now;
            quiet = 0u;
            return true;
        }
        if (++quiet < kBusyTicks + kIdleTicks) return quiet <= kBusyTicks;
        quiet = kBusyTicks;
        return true;
    }
};

} // namespace malum::i210_altra
