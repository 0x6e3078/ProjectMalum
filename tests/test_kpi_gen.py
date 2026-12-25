#!/usr/bin/env python3
"""Unit tests for malum-kext/gen_vma2_kpi.py and synthetic-KPI safety guards."""
from __future__ import annotations

import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "malum-kext"))

import gen_vma2_kpi  # noqa: E402


class TestGenVma2Kpi(unittest.TestCase):
    def test_required_kpis_have_no_duplicates(self) -> None:
        aliases = [alias for alias, _sym in gen_vma2_kpi.REQUIRED_KPIS]
        self.assertEqual(len(aliases), len(set(aliases)), "Duplicate linker aliases in REQUIRED_KPIS")

    def test_synthetic_mode_emits_all_required_kpis_and_slots(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td)
            proc = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "malum-kext" / "gen_vma2_kpi.py"),
                    "--synthetic",
                    "--out-dir",
                    str(out_dir),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)

            ld_path = out_dir / "vma2_kpi_addrs.ld"
            hpp_path = out_dir / "vma2_kpi_slots.hpp"
            self.assertTrue(ld_path.is_file())
            self.assertTrue(hpp_path.is_file())

            ld_text = ld_path.read_text()
            self.assertIn("MALUM_SYNTHETIC_KPI_DO_NOT_DEPLOY", ld_text)
            for alias, _sym in gen_vma2_kpi.REQUIRED_KPIS:
                pattern = rf"PROVIDE\({re.escape(alias)}\s*=\s*0x[0-9a-fA-F]+\);"
                self.assertRegex(ld_text, pattern, f"Missing synthetic KPI symbol {alias}")

            # Spot-check Phase 2 KPI additions across all target subsystems.
            for expected_kpi in (
                "kpi_copyout",
                "kpi_gMetaClass_AppleSMC",
                "kpi_vtable_AppleSMC",
                "kpi_vtable_IOHIDEventService",
                "kpi_IOHIDEvent_temperatureEvent",
                "kpi_processor_info",
                "kpi_IOStateReporter_with",
                "kpi_vtable_IORS232SerialStreamSync",
                "kpi_vtable_IOAudioDevice",
                "kpi_vtable_IOAudioEngine",
                "kpi_vtable_IO80211Controller",
                "kpi_vtable_IO80211InfraProtocol",
                "kpi_SkywalkPool_allocatePacket",
                "kpi_IORegistryEntry_fromPath",
            ):
                pattern = rf"PROVIDE\({re.escape(expected_kpi)}\s*=\s*0x[0-9a-fA-F]+\);"
                self.assertRegex(ld_text, pattern, f"Missing Phase 2 KPI {expected_kpi}")

            hpp_text = hpp_path.read_text()
            self.assertIn("inline constexpr bool kMalumSyntheticKpiBuild = true;", hpp_text)
            emitted_slots = re.findall(r"inline constexpr uint32_t (\w+)\s*=", hpp_text)
            self.assertEqual(len(emitted_slots), len(set(emitted_slots)), "Duplicate slot constants emitted")
            for slot_name in (
                "kSlotMetaClassAlloc",
                "kSlotStart",
                "kSlotConfigureReport",
                "kSlotUpdateReport",
                "kSlotMatchPropertyTableScore",
                "kSlotMatchPropertyTable",
                "kSlotUCExternalMethod",
                "kSlotUCRegisterNotificationPort",
                "kSlotBlkDoAsyncReadWrite",
                "kSlotBlkDoDiscard",
                "kSlotBlkDoUnmap",
                "kSlotEthGetIfnet",
                "kSlotMfbDisplayWidth",
                "kSlotHidNewReportDescriptor",
                "kVtableSlotsAppleSMC",
                "kVtableSlotsIOHIDEventService",
                "kSlotHidSvcHandleStart",
                "kSlotHidSvcGetPrimaryUsagePage",
                "kSlotHidSvcGetPrimaryUsage",
                "kSlotHidSvcCopyEvent",
                "kSlotHidSvcGetWorkLoop",
                "kVtableSlotsIORS232SerialStreamSync",
                "kSlotSerAttach",
                "kSlotSerAcquirePort",
                "kSlotSerDequeueData",
                "kVtableSlotsIOAudioDevice",
                "kSlotAudioDeviceInitHardware",
                "kVtableSlotsIOAudioEngine",
                "kSlotAudioCurrentFrame",
                "kSlotAudioHiRes",
                "kVtableSlotsIO80211Controller",
                "kSlotWifiCtlGetPower",
                "kSlotWifiCtlFaultReporter",
                "kVtableSlotsIO80211InfraProtocol",
                "kSlotWifiStaScan",
                "kSlotWifiStaLinkUpDone",
                "kSlotWifiFaultRegisterCallbacks",
                "kSlotWifiFaultUnregisterCallbacks",
            ):
                self.assertIn(f"inline constexpr uint32_t {slot_name} =", hpp_text)

    def test_missing_kernelcache_fails_cleanly(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td)
            proc = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "malum-kext" / "gen_vma2_kpi.py"),
                    "--kc",
                    str(out_dir / "does_not_exist.img"),
                    "--out-dir",
                    str(out_dir),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(proc.returncode, 0)

    def test_build_malum_kext_rejects_deployable_synthetic_build(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            proc = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "malum-kext" / "build_malum_kext.py"),
                    "--synthetic-kpi",
                    "--build-dir",
                    td,
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("--compile-only", proc.stderr)

    def test_build_malum_kext_never_uses_x18(self) -> None:
        import re
        import shutil

        objdump = shutil.which("llvm-objdump")
        if not shutil.which("clang++") or not objdump:
            self.skipTest("clang++ or llvm-objdump not installed")
        with tempfile.TemporaryDirectory() as td:
            build_dir = Path(td)
            proc = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "malum-kext" / "build_malum_kext.py"),
                    "--synthetic-kpi",
                    "--compile-only",
                    "--build-dir",
                    str(build_dir),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            disasm = subprocess.check_output(
                [objdump, "-d", str(build_dir / "pi5_kext_SYNTHETIC_DO_NOT_DEPLOY.elf")],
                text=True,
            )
            x18_hits = [ln for ln in disasm.splitlines() if re.search(r"\b[xw]18\b", ln)]
            self.assertEqual(x18_hits, [], f"unexpected x18/w18 instructions: {x18_hits[:5]}")


