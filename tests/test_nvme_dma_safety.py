"""Adversarial host tests for single-lock NVMe DMA failure safety against real nvme_bcm2712.cpp functions."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"

# Zero TSAN suppressions: every driver and model access must be race-free.


def cut(source, start, end="\n}\n"):
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestNvmeDmaSafety(unittest.TestCase):
    def test_register_nvme_offline_guard(self):
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        reg = cut(nvme, "bool register_nvme(")
        self.assertIn("if (NvmeDriver *existing = __atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE)) return driver_online(*existing);", reg)
        self.assertNotIn("if (g_nvme && g_nvme->online)", reg)

    def _build_and_run(self, extra_flags=()):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        types = nvme[nvme.index("/* NVMe Controller Registers (BAR0) */"):
                     nvme.index("/* Host memory buffer chunks stay allocated")]
        constants = [
            "inline constexpr uint32_t kPcieStatusPhylinkup",
            "inline constexpr uint32_t kPcieStatusDlActive",
            "inline constexpr uint32_t kPciBusMaster",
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
            "void nvme_interrupt(",
            "bool start_msix_locked(",
            "bool is_online(",
            "void query_info(",
            "bool read_temperature_millic(",
            "bool shutdown_notify(",
            "void poll_smart(",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_dma_types.inc").write_text(types)
            (Path(tmp) / "nvme_dma.inc").write_text(
                "".join(cut(nvme, p) if isinstance(p, str) else cut(nvme, *p) for p in parts)
            )
            exe = Path(tmp) / "nvme_dma_safety_driver"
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
                str(TESTS / "nvme_dma_safety_driver.cpp"),
                "-o",
                str(exe),
            ]
            subprocess.run(cmd, check=True)
            subprocess.run([str(exe)], check=True, timeout=60)

    def test_real_driver_dma_safety(self):
        self._build_and_run()

    def test_real_driver_dma_safety_tsan(self):
        if not shutil.which("clang++"):
            raise unittest.SkipTest("clang++ required for TSAN")
        self._build_and_run(extra_flags=("-fsanitize=thread", "-g"))


if __name__ == "__main__":
    unittest.main()
