"""The hook of rosetta_nep_patch.py on a Cortex-A76: what the patched emitter appends must compute x86's results."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

TESTS = Path(__file__).resolve().parent
XLATE = source_tree.XLATE
sys.path[:0] = [str(TESTS)]
import build_rosetta_hook  # noqa: E402
import rosetta_nep_patch as rp  # noqa: E402
from test_rosetta_nep_patch import build_macho  # noqa: E402


@unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc") and shutil.which("qemu-aarch64"),
                     "needs aarch64-linux-gnu-gcc and qemu-aarch64")
class TestHook(unittest.TestCase):
    def run_hook(self, words: list[int | None]) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe, patched = Path(td) / "test_rosetta_hook", Path(td) / "patched"
            subprocess.run(["aarch64-linux-gnu-gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-static",
                            *XLATE.includes, "-o", str(exe), str(TESTS / "test_rosetta_hook.c")], check=True)
            data, _, emitter, cave = rp.patch_bytes(build_macho())
            hook = rp.cave_bytes(cave, emitter, words)
            patched.write_bytes(data[:cave] + hook + data[cave + len(hook) :])
            out = subprocess.run(["qemu-aarch64", "-cpu", "cortex-a76", str(exe), str(patched), str(emitter)],
                                 capture_output=True, text=True, timeout=300)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(out.stdout.splitlines()[-1], "PASS")

    def test_words(self) -> None:
        self.run_hook(rp.HOOK_WORDS)

    def test_source(self) -> None:
        words = build_rosetta_hook.compile_hook()
        if words != rp.HOOK_WORDS:  # another compiler, or HOOK_WORDS is out of date
            self.run_hook(words)


if __name__ == "__main__":
    unittest.main()
