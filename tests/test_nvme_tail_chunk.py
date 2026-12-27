"""Host unit & adversarial concurrency test for adaptive 256 KiB write chunking
(malum-kext/nvme_tail_chunk.hpp + real cut functions from malum-kext/nvme_bcm2712.cpp)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


def cut(source, start, end="\n}\n"):
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestNvmeTailChunk(unittest.TestCase):
    def test_opt_in_default_off_in_source(self):
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        self.assertIn("uint32_t bg_chunk_kb = 0u;", nvme)
        self.assertIn('kpi_PE_parse_boot_argn("malum_nvme_bg_chunk_kb"', nvme)
        self.assertIn('"TailChunkBytes"', nvme)
        self.assertIn('"TailFgGraceUs"', nvme)
        self.assertIn('"TailBgFgWindow"', nvme)
        status = (KEXT / "status_bcm2712.cpp").read_text()
        for prop in (
            "NvmeTailSplitReqs",
            "NvmeTailSplitChunks",
            "NvmeTailFgSignals",
            "NvmeTailBgThrottled",
            "NvmeTailBgPromoted",
        ):
            self.assertIn(prop, status)

    def test_driver_and_policy(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        parts = [
            "inline bool driver_online(",
            "void wake_offline_waiters_locked(",
            "tail::State tail_state_locked(",
            "void tail_limits(",
            "int try_acquire_slot_locked(",
            "int try_acquire_slot(",
            "int acquire_slot(",
            "void release_slot(",
            "template <typename Fill>\nbool run_io(",
            "IOReturn start_rw(",
            "IOReturn blk_doSynchronizeCache(",
            "IOReturn direct_rw(",
            "IOReturn bounced_rw(",
            "IOReturn blk_doAsyncReadWrite(",
            "TailStats tail_stats(",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_tail_driver.inc").write_text("".join(cut(nvme, p) for p in parts))
            exe = Path(tmp) / "nvme_tail_chunk_driver"
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Wno-missing-field-initializers",
                    "-pthread",
                    "-I",
                    KEXT,
                    "-I",
                    tmp,
                    TESTS / "nvme_tail_chunk_driver.cpp",
                    "-o",
                    exe,
                ],
                check=True,
            )
            res = subprocess.run([exe], capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
            self.assertIn("nvme_tail_chunk: OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
