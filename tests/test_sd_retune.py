"""Host test for the SD bus re-tune / step-down policy (core/kext/sd_retune.hpp)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent


class TestSdRetune(unittest.TestCase):
    def test_policy(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "sd_retune_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
                 *source_tree.KEXT.includes, TESTS / "sd_retune_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
