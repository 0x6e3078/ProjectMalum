#!/usr/bin/env python3
"""apfs_space.py and what install_drive.plan() does with it, on a small synthetic container."""
from __future__ import annotations

import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
sys.path.insert(0, str(Path(__file__).resolve().parent))

import apfs_space  # noqa: E402
import apfs_xart  # noqa: E402
import install_drive as drv  # noqa: E402
from test_install_drive import gpt_image  # noqa: E402

BLOCK = 4096
MIB = 1 << 20
APFS = "7C3457EF-0000-11AA-AA11-00306543ECAC"
PER_CHUNK = 1024  # small chunks, so that a small container has several
BLOCKS = 4 * PER_CHUNK - 100  # 15.6 MiB; the last chunk is short
# used blocks outside the metadata: chunk 1 is partly used, chunk 2 has no bitmap (all free), chunk 3 is used to
# the container's last block
USED = [(600, 640), (1500, 1700), (3 * PER_CHUNK + 5, 3 * PER_CHUNK + 9), (BLOCKS - 3, BLOCKS)]


def obj(kind: int, body: bytes, oid: int = 0, xid: int = 7, size: int = BLOCK) -> bytes:
    data = bytearray(size)
    struct.pack_into("<QQI", data, 8, oid, xid, kind)
    data[32:32 + len(body)] = body
    data[:8] = apfs_xart.checksum(data)
    return bytes(data)


def superblock(xid: int, index: int, spaceman: int = 77) -> bytes:
    body = bytearray(128)
    struct.pack_into("<4sIQ", body, 0, b"NXSB", BLOCK, BLOCKS)
    struct.pack_into("<IIQQ", body, 72, 8, 8, 1, 9)  # descriptor blocks 1-8, data blocks 9-16
    struct.pack_into("<II", body, 104, index, 2)  # one mapping block and this superblock
    struct.pack_into("<Q", body, 120, spaceman)
    return obj(0x80000001, bytes(body), 1, xid)


def container(cab: bool = False, used: list = USED) -> dict:
    """{block number: bytes}. Blocks 0-19 hold the metadata and are used."""
    used = [(0, 20)] + used
    spaceman = bytearray(2 * BLOCK - 32)  # two blocks, wrapped around the end of the data area
    struct.pack_into("<IIII", spaceman, 0, BLOCK, PER_CHUNK, 126, 507)
    struct.pack_into("<QQII", spaceman, 16, BLOCKS, 4, 2, 1 if cab else 0)
    struct.pack_into("<I", spaceman, 48, 2048)  # sm_addr_offset
    struct.pack_into("<Q" if cab else "<QQ", spaceman, 2048 - 32, *((19,) if cab else (17, 18)))
    spaceman = obj(0x80000005, bytes(spaceman), 77, size=2 * BLOCK)
    mapping = bytearray(8 + 40)
    struct.pack_into("<II", mapping, 0, 1, 1)
    struct.pack_into("<IIIIQQQ", mapping, 8, 0x80000005, 0, 2 * BLOCK, 0, 0, 77, 16)
    blocks = {0: superblock(3, 0), 1: obj(0x4000000C, bytes(mapping), 2, 6), 2: superblock(6, 0),
              3: obj(0x4000000C, bytes(mapping), 4), 4: superblock(7, 2),
              16: spaceman[:BLOCK], 9: spaceman[BLOCK:]}
    infos = []
    for chunk in range(4):
        start, here = chunk * PER_CHUNK, min(PER_CHUNK, BLOCKS - chunk * PER_CHUNK)
        bits = 0
        for a, b in used:
            for n in range(max(a, start), min(b, start + here)):
                bits |= 1 << (n - start)
        bitmap = 10 + chunk if bits else 0
        if bitmap:
            blocks[bitmap] = bits.to_bytes(BLOCK, "little")
        infos.append(struct.pack("<QQIIQ", 7, start, here, here - bin(bits).count("1"), bitmap))
    for i, address in enumerate((17, 18)):
        body = struct.pack("<II", i, 2) + infos[2 * i] + infos[2 * i + 1]
        blocks[address] = obj(0x40000007, body, address)
    blocks[19] = obj(0x40000006, struct.pack("<IIQQ", 0, 2, 17, 18), 19)
    return blocks


def ranges_of(blocks: dict) -> list:
    raw = bytearray(BLOCKS * BLOCK)
    for number, data in blocks.items():
        raw[number * BLOCK:(number + 1) * BLOCK] = data
    return apfs_space.allocated(lambda at, length: bytes(raw[at:at + length]), len(raw))


def as_bytes(used: list) -> list:
    return [(a * BLOCK, b * BLOCK) for a, b in used]


