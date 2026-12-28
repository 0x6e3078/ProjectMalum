"""Host unit tests for Phase 8 (RP1 40-pin header: GPIO, I2C, SPI, UART, RP1 PCIe2, FDT)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent


class TestHeader(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "header_driver"
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                *source_tree.KEXT.includes,
                TESTS / "header_driver.cpp",
                "-o",
                cls.exe,
            ],
            check=True,
        )

    def run_case(self, name: str) -> None:
        subprocess.run([self.exe, name], check=True)

    def test_serial_line(self):
        self.run_case("serial_line")

    def test_header_pins_and_requests(self):
        self.run_case("header_pins_and_requests")

    def test_i2c_transaction(self):
        self.run_case("i2c_transaction")

    def test_spi_ssi(self):
        self.run_case("spi_ssi")

    def test_rp1_endpoint(self):
        self.run_case("rp1_endpoint")

    def test_header_config_and_targets(self):
        self.run_case("header_config_and_targets")

    def test_rp1_usb_interrupts(self):
        self.run_case("rp1_usb_interrupts")

    def test_pcie1_msi(self):
        self.run_case("pcie1_msi")


if __name__ == "__main__":
    unittest.main()
