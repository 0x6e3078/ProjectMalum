// SPDX-License-Identifier: MIT
/* Pure RK3588 USB 2.0 EHCI/OHCI + USB2PHY register definitions, OHCI 1.0a descriptor/register
 * helpers, and USB HID 1.11 configuration descriptor parser.
 * Shared by rk3588_usb2_ohci.cpp and host C++20 unit tests.
 *
 * Hardware references:
 *   - RK3588 TRM Part 1: CRU (0xFD7C0000 CLKGATE_CON42 / SOFTRST_CON42,43,72),
 *     PMU1CRU (0xFD7F0000 SOFTRST_CON04 bits 9..10), USB2PHY2_GRF (0xFD5D8000),
 *     USB2PHY3_GRF (0xFD5DC000), GPIO4 (0xFEC50000).
 *   - Dual-licensed MIT/GPL-2.0 rk3588-rock-5b.dts:
 *     usb_host0_ehci @ 0xfc800000, usb_host0_ohci @ 0xfc840000 (u2phy2),
 *     usb_host1_ehci @ 0xfc880000, usb_host1_ohci @ 0xfc8c0000 (u2phy3, vcc5v0_host GPIO4_B0).
 *   - OpenHCI 1.0a specification, Intel EHCI 1.0 specification, USB 2.0 & USB HID 1.11 specs.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace malum::rk3588_usb2 {

/* RK3588 USB 2.0 MMIO physical base addresses (RK3588 TRM + rk3588-rock-5b.dts). */
inline constexpr uint64_t kEhci0Phys = 0xFC800000ULL;
inline constexpr uint64_t kOhci0Phys = 0xFC840000ULL;
inline constexpr uint64_t kEhci1Phys = 0xFC880000ULL;
inline constexpr uint64_t kOhci1Phys = 0xFC8C0000ULL;
inline constexpr uint64_t kU2Phy2GrfPhys = 0xFD5D8000ULL;
inline constexpr uint64_t kU2Phy3GrfPhys = 0xFD5DC000ULL;
inline constexpr uint64_t kCruPhys = 0xFD7C0000ULL;
inline constexpr uint64_t kPmu1CruPhys = 0xFD7F0000ULL;
inline constexpr uint64_t kGpio4Phys = 0xFEC50000ULL;

/* 32-bit Low-DRAM DMA slice inside platform::kDmaPhys (0x42200000, 13 MiB reserved by the loader
 * when dynamic_ram places macOS above 4 GiB), placed +2 MiB behind Ethernet's ~1 MiB arena. */
inline constexpr uint64_t kOhciDmaOffset = 0x200000ULL;
inline constexpr uint32_t kOhciArenaBytesPerHc = 0x10000u; /* 64 KiB per controller */
inline constexpr uint32_t kNumOhciControllers = 2u;
inline constexpr uint32_t kOhciLowDramBytes = kOhciArenaBytesPerHc * kNumOhciControllers; /* 128 KiB */
inline constexpr uint8_t kMaxUsbAddr = 15u; /* USB addresses 1..15 */
inline constexpr uint32_t kMaxHidPerHc = 8u;
inline constexpr uint32_t kTdsPerHidSlot = 4u;
inline constexpr uint32_t kHidBufStride = 64u;
inline constexpr uint32_t kCtrlBufMax = 1024u;

/* Per-controller 64 KiB 32-bit DMA arena layout (Normal Non-Cacheable, PA < 4 GiB):
 *   0x0000..0x00FF : OhciHcca (256 B aligned)
 *   0x0100..0x010F : Control OhciEd
 *   0x0120..0x015F : 4 Control OhciTds (SETUP, DATA, STATUS, TAIL)
 *   0x0200..0x027F : 8 Interrupt OhciEds (pre-linked into HCCA IntTable, toggled via sKip)
 *   0x0300..0x04FF : 32 Interrupt OhciTds (8 slots x 4-TD ring)
 *   0x0600..0x0607 : 8-byte USB SETUP packet buffer
 *   0x0640..0x0A3F : 1024-byte Control DATA buffer (strictly inside page 0)
 *   0x1000..0x17FF : 32 x 64-byte Interrupt-IN report buffers (8 slots x 4 buffers) */
