"""Host test for the halt/restart quiesce policy (malum-kext/quiesce_policy.hpp)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent


class TestQuiescePolicy(unittest.TestCase):
    def test_policy(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "quiesce_policy_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-I", TESTS.parent / "malum-kext", TESTS / "quiesce_policy_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_generator_resolves_call_platform_function_slot(self):
        gen = (TESTS.parent / "malum-kext" / "gen_vma2_kpi.py").read_text()
        # Both the synthetic table and the kernelcache resolution must define the slot.
        self.assertEqual(gen.count('"kSlotCallPlatformFunction"'), 2)
        self.assertIn("__ZN9IOService20callPlatformFunctionEPK8OSSymbolbPvS3_S3_S3_", gen)


if __name__ == "__main__":
    unittest.main()
