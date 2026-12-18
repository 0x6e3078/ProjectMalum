#pragma once
/* Bounded xHCI handoff from firmware for the RP1 DWC3 controllers (Apple USB path).
 * Ported from Pectin (github.com/Cosmo/pectin, PR #19 0fdb947) by Cosmo; MIT, used with permission. */
#include <stdint.h>

namespace ravyn::xhci::host {

// xHCI 1.1 section 5.3. MaxIntrs limits the RP1 sources to route.
struct Capabilities {
    uint32_t operational, version, synopsys, runtime, interrupters;
    bool valid() const noexcept {
        return operational >= 0x20 && operational <= 0x80 && version && version != 0xffff;
    }
    bool dwc3() const noexcept {
        const auto family = synopsys >> 16;
        return family == 0x5533 || family == 0x3331;
    }
};

// Reads the capability registers. On a DWC3 it also sets the globals AppleUSBXHCIPCI knows nothing about:
// host direction (GCTL.PRTCAPDIR), INCR burst enables (GSBUSCFG0) and the RP1 AXI pipe limit (GSBUSCFG1).
template <class IO> Capabilities probe(IO &io) noexcept {
    const auto first = io.rd32(0);
    Capabilities caps{};
    caps.operational = first & 255;
    caps.version = first >> 16;
    if (!caps.valid()) return caps;

    caps.synopsys = io.rd32(0xc120);
    if (caps.dwc3()) {
        const auto set = [&](uint32_t reg, uint32_t mask, uint32_t bits) {
            io.wr32(reg, (io.rd32(reg) & ~mask) | bits);
        };
        set(0xc110, 3 << 12, 1 << 12);
        set(0xc100, 255, 0x0e);
        set(0xc104, 15 << 8, 8 << 8);
    }

    caps.runtime = io.rd32(0x18) & ~31u;
    caps.interrupters = (io.rd32(4) >> 8) & 0x7ff;
    return caps;
}

template <class IO, class Delay> struct Controller {
    IO &io;
    const Capabilities &caps;
    Delay delay;

    static constexpr uint32_t run = 1, reset = 2, interrupts = 4;
    static constexpr uint32_t halted = 1, not_ready = 1 << 11;
    // xHCI 5.4.1 requires a halted controller before reset. Firmware can leave it running (seen:
    // USBSTS 0x18, HCH clear), and AppleUSBXHCI cannot halt a controller it did not start. Every wait is
    // bounded; false means the controller must not be handed to Apple's driver.
    bool prepareHandoff() const noexcept {
        const auto cmd = caps.operational;
        const auto previous = io.rd32(cmd);
        if (previous == ~0u || (previous & reset) || (io.rd32(cmd + 4) & not_ready)) return false;
        constexpr unsigned systemErrorEnable = 1u << 3, wrapEventEnable = 1u << 10;
        io.wr32(cmd, previous & ~(run | interrupts | systemErrorEnable | wrapEventEnable));
        if (!wait(200, 100, [&] {
                const auto state = io.rd32(cmd + 4);
                return (state & (not_ready | halted)) == halted;
            }))
            return false;
        io.wr32(cmd, reset);
        return wait(500, 1000, [&] {
            return !(io.rd32(cmd) & reset) && (io.rd32(cmd + 4) & (not_ready | halted)) == halted;
        });
    }

  private:
    template <class Ready> bool wait(unsigned attempts, unsigned interval, Ready ready) const noexcept {
        for (unsigned i = 0; i < attempts; ++i) {
            if (ready()) return true;
            delay(interval);
        }
        return false;
    }
};

} // namespace ravyn::xhci::host
