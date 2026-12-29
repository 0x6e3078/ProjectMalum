# SPDX-License-Identifier: MIT
"""The clock of RK3588 boards: dates and faults of the HYM8563, the I2C master, and the IORTC against a model of the kernel."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "core" / "kext"
DRIVERS = ROOT / "drivers" / "experimental" / "rk3588"


class TestRk3588Rtc(unittest.TestCase):
    def run_cpp(self, *sources: Path, runs: list[str], extra: tuple[str, ...] = ()) -> None:
        env = {k: v for k, v in os.environ.items() if k != "CPPFLAGS"}
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "t"
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", td],
                           check=True, stdout=subprocess.DEVNULL)  # vma2_kpi.hpp includes a generated header
            for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"]):
                subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags, *extra, f"-I{KEXT}",
                                f"-I{DRIVERS}", f"-I{td}", *map(str, sources), "-o", str(exe)], env=env, check=True)
                for run in runs:
                    done = subprocess.run([str(exe), run], env=env, timeout=120)
                    self.assertEqual(done.returncode, 0, f"failing line, {run}")

    def test_dates_and_faults(self) -> None:
        self.run_cpp(ROOT / "tests" / "rtc_hym8563_driver.cpp", runs=[""])

    def test_clock_registration_and_lifecycle(self) -> None:
        self.run_cpp(ROOT / "tests" / "rtc_boot_driver.cpp", DRIVERS / "rtc_boot.cpp",
                     runs=["absent", "init", "attach", "start", "old", "unset", "valid"],
                     extra=("-fsanitize=address",))


if __name__ == "__main__":
    unittest.main()