inline constexpr uint32_t kOffHcca = 0x0000u;
inline constexpr uint32_t kOffCtrlEd = 0x0100u;
inline constexpr uint32_t kOffCtrlTds = 0x0120u;
inline constexpr uint32_t kOffIntrEds = 0x0200u;
inline constexpr uint32_t kOffIntrTds = 0x0300u;
inline constexpr uint32_t kOffSetupBuf = 0x0600u;
inline constexpr uint32_t kOffCtrlData = 0x0640u;
inline constexpr uint32_t kOffIntrBufs = 0x1000u;

static_assert(kOffIntrTds + kMaxHidPerHc * kTdsPerHidSlot * 16u <= kOffSetupBuf,
              "OHCI interrupt TD table overlaps setup buffer");
static_assert(kOffCtrlData + kCtrlBufMax <= 0x1000u, "OHCI control DATA buffer must not cross 4 KiB page");
static_assert(kOffIntrBufs + kMaxHidPerHc * kTdsPerHidSlot * kHidBufStride <= kOhciArenaBytesPerHc,
              "OHCI arena overflow");

/* Rockchip HIWORD_UPDATE register encoding: upper 16 bits carry the per-bit write-enable mask. */
constexpr uint32_t hiword_update(uint16_t val, uint16_t mask) noexcept {
    return (static_cast<uint32_t>(mask) << 16) | static_cast<uint32_t>(val & mask);
}

/* RK3588 TRM Part 1 CRU offsets for USB 2.0 host controllers and USB2PHY GRF APB resets. */
inline constexpr uint32_t kCruClkGate42 = 0x0800u + 42u * 4u; /* 0x08A8, TRM Part 1 p.144 */
inline constexpr uint32_t kCruSoftRst42 = 0x0A00u + 42u * 4u; /* 0x0AA8, TRM Part 1 p.187 */
inline constexpr uint32_t kCruSoftRst43 = 0x0A00u + 43u * 4u; /* 0x0AAC, TRM Part 1 p.188 */
inline constexpr uint32_t kCruSoftRst72 = 0x0A00u + 72u * 4u; /* 0x0B20, TRM Part 1 p.200 */

/* CLKGATE_CON42 (p.144): ACLK_USB_ROOT(0), HCLK_USB_ROOT(1), ACLK_USB(2), HCLK_USB(3),
 *                        HCLK_HOST0(10), HCLK_HOST_ARB0(11), HCLK_HOST1(12), HCLK_HOST_ARB1(13). */
inline constexpr uint16_t kUsb2ClkGate42Mask =
    (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13);

/* SOFTRST_CON42 (p.187): SRST_H_HOST0(10), SRST_H_HOST_ARB0(11), SRST_H_HOST1(12),
 *                        SRST_H_HOST_ARB1(13), SRST_C_USB2P0_HOST0(15). */
inline constexpr uint16_t kUsb2SoftRst42Mask = (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 15);

/* SOFTRST_CON43 (p.188): SRST_C_USB2P0_HOST1(0), SRST_HOST_UTMI0(1), SRST_HOST_UTMI1(2). */
inline constexpr uint16_t kUsb2SoftRst43Mask = (1u << 0) | (1u << 1) | (1u << 2);

/* SOFTRST_CON72 (p.200): SRST_P_USB2PHY_U2_0_GRF0(10), SRST_P_USB2PHY_U2_1_GRF0(11). */
inline constexpr uint16_t kUsb2SoftRst72Mask = (1u << 10) | (1u << 11);

/* PMU1CRU_SOFTRST_CON04 (0x0A10, p.354): SRST_OTGPHY_U2_0 (bit 9 -> u2phy2), SRST_OTGPHY_U2_1 (bit 10 -> u2phy3). */
inline constexpr uint32_t kPmu1CruSoftrstCon04 = 0x0A10u;
inline constexpr uint16_t kSrstOtgPhyU2_0Bit = 1u << 9;
inline constexpr uint16_t kSrstOtgPhyU2_1Bit = 1u << 10;