def chained_image(fmt: int, vtable: list[int]) -> bytes:
    """Mach-O header + LC_DYLD_CHAINED_FIXUPS (one segment) + vtable at offset 0x200."""
    fixups_off = 0x100
    lc = struct.pack("<4I", gen_vma2_kpi.LC_DYLD_CHAINED_FIXUPS, 16, fixups_off, 0x40)
    header = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 12, 1, len(lc), 0, 0) + lc
    fixups = struct.pack("<7I", 0, 0x20, 0, 0, 0, 1, 0).ljust(0x20, b"\0")
    fixups += struct.pack("<2I", 1, 8) + struct.pack("<IHHQQH", 22, 0x4000, fmt, 0, 0, 0)
    img = bytearray(0x200)
    img[: len(header)] = header
    img[fixups_off : fixups_off + len(fixups)] = fixups
    return bytes(img) + struct.pack("<2Q", 0, 0) + struct.pack(f"<{len(vtable)}Q", *vtable) + bytes(16)


def macho(symbols: list[tuple[str, int, int]], base: int) -> bytes:
    """A 64-bit Mach-O with one LC_SYMTAB, as it sits at file offset `base` of a fileset."""
    strings, entries = b"\0", b""
    for name, kind, value in symbols:
        entries += struct.pack("<IBBHQ", len(strings), kind, 1, 0, value)
        strings += name.encode() + b"\0"
    symoff = base + 32 + 24
    header = struct.pack("<8I", 0xFEEDFACF, 0, 0, 2, 1, 24, 0, 0)
    command = struct.pack("<6I", 0x2, 24, symoff, len(symbols), symoff + len(entries), len(strings))
    return header + command + entries + strings


