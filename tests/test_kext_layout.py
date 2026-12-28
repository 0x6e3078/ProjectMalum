"""Host tests for the kernel extension's FairPlayIOKit RO/RX/RW layout, overflow checks,
per-file optimisation policy, --brk-test-ro mode, and kernelcache byte-identity."""

import importlib.util
import struct
import unittest
from pathlib import Path

import source_tree

REPO_ROOT = Path(__file__).resolve().parents[1]
BUILD_SCRIPT = REPO_ROOT / "core/kext/build_malum_kext.py"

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
WEBDAV_DATA_START = 0xfffffe000ae1f7a8  # the last kext in __DATA
WEBDAV_DATA_END = 0xfffffe000ae20338
DATA_SEGMENT_END = 0xfffffe000ae24000
HFS_TEXT_EXEC_START = 0xfffffe0008df7400  # hfs follows FairPlayIOKit in both segments
HFS_DATA_START = 0xfffffe000ad24328


def _macho(segments, entries=()):
    """A 64-bit Mach-O header with these (name, start, end) segments and (kext, file offset) fileset entries."""
    cmds = b"".join(
        struct.pack("<II16sQQQQIIII", 0x19, 72, n.encode(), lo, hi - lo, 0, 0, 5, 5, 0, 0) for n, lo, hi in segments
    )
    for kext, off in entries:
        name = kext.encode().ljust(len(kext) + 8 - len(kext) % 8, b"\0")
        cmds += struct.pack("<IIQQII", 0x80000035, 32 + len(name), 0, off, 32, 0) + name
    return struct.pack("<IIIIIIII", 0xfeedfacf, 0, 0, 12, len(segments) + len(entries), len(cmds), 0, 0) + cmds


def _fake_kernelcache(extra=()):
    """Headers like the 27.2.1 vma2 kernelcache's, over an otherwise empty image."""
    kexts = [
        ("com.apple.driver.FairPlayIOKit", [
            ("__TEXT_EXEC", FAIRPLAY_TEXT_EXEC_START, FAIRPLAY_TEXT_EXEC_END),
            ("__DATA", FAIRPLAY_DATA_START, FAIRPLAY_DATA_END),
        ]),
        ("com.apple.filesystems.hfs.kext", [
            ("__TEXT_EXEC", HFS_TEXT_EXEC_START, HFS_TEXT_EXEC_START + 0x50000),
            ("__DATA", HFS_DATA_START, HFS_DATA_START + 0x600),
        ]),
        ("com.apple.filesystems.webdav", [("__DATA", WEBDAV_DATA_START, WEBDAV_DATA_END)]),
        *extra,
    ]
    kc = bytearray(DATA_SEGMENT_END - 0xfffffe0007004000)
    top = [("__TEXT_EXEC", 0xfffffe0007f98000, 0xfffffe000a868000), ("__DATA", 0xfffffe000ab64000, DATA_SEGMENT_END)]
    head = _macho(top, [(name, 0x4000 + 0x400 * i) for i, (name, _) in enumerate(kexts)])
    kc[: len(head)] = head
    for i, (_, segs) in enumerate(kexts):
        head = _macho(segs)
        kc[0x4000 + 0x400 * i : 0x4000 + 0x400 * i + len(head)] = head
    return kc


