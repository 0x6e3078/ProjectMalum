#!/usr/bin/env python3
"""Unit tests for CSR (SIP) bitmask parsing, formatting, and kernelcache patching."""
from __future__ import annotations

import struct
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import inject_el1_shim as m  # noqa: E402


class TestCsrConstants(unittest.TestCase):
    def test_bits_cover_0_through_12_without_overlap(self) -> None:
        seen = 0
        for name, mask in m.CSR_BITS.items():
            self.assertEqual(mask & (mask - 1), 0, f"{name} is not a single bit: {mask:#x}")
            self.assertEqual(seen & mask, 0, f"{name} overlaps an earlier CSR bit")
            seen |= mask
        self.assertEqual(seen, 0x1FFF)
        self.assertEqual(len(m.CSR_BITS), 13)

    def test_presets_match_expected_masks(self) -> None:
        self.assertEqual(m.CSR_BASELINE, 0x1FF7)
        self.assertEqual(m.CSR_BASELINE & m.CSR_ALLOW_KERNEL_DEBUGGER, 0)
        self.assertEqual(
            m.CSR_MINIMAL_CANDIDATE,
            m.CSR_ALLOW_UNRESTRICTED_FS | m.CSR_ALLOW_UNAUTHENTICATED_ROOT,
        )
        self.assertEqual(m.CSR_MINIMAL_CANDIDATE, 0x0802)
        self.assertEqual(m.CSR_STRICT, 0x0000)


class TestParseCsrConfig(unittest.TestCase):
    def test_presets_and_literals(self) -> None:
        self.assertEqual(m.parse_csr_config("baseline"), 0x1FF7)
        self.assertEqual(m.parse_csr_config("default"), 0x1FF7)
        self.assertEqual(m.parse_csr_config("minimal"), 0x0802)
        self.assertEqual(m.parse_csr_config("strict"), 0x0000)
        self.assertEqual(m.parse_csr_config("enforced"), 0x0000)
        self.assertEqual(m.parse_csr_config("0x1ff7"), 0x1FF7)
        self.assertEqual(m.parse_csr_config("0x802"), 0x0802)
        self.assertEqual(m.parse_csr_config("0"), 0)
        self.assertEqual(m.parse_csr_config("2050"), 0x0802)

    def test_flag_lists(self) -> None:
        self.assertEqual(
            m.parse_csr_config("unrestricted_fs,unauthenticated_root"),
            0x0802,
        )
        self.assertEqual(
            m.parse_csr_config("CSR_ALLOW_UNRESTRICTED_FS | CSR_ALLOW_UNAUTHENTICATED_ROOT"),
            0x0802,
        )
        self.assertEqual(
            m.parse_csr_config("unrestricted-fs + task-for-pid + 0x10"),
            m.CSR_ALLOW_UNRESTRICTED_FS | m.CSR_ALLOW_TASK_FOR_PID | m.CSR_ALLOW_APPLE_INTERNAL,
        )

    def test_rejects_kernel_debugger_unless_explicitly_allowed(self) -> None:
        for spec in ("0x1fff", "0x8", "kernel_debugger", "CSR_ALLOW_KERNEL_DEBUGGER"):
            with self.assertRaises(ValueError):
                m.parse_csr_config(spec)
            val = m.parse_csr_config(spec, allow_kernel_debugger=True)
            self.assertNotEqual(val & m.CSR_ALLOW_KERNEL_DEBUGGER, 0)

    def test_rejects_invalid_and_out_of_range(self) -> None:
        for bad in ("", "   ", "not_a_flag", "unrestricted_fs,", ",minimal", "-1", "0x100000000"):
            with self.assertRaises(ValueError):
                m.parse_csr_config(bad)


class TestFormatCsrFlags(unittest.TestCase):
    def test_formats_zero_known_and_unknown_bits(self) -> None:
        self.assertEqual(m.format_csr_flags(0), "none (SIP fully enforced)")
        self.assertEqual(m.format_csr_flags(0x0802), "unrestricted_fs,unauthenticated_root")
        self.assertIn("unauthenticated_root", m.format_csr_flags(0x1FF7))
        self.assertNotIn("kernel_debugger", m.format_csr_flags(0x1FF7))
        self.assertEqual(m.format_csr_flags(0x2002), "unrestricted_fs,unknown:0x2000")


class TestPatchCsrConfig(unittest.TestCase):
    def _synthetic_kc(self, bootstrap_insn: int, initial_csr: int = 0) -> bytearray:
        size = m.off(m.CSR_BOOTSTRAP_ZERO_VA) + 0x100
        kc = bytearray(size)
        struct.pack_into("<I", kc, m.off(m.CSR_BOOTSTRAP_ZERO_VA), bootstrap_insn)
        struct.pack_into("<I", kc, m.off(m.CSR_ACTIVE_CONFIG_VA), initial_csr)
        return kc

    def test_fresh_patch_nops_bootstrap_and_writes_csr(self) -> None:
        kc = self._synthetic_kc(m.CSR_BOOTSTRAP_ZERO_ORIG, initial_csr=0)
        m.patch_csr_config(kc, 0x0802, reinject=False)
        self.assertEqual(m.rd32(kc, m.CSR_BOOTSTRAP_ZERO_VA), m.NOP_INSN)
        self.assertEqual(m.read_csr_config(kc), 0x0802)

    def test_fresh_patch_rejects_unexpected_bootstrap_insn(self) -> None:
        kc = self._synthetic_kc(m.NOP_INSN, initial_csr=0x1FF7)
        with self.assertRaises(RuntimeError):
            m.patch_csr_config(kc, 0x0802, reinject=False)

    def test_reinject_updates_csr_when_bootstrap_already_nopped(self) -> None:
        kc = self._synthetic_kc(m.NOP_INSN, initial_csr=0x1FF7)
        m.patch_csr_config(kc, 0x0002, reinject=True)
        self.assertEqual(m.rd32(kc, m.CSR_BOOTSTRAP_ZERO_VA), m.NOP_INSN)
        self.assertEqual(m.read_csr_config(kc), 0x0002)

    def test_reinject_rejects_unpatched_bootstrap(self) -> None:
        kc = self._synthetic_kc(m.CSR_BOOTSTRAP_ZERO_ORIG, initial_csr=0x1FF7)
        with self.assertRaises(RuntimeError):
            m.patch_csr_config(kc, 0x0002, reinject=True)

    def test_rejects_out_of_range_csr(self) -> None:
        kc = self._synthetic_kc(m.CSR_BOOTSTRAP_ZERO_ORIG)
        with self.assertRaises(ValueError):
            m.patch_csr_config(kc, -1, reinject=False)
        with self.assertRaises(ValueError):
            m.patch_csr_config(kc, 1 << 32, reinject=False)


class TestInjectCliParser(unittest.TestCase):
    def test_defaults_and_csr_options(self) -> None:
        ap = m.build_parser()
        args = ap.parse_args([])
        self.assertFalse(args.reinject)
        self.assertIsNone(args.csr_config)
        self.assertFalse(args.allow_kernel_debugger)

        args2 = ap.parse_args(["--reinject", "--csr-config", "minimal", "--allow-kernel-debugger"])
        self.assertTrue(args2.reinject)
        self.assertEqual(args2.csr_config, "minimal")
        self.assertTrue(args2.allow_kernel_debugger)


if __name__ == "__main__":
    unittest.main()
