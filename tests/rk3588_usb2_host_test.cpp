// SPDX-License-Identifier: MIT
/* Host C++20 unit tests for RK3588 USB 2.0 OHCI protocol helpers and HID descriptor parser.
 * Uses active CHECK() assertions that stay enabled under Release (-O2 -DNDEBUG). */

#include <stdio.h>

#include "rk3588_power_proto.hpp"
#include "rk3588_usb2_ohci_proto.hpp"

using namespace malum::rk3588_usb2;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

int main() {
    /* 1. RK3588 TRM CRU / PMU1CRU / USB2PHY GRF register offsets & HIWORD_UPDATE encoding. */
    CHECK(kCruClkGate42 == 0x08A8u);
    CHECK(kCruSoftRst42 == 0x0AA8u);
    CHECK(kCruSoftRst43 == 0x0AACu);
    CHECK(kCruSoftRst72 == 0x0B20u);
    CHECK(kUsb2ClkGate42Mask == 0x3C0Fu);
    CHECK(kUsb2SoftRst42Mask == 0xBC00u);
    CHECK(kUsb2SoftRst43Mask == 0x0007u);
    CHECK(kUsb2SoftRst72Mask == 0x0C00u);
    CHECK(kPmu1CruSoftrstCon04 == 0x0A10u);
    CHECK(kSrstOtgPhyU2_0Bit == (1u << 9));
    CHECK(kSrstOtgPhyU2_1Bit == (1u << 10));
    CHECK(kU2PhyCon2 == 0x0008u);
    CHECK(kU2PhyCon2SiddqBit == (1u << 13));
    CHECK(kU2PhyStatus == 0x00C0u);
    CHECK(hiword_update(0u, kUsb2ClkGate42Mask) == 0x3C0F0000u);
    CHECK(hiword_update(0x0200u, 0x0200u) == 0x02000200u);
    CHECK(hiword_update(0xFFFFu, 0x000Fu) == 0x000F000Fu);

    /* 1b. PD_USB power-domain reachability (PMU_BISR_STS4 bit 25, PMU_BIU_IDLE_STS0 bit 20). */
    CHECK(malum::rk3588_power::reachable(malum::rk3588_power::kUsb, 1u << 25, 0u));
    CHECK(!malum::rk3588_power::reachable(malum::rk3588_power::kUsb, 0u, 0u));
    CHECK(!malum::rk3588_power::reachable(malum::rk3588_power::kUsb, 1u << 25, 1u << 20));

    /* 2. 32-bit Low-DRAM OHCI DMA slice inside platform::kDmaPhys (0x42200000 + 13 MiB, behind Ethernet). */
    CHECK(kOhciDmaOffset == 0x200000ULL);
    CHECK(kOhciLowDramBytes == 0x20000u);
    CHECK(kOhciDmaOffset + kOhciLowDramBytes <= 0xD00000ULL);

    /* 2b. Lowest-free USB address allocator: reuses freed addresses across 25+ plug/unplug cycles. */
    uint32_t used = 1u << 1; /* soldered-on root hub holds address 1 */
    for (int cycle = 0; cycle < 25; ++cycle) {
        const uint8_t a = alloc_lowest_usb_addr(used);
        CHECK(a == 2u);
        used |= (1u << a);
        CHECK(alloc_lowest_usb_addr(used) == 3u);
        used &= ~(1u << a); /* keyboard unplugged -> address 2 freed */
    }
    CHECK(alloc_lowest_usb_addr(0u) == 1u);
    CHECK(alloc_lowest_usb_addr(0xFFFEu) == 0u); /* all 1..15 in use */

    /* 3. OHCI 1.0a ED & TD bitfield encodings. */
    const uint32_t ed_ls_kbd = encode_ed_control(3u, 1u, true, 8u, false);
    CHECK((ed_ls_kbd & 0x7Fu) == 3u);
    CHECK(((ed_ls_kbd >> 7) & 0xFu) == 1u);
    CHECK(((ed_ls_kbd >> 13) & 1u) == 1u); /* Low-Speed */
    CHECK(((ed_ls_kbd >> 14) & 1u) == 0u); /* sKip = 0 */
    CHECK(((ed_ls_kbd >> 16) & 0x7FFu) == 8u);

    const uint32_t ed_fs_skip = encode_ed_control(0u, 0u, false, 64u, true);
    CHECK(((ed_fs_skip >> 13) & 1u) == 0u); /* Full-Speed */
    CHECK(((ed_fs_skip >> 14) & 1u) == 1u); /* sKip = 1 */
    CHECK(((ed_fs_skip >> 16) & 0x7FFu) == 64u);

    const uint32_t td_setup = encode_td_control(kOhciTdPidSetup, kOhciTdToggleData0, false);
    CHECK(((td_setup >> 18) & 1u) == 0u);
    CHECK(((td_setup >> 19) & 3u) == 0u);
    CHECK(((td_setup >> 21) & 7u) == 0u); /* DI = 0 for HCCA->done_head writeback */
    CHECK(((td_setup >> 24) & 3u) == 2u); /* DATA0 */
    CHECK(((td_setup >> 28) & 0xFu) == 0xFu);

    const uint32_t td_in = encode_td_control(kOhciTdPidIn, kOhciTdToggleCarry, true);
    CHECK(((td_in >> 18) & 1u) == 1u); /* bufferRounding */
    CHECK(((td_in >> 19) & 3u) == 2u); /* IN */
    CHECK(((td_in >> 24) & 3u) == 0u); /* ED toggle carry */

    /* 4. OHCI transferred-byte accounting (full, short packet, zero-byte, ZLP, invalid cbp > be). */
    CHECK(td_bytes_transferred(64u, 0u, 0x55300C3Fu) == 64u);
    CHECK(td_bytes_transferred(64u, 0x55300C08u, 0x55300C3Fu) == 8u);
    CHECK(td_bytes_transferred(64u, 0x55300C00u, 0x55300C3Fu) == 0u);
    CHECK(td_bytes_transferred(0u, 0u, 0u) == 0u);
    CHECK(td_bytes_transferred(8u, 0x55300C40u, 0x55300C3Fu) == 8u);

    /* 5. Frame interval & periodic start calculations (in-range and out-of-range fallback). */
    CHECK(encode_fm_interval(0x2EDFu, true) == 0xA7782EDFu);
    CHECK(encode_fm_interval(0u, false) == 0x27782EDFu);
    CHECK(encode_fm_interval(0x3FFF, false) == 0x27782EDFu);
    CHECK(encode_periodic_start(0x2EDFu) == 0x2A2Fu);
    CHECK(encode_periodic_start(0u) == 0x2A2Fu);

    /* 6. Composite USB HID configuration descriptor parsing (Keyboard + Mouse; skips OUT EP). */
    const uint8_t cfg[] = {
        /* Config descriptor (9B) */
        9,
        2,
        59,
        0,
        2,
        1,
        0,
        0xA0,
        50,
        /* Interface 0: Boot Keyboard (HID class=3, sub=1, proto=1) */
        9,
        4,
        0,
        0,
        1,
        3,
        1,
        1,
        0,
        /* HID descriptor (9B, report descriptor length = 65 = 0x0041) */
        9,
        0x21,
        0x11,
        0x01,
        0,
        1,
        0x22,
        0x41,
        0x00,
        /* Endpoint IN 0x81 Interrupt, MPS=8, interval=10ms */
        7,
        5,
        0x81,
        0x03,
        0x08,
        0x00,
        10,
        /* Interface 1: Boot Mouse (HID class=3, sub=1, proto=2) */
        9,
        4,
        1,
        0,
        2,
        3,
        1,
        2,
        0,
        /* HID descriptor (9B, report descriptor length = 52 = 0x0034) */
        9,
        0x21,
        0x11,
        0x01,
        0,
        1,
        0x22,
        0x34,
        0x00,
        /* Endpoint OUT 0x02 Interrupt (must be ignored) */
        7,
        5,
        0x02,
        0x03,
        0x08,
        0x00,
        10,
        /* Endpoint IN 0x82 Interrupt, MPS=16, interval=4ms */
        7,
        5,
        0x82,
        0x03,
        0x10,
        0x00,
        4,
    };
    ParsedHidInterface ifs[4] = {};
    bool has_hub = true;
    const uint32_t n = parse_hid_interfaces(cfg, sizeof(cfg), ifs, 4u, &has_hub);
    CHECK(n == 2u);
    CHECK(!has_hub);
    CHECK(ifs[0].if_num == 0u && ifs[0].proto == 1u && ifs[0].ep_addr == 0x81u && ifs[0].ep_mps == 8u &&
          ifs[0].report_desc_len == 65u && ifs[0].interval_ms == 10u);
    CHECK(ifs[1].if_num == 1u && ifs[1].proto == 2u && ifs[1].ep_addr == 0x82u && ifs[1].ep_mps == 16u &&
          ifs[1].report_desc_len == 52u && ifs[1].interval_ms == 4u);

    /* 7. Hub interface detection and truncated/malformed input safety. */
    const uint8_t hub_cfg[] = {
        9, 2, 25, 0, 1, 1, 0, 0xE0, 0, 9, 4, 0, 0, 1, 0x09, 0, 0, 0, 7, 5, 0x81, 0x03, 0x01, 0x00, 12,
    };
    CHECK(parse_hid_interfaces(hub_cfg, sizeof(hub_cfg), ifs, 4u, &has_hub) == 0u);
    CHECK(has_hub);

    const uint8_t bad_zero_len[] = {9, 2, 12, 0, 1, 1, 0, 0x80, 50, 0, 4};
    CHECK(parse_hid_interfaces(bad_zero_len, sizeof(bad_zero_len), ifs, 4u, &has_hub) == 0u);
    const uint8_t bad_trunc[] = {9, 2, 12, 0, 1, 1, 0, 0x80, 50, 20, 4};
    CHECK(parse_hid_interfaces(bad_trunc, sizeof(bad_trunc), ifs, 4u, &has_hub) == 0u);
    CHECK(parse_hid_interfaces(nullptr, 0u, ifs, 4u, &has_hub) == 0u);
    CHECK(parse_hid_interfaces(cfg, sizeof(cfg), nullptr, 4u, &has_hub) == 0u);
    CHECK(parse_hid_interfaces(cfg, sizeof(cfg), ifs, 0u, &has_hub) == 0u);

    /* 8. Fallback Boot Keyboard & Boot Mouse report descriptors end with End Collection (0xC0). */
    CHECK(kBootKeyboardReportDesc[sizeof(kBootKeyboardReportDesc) - 1u] == 0xC0u);
    CHECK(kBootMouseReportDesc[sizeof(kBootMouseReportDesc) - 1u] == 0xC0u);

    /* 9. OHCI HCCA->done_head Interrupt TD physical address decoder (8 slots x 4-TD ring). */
    const uint32_t base = 0x55300300u;
    uint32_t slot = 99u, td_i = 99u;
    CHECK(decode_intr_td_pa(base, base, 8u, 4u, slot, td_i) && slot == 0u && td_i == 0u);
    CHECK(decode_intr_td_pa(base + (3u * 4u + 2u) * 16u, base, 8u, 4u, slot, td_i) && slot == 3u &&
          td_i == 2u);
    CHECK(decode_intr_td_pa(base + (7u * 4u + 3u) * 16u, base, 8u, 4u, slot, td_i) && slot == 7u &&
          td_i == 3u);
    /* Reject out-of-range, unaligned, zero-capacity, and control TD addresses. */
    CHECK(!decode_intr_td_pa(base - 16u, base, 8u, 4u, slot, td_i));
    CHECK(!decode_intr_td_pa(base + 32u * 16u, base, 8u, 4u, slot, td_i));
    CHECK(!decode_intr_td_pa(base + 4u, base, 8u, 4u, slot, td_i));
    CHECK(!decode_intr_td_pa(base, base, 0u, 4u, slot, td_i));
    CHECK(!decode_intr_td_pa(base, base, 8u, 0u, slot, td_i));

    return 0;
}
