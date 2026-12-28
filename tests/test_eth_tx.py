#!/usr/bin/env python3
"""Host tests for Phase 18 Ethernet TX ring, bounce pool, page-split & error counters."""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

REPO_ROOT = Path(__file__).resolve().parent.parent
KEXT = source_tree.KEXT
DRIVER = Path(__file__).resolve().parent / "eth_tx_driver.cpp"

CASES = [
    "ring_math_wrap",
    "bounce_pool_alloc_free",
    "check_submit_reasons",
    "tsr_and_desc_errors",
    "page_split_segments",
    "burst_reclaim_simulation",
    "log_rate_limit",
    "stalled_tx_restart",
    "queue_limit_and_moderation",
]


def _compiler() -> str | None:
    return shutil.which("clang++") or shutil.which("g++")


class TestEthTx(unittest.TestCase):
    exe: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cxx = _compiler()
        if cxx is None:
            raise unittest.SkipTest("no C++ compiler (clang++ or g++)")
        cls._tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls._tmp.name) / "eth_tx_driver"
        cmd = [
            cxx,
            "-std=c++20",
            "-O1",
            "-Wall",
            "-Wextra",
            "-Werror",
            *KEXT.includes,
            str(DRIVER),
            "-o",
            str(cls.exe),
        ]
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

    def test_headers_are_freestanding_no_fp(self) -> None:
        cxx = _compiler()
        assert cxx is not None
        flags = ["-std=c++20", "-ffreestanding", "-nostdlib", "-fno-builtin", "-fno-exceptions", "-fno-rtti"]
        flags += ["-Wall", "-Wextra", "-Werror", "-c", "-o", os.devnull, "-x", "c++"]
        if "clang" in Path(cxx).name:
            flags += ["--target=aarch64-none-elf", "-mgeneral-regs-only"]
        snippet = (
            '#include "eth_tx.hpp"\n'
            "uint64_t probe(uint32_t head, uint32_t tail, uint32_t tsr) {\n"
            "  malum::eth_tx::Counters c{};\n"
            "  malum::eth_tx::BouncePool p{};\n"
            "  malum::eth_tx::record_tsr(c, tsr);\n"
            "  return malum::eth_tx::ring_avail(head, tail) + c.total_hw_errors() + p.alloc();\n"
            "}\n"
        )
        proc = subprocess.run(
            [cxx, *flags, *KEXT.includes, "-"],
            input=snippet,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)


def _make_case(name: str):
    def test(self: TestEthTx) -> None:
        self.run_case(name)

    test.__name__ = f"test_{name}"
    return test


for _name in CASES:
    setattr(TestEthTx, f"test_{_name}", _make_case(_name))


if __name__ == "__main__":
    unittest.main()