class TestAllocated(unittest.TestCase):
    def test_reports_the_blocks_the_bitmaps_mark(self) -> None:
        want = as_bytes([(0, 20)] + USED)
        self.assertEqual(ranges_of(container()), want)
        self.assertEqual(ranges_of(container(cab=True)), want)

    def test_a_chunk_without_a_bitmap_is_free(self) -> None:
        blocks = container()
        self.assertNotIn(12, blocks)  # chunk 2 has none
        self.assertFalse([r for r in ranges_of(blocks) if r[0] < 3 * PER_CHUNK * BLOCK and r[1] > 2048 * BLOCK])

    def test_runs_are_joined_across_chunks(self) -> None:
        used = [(1000, 1100)]
        self.assertEqual(ranges_of(container(used=used)), as_bytes([(0, 20)] + used))

    def test_anything_unexpected_is_an_error(self) -> None:
        def damaged(number: int, at: int = 100) -> dict:
            blocks = container()
            data = bytearray(blocks[number])
            data[at] ^= 1
            blocks[number] = bytes(data)
            return blocks

        cases = {"the newest checkpoint map": damaged(3), "the space manager": damaged(16),
                 "a chunk-info block": damaged(17), "a bitmap": damaged(10), "block 0": damaged(0, 33)}
        no_bitmap = container()
        data = bytearray(no_bitmap[17])
        struct.pack_into("<Q", data, 40 + 24, 0)  # chunk 0 has used blocks but no bitmap
        data[:8] = apfs_xart.checksum(data)
        no_bitmap[17] = bytes(data)
        cases["a used chunk without its bitmap"] = no_bitmap
        other = container()
        other[4] = superblock(7, 2, spaceman=78)
        cases["no space manager"] = other
        for name, blocks in cases.items():
            with self.subTest(name), self.assertRaises(ValueError):
                ranges_of(blocks)


class TestDriveGetsUsedZeroBlocks(unittest.TestCase):
    """A used block that is all zeros is a hole in the image; the drive must not keep its old bytes there."""

    START, SIZE = 8 * MIB, 32 * MIB

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.image, self.target = Path(self.tmp.name) / "image", Path(self.tmp.name) / "target"
        gpt_image(self.image, self.SIZE, [(APFS, self.START // 512, (self.START + BLOCKS * BLOCK) // 512 - 1)])

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def write(self, blocks: dict) -> tuple:
        """Write the image over a drive full of 0xA5; (what the drive holds, what the image holds, messages)."""
        with self.image.open("r+b") as f:
            for number, data in blocks.items():
                f.seek(self.START + number * BLOCK)
                f.write(data)
            f.seek(self.START + 1600 * BLOCK)
            f.write(b"file data" * 100)  # one used block with content; the other used ones stay holes
        self.target.write_bytes(b"\xa5" * self.SIZE)
        # holes only where nothing was written, whatever the file system reports
        real = [(0, drv.HEAD), (self.SIZE - drv.TAIL, self.SIZE)]
        real += [(self.START + n * BLOCK, self.START + (n + 1) * BLOCK) for n in list(blocks) + [1600]]
        fd = os.open(self.target, os.O_RDWR)
        try:
            with mock.patch.object(drv, "data_extents", return_value=real), \
                    mock.patch.object(drv.events, "CURRENT") as log, mock.patch.object(drv, "GAP", 0):
                drv.transfer(self.image, fd, drv.plan(self.image))
        finally:
            os.close(fd)
        said = [c.args[1] for c in log.info.call_args_list + log.warning.call_args_list]
        return self.target.read_bytes(), self.image.read_bytes(), said

    def differing(self, got: bytes, want: bytes, used: list) -> list:
        return [n for a, b in used for n in range(a, b)
                if got[self.START + n * BLOCK:][:BLOCK] != want[self.START + n * BLOCK:][:BLOCK]]

    def test_every_used_block_reads_as_in_the_image(self) -> None:
        got, want, said = self.write(container())
        self.assertEqual(self.differing(got, want, [(0, 20)] + USED), [])
        free = self.START + 2500 * BLOCK
        self.assertEqual(got[free:free + BLOCK], b"\xa5" * BLOCK)  # free blocks are not written
        self.assertRegex(said[0], r"MB that APFS uses are holes")

    def test_an_unreadable_container_is_written_whole(self) -> None:
        blocks = container()
        del blocks[10]  # chunk 0 marks blocks as used, but its bitmap block is gone
        got, want, said = self.write(blocks)
        self.assertEqual(self.differing(got, want, [(0, BLOCKS)]), [])
        self.assertTrue([m for m in said if "Writing the whole partition" in m], said)


if __name__ == "__main__":
    unittest.main()
