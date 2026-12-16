#!/usr/bin/env python3
"""Host tests for VideoCore mailbox desync protection, thermal watchdog sanity/fail-safe,
and separated low-priority telemetry poller."""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
KEXT = REPO_ROOT / "malum-kext"
DRIVER = Path(__file__).resolve().parent / "mbox_thermal_driver.cpp"

CASES = [
    "mbox_stale_rx_drain",
    "mbox_late_reply_discarded",
    "mbox_wrong_channel_discarded",
    "mbox_timeout_and_gencmd_budget",
    "mbox_header_mismatch_rejected",
    "thermal_plausible_bounds",
    "thermal_reject_implausible_never_throttles",
    "thermal_failsafe_and_clean_recovery",
    "poller_schedule_and_retry",
]


def _compiler() -> str | None:
    return shutil.which("clang++") or shutil.which("g++")


def _extract_function_body(source: str, signature_prefix: str) -> str:
    idx = source.find(signature_prefix)
    if idx < 0:
        raise AssertionError(f"function {signature_prefix!r} not found")
    brace_start = source.find("{", idx)
    if brace_start < 0:
        raise AssertionError(f"opening brace for {signature_prefix!r} not found")
    depth = 0
    for pos in range(brace_start, len(source)):
        ch = source[pos]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[brace_start : pos + 1]
    raise AssertionError(f"unterminated function body for {signature_prefix!r}")


class TestMboxThermalPoller(unittest.TestCase):
    exe: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cxx = _compiler()
        if cxx is None:
            raise unittest.SkipTest("no C++ compiler (clang++ or g++)")
        cls._tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls._tmp.name) / "mbox_thermal_driver"
        cmd = [
            cxx,
            "-std=c++20",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(KEXT),
            str(DRIVER),
            "-o",
            str(cls.exe),
        ]
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        if proc.returncode != 0:
            cls._tmp.cleanup()
            raise AssertionError(f"driver failed to compile:\n{proc.stderr}")

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def run_case(self, name: str) -> None:
        proc = subprocess.run([str(self.exe), name], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_driver_lists_exactly_these_cases(self) -> None:
        proc = subprocess.run([str(self.exe)], capture_output=True, text=True, check=False)
        self.assertEqual(proc.stdout.split(), CASES)

    def test_header_is_freestanding(self) -> None:
        cxx = _compiler()
        assert cxx is not None
        flags = ["-std=c++20", "-ffreestanding", "-nostdlib", "-fno-builtin", "-fno-exceptions", "-fno-rtti"]
        flags += ["-Wall", "-Wextra", "-Werror", "-c", "-o", os.devnull, "-x", "c++"]
        if "clang" in Path(cxx).name:
            flags += ["--target=aarch64-none-elf", "-mgeneral-regs-only"]
        proc = subprocess.run(
            [cxx, *flags, "-I", str(KEXT), "-"],
            input='#include "mbox_protocol.hpp"\n'
            "bool probe(ravyn::mbox::thermal::ThermalWatchdog &wd, uint32_t raw) {\n"
            "  return wd.step(true, raw).throttled;\n"
            "}\n",
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_thermal_watchdog_decoupled_from_slow_poller(self) -> None:
        src = (KEXT / "vc_mailbox.cpp").read_text(encoding="utf-8")
        watchdog_body = _extract_function_body(src, "void thermal_watchdog_thread(void *)")
        poller_body = _extract_function_body(src, "void telemetry_poller_thread(void *)")
        init_body = _extract_function_body(src, "bool init() noexcept")

        # Thermal watchdog must never wait on gencmd / pmic_read_adc or NVMe SMART.
        self.assertNotIn("pmic_read_adc", watchdog_body)
        self.assertNotIn("gencmd(", watchdog_body)
        self.assertNotIn("poll_smart", watchdog_body)

        # Low-priority telemetry poller owns both slow paths and lowers thread priority.
        self.assertIn("lower_current_thread_priority()", poller_body)
        self.assertIn("pmic_read_adc", poller_body)
        self.assertIn("nvme::poll_smart", poller_body)

        # init() spawns both threads independently.
        self.assertRegex(init_body, re.compile(r"kpi_IOCreateThread\(\s*thermal_watchdog_thread\b"))
        self.assertRegex(init_body, re.compile(r"kpi_IOCreateThread\(\s*telemetry_poller_thread\b"))


def _make_case(name: str):
    def test(self: TestMboxThermalPoller) -> None:
        self.run_case(name)

    test.__name__ = f"test_{name}"
    return test


for _name in CASES:
    setattr(TestMboxThermalPoller, f"test_{_name}", _make_case(_name))


if __name__ == "__main__":
    unittest.main()
