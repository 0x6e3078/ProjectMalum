#pragma once
/* Pure Radxa ROCK 5B (RK3588) USB 2.0 EHCI/OHCI + Innosilicon USB2PHY hardware definitions,
 * OHCI 1.0a descriptor/register helpers, and USB HID configuration descriptor parser.
 * Shared by rk3588_usb2_ohci.cpp and host C++20 unit tests.
 *
 * All RK3588 register bases, CRU clock/reset bits, and u2phy2/u2phy3 GRF offsets are verified
 * against upstream Linux v6.14:
 *   - drivers/clk/rockchip/clk-rk3588.c (CLKGATE_CON(42) bits 0..3, 10..13)
 *   - drivers/clk/rockchip/rst-rk3588.c (SOFTRST_CON(42/43/72), PMU1CRU_SOFTRST_CON04 bits 9..10)
 *   - drivers/phy/rockchip/phy-rockchip-inno-usb2.c (rk3588_phy_cfgs 0x8000/0xc000, rk3588_usb2phy_tuning)
 * and ROCK 5B DTB (u-boot-inindev-v2025.10-rock5b.bin):
 *   - usb_host0_ehci @ 0xfc800000, usb_host0_ohci @ 0xfc840000 (u2phy2 @ 0xfd5d8000, vcc5v0_sys)
 *   - usb_host1_ehci @ 0xfc880000, usb_host1_ohci @ 0xfc8c0000 (u2phy3 @ 0xfd5dc000, vcc5v0_host GPIO4_B0)
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::rk3588_usb2 {

/* Verified RK3588 USB 2.0 MMIO physical base addresses. */
inline constexpr uint64_t kEhci0Phys = 0xFC800000ULL;
inline constexpr uint64_t kOhci0Phys = 0xFC840000ULL;
inline constexpr uint64_t kEhci1Phys = 0xFC880000ULL;
inline constexpr uint64_t kOhci1Phys = 0xFC8C0000ULL;
inline constexpr uint64_t kU2Phy2GrfPhys = 0xFD5D8000ULL;
inline constexpr uint64_t kU2Phy3GrfPhys = 0xFD5DC000ULL;
inline constexpr uint64_t kCruPhys = 0xFD7C0000ULL;
inline constexpr uint64_t kPmu1CruPhys = 0xFD7F0000ULL;
inline constexpr uint64_t kGpio4Phys = 0xFEC50000ULL;

/* Collision-free 32-bit Low-DRAM DMA window for OHCI under --mem-gb 12:
 * sits cleanly above USB3 [0x50000000..0x54000000), VOP2 FB [0x54000000..0x55000000),
 * and Mali CSF/VM [0x55000000..0x552D0000). */
inline constexpr uint64_t kOhciLowDramPhys = 0x55300000ULL;
inline constexpr uint32_t kOhciArenaBytesPerHc = 0x10000u; /* 64 KiB per controller */
inline constexpr uint32_t kNumOhciControllers = 2u;
inline constexpr uint32_t kOhciLowDramBytes = kOhciArenaBytesPerHc * kNumOhciControllers; /* 128 KiB */

/* Rockchip HIWORD_UPDATE encoding: upper 16 bits are write-enable mask. */
constexpr uint32_t hiword_update(uint16_t val, uint16_t mask) noexcept {
    return (static_cast<uint32_t>(mask) << 16) | static_cast<uint32_t>(val & mask);
}

/* RK3588 CRU registers for USB 2.0 host controllers and u2phy2/u2phy3 GRF APB resets. */
inline constexpr uint32_t kCruClkGate42 = 0x0800u + 42u * 4u; /* 0x08A8 */
inline constexpr uint32_t kCruSoftRst42 = 0x0A00u + 42u * 4u; /* 0x0AA8 */
inline constexpr uint32_t kCruSoftRst43 = 0x0A00u + 43u * 4u; /* 0x0AAC */
inline constexpr uint32_t kCruSoftRst72 = 0x0A00u + 72u * 4u; /* 0x0B20 */

/* CLKGATE_CON(42): ACLK_USB_ROOT(0), HCLK_USB_ROOT(1), ACLK_USB(2), HCLK_USB(3),
 *                  HCLK_HOST0(10), HCLK_HOST_ARB0(11), HCLK_HOST1(12), HCLK_HOST_ARB1(13). */
inline constexpr uint16_t kUsb2ClkGate42Mask =
    (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13);

/* SOFTRST_CON(42): SRST_H_HOST0(10), SRST_H_HOST_ARB0(11), SRST_H_HOST1(12),
 *                  SRST_H_HOST_ARB1(13), SRST_C_USB2P0_HOST0(15). */
inline constexpr uint16_t kUsb2SoftRst42Mask = (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 15);

/* SOFTRST_CON(43): SRST_C_USB2P0_HOST1(0), SRST_HOST_UTMI0(1), SRST_HOST_UTMI1(2). */
inline constexpr uint16_t kUsb2SoftRst43Mask = (1u << 0) | (1u << 1) | (1u << 2);

