"""Host tests for malum-kext FairPlayIOKit RO/RX/RW layout, overflow checks,
per-file optimisation policy, --brk-test-ro mode, and kernelcache byte-identity."""

import importlib.util
import struct
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
BUILD_SCRIPT = REPO_ROOT / "malum-kext" / "build_malum_kext.py"

# macOS 27.2.1 vma2_arm64.img FairPlayIOKit and UDF segment bounds (from fileset headers)
FAIRPLAY_TEXT_EXEC_START = 0xfffffe0008c5b0d0
FAIRPLAY_TEXT_EXEC_END = 0xfffffe0008df73f4
FAIRPLAY_DATA_START = 0xfffffe000ad18210
FAIRPLAY_DATA_END = 0xfffffe000ad24328
EL1_SHIM_START = 0xfffffe0008d80000
EL1_SHIM_END = 0xfffffe0008d88000
UDF_TEXT_EXEC_START = 0xfffffe0009e8f540
UDF_TEXT_EXEC_END = 0xfffffe0009ec015c
UDF_DATA_START = 0xfffffe000ae1d9b0
UDF_DATA_END = 0xfffffe000ae1f7a5


def _load_build_mod():
    spec = importlib.util.spec_from_file_location("build_malum_kext_layout_test", BUILD_SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestKextLayout(unittest.TestCase):
    def setUp(self):
        self.mod = _load_build_mod()

    def test_region_constants_aligned_non_overlapping_and_inside_fairplay(self):
        m = self.mod
        self.assertEqual(m.KEXT_RO_VA, 0xfffffe0008d00000)
        self.assertEqual(m.KEXT_RO_MAX, 0x7f000)
        self.assertEqual(m.KEXT_RX_VA, 0xfffffe0008d88000)
        self.assertEqual(m.KEXT_RX_MAX, 0x6f000)
        self.assertEqual(m.KEXT_RW_VA, 0xfffffe000ad1e000)
        self.assertEqual(m.KEXT_RW_MAX, 0x6000)

        for va in (m.KEXT_RO_VA, m.KEXT_RX_VA, m.KEXT_RW_VA):
            self.assertEqual(va & 0xfff, 0)

        # RO and RX stay strictly inside FairPlayIOKit __TEXT_EXEC and do not touch the EL1 shim
        self.assertGreaterEqual(m.KEXT_RO_VA, FAIRPLAY_TEXT_EXEC_START)
        self.assertLessEqual(m.KEXT_RO_VA + m.KEXT_RO_MAX, EL1_SHIM_START)
        self.assertGreaterEqual(m.KEXT_RX_VA, EL1_SHIM_END)
        self.assertLessEqual(m.KEXT_RX_VA + m.KEXT_RX_MAX, FAIRPLAY_TEXT_EXEC_END)

        # RW stays strictly inside FairPlayIOKit __DATA
        self.assertGreaterEqual(m.KEXT_RW_VA, FAIRPLAY_DATA_START)
        self.assertLessEqual(m.KEXT_RW_VA + m.KEXT_RW_MAX, FAIRPLAY_DATA_END)

        # UDF is completely disjoint from all three regions
        for va, sz in (
            (m.KEXT_RO_VA, m.KEXT_RO_MAX),
            (m.KEXT_RX_VA, m.KEXT_RX_MAX),
            (m.KEXT_RW_VA, m.KEXT_RW_MAX),
        ):
            self.assertTrue(va + sz <= UDF_TEXT_EXEC_START or va >= UDF_TEXT_EXEC_END)
            self.assertTrue(va + sz <= UDF_DATA_START or va >= UDF_DATA_END)

    def test_optimisation_policy_covers_hot_cold_and_default_paths(self):
        m = self.mod
        all_sources = set(m.SOURCES)
        self.assertTrue(m.SPEED_OPT_SOURCES.issubset(all_sources))
        self.assertTrue(m.COMPACT_OPT_SOURCES.issubset(all_sources))
        self.assertTrue(m.SPEED_OPT_SOURCES.isdisjoint(m.COMPACT_OPT_SOURCES))

        # Block I/O, Ethernet, xHCI, SDHCI, and mailbox stay at -O2
        for hot in (
            "vc_mailbox.cpp",
            "sdhci_bcm2712.cpp",
            "nvme_bcm2712.cpp",
            "eth_rp1_macb.cpp",
            "usb_storage_rp1.cpp",
            "xhci_rp1.cpp",
            "apple_usb.cpp",
        ):
            self.assertEqual(m.opt_flag_for_source(hot), "-O2")

        # Cold, init-only, and opt-in modules use -Oz
        for cold in (
            "boot_device.cpp",
            "sysinfo_pi5.cpp",
            "bluetooth_cyw43455.cpp",
            "hdmi_audio_bcm2712.cpp",
            "header_rp1.cpp",
            "wifi_native.cpp",
            "malum_pi5_entry.cpp",
        ):
            self.assertEqual(m.opt_flag_for_source(cold), "-Oz")

        # Remaining active drivers use -Os
        for mid in ("v3d71_hw.cpp", "display_bcm2712.cpp", "iomfb_pi5.cpp"):
            self.assertEqual(m.opt_flag_for_source(mid), "-Os")

    def test_validate_region_sizes_accepts_bounds_and_empty_ro(self):
        m = self.mod
        m.validate_region_sizes(
            ro_len=m.KEXT_RO_MAX,
            ro_span=m.KEXT_RO_MAX,
            rx_len=m.KEXT_RX_MAX,
            rx_span=m.KEXT_RX_MAX,
            rw_span=m.KEXT_RW_MAX,
        )
        # Empty RO is valid (used by --brk-test-ro)
        m.validate_region_sizes(
            ro_len=0,
            ro_span=0,
            rx_len=0x1000,
            rx_span=0x1000,
            rw_span=0x100,
        )

    def test_validate_region_sizes_rejects_ro_overflow(self):
        m = self.mod
        with self.assertRaises(ValueError):
            m.validate_region_sizes(
                ro_len=m.KEXT_RO_MAX + 4,
                ro_span=m.KEXT_RO_MAX + 4,
                rx_len=0x1000,
                rx_span=0x1000,
                rw_span=0x100,
            )
        with self.assertRaises(ValueError):
            m.validate_region_sizes(
                ro_len=0x100,
                ro_span=m.KEXT_RO_MAX + 1,
                rx_len=0x1000,
                rx_span=0x1000,
                rw_span=0x100,
            )

    def test_validate_region_sizes_rejects_rx_overflow(self):
        m = self.mod
        with self.assertRaises(ValueError):
            m.validate_region_sizes(
                ro_len=0x1000,
                ro_span=0x1000,
                rx_len=m.KEXT_RX_MAX + 4,
                rx_span=m.KEXT_RX_MAX + 4,
                rw_span=0x100,
            )
        with self.assertRaises(ValueError):
            m.validate_region_sizes(
                ro_len=0x1000,
                ro_span=0x1000,
                rx_len=0,
                rx_span=0,
                rw_span=0x100,
            )

    def test_validate_region_sizes_rejects_rw_overflow(self):
        m = self.mod
        with self.assertRaises(ValueError):
            m.validate_region_sizes(
                ro_len=0x1000,
                ro_span=0x1000,
                rx_len=0x1000,
                rx_span=0x1000,
                rw_span=m.KEXT_RW_MAX + 1,
            )

    def test_generate_linker_script_normal_and_brk_test_ro(self):
        m = self.mod
        ld_normal = m.generate_linker_script(Path("/tmp/kpi.ld"), brk_test_ro=False)
        self.assertIn(f". = {m.KEXT_RO_VA:#x};", ld_normal)
        self.assertIn(f". = {m.KEXT_RX_VA:#x};", ld_normal)
        self.assertIn(f". = {m.KEXT_RW_VA:#x};", ld_normal)
        # Normal mode puts .rodata before _ro_end and .text before _rx_end
        self.assertLess(ld_normal.index(".rodata : ALIGN(16)"), ld_normal.index("_ro_end = .;"))
        self.assertLess(ld_normal.index("_ro_end = .;"), ld_normal.index(".text : ALIGN(16)"))
        self.assertIn("KEEP(*(.rodata.malum_msi_frame))", ld_normal)

        ld_brk = m.generate_linker_script(Path("/tmp/kpi.ld"), brk_test_ro=True)
        # BRK test mode leaves RO empty and puts .rodata inside RX after .text
        self.assertLess(ld_brk.index("_ro_end = .;"), ld_brk.index(".rodata : ALIGN(16)"))
        self.assertLess(ld_brk.index(".rodata : ALIGN(16)"), ld_brk.index("_rx_end = .;"))

    def test_injection_preserves_fairplay_outside_regions_and_all_udf_bytes(self):
        m = self.mod
        # Build a deterministic synthetic kernelcache image covering FairPlayIOKit and UDF
        img_end_va = UDF_DATA_END + 0x1000
        img_size = img_end_va - m.VIRT_BASE
        orig = bytearray((i * 73 + 19) & 0xff for i in range(img_size))

        ro_payload = b"\xaa" * 0x1234
        rx_payload = b"\x55" * 0x2345
        rw_payload = b"\x33" * 0x120
        rw_span = 0x400

        # 1. Normal RO/RX/RW injection
        kc = bytearray(orig)
        m.inject_kext_regions(kc, ro_payload, rx_payload, rw_payload, rw_span, brk_test_ro=False)

        ro_off = m.KEXT_RO_VA - m.VIRT_BASE
        rx_off = m.KEXT_RX_VA - m.VIRT_BASE
        rw_off = m.KEXT_RW_VA - m.VIRT_BASE

        self.assertEqual(kc[ro_off : ro_off + len(ro_payload)], ro_payload)
        self.assertEqual(kc[rx_off : rx_off + len(rx_payload)], rx_payload)
        self.assertEqual(kc[rw_off : rw_off + len(rw_payload)], rw_payload)
        self.assertEqual(kc[rw_off + len(rw_payload) : rw_off + rw_span], b"\x00" * (rw_span - len(rw_payload)))

        # FairPlayIOKit bytes outside our three injected ranges must be byte-identical to orig
        fp_exec_lo = FAIRPLAY_TEXT_EXEC_START - m.VIRT_BASE
        fp_exec_hi = FAIRPLAY_TEXT_EXEC_END - m.VIRT_BASE
        fp_data_lo = FAIRPLAY_DATA_START - m.VIRT_BASE
        fp_data_hi = FAIRPLAY_DATA_END - m.VIRT_BASE

        self.assertEqual(kc[fp_exec_lo:ro_off], orig[fp_exec_lo:ro_off])
        self.assertEqual(kc[ro_off + len(ro_payload) : rx_off], orig[ro_off + len(ro_payload) : rx_off])
        self.assertEqual(kc[rx_off + len(rx_payload) : fp_exec_hi], orig[rx_off + len(rx_payload) : fp_exec_hi])
        self.assertEqual(kc[fp_data_lo:rw_off], orig[fp_data_lo:rw_off])
        self.assertEqual(kc[rw_off + rw_span : fp_data_hi], orig[rw_off + rw_span : fp_data_hi])

        # All UDF __TEXT_EXEC and __DATA bytes must be byte-identical to orig
        udf_exec_lo = UDF_TEXT_EXEC_START - m.VIRT_BASE
        udf_exec_hi = UDF_TEXT_EXEC_END - m.VIRT_BASE
        udf_data_lo = UDF_DATA_START - m.VIRT_BASE
        udf_data_hi = UDF_DATA_END - m.VIRT_BASE
        self.assertEqual(kc[udf_exec_lo:udf_exec_hi], orig[udf_exec_lo:udf_exec_hi])
        self.assertEqual(kc[udf_data_lo:udf_data_hi], orig[udf_data_lo:udf_data_hi])

        # 2. --brk-test-ro mode fills the entire RO slot with BRK #0x4d4c without touching anything else
        kc_brk = bytearray(orig)
        m.inject_kext_regions(kc_brk, b"", rx_payload, rw_payload, rw_span, brk_test_ro=True)
        expected_brk = struct.pack("<I", m.BRK_DEAD_INSN) * (m.KEXT_RO_MAX // 4)
        self.assertEqual(kc_brk[ro_off : ro_off + m.KEXT_RO_MAX], expected_brk)
        # Gap between RO end and RX start (includes EL1 shim) stays untouched
        self.assertEqual(kc_brk[ro_off + m.KEXT_RO_MAX : rx_off], orig[ro_off + m.KEXT_RO_MAX : rx_off])
        self.assertEqual(kc_brk[fp_exec_lo:ro_off], orig[fp_exec_lo:ro_off])
        self.assertEqual(kc_brk[udf_exec_lo:udf_exec_hi], orig[udf_exec_lo:udf_exec_hi])
        self.assertEqual(kc_brk[udf_data_lo:udf_data_hi], orig[udf_data_lo:udf_data_hi])


if __name__ == "__main__":
    unittest.main()
