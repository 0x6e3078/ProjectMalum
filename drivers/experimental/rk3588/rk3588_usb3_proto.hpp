// SPDX-License-Identifier: MIT AND BSD-2-Clause
#pragma once
/* Pure, host-testable RK3588 Synopsys DWC3 xHCI PCI-bridge emulation, xHCI 1.1 firmware handoff,
 * and DWC3 global quirk helpers.
 *
 * References:
 *   - xHCI Specification Revision 1.1 (§5.3 Capability Registers, §5.4.1 USBCMD/USBSTS Handoff)
 *   - FreeBSD sys/dev/usb/controller/dwc3/dwc3.h (BSD-2-Clause) for DWC3 register offsets and bit fields:
 *
 *       Copyright (c) 2019 Emmanuel Vadot <manu@FreeBSD.Org>
 *
 *       Redistribution and use in source and binary forms, with or without
 *       modification, are permitted provided that the following conditions
 *       are met:
 *       1. Redistributions of source code must retain the above copyright
 *          notice, this list of conditions and the following disclaimer.
 *       2. Redistributions in binary form must reproduce the above copyright
 *          notice, this list of conditions and the following disclaimer in the
 *          documentation and/or other materials provided with the distribution.
 *
 *       THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 *       ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 *       IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 *       ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 *       FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 *       DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 *       OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 *       HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 *       LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 *       OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 *       SUCH DAMAGE.
 *
 *   - Project Malum drivers/rp1/xhci_handoff.hpp (MIT) for GSBUSCFG0/1 burst and AXI pipe setup
 *   - Rockchip RK3588 TRM & rk3588-rock-5b.dts (dual MIT/GPL-2.0): usb@fc400000, usb@fcd00000
 */

#include <stdint.h>

namespace malum::rk3588_usb3 {

inline constexpr uint16_t kVendorRockchip = 0x1D87u;
inline constexpr uint16_t kDeviceRk3588Xhci = 0x3588u;

inline constexpr uint32_t kPciWindow = 0x40000000u;
inline constexpr uint32_t kBarSize = 0x100000u;
inline constexpr uint32_t kFunctions = 2u;

/* Synopsys DWC3 global register offsets. */
inline constexpr uint32_t kDwc3GsbusCfg0 = 0xC100u;
inline constexpr uint32_t kDwc3GsbusCfg1 = 0xC104u;
inline constexpr uint32_t kDwc3Gctl = 0xC110u;
inline constexpr uint32_t kDwc3Guctl1 = 0xC11Cu;
inline constexpr uint32_t kDwc3Gsnpsid = 0xC120u;
inline constexpr uint32_t kDwc3Gusb2PhyCfg = 0xC200u;
inline constexpr uint32_t kDwc3Gusb3PipeCtl = 0xC2C0u;

struct ConfigSpace {
    uint8_t b[256];
};

constexpr void put16(ConfigSpace &c, uint32_t off, uint16_t v) noexcept {
    c.b[off] = static_cast<uint8_t>(v);
    c.b[off + 1u] = static_cast<uint8_t>(v >> 8);
}

constexpr ConfigSpace make_config() noexcept {
    ConfigSpace c{};
    put16(c, 0x00u, kVendorRockchip);
    put16(c, 0x02u, kDeviceRk3588Xhci);
    c.b[0x09u] = 0x30u; /* ProgIF: xHCI */
    c.b[0x0Au] = 0x03u; /* Subclass: USB */
    c.b[0x0Bu] = 0x0Cu; /* Class: Serial Bus */
    put16(c, 0x2Cu, kVendorRockchip);
    put16(c, 0x2Eu, kDeviceRk3588Xhci);
    c.b[0x3Du] = 1u;    /* Interrupt Pin: INTA */
    c.b[0x60u] = 0x30u; /* SBRN: USB 3.0 */
    c.b[0x61u] = 0x20u; /* FLADJ default */
    return c;
}

constexpr ConfigSpace make_write_mask() noexcept {
    ConfigSpace m{};
    m.b[0x04u] = 0x46u; /* Memory Space, Bus Master, Parity Error Response */
    m.b[0x05u] = 0x05u; /* SERR, INTx Disable */
    m.b[0x0Cu] = 0xFFu;
    m.b[0x0Du] = 0xFFu;
    m.b[0x12u] = 0xF0u; /* BAR0: 32-bit non-prefetchable memory, 1 MiB aligned */
    m.b[0x13u] = 0xFFu;
    m.b[0x3Cu] = 0xFFu;
    m.b[0x61u] = 0x3Fu;
    return m;
}

inline constexpr ConfigSpace kWriteMask = make_write_mask();

/* Emulated PCI config space for the two RK3588 host DWC3 xHCI functions.
 * Resolves the physical controller strictly from the assigned BAR0 address, never enumeration order. */
struct Bridge {
    ConfigSpace functions[kFunctions] = {make_config(), make_config()};

