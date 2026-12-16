"""Host tests for NVMe SMART IOUserClient request decoding, snapshot, and rate-limited sampling."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent


class TestNvmeSmartUserClient(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "nvme_smart_uc_driver"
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
                TESTS / "nvme_smart_uc_driver.cpp",
                "-o",
                cls.exe,
            ],
            check=True,
        )

    def run_case(self, name: str) -> None:
        subprocess.run([self.exe, name], check=True)

    def test_smart_requests(self):
        self.run_case("smart_requests")

    def test_smart_sampling(self):
        self.run_case("smart_sampling")

    def test_smart_snapshot(self):
        self.run_case("smart_snapshot")


if __name__ == "__main__":
    unittest.main()
