"""The waits, lifecycle ordering, and sanitizer checks of drivers/v3d71/metal/rv_overlap.h."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class OverlapTest(unittest.TestCase):
    def _run_driver(self, extra_flags):
        compiler = shutil.which("clang") or shutil.which("cc")
        if not compiler:
            self.skipTest("needs a C compiler")
        with tempfile.TemporaryDirectory() as tmp:
            out = f"{tmp}/overlap"
            command = [
                compiler,
                "-std=gnu11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pthread",
                *extra_flags,
                "-I",
                str(ROOT / "drivers/v3d71/metal"),
                str(ROOT / "tests" / "overlap_driver.c"),
                "-o",
                out,
            ]
            build = subprocess.run(command, capture_output=True, text=True, timeout=30)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([out], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_waits_and_lifecycle(self):
        self._run_driver([])

    def test_asan_ubsan(self):
        self._run_driver(["-fsanitize=address,undefined", "-fno-omit-frame-pointer"])

    def test_tsan(self):
        self._run_driver(["-fsanitize=thread", "-fno-omit-frame-pointer"])


if __name__ == "__main__":
    unittest.main()
