# SPDX-License-Identifier: MIT
"""Clean-room adversarial reset/recovery matrix host tests for Task DC (native + ASAN/UBSAN + TSAN)."""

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


class TestNvmeDcResetRecoveryMatrix(unittest.TestCase):
    def _build_and_run(self, extra_flags=(), env_extra=None, label="native"):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text(encoding="utf-8")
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
            "void wake_done_locked(",
            "void reset_tail_pace_locked(",
            "void wake_offline_waiters_locked(",
            "bool stop_dma_and_end_io_locked(",
            "bool nvme_recover_controller_locked(",
            "void reap_io_locked(",
            "bool cqe_posted(",
            "void poll_io(",
            "tail::State tail_state_locked(",
            "void tail_limits(",
            "int try_acquire_slot_locked(",
            "int try_acquire_slot(",
            "void unlock_and_sleep(",
            "int acquire_slot(",
            "void release_slot(",
            "inline volatile uint64_t *slot_page(",
            "inline uint64_t slot_page_dma(",
            "bool issue_io(",
            ("inline constexpr uint64_t kIoMaxWaitUs =", "\n"),
            "bool stalled(",
            ("inline constexpr DeviceInterrupt::Limits kPollerWait =", "\n"),
            "void await_cqe(",
            "bool await_io(",
            "inline bool aborted(",
            "template <typename Fill>\nbool run_io(",
            "void drain_io(",
            "bool submit_admin_cmd_locked(",
            "bool nvme_identify_and_smart(",
            "bool sample_health_locked(",
            ("inline constexpr uint64_t kMaxDramPhys =", "\n"),
            ("enum class CacheOp : uint8_t", "\n"),
            "inline void dcache_range_no_barrier(",
            "inline void dsb_ishst(",
            "bool sync_phys_range_no_barrier(",
            "[[maybe_unused]] bool sync_md_phys(",
            "bool sync_md_phys_read(",
            ("struct BufferMapping {", "\n};\n"),
            "IOReturn start_rw(",
            "IOReturn blk_doSynchronizeCache(",
            "IOReturn blk_getWriteCache(",
            "IOReturn blk_setWriteCache(",
            ("struct IOBlockStorageDeviceExtent {", "\n};\n"),
            ("inline constexpr uint64_t kDsmTimeoutUs =", "\n"),
            ("inline constexpr uint64_t kDsmMaxRangeBlocks =", "\n"),
            "IOReturn blk_doUnmap(",
            "IOReturn direct_rw(",
            "bool issue_io_rw_fast(",
            "IOReturn direct_rw_fast_4k(",
            "void quarantine_exposed_driver(",
            "bool start_controller(",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_dc_types.inc").write_text(types, encoding="utf-8")
            (Path(tmp) / "nvme_dc_funcs.inc").write_text(
                "".join(cut(nvme, p) if isinstance(p, str) else cut(nvme, *p) for p in parts),
                encoding="utf-8",
            )
            exe = Path(tmp) / f"nvme_dc_matrix_{label}"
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
                str(TESTS / "nvme_dc_reset_recovery_matrix_driver.cpp"),
                "-o",
                str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            if res.returncode != 0:
                self.fail(f"[{label}] compile failed:\n{res.stderr}\n{res.stdout}")
            env = os.environ.copy()
            if env_extra:
                env.update(env_extra)
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False, timeout=60, env=env)
            if run.stdout:
                print(run.stdout.strip())
            self.assertEqual(run.returncode, 0, msg=f"[{label}] stderr:\n{run.stderr}\nstdout:\n{run.stdout}")
            self.assertIn("nvme_dc_reset_recovery_matrix: OK", run.stdout)

    def test_matrix_native(self):
        self._build_and_run(label="native")

    def test_matrix_asan_ubsan(self):
        if not shutil.which("clang++"):
            raise unittest.SkipTest("clang++ required for ASAN/UBSAN")
        self._build_and_run(
            extra_flags=("-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g"),
            env_extra={
                "ASAN_OPTIONS": "detect_stack_use_after_return=1:halt_on_error=1",
                "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1",
            },
            label="asan_ubsan",
        )

    def test_matrix_tsan(self):
        if not shutil.which("clang++"):
            raise unittest.SkipTest("clang++ required for TSAN")
        self._build_and_run(extra_flags=("-fsanitize=thread", "-g"), label="tsan")


if __name__ == "__main__":
    unittest.main()
