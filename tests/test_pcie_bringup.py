"""pcie_bringup_bcm2712.cpp against a model of the controller: which registers it writes, in which order and how long it
waits, what it does when something doesn't answer, and what it leaves alone."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

HERE = Path(__file__).resolve().parent


class PcieBringup(unittest.TestCase):
    def test_start(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no C++ compiler")
        source = source_tree.KEXT / "pcie_bringup_bcm2712.cpp"
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "t"
            # the stand-in for vma2_kpi.hpp has to come before the real one
            subprocess.run([cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-sanitize-recover=all", f"-I{HERE / 'pcie_bringup'}", f"-I{source.parent}",
                            str(HERE / "pcie_bringup_driver.cpp"), str(source), "-o", str(exe)], check=True)
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
