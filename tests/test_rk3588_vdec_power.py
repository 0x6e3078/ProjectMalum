# SPDX-License-Identifier: MIT
"""rk3588_iommu.hpp and rk3588_vdec_power.hpp with the test that their writer delivered (docs/clean-room/rk3588-video-decoder)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class CleanRoom(unittest.TestCase):
    def test_as_delivered(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as directory:
            driver = Path(directory) / "driver"
            subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", ROOT / "drivers/experimental/rk3588", ROOT / "tests/rk3588_vdec_test.cpp",
                            "-o", driver], check=True)
            done = subprocess.run([driver], capture_output=True, text=True, timeout=60)
            self.assertEqual(done.returncode, 0, done.stdout)
            self.assertRegex(done.stdout, r"^\d+ checks, 0 failed\n$")

    def test_headers_compile_for_the_kernel(self) -> None:
        cxx = shutil.which("clang++")
        if not cxx:
            self.skipTest("no clang++")
        use = """#include "rk3588_iommu.hpp"
#include "rk3588_vdec_power.hpp"
struct Registers { uint32_t rd32(uint32_t); void wr32(uint32_t, uint32_t); };
struct Env { void delay(uint32_t); template <class F> bool wait(uint32_t, F done) { return done(); } };
bool memory(Registers &r, Env &e) { return malum::iommu::start(r, 0x700, 0, e) && !malum::iommu::take_fault(r, 0x700).bus; }
const char *power(Registers &r, Env &e, bool again) { return again ? malum::vdec_power::restart(r, r, e) : malum::vdec_power::on(r, r, e); }
"""
        subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fno-exceptions", "-fno-rtti", "-mgeneral-regs-only",
                        "--target=aarch64-none-elf", "-I", ROOT / "drivers/experimental/rk3588", "-x", "c++", "-c", "-", "-o", "/dev/null"],
                       input=use, text=True, check=True)


if __name__ == "__main__":
    unittest.main()
