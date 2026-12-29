# SPDX-License-Identifier: MIT
"""Host tests for RK3588 PCIe Realtek RTL8125B 2.5GbE Ethernet driver."""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RK3588_DRIVERS = ROOT / "drivers" / "experimental" / "rk3588"


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)
    return env


def _host_cxx() -> str | None:
    if sys.platform == "darwin" and Path("/usr/bin/clang++").is_file():
        return "/usr/bin/clang++"
    return shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")


class Rk3588EthernetTests(unittest.TestCase):
    def test_rtl8125_proto_host_cpp_debug_and_release(self) -> None:
        cxx = _host_cxx()
        if cxx is None:
            self.skipTest("host C++ compiler not installed")
        src = ROOT / "tests" / "rk3588_rtl8125_host_test.cpp"
        with tempfile.TemporaryDirectory() as td:
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"rk3588_rtl8125_{tag}"
                subprocess.run(
                    [
                        cxx,
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        *flags,
                        f"-I{RK3588_DRIVERS}",
                        str(src),
                        "-o",
                        str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_rock5b_kext_builds_with_rtl8125_driver(self) -> None:
        for tool in ("clang++", "ld.lld", "llvm-objcopy", "llvm-nm"):
            if shutil.which(tool) is None:
                self.skipTest(f"{tool} not installed")
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td) / "rock5b-eth-kext"
            res = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "core" / "kext" / "build_malum_kext.py"),
                    "--board",
                    "rock-5b",
                    "--experimental",
                    "--compile-only",
                    "--synthetic-kpi",
                    "--build-dir",
                    str(out_dir),
                ],
                env=_clean_env(),
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("Built clean C++20 suite", res.stdout)
            self.assertTrue((out_dir / "rk3588_rtl8125.o").is_file())
            self.assertTrue((out_dir / "rk3588_eth_registry.o").is_file())


if __name__ == "__main__":
    unittest.main()
