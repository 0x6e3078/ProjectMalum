"""Stage-1 mixing the RNG200's numbers into /chosen/random-seed (boards/raspberry-pi-5/boot/stage1_random.c).

A strict model of the generator stands for the hardware (tests/stage1_random_host.c): it
gives nothing before the two resets and the enable, notes a read of an empty FIFO, and
fails the status on demand. The packer's wiring of the call into Stage-1 is checked
against malum_pack.py's source.
"""

from __future__ import annotations

import importlib.util
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
SOURCE = REPO_ROOT / "boards/raspberry-pi-5/boot/stage1_random.c"
DRIVER = REPO_ROOT / "tests" / "stage1_random_host.c"
PACK_PATH = REPO_ROOT / "boards/raspberry-pi-5/boot/malum_pack.py"
sys.path.insert(0, str(PACK_PATH.parent))

MASK = (1 << 64) - 1
RATE = 1_000_000  # the model's counter ticks in one second
UNTOUCHED = "5a" * 272


def model_words(count: int, mode: str = "good") -> list[int]:
    """The driver model's generator: an LCG, word = state >> 32, with the scenario's overrides."""
    state = 42
    out = []
    for given in range(count):
        state = (state * 6364136223846793005 + 1442695040888963407) & MASK
        word = state >> 32
        if mode == "zero" and 8 <= given < 12:
            word = 0
        elif mode == "ones" and 8 <= given < 12:
            word = 0xFFFFFFFF
        elif mode == "repeats" and given >= 8:
            word = 0x1000 + given % 4
        out.append(word)
    return out


def expected_seed(mixed: int, mode: str = "good") -> str:
    """The seed after `mixed` bytes were XORed with the model's words, the first block discarded."""
    stream = b"".join(w.to_bytes(4, "little") for w in model_words(68, mode)[4:])
    head = bytes(b ^ 0x5A for b in stream[:mixed]).hex()
    return head + "5a" * (272 - mixed)


def _load_pack():
    spec = importlib.util.spec_from_file_location("malum_pack_stage1_random", PACK_PATH)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


