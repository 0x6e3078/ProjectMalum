"""Runs the hot-plug message functions of display_bcm2712.cpp against model clients."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = Path(__file__).resolve().parents[1]
FUNCTIONS = ("mfb_uc_set_notify", "tell_hotplug", "resend_hotplug_locked", "send_hotplug")


class TestMissedHotplug(unittest.TestCase):
    def test_missed_changes(self) -> None:
        source = (ROOT / "drivers/bcm2712/display_bcm2712.cpp").read_text(encoding="utf-8")
        parts = []
        for name in FUNCTIONS:
            m = re.search(rf"^(?:void|IOReturn) {name}\([^;{{]*?noexcept \{{\n.*?^\}}\n", source, re.M | re.S)
            self.assertIsNotNone(m, name)
            parts.append(m.group(0))
        with tempfile.TemporaryDirectory() as work:
            (Path(work) / "missed_hotplug.inc").write_text("\n".join(parts), encoding="utf-8")
            exe = Path(work) / "missed_hotplug"
            subprocess.run(["clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", *source_tree.KEXT.includes,
                            "-I", work, ROOT / "tests/drivers/missed_hotplug_driver.cpp", "-o", exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
