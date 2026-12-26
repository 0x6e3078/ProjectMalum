"""Host unit tests for RK3588 USB 2.0 OHCI protocol helpers and HID descriptor parser."""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)
    return env


def _compile_and_run_cpp(cpp_src: str, name: str) -> None:
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / f"{name}.cpp"
        src.write_text(cpp_src)
        for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
            exe = Path(td) / f"{name}_{tag}"
            subprocess.run(
                [
                    "clang++",
                    "-std=c++20",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    *flags,
                    f"-I{ROOT / 'malum-kext'}",
                    str(src),
                    "-o",
                    str(exe),
                ],
                env=_clean_env(),
                check=True,
            )
            subprocess.run([str(exe)], env=_clean_env(), check=True)


class TestRk3588Usb2OhciProto(unittest.TestCase):
    def test_ohci_proto_and_hid_parser_debug_and_release(self) -> None:
        cpp_src = r"""
#include "rk3588_usb2_ohci_proto.hpp"
using namespace malum::rk3588_usb2;
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)

int main() {
    // 1. RK3588 CRU / PMU1CRU / u2phy2/3 register addresses (verified against Linux v6.14)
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
    CHECK(hiword_update(0u, kUsb2ClkGate42Mask) == 0x3C0F0000u);
    CHECK(hiword_update(0x0014u, 0x001Fu) == 0x001F0014u);

    // 2. Collision-free 32-bit Low-DRAM OHCI window (above Mali 0x552D0000, < 4 GiB)
    CHECK(kOhciLowDramPhys == 0x55300000ULL);
    CHECK(kOhciLowDramBytes == 0x20000u);
    CHECK(kOhciLowDramPhys + kOhciLowDramBytes < 0x100000000ULL);

    // 3. OHCI 1.0a ED & TD bitfield encodings
    const uint32_t ed_ls_kbd = encode_ed_control(3u, 1u, true, 8u, false);
    CHECK((ed_ls_kbd & 0x7Fu) == 3u);
    CHECK(((ed_ls_kbd >> 7) & 0xFu) == 1u);
    CHECK(((ed_ls_kbd >> 13) & 1u) == 1u);   // Low-Speed
    CHECK(((ed_ls_kbd >> 14) & 1u) == 0u);   // sKip=0
    CHECK(((ed_ls_kbd >> 16) & 0x7FFu) == 8u);

    const uint32_t ed_fs_skip = encode_ed_control(0u, 0u, false, 64u, true);
    CHECK(((ed_fs_skip >> 13) & 1u) == 0u);  // Full-Speed
    CHECK(((ed_fs_skip >> 14) & 1u) == 1u);  // sKip=1
    CHECK(((ed_fs_skip >> 16) & 0x7FFu) == 64u);

    const uint32_t td_setup = encode_td_control(kOhciTdPidSetup, kOhciTdToggleData0, false);
    CHECK(((td_setup >> 18) & 1u) == 0u);
    CHECK(((td_setup >> 19) & 3u) == 0u);
    CHECK(((td_setup >> 21) & 7u) == 0u);   // DI=0 so OHCI writes HCCA->done_head & sets WDH
    CHECK(((td_setup >> 24) & 3u) == 2u);
    CHECK(((td_setup >> 28) & 0xFu) == 0xFu);

    const uint32_t td_in = encode_td_control(kOhciTdPidIn, kOhciTdToggleCarry, true);
    CHECK(((td_in >> 18) & 1u) == 1u);       // bufferRounding
    CHECK(((td_in >> 19) & 3u) == 2u);       // IN
    CHECK(((td_in >> 24) & 3u) == 0u);       // use ED toggle carry

    // 4. OHCI transferred-byte accounting (full, short packet, zero-byte, ZLP)
    CHECK(td_bytes_transferred(64u, 0u, 0x55300C3Fu) == 64u);
    CHECK(td_bytes_transferred(64u, 0x55300C08u, 0x55300C3Fu) == 8u);
    CHECK(td_bytes_transferred(64u, 0x55300C00u, 0x55300C3Fu) == 0u);
    CHECK(td_bytes_transferred(0u, 0u, 0u) == 0u);

    // 5. Frame interval & periodic start calculations
    CHECK(encode_fm_interval(0x2EDFu, true) == 0xA7782EDFu);
    CHECK(encode_fm_interval(0u, false) == 0x27782EDFu);
    CHECK(encode_periodic_start(0x2EDFu) == 0x2A2Fu);

    // 6. Composite USB HID configuration descriptor parsing (Keyboard + Mouse + malformed tail)
    const uint8_t cfg[] = {
        // Config descriptor (9B)
        9, 2, 59, 0, 2, 1, 0, 0xA0, 50,
        // Interface 0: Boot Keyboard (HID class=3, sub=1, proto=1)
        9, 4, 0, 0, 1, 3, 1, 1, 0,
        // HID descriptor (9B, report descriptor length = 65 = 0x0041)
        9, 0x21, 0x11, 0x01, 0, 1, 0x22, 0x41, 0x00,
        // Endpoint IN 0x81 Interrupt, MPS=8, interval=10ms
        7, 5, 0x81, 0x03, 0x08, 0x00, 10,
        // Interface 1: Boot Mouse (HID class=3, sub=1, proto=2)
        9, 4, 1, 0, 2, 3, 1, 2, 0,
        // HID descriptor (9B, report descriptor length = 52 = 0x0034)
        9, 0x21, 0x11, 0x01, 0, 1, 0x22, 0x34, 0x00,
        // Endpoint OUT 0x02 Interrupt (must be skipped!)
        7, 5, 0x02, 0x03, 0x08, 0x00, 10,
        // Endpoint IN 0x82 Interrupt, MPS=16, interval=4ms
        7, 5, 0x82, 0x03, 0x10, 0x00, 4,
    };
    ParsedHidInterface ifs[4] = {};
    bool has_hub = true;
    const uint32_t n = parse_hid_interfaces(cfg, sizeof(cfg), ifs, 4u, &has_hub);
    CHECK(n == 2u);
    CHECK(!has_hub);
    CHECK(ifs[0].if_num == 0u && ifs[0].proto == 1u && ifs[0].ep_addr == 0x81u &&
          ifs[0].ep_mps == 8u && ifs[0].report_desc_len == 65u && ifs[0].interval_ms == 10u);
    CHECK(ifs[1].if_num == 1u && ifs[1].proto == 2u && ifs[1].ep_addr == 0x82u &&
          ifs[1].ep_mps == 16u && ifs[1].report_desc_len == 52u && ifs[1].interval_ms == 4u);

    // 7. Hub interface detection and truncated/malformed input safety
    const uint8_t hub_cfg[] = {
        9, 2, 25, 0, 1, 1, 0, 0xE0, 0,
        9, 4, 0, 0, 1, 0x09, 0, 0, 0,
        7, 5, 0x81, 0x03, 0x01, 0x00, 12,
    };
    CHECK(parse_hid_interfaces(hub_cfg, sizeof(hub_cfg), ifs, 4u, &has_hub) == 0u);
    CHECK(has_hub);
    const uint8_t bad_cfg[] = {9, 2, 12, 0, 1, 1, 0, 0x80, 50, 0, 4}; // zero-length descriptor!
    CHECK(parse_hid_interfaces(bad_cfg, sizeof(bad_cfg), ifs, 4u, &has_hub) == 0u);
    CHECK(parse_hid_interfaces(nullptr, 0u, ifs, 4u, &has_hub) == 0u);

    // 8. Fallback Boot Keyboard & Boot Mouse report descriptors end with End Collection (0xC0)
    CHECK(kBootKeyboardReportDesc[sizeof(kBootKeyboardReportDesc) - 1u] == 0xC0u);
    CHECK(kBootMouseReportDesc[sizeof(kBootMouseReportDesc) - 1u] == 0xC0u);

    // 9. OHCI HCCA->done_head Interrupt TD physical address decoder (8 slots x 4-TD ring)
    const uint32_t base = 0x55300300u;
    uint32_t slot = 99u, td_i = 99u;
    CHECK(decode_intr_td_pa(base, base, 8u, 4u, slot, td_i) && slot == 0u && td_i == 0u);
    CHECK(decode_intr_td_pa(base + (3u * 4u + 2u) * 16u, base, 8u, 4u, slot, td_i) && slot == 3u && td_i == 2u);
    CHECK(decode_intr_td_pa(base + (7u * 4u + 3u) * 16u, base, 8u, 4u, slot, td_i) && slot == 7u && td_i == 3u);
    // Reject out-of-range, unaligned, and control TD addresses
    CHECK(!decode_intr_td_pa(base - 16u, base, 8u, 4u, slot, td_i));
    CHECK(!decode_intr_td_pa(base + 32u * 16u, base, 8u, 4u, slot, td_i));
    CHECK(!decode_intr_td_pa(base + 4u, base, 8u, 4u, slot, td_i));
    return 0;
}
"""
        _compile_and_run_cpp(cpp_src, "test_rk3588_usb2")


if __name__ == "__main__":
    unittest.main()
