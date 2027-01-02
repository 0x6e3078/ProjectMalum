#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for the RK3588 TSADC thermal sensor & PWM1 fan controller."""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "core" / "kext"
DRIVERS = ROOT / "drivers" / "experimental" / "rk3588"
BOARD_TOML = ROOT / "boards" / "experimental" / "rock-5b" / "board.toml"
HOST_TEST = Path(__file__).resolve().parent / "rk3588_fan_host_test.cpp"


def _compiler() -> str:
    cxx = shutil.which("clang++") or shutil.which("g++")
    if cxx is None:
        raise unittest.SkipTest("no C++ compiler (clang++ or g++)")
    return cxx


class TestRk3588Fan(unittest.TestCase):
    def test_host_debug_and_release(self) -> None:
        cxx = _compiler()
        env = {k: v for k, v in os.environ.items() if k != "CPPFLAGS"}
        variants = [
            ("debug-asan-ubsan", ["-O0", "-g", "-fsanitize=address,undefined"]),
            ("release", ["-O2", "-DNDEBUG"]),
        ]
        with tempfile.TemporaryDirectory() as td:
            for name, flags in variants:
                with self.subTest(variant=name):
                    exe = Path(td) / f"rk3588_fan_host_test_{name}"
                    cmd = [
                        cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags,
                        f"-I{KEXT}", f"-I{DRIVERS}", str(HOST_TEST), "-o", str(exe),
                    ]
                    comp = subprocess.run(cmd, env=env, capture_output=True, text=True, check=False)
                    self.assertEqual(comp.returncode, 0, f"{name} compile failed:\n{comp.stderr}")
                    run = subprocess.run([str(exe)], env=env, capture_output=True, text=True, timeout=60, check=False)
                    self.assertEqual(run.returncode, 0, f"{name} run failed:\n{run.stdout}{run.stderr}")

    def test_proto_header_is_freestanding(self) -> None:
        cxx = _compiler()
        flags = ["-std=c++20", "-ffreestanding", "-nostdlib", "-nostdinc++", "-fno-builtin",
                 "-fno-exceptions", "-fno-rtti", "-Wall", "-Wextra", "-Werror", "-c", "-o", os.devnull, "-x", "c++"]
        if "clang" in Path(cxx).name:
            flags += ["--target=aarch64-none-elf", "-mgeneral-regs-only"]
        proc = subprocess.run(
            [cxx, *flags, f"-I{KEXT}", f"-I{DRIVERS}", "-"],
            input=(
                '#include "rk3588_fan_proto.hpp"\n'
                "uint32_t probe(uint32_t raw, uint32_t duty) {\n"
                "    int32_t t = 0;\n"
                "    if (!malum::rk3588_fan::tsadc_code_to_millic(raw, t)) return 0u;\n"
                "    return malum::rk3588_fan::pwm_duty_ticks(duty) + malum::rk3588_fan::tsadc_millic_to_code(t);\n"
                "}\n"
            ),
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_rock5b_board_toml_includes_fan(self) -> None:
        data = tomllib.loads(BOARD_TOML.read_text(encoding="utf-8"))
        self.assertIn("rk3588_fan.cpp", data["sources"])


if __name__ == "__main__":
    unittest.main()