/* RK3588 TRM Part 1 USB2PHY2_GRF / USB2PHY3_GRF analog power and status offsets. */
inline constexpr uint32_t kU2PhyCon2 = 0x0008u; /* p.946: bit 13 = siddq (0 = analog blocks powered up) */
inline constexpr uint16_t kU2PhyCon2SiddqBit = 1u << 13;
inline constexpr uint32_t kU2PhyStatus = 0x00C0u;

/* ROCK 5B vcc5v0_host VBUS regulator enable: GPIO4_B0 (pin 8, active-high). */
inline constexpr uint32_t kGpio4VbusBit = 1u << 8;

/* Intel EHCI 1.0 operational register offsets (added to CAPLENGTH). */
inline constexpr uint32_t kEhciOpUsbCmd = 0x00u;
inline constexpr uint32_t kEhciOpUsbSts = 0x04u;
inline constexpr uint32_t kEhciOpConfigFlag = 0x40u;

/* OpenHCI 1.0a MMIO register offsets. */
inline constexpr uint32_t kOhciRevision = 0x00u;
inline constexpr uint32_t kOhciControl = 0x04u;
inline constexpr uint32_t kOhciCmdStatus = 0x08u;
inline constexpr uint32_t kOhciIntStatus = 0x0Cu;
inline constexpr uint32_t kOhciIntEnable = 0x10u;
inline constexpr uint32_t kOhciIntDisable = 0x14u;
inline constexpr uint32_t kOhciHcca = 0x18u;
inline constexpr uint32_t kOhciPeriodCurEd = 0x1Cu;
inline constexpr uint32_t kOhciControlHeadEd = 0x20u;
inline constexpr uint32_t kOhciControlCurEd = 0x24u;
inline constexpr uint32_t kOhciBulkHeadEd = 0x28u;
inline constexpr uint32_t kOhciBulkCurEd = 0x2Cu;
inline constexpr uint32_t kOhciDoneHead = 0x30u;
inline constexpr uint32_t kOhciFmInterval = 0x34u;
inline constexpr uint32_t kOhciFmRemaining = 0x38u;
inline constexpr uint32_t kOhciFmNumber = 0x3Cu;
inline constexpr uint32_t kOhciPeriodicStart = 0x40u;
inline constexpr uint32_t kOhciLsThreshold = 0x44u;
inline constexpr uint32_t kOhciRhDescA = 0x48u;
inline constexpr uint32_t kOhciRhDescB = 0x4Cu;
inline constexpr uint32_t kOhciRhStatus = 0x50u;
inline constexpr uint32_t kOhciRhPortStatus0 = 0x54u;

/* HcControl bits (OHCI 1.0a §7.1.2). */
inline constexpr uint32_t kOhciCtrlCbsr4to1 = 3u << 0;
inline constexpr uint32_t kOhciCtrlPle = 1u << 2;
inline constexpr uint32_t kOhciCtrlCle = 1u << 4;
inline constexpr uint32_t kOhciCtrlHcfsOp = 2u << 6;

/* HcCommandStatus bits (OHCI 1.0a §7.1.3). */
inline constexpr uint32_t kOhciCmdHcr = 1u << 0;
inline constexpr uint32_t kOhciCmdClf = 1u << 1;

/* HcInterruptStatus / HcInterruptDisable bits (OHCI 1.0a §7.1.4). */
inline constexpr uint32_t kOhciIntWdh = 1u << 1;
inline constexpr uint32_t kOhciIntSf = 1u << 2;
inline constexpr uint32_t kOhciIntAllMask = 0xC000007Fu;

/* HcRhStatus / HcRhPortStatus bits (OHCI 1.0a §7.4.3, §7.4.4). */
inline constexpr uint32_t kOhciRhLpsc = 1u << 16;
inline constexpr uint32_t kOhciPortCcs = 1u << 0;
inline constexpr uint32_t kOhciPortPes = 1u << 1;
inline constexpr uint32_t kOhciPortPrs = 1u << 4;
inline constexpr uint32_t kOhciPortPps = 1u << 8;
inline constexpr uint32_t kOhciPortLsda = 1u << 9;
inline constexpr uint32_t kOhciPortCsc = 1u << 16;
inline constexpr uint32_t kOhciPortPesc = 1u << 17;
inline constexpr uint32_t kOhciPortPrsc = 1u << 20;

