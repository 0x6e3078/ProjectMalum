# SPDX-License-Identifier: MIT
"""Adversarial true-code host tests for Task BW: fatal/invalid CSTS gate on matching success CQEs (native + TSAN)."""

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


class TestNvmeH1FatalStateGate(unittest.TestCase):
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
            "bool recover_host_memory_locked(",
            "bool stop_dma_and_end_io_locked(",
            "bool nvme_recover_controller_locked(",
            "bool nvme_identify_and_smart(",
            "bool is_online(",
            "void query_info(",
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
            exe = Path(tmp) / "nvme_h1_fatal_state_gate_driver"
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
                str(TESTS / "nvme_h1_fatal_state_gate_driver.cpp"),
                "-o",
                str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            if res.returncode != 0:
                self.fail(f"compile failed:\n{res.stderr}\n{res.stdout}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False, timeout=60)
            self.assertEqual(run.returncode, 0, msg=f"stderr:\n{run.stderr}\nstdout:\n{run.stdout}")
            self.assertIn("nvme_h1_fatal_state_gate: OK", run.stdout)

    def test_h1_fatal_state_gate_native(self):
        self._build_and_run()

    def test_h1_fatal_state_gate_tsan(self):
        if not shutil.which("clang++"):
            raise unittest.SkipTest("clang++ required for TSAN")
        self._build_and_run(extra_flags=("-fsanitize=thread", "-g"))


if __name__ == "__main__":
    unittest.main()
