# SPDX-License-Identifier: MIT
"""True-code host & TSAN tests for Task BY: explicit tail::Config initialization in register_nvme()."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


def cut(source: str, start: str, end: str = "\n}\n") -> str:
    at = source.index(start)
    return source[at : source.index(end, at) + len(end)]


class TestNvmeByTailConfigInit(unittest.TestCase):
    def _build_and_run(self, nvme_path: Path, extra_flags=(), expect_fail: bool = False):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = nvme_path.read_text(encoding="utf-8")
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
            *(["bool configure_power_management("] if "bool configure_power_management(" in nvme else []),
            "void reset_tail_pace_locked(",
            "void wake_offline_waiters_locked(",
            "tail::State tail_state_locked(",
            "int try_acquire_slot_locked(",
            "int try_acquire_slot(",
            "void unlock_and_sleep(",
            "int acquire_slot(",
            "void release_slot(",
            "bool nvme_identify_and_smart(",
            "bool is_online(",
            "void query_info(",
            "bool stop_dma_and_end_io_locked(",
            "bool shutdown_notify(",
            "void quarantine_exposed_driver(",
            "bool start_controller(",
            "bool register_nvme(",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_init_types.inc").write_text(types, encoding="utf-8")
            (Path(tmp) / "nvme_by_real.inc").write_text(
                "".join(cut(nvme, p) if isinstance(p, str) else cut(nvme, *p) for p in parts),
                encoding="utf-8",
            )
            exe = Path(tmp) / "nvme_by_tail_config_init_driver"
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
                "-I",
                str(KEXT),
                "-I",
                tmp,
                str(TESTS / "nvme_by_tail_config_init_driver.cpp"),
                "-o",
                str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            if res.returncode != 0:
                self.fail(f"compile failed:\n{res.stderr}\n{res.stdout}")
            env = os.environ.copy()
            if any("-fsanitize=thread" in f for f in extra_flags):
                env["TSAN_OPTIONS"] = "halt_on_error=1:exitcode=66"
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False, timeout=60, env=env)
            if expect_fail:
                self.assertNotEqual(run.returncode, 0, msg=f"expected baseline failure, got 0:\n{run.stdout}")
                return run
            self.assertEqual(run.returncode, 0, msg=f"stderr:\n{run.stderr}\nstdout:\n{run.stdout}")
            return run

    def test_by_tail_config_init_native(self):
        run = self._build_and_run(KEXT / "nvme_bcm2712.cpp")
        self.assertIn("nvme_by_tail_config_init: OK", run.stdout)
        print(run.stdout.strip())

    def test_by_tail_config_init_tsan(self):
        if not shutil.which("clang++"):
            raise unittest.SkipTest("clang++ required for TSAN")
        run = self._build_and_run(KEXT / "nvme_bcm2712.cpp", extra_flags=("-fsanitize=thread", "-g"))
        self.assertIn("nvme_by_tail_config_init: OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
