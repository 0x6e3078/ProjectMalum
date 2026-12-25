#!/usr/bin/env python3
"""BOOT in an image built on a Mac: fill_boot's files, their short names, and what fsck.vfat says."""
from __future__ import annotations

import contextlib
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from installer_fixtures import APFS_TYPE, EFI_TYPE, make_base  # noqa: E402

import build_nvme_image as bni  # noqa: E402
import fat32  # noqa: E402
import gpt  # noqa: E402
import install_media as media  # noqa: E402

FILES = {"kernel_2712.img": b"K" * 70000, "config.txt": b"kernel=kernel_2712.img\n", "malum-24mhz.bin": b"A" * 5000,
         "malum-24mhz-notices.txt": b"N" * 700, **{name: name.encode() * 200 for name in media.DTBS}}


def short_names(f, offset: int) -> list:
    """The 8.3 name of every entry in the root directory, long-name entries left out."""
    p = fat32.bpb(f, offset)
    f.seek(offset + p["reserved"] * 512)
    fat = f.read(p["fat_sectors"] * 512)
    found, cluster = [], p["root"]
    while cluster < 0x0FFFFFF8:
        f.seek(offset + (p["data_start"] + (cluster - 2) * p["spc"]) * 512)
        data = f.read(p["spc"] * 512)
        for at in range(0, len(data), 32):
            if data[at] == 0:
                return found
            if data[at] != 0xE5 and data[at + 11] != fat32.ATTR_LFN:
                found.append(data[at:at + 11])
        cluster = int.from_bytes(fat[cluster * 4:cluster * 4 + 4], "little") & 0x0FFFFFFF
    return found


class TestBootPartition(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.image, self.boot = self.tmp / "malum.img", self.tmp / "boot"
        make_base(self.image)
        with self.image.open("rb") as f:
            self.efi, self.root = gpt.partitions(f)[:2]
        self.boot.mkdir()
        for name, data in FILES.items():
            (self.boot / name).write_bytes(data)

    def fill(self) -> tuple:
        receipt = {"format": "test"}
        return bni.fill_boot(self.image, self.boot, self.root["guid"], receipt), receipt

    def partition(self) -> Path:
        out = self.tmp / "boot.fat"
        with self.image.open("rb") as f:
            f.seek(self.efi["first_lba"] * 512)
            out.write_bytes(f.read((self.efi["last_lba"] + 1 - self.efi["first_lba"]) * 512))
        return out

    def test_files_command_line_and_receipt(self) -> None:
        with self.image.open("rb") as f:
            before = gpt.partitions(f)
        hashes, receipt = self.fill()
        with self.image.open("rb") as f:
            self.assertEqual(gpt.partitions(f), before)
            got = fat32.read_files(f, self.efi["first_lba"] * 512)
        self.assertEqual({name: got[name] for name in FILES}, FILES)
        self.assertIn(f"root=PARTUUID={self.root['guid']}", got["cmdline.txt"].decode())
        self.assertEqual(json.loads(got[bni.RECEIPT_NAME]), receipt)
        self.assertEqual(receipt["boot_files"], hashes)
        self.assertEqual(set(got), {*hashes, bni.RECEIPT_NAME})

    def test_receipt_on_boot_names_nobody(self) -> None:
        mine = {"account": "firstname", "hostname": "firstnames-pi", "timezone": "Europe/Berlin", "ip": "10.1.2.3/24"}
        kept = {"auto_login": False, "ssh_user_key": True}
        receipt = {"options": {**mine, **kept}, "base": {"options": {**mine, **kept}, "sha256": "0"}}
        bni.fill_boot(self.image, self.boot, self.root["guid"], receipt)
        with self.image.open("rb") as f:
            text = fat32.read_files(f, self.efi["first_lba"] * 512)[bni.RECEIPT_NAME].decode()
        for word in mine.values():
            self.assertNotIn(word, text)
        self.assertEqual((json.loads(text)["options"], json.loads(text)["base"]), (kept, {"options": kept, "sha256": "0"}))
        self.assertEqual(receipt["options"], {**mine, **kept})  # the one in the cache still has it
        for none in ({"format": 1}, {"base": None}, {"base": {"options": None}}):
            self.assertEqual(json.loads(bni.boot_receipt(none)), none)

    def test_short_names_are_unique(self) -> None:
        self.fill()
        with self.partition().open("rb") as f:
            names = short_names(f, 0)
        self.assertEqual(len(names), len(FILES) + 4)  # the label, cmdline.txt, the receipt and the Spotlight marker
        self.assertEqual(len(set(names)), len(names), names)

    @unittest.skipUnless(shutil.which("fsck.vfat"), "dosfstools not installed")
    def test_fsck_vfat_has_no_complaints(self) -> None:
        self.fill()
        r = subprocess.run(["fsck.vfat", "-n", str(self.partition())], capture_output=True, text=True)
        self.assertEqual((r.returncode, "uplicate" in r.stdout), (0, False), r.stdout + r.stderr)

    def test_these_checks_would_find_a_double_short_name(self) -> None:
        real = fat32.short_name
        with mock.patch.object(fat32, "short_name", lambda name, taken: real(name, set())):
            self.fill()
        with self.partition().open("rb") as f:
            names = short_names(f, 0)
        self.assertLess(len(set(names)), len(names))
        if shutil.which("fsck.vfat"):
            r = subprocess.run(["fsck.vfat", "-n", str(self.tmp / "boot.fat")], capture_output=True, text=True)
            self.assertIn("uplicate", r.stdout)

    def test_refuses_an_image_without_a_boot_partition_and_files_written_here(self) -> None:
        with self.image.open("r+b") as f:
            parts = [{**p, "type": APFS_TYPE} if p["type"] == EFI_TYPE else p for p in gpt.partitions(f)]
            gpt.write_table(f, self.image.stat().st_size // 512, parts, bni.uuid.UUID(gpt.disk_guid(f)))
        with self.assertRaisesRegex(SystemExit, "expected one EFI partition"):
            self.fill()
        (self.boot / "cmdline.txt").write_text("root=/dev/sda1\n")
        with contextlib.redirect_stderr(None), self.assertRaisesRegex(SystemExit, "must not contain cmdline.txt"):
            self.fill()


if __name__ == "__main__":
    unittest.main()