/* SOFTRST_CON(72): SRST_P_USB2PHY_U2_0_GRF0(10), SRST_P_USB2PHY_U2_1_GRF0(11). */
inline constexpr uint16_t kUsb2SoftRst72Mask = (1u << 10) | (1u << 11);

/* PMU1CRU_SOFTRST_CON04 (0x0A10): SRST_OTGPHY_U2_0 (bit 9 -> u2phy2), SRST_OTGPHY_U2_1 (bit 10 -> u2phy3). */
inline constexpr uint32_t kPmu1CruSoftrstCon04 = 0x0A10u;
inline constexpr uint16_t kSrstOtgPhyU2_0Bit = 1u << 9;
inline constexpr uint16_t kSrstOtgPhyU2_1Bit = 1u << 10;

/* u2phy2_grf / u2phy3_grf offsets (USB2PHY_PORT_HOST in phy-rockchip-inno-usb2.c). */
inline constexpr uint32_t kU2PhyCon0 = 0x0000u; /* clkout_ctl: bit 0 (0=enable 480MHz, 1=disable) */
inline constexpr uint32_t kU2PhyCon1 = 0x0004u; /* HS DC voltage [11:8] = 0x9 (+5.89%) */
inline constexpr uint32_t kU2PhyCon2 = 0x0008u; /* bit 13=SIDDQ, bits [4:3]=pre-emph, bit 2=phy_sus (HOST!) */
inline constexpr uint32_t kU2PhyCon3 = 0x000Cu; /* bits [4:0]=suspend_cfg (0x14 for HOST ports) */
inline constexpr uint32_t kU2PhyStatus = 0x00C0u;

/* GPIO4_B0 = vcc5v0_host (active-high, supplies u2phy3_host). */
inline constexpr uint32_t kGpio4VbusBit = 1u << 8;

/* EHCI Operational register offsets (added to CAPLENGTH). */
inline constexpr uint32_t kEhciOpUsbCmd = 0x00u;
inline constexpr uint32_t kEhciOpUsbSts = 0x04u;
inline constexpr uint32_t kEhciOpConfigFlag = 0x40u;

/* OHCI 1.0a MMIO register offsets. */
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

/* HcControl bits */
inline constexpr uint32_t kOhciCtrlCbsr4to1 = 3u << 0;
inline constexpr uint32_t kOhciCtrlPle = 1u << 2;
inline constexpr uint32_t kOhciCtrlCle = 1u << 4;
inline constexpr uint32_t kOhciCtrlHcfsOp = 2u << 6;

/* HcCommandStatus bits */
inline constexpr uint32_t kOhciCmdHcr = 1u << 0;
inline constexpr uint32_t kOhciCmdClf = 1u << 1;

/* HcInterruptStatus / Disable bits */
inline constexpr uint32_t kOhciIntWdh = 1u << 1;
inline constexpr uint32_t kOhciIntSf = 1u << 2;
inline constexpr uint32_t kOhciIntAllMask = 0xC000007Fu;

/* HcRhStatus / HcRhPortStatus bits */
inline constexpr uint32_t kOhciRhLpsc = 1u << 16;
inline constexpr uint32_t kOhciPortCcs = 1u << 0;
inline constexpr uint32_t kOhciPortPes = 1u << 1;
inline constexpr uint32_t kOhciPortPrs = 1u << 4;
inline constexpr uint32_t kOhciPortPps = 1u << 8;
inline constexpr uint32_t kOhciPortLsda = 1u << 9;
inline constexpr uint32_t kOhciPortCsc = 1u << 16;
inline constexpr uint32_t kOhciPortPesc = 1u << 17;
inline constexpr uint32_t kOhciPortPrsc = 1u << 20;

/* OHCI Condition Codes (TD control [31:28]). */
inline constexpr uint32_t kOhciCcNoError = 0x0u;
inline constexpr uint32_t kOhciCcStall = 0x4u;
inline constexpr uint32_t kOhciCcDataUnderrun = 0x9u;
inline constexpr uint32_t kOhciCcNotAccessed = 0xFu;

/* OHCI TD Direction/PID (TD control [20:19]). */
inline constexpr uint32_t kOhciTdPidSetup = 0u;
inline constexpr uint32_t kOhciTdPidOut = 1u;
inline constexpr uint32_t kOhciTdPidIn = 2u;

/* OHCI TD Data Toggle mode (TD control [25:24]). */
inline constexpr uint32_t kOhciTdToggleCarry = 0u;
inline constexpr uint32_t kOhciTdToggleData0 = 2u;
inline constexpr uint32_t kOhciTdToggleData1 = 3u;

/* OHCI 1.0a 256-byte HCCA structure. */
struct alignas(256) OhciHcca {
    volatile uint32_t int_table[32];
    volatile uint16_t frame_number;
    volatile uint16_t pad1;
    volatile uint32_t done_head;
    volatile uint8_t reserved[120];
};
static_assert(sizeof(OhciHcca) == 256u, "OHCI HCCA must be 256 bytes");

