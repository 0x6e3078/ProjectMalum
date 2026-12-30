"""Runs the flip functions of display_bcm2712.cpp against a model of the HVS."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = Path(__file__).resolve().parents[1]


class TestFlipCounts(unittest.TestCase):
    def cut(self, path: str, start: str) -> str:
        source = (ROOT / path).read_text(encoding="utf-8")
        m = re.search(rf"^{start}.*?^\}};?\n", source, re.M | re.S)
        self.assertIsNotNone(m, start)
        return m.group(0)

    def test_a_flip_on_the_screen_is_confirmed(self) -> None:
        driver = "drivers/bcm2712/display_bcm2712.cpp"
        code = self.cut(driver, r"uint32_t scanout_busy_locked\(") + self.cut(driver, r"void scanout_arm_locked\(")
        code, barriers = re.subn(r"asm volatile\([^;]*;", "", code)
        self.assertEqual(barriers, 1)
        stats = self.cut("drivers/bcm2712/display_bcm2712.hpp", r"struct ScanoutStats \{")
        with tempfile.TemporaryDirectory() as work:
            (Path(work) / "flip_counts.inc").write_text(code, encoding="utf-8")
            (Path(work) / "flip_counts_stats.inc").write_text(stats, encoding="utf-8")
            exe = Path(work) / "flip_counts"
            subprocess.run(["clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", *source_tree.KEXT.includes,
                            "-I", work, ROOT / "tests/drivers/flip_counts_driver.cpp", "-o", exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
