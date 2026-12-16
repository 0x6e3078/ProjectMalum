"""Host tests for Phase 1 platform foundations (D0 stepping, sysinfo, FDT reader/cooling/console)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent


class TestPlatformFdt(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "platform_fdt_driver"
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
                TESTS / "platform_fdt_driver.cpp",
                "-o",
                cls.exe,
            ],
            check=True,
        )

    def run_case(self, name: str) -> None:
        subprocess.run([self.exe, name], check=True)

    def test_d0_stepping(self):
        self.run_case("d0_stepping")

    def test_product_name(self):
        self.run_case("product_name")

    def test_sysinfo_parse(self):
        self.run_case("sysinfo_parse")

    def test_fdt_reader(self):
        self.run_case("fdt_reader")

    def test_fdt_cooling(self):
        self.run_case("fdt_cooling")

    def test_fdt_console(self):
        self.run_case("fdt_console")


if __name__ == "__main__":
    unittest.main()
