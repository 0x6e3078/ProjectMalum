"""Changed and random input for the code that reads bytes from outside: radio, access point, USB device. Runs the
*_fuzz.cpp programs under AddressSanitizer and UndefinedBehaviorSanitizer."""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT
CXX = shutil.which("clang++") or shutil.which("g++")


@unittest.skipUnless(CXX, "no C++ compiler (clang++ or g++)")
class TestChangedFrames(unittest.TestCase):
    def check(self, name: str, rounds: int, *sources: str) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / name
            if sources:
                subprocess.run([sys.executable, KEXT / "gen_vma2_kpi.py", "--synthetic", "--out-dir", tmp],
                               capture_output=True, check=True)
            built = subprocess.run(
                [CXX, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                 "-fno-sanitize-recover=all", *KEXT.includes, "-I", tmp, TESTS / f"{name}.cpp",
                 *(KEXT / s for s in sources), "-o", exe], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([exe, str(rounds)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn(f"PASS: {rounds} rounds", ran.stdout)

    def test_wifi_receive(self) -> None:
        self.check("wifi_parse_fuzz", 1_000_000)

    def test_wifi_key_handshake(self) -> None:
        self.check("wpa2_fuzz", 20_000, "wifi_native_wpa2.cpp", "wifi_native_sae.cpp")

    def test_bluetooth_stream(self) -> None:
        self.check("bluetooth_fuzz", 200_000)

    def test_usb_configuration(self) -> None:
        self.check("usb_config_fuzz", 1_000_000)


if __name__ == "__main__":
    unittest.main()
