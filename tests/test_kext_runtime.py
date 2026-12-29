#!/usr/bin/env python3
"""core/kext/kext_runtime.cpp: klog()'s arguments reach IOLog() the way Darwin passes them, on an emulated Arm processor, and
no board or driver brings its own copy."""
from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
SOURCE = TESTS.parent / "core" / "kext" / "kext_runtime.cpp"
CXX = shutil.which("aarch64-linux-gnu-g++")
QEMU = shutil.which("qemu-aarch64") or shutil.which("qemu-aarch64-static")


class KextRuntime(unittest.TestCase):
    @unittest.skipUnless(CXX and QEMU, "needs aarch64-linux-gnu-g++ and qemu-aarch64")
    def test_on_an_arm_processor(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "runtime"
            # -fno-builtin: the test wants the file's own memcpy() and memset(), not the compiler's idea of them
            subprocess.run([CXX, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-fno-builtin", "-static", str(SOURCE),
                            str(TESTS / "kext_runtime_driver.cpp"), "-o", str(exe)], check=True)
            r = subprocess.run([QEMU, str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual((r.returncode, r.stdout), (0, "ok\n"), r.stderr)

    def test_only_one_place_has_them(self) -> None:
        root = TESTS.parent
        for folder in ("boards", "drivers", "core"):
            for path in (root / folder).rglob("*.cpp"):
                if path != SOURCE:
                    self.assertNotIn(".global malum_darwin_iolog_tramp", path.read_text(encoding="utf-8"), path)


if __name__ == "__main__":
    unittest.main()
