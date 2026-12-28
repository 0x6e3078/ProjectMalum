"""The block storage methods the NVMe and USB disks share (storage_media.hpp)."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


class TestStorageMedia(unittest.TestCase):
    def test_storage_media(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run(
                [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", tmp],
                check=True,
                capture_output=True,
            )
            exe = Path(tmp) / "storage_media_driver"
            flags = ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined"]
            subprocess.run(
                [cxx, *flags, "-I", tmp, *KEXT.includes, str(TESTS / "storage_media_driver.cpp"), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
