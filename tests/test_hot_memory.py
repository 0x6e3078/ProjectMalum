#!/usr/bin/env python3
"""Host tests for the kext's copy and clear helpers (hot_memory.hpp), in both builds."""
from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

REPO_ROOT = Path(__file__).resolve().parent.parent
KEXT = source_tree.KEXT
DRIVER = Path(__file__).resolve().parent / "hot_memory_driver.cpp"


class TestHotMemory(unittest.TestCase):
    def _run(self, *defines: str) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if cxx is None:
            self.skipTest("no C++ compiler (clang++ or g++)")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "hot_memory_driver"
            build = subprocess.run(
                [cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=alignment",
                 "-fno-sanitize-recover=alignment", *defines, *KEXT.includes, str(DRIVER), "-o", str(exe)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(build.returncode, 0, msg=build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, msg=run.stderr)
            self.assertIn("ALL PASSED", run.stdout)

    def test_equal_to_the_byte_loops(self) -> None:
        self._run()

    def test_plain_build(self) -> None:
        self._run("-DMALUM_PLAIN_LOOPS")


if __name__ == "__main__":
    unittest.main()
