"""Deterministic + zero-suppression TSAN test suite for Task BB time-aware dispatch pacing
(malum-kext/nvme_tail_chunk.hpp + real cut functions from malum-kext/nvme_bcm2712.cpp)."""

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
    return source[at:source.index(end, at) + len(end)]


class TestNvmeBbPacing(unittest.TestCase):
    def test_opt_in_default_off_in_source(self):
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        self.assertIn("uint32_t pace_us = 0u;", nvme)
        self.assertIn('kpi_PE_parse_boot_argn("malum_nvme_bg_pace_us"', nvme)
        self.assertIn("reset_tail_pace_locked(d);", nvme)
        hdr = (KEXT / "nvme_tail_chunk.hpp").read_text()
        self.assertIn("kDefaultBgPaceUs = 0u;", hdr)

    def _run_driver(self, tsan: bool):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        parts = [
            "void reset_tail_pace_locked(",
            "void wake_offline_waiters_locked(",
            "tail::State tail_state_locked(",
            "void tail_limits(",
            "int try_acquire_slot_locked(",
            "int try_acquire_slot(",
            "int acquire_slot(",
            "void release_slot(",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_bb_driver.inc").write_text("".join(cut(nvme, p) for p in parts))
            exe = Path(tmp) / ("nvme_bb_pacing_tsan" if tsan else "nvme_bb_pacing")
            cmd = [
                cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pthread",
                "-I",
                str(KEXT),
                "-I",
                tmp,
                str(TESTS / "nvme_bb_pacing_driver.cpp"),
                "-o",
                str(exe),
            ]
            if tsan:
                cmd.extend(["-fsanitize=thread", "-g"])
            subprocess.run(cmd, check=True)
            env = os.environ.copy()
            if tsan:
                env["TSAN_OPTIONS"] = "halt_on_error=1:exitcode=66"
            res = subprocess.run([exe], capture_output=True, text=True, timeout=60, env=env)
            self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
            self.assertIn("nvme_bb_pacing: OK", res.stdout)
            if not tsan:
                print(res.stdout.strip())

    def test_bb_pacing_native(self):
        self._run_driver(tsan=False)

    def test_bb_pacing_tsan(self):
        self._run_driver(tsan=True)


if __name__ == "__main__":
    unittest.main()
