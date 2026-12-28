"""Runs the add-on slot's display functions of display_bcm2712.cpp against a model of the display controller."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = Path(__file__).resolve().parents[1]
FUNCTIONS = ("scanout_flip_for_display", "scanout_release_for_display", "scanout_flip", "scanout_release",
             "retire_small_scans_locked", "addon_view", "addon_target", "addon_flip", "enable_dual_presentation")


class TestAddonScanout(unittest.TestCase):
    def test_mock_addon(self) -> None:
        source = (ROOT / "drivers/bcm2712/display_bcm2712.cpp").read_text(encoding="utf-8")
        parts = []
        for name in FUNCTIONS:
            m = re.search(rf"^(?:static )?(?:ScanoutResult|RetiredScans|void|bool|IOReturn) {name}\([^;{{]*?(?:\{{\}}[^;{{]*?)*noexcept \{{\n.*?^\}}\n",
                          source, re.M | re.S)
            self.assertIsNotNone(m, name)
            parts.append(m.group(0))
        with tempfile.TemporaryDirectory() as work:
            (Path(work) / "addon_scanout.inc").write_text("\n".join(parts), encoding="utf-8")
            exe = Path(work) / "addon_scanout"
            subprocess.run(["clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", *source_tree.KEXT.includes,
                            "-I", work, ROOT / "tests/drivers/addon_scanout_driver.cpp", "-o", exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
