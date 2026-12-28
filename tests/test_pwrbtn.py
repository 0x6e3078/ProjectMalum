"""Host tests for the power button decoding, HID encoding and debounce (pwrbtn_bcm2712.hpp, from Pectin)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent


class TestPowerButton(unittest.TestCase):
    def test_host(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "pwrbtn_host_test"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
                 *source_tree.KEXT.includes, TESTS / "pwrbtn_host_test.cpp", "-o", exe],
                check=True,
            )
            out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
            self.assertIn("12/12 passed", out)


if __name__ == "__main__":
    unittest.main()
