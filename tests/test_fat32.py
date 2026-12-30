#!/usr/bin/env python3
"""fat32.py: format, write and read back; cross-checked with dosfstools and mtools when present."""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import fat32  # noqa: E402

FILES = {"kernel_2712.img": os.urandom(300_000), "config.txt": b"armstub=malum-24mhz.bin\n",
         "cmdline.txt": b"root=PARTUUID=D4E31EC4-615E-407A-91C8-511F2E8CBE98\n", "empty.txt": b"",
         "malum-24mhz-notices.txt": b"n" * 1025, "bcm2712d0-rpi-5-b.dtb": b"d" * 513,
         "malum-install.json": b"{}\n", "A.TXT": b"upper"}


class TestFat32(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.path = Path(self.tmp.name) / "boot.img"

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def make(self, size: int = 40 << 20, offset: int = 0, files: dict = FILES) -> dict:
        with self.path.open("wb") as f:
            f.truncate(offset + size)
            return fat32.write(f, offset, size, files, "BOOT", 0xCAFE)

    def test_round_trip_with_long_names(self) -> None:
        g = self.make()
        self.assertGreaterEqual(g["clusters"], fat32.MIN_CLUSTERS)
        with self.path.open("rb") as f:
            self.assertEqual(fat32.read_files(f, 0), FILES)
            info = fat32.bpb(f, 0)
        self.assertEqual((info["label"], info["type"], info["volume_id"]), ("BOOT", "FAT32", 0xCAFE))

    def test_at_an_offset_like_a_partition(self) -> None:
        self.make(offset=1 << 20)
        with self.path.open("rb") as f:
            self.assertEqual(fat32.read_files(f, 1 << 20), FILES)
            self.assertEqual(fat32.bpb(f, 1 << 20)["sectors"], (40 << 20) // 512)

    def test_200_mib_efi_partition_geometry(self) -> None:
        g = fat32.geometry(409600)  # what diskutil partitionDisk makes
        self.assertEqual(g["spc"], 1)
        self.assertGreater(g["clusters"], 400000)

    def test_too_small_and_bad_names(self) -> None:
        with self.assertRaisesRegex(ValueError, "can't hold FAT32"):
            fat32.geometry(20000)
        for bad in ({"a/b": b""}, {"x.txt": b"", "X.TXT": b""}):
            with self.assertRaises(ValueError):
                self.make(files=bad)

    def test_files_that_do_not_fit(self) -> None:
        with self.assertRaisesRegex(ValueError, "don't fit"):
            self.make(files={"big.bin": bytes(41 << 20)})

    def test_dos_time_clamps_out_of_range_clocks(self) -> None:
        for when in (4354819200, float("nan"), float("inf"), float("-inf")):
            date, clock = fat32._dos_time(when)
            self.assertTrue(0 <= date <= 0xFFFF and 0 <= clock <= 0xFFFF)
        with self.path.open("wb") as f:
            f.truncate(40 << 20)
            fat32.write(f, 0, 40 << 20, {"a.txt": b"hi"}, when=4354819200)

    def test_short_names(self) -> None:
        taken = set()
        self.assertEqual(fat32.short_name("config.txt", taken), b"CONFIG  TXT")
        a = fat32.short_name("bcm2712-rpi-5-b.dtb", taken)
        taken.add(a)
        b = fat32.short_name("bcm2712-rpi-500.dtb", taken)
        self.assertEqual((a, b), (b"BCM271~1DTB", b"BCM271~2DTB"))

    @unittest.skipUnless(shutil.which("fsck.vfat"), "dosfstools not installed")
    def test_fsck_vfat_finds_nothing_to_fix(self) -> None:
        self.make()
        r = subprocess.run(["fsck.vfat", "-n", "-v", str(self.path)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("32 bit entries", r.stdout)

    @unittest.skipUnless(shutil.which("mtype") and shutil.which("mdir"), "mtools not installed")
    def test_mtools_reads_the_long_names(self) -> None:
        self.make(offset=1 << 20)
        env = dict(os.environ, MTOOLS_SKIP_CHECK="1")
        image = f"{self.path}@@{1 << 20}"
        listing = subprocess.run(["mdir", "-b", "-i", image, "::"], capture_output=True, text=True, env=env)
        self.assertEqual(listing.returncode, 0, listing.stderr)
        for name in FILES:
            self.assertIn(f"::/{name}", listing.stdout)
        out = subprocess.run(["mtype", "-i", image, "::cmdline.txt"], capture_output=True, env=env)
        self.assertEqual(out.stdout, FILES["cmdline.txt"])

    @unittest.skipUnless(shutil.which("mkfs.vfat") and shutil.which("mcopy"), "dosfstools/mtools not installed")
    def test_reads_a_file_system_made_by_mkfs_vfat(self) -> None:
        with self.path.open("wb") as f:
            f.truncate(40 << 20)
        subprocess.run(["mkfs.vfat", "-F", "32", "-n", "BOOT", str(self.path)], check=True, capture_output=True)
        src = Path(self.tmp.name) / "bcm2712-rpi-cm5l-cm5io.dtb"
        src.write_bytes(b"x" * 7000)
        env = dict(os.environ, MTOOLS_SKIP_CHECK="1")
        subprocess.run(["mcopy", "-i", str(self.path), str(src), "::"], check=True, env=env)
        with self.path.open("rb") as f:
            self.assertEqual(fat32.read_files(f, 0), {src.name: src.read_bytes()})


if __name__ == "__main__":
    unittest.main()