/* OHCI Condition Codes (TD word 0 [31:28], OHCI 1.0a §4.3.3). */
inline constexpr uint32_t kOhciCcNoError = 0x0u;
inline constexpr uint32_t kOhciCcStall = 0x4u;
inline constexpr uint32_t kOhciCcDataUnderrun = 0x9u;
inline constexpr uint32_t kOhciCcNotAccessed = 0xFu;

/* OHCI TD Direction/PID (TD word 0 [20:19]). */
inline constexpr uint32_t kOhciTdPidSetup = 0u;
inline constexpr uint32_t kOhciTdPidOut = 1u;
inline constexpr uint32_t kOhciTdPidIn = 2u;

/* OHCI TD Data Toggle mode (TD word 0 [25:24]). */
inline constexpr uint32_t kOhciTdToggleCarry = 0u;
inline constexpr uint32_t kOhciTdToggleData0 = 2u;
inline constexpr uint32_t kOhciTdToggleData1 = 3u;

/* OHCI 1.0a §4.4 256-byte Host Controller Communications Area (HCCA). */
struct alignas(256) OhciHcca {
    volatile uint32_t int_table[32];
    volatile uint16_t frame_number;
    volatile uint16_t pad1;
    volatile uint32_t done_head;
    volatile uint8_t reserved[120];
};
static_assert(sizeof(OhciHcca) == 256u, "OHCI HCCA must be 256 bytes");

/* OHCI 1.0a §4.2 16-byte Endpoint Descriptor (ED). */
struct alignas(16) OhciEd {
    volatile uint32_t control;
    volatile uint32_t tail_p;
    volatile uint32_t head_p;
    volatile uint32_t next_ed;
};
static_assert(sizeof(OhciEd) == 16u, "OHCI ED must be 16 bytes");

/* OHCI 1.0a §4.3.1 16-byte General Transfer Descriptor (TD). */
struct alignas(16) OhciTd {
    volatile uint32_t control;
    volatile uint32_t cbp;
    volatile uint32_t next_td;
    volatile uint32_t be;
};
static_assert(sizeof(OhciTd) == 16u, "OHCI TD must be 16 bytes");

/* Encode OHCI ED word 0 (D=00 -> direction taken from TD). */
constexpr uint32_t encode_ed_control(uint8_t dev_addr, uint8_t ep_num, bool low_speed, uint16_t mps,
                                     bool skip) noexcept {
    return (static_cast<uint32_t>(dev_addr & 0x7Fu)) | (static_cast<uint32_t>(ep_num & 0x0Fu) << 7) |
           (low_speed ? (1u << 13) : 0u) | (skip ? (1u << 14) : 0u) |
           (static_cast<uint32_t>(mps & 0x7FFu) << 16);
}

/* Encode OHCI General TD word 0 (DI=0 flushes retired TDs to HCCA->done_head at frame end; CC=0xF).
 * OHCI 1.0a §4.3.1.2 suppresses HCCA->done_head writeback / WDH when DI=7. */
constexpr uint32_t encode_td_control(uint32_t pid, uint32_t toggle_mode, bool rounding) noexcept {
    return (rounding ? (1u << 18) : 0u) | ((pid & 0x3u) << 19) | (0u << 21) | ((toggle_mode & 0x3u) << 24) |
           (kOhciCcNotAccessed << 28);
}

/* Compute actual bytes transferred by a completed OHCI TD. */
constexpr uint32_t td_bytes_transferred(uint32_t req_len, uint32_t cbp, uint32_t be) noexcept {
    if (req_len == 0u) return 0u;
    if (cbp == 0u) return req_len;
    if (cbp > be) return req_len;
    const uint32_t rem = (be - cbp) + 1u;
    return (rem >= req_len) ? 0u : (req_len - rem);
}

/* Encode OHCI HcFmInterval from FrameInterval (12 MHz bit times, default 11999 = 0x2EDF). */
constexpr uint32_t encode_fm_interval(uint32_t fi, bool fit_toggle) noexcept {
    const uint32_t safe_fi = (fi >= 0x2A00u && fi <= 0x3200u) ? fi : 0x2EDFu;
    const uint32_t fsmps = ((safe_fi - 210u) * 6u) / 7u;
    return (fit_toggle ? (1u << 31) : 0u) | ((fsmps & 0x7FFFu) << 16) | (safe_fi & 0x3FFFu);
}