/* OHCI 1.0a 16-byte Endpoint Descriptor (ED). */
struct alignas(16) OhciEd {
    volatile uint32_t control;
    volatile uint32_t tail_p;
    volatile uint32_t head_p;
    volatile uint32_t next_ed;
};
static_assert(sizeof(OhciEd) == 16u, "OHCI ED must be 16 bytes");

/* OHCI 1.0a 16-byte General Transfer Descriptor (TD). */
struct alignas(16) OhciTd {
    volatile uint32_t control;
    volatile uint32_t cbp;
    volatile uint32_t next_td;
    volatile uint32_t be;
};
static_assert(sizeof(OhciTd) == 16u, "OHCI TD must be 16 bytes");

/* Pure OHCI ED word 0 encoder (D=00 -> direction from TD). */
constexpr uint32_t encode_ed_control(uint8_t dev_addr, uint8_t ep_num, bool low_speed, uint16_t mps,
                                     bool skip) noexcept {
    return (static_cast<uint32_t>(dev_addr & 0x7Fu)) | (static_cast<uint32_t>(ep_num & 0x0Fu) << 7) |
           (low_speed ? (1u << 13) : 0u) | (skip ? (1u << 14) : 0u) |
           (static_cast<uint32_t>(mps & 0x7FFu) << 16);
}

/* Pure OHCI General TD word 0 encoder (DI=0 flush to HCCA->done_head at end of frame, CC=0xF NotAccessed).
 * Note: OHCI 1.0a §4.3.1.2 suppresses HCCA->done_head writeback / WDH status when DI=7. */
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

/* Pure OHCI HcFmInterval computation from FrameInterval (12 MHz bit times, default 11999 = 0x2EDF). */
constexpr uint32_t encode_fm_interval(uint32_t fi, bool fit_toggle) noexcept {
    const uint32_t safe_fi = (fi >= 0x2A00u && fi <= 0x3200u) ? fi : 0x2EDFu;
    const uint32_t fsmps = ((safe_fi - 210u) * 6u) / 7u;
    return (fit_toggle ? (1u << 31) : 0u) | ((fsmps & 0x7FFFu) << 16) | (safe_fi & 0x3FFFu);
}

constexpr uint32_t encode_periodic_start(uint32_t fi) noexcept {
    const uint32_t safe_fi = (fi >= 0x2A00u && fi <= 0x3200u) ? fi : 0x2EDFu;
    return (safe_fi * 9u) / 10u;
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
                out[found++] = {cur_if, cur_proto, ep_addr, ep_ival ? ep_ival : static_cast<uint8_t>(8u),
                                ep_mps ? ep_mps : static_cast<uint16_t>(8u), cur_rep_len};
                in_hid = false;
            }
        }
        pos += dlen;
    }
    return found;
}

/* Standard USB HID 1.11 Boot Keyboard Report Descriptor (63 bytes, unsigned 2-byte Logical Max 0x00FF). */
inline constexpr uint8_t kBootKeyboardReportDesc[64] = {
    0x05, 0x01, /* Usage Page (Generic Desktop) */
    0x09, 0x06, /* Usage (Keyboard) */
    0xA1, 0x01, /* Collection (Application) */
    0x05, 0x07, /*   Usage Page (Keyboard/Keypad) */
    0x19, 0xE0, /*   Usage Minimum (224) */
    0x29, 0xE7, /*   Usage Maximum (231) */
    0x15, 0x00, /*   Logical Minimum (0) */
    0x25, 0x01, /*   Logical Maximum (1) */
    0x75, 0x01, /*   Report Size (1) */
    0x95, 0x08, /*   Report Count (8) */
    0x81, 0x02, /*   Input (Data,Var,Abs) - Modifier byte */
    0x95, 0x01, /*   Report Count (1) */
    0x75, 0x08, /*   Report Size (8) */
    0x81, 0x01, /*   Input (Const) - Reserved byte */
    0x95, 0x05, /*   Report Count (5) */
    0x75, 0x01, /*   Report Size (1) */
    0x05, 0x08, /*   Usage Page (LEDs) */
    0x19, 0x01, /*   Usage Minimum (1) */
    0x29, 0x05, /*   Usage Maximum (5) */
    0x91, 0x02, /*   Output (Data,Var,Abs) - LEDs */
    0x95, 0x01, /*   Report Count (1) */
    0x75, 0x03, /*   Report Size (3) */
    0x91, 0x01, /*   Output (Const) - LED padding */
    0x95, 0x06, /*   Report Count (6) */
    0x75, 0x08, /*   Report Size (8) */
    0x15, 0x00, /*   Logical Minimum (0) */
    0x26, 0xFF, 0x00, /* Logical Maximum (255, unsigned) */
    0x05, 0x07, /*   Usage Page (Keyboard/Keypad) */
    0x19, 0x00, /*   Usage Minimum (0) */
    0x29, 0xFF, /*   Usage Maximum (255) */
    0x81, 0x00, /*   Input (Data,Array) */
    0xC0,       /* End Collection */
};

/* Standard USB HID 1.11 Boot Mouse Report Descriptor (50 bytes). */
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
