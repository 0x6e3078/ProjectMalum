#!/usr/bin/env python3
"""Host tests for Phase 3 sensors (boards/raspberry-pi-5/kext/smc_keys.hpp and drivers/bcm2712/pmic_rails.hpp)."""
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
DRIVER = Path(__file__).resolve().parent / "sensors_driver.cpp"

CASES = [
    "smc_abi_layout",
    "smc_directory_no_fan_no_nvme",
    "smc_directory_readonly_fan_and_nvme",
    "smc_directory_controllable_attributes",
    "f32_ratio_conversion",
    "sp78_and_endian_helpers",
    "target_rpm_decode",
    "pmic_parse_full_output",
    "pmic_parse_rejects_malformed",
    "smc_fan_encoding_and_decode",
    "smc_write_permissions_and_validation",
    "smc_write_fan_semantics",
]


def _compiler() -> str | None:
    return shutil.which("clang++") or shutil.which("g++")


class TestSensors(unittest.TestCase):
    exe: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cxx = _compiler()
        if cxx is None:
            raise unittest.SkipTest("no C++ compiler (clang++ or g++)")
        cls._tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls._tmp.name) / "sensors_driver"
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
            flags += ["--target=aarch64-none-elf", "-nostdinc++", "-mgeneral-regs-only"]
        snippet = (
            '#include "smc_keys.hpp"\n'
            '#include "pmic_rails.hpp"\n'
            "uint32_t probe(const char *txt, const malum::fan::Telemetry &ft) {\n"
            "  auto r = malum::pmic::read(txt, \"VDD_CORE\");\n"
            "  return malum::smc::u64_ratio_to_f32_bits(r.uv, 1000000ULL) ^ "
            "malum::smc::active_key_count(true, ft);\n"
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
    def test(self: TestSensors) -> None:
        self.run_case(name)

    test.__name__ = f"test_{name}"
    return test


for _name in CASES:
    setattr(TestSensors, f"test_{_name}", _make_case(_name))


if __name__ == "__main__":
    unittest.main()
