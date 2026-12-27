"""Independent AU AN+AE combined adversarial integration tests (native + zero-suppression TSAN)."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


def cut(source, start, end="\n}\n"):
    at = source.index(start)
    return source[at : source.index(end, at) + len(end)]


class TestNvmeAuIntegration(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cxx = shutil.which("clang++") or shutil.which("g++")
        if not cls.cxx:
            raise unittest.SkipTest("no host C++ compiler")

    def _build_and_run(self, extra_flags=()):
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        types = nvme[
            nvme.index("/* NVMe Controller Registers (BAR0) */") : nvme.index(
                "/* Host memory buffer chunks stay allocated"
            )
        ]
        parts = [
            "inline bool driver_online(",
            "inline uint32_t read_le32(",
            "inline void ring_sq_doorbell(",
            "inline void ring_cq_doorbell(",
            "void reset_queue_indices(",
            "bool submit_sync_cmd(",
            "bool wait_csts_ready(",
            "DeviceDone stop_controller_dma(",
            ("struct DriveConfig {", "\n};\n"),
            "bool check_interrupt(",
            "bool enable_controller_and_create_ioq(",
            "void wake_done_locked(",
            "void reset_tail_pace_locked(",
            "void wake_offline_waiters_locked(",
            "bool stop_dma_and_end_io_locked(",
            "bool nvme_recover_controller_locked(",
            "void reap_io_locked(",
            "bool cqe_posted(",
            "void poll_io(",
            "tail::State tail_state_locked(",
            "int try_acquire_slot_locked(",
            "int try_acquire_slot(",
            "void unlock_and_sleep(",
            "int acquire_slot(",
            "void release_slot(",
            "bool issue_io(",
            ("inline constexpr uint64_t kIoMaxWaitUs", "\n"),
            "bool stalled(",
            ("inline constexpr DeviceInterrupt::Limits kPollerWait", "\n"),
            "void await_cqe(",
            "bool await_io(",
            "void drain_io(",
            "bool submit_admin_cmd_locked(",
            "bool sample_health_locked(",
            "void nvme_interrupt(",
            "bool start_msix_locked(",
            "bool is_online(",
            "void query_info(",
            "bool read_temperature_millic(",
            "bool shutdown_notify(",
            "void poll_smart(",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "nvme_dma_types.inc").write_text(types)
            (t / "nvme_dma.inc").write_text(
                "".join(cut(nvme, p) if isinstance(p, str) else cut(nvme, *p) for p in parts)
            )
            exe = t / "nvme_au_integration_driver"
            cmd = [
                self.cxx,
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
                str(t),
                str(TESTS / "nvme_au_integration_driver.cpp"),
                "-o",
                str(exe),
            ]
            subprocess.run(cmd, check=True)
            env = dict(os.environ)
            if "-fsanitize=thread" in extra_flags:
                env["TSAN_OPTIONS"] = "halt_on_error=1:exitcode=66"
            res = subprocess.run([str(exe)], env=env, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, msg=f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
            self.assertIn("nvme_au_integration: OK", res.stdout)

    def test_au_combined_native(self):
        self._build_and_run()

    def test_au_combined_tsan(self):
        if "clang++" not in str(self.cxx):
            self.skipTest("clang++ required for TSAN")
        self._build_and_run(extra_flags=("-fsanitize=thread", "-g"))

    def test_boot_args_default_off_and_kill_switches(self):
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        self.assertIn("uint32_t bg_chunk_kb = 256u;", nvme)
        self.assertIn("uint32_t lowqd_spin_us = 1u;", nvme)
        self.assertIn("uint32_t zeromap = 1u;", nvme)
        self.assertIn('kpi_IORegistryEntry_setPropU64(prov, "LowQdSpinUs"', nvme)
        self.assertIn('kpi_IORegistryEntry_setPropU64(prov, "TailChunkBytes"', nvme)


if __name__ == "__main__":
    unittest.main()
