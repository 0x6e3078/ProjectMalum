"""Independent adversarial audit suite for Task BK (real unlock_and_sleep, out-of-order oldest FG
present age, UINT64_MAX overflow/wrap, backward clock jump, sustained multi-writer fairness,
and zero-suppression TSAN)."""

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


class TestNvmeBkAudit(unittest.TestCase):
    def test_invariants_in_source(self):
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        self.assertIn("uint32_t pace_us = 0u;", nvme)
        self.assertIn("tail::sat_add_u64(now_abs, delta_abs)", nvme)
        self.assertIn("const uint64_t slot_ts = (now != 0ULL) ? now : 1ULL;", nvme)
        self.assertIn("reset_tail_pace_locked(d);", nvme)
        hdr = (KEXT / "nvme_tail_chunk.hpp").read_text()
        self.assertIn("kDefaultBgPaceUs = 0u;", hdr)
        self.assertIn("constexpr uint64_t sat_add_u64(", hdr)

    def _run_driver(self, tsan: bool):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        parts = [
            "void reset_tail_pace_locked(",
            "void wake_offline_waiters_locked(",
            "tail::State tail_state_locked(",
            "int try_acquire_slot_locked(",
            "int try_acquire_slot(",
            "void unlock_and_sleep(",
            "int acquire_slot(",
            "void release_slot(",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_bk_driver.inc").write_text("".join(cut(nvme, p) for p in parts))
            exe = Path(tmp) / ("nvme_bk_audit_tsan" if tsan else "nvme_bk_audit")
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
                str(TESTS / "nvme_bk_audit_driver.cpp"),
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
            self.assertIn("nvme_bk_audit: OK", res.stdout)
            if not tsan:
                print(res.stdout.strip())

    def test_bk_audit_native(self):
        self._run_driver(tsan=False)

    def test_bk_audit_tsan(self):
        self._run_driver(tsan=True)


if __name__ == "__main__":
    unittest.main()