class TestLoadSymbols(unittest.TestCase):
    SECT, UNDEFINED, STAB = 0x0F, 0x01, 0x24

    def test_reads_the_symbol_tables_of_fileset_entries(self) -> None:
        first = [("_IOLog", self.SECT, 0x2000), ("_alias", self.SECT, 0x2000), ("_imported", self.UNDEFINED, 0)]
        second = [("_debug", self.STAB, 0x3000), ("_other", self.SECT, 0x1000)]
        entries = [(0x1000, first), (0x2000, second)]
        commands = b"".join(struct.pack("<IIQQII", 0x80000035, 40, 0, off, 32, 0) + b"k\0".ljust(8, b"\0")
                            for off, _ in entries)
        image = bytearray(struct.pack("<8I", 0xFEEDFACF, 0, 0, 12, len(entries), len(commands), 0, 0) + commands)
        for off, symbols in entries:
            image = image.ljust(off, b"\0") + macho(symbols, off)
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "kc"
            path.write_bytes(bytes(image))
            syms, addr2sym = gen_vma2_kpi.load_symbols(path)
        self.assertEqual(syms, {"_IOLog": 0x2000, "_alias": 0x2000, "_other": 0x1000})
        self.assertEqual(addr2sym, {0x2000: ["_IOLog", "_alias"], 0x1000: ["_other"]})

    def test_refuses_a_file_that_is_not_mach_o(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "kc"
            path.write_bytes(bytes(64))
            with self.assertRaisesRegex(RuntimeError, "no 64-bit Mach-O header"):
                gen_vma2_kpi.load_symbols(path)


class TestChainedVtables(unittest.TestCase):
    targets = [gen_vma2_kpi.VIRT_BASE + 0x1000 * (i + 1) for i in range(8)]

    def test_kernel_cache_format(self) -> None:
        raw = [(1 << 63) | (0x5 << 51) | (t - gen_vma2_kpi.VIRT_BASE) for t in self.targets]
        img = chained_image(gen_vma2_kpi.DYLD_CHAINED_PTR_64_KERNEL_CACHE, raw)
        self.assertEqual(gen_vma2_kpi.vtable_slots(img, gen_vma2_kpi.VIRT_BASE + 0x200), self.targets)

    def test_arm64e_kernel_format(self) -> None:
        raw = [((1 << 63) if i % 2 else 0) | (t - gen_vma2_kpi.VIRT_BASE) for i, t in enumerate(self.targets)]
        img = chained_image(gen_vma2_kpi.DYLD_CHAINED_PTR_ARM64E_KERNEL, raw)
        self.assertEqual(gen_vma2_kpi.vtable_slots(img, gen_vma2_kpi.VIRT_BASE + 0x200), self.targets)

    def test_unsupported_format_rejected(self) -> None:
        with self.assertRaises(RuntimeError):
            gen_vma2_kpi.chained_pointer_format(chained_image(2, self.targets))

    def test_large_vtable_not_truncated_at_560(self) -> None:
        large_targets = [gen_vma2_kpi.VIRT_BASE + 0x1000 + 8 * i for i in range(690)]
        raw = [(1 << 63) | (t - gen_vma2_kpi.VIRT_BASE) for t in large_targets]
        img = chained_image(gen_vma2_kpi.DYLD_CHAINED_PTR_64_KERNEL_CACHE, raw)
        self.assertEqual(len(gen_vma2_kpi.vtable_slots(img, gen_vma2_kpi.VIRT_BASE + 0x200)), 690)


class TestSlotResolutionHelpers(unittest.TestCase):
    def test_find_slot_with_fallback_resolves_pure_virtuals(self) -> None:
        pure = 0xFFFFFE0007009000
        a_base = 0xFFFFFE0007010000
        a_impl = 0xFFFFFE0007020000
        base_vt = [a_base, pure]
        concrete_vt = [a_base, a_impl]
        addr2sym = {
            a_base: ["__ZN4Base7getMetaEv"],
            a_impl: ["__ZN8Concrete7setScanEv"],
        }
        self.assertEqual(
            gen_vma2_kpi.find_slot_with_fallback(base_vt, concrete_vt, addr2sym, pure, "getMeta"),
            0,
        )
        self.assertEqual(
            gen_vma2_kpi.find_slot_with_fallback(base_vt, concrete_vt, addr2sym, pure, "setScan"),
            1,
        )
        with self.assertRaises(RuntimeError):
            gen_vma2_kpi.find_slot_with_fallback(base_vt, concrete_vt, addr2sym, pure, "missingMethod")

    def test_find_slot_cross_checked_validates_agreement(self) -> None:
        syms = {
            "base_fn": 0xFFFFFE0007010000,
            "sub_fn": 0xFFFFFE0007020000,
            "other": 0xFFFFFE0007030000,
        }
        base_vt = [syms["other"], syms["base_fn"], syms["other"]]
        sub_vt = [syms["other"], syms["sub_fn"], syms["other"]]
        self.assertEqual(
            gen_vma2_kpi.find_slot_cross_checked(base_vt, sub_vt, syms, "base_fn", "sub_fn"),
            1,
        )
        # Mismatch between base and concrete slot must raise
        bad_sub_vt = [syms["sub_fn"], syms["other"], syms["other"]]
        with self.assertRaises(RuntimeError):
            gen_vma2_kpi.find_slot_cross_checked(base_vt, bad_sub_vt, syms, "base_fn", "sub_fn")
        # Duplicate slot in concrete vtable must raise
        dup_sub_vt = [syms["other"], syms["sub_fn"], syms["sub_fn"]]
        with self.assertRaises(RuntimeError):
            gen_vma2_kpi.find_slot_cross_checked(base_vt, dup_sub_vt, syms, "base_fn", "sub_fn")


class TestSymbols(unittest.TestCase):
    """load_symbols() on a kernelcache made here: a fileset of two kexts."""
    NAMES = b"\0_shared\0_first\0_debug\0_undefined\0"

    def image(self, symbols: list, at: int, strings: int) -> bytes:
        """A Mach-O image at byte `at`: symbols is [(name, type, address)]."""
        head = struct.pack("<4s7I", gen_vma2_kpi.MH_MAGIC_64, 0x100000c, 0, 11, 2, 32, 0, 0)
        head += struct.pack("<2I", 0x1b, 8)
        head += struct.pack("<6I", gen_vma2_kpi.LC_SYMTAB, 24, at + 64, len(symbols), strings, len(self.NAMES))
        return head + b"".join(struct.pack("<IBBHQ", self.NAMES.index(name + b"\0"), kind, 1, 0, address)
                               for name, kind, address in symbols)

    def load(self, raw: bytes):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder, "kc")
            path.write_bytes(raw)
            return gen_vma2_kpi.load_symbols(path)

    def test_every_kext_counts_and_the_last_one_wins(self) -> None:
        entry = b"".join(struct.pack("<2I2QII8s", gen_vma2_kpi.LC_FILESET_ENTRY, 40, 0, at, 32, 0, b"a kext")
                         for at in (512, 1024))
        raw = struct.pack("<4s7I", gen_vma2_kpi.MH_MAGIC_64, 0x100000c, 0, 12, 2, len(entry), 0, 0) + entry
        raw = raw.ljust(512, b"\0") + self.image([(b"_shared", 0x0e, 0x30), (b"_first", 0x0f, 0x20),
                                                  (b"_debug", 0x24, 0x20), (b"_undefined", 0x01, 0)], 512, 2048)
        raw = raw.ljust(1024, b"\0") + self.image([(b"_shared", 0x0e, 0x10)], 1024, 2048)
        syms, addr2sym = self.load(raw.ljust(2048, b"\0") + self.NAMES)
        self.assertEqual(syms, {"_shared": 0x10, "_first": 0x20})
        self.assertEqual(addr2sym, {0x30: ["_shared"], 0x20: ["_first"], 0x10: ["_shared"]})

    def test_refuses_a_file_without_symbols(self) -> None:
        for raw in (b"not a kernelcache" * 10, self.image([], 0, 64) + self.NAMES):
            with self.assertRaises(RuntimeError):
                self.load(raw)


