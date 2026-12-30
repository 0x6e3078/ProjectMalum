# SPDX-License-Identifier: MIT
"""Host models for the experimental Mali-G610 kernel driver, and what programs use it through."""
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "drivers/experimental/rk3588"
MALI = DRIVER.parent / "mali-g610"
METAL = MALI / "metal"
GRAPHICS = ROOT / "build/graphics"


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

    def test_drm_layer(self):
        # The Pi's build unpacks the same release, and its patches leave these headers alone.
        headers = [GRAPHICS / "out-mali/mesa-src/include", GRAPHICS / "mesa/include"]
        mesa = next((path for path in headers if (path / "drm-uapi/panthor_drm.h").is_file()), None)
        if sys.platform != "darwin" or not mesa:
            self.skipTest("needs macOS and Mesa's headers under build/graphics")
        sources = [ROOT / "tests/rk3588_mali_drm_shim_test.c", *sorted((METAL / "drm").glob("*.c"))]
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "drm_shim"
            for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"], ["-O1", "-fsanitize=address,undefined"],
                          ["-O1", "-fsanitize=thread"]):
                with self.subTest(flags=flags):
                    subprocess.run(["xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=15.0", "-std=c11",
                                    "-Wall", "-Wextra", "-Werror", *flags, f"-I{MALI}", f"-I{METAL / 'drm'}",
                                    f"-I{METAL / 'drm/include'}", "-isystem", str(mesa), *map(str, sources),
                                    "-o", str(exe)], env=clean_env(), check=True)
                    result = subprocess.run([str(exe)], env=clean_env(), capture_output=True, text=True, timeout=60)
                    self.assertEqual(result.returncode, 0, result.stderr)
