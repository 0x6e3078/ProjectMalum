"""EL0 translation tests, with optional verification against a local 26B131 subcache."""
import hmac
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

XLATE = Path(__file__).resolve().parents[1] / "malum-xlate"
sys.path.insert(0, str(XLATE))
import corecrypto_pages as pages  # noqa: E402
import inject_el1_shim  # noqa: E402


class TestTranslation(unittest.TestCase):
    def exercise(self, data: bytes, synthetic: bool) -> bytes:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            include = XLATE
            if synthetic:
                include = work
                shutil.copy(XLATE / "el0_translate.h", work)
                (work / "corecrypto_pages.h").write_text(pages.render_header(data))
            exe = work / "el0_translate"
            subprocess.run([
                "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-DNDEBUG",
                "-I", str(include), str(Path(__file__).with_suffix(".c")), "-o", str(exe),
            ], check=True)
            out = subprocess.run([exe], input=data, stdout=subprocess.PIPE, check=True).stdout
        size = pages.PAGE_SIZE
        self.assertEqual(len(out), 2 * len(data))
        result = bytearray()
        for start in range(0, len(data), size):
            pos = 2 * start
            if out[pos:pos + size] != data[start:start + size]:
                self.fail(f"protected page {start // size} changed")
            result.extend(out[pos + size:pos + 2 * size])
        return bytes(result)

    def test_synthetic_pages(self):
        data = bytearray(pages.SPAN)
        for start in range(0, len(data), pages.PAGE_SIZE):
            data[start + pages.SAMPLE_OFFSET] = start // pages.PAGE_SIZE
            for offset in (0, 0x3004, pages.PAGE_SIZE - 4):
                data[start + offset:start + offset + 4] = (0xd65f0fff).to_bytes(4, "little")
        old = self.exercise(bytes(data), synthetic=True)
        self.assertEqual(old[:4], (0xd65f03c0).to_bytes(4, "little"))
        self.assertEqual(old[-4:], old[:4])

    def test_reject_wrong_input(self):
        with tempfile.TemporaryDirectory() as td:
            cache = Path(td) / "cache"
            for length in (pages.FIRST_PAGE + pages.SPAN - 1, pages.FIRST_PAGE + pages.SPAN):
                with cache.open("wb") as file:
                    file.truncate(length)
                with self.assertRaises(ValueError):
                    pages.read_pages(cache)
        with self.assertRaises(ValueError):
            pages.render_header(bytes(pages.SPAN))

    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc"), "aarch64 cross gcc not installed")
    def test_shim_leaves_live_simd_alone(self):
        """Issue #36: XNU reloads Q0-Q31 from the saved context on ERET, so the shim must not
        read or write live V registers (or open CPACR_EL1 to do so)."""
        with tempfile.TemporaryDirectory() as td:
            inject_el1_shim.compile_shim(Path(td))
            dis = subprocess.run(
                ["aarch64-linux-gnu-objdump", "-d", str(Path(td) / "malum_el1_shim.elf")],
                capture_output=True, text=True, check=True,
            ).stdout
        self.assertIn("<ravyn_arm64e_el1_shim>:", dis)
        insns = [line for line in dis.splitlines() if re.match(r"\s*[0-9a-f]+:\t[0-9a-f]{8} \t", line)]
        self.assertGreater(len(insns), 100)
        bad = [line for line in insns if re.search(r"\b[qvd]\d{1,2}\b|cpacr_el1", line)]
        self.assertEqual(bad, [])
        # XNU reserves x18 as the platform register (the kext gets -ffixed-x18 for the same reason).
        self.assertEqual([line for line in insns if re.search(r"\b[xw]18\b", line)], [])

    @unittest.skipUnless(os.getenv("MALUM_DYLD_01"), "set MALUM_DYLD_01 to the 26B131 .01 subcache")
    def test_26b131(self):
        cache = Path(os.environ["MALUM_DYLD_01"])
        data = pages.read_pages(cache)
        self.assertEqual(pages.render_header(data), (XLATE / "corecrypto_pages.h").read_text())
        old = self.exercise(data, synthetic=False)
        text = slice(pages.TEXT_START - pages.FIRST_PAGE, pages.TEXT_END - pages.FIRST_PAGE)
        with cache.open("rb") as file:
            file.seek(0x47BA000 + 0xB35C8)  # libcorecrypto __TEXT,__fips_hmacs
            expected = file.read(32)
        self.assertEqual(hmac.digest(bytes(1), data[text], "sha256"), expected)
        self.assertNotEqual(hmac.digest(bytes(1), old[text], "sha256"), expected)


if __name__ == "__main__":
    unittest.main()
