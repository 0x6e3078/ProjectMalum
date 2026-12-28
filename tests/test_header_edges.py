"""The 40-pin header's GPIO edge handling (header_edges.hpp)."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


class TestHeaderEdges(unittest.TestCase):
    def test_header_edges(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run(
                [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", tmp],
                check=True,
                capture_output=True,
            )
            exe = Path(tmp) / "header_edges_driver"
            flags = ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined"]
            subprocess.run(
                [cxx, *flags, "-I", tmp, *KEXT.includes, str(TESTS / "header_edges_driver.cpp"), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
