"""Host unit tests for malum-kext/freeze_probe.{hpp,cpp}."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


class TestFreezeProbe(unittest.TestCase):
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
        cls.exe = tmp_path / "freeze_probe_driver"
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-DMALUM_HOST_TEST",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(KEXT),
                "-I",
                str(tmp_path),
                str(TESTS / "freeze_probe_driver.cpp"),
                str(KEXT / "freeze_probe.cpp"),
                "-o",
                str(cls.exe),
            ],
            check=True,
        )

    def test_freeze_probe_host_suite(self):
        res = subprocess.run([str(self.exe)], check=True, capture_output=True, text=True)
        self.assertIn("all assertions passed", res.stdout)


if __name__ == "__main__":
    unittest.main()
