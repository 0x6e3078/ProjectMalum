"""Host tests for the variable blur's summed-area table (drivers/v3d71/metal/integral.h, vblur_window.h).

Builds tests/graphics/test_integral.c (malum_integral against a scalar reference, and
malum_integral_rect against malum_integral bit for bit) and tests/graphics/test_vblur_window.c
(every cell a blur draw reads lies in the window malum_vblur_sat_window returns) with the host
clang and runs them. tests/graphics.sh runs the same programs on the Mac.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
METAL = TESTS.parent / "drivers/v3d71/metal"


class TestIntegral(unittest.TestCase):
    def build_and_run(self, name, expect):
        cc = shutil.which("clang")
        if not cc:
            self.skipTest("no host clang (the headers use clang vector extensions)")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / name
            base = [cc, "-std=c11", "-O2", "-Wall", "-Werror", "-I", str(METAL),
                    str(TESTS / "graphics" / f"test_{name}.c"), "-o", str(exe), "-lm"]
            sanitized = subprocess.run(base + ["-fsanitize=undefined,address"], capture_output=True, text=True)
            if sanitized.returncode != 0:
                subprocess.run(base, check=True)
            out = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
            for text in expect:
                self.assertIn(text, out.stdout)

    def test_integral(self):
        self.build_and_run("integral", ["PASS all half encodings", "half-float windows match", "BGRA8 windows match"])

    def test_vblur_window(self):
        self.build_and_run("vblur_window", ["PASS fixed windows", "random draws inside their windows"])


if __name__ == "__main__":
    unittest.main()