    struct Address {
        uint32_t bus, dev, fn, reg;
    };

    static constexpr Address decode(uint32_t space, uint32_t offset) noexcept {
        return {(space >> 16) & 0xFFu, (space >> 11) & 0x1Fu, (space >> 8) & 0x7u,
                ((space >> 16) & 0xF00u) | (offset & 0xFFu)};
    }

    ConfigSpace *function_at(const Address &a) noexcept {
        if (a.bus != 0u || a.fn != 0u || a.dev >= kFunctions) return nullptr;
        return &functions[a.dev];
    }

    static constexpr uint32_t cfg_get(const ConfigSpace &c, uint32_t reg, uint32_t width) noexcept {
        uint32_t v = 0u;
        for (uint32_t i = 0u; i < width; ++i)
            v |= static_cast<uint32_t>(c.b[reg + i]) << (8u * i);
        return v;
    }

    uint32_t read(uint32_t space, uint32_t offset, uint32_t width) noexcept {
        const Address a = decode(space, offset);
        const ConfigSpace *c = function_at(a);
        if (!c) return width == 4u ? 0xFFFFFFFFu : ((1u << (8u * width)) - 1u);
        if (a.reg + width > sizeof(c->b)) return 0u;
        return cfg_get(*c, a.reg, width);
    }

    void write(uint32_t space, uint32_t offset, uint32_t width, uint32_t value) noexcept {
        const Address a = decode(space, offset);
        ConfigSpace *c = function_at(a);
        if (!c || a.reg + width > sizeof(c->b)) return;
        for (uint32_t i = 0u; i < width; ++i) {
            const uint8_t m = kWriteMask.b[a.reg + i];
            const uint8_t v = static_cast<uint8_t>(value >> (8u * i));
            c->b[a.reg + i] = static_cast<uint8_t>((c->b[a.reg + i] & ~m) | (v & m));
        }
    }

    int controller(unsigned device) const noexcept {
        if (device >= kFunctions) return -1;
        const uint32_t bar = cfg_get(functions[device], 0x10u, 4u);
        if (bar < kPciWindow || bar >= kPciWindow + kFunctions * kBarSize) return -1;
        return static_cast<int>((bar - kPciWindow) / kBarSize);
    }
};

struct XhciCaps {
    uint32_t operational;
    uint32_t version;
    uint32_t synopsys;
    uint32_t runtime;
    uint32_t interrupters;

