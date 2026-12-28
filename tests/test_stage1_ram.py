"""Stage-1's RAM size detection (boards/raspberry-pi-5/boot/stage1_ram.c): firmware device trees in, boot_args and DeviceTree out."""

from __future__ import annotations

import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
sys.path.insert(0, str(REPO_ROOT / "tests"))

import malum_pack as mp  # noqa: E402
from test_stage1_console import build_fdt  # noqa: E402

SOURCE = REPO_ROOT / "boards/raspberry-pi-5/boot/stage1_ram.c"
GIB = 1 << 30
CHANGED, AS_PACKED = 1, 2
NO_FDT, BAD_FDT, NO_REVISION, BAD_REVISION, NOT_COVERED, TOO_MUCH, RESERVED, BAD_LAYOUT = range(16, 24)
REV = {4: 0xC04170, 8: 0xD04170, 16: 0xE04190}  # 16: a Pi 500+

DRIVER = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int malum_stage1_ram(const uint64_t *layout);
/* argv: packed mem_size, lowest panic address, managed size in boot_args. stdin: <u32 length, FDT> records. */
int main(int argc, char **argv) {
    static uint64_t ba[512];
    static uint32_t dt[64];
    uint32_t n;
    if (argc != 4) return 2;
    const uint64_t base = 0x42F04000, size = strtoull(argv[1], 0, 0), fb = base + size - 0x400000;
    const uint64_t panic = fb - 0x100000, managed = strtoull(argv[3], 0, 0), dram = fb - base;
    while (fread(&n, 4, 1, stdin) == 1) {
        uint8_t *fdt = malloc(n ? n : 1);
        if (!fdt || fread(fdt, 1, n, stdin) != n) return 2;
        memset(ba, 0xa5, sizeof ba);
        memset(dt, 0xa5, sizeof dt);
        ba[2] = base, ba[3] = managed, ba[5] = fb, ba[0x478 / 8] = dram;
        const uint64_t fdt_at[2] = {n ? (uint64_t)(uintptr_t)fdt : 0, n};
        memcpy(dt + 1, fdt_at, 16);
        memcpy(dt + 7, &dram, 8);
        memcpy(dt + 11, &base, 8), memcpy(dt + 13, &managed, 8);
        memcpy(dt + 17, &panic, 8);
        memcpy(dt + 23, &fb, 8);
        const uint64_t layout[] = {(uintptr_t)dt, (uintptr_t)ba, 4, 28, 44, 68, 92, 116, base, size, 0x400000,
                                   0x100000, strtoull(argv[2], 0, 0)};
        const int result = malum_stage1_ram(layout);
        uint64_t v[6], out[2];
        memcpy(v, dt + 7, 8), memcpy(v + 1, dt + 11, 16), memcpy(v + 3, dt + 17, 8), memcpy(v + 4, dt + 23, 8);
        memcpy(out, dt + 29, 16);
        printf("%d %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu", result, (unsigned long long)ba[3],
               (unsigned long long)ba[5], (unsigned long long)ba[0x478 / 8], (unsigned long long)v[0],
               (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3],
               (unsigned long long)v[4], (unsigned long long)out[0], (unsigned long long)out[1]);
        /* Nothing else may be written: put the known places back and look for other changes. */
        ba[2] = ba[3] = ba[5] = ba[0x478 / 8] = 0xa5a5a5a5a5a5a5a5;
        memset(dt + 1, 0xa5, 16), memset(dt + 7, 0xa5, 8), memset(dt + 11, 0xa5, 16), memset(dt + 17, 0xa5, 8);
        memset(dt + 23, 0xa5, 8), memset(dt + 29, 0xa5, 16);
        int stray = 0;
        for (unsigned i = 0; i < sizeof ba; ++i) stray |= ((uint8_t *)ba)[i] != 0xa5;
        for (unsigned i = 0; i < sizeof dt; ++i) stray |= ((uint8_t *)dt)[i] != 0xa5;
        printf(" %d\n", stray);
        free(fdt);
    }
    return 0;
}
"""


def cells(*ranges) -> bytes:
    return b"".join(struct.pack(">QQ", start, end - start) for start, end in ranges)


def tree(gb: int, *, memory=None, revision=None, reserved=(), extra=(), node=b"memory@0") -> list:
    """What the firmware hands over on a board with gb of RAM (there is no RAM node for the top 4 MiB below 1 GiB)."""
    if memory is None:
        memory = [(0, 0x3FC00000), (0x40000000, gb * GIB)]
    system = [] if revision == 0 else [(b"linux,revision", struct.pack(">I", revision or REV[gb]))]
    two = [(b"#address-cells", struct.pack(">I", 2)), (b"#size-cells", struct.pack(">I", 2))]
    return [
        (b"reserved-memory", two, [
            (b"atf@0", [(b"reg", cells((0, 0x80000)))], []),
            (b"nvram@0", [(b"#size-cells", struct.pack(">I", 1)), (b"reg", bytes(16))], []),
            *((b"r@%x" % i, [(b"reg", cells(r))], []) for i, r in enumerate(reserved)),
        ]),
        (node, [(b"device_type", b"memory\0"), (b"reg", cells(*memory))], []),
        (b"system", [(b"linux,serial", bytes(8)), *system], []),
        *extra,
    ]


class DetectRam(unittest.TestCase):
    exe: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cc = shutil.which("clang") or shutil.which("gcc")
        if cc is None:
            raise unittest.SkipTest("no host C compiler")
        cls._tmp = tempfile.TemporaryDirectory()
        driver = Path(cls._tmp.name) / "driver.c"
        driver.write_text(DRIVER)
        cls.exe = Path(cls._tmp.name) / "stage1_ram"
        base = [cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", str(SOURCE), str(driver), "-o", str(cls.exe)]
        if subprocess.run([*base, "-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
                          capture_output=True).returncode:
            subprocess.run(base, check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def run_many(self, blobs, packed: int = 7, lowest: int = 0x49800000, managed: int | None = None) -> list:
        size = mp.MEM_PROFILES[packed]
        if managed is None:
            managed = mp.panic_region_layout(size)[1]
        res = subprocess.run([str(self.exe), hex(size), hex(lowest), hex(managed)], capture_output=True,
                             input=b"".join(struct.pack("<I", len(b)) + b for b in blobs))
        self.assertEqual(res.returncode, 0, res.stderr.decode()[-2000:])
        return [[int(x) for x in line.split()] for line in res.stdout.splitlines()]

    def check(self, row, result: int, profile: int, revision=None, covered=None) -> None:
        size = mp.MEM_PROFILES[profile]
        panic, managed, dram = mp.panic_region_layout(size)
        fb = mp.PHYS_BASE + size - mp.FB_RESERVE
        self.assertEqual(row[0], result)
        self.assertEqual(row[1:9], [managed, fb, dram, dram, mp.PHYS_BASE, managed, panic, fb])
        self.assertEqual(row[9] & 0xFFFFFFFF, result)
        self.assertEqual(row[11], 0, "wrote somewhere else")
        if revision is not None:
            self.assertEqual(row[9] >> 32, revision)
        if covered is not None:
            self.assertEqual(row[10], covered)

    def one(self, nodes, **kw):
        return self.run_many([build_fdt(nodes)], **kw)[0]

    def test_every_board_from_every_packed_size(self) -> None:
        for packed in mp.MEM_PROFILES:
            for gb, profile in ((4, 3), (8, 7), (16, 15)):
                with self.subTest(packed=packed, gb=gb):
                    self.check(self.one(tree(gb), packed=packed), AS_PACKED if packed == profile else CHANGED,
                               profile, REV[gb], gb * GIB)

    def test_split_and_unsorted_memory(self) -> None:
        split = [(8 * GIB, 16 * GIB), (0, 0x3FC00000), (4 * GIB, 8 * GIB), (GIB, 4 * GIB)]
        self.check(self.one(tree(16, memory=split)), CHANGED, 15)
        nodes = tree(16, memory=split[:2], extra=[(b"memory@1", [(b"reg", cells(*split[2:]))], [])])
        self.check(self.one(nodes), CHANGED, 15)
        self.check(self.one(tree(16, node=b"memory")), CHANGED, 15)

    def test_falls_back(self) -> None:
        cases = {
            "placeholder": (tree(16, memory=[(0, 0x28000000)]), NOT_COVERED),
            "no memory": (tree(16, memory=[]), NOT_COVERED),
            "hole": (tree(16, memory=[(0, 8 * GIB), (9 * GIB, 16 * GIB)]), NOT_COVERED),
            "less than the revision": (tree(16, memory=[(0, 8 * GIB)]), NOT_COVERED),
            "more than the revision": (tree(8, memory=[(0, 16 * GIB)]), TOO_MUCH),
            "beyond a hole": (tree(8, memory=[(0, 8 * GIB), (9 * GIB, 10 * GIB)]), TOO_MUCH),
            "no revision": (tree(16, revision=0), NO_REVISION),
            "2 GB": (tree(4, revision=0xB04170, memory=[(0, 2 * GIB)]), BAD_REVISION),
            "32 GB": (tree(16, revision=0xF04190), BAD_REVISION),
            "a Pi 4": (tree(8, revision=0xD03114), BAD_REVISION),
            "old style": (tree(8, revision=0x504170), BAD_REVISION),
            "reserved above 8 GB": (tree(16, reserved=[(12 * GIB, 12 * GIB + 4096)]), RESERVED),
            "reserved at the old top": (tree(16, reserved=[(0x1FEB04000, 0x1FEB05000)]), RESERVED),
            "reserved where a 4 GB board's panic log goes": (tree(4, reserved=[(0xFEA04000, 0xFEA05000)]), RESERVED),
            "reserved in a 4 GB board's framebuffer": (tree(4, reserved=[(0xFEF03000, 0xFEF04000)]), RESERVED),
            "overflowing": (tree(16, memory=[(0, 16 * GIB), (0xFFFFFFFFFFFFF000, 0x1000000000000FFFF)][:1],
                                 extra=[(b"memory@1", [(b"reg", b"\xff" * 16)], [])]), BAD_FDT),
            "odd reg": (tree(16, extra=[(b"memory@1", [(b"reg", bytes(12))], [])]), BAD_FDT),
            "17 ranges": (tree(16, memory=[(i * GIB, (i + 1) * GIB) for i in range(16)] + [(0, 1)]), BAD_FDT),
            "one-cell sizes": (tree(16, extra=[(b"reserved-memory", [(b"#size-cells", struct.pack(">I", 1))], [])]),
                               BAD_FDT),
        }
        for (name, (_, result)), row in zip(cases.items(), self.run_many([build_fdt(n) for n, _ in cases.values()])):
            with self.subTest(name):
                self.check(row, result, 7)
        self.check(self.run_many([b""])[0], NO_FDT, 7)

    def test_reservations_elsewhere_are_fine(self) -> None:
        self.check(self.one(tree(16, reserved=[(0x3FD00000, 0x3FE00000), (0x3FEF05000, 16 * GIB)])), CHANGED, 15)
        self.check(self.one(tree(4, reserved=[(0xFEA03000, 0xFEA04000), (0xFEF04000, 4 * GIB)])), CHANGED, 3)

    def test_reservation_block(self) -> None:
        blob = build_fdt(tree(16))
        total, off_struct, off_strings, off_rsv = struct.unpack_from(">4I", blob, 4)
        for start, result, profile in ((12 * GIB, RESERVED, 7), (0x1000, CHANGED, 15)):
            moved = bytearray(blob[:off_rsv] + struct.pack(">QQ", start, 4096) + blob[off_rsv:])
            struct.pack_into(">3I", moved, 4, total + 16, off_struct + 16, off_strings + 16)
            self.check(self.run_many([bytes(moved)])[0], result, profile)

    def test_unexpected_copies_are_left_alone(self) -> None:
        row = self.run_many([build_fdt(tree(16))], managed=0x12345000)[0]
        self.assertEqual(row[0], BAD_LAYOUT)
        self.assertEqual((row[1], row[6], row[11]), (0x12345000, 0x12345000, 0))
        self.check(self.one(tree(4), lowest=0xFEA04001), BAD_LAYOUT, 7)

    def test_damaged_trees(self) -> None:
        """Whatever the bytes: no bad access (ASan), no stray write, and one of the known layouts."""
        rng = random.Random(16)
        blob = build_fdt(tree(16), nops=True)
        blobs = [blob[:n] for n in range(1, len(blob))]
        for _ in range(6000):
            b = bytearray(blob)
            for _ in range(rng.randint(1, 6)):
                b[rng.randrange(len(b))] = rng.choice((0, 1, 2, 3, 4, 9, 0x7F, 0x80, 0xFF, rng.randrange(256)))
            blobs.append(bytes(b))
        for row in self.run_many(blobs):
            self.assertIn(row[0], (CHANGED, *range(NO_FDT, BAD_LAYOUT)))
            self.check(row, row[0], 15 if row[0] == CHANGED else 7)


if __name__ == "__main__":
    unittest.main()
