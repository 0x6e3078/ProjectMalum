"""Host test for the NVMe driver's MSI-X interrupt (core/kext/nvme_msix.hpp and the waits in nvme_bcm2712.cpp)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


def cut(source, start, end="\n}\n"):
    """The text from start up to and including the next end."""
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestNvmeIrq(unittest.TestCase):
    def test_driver(self):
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
            exe = Path(tmp) / "nvme_irq_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-pthread", *KEXT.includes, "-I", tmp, TESTS / "nvme_irq_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True, timeout=120)

    def test_numbers_match_the_device_tree(self):
        pack = (TESTS.parent / "boards/raspberry-pi-5/boot/malum_pack.py").read_text()
        msi = (KEXT / "rp1_msi.hpp").read_text()
        self.assertIn("nvmeVector = 8, nvmeIntid = 32 + 247 + nvmeVector", msi)
        self.assertIn('struct.pack("<II", 255 + 32, 0)', pack)

    def test_the_interrupt_is_the_default(self):
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        self.assertIn('int irq = 1;\n    (void)kpi_PE_parse_boot_argn("malum_nvme_irq"', nvme)


if __name__ == "__main__":
    unittest.main()
