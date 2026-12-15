"""Run the Pi 5 board policy against synthetic firmware and I/O samples."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent


class TestPi5Board(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "pi5_board_driver"
        subprocess.run(
            [
                cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
                "-I", TESTS.parent / "malum-kext", TESTS / "pi5_board_driver.cpp",
                "-o", cls.exe,
            ],
            check=True,
        )

    def run_case(self, name):
        subprocess.run([self.exe, name], check=True)

    def test_serial_words(self):
        self.run_case("serial_words")

    def test_tag_reply(self):
        self.run_case("tag_reply")
