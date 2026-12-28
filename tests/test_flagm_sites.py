"""FEAT_FlagM dead-flag analysis (core/kernel/flagm_sites.h): host unit tests and a differential test.

The differential test (tests/flagm_sites_diff.c) runs random code with and without the NOPs the analysis
allows and compares the results, so it needs an AArch64 CPU with FEAT_FlagM2: qemu-aarch64 -cpu max here,
or an Apple M1 (tests/flagm_sites_diff.c builds there with plain cc)."""
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest

import source_tree

TESTS = Path(__file__).resolve().parent
XLATE = source_tree.XLATE


class TestFlagmSites(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "no host C compiler")
    def test_unit(self):
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "test_flagm_sites"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *XLATE.includes,
                 str(TESTS / "test_flagm_sites.c"), "-o", str(exe)],
                check=True,
            )
            out = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        lines = out.stdout.splitlines()
        self.assertEqual(lines[-1], "PASS")
        for name in ("classify", "sites", "page"):
            self.assertIn(f"{name}: ok", lines)

    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc") and shutil.which("qemu-aarch64"),
                         "needs aarch64-linux-gnu-gcc and qemu-aarch64")
    def test_differential(self):
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "flagm_sites_diff"
            subprocess.run(
                ["aarch64-linux-gnu-gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-static",
                 *XLATE.includes, str(TESTS / "flagm_sites_diff.c"), "-o", str(exe)],
                check=True,
            )
            outs = [
                subprocess.run(["qemu-aarch64", "-cpu", "max", str(exe), "2000", seed],
                               capture_output=True, text=True, timeout=300)
                for seed in ("1", "0x5eed")
            ]
        for out in outs:
            self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
            self.assertEqual(out.stdout.splitlines()[-1], "PASS")
            stats = dict(re.findall(r"(\w+)=(\d+)", out.stdout))
            self.assertGreater(int(stats["nop_calls"]), int(stats["nop_strict"]))

    @unittest.skipUnless(shutil.which("cc"), "no host C compiler")
    def test_scanner(self):
        """insncheck/flagmscan.c, the tool behind the static numbers in the FlagM findings, on a small page."""
        with tempfile.TemporaryDirectory() as td:
            exe, dump = Path(td) / "flagmscan", Path(td) / "page.bin"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *XLATE.includes,
                 str(XLATE / "insncheck" / "flagmscan.c"), "-o", str(exe)],
                check=True,
            )
            # adds; cfinv; b.eq .+8; nop; subs | adds; cfinv; ret | nops
            words = [0xB1000400, 0xD500401F, 0x54000040, 0xD503201F, 0xEB020020,
                     0xB1000400, 0xD500401F, 0xD65F03C0]
            dump.write_bytes(struct.pack(f"<{len(words)}I", *words) + b"\x1f\x20\x03\xd5" * (4096 - len(words)))
            out = subprocess.run([str(exe), str(dump)], capture_output=True, text=True, check=True).stdout
        strict, calls = out.split("-- calls")
        self.assertRegex(strict, r"cfinv\s+sites=2\s+nop=1\b")
        self.assertRegex(calls, r"cfinv\s+sites=2\s+nop=2\b")

    def test_shim_uses_the_analysis(self):
        shim = (XLATE / "malum_el1_shim.c").read_text()
        self.assertIn('#include "flagm_sites.h"', shim)
        self.assertRegex(shim, r"flagm_site_nop\([^;]*FS_OPT_CALLS")
        # Rewrites are gated on the kext flag and happen after the emulation, never instead of it.
        self.assertRegex(shim, r"if \(flagm_emulate\(ss, w\)\) \{[^}]*TRAP_ABI_FLAG_FLAGM_NOP[^}]*flagm_site_rewrite")


if __name__ == "__main__":
    unittest.main()
