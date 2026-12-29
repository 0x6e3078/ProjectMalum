# SPDX-License-Identifier: MIT
"""Adversarial host tests for Task BO: minimal BF fail-closed SMART/no-HMB guard integrated into BK."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


def cut(source: str, start: str, end: str = "\n}\n") -> str:
    at = source.index(start)
    return source[at : source.index(end, at) + len(end)]


class TestNvmeBfSmartGate(unittest.TestCase):
    def _build_and_run(self, extra_flags=()):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = source_tree.nvme_driver()
        types = nvme[
            nvme.index("/* NVMe Controller Registers (BAR0) */") : nvme.index("NvmeDriver *g_nvme = nullptr;")
        ]
        parts = [
            "inline void trim_ascii(",
            "inline uint64_t read_le64(",
            "inline bool driver_online(",
            "inline uint32_t read_le32(",
            "inline uint16_t read_le16(",
            "inline void ring_sq_doorbell(",
            "inline void ring_cq_doorbell(",
            "void reset_queue_indices(",
            "bool init_queue_pair(",
            "void release_queue_pair(",
            "void cleanup_driver(",
            "bool submit_sync_cmd(",
            "bool wait_csts_ready(",
            "DeviceDone stop_controller_dma(",
            ("struct DriveConfig {", "\n};\n"),
            "bool check_interrupt(",
            "bool enable_controller_and_create_ioq(",
            "bool enable_host_memory(",
            "bool setup_host_memory(",
            "bool configure_power_management(",
            "bool nvme_identify_and_smart(",
            "bool is_online(",
            "void query_info(",
            "bool stop_dma_and_end_io_locked(",
            "bool shutdown_notify(",
            "void quarantine_exposed_driver(",
            "bool start_controller(",
            ("struct Endpoint {", "\n};\n"),
            "bool find_drive(",
            "bool register_nvme(",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_init_types.inc").write_text(types, encoding="utf-8")
            (Path(tmp) / "nvme_init.inc").write_text(
                "".join(cut(nvme, p) if isinstance(p, str) else cut(nvme, *p) for p in parts),
                encoding="utf-8",
            )
            exe = Path(tmp) / "nvme_bf_smart_gate_driver"
            cmd = [
                cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Wno-missing-field-initializers",
                "-Wno-unused-function",
                "-pthread",
                *extra_flags,
                *KEXT.includes,
                "-I",
                tmp,
                str(TESTS / "nvme_bf_smart_gate_driver.cpp"),
                "-o",
                str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            if res.returncode != 0:
                self.fail(f"compile failed:\n{res.stderr}\n{res.stdout}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False, timeout=60)
            self.assertEqual(run.returncode, 0, msg=f"stderr:\n{run.stderr}\nstdout:\n{run.stdout}")
            self.assertIn("nvme_bf_smart_gate: OK", run.stdout)

    def test_bf_smart_gate_native(self):
        self._build_and_run()

    def test_bf_smart_gate_tsan(self):
        if not shutil.which("clang++"):
            raise unittest.SkipTest("clang++ required for TSAN")
        self._build_and_run(extra_flags=("-fsanitize=thread", "-g"))

    def test_source_invariants_no_power_probe_and_default_off_pacing(self):
        nvme = source_tree.nvme_driver()
        self.assertNotIn("malum_nvme_power_probe", nvme)
        self.assertNotIn("nvme_power_telemetry.hpp", nvme)
        self.assertIn("malum_nvme_bg_pace_us", nvme)
        self.assertIn("admin_uncertain", nvme)
        self.assertIn("kNvmeRwFuaBit", nvme)


if __name__ == "__main__":
    unittest.main()
