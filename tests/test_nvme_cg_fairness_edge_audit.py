# SPDX-License-Identifier: MIT
"""Deterministic fake-clock + native/TSAN tests for Task CG fairness edge-case audit."""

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


class TestNvmeCgFairnessEdgeAudit(unittest.TestCase):
    def _build_and_run(self, extra_flags=()):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text(encoding="utf-8")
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
            (Path(tmp) / "nvme_cg_real.inc").write_text(
                "".join(cut(nvme, p) for p in parts),
                encoding="utf-8",
            )
            exe = Path(tmp) / "nvme_cg_fairness_edge_audit_driver"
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
                str(TESTS / "nvme_cg_fairness_edge_audit_driver.cpp"),
                "-o",
                str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            if res.returncode != 0:
                self.fail(f"compile failed:\n{res.stderr}\n{res.stdout}")
            env = os.environ.copy()
            if any("-fsanitize=thread" in f for f in extra_flags):
                env["TSAN_OPTIONS"] = "halt_on_error=1:exitcode=66"
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False, timeout=60, env=env)
            self.assertEqual(run.returncode, 0, msg=f"stderr:\n{run.stderr}\nstdout:\n{run.stdout}")
            return run

    def test_cg_fairness_edge_audit_native(self):
        run = self._build_and_run()
        self.assertIn("nvme_cg_fairness_edge_audit: OK", run.stdout)
        print(run.stdout.strip())

    def test_cg_fairness_edge_audit_tsan(self):
        if not shutil.which("clang++"):
            raise unittest.SkipTest("clang++ required for TSAN")
        run = self._build_and_run(extra_flags=("-fsanitize=thread", "-g"))
        self.assertIn("nvme_cg_fairness_edge_audit: OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
