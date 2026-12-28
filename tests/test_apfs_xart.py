#!/usr/bin/env python3
"""Tests for core/installer/apfs_xart.py against synthetic APFS blocks."""
from __future__ import annotations

import struct
import sys
import tempfile
import unittest
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import apfs_xart  # noqa: E402

BLOCK = apfs_xart.BLOCK
VOLUME = uuid.UUID("0F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0")


def sealed(block: bytearray) -> bytearray:
    block[:8] = apfs_xart.checksum(block)
    return block


def nx_superblock() -> bytearray:
    block = bytearray(BLOCK)
    block[32:36] = b"NXSB"
    struct.pack_into("<I", block, 36, BLOCK)
    struct.pack_into("<IIQQ", block, 0x68, 8, 52, 1, 9)
    return sealed(block)


def volume_superblock(volume: uuid.UUID, name: bytes = b"xART", role: int = 0) -> bytearray:
    block = bytearray(BLOCK)
    block[32:36] = b"APSB"
    block[apfs_xart.UUID_OFFSET:apfs_xart.UUID_OFFSET + 16] = volume.bytes
    block[apfs_xart.NAME_OFFSET:apfs_xart.NAME_OFFSET + len(name) + 1] = name + b"\0"
    struct.pack_into("<H", block, apfs_xart.ROLE_OFFSET, role)
    return sealed(block)


class TestChecksum(unittest.TestCase):
    def test_sealed_block_verifies_and_detects_change(self) -> None:
        block = volume_superblock(VOLUME)
        self.assertEqual(bytes(block[:8]), apfs_xart.checksum(block))
        block[100] ^= 1
        self.assertNotEqual(bytes(block[:8]), apfs_xart.checksum(block))


class TestAssignXart(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.image = Path(self.tmp.name) / "disk.img"

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def write(self, blocks: list[bytes], lead: int = 0) -> None:
        self.image.write_bytes(bytes(lead) + b"".join(blocks))

    def role_at(self, offset: int) -> tuple[int, bool]:
        block = self.image.read_bytes()[offset:offset + BLOCK]
        return struct.unpack_from("<H", block, apfs_xart.ROLE_OFFSET)[0], block[:8] == apfs_xart.checksum(block)

    def test_sets_role_in_every_copy_inside_a_disk_image(self) -> None:
        other = uuid.UUID(int=7)
        lead = 1 << 20
        self.write([nx_superblock(), volume_superblock(VOLUME), volume_superblock(other, b"Hardware"),
                    bytes(BLOCK), volume_superblock(VOLUME)], lead)
        self.assertEqual(apfs_xart.assign_xart(self.image, VOLUME, offset=lead, length=5 * BLOCK), 2)
        self.assertEqual(self.role_at(lead + BLOCK), (apfs_xart.XART_ROLE, True))
        self.assertEqual(self.role_at(lead + 4 * BLOCK), (apfs_xart.XART_ROLE, True))
        self.assertEqual(self.role_at(lead + 2 * BLOCK), (0, True))
        self.assertEqual(apfs_xart.assign_xart(self.image, VOLUME, offset=lead, length=5 * BLOCK), 0)

    def test_leaves_file_untouched_when_any_copy_is_unexpected(self) -> None:
        bad = volume_superblock(VOLUME)
        bad[200] ^= 1
        self.write([nx_superblock(), volume_superblock(VOLUME), bad])
        before = self.image.read_bytes()
        with self.assertRaises(ValueError):
            apfs_xart.assign_xart(self.image, VOLUME)
        self.assertEqual(self.image.read_bytes(), before)

    def test_rejects_wrong_name_other_role_and_missing_container(self) -> None:
        self.write([nx_superblock(), volume_superblock(VOLUME, b"Data")])
        with self.assertRaises(ValueError):
            apfs_xart.assign_xart(self.image, VOLUME)
        self.write([nx_superblock(), volume_superblock(VOLUME, role=0x40)])
        with self.assertRaises(ValueError):
            apfs_xart.assign_xart(self.image, VOLUME)
        self.write([bytes(BLOCK), volume_superblock(VOLUME)])
        with self.assertRaises(ValueError):
            apfs_xart.assign_xart(self.image, VOLUME)

    def test_rejects_unaligned_offset_and_out_of_range(self) -> None:
        self.write([nx_superblock(), volume_superblock(VOLUME)])
        with self.assertRaises(ValueError):
            apfs_xart.assign_xart(self.image, VOLUME, offset=512)
        with self.assertRaises(ValueError):
            apfs_xart.assign_xart(self.image, VOLUME, length=8 * BLOCK)

    def test_ignores_unaligned_magic(self) -> None:
        noise = bytearray(BLOCK)
        noise[100:104] = b"APSB"
        self.write([nx_superblock(), bytes(noise), volume_superblock(VOLUME)])
        self.assertEqual(apfs_xart.assign_xart(self.image, VOLUME), 1)


class TestCheckpointRanges(unittest.TestCase):
    def test_reads_descriptor_and_data_areas(self) -> None:
        self.assertEqual(apfs_xart.checkpoint_ranges(bytes(nx_superblock())),
                         [(BLOCK, 8 * BLOCK), (9 * BLOCK, 52 * BLOCK)])

    def test_tree_backed_area_returns_nothing(self) -> None:
        block = nx_superblock()
        struct.pack_into("<I", block, 0x68, 0x80000008)
        self.assertEqual(apfs_xart.checkpoint_ranges(bytes(block)), [])

    def test_rejects_non_container(self) -> None:
        with self.assertRaises(ValueError):
            apfs_xart.checkpoint_ranges(bytes(BLOCK))


if __name__ == "__main__":
    unittest.main()
