"""Stage-1 reader for "quiet" in the firmware's /chosen/bootargs, and the boot_args patch it drives."""

from __future__ import annotations

import importlib.util
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
SOURCE = REPO_ROOT / "boards/raspberry-pi-5/boot/stage1_console.c"
PACK_PATH = REPO_ROOT / "boards/raspberry-pi-5/boot/malum_pack.py"
sys.path.insert(0, str(PACK_PATH.parent))

FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9


def _pad4(b: bytes) -> bytes:
    return b + bytes(-len(b) % 4)


def build_fdt(nodes, *, nops: bool = False) -> bytes:
    """nodes: list of (name, [(prop, value)], [children]) under the root node."""
    strings = bytearray()
    offsets: dict[bytes, int] = {}

    def name_off(name: bytes) -> int:
        if name not in offsets:
            offsets[name] = len(strings)
            strings.extend(name + b"\0")
        return offsets[name]

    def node(name: bytes, props, children) -> bytes:
        out = struct.pack(">I", FDT_BEGIN_NODE) + _pad4(name + b"\0")
        for prop, value in props:
            if nops:
                out += struct.pack(">I", FDT_NOP)
            out += struct.pack(">III", FDT_PROP, len(value), name_off(prop)) + _pad4(value)
        for child in children:
            out += node(*child)
        return out + struct.pack(">I", FDT_END_NODE)

    body = node(b"", [(b"#address-cells", struct.pack(">I", 2))], nodes) + struct.pack(">I", FDT_END)
    off_rsv = 40
    off_struct = off_rsv + 16
    off_strings = off_struct + len(body)
    total = off_strings + len(strings)
    header = struct.pack(">10I", 0xD00DFEED, total, off_struct, off_strings, off_rsv, 17, 16, 0,
                         len(strings), len(body))
    return header + bytes(16) + body + bytes(strings)


def chosen(bootargs: bytes, *, extra=()):
    return [(b"chosen", [(b"stdout-path", b"serial10:115200n8\0"), (b"bootargs", bootargs)], list(extra))]


def _load_pack():
    spec = importlib.util.spec_from_file_location("malum_pack_stage1", PACK_PATH)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


