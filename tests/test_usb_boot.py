"""Host tests for Phase 7: deterministic root selection, GPT/block I/O, and USB storage hardening."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


class TestUsbBootAndStorage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        tmp_path = Path(tmp.name)
        subprocess.run(
            [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", str(tmp_path)],
            check=True,
            capture_output=True,
        )
        cls.exe = tmp_path / "usb_boot_driver"
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-pthread",
                "-Wall",
                "-Wextra",
                "-Werror",
                *KEXT.includes,
                "-I",
                str(tmp_path),
                str(TESTS / "usb_boot_driver.cpp"),
                str(KEXT / "boot_device.cpp"),
                "-o",
                str(cls.exe),
            ],
            check=True,
        )

    def run_case(self, name: str) -> None:
        subprocess.run([str(self.exe), name], check=True)

    def test_bootdev_partuuid(self):
        self.run_case("bootdev_partuuid")

    def test_bootdev_last_token_and_malformed(self):
        self.run_case("bootdev_last_token_and_malformed")

    def test_bootdev_existing_and_fallbacks(self):
        self.run_case("bootdev_existing_and_fallbacks")

    def test_bootdev_other_disks_wait(self):
        self.run_case("bootdev_other_disks_wait")

    def test_bootdev_root_is_on(self):
        self.run_case("bootdev_root_is_on")

    def test_gpt_and_block_io(self):
        self.run_case("gpt_and_block_io")

    def test_usb_attachment(self):
        self.run_case("usb_attachment")

    def test_usb_bot(self):
        self.run_case("usb_bot")

    def test_usb_readiness(self):
        self.run_case("usb_readiness")


if __name__ == "__main__":
    unittest.main()
