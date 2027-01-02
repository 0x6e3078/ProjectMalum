# SPDX-License-Identifier: MIT
"""The driver for the SFP28 ports (drivers/experimental/altra/sfp_altra.cpp and bnxt.hpp), whole, against bnxt_model.cpp's BCM57414.

The model is written from the same source as the driver, FreeBSD's, so it can't show where both misread it."""
import shutil
import subprocess
import sys
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KEXT, CHIP, TESTS = ROOT / "core/kext", ROOT / "drivers/experimental/altra", ROOT / "tests"
CXX = shutil.which("clang++") or shutil.which("g++")
COMMANDS = {"version": 0x00, "reset": 0x11, "register": 0x1D, "capabilities": 0x15, "queues": 0x30, "statistics": 0xB0,
            "ring": 0x50, "group": 0x60, "vnic": 0x40, "vnic settings": 0x42, "filter": 0x90, "receive mask": 0x93,
            "reserve": 0x17}  # the last one is reserving rings, which the driver can do without


@unittest.skipUnless(CXX, "no host C++ compiler")
class TestBnxt(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        cls.exe = f"{folder.name}/model"
        flags = [CXX, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{folder.name}", f"-I{KEXT}", f"-I{CHIP}", "-c"]
        subprocess.run([sys.executable, KEXT / "gen_vma2_kpi.py", "--out-dir", folder.name, "--synthetic"], check=True,
                       stdout=subprocess.DEVNULL)  # vma2_kpi.hpp includes a generated header
        builds = [[*flags, "-include", TESTS / "bnxt_model_io.hpp", CHIP / "sfp_altra.cpp", "-o", f"{folder.name}/driver.o"],
                  [*flags, TESTS / "bnxt_model.cpp", "-o", f"{folder.name}/model.o"]]
        with ThreadPoolExecutor() as pool:
            list(pool.map(lambda c: subprocess.run(c, check=True), builds))
        subprocess.run([CXX, "-pthread", f"{folder.name}/driver.o", f"{folder.name}/model.o", "-o", cls.exe], check=True)

    def run_model(self, *args: str) -> None:
        r = subprocess.run([self.exe, *args], capture_output=True, text=True, timeout=120)
        self.assertEqual((r.returncode, r.stdout), (0, "PASS\n"), r.stderr)

    def test_traffic(self) -> None:
        """Both ports at once, frames up to MTU 9000 and large sends, checked byte for byte; then the cable is pulled"""
        self.run_model("traffic")

    def test_traffic_not_joined(self) -> None:
        self.run_model("single")  # malum_sfp_join=0 malum_sfp_send=0

    def test_traffic_short_commands(self) -> None:
        self.run_model("short")

    def test_lost_frames(self) -> None:
        """Bad frames, no mbufs, both rings full"""
        self.run_model("trouble")

    def test_firmware_dies(self) -> None:
        self.run_model("dies")

    def test_refused_command(self) -> None:
        with ThreadPoolExecutor(4) as pool:  # they mostly wait
            runs = {name: pool.submit(self.run_model, "refuse", hex(number)) for name, number in COMMANDS.items()}
        for name, run in runs.items():
            with self.subTest(name):
                run.result()

    def test_unanswered_command(self) -> None:
        self.run_model("silent", "0x11")

    def test_left_alone(self) -> None:
        for why in ("missing", "smmu", "bridge"):  # no ports in the device tree, an SMMU that is on, another bus than expected
            with self.subTest(why):
                self.run_model(why)


if __name__ == "__main__":
    unittest.main()