DRIVER = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
int malum_stage1_words(const uint8_t *fdt, uint64_t size);
/* stdin: records of <u32 blob length, u64 size passed in, blob>; prints one result per record. */
int main(void) {
    uint32_t n;
    uint64_t size;
    while (fread(&n, 4, 1, stdin) == 1 && fread(&size, 8, 1, stdin) == 1) {
        uint8_t *blob = malloc(n ? n : 1);
        if (!blob || fread(blob, 1, n, stdin) != n) return 2;
        printf("%d\n", malum_stage1_words(blob, size));
        free(blob);
    }
    return 0;
}
"""


class HostReader(unittest.TestCase):
    """Host build under ASan/UBSan: every blob sits in its own exact-size heap block."""

    exe: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
        if cc is None:
            raise unittest.SkipTest("no host C compiler")
        cls._tmp = tempfile.TemporaryDirectory()
        driver = Path(cls._tmp.name) / "driver.c"
        driver.write_text(DRIVER)
        cls.exe = Path(cls._tmp.name) / "stage1_console"
        base = [cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", str(SOURCE), str(driver), "-o", str(cls.exe)]
        sanitized = subprocess.run(base + ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
                                   capture_output=True)
        if sanitized.returncode != 0:
            subprocess.run(base, check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def run_many(self, records: list[tuple[bytes, int]]) -> list[int]:
        data = b"".join(struct.pack("<IQ", len(b), size) + b for b, size in records)
        res = subprocess.run([str(self.exe)], input=data, capture_output=True, check=True)
        return [int(x) for x in res.stdout.split()]

    def quiet(self, blob: bytes, size: int | None = None) -> int:
        return self.run_many([(blob, len(blob) if size is None else size)])[0]

    def test_words(self) -> None:
        cases = {
            b"console=serial0,115200 quiet root=PARTUUID=1234\0": 1,
            b"quiet\0": 1,
            b"root=PARTUUID=1234 quiet\0": 1,
            b"root=PARTUUID=1234\tquiet\n\0": 1,
            b"root=PARTUUID=1234\0": 0,
            b"noquiet quieter quiet=1 xquiet\0": 0,
            b"\0": 0,
            b"": 0,
            b"quie\0t\0": 0,
            b"root=x\0quiet\0": 1,  # a NUL ends one word like a space does
            b"console=serial0,115200 malum_native_irq=0\0": 2,
            b"malum_native_irq=0 quiet\0": 3,
            b"malum_native_irq=1 malum_native_irq=00 xmalum_native_irq=0 malum_native_irq=\0": 0,
        }
        for args, want in cases.items():
            with self.subTest(args=args):
                self.assertEqual(self.quiet(build_fdt(chosen(args))), want)

    def test_only_root_chosen_counts(self) -> None:
        self.assertEqual(self.quiet(build_fdt([(b"soc", [(b"bootargs", b"quiet\0")], [])])), 0)
        self.assertEqual(self.quiet(build_fdt([(b"soc", [], [(b"chosen", [(b"bootargs", b"quiet\0")], [])])])), 0)
        nested = chosen(b"root=x\0", extra=[(b"sub", [(b"bootargs", b"quiet\0")], [])])
        self.assertEqual(self.quiet(build_fdt(nested)), 0)
        self.assertEqual(self.quiet(build_fdt([(b"chosenx", [(b"bootargs", b"quiet\0")], [])])), 0)
        later = [(b"aliases", [(b"serial0", b"/soc/serial\0")], [])] + chosen(b"quiet\0")
        self.assertEqual(self.quiet(build_fdt(later)), 1)
        self.assertEqual(self.quiet(build_fdt(chosen(b"quiet\0"), nops=True)), 1)

    def test_rejects_bad_headers(self) -> None:
        good = build_fdt(chosen(b"quiet\0"))
        self.assertEqual(self.quiet(good), 1)
        self.assertEqual(self.quiet(good, len(good) - 1), 0)  # totalsize beyond what Stage-1 validated
        self.assertEqual(self.quiet(good, 39), 0)
        bad_magic = bytearray(good)
        bad_magic[0] ^= 1
        self.assertEqual(self.quiet(bytes(bad_magic)), 0)
        for field in (8, 12, 32, 36):  # off_struct, off_strings, size_strings, size_struct
            broken = bytearray(good)
            struct.pack_into(">I", broken, field, 0xFFFFFF00)
            with self.subTest(field=field):
                self.assertEqual(self.quiet(bytes(broken)), 0)

    def test_rejects_bad_properties(self) -> None:
        good = build_fdt(chosen(b"quiet\0"))
        prop = good.index(b"quiet\0") - 12
        self.assertEqual(struct.unpack_from(">I", good, prop)[0], FDT_PROP)
        huge = bytearray(good)
        struct.pack_into(">I", huge, prop + 4, 0x7FFFFFF0)
        self.assertEqual(self.quiet(bytes(huge)), 0)
        name = bytearray(good)
        struct.pack_into(">I", name, prop + 8, 0x7FFFFFF0)
        self.assertEqual(self.quiet(bytes(name)), 0)

    def test_mutations_stay_in_bounds(self) -> None:
        rng = random.Random(1218)
        base = build_fdt(chosen(b"console=serial0,115200 quiet root=PARTUUID=abcd\0"))
        records = []
        for _ in range(3000):
            blob = bytearray(base)
            for _ in range(rng.randint(1, 6)):
                blob[rng.randrange(8, len(blob))] = rng.randrange(256)
            records.append((bytes(blob), len(blob)))
        for cut in range(40, len(base)):
            truncated = bytearray(base[:cut])
            struct.pack_into(">I", truncated, 4, cut)
            records.append((bytes(truncated), cut))
        results = self.run_many(records)
        self.assertEqual(len(results), len(records))
        self.assertTrue(set(results) <= {0, 1, 2, 3})


class Aarch64Build(unittest.TestCase):
    """The reader as Stage-1 builds it: -mstrict-align, run under qemu-aarch64 when it is installed."""

    def setUp(self) -> None:
        if not shutil.which("aarch64-linux-gnu-gcc"):
            self.skipTest("no aarch64-linux-gnu-gcc")

    def test_no_unaligned_or_wide_loads(self) -> None:
        pack = _load_pack()
        with tempfile.TemporaryDirectory() as td:
            obj = Path(td) / "c.o"
            subprocess.run(["aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", *pack.STAGE1_CFLAGS, "-c",
                            str(SOURCE), "-o", str(obj)], check=True)
            dis = subprocess.run(["aarch64-linux-gnu-objdump", "-d", str(obj)], check=True, capture_output=True,
                                 text=True).stdout
            sections = subprocess.run(["aarch64-linux-gnu-objdump", "-h", str(obj)], check=True,
                                      capture_output=True, text=True).stdout
        # Reads of the tree must be byte loads; only the stack frame may use wider accesses.
        wide = re.compile(r"\t(ldr|ldp|ldur|ldrh|ldurh|ldrsh|ldursh|ldrsw|ldursw|ldnp|ldxr|ldar)\t")
        for line in dis.splitlines():
            if wide.search(line):
                self.assertIn("[sp", line, line)
        for line in sections.splitlines():
            parts = line.split()
            if len(parts) > 2 and parts[1] in (".data", ".bss"):
                self.assertEqual(int(parts[2], 16), 0, line)

    def test_under_qemu_user(self) -> None:
        if not shutil.which("qemu-aarch64"):
            self.skipTest("no qemu-aarch64")
        pack = _load_pack()
        for args, want in ((b"console=serial0,115200 quiet root=PARTUUID=1\0", 1), (b"root=PARTUUID=1\0", 0)):
            with self.subTest(args=args), tempfile.TemporaryDirectory() as td:
                fdt = Path(td) / "fdt.bin"
                fdt.write_bytes(build_fdt(chosen(args)))
                harness = Path(td) / "h.S"
                harness.write_text(f"""
