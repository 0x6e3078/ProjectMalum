"""Host test for Task O bounded adaptive low-QD spin (`core/kext/nvme_lowqd_spin.hpp` and `nvme_bcm2712.cpp`)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


def cut(source, start, end="\n}\n"):
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestNvmeLowQdSpin(unittest.TestCase):
    def test_lowqd_spin_driver(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        types = nvme[nvme.index("/* NVMe Controller Registers (BAR0) */"):
                     nvme.index("/* Host memory buffer chunks stay allocated")]
        parts = [
            "inline bool driver_online(",
            "inline void ring_sq_doorbell(",
            "inline void ring_cq_doorbell(",
            "void reset_queue_indices(",
            "bool submit_sync_cmd(",
            "bool wait_csts_ready(",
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
            "void unlock_and_sleep(",
            "tail::State tail_state_locked(",
            "int try_acquire_slot_locked(",
            "int acquire_slot(",
            "void release_slot(",
            "bool issue_io(",
            ("inline constexpr uint64_t kIoMaxWaitUs", "\n"),
            "bool stalled(",
            ("inline constexpr DeviceInterrupt::Limits kPollerWait", "\n"),
            "void await_cqe(",
            "bool await_io(",
            "bool submit_admin_cmd_locked(",
            "void nvme_interrupt(",
            "bool start_msix_locked(",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_irq_types.inc").write_text(types)
            (Path(tmp) / "nvme_irq.inc").write_text(
                "".join(cut(nvme, p) if isinstance(p, str) else cut(nvme, *p) for p in parts))
            exe = Path(tmp) / "nvme_lowqd_spin_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-pthread", *KEXT.includes, "-I", tmp, TESTS / "nvme_lowqd_spin_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True, timeout=90)

    def test_opt_in_default_off_in_source(self):
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        self.assertIn('uint32_t lowqd_spin_us = 1u;\n    (void)kpi_PE_parse_boot_argn("malum_nvme_lowqd_spin_us"', nvme)


if __name__ == "__main__":
    unittest.main()
