"""Host tests for Phase 9 BCM2712 HDMI audio pure logic."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent


class TestHdmiAudio(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "hdmi_audio_driver"
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                TESTS.parent / "malum-kext",
                TESTS / "hdmi_audio_driver.cpp",
                "-o",
                cls.exe,
            ],
            check=True,
        )

    def run_case(self, name: str) -> None:
        subprocess.run([self.exe, name], check=True)

    def test_edid_lpcm(self):
        self.run_case("edid_lpcm")

    def test_tmds_and_cts(self):
        self.run_case("tmds_and_cts")

    def test_pcm16(self):
        self.run_case("pcm16")

    def test_subframe(self):
        self.run_case("subframe")

    def test_dma_block(self):
        self.run_case("dma_block")

    def test_fdt_route(self):
        self.run_case("fdt_route")


if __name__ == "__main__":
    unittest.main()