.section .text.boot, "ax"
.global _start
_start:
    adr     x0, fdt
    ldr     x1, ={fdt.stat().st_size}
    bl      malum_stage1_words
    mov     x8, #93
    svc     #0
.balign 8
fdt: .incbin "{fdt}"
""")
                obj = Path(td) / "c.o"
                exe = Path(td) / "h.elf"
                subprocess.run(["aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", *pack.STAGE1_CFLAGS, "-c",
                                str(SOURCE), "-o", str(obj)], check=True)
                subprocess.run(["aarch64-linux-gnu-gcc", "-static", "-nostdlib", "-no-pie", str(harness), str(obj),
                                "-o", str(exe)], check=True)
                self.assertEqual(subprocess.run(["qemu-aarch64", str(exe)]).returncode, want)

    def test_stage1_link_keeps_entry_first(self) -> None:
        pack = _load_pack()
        asm = '.section .text.boot, "ax"\n.global _start\n_start:\n    bl malum_stage1_words\n    b .\n'
        blob = pack.build_stage1(asm, 0x2000)
        self.assertEqual(blob[3] & 0xFC, 0x94, "Stage-1 must start with its own code, then the reader")
        self.assertLess(len(blob) + pack.STAGE1_STACK, 0x2000)
        with self.assertRaises(SystemExit):
            pack.build_stage1(asm, len(blob) + pack.STAGE1_STACK - 1)


class QuietPatch(unittest.TestCase):
    def test_offset_points_at_the_serial_digit(self) -> None:
        pack = _load_pack()
        cmd = b"debug=0x14a serial=3 -v -noprogressonce keepsyms=1 -vm_compressor_wk_sw malum_pi5=1"
        off = pack.quiet_patch_offset(cmd)
        self.assertIsNotNone(off)
        self.assertEqual(cmd[off - 0x6C : off - 0x6C + 1], b"3")
        self.assertEqual(cmd[off - 0x6C - 7 : off - 0x6C + 1], b"serial=3")

    def test_caller_serial_wins(self) -> None:
        pack = _load_pack()
        self.assertIsNone(pack.quiet_patch_offset(b"debug=0x14a serial=3 -v serial=0"))
        self.assertIsNone(pack.quiet_patch_offset(b"debug=0x14a serial=3 -v serial=3"))
        self.assertIsNone(pack.quiet_patch_offset(b"debug=0x14a -v"))
        off = pack.quiet_patch_offset(b"xserial=3 serial=3")
        self.assertEqual(off, 0x6C + len(b"xserial=3 serial=3") - 1)

    def test_native_irq_digit(self) -> None:
        pack = _load_pack()
        cmd = b"serial=3 -v malum_native_irq=1 rd=disk0s3"
        off = pack.digit_patch_offset(cmd, pack.NATIVE_IRQ_ARG)
        self.assertEqual(cmd[off - 0x6C - 17 : off - 0x6C + 1], b"malum_native_irq=1")
        self.assertIsNone(pack.digit_patch_offset(b"serial=3 malum_native_irq=0", pack.NATIVE_IRQ_ARG))
        self.assertEqual(pack.digit_patch_asm(1, None, "relay"), "")
        self.assertIn(f"tbz     x15, #1, relay_done\n    ldr     x0, ={hex(pack.BA_PA + off)}",
                      pack.digit_patch_asm(1, off, "relay"))

    def test_stage1_calls_the_reader_and_patches_after_boot_args(self) -> None:
        text = PACK_PATH.read_text()
        call = text.index("bl      malum_stage1_words")
        record = text.index("str     wzr, [x9, #12]")
        copy_ba = text.index("/* Copy boot_args -> ")
        patch = text.index("{words_asm}")
        self.assertLess(record, call)
        self.assertLess(call, copy_ba)
        self.assertLess(copy_ba, patch)
        self.assertIn("mov     x15, #0", text)


if __name__ == "__main__":
    unittest.main()
