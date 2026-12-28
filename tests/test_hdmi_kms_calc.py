"""Host tests for the clean-room HDMI mode-setting math (drivers/bcm2712/hdmi_kms_calc.hpp).

Builds tests/hdmi_kms_calc_test.cpp, which checks every test vector in the engine
specification (PLL/PHY, firmware clocks, HDMI and PixelValve timing words, HVS plane
descriptors and channel offsets, AVI InfoFrames, timing acceptance), and runs it.
The engine itself is compiled with the kext's exact flags by the kext build (scripts/check.sh).
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


class TestHdmiKmsCalc(unittest.TestCase):
    def test_spec_vectors(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "hdmi_kms_calc_test"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", *KEXT.includes,
                 str(TESTS / "hdmi_kms_calc_test.cpp"), "-o", str(exe)],
                check=True,
            )
            out = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
            self.assertIn("0 failures", out.stdout)


if __name__ == "__main__":
    unittest.main()
