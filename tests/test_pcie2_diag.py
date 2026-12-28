#!/usr/bin/env python3
"""Host tests for the read-only PCIe2 (RP1 link) root-complex diagnostic (pcie2_diag.hpp)."""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

REPO_ROOT = Path(__file__).resolve().parent.parent
KEXT = source_tree.KEXT
DRIVER = Path(__file__).resolve().parent / "pcie2_diag_driver.cpp"

CASES = [
    "cap_walk",
    "cap_walk_bounded",
    "ext_cap_walk",
    "snapshot_fields",
    "summary_checks",
]


def _compiler() -> str | None:
    return shutil.which("clang++") or shutil.which("g++")


class TestPcie2Diag(unittest.TestCase):
    exe: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cxx = _compiler()
        if cxx is None:
            raise unittest.SkipTest("no C++ compiler (clang++ or g++)")
        cls._tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls._tmp.name) / "pcie2_diag_driver"
        cmd = [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", *KEXT.includes, str(DRIVER)]
        cmd += ["-o", str(cls.exe)]
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        if proc.returncode != 0:
            cls._tmp.cleanup()
            raise AssertionError(f"driver failed to compile:\n{proc.stderr}")

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def run_case(self, name: str) -> None:
        proc = subprocess.run([str(self.exe), name], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_driver_lists_exactly_these_cases(self) -> None:
        proc = subprocess.run([str(self.exe)], capture_output=True, text=True, check=False)
        self.assertEqual(proc.stdout.split(), CASES)

    def test_header_is_freestanding_no_fp(self) -> None:
        cxx = _compiler()
        assert cxx is not None
        flags = ["-std=c++20", "-ffreestanding", "-nostdlib", "-fno-builtin", "-fno-exceptions", "-fno-rtti"]
        flags += ["-Wall", "-Wextra", "-Werror", "-c", "-o", os.devnull, "-x", "c++"]
        if "clang" in Path(cxx).name:
            flags += ["--target=aarch64-none-elf", "-mgeneral-regs-only"]
        snippet = (
            '#include "pcie2_diag.hpp"\n'
            "struct R { const volatile uint32_t *p; uint32_t rd32(uint32_t o) const { return p[o / 4]; } };\n"
            "bool probe(const volatile uint32_t *p) {\n"
            "  const R r{p};\n"
            "  const auto s = malum::pcie2diag::take(r);\n"
            "  return malum::pcie2diag::errors_latched(s) || malum::pcie2diag::link_up(s);\n"
            "}\n"
        )
        proc = subprocess.run(
            [cxx, *flags, *KEXT.includes, "-"], input=snippet, capture_output=True, text=True, check=False
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_kext_side_never_writes(self) -> None:
        """The diagnostic must stay read-only: no wr32/wr16 or raw stores in either source file."""
        for name in ("pcie2_diag.hpp", "pcie2_diag_log.cpp"):
            text = (KEXT / name).read_text(encoding="utf-8")
            self.assertIsNone(re.search(r"\bwr(8|16|32|64)\s*\(", text), name)

    def test_entry_calls_diag_and_build_lists_it(self) -> None:
        entry = (KEXT / "malum_pi5_entry.cpp").read_text(encoding="utf-8")
        self.assertEqual(entry.count("pcie2diag::log_state("), 2)
        board = (source_tree.ROOT / "boards/raspberry-pi-5/board.toml").read_text(encoding="utf-8")
        self.assertEqual(board.count('"pcie2_diag_log.cpp"'), 2)


def _make_case(name: str):
    def test(self: TestPcie2Diag) -> None:
        self.run_case(name)

    test.__name__ = f"test_{name}"
    return test


for _name in CASES:
    setattr(TestPcie2Diag, f"test_{_name}", _make_case(_name))


if __name__ == "__main__":
    unittest.main()