constexpr uint32_t encode_periodic_start(uint32_t fi) noexcept {
    const uint32_t safe_fi = (fi >= 0x2A00u && fi <= 0x3200u) ? fi : 0x2EDFu;
    return (safe_fi * 9u) / 10u;
}

/* Allocate the lowest unused USB device address in 1..kMaxUsbAddr, or 0 if all are in use.
 * Bit N of used_mask is set when address N is currently held by a root or hub-downstream device. */
constexpr uint8_t alloc_lowest_usb_addr(uint32_t used_mask) noexcept {
    for (uint8_t addr = 1u; addr <= kMaxUsbAddr; ++addr) {
        if ((used_mask & (1u << addr)) == 0u) return addr;
    }
    return 0u;
}

/* Decode a physical TD address retired on HCCA->done_head back to (slot, td_idx) within
 * a contiguous [base_pa, base_pa + max_slots * tds_per_slot * 16) interrupt TD table. */
constexpr bool decode_intr_td_pa(uint32_t td_pa, uint32_t base_pa, uint32_t max_slots, uint32_t tds_per_slot,
                                 uint32_t &out_slot, uint32_t &out_td_idx) noexcept {
    if (td_pa < base_pa || max_slots == 0u || tds_per_slot == 0u) return false;
    const uint32_t off = td_pa - base_pa;
    if ((off & 0xFu) != 0u) return false;
    const uint32_t idx = off >> 4;
    if (idx >= max_slots * tds_per_slot) return false;
    out_slot = idx / tds_per_slot;
    out_td_idx = idx % tds_per_slot;
    return true;
}

/* Parsed HID Interrupt-IN interface extracted from a USB Configuration Descriptor. */
struct ParsedHidInterface {
    uint8_t if_num;
    uint8_t proto; /* 1=boot keyboard, 2=boot mouse, 0=other HID */
    uint8_t ep_addr;
    uint8_t interval_ms;
    uint16_t ep_mps;
    uint16_t report_desc_len;
};

/* Parse up to max_out HID Interrupt-IN interfaces from a USB configuration descriptor blob.
 * Also sets *out_has_hub_if if any interface has bInterfaceClass == 0x09 (Hub). */
inline uint32_t parse_hid_interfaces(const uint8_t *cfg, uint32_t cfg_len, ParsedHidInterface *out,
                                     uint32_t max_out, bool *out_has_hub_if = nullptr) noexcept {
    if (out_has_hub_if) *out_has_hub_if = false;
    if (!cfg || cfg_len < 9u || !out || max_out == 0u) return 0u;

    uint32_t found = 0u;
    uint32_t pos = 0u;
    bool in_hid = false;
    uint8_t cur_if = 0u;
    uint8_t cur_proto = 0u;
    uint16_t cur_rep_len = 64u;

    while (pos + 2u <= cfg_len) {
        const uint8_t dlen = cfg[pos];
        const uint8_t dtype = cfg[pos + 1u];
        if (dlen < 2u || pos + dlen > cfg_len) break;

        if (dtype == 4u && dlen >= 9u) {
            cur_if = cfg[pos + 2u];
            const uint8_t if_cls = cfg[pos + 5u];
            cur_proto = cfg[pos + 7u];
            in_hid = (if_cls == 0x03u);
            if (if_cls == 0x09u && out_has_hub_if) *out_has_hub_if = true;
            cur_rep_len = 64u;
        } else if (dtype == 0x21u && in_hid && dlen >= 9u) {
            cur_rep_len = static_cast<uint16_t>(cfg[pos + 7u] | (static_cast<uint16_t>(cfg[pos + 8u]) << 8));
            if (cur_rep_len == 0u) cur_rep_len = 64u;
        } else if (dtype == 5u && in_hid && dlen >= 7u) {
            const uint8_t ep_addr = cfg[pos + 2u];
            const uint8_t ep_attr = cfg[pos + 3u] & 0x03u;
            const uint16_t ep_mps =
                static_cast<uint16_t>(cfg[pos + 4u] | (static_cast<uint16_t>(cfg[pos + 5u]) << 8)) & 0x7FFu;
            const uint8_t ep_ival = cfg[pos + 6u];
            if ((ep_addr & 0x80u) != 0u && ep_attr == 3u /* Interrupt IN */ && found < max_out) {
                out[found++] = {cur_if,
                                cur_proto,
                                ep_addr,
                                ep_ival ? ep_ival : static_cast<uint8_t>(8u),
                                ep_mps ? ep_mps : static_cast<uint16_t>(8u),
                                cur_rep_len};
                in_hid = false;
            }
        }
        pos += dlen;
    }
    return found;
}

