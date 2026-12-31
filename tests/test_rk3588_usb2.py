# SPDX-License-Identifier: MIT
"""Host tests for RK3588 USB 2.0 OHCI HID driver (PR 4b)."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RK3588_DRV = ROOT / "drivers" / "experimental" / "rk3588"
HOST_TEST_CPP = ROOT / "tests" / "rk3588_usb2_host_test.cpp"
KEXT_BUILDER = ROOT / "core" / "kext" / "build_malum_kext.py"


def _host_cxx() -> str | None:
    if sys.platform == "darwin" and Path("/usr/bin/clang++").is_file():
        return "/usr/bin/clang++"
    return shutil.which("clang++") or shutil.which("g++")


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)
    return env


class Rk3588Usb2Tests(unittest.TestCase):
    def test_usb2_ohci_proto_host_cpp_debug_and_release(self) -> None:
        cxx = _host_cxx()
        if not cxx:
            self.skipTest("no host C++ compiler found")
        with tempfile.TemporaryDirectory() as td:
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"rk3588_usb2_host_test_{tag}"
                subprocess.run(
                    [
                        cxx,
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        *flags,
                        f"-I{RK3588_DRV}",
                        str(HOST_TEST_CPP),
                        "-o",
                        str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_rock5b_kext_builds_with_usb2_ohci_driver(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            build_dir = Path(td) / "rock5b-usb2-kext"
            res = subprocess.run(
                [
                    sys.executable,
                    str(KEXT_BUILDER),
                    "--board",
                    "rock-5b",
                    "--experimental",
                    "--compile-only",
                    "--synthetic-kpi",
                    "--build-dir",
                    str(build_dir),
                ],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("Built clean C++20 suite", res.stdout)
            self.assertTrue((build_dir / "rk3588_usb2_ohci.o").is_file())
            self.assertTrue((build_dir / "rk3588_usb2_hid.o").is_file())


if __name__ == "__main__":
    unittest.main()
