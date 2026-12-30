# SPDX-License-Identifier: MIT
"""RK3588 display registers, EDID, frame latching and pointer geometry."""

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class Hdmi(unittest.TestCase):
    def test_phy(self):
        self.run_model("hdptx_test.cpp")

    def test_display(self):
        self.run_model("rk3588_hdmi_model.cpp")

    def run_model(self, source):
        with tempfile.TemporaryDirectory() as work:
            exe = Path(work) / "hdmi"
            for flags in (["-O0", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
                          ["-O2", "-DNDEBUG"]):
                with self.subTest(flags=flags):
                    subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags,
                                    "-I", ROOT / "core/kext", "-I", ROOT / "drivers/experimental/rk3588",
                                    ROOT / "tests" / source, "-o", exe], check=True)
                    subprocess.run([exe], timeout=15, check=True)
