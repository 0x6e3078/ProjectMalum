"""x86 scalar FP emulation for Rosetta 2 (nep_emulate.h) against the host's SSE unit."""
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import unittest

import source_tree

XLATE = source_tree.XLATE
SOURCE = Path(__file__).with_suffix(".c")


@unittest.skipUnless(shutil.which("cc"), "no host C compiler")
@unittest.skipUnless(platform.machine().lower() in ("x86_64", "amd64"), "the reference is the host's x86 SSE unit")
class TestNepEmulate(unittest.TestCase):
    def test_against_sse(self):
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "test_nep_emulate"
            subprocess.run(
                ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2", "-msse4.1", *XLATE.includes, str(SOURCE),
                 "-o", str(exe), "-lm"],
                check=True,
            )
            out = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stderr + out.stdout)
        lines = out.stdout.splitlines()
        self.assertEqual(lines[-1], "PASS")
        for name in ("ucomisd PF", "decode", "addsd/addss", "minsd/minss", "cmpltsd/cmpltss", "sqrtsd",
                     "cvtsd2ss", "roundsd 4", "estimates", "afpcr", "random (100000 per operation)"):
            self.assertTrue(any(line.startswith(name + ": ok") for line in lines), name)


if __name__ == "__main__":
    unittest.main()
