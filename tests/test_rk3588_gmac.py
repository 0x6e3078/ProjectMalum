# SPDX-License-Identifier: MIT
"""The RK3588 GMAC driver and its en0 registration, compiled for this computer against models of the MAC, PHY and IOKit."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "core" / "kext"
DRIVERS = ROOT / "drivers" / "experimental" / "rk3588"


class TestRk3588Gmac(unittest.TestCase):
    def run_cpp(self, *sources: Path, runs: list[str]) -> None:
        env = {k: v for k, v in os.environ.items() if k != "CPPFLAGS"}
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "t"
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", td],
                           check=True, stdout=subprocess.DEVNULL)  # vma2_kpi.hpp includes a generated header
            includes = [f"-I{d}" for d in (KEXT, DRIVERS, td)]
            for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"]):
                subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags, *includes,
                                *map(str, sources), "-o", str(exe)], env=env, check=True)
                for run in runs:
                    done = subprocess.run([str(exe), run], env=env, timeout=120)
                    self.assertEqual(done.returncode, 0, f"failing line, {run}")

    def test_en0_registry_entry(self) -> None:
        self.run_cpp(ROOT / "tests" / "rk3588_eth_registry_test.cpp", DRIVERS / "rk3588_eth_registry.cpp",
                     runs=["attached", "failure", "allocation", "start"])

    def test_driver_against_model_mac(self) -> None:
        self.run_cpp(ROOT / "tests" / "rk3588_gmac_driver.cpp", DRIVERS / "rk3588_gmac.cpp",
                     runs=["pure", "no-tree", "no-tx-delay", "no-mac-addr", "no-clock", "no-mac", "no-phy", "other-phy", "no-mdio",
                           "no-ifnet", "worker", "prepare", "segment", "high", "cache", "driver"])


if __name__ == "__main__":
    unittest.main()
