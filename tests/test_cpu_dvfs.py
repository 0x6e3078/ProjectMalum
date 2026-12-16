#!/usr/bin/env python3
"""Host tests for CPU DVFS governor, clock policy, and thermal/fan interplay."""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
KEXT = REPO_ROOT / "malum-kext"
DRIVER = Path(__file__).resolve().parent / "cpu_dvfs_driver.cpp"

CASES = [
    "table",
    "report_table",
    "load",
    "boost_and_hold",
    "proportional_and_hysteresis",
    "caps",
    "random_invariants",
    "closed_loop",
    "noise",
    "ack_rules",
    "format",
    "overclock_boost_target",
    "thermal_watchdog_82c_drop_and_72c_restore",
    "fan_overclock_lock_interplay",
]


def _compiler() -> str | None:
    return shutil.which("clang++") or shutil.which("g++")


class TestCpuDvfs(unittest.TestCase):
    exe: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cxx = _compiler()
        if cxx is None:
            raise unittest.SkipTest("no C++ compiler (clang++ or g++)")
        cls._tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls._tmp.name) / "cpu_dvfs_driver"
        cmd = [
            cxx,
            "-std=c++20",
            "-O1",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(KEXT),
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

    def test_headers_are_freestanding(self) -> None:
        cxx = _compiler()
        assert cxx is not None
        flags = ["-std=c++20", "-ffreestanding", "-nostdlib", "-fno-builtin", "-fno-exceptions", "-fno-rtti"]
        flags += ["-Wall", "-Wextra", "-Werror", "-c", "-o", os.devnull, "-x", "c++"]
        if "clang" in Path(cxx).name:
            flags += ["--target=aarch64-none-elf", "-mgeneral-regs-only"]
        proc = subprocess.run(
            [cxx, *flags, "-I", str(KEXT), "-"],
            input='#include "cpu_dvfs_governor.hpp"\n'
            '#include "clock_policy.hpp"\n'
            '#include "cpu_report.hpp"\n'
            "uint32_t probe(const ravyn::dvfs::Table &t, ravyn::dvfs::State &s, "
            "const ravyn::mbox::clock_policy::Policy &p) {\n"
            "  return ravyn::dvfs::evaluate(t, ravyn::dvfs::default_params(), s, 600u, p.limits(false).arm);\n"
            "}\n",
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)


def _make_case(name: str):
    def test(self: TestCpuDvfs) -> None:
        self.run_case(name)

    test.__name__ = f"test_{name}"
    return test


for _name in CASES:
    setattr(TestCpuDvfs, f"test_{_name}", _make_case(_name))


if __name__ == "__main__":
    unittest.main()
