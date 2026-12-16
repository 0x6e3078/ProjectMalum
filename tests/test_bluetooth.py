"""Host tests for Phase 10 Bluetooth (H4 framing, radio boot handoff, serial constants)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent


class TestBluetoothHost(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "bluetooth_driver"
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
                TESTS / "bluetooth_driver.cpp",
                "-o",
                cls.exe,
            ],
            check=True,
        )

    def run_case(self, name: str) -> None:
        subprocess.run([self.exe, name], check=True)

    def test_h4_fragmented(self):
        self.run_case("h4_fragmented")

    def test_h4_payloads(self):
        self.run_case("h4_payloads")

    def test_h4_events(self):
        self.run_case("h4_events")

    def test_radio_boot_data(self):
        self.run_case("radio_boot_data")

    def test_serial_constants(self):
        self.run_case("serial_constants")


if __name__ == "__main__":
    unittest.main()
