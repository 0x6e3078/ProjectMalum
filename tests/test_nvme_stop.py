"""The NVMe driver must stop the controller before it frees memory the controller may still write to."""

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


class TestNvmeStop(unittest.TestCase):
    def test_stopped_before_free(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = source_tree.nvme_driver()
        functions = [
            "void release_queue_pair(",
            "void cleanup_driver(",
            "DeviceDone stop_controller_dma(",
            "bool setup_host_memory(",
            "bool stop_dma_and_end_io_locked(",
            "bool nvme_recover_controller_locked(",
            "void quarantine_exposed_driver(",
            "bool start_controller(",
        ]
        constants = [
            "inline constexpr uint32_t kRegCsts",
            "inline constexpr uint32_t kRegAqa",
            "inline constexpr uint32_t kAdminQDepth",
            "inline constexpr uint32_t kAqaValue",
            "inline constexpr uint32_t kPcieStatusPhylinkup",
            "inline constexpr uint32_t kPcieStatusDlActive",
            "inline constexpr uint32_t kPciBusMaster",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_stop_types.inc").write_text(cut(nvme, "struct HostMemory {", "\n};\n"))
            (Path(tmp) / "nvme_stop.inc").write_text(
                "".join(cut(nvme, c, "\n") for c in constants) + "".join(cut(nvme, f) for f in functions))
            exe = Path(tmp) / "nvme_stop_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-I", tmp, *KEXT.includes, TESTS / "nvme_stop_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