def _load_build_mod():
    spec = importlib.util.spec_from_file_location("build_malum_kext_layout_test", BUILD_SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _load_shim_mod():
    spec = importlib.util.spec_from_file_location("inject_el1_shim_halt_test",
                                                  REPO_ROOT / "malum-xlate" / "inject_el1_shim.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestHaltHook(unittest.TestCase):
    """The kext must be called before the shim's halt_all_cpus powers the Pi off."""

    AT, NEXT = 0x1000, 0x1040  # the original function is 16 words

    def setUp(self):
        self.mod = _load_build_mod()
        self.shim = _load_shim_mod()
        self.kc = bytearray(b"\x5a" * 0x4000)
        self.kc[self.AT:self.AT + 28] = self.shim.HALT_PSCI_BYTES
        self.hook = self.mod.VIRT_BASE + 0x3000

    def words(self, n=10):
        return struct.unpack_from(f"<{n}I", self.kc, self.AT)

    def test_call_comes_first_and_keeps_the_argument(self):
        self.assertEqual(self.mod.HALT_PSCI, self.shim.HALT_PSCI_BYTES)
        before = bytes(self.kc)
        self.assertEqual(self.mod.hook_halt(self.kc, self.hook), self.mod.VIRT_BASE + self.AT)
        w = self.words()
        self.assertEqual(w[0], 0xAA0003F3)  # mov x19, x0
        self.assertEqual(w[1], 0x94000000 | (0x3000 - self.AT - 4) >> 2)
        self.assertEqual(w[2], 0xAA1303E0)  # mov x0, x19
        self.assertEqual(w[3:], self.shim.HALT_PSCI)
        self.assertEqual(self.kc[self.NEXT:], before[self.NEXT:])
        self.assertEqual(self.kc[:self.AT], before[:self.AT])

    def test_second_build_replaces_the_call(self):
        self.mod.hook_halt(self.kc, self.hook)
        once = bytes(self.kc)
        self.assertEqual(self.mod.hook_halt(self.kc, self.hook), self.mod.VIRT_BASE + self.AT)
        self.assertEqual(bytes(self.kc), once)
        self.mod.hook_halt(self.kc, self.hook + 0x40)
        self.assertEqual(self.words()[1], 0x94000000 | (0x3040 - self.AT - 4) >> 2)
        self.assertEqual(self.words()[3:], self.shim.HALT_PSCI)

    def test_shim_reinject_accepts_it(self):
        self.mod.hook_halt(self.kc, self.hook)
        once = bytes(self.kc)
        _, patched = self.shim.ensure_halt_psci(self.kc, text_off=0x1000, text_size=0x1000,
                                                allow_already_patched=True)
        self.assertFalse(patched)
        self.assertEqual(bytes(self.kc), once)

    def test_other_kernels_are_left_alone(self):
        plain = bytearray(0x4000)
        self.assertIsNone(self.mod.hook_halt(plain, self.hook))
        self.assertEqual(plain, bytearray(0x4000))
        self.kc[0x2000:0x2000 + 28] = self.shim.HALT_PSCI_BYTES
        with self.assertRaises(RuntimeError):
            self.mod.hook_halt(self.kc, self.hook)


class TestKextLayout(unittest.TestCase):
    def setUp(self):
        self.mod = _load_build_mod()

    def test_region_constants_aligned_non_overlapping_and_inside_fairplay(self):
        m = self.mod
        self.assertEqual(m.KEXT_RO_VA, 0xfffffe0008d00000)
        self.assertEqual(m.KEXT_RO_MAX, 0x40000)
        self.assertEqual(m.KEXT_RX_VA, 0xfffffe0008d88000)
        self.assertEqual(m.KEXT_RX_MAX, 0x6f000)
        self.assertEqual(m.KEXT_RW_VA, 0xfffffe000ad1e000)
        self.assertEqual(m.KEXT_RW_MAX, 0x62f0)

        for va in (m.KEXT_RO_VA, m.KEXT_RX_VA, m.KEXT_RW_VA):
            self.assertEqual(va & 0xfff, 0)

        # RO and RX stay strictly inside FairPlayIOKit __TEXT_EXEC and do not touch the EL1 shim
        self.assertGreaterEqual(m.KEXT_RO_VA, FAIRPLAY_TEXT_EXEC_START)
        self.assertLessEqual(m.KEXT_RO_VA + m.KEXT_RO_MAX, EL1_SHIM_START)
        self.assertGreaterEqual(m.KEXT_RX_VA, EL1_SHIM_END)
        self.assertLessEqual(m.KEXT_RX_VA + m.KEXT_RX_MAX, FAIRPLAY_TEXT_EXEC_END)

        # RX2 is the other half of the read-only slot
        self.assertEqual(m.KEXT_RX2_VA, m.KEXT_RO_VA + m.KEXT_RO_MAX)
        self.assertEqual(m.KEXT_RX2_VA + m.KEXT_RX2_MAX, m.ADDON_SLOT_VA)
        self.assertLessEqual(m.ADDON_SLOT_VA + m.ADDON_SLOT_BYTES, EL1_SHIM_START)
        self.assertEqual(len(m.empty_addon_slot()), m.ADDON_SLOT_BYTES)
        self.assertEqual((m.EL1_SHIM_VA, m.EL1_SHIM_VA + m.EL1_SHIM_MAX), (EL1_SHIM_START, EL1_SHIM_END))

        # RW2 starts on the first cache line after webdav's __DATA and ends with the segment
        self.assertEqual(m.KEXT_RW2_VA & 63, 0)
        self.assertTrue(0 <= m.KEXT_RW2_VA - WEBDAV_DATA_END < 64)
        self.assertEqual(m.KEXT_RW2_VA + m.KEXT_RW2_MAX, DATA_SEGMENT_END)

        # RW stays strictly inside FairPlayIOKit __DATA
        self.assertGreaterEqual(m.KEXT_RW_VA, FAIRPLAY_DATA_START)
        self.assertLessEqual(m.KEXT_RW_VA + m.KEXT_RW_MAX, FAIRPLAY_DATA_END)

        # UDF is completely disjoint from every region
        for va, sz in (
            (m.KEXT_RO_VA, m.KEXT_RO_MAX),
            (m.KEXT_RX_VA, m.KEXT_RX_MAX),
            (m.KEXT_RW_VA, m.KEXT_RW_MAX),
            (m.KEXT_RX2_VA, m.KEXT_RX2_MAX),
            (m.KEXT_RW2_VA, m.KEXT_RW2_MAX),
        ):
            self.assertTrue(va + sz <= UDF_TEXT_EXEC_START or va >= UDF_TEXT_EXEC_END)
            self.assertTrue(va + sz <= UDF_DATA_START or va >= UDF_DATA_END)

    def test_optimisation_policy_covers_hot_cold_and_default_paths(self):
        m = self.mod
        all_sources = set(m.SOURCES)
        self.assertTrue(m.SPEED_OPT_SOURCES.issubset(all_sources))
        self.assertTrue(m.COMPACT_OPT_SOURCES.issubset(all_sources))
        self.assertTrue(m.SPEED_OPT_SOURCES.isdisjoint(m.COMPACT_OPT_SOURCES))

        # Block I/O, Ethernet, xHCI, and SDHCI stay at -O2
        for hot in (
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
            "vc_mailbox.cpp",
            "boot_device.cpp",
            "fan_pi5.cpp",
            "sysinfo_pi5.cpp",
            "bluetooth_cyw43455.cpp",
            "hdmi_audio_hw.cpp",
            "hdmi_audio_engine.cpp",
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

    def test_far_sources_exist_and_leave_the_checked_code_in_rx(self):
        m = self.mod
        for far in (m.FAR_TEXT_SOURCES, m.FAR_BSS_SOURCES):
            self.assertEqual(len(far), len(set(far)))
            self.assertLessEqual(set(far), set(m.SOURCES))
        for src in m.FAR_TEXT_SOURCES:
            text = (source_tree.KEXT / src).read_text()
            self.assertNotIn("malum_hooks", text, src)
            self.assertNotIn("malum_trap_census_abi", text, src)
        self.assertNotIn("malum_pi5_entry.cpp", m.FAR_TEXT_SOURCES)

    def test_linker_script_places_far_sections_once(self):
        m = self.mod
        for brk in (False, True):
            ld = m.generate_linker_script(Path("/tmp/kpi.ld"), brk_test_ro=brk)
            self.assertEqual(ld.count(f". = {m.KEXT_RX2_VA:#x};"), 1)
            self.assertEqual(ld.count(f". = {m.KEXT_RW2_VA:#x};"), 1)
            self.assertEqual(ld.count("*/wifi_native.o(.text*)"), 1)
            self.assertEqual(ld.count("*/display_bcm2712.o(.bss*)"), 1)
            text = next(line for line in ld.splitlines() if line.strip().endswith(") .text*)"))
            bss = next(line for line in ld.splitlines() if line.strip().endswith(") .bss*)"))
            for src in m.FAR_TEXT_SOURCES:
                self.assertIn(f"*/{Path(src).stem}.o", text)
            for src in m.FAR_BSS_SOURCES:
                self.assertIn(f"*/{Path(src).stem}.o", bss)

    def test_far_region_overflow_is_named(self):
        m = self.mod
        m.validate_region_sizes(0, 0, 4, 4, 0, rx2_span=m.KEXT_RX2_MAX, rw2_span=m.KEXT_RW2_MAX)
        with self.assertRaisesRegex(ValueError, "RX2 overflow"):
            m.validate_region_sizes(0, 0, 4, 4, 0, rx2_span=m.KEXT_RX2_MAX + 4)
        with self.assertRaisesRegex(ValueError, "RW2 overflow"):
            m.validate_region_sizes(0, 0, 4, 4, 0, rw2_span=m.KEXT_RW2_MAX + 1)

    def test_kernelcache_room_accepts_the_known_layout(self):
        self.mod.check_kernelcache_room(_fake_kernelcache())

    def test_kernelcache_room_names_what_a_region_overlaps(self):
        m = self.mod
        kc = _fake_kernelcache()

        def grown(name, by):
            return tuple((n, va, size + (by if n == name else 0), seg, host) for n, va, size, seg, host in m.REGIONS)

        for name, by, message in (
            ("RO", 0x10, "RO ends at .* inside RX2"),
            ("RX2", 4, "RX2 ends at .* inside add-on slot"),
            ("add-on slot", 0x1004, "add-on slot ends at .* inside EL1 shim"),
            ("RX", 0x1000, "RX .* overlaps com.apple.filesystems.hfs.kext __TEXT_EXEC"),
            ("RW", 0x1000, "RW .* overlaps com.apple.filesystems.hfs.kext __DATA"),
            ("RW2", 0x40, "RW2 .* is not inside the kernelcache's __DATA"),
        ):
            with self.subTest(region=name), self.assertRaisesRegex(ValueError, message):
                m.check_kernelcache_room(kc, grown(name, by))

    def test_kernelcache_room_rejects_a_kernelcache_with_other_owners(self):
        m = self.mod
        for seg, va, name in (("__DATA", m.KEXT_RW2_VA, "RW2"), ("__TEXT_EXEC", m.KEXT_RX2_VA, "RX2")):
            kc = _fake_kernelcache([("com.example.new", [(seg, va + 0x100, va + 0x200)])])
            with self.subTest(region=name), self.assertRaisesRegex(ValueError, f"^{name} .*com.example.new {seg}"):
                m.check_kernelcache_room(kc)
        with self.assertRaisesRegex(ValueError, "no 64-bit Mach-O"):
            m.check_kernelcache_room(bytes(64))

    def test_rw2_must_be_empty(self):
        m = self.mod
        kc = _fake_kernelcache()
        kc[m.KEXT_RW2_VA - m.VIRT_BASE + 0x123] = 1
        with self.assertRaisesRegex(ValueError, "RW2 .* is not empty"):
            m.check_kernelcache_room(kc)
        with self.assertRaisesRegex(ValueError, "RW2 .* is not empty"):
            m.inject_kext_regions(kc, b"", b"\x55" * 8, b"", 0, rw2_span=0x10)

    def test_far_injection_writes_rx2_only(self):
        m = self.mod
        orig = _fake_kernelcache()
        kc = bytearray(orig)
        rx2 = b"\x77" * 0x321
        m.inject_kext_regions(kc, b"\xaa" * 16, b"\x55" * 16, b"", 0, brk_test_ro=True, rx2_bytes=rx2, rw2_span=0x40)
        off = m.KEXT_RX2_VA - m.VIRT_BASE
        self.assertEqual(kc[off : off + len(rx2)], rx2)
        self.assertEqual(kc[off + len(rx2) : m.KEXT_RX_VA - m.VIRT_BASE],
                         orig[off + len(rx2) : m.KEXT_RX_VA - m.VIRT_BASE])


if __name__ == "__main__":
    unittest.main()
