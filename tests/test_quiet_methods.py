"""Check the quiet request numbers of the V3D user client (drivers/v3d71/v3d_jobs.h) on the host."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = Path(__file__).resolve().parents[1]


class TestQuietMethods(unittest.TestCase):
    def test_numbers_and_fallback(self):
        cc = shutil.which("clang") or shutil.which("clang++")
        if not cc:
            self.skipTest("no clang")
        with tempfile.TemporaryDirectory() as work:
            # the header has "#pragma once" and keeps its answer for the process: a second copy is a second process
            again = (ROOT / "drivers/v3d71/metal/v3d/iokit_probe.h").read_text().replace("../../v3d_jobs.h", "v3d_jobs.h")
            (Path(work) / "iokit_probe_again.h").write_text(again)
            exe = Path(work) / "quiet_methods"
            subprocess.run(
                [cc, "-x", "c", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-I", work,
                 "-I", ROOT / "drivers/v3d71/metal", *source_tree.KEXT.includes,
                 ROOT / "tests/graphics/test_quiet_methods.c", "-o", exe],
                check=True,
            )
            out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
            self.assertIn("PASS", out)

    def test_every_frequent_request_asks_first(self):
        """A call with a plain number would be reported again."""
        plugin = sorted((ROOT / "drivers/v3d71/metal/plugin").glob("*.inc"))
        self.assertTrue(plugin)
        for name in (*plugin, ROOT / "drivers/v3d71/metal/v3d/mfv3d_iokit.c"):
            text = name.read_text()
            for method in ("RELEASE_BUFFER", "SUBMIT_CL2", "SUBMIT_TFU2", "SUBMIT_CSD2"):
                self.assertNotRegex(text, rf"Method\([\w>.-]+,\s*MALUM_{method}\b", f"{method} in {name}")


if __name__ == "__main__":
    unittest.main()
