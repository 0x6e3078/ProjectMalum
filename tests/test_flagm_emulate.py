"""FEAT_FlagM / FEAT_FlagM2 emulation (flagm_emulate.h) against an Arm ARM pseudocode reference."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

import source_tree

XLATE = source_tree.XLATE
SOURCE = Path(__file__).with_suffix(".c")


@unittest.skipUnless(shutil.which("cc"), "no host C compiler")
class TestFlagmEmulate(unittest.TestCase):
    def test_against_reference(self):
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "test_flagm_emulate"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *XLATE.includes, str(SOURCE), "-o", str(exe)],
                check=True,
            )
            out = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stderr + out.stdout)
        lines = out.stdout.splitlines()
        self.assertEqual(lines[-1], "PASS")
        for name in ("decode", "cfinv", "axflag", "xaflag", "setf8", "setf16", "rmif"):
            self.assertTrue(any(line.startswith(name + ": ok") for line in lines), name)


if __name__ == "__main__":
    unittest.main()
