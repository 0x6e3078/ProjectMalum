"""FEAT_FRINTTS / FEAT_JSCVT emulation in el0_translate.h against a libm/fenv reference (test_fp_emulate.c)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

import source_tree

XLATE = source_tree.XLATE
SOURCE = Path(__file__).with_suffix(".c")


@unittest.skipUnless(shutil.which("cc"), "no host C compiler")
class TestFpEmulate(unittest.TestCase):
    def test_against_reference(self):
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "test_fp_emulate"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-frounding-math", *XLATE.includes,
                 str(SOURCE), "-o", str(exe), "-lm"],
                check=True,
            )
            out = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stderr + out.stdout)
        lines = out.stdout.splitlines()
        self.assertEqual(lines[-1], "PASS")
        self.assertIn("decode: ok", lines)
        self.assertEqual(sum(line.startswith("fpcr ") and line.endswith(": ok") for line in lines), 8)


if __name__ == "__main__":
    unittest.main()