/* Standard USB HID 1.11 Appendix B.1 Boot Keyboard Report Descriptor (64 bytes, unsigned Logical Max 255). */
inline constexpr uint8_t kBootKeyboardReportDesc[64] = {
    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x06,       /* Usage (Keyboard) */
    0xA1, 0x01,       /* Collection (Application) */
    0x05, 0x07,       /*   Usage Page (Keyboard/Keypad) */
    0x19, 0xE0,       /*   Usage Minimum (224) */
    0x29, 0xE7,       /*   Usage Maximum (231) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x08,       /*   Report Count (8) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) - Modifier byte */
    0x95, 0x01,       /*   Report Count (1) */
    0x75, 0x08,       /*   Report Size (8) */
    0x81, 0x01,       /*   Input (Const) - Reserved byte */
    0x95, 0x05,       /*   Report Count (5) */
    0x75, 0x01,       /*   Report Size (1) */
    0x05, 0x08,       /*   Usage Page (LEDs) */
    0x19, 0x01,       /*   Usage Minimum (1) */
    0x29, 0x05,       /*   Usage Maximum (5) */
    0x91, 0x02,       /*   Output (Data,Var,Abs) - LEDs */
    0x95, 0x01,       /*   Report Count (1) */
    0x75, 0x03,       /*   Report Size (3) */
    0x91, 0x01,       /*   Output (Const) - LED padding */
    0x95, 0x06,       /*   Report Count (6) */
    0x75, 0x08,       /*   Report Size (8) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x26, 0xFF, 0x00, /* Logical Maximum (255, unsigned) */
    0x05, 0x07,       /*   Usage Page (Keyboard/Keypad) */
    0x19, 0x00,       /*   Usage Minimum (0) */
    0x29, 0xFF,       /*   Usage Maximum (255) */
    0x81, 0x00,       /*   Input (Data,Array) */
    0xC0,             /* End Collection */
};

/* Standard USB HID 1.11 Appendix B.2 Boot Mouse Report Descriptor (50 bytes). */
inline constexpr uint8_t kBootMouseReportDesc[50] = {
    0x05, 0x01, /* Usage Page (Generic Desktop) */
    0x09, 0x02, /* Usage (Mouse) */
    0xA1, 0x01, /* Collection (Application) */
    0x09, 0x01, /*   Usage (Pointer) */
    0xA1, 0x00, /*   Collection (Physical) */
    0x05, 0x09, /*     Usage Page (Buttons) */
    0x19, 0x01, /*     Usage Minimum (1) */
    0x29, 0x03, /*     Usage Maximum (3) */
    0x15, 0x00, /*     Logical Minimum (0) */
    0x25, 0x01, /*     Logical Maximum (1) */
    0x95, 0x03, /*     Report Count (3) */
    0x75, 0x01, /*     Report Size (1) */
    0x81, 0x02, /*     Input (Data,Var,Abs) */
    0x95, 0x01, /*     Report Count (1) */
    0x75, 0x05, /*     Report Size (5) */
    0x81, 0x01, /*     Input (Const) */
    0x05, 0x01, /*     Usage Page (Generic Desktop) */
    0x09, 0x30, /*     Usage (X) */
    0x09, 0x31, /*     Usage (Y) */
    0x15, 0x81, /*     Logical Minimum (-127) */
    0x25, 0x7F, /*     Logical Maximum (127) */
    0x75, 0x08, /*     Report Size (8) */
    0x95, 0x02, /*     Report Count (2) */
    0x81, 0x06, /*     Input (Data,Var,Rel) */
    0xC0,       /*   End Collection */
    0xC0,       /* End Collection */
};

} // namespace malum::rk3588_usb2
