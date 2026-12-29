# SPDX-License-Identifier: MIT
"""Host models for the experimental Mali-G610 kernel driver."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "drivers/experimental/rk3588"
MALI = DRIVER.parent / "mali-g610"


def clean_env():
    return {k: v for k, v in os.environ.items() if k != "CPPFLAGS"}


class TestMali(unittest.TestCase):
    def test_models(self):
        with tempfile.TemporaryDirectory() as td:
            for name in ("mali_power_test", "mali_mcu_test", "mali_mmu_test", "mali_stream_test",
                         "mali_queue_driver", "mali_client_test", "mali_sync_test"):
                source = ROOT / f"tests/rk3588_{name}.cpp"
                exe = Path(td) / name
                for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"], ["-O1", "-fsanitize=address,undefined"]):
                    with self.subTest(name=name, flags=flags):
                        subprocess.run(["clang++", "-std=c++20", "-pthread", "-Wall", "-Wextra", "-Werror",
                                        *flags, f"-I{DRIVER}", f"-I{MALI}", f"-I{ROOT / 'core/kext'}", str(source), "-o", str(exe)],
                                       env=clean_env(), check=True)
                        subprocess.run([str(exe)], env=clean_env(), check=True, timeout=60)

    def test_vm(self):
        source = ROOT / "tests/rk3588_mali_vm_test.cpp"
        fakes = ROOT / "tests/rk3588_mali_vm"
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "mali_vm_test"
            for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"], ["-O1", "-fsanitize=address,undefined"]):
                with self.subTest(flags=flags):
                    subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags,
                                    "-fno-sanitize-recover=all", f"-I{fakes}", f"-I{DRIVER}", f"-I{MALI}", f"-I{ROOT / 'core/kext'}",
                                    str(source), "-o", str(exe)], env=clean_env(), check=True)
                    subprocess.run([str(exe)], env=clean_env(), check=True, timeout=5)
