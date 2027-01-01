// SPDX-License-Identifier: MIT
/* Host unit tests for drivers/experimental/rk3588/rk3588_usb3_proto.hpp.
 * Uses always-active runtime checks (never NDEBUG-stripped assert()).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "rk3588_power_proto.hpp"
#include "rk3588_usb3_proto.hpp"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

struct MockXhciIo {
    uint32_t cap0 = 0x01100020u;       /* xHCI 1.1, op_off=0x20 */
    uint32_t hcsparams1 = 0x00000100u; /* MaxIntrs=1 */
    uint32_t rtsoff = 0x00000440u;
    uint32_t gsnpsid = 0x5533330Au; /* DWC3 */
    uint32_t gctl = 0x00002000u;    /* PRTCAPDIR=2 (device) initially */
    uint32_t gsbuscfg0 = 0u;
    uint32_t gsbuscfg1 = 0u;
    uint32_t usbcmd = 1u; /* Running */
    uint32_t usbsts = 0u; /* Not halted */
    uint32_t halt_after_reads = 2u;
    uint32_t reset_after_reads = 2u;
    bool fail_halt = false;

    uint32_t rd32(uint32_t off) noexcept {
        switch (off) {
        case 0x00u:
            return cap0;
        case 0x04u:
            return hcsparams1;
        case 0x18u:
            return rtsoff;
        case malum::rk3588_usb3::kDwc3GsbusCfg0:
            return gsbuscfg0;
        case malum::rk3588_usb3::kDwc3GsbusCfg1:
            return gsbuscfg1;
        case malum::rk3588_usb3::kDwc3Gctl:
            return gctl;
        case malum::rk3588_usb3::kDwc3Gsnpsid:
            return gsnpsid;
        case 0x20u:
            if ((usbcmd & 2u) != 0u && reset_after_reads > 0u) {
                if (--reset_after_reads == 0u) usbcmd &= ~2u;
            }
            return usbcmd;
        case 0x24u:
            if (!fail_halt && (usbcmd & 1u) == 0u && halt_after_reads > 0u) {
                if (--halt_after_reads == 0u) usbsts |= 1u;
            }
            return usbsts;
        default:
            return 0u;
        }
    }

    void wr32(uint32_t off, uint32_t v) noexcept {
        switch (off) {
        case malum::rk3588_usb3::kDwc3GsbusCfg0:
            gsbuscfg0 = v;
            break;
        case malum::rk3588_usb3::kDwc3GsbusCfg1:
            gsbuscfg1 = v;
            break;
        case malum::rk3588_usb3::kDwc3Gctl:
            gctl = v;
            break;
        case 0x20u:
            usbcmd = v;
            break;
        default:
            break;
        }
    }
};

int main() {
    using namespace malum::rk3588_usb3;

    /* 1. Emulated PCI bridge config space & strict BAR0 -> controller resolution */
    Bridge br{};
    const uint32_t dev0 = 0u << 11;
    const uint32_t dev1 = 1u << 11;
    const uint32_t dev2 = 2u << 11;
    CHECK(br.read(dev0, 0x00u, 4u) == (static_cast<uint32_t>(kDeviceRk3588Xhci) << 16 | kVendorRockchip));
    CHECK(br.read(dev0, 0x08u, 4u) == 0x0C033000u);
    CHECK(br.read(dev2, 0x00u, 4u) == 0xFFFFFFFFu);
    CHECK(br.controller(0u) == -1 && br.controller(1u) == -1);

    /* BAR sizing probe (0xFFFFFFFF -> 0xFFF00000 for 1 MiB) and reverse assignment */
    br.write(dev0, 0x10u, 4u, 0xFFFFFFFFu);
    CHECK(br.read(dev0, 0x10u, 4u) == 0xFFF00000u);
    br.write(dev0, 0x10u, 4u, kPciWindow + kBarSize); /* dev0 -> controller 1 */
    br.write(dev1, 0x10u, 4u, kPciWindow);            /* dev1 -> controller 0 */
    CHECK(br.controller(0u) == 1 && br.controller(1u) == 0);
    CHECK(br.controller(2u) == -1);

    /* 2. xHCI probe + DWC3 host mode / burst configuration + bounded handoff */
    MockXhciIo io{};
    const XhciCaps caps = probe_xhci(io);
    CHECK(caps.valid() && caps.dwc3());
    CHECK(caps.operational == 0x20u && caps.version == 0x0110u);
    CHECK(caps.runtime == 0x440u && caps.interrupters == 1u);
    CHECK(((io.gctl >> 12) & 3u) == 1u);
    CHECK((io.gsbuscfg0 & 0xFFu) == 0x0Eu);
    CHECK(((io.gsbuscfg1 >> 8) & 0xFu) == 8u);

    uint32_t delays = 0u;
    CHECK(prepare_xhci_handoff(io, caps, [&](uint32_t) { ++delays; }));
    CHECK(delays > 0u);

    /* Stuck controller must time out cleanly instead of hanging */
    MockXhciIo stuck{};
    stuck.fail_halt = true;
    CHECK(!prepare_xhci_handoff(stuck, caps, [](uint32_t) {}));

    /* 3. RK3588 DWC3 quirk transforms */
    CHECK((apply_guctl1_quirks(0u) & (1u << 28)) != 0u);
    const uint32_t u2 = apply_gusb2phycfg_quirks((1u << 6) | (1u << 8) | (1u << 30) | (9u << 10));
    CHECK((u2 & ((1u << 6) | (1u << 8) | (1u << 30))) == 0u);
    CHECK((u2 & (1u << 3)) != 0u && ((u2 >> 10) & 0xFu) == 5u);
    const uint32_t u3_0 = apply_gusb3pipectl_quirks((1u << 17) | (1u << 18), 0u);
    const uint32_t u3_1 = apply_gusb3pipectl_quirks((1u << 17) | (1u << 18), 1u);
    CHECK(u3_0 == 0u && u3_1 == (1u << 28));

    /* 4. Standalone xHCI halt (used by quiesce()) + PMU PD_USB reachability */
    {
        MockXhciIo running{};
        uint32_t halt_delays = 0u;
        CHECK(halt_xhci(running, caps.operational, [&](uint32_t) { ++halt_delays; }));
        CHECK((running.usbcmd & 1u) == 0u && (running.usbsts & 1u) != 0u && halt_delays > 0u);

        MockXhciIo wedged{};
        wedged.fail_halt = true;
        CHECK(!halt_xhci(wedged, caps.operational, [](uint32_t) {}));
    }
    CHECK(malum::rk3588_power::reachable(malum::rk3588_power::kUsb, malum::rk3588_power::kRepairUsb, 0u));
    CHECK(!malum::rk3588_power::reachable(malum::rk3588_power::kUsb, 0u, 0u));
    CHECK(!malum::rk3588_power::reachable(malum::rk3588_power::kUsb, malum::rk3588_power::kRepairUsb,
                                          malum::rk3588_power::kIdleUsb));

    return 0;
}