class TestSysctlHvVmmPresent(unittest.TestCase):
    def test_resolves_from_symbol_table_first(self) -> None:
        va = 0xFFFFFE000A58961C
        self.assertEqual(
            gen_vma2_kpi.find_sysctl_hv_vmm_present(b"", {"_sysctl_hv_vmm_present": va}),
            va,
        )

    def test_resolves_from_sysctl_oid_table(self) -> None:
        base = gen_vma2_kpi.VIRT_BASE
        text_va, text_fo, text_sz = base + 0x1000, 0x1000, 0x1000
        data_va, data_fo, data_sz = base + 0x2000, 0x2000, 0x1000
        handler_va = text_va + 0x40
        str_va = data_va + 0x10

        def seg_cmd(name: bytes, va: int, fo: int, sz: int) -> bytes:
            return struct.pack(
                "<2I16s4Q4I",
                0x19,
                72,
                name.ljust(16, b"\x00"),
                va,
                sz,
                fo,
                sz,
                0,
                0,
                0,
                0,
            )

        lcs = seg_cmd(b"__TEXT_EXEC", text_va, text_fo, text_sz) + seg_cmd(
            b"__DATA_CONST", data_va, data_fo, data_sz
        )
        header = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 12, 2, len(lcs), 0, 0) + lcs
        img = bytearray(0x3000)
        img[: len(header)] = header
        struct.pack_into("<I", img, text_fo + 0x40, 0xD503237F)  # PACIBSP
        needle = b"hv_vmm_present\x00"
        img[data_fo + 0x10 : data_fo + 0x10 + len(needle)] = needle
        # sysctl_oid: oid_name @ +0x80, oid_handler @ +0x88
        struct.pack_into("<QQ", img, data_fo + 0x80, str_va, handler_va)

        self.assertEqual(gen_vma2_kpi.find_sysctl_hv_vmm_present(bytes(img), {}), handler_va)

        # Corrupting prologue should fail cleanly
        struct.pack_into("<I", img, text_fo + 0x40, 0xD503201F)  # NOP
        with self.assertRaises(RuntimeError):
            gen_vma2_kpi.find_sysctl_hv_vmm_present(bytes(img), {})


if __name__ == "__main__":
    unittest.main()
