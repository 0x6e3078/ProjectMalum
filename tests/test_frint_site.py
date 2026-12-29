# SPDX-License-Identifier: MIT
"""FRINT32Z in generated JavaScript (core/kext/frint_site.h) and where that is (core/kext/jit_code.cpp)."""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "core/kext"


class FrintSite(unittest.TestCase):
    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc") and shutil.which("qemu-aarch64"),
                         "needs aarch64-linux-gnu-gcc and qemu-aarch64")
    def test_against_the_instruction(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "diff"
            subprocess.run(["aarch64-linux-gnu-gcc", "-static", "-O2", "-Wall", "-Wextra", "-Werror", "-march=armv8.5-a",
                            "-I", str(KEXT), str(TESTS / "frint_site_diff.c"), "-o", str(exe)],
                           check=True)
            done = subprocess.run(["qemu-aarch64", "-cpu", "max", str(exe)], capture_output=True, text=True, timeout=120)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertTrue(done.stdout.endswith("PASS\n"), done.stdout)

    def test_generated_code(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as directory:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", directory],
                           check=True, capture_output=True)
            exe = Path(directory) / "driver"
            subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-DMALUM_HOST_TEST", "-I", str(KEXT), "-I",
                            directory, str(TESTS / "jit_code_driver.cpp"), str(KEXT / "jit_code.cpp"), "-o", str(exe)],
                           check=True)
            done = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        self.assertEqual((done.returncode, done.stdout), (0, "ok\n"))


if __name__ == "__main__":
    unittest.main()
