"""Task AL independent adversarial test runner."""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


def cut(source, start, end="\n}\n"):
    at = source.index(start)
    return source[at : source.index(end, at) + len(end)]


def run_mode(mode, tsan=False):
    cxx = shutil.which("clang++") or shutil.which("g++")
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
        (Path(tmp) / "nvme_dma_types.inc").write_text(types)
        (Path(tmp) / "nvme_dma.inc").write_text(
            "".join(cut(nvme, p) if isinstance(p, str) else cut(nvme, *p) for p in parts)
        )
        exe = Path(tmp) / "al_adversarial_driver"
        extra = ("-fsanitize=thread", "-g") if tsan else ()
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
            *extra,
            "-I",
            str(KEXT),
            "-I",
            tmp,
            str(TESTS / "al_adversarial_driver.cpp"),
            "-o",
            str(exe),
        ]
        subprocess.run(cmd, check=True)
        res = subprocess.run([str(exe), mode], timeout=30, capture_output=True, text=True)
        print(f"=== mode={mode} tsan={tsan} rc={res.returncode} ===")
        if res.stdout:
            print(res.stdout.strip())
        if res.stderr:
            print(res.stderr.strip()[:3000])
        return res.returncode


if __name__ == "__main__":
    mode = sys.argv[1] if len(sys.argv) > 1 else "all"
    tsan = "--tsan" in sys.argv
    sys.exit(run_mode(mode, tsan))
