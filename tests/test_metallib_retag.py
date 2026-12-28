"""Host tests for the iOS Simulator metallib header retag (drivers/v3d71/metal/metallib_retag.h).

Builds tests/metallib_retag_test.c and runs it. The plug-in uses the same header inside the
Simulator's Metal host (plugin/device.inc, -newLibraryWithData:).
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
METAL = TESTS.parent / "drivers/v3d71/metal"


class TestMetallibRetag(unittest.TestCase):
    def test_retag(self):
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "metallib_retag_test"
            subprocess.run(
                [cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-I", str(METAL),
                 str(TESTS / "metallib_retag_test.c"), "-o", str(exe)],
                check=True,
            )
            out = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
            self.assertIn("0 failures", out.stdout)


if __name__ == "__main__":
    unittest.main()