    constexpr bool valid() const noexcept {
        return operational >= 0x20u && operational <= 0x80u && version != 0u && version != 0xFFFFu;
    }
    constexpr bool dwc3() const noexcept {
        const uint32_t family = synopsys >> 16;
        return family == 0x5533u || family == 0x3331u;
    }
};

template <class IO> XhciCaps probe_xhci(IO &io) noexcept {
    const uint32_t first = io.rd32(0x00u);
    XhciCaps caps{};
    caps.operational = first & 0xFFu;
    caps.version = first >> 16;
    if (!caps.valid()) return caps;

    caps.synopsys = io.rd32(kDwc3Gsnpsid);
    if (caps.dwc3()) {
        auto update = [&](uint32_t reg, uint32_t mask, uint32_t bits) {
            io.wr32(reg, (io.rd32(reg) & ~mask) | bits);
        };
        update(kDwc3Gctl, 3u << 12, 1u << 12);      /* PRTCAPDIR = Host */
        update(kDwc3GsbusCfg0, 0xFFu, 0x0Eu);       /* INCR4/8/16 bursts */
        update(kDwc3GsbusCfg1, 0xFu << 8, 8u << 8); /* AXI pipe transfer limit */
    }
    caps.runtime = io.rd32(0x18u) & ~31u;
    caps.interrupters = (io.rd32(0x04u) >> 8) & 0x7FFu;
    return caps;
}

/* xHCI 1.1 §5.4.1 bounded halt (clear Run/Stop + IRQ enables, wait for HCHalted). */
template <class IO, class Delay> bool halt_xhci(IO &io, uint32_t op_off, Delay delay) noexcept {
    constexpr uint32_t kRun = 1u << 0;
    constexpr uint32_t kInte = 1u << 2;
    constexpr uint32_t kHsee = 1u << 3;
    constexpr uint32_t kEwe = 1u << 10;
    constexpr uint32_t kHalted = 1u << 0;
    constexpr uint32_t kNotReady = 1u << 11;

    const uint32_t cmd = op_off;
    const uint32_t sts = op_off + 4u;
    const uint32_t prev = io.rd32(cmd);
    if (prev == ~0u) return false;
    io.wr32(cmd, prev & ~(kRun | kInte | kHsee | kEwe));
    for (uint32_t i = 0u; i < 200u; ++i) {
        if ((io.rd32(sts) & (kNotReady | kHalted)) == kHalted) return true;
        delay(100u);
    }
    return false;
}

/* xHCI 1.1 §5.4.1 bounded halt + controller reset handoff from firmware. */
template <class IO, class Delay>
bool prepare_xhci_handoff(IO &io, const XhciCaps &caps, Delay delay) noexcept {
    constexpr uint32_t kReset = 1u << 1;
    constexpr uint32_t kHalted = 1u << 0;
    constexpr uint32_t kNotReady = 1u << 11;

    const uint32_t cmd = caps.operational;
    const uint32_t sts = cmd + 4u;
    const uint32_t prev = io.rd32(cmd);
    if (prev == ~0u || (prev & kReset) != 0u || (io.rd32(sts) & kNotReady) != 0u) return false;

    if (!halt_xhci(io, caps.operational, delay)) return false;

    io.wr32(cmd, kReset);
    for (uint32_t i = 0u; i < 500u; ++i) {
        if ((io.rd32(cmd) & kReset) == 0u && (io.rd32(sts) & (kNotReady | kHalted)) == kHalted) return true;
        delay(1000u);
    }
    return false;
}

/* Pure DWC3 quirk transforms matching rk3588-rock-5b.dts (dual MIT/GPL-2.0) and FreeBSD dwc3.h:
 * utmi_wide, dis_enblslpm, dis_u2_freeclk, dis_tx_ipgap_linecheck, dis_del_phy_power_chg,
 * and dis_rxdet_inp3 on usb_host2_xhci (idx == 1). */
constexpr uint32_t apply_guctl1_quirks(uint32_t val) noexcept {
    return val | (1u << 28); /* DWC3_GUCTL1_TX_IPGAP_LINECHECK_DIS */
}

constexpr uint32_t apply_gusb2phycfg_quirks(uint32_t val) noexcept {
    /* Clear SUSPENDUSB20, ENBLSLPM, U2_FREECLK_EXISTS, USBTRDTIM; set PHYIF (16-bit UTMI+) + USBTRDTIM=5. */
    val &= ~((1u << 6) | (1u << 8) | (1u << 30) | (0xFu << 10));
    return val | (1u << 3) | (5u << 10);
}

constexpr uint32_t apply_gusb3pipectl_quirks(uint32_t val, uint32_t ctrl_idx) noexcept {
    val &= ~((1u << 17) | (1u << 18));     /* clear SUSPENDUSB3, DELAYP1TRANS */
    if (ctrl_idx == 1u) val |= (1u << 28); /* DISRXDETINP3 on usb_host2_xhci */
    return val;
}

} // namespace malum::rk3588_usb3
