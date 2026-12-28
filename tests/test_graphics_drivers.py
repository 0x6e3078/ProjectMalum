"""Exercise the same V3D and display contracts used by the freestanding driver."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = Path(__file__).resolve().parents[1]
KEXT = source_tree.KEXT


class TestGraphicsDrivers(unittest.TestCase):
    def test_driver_contracts(self):
        with tempfile.TemporaryDirectory() as work:
            subprocess.run(
                [sys.executable, KEXT / "gen_vma2_kpi.py", "--synthetic", "--out-dir", work],
                check=True,
            )
            for src in sorted((ROOT / "tests/drivers").glob("*_test.cpp")):
                with self.subTest(driver=src.stem):
                    exe = Path(work) / src.stem
                    sources = [src]
                    if src.name == "edid_host_test.cpp":
                        sources.append(KEXT / "display_edid.cpp")
                    subprocess.run(
                        ["clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
                         *KEXT.includes, "-I", work, *sources, "-o", exe], check=True,
                    )
                    subprocess.run([exe], check=True)
