#!/usr/bin/env python3
"""Host tests for Wi-Fi SDIO/SDPCM datapath performance helpers (wifi_sdio_perf.hpp)."""
from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

REPO_ROOT = Path(__file__).resolve().parent.parent
KEXT = source_tree.KEXT
TESTS = Path(__file__).resolve().parent


def _compiler() -> str | None:
    return shutil.which("clang++") or shutil.which("g++")


class TestWifiSdioPerf(unittest.TestCase):
    def test_wifi_sdio_perf_helpers(self) -> None:
        cxx = _compiler()
        if cxx is None:
            self.skipTest("no C++ compiler (clang++ or g++)")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "wifi_sdio_perf_driver"
            build = subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    *KEXT.includes,
                    str(TESTS / "wifi_sdio_perf_driver.cpp"),
                    "-o",
                    str(exe),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(build.returncode, 0, msg=build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, msg=run.stderr)
            self.assertIn("ALL PASSED", run.stdout)


if __name__ == "__main__":
    unittest.main()
