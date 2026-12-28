"""Run the WindowServer mirror range checks (drivers/v3d71/metal/mirror_range.h) on the host."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class TestMirrorRange(unittest.TestCase):
    def test_mirror_ranges(self):
        cc = shutil.which("clang") or shutil.which("clang++")
        if not cc:
            self.skipTest("no clang")
        with tempfile.TemporaryDirectory() as work:
            exe = Path(work) / "mirror_range"
            subprocess.run(
                [cc, "-x", "c", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-I", ROOT / "drivers/v3d71/metal", ROOT / "tests/graphics/test_mirror_range.c", "-o", exe],
                check=True,
            )
            out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
            self.assertIn("PASS", out)


if __name__ == "__main__":
    unittest.main()