class HostModel(unittest.TestCase):
    """Host build under ASan/UBSan against the strict RNG200 model in the driver."""

    exe: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
        if cc is None:
            raise unittest.SkipTest("no host C compiler")
        cls._tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls._tmp.name) / "stage1_random"
        base = [cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-DMALUM_STAGE1_RANDOM_HOST",
                str(SOURCE), str(DRIVER), "-o", str(cls.exe)]
        sanitized = subprocess.run(base + ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
                                   capture_output=True)
        if sanitized.returncode != 0:
            subprocess.run(base, check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def run_scenario(self, name: str, size: str | None = None) -> tuple[int, int, int, int, str]:
        args = [str(self.exe), name] + ([size] if size is not None else [])
        res = subprocess.run(args, capture_output=True, text=True, check=True)
        mixed, given, misuse, ctrl, now, seed = res.stdout.split()
        self.assertEqual(misuse, "0", f"{name}: the model noted a misuse")
        return int(mixed), int(given), int(ctrl, 16), int(now), seed

    def test_good(self) -> None:
        mixed, given, ctrl, now, seed = self.run_scenario("good")
        self.assertEqual((mixed, given), (256, 68))  # 64 words mixed, the first block thrown away
        self.assertEqual(seed, expected_seed(256))
        self.assertEqual(ctrl & ~0x1FFF, 0xA000)  # the control register's other bits stay
        self.assertEqual(ctrl & 0x1FFF, 1)
        self.assertLess(now, RATE)

    def test_never_ready(self) -> None:
        mixed, given, _, now, seed = self.run_scenario("never")
        self.assertEqual((mixed, given), (0, 0))
        self.assertEqual(seed, UNTOUCHED)
        self.assertGreaterEqual(now, RATE)  # it waited out the one second

    def test_stops_half_way(self) -> None:
        mixed, given, _, now, seed = self.run_scenario("stops")
        self.assertEqual((mixed, given), (144, 40))
        self.assertEqual(seed, expected_seed(144))  # the mixed bytes stay, the rest untouched
        self.assertGreaterEqual(now, RATE)

    def test_fails_at_the_start(self) -> None:
        mixed, given, _, now, seed = self.run_scenario("fails-first")
        self.assertEqual((mixed, given), (0, 0))
        self.assertEqual(seed, UNTOUCHED)
        self.assertLess(now, RATE)  # it stopped at the failure, not at the second

    def test_fails_at_the_end(self) -> None:
        mixed, given, _, now, seed = self.run_scenario("fails-last")
        self.assertEqual((mixed, given), (240, 64))
        self.assertEqual(seed, expected_seed(240))
        self.assertLess(now, RATE)

    def test_zero_block(self) -> None:
        mixed, given, _, _, seed = self.run_scenario("zero")
        self.assertEqual((mixed, given), (16, 12))
        self.assertEqual(seed, expected_seed(16, "zero"))

    def test_ones_block(self) -> None:
        mixed, given, _, _, seed = self.run_scenario("ones")
        self.assertEqual((mixed, given), (16, 12))
        self.assertEqual(seed, expected_seed(16, "ones"))

    def test_repeated_block(self) -> None:
        mixed, given, _, _, seed = self.run_scenario("repeats")
        self.assertEqual((mixed, given), (32, 16))
        self.assertEqual(seed, expected_seed(32, "repeats"))

    def test_clock_wraps(self) -> None:
        mixed, given, _, now, seed = self.run_scenario("wraps")
        self.assertEqual((mixed, given), (256, 68))
        self.assertEqual(seed, expected_seed(256))
        self.assertLess(now, RATE)  # the wrap did not look like a second gone by

    def test_sizes(self) -> None:
        mixed, given, _, _, seed = self.run_scenario("good", "250")  # a partial last block
        self.assertEqual((mixed, given), (250, 68))
        self.assertEqual(seed, expected_seed(250))
        mixed, given, _, _, seed = self.run_scenario("good", "4")
        self.assertEqual((mixed, given), (4, 8))
        self.assertEqual(seed, expected_seed(4))
        for size in ("0", "null"):
            with self.subTest(size=size):
                mixed, given, ctrl, now, seed = self.run_scenario("good", size)
                self.assertEqual((mixed, given, now), (0, 0, 0))
                self.assertEqual(seed, UNTOUCHED)
                self.assertEqual(ctrl, 0xA007)  # the generator was never touched


class Aarch64Build(unittest.TestCase):
    """The mixer as Stage-1 builds it: -mstrict-align, -mgeneral-regs-only, no globals."""

    def setUp(self) -> None:
        if not shutil.which("aarch64-linux-gnu-gcc"):
            self.skipTest("no aarch64-linux-gnu-gcc")

    def test_no_unaligned_or_wide_loads(self) -> None:
        pack = _load_pack()
        with tempfile.TemporaryDirectory() as td:
            obj = Path(td) / "r.o"
            subprocess.run(["aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", *pack.STAGE1_CFLAGS, "-c",
                            str(SOURCE), "-o", str(obj)], check=True)
            dis = subprocess.run(["aarch64-linux-gnu-objdump", "-d", str(obj)], check=True, capture_output=True,
                                 text=True).stdout
            sections = subprocess.run(["aarch64-linux-gnu-objdump", "-h", str(obj)], check=True,
                                      capture_output=True, text=True).stdout
        # The seed is touched one byte at a time and the RNG200 registers are aligned
        # 32-bit accesses; only the stack frame may use 64-bit or pair accesses.
        wide = re.compile(r"\t(ldp|stp|ldnp|stnp|ldxr|stxr|ldar|stlr|ldapr)\t|"
                          r"\t(ldr|ldur|ldrsw|ldursw|str|stur)\tx")
        for line in dis.splitlines():
            if wide.search(line):
                self.assertIn("[sp", line, line)
        for line in sections.splitlines():
            parts = line.split()
            if len(parts) > 2 and parts[1] in (".data", ".bss"):
                self.assertEqual(int(parts[2], 16), 0, line)

    def test_stage1_link_keeps_entry_first(self) -> None:
        pack = _load_pack()
        asm = ('.section .text.boot, "ax"\n.global _start\n_start:\n'
               '    bl malum_stage1_words\n    bl malum_stage1_random\n    b .\n')
        blob = pack.build_stage1(asm, 0x2000)
        self.assertEqual(blob[3] & 0xFC, 0x94, "Stage-1 must start with its own code, then the C helpers")
        self.assertLess(len(blob) + pack.STAGE1_STACK, 0x2000)
        with self.assertRaises(SystemExit):
            pack.build_stage1(asm, len(blob) + pack.STAGE1_STACK - 1)


class PackerWiring(unittest.TestCase):
    def test_stage1_calls_the_mixer_after_the_tree_copy_on_every_path(self) -> None:
        text = PACK_PATH.read_text()
        copy_dt = text.index("/* Copy DeviceTree -> ")
        done = text.index("fdt_done:")
        call = text.index("bl      malum_stage1_random")
        copy_ba = text.index("/* Copy boot_args -> ")
        self.assertLess(copy_dt, done)
        self.assertLess(done, call)  # after the tree copy, where both FDT paths meet
        self.assertLess(call, copy_ba)
        # the stack is set as the reader's call sets it, and x15, x17, x20 are saved across it
        self.assertIn("mov     sp, x0", text)
        self.assertIn("stp     x15, x17, [sp]", text)
        self.assertIn("str     x20, [sp, #16]", text)
        self.assertIn("ldp     x15, x17, [sp]", text)
        self.assertIn("ldr     x20, [sp, #16]", text)
        # the property's bytes come from the serialized tree, and one line is printed either way
        self.assertIn('dt_offs["/device-tree/chosen/random-seed"]', text)
        self.assertIn("msg_seed_hw", text)
        self.assertIn("msg_seed_packed", text)


if __name__ == "__main__":
    unittest.main()
