#!/usr/bin/env python3
"""install_compose.py and gpt.write_table against a small synthetic base image."""
from __future__ import annotations

import errno
import gzip
import hashlib
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import installer_fixtures as fx  # noqa: E402
import apfs_write as aw  # noqa: E402
import apfs_xart  # noqa: E402
import fat32  # noqa: E402
import gpt  # noqa: E402
import install_compose as compose  # noqa: E402
import install_drive as drv  # noqa: E402

MIB = 1 << 20
RECEIPT = {"system_data_grouped": True, "xart_role_set": True, "created": "2026-12-17T00:00:00Z",
           "malum_commit": "0" * 40}


class Base(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.base = self.dir / "base.img"
        self.info = fx.make_base(self.base)
        self.manifest = compose.write_manifest(self.base, dict(RECEIPT), {"mode": "build"})

    def tearDown(self) -> None:
        self.tmp.cleanup()


class TestGptWriteTable(unittest.TestCase):
    def test_both_copies_valid_and_readable(self) -> None:
        with tempfile.TemporaryFile() as f:
            f.truncate(64 * MIB)
            parts = [{"type": fx.EFI_TYPE, "guid": "11111111-2222-3333-4444-555555555555", "first_lba": 2048,
                      "last_lba": 4095, "name": "EFI"}]
            guid = gpt.uuid.UUID(int=7)
            gpt.write_table(f, 64 * MIB // 512, parts, guid)
            self.assertEqual(gpt.partitions(f)[0]["guid"], "11111111-2222-3333-4444-555555555555")
            self.assertEqual(gpt.disk_guid(f), str(guid).upper())
            gpt._read_header(f, 64 * MIB // 512 - 1)  # backup header CRC checks out
            f.seek(510)
            self.assertEqual(f.read(2), b"\x55\xaa")
            # add_partition (used by the Mac build) accepts the table.
            first, last = gpt.add_partition(f, 4 * MIB, fx.ISC_TYPE, "iSC")
            self.assertEqual(len(gpt.partitions(f)), 2)

    def test_refuses_overlap_and_out_of_range(self) -> None:
        with tempfile.TemporaryFile() as f:
            f.truncate(8 * MIB)
            a = {"type": fx.EFI_TYPE, "guid": "11111111-2222-3333-4444-555555555555", "first_lba": 2048,
                 "last_lba": 4095}
            with self.assertRaisesRegex(ValueError, "overlap"):
                gpt.write_table(f, 16384, [a, dict(a, first_lba=4000, last_lba=5000)], gpt.uuid.uuid4())
            with self.assertRaisesRegex(ValueError, "outside"):
                gpt.write_table(f, 16384, [dict(a, last_lba=16383)], gpt.uuid.uuid4())


class TestBase(Base):
    def test_check_base_accepts_and_stamps(self) -> None:
        lay = compose.check_base(self.base, self.manifest)
        self.assertEqual([p["name"] for p in (lay["efi"], lay["apfs"], lay["isc"])],
                         ["EFI System Partition", "MalumTmp", "iSC"])
        self.assertTrue(Path(str(self.base) + ".verified").is_file())

    def test_check_base_rejects_changed_bytes(self) -> None:
        with self.base.open("r+b") as f:
            f.seek(self.info["payload_at"])
            f.write(b"tampered")
        os.utime(self.base, ns=(1, 1))
        with self.assertRaises(compose.ComposeError) as caught:
            compose.check_base(self.base, self.manifest)
        self.assertEqual(caught.exception.code, 4)

    def test_check_base_requires_the_xart_role_and_grouping(self) -> None:
        other = self.dir / "noxart.img"
        fx.make_base(other, xart_role=0)
        m = compose.write_manifest(other, dict(RECEIPT), {})
        with self.assertRaisesRegex(compose.ComposeError, "xART"):
            compose.check_base(other, m)
        m["receipt"]["system_data_grouped"] = False
        with self.assertRaisesRegex(compose.ComposeError, "volume-grouped"):
            compose.check_base(self.base, dict(self.manifest, receipt=m["receipt"]))

    def _make_apfs_base(self, name: str, grouped: bool) -> Path:
        path = self.dir / name
        info = fx.make_base(path)
        apfs = info["parts"][1]
        start = apfs["first_lba"] * 512
        blocks = (apfs["last_lba"] - apfs["first_lba"] + 1) * 512 // aw.BLOCK
        small = ((1024, 8, 52), *aw.AREAS)
        group = gpt.uuid.uuid4() if grouped else None
        with path.open("r+b") as f, mock.patch.object(aw, "MIN_BLOCKS", 1024), \
                mock.patch.object(aw, "AREAS", small):
            writer = aw.ContainerWriter(f, start, blocks)
            writer.volume("Macintosh HD", aw.SYSTEM, group=group)
            writer.volume("Data", aw.DATA, group=group)
            writer.finish()
        return path

    def test_check_base_missing_grouped_field_inspects_image(self) -> None:
        grouped_img = self._make_apfs_base("grouped.img", grouped=True)
        missing_receipt = {k: v for k, v in RECEIPT.items() if k != "system_data_grouped"}
        m_grouped = compose.write_manifest(grouped_img, dict(missing_receipt), {})
        compose.check_base(grouped_img, m_grouped)

        false_receipt = {**missing_receipt, "system_data_grouped": False}
        with self.assertRaisesRegex(compose.ComposeError, "volume-grouped"):
            compose.check_base(grouped_img, dict(m_grouped, receipt=false_receipt))

        ungrouped_img = self._make_apfs_base("ungrouped.img", grouped=False)
        m_ungrouped = compose.write_manifest(ungrouped_img, dict(missing_receipt), {})
        with self.assertRaisesRegex(compose.ComposeError, "volume-grouped"):
            compose.check_base(ungrouped_img, m_ungrouped)

    def test_manifest_format_is_checked(self) -> None:
        bad = self.dir / "bad.json"
        for text in (json.dumps({"format": "other"}), "null", "[]",
                     json.dumps({"format": compose.MANIFEST_FORMAT, "image": {"sha256": "sha256:abc", "size": True}}),
                     json.dumps({"format": compose.MANIFEST_FORMAT, "image": {"sha256": "sha256:abc", "size": -1}})):
            bad.write_text(text)
            with self.assertRaisesRegex(compose.ComposeError, "not a malum-install image manifest"):
                compose.load_manifest(bad)

    def test_obtain_from_a_gz_and_a_file_url(self) -> None:
        packed = self.dir / "base.img.gz"
        with self.base.open("rb") as src, gzip.open(packed, "wb", compresslevel=1) as dst:
            dst.write(src.read())
        cache = self.dir / "cache"
        path, m = compose.obtain(str(packed), str(compose.manifest_path(self.base)), cache)
        self.assertEqual(path, cache / "base/base.img")
        self.assertEqual(path.read_bytes(), self.base.read_bytes())
        self.assertLess(os.stat(path).st_blocks * 512, self.info["size"])  # holes stayed holes
        compose.check_base(path, m)
        url_cache = self.dir / "cache2"
        path2, _ = compose.obtain(self.base.as_uri(), None, url_cache)
        self.assertEqual(path2.read_bytes(), self.base.read_bytes())

    def test_obtain_from_an_xz(self) -> None:
        import lzma
        packed = self.dir / "base.img.xz"
        with self.base.open("rb") as src, lzma.open(packed, "wb", preset=0) as dst:
            dst.write(src.read())
        cache = self.dir / "xzcache"
        path, m = compose.obtain(str(packed), str(compose.manifest_path(self.base)), cache)
        self.assertEqual(path, cache / "base/base.img")
        self.assertEqual(path.read_bytes(), self.base.read_bytes())
        compose.check_base(path, m)

    def test_obtain_a_packed_base_over_http(self) -> None:
        import functools
        import http.server
        import threading
        serve = self.dir / "serve"
        serve.mkdir()
        with self.base.open("rb") as src, gzip.open(serve / "base.img.gz", "wb", compresslevel=1) as dst:
            dst.write(src.read())
        (serve / "base.img.json").write_bytes(compose.manifest_path(self.base).read_bytes())
        handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(serve))
        handler.log_message = lambda *a: None
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        url = f"http://127.0.0.1:{server.server_address[1]}/base.img.gz"
        cache = self.dir / "httpcache"
        path, m = compose.obtain(url, None, cache)  # manifest found next to the image
        self.assertEqual(path, cache / "base/base.img")
        self.assertEqual(path.read_bytes(), self.base.read_bytes())
        self.assertFalse((cache / "base/base.img.gz").exists())  # the packed download is dropped
        compose.check_base(path, m)
        (serve / "base.img.gz").unlink()
        again, _ = compose.obtain(url, None, cache)  # stamped: no second download
        self.assertEqual(again, path)


def stopped_clock():
    """BOOT's files carry the time of day, so two images made to be compared need one clock."""
    return mock.patch.object(compose.fat32.time, "time", lambda: 1.8e9)


class TestCompose(Base):
    def compose(self, size: int = 96 * MIB, keep: bool = False, receipt: dict | None = None) -> tuple:
        out = self.dir / f"out-{size}-{keep}.img"
        r = dict(receipt or {})
        result = compose.compose(self.base, out, size, fx.BOOT_FILES, r, keep)
        return out, result, r

    def test_relocates_isc_and_names_the_new_partition(self) -> None:
        out, result, receipt = self.compose()
        with out.open("rb") as f:
            parts = gpt.partitions(f)
            boot = fat32.read_files(f, parts[0]["first_lba"] * 512)
        base_parts = self.info["parts"]
        self.assertEqual([p["type"] for p in parts], [fx.EFI_TYPE, fx.APFS_TYPE, fx.ISC_TYPE])
        self.assertEqual(parts[1]["first_lba"], base_parts[1]["first_lba"])
        self.assertEqual(parts[2]["last_lba"] - parts[2]["first_lba"], base_parts[2]["last_lba"] -
                         base_parts[2]["first_lba"])
        self.assertGreater(parts[2]["first_lba"], base_parts[2]["first_lba"])
        self.assertEqual(parts[2]["first_lba"] % 2048, 0)
        self.assertNotIn(parts[1]["guid"], {p["guid"] for p in base_parts})
        self.assertEqual(boot["cmdline.txt"].decode(), f"root=PARTUUID={parts[1]['guid']}\n")
        self.assertEqual(result["root_partuuid"], parts[1]["guid"])
        self.assertEqual(receipt["layout"]["root_partuuid"], parts[1]["guid"])
        self.assertEqual(json.loads(boot["malum-install.json"])["boot_files"]["cmdline.txt"],
                         result["boot_files"]["cmdline.txt"])
        for name, data in fx.BOOT_FILES.items():
            self.assertEqual(boot[name], data)
        self.assertEqual(boot[".metadata_never_index"], b"")
        # APFS bytes moved unchanged, the iSC to its new place with its xART role.
        with out.open("rb") as f:
            f.seek(self.info["payload_at"])
            self.assertEqual(f.read(len(self.info["payload"])), self.info["payload"])
        isc = parts[2]
        roles = apfs_xart.volume_roles(out, isc["first_lba"] * 512, (isc["last_lba"] - isc["first_lba"] + 1) * 512)
        self.assertEqual(roles["xART"], [apfs_xart.XART_ROLE])
        self.assertLess(os.stat(out).st_blocks * 512, 70 * MIB)  # sparse

    def test_short_writes_leave_no_holes(self) -> None:
        real = os.pwrite

        def short(fd, data, offset):
            return real(fd, data[: max(1, len(data) // 2)], offset)

        with mock.patch.object(compose.os, "pwrite", short):
            out = self.compose()[0]
        with out.open("rb") as f:
            f.seek(self.info["payload_at"])
            self.assertEqual(f.read(len(self.info["payload"])), self.info["payload"])

    def test_two_drives_get_different_guids_unless_kept(self) -> None:
        a = self.compose(96 * MIB)[1]
        b = self.compose(100 * MIB)[1]
        self.assertNotEqual(a["root_partuuid"], b["root_partuuid"])
        kept = self.compose(96 * MIB, keep=True)[1]
        self.assertEqual(kept["root_partuuid"], self.info["parts"][1]["guid"])

    def test_same_size_target_works_and_smaller_is_refused(self) -> None:
        self.compose(self.info["size"])
        with self.assertRaises(compose.ComposeError) as caught:
            self.compose(self.info["size"] - MIB)
        self.assertEqual(caught.exception.code, 10)

    def test_drive_write_plan_covers_the_composed_layout(self) -> None:
        out, _, _ = self.compose()
        ranges = drv.plan(out)
        with out.open("rb") as f:
            parts = gpt.partitions(f)
        covered = lambda a, b: any(s <= a and b <= e for s, e in ranges)  # noqa: E731
        self.assertTrue(covered(0, 34 * 512))
        self.assertTrue(covered(parts[0]["first_lba"] * 512, (parts[0]["last_lba"] + 1) * 512))
        self.assertTrue(covered(parts[2]["first_lba"] * 512, parts[2]["first_lba"] * 512 + MIB))
        self.assertTrue(covered(96 * MIB - 33 * 512, 96 * MIB))

    def test_reusable_only_for_the_same_inputs(self) -> None:
        out, _, receipt = self.compose()
        inputs = {"mode": "compose", "base": self.manifest["image"]["sha256"]}
        compose.write_manifest(out, receipt, inputs)
        self.assertIsNotNone(compose.reusable(out, inputs))
        self.assertIsNone(compose.reusable(out, dict(inputs, base="sha256:other")))
        with out.open("r+b") as f:
            f.seek(0)
            f.write(f.read(1))
        os.utime(out, ns=(5, 5))
        self.assertIsNone(compose.reusable(out, inputs))

    def pack(self) -> Path:
        packed = self.dir / "base.img.gz"
        packed.write_bytes(gzip.compress(self.base.read_bytes(), 1))
        return packed

    def test_the_hash_taken_while_writing_is_the_files(self) -> None:
        for size in (self.info["size"], 96 * MIB, 101 * MIB + 512):
            out = self.dir / f"hashed-{size}.img"
            result = compose.compose(self.base, out, size, fx.BOOT_FILES, {}, hashed=True)
            self.assertEqual(result["sha256"], "sha256:" + hashlib.sha256(out.read_bytes()).hexdigest())

    @stopped_clock()
    def test_from_a_packed_base_gives_the_same_image(self) -> None:
        plain, direct = self.dir / "plain.img", self.dir / "direct.img"
        a = compose.compose(self.base, plain, 96 * MIB, fx.BOOT_FILES, {}, keep_guids=True, hashed=True)
        b = compose.compose_packed(self.pack(), self.manifest, direct, 96 * MIB, fx.BOOT_FILES, {}, keep_guids=True)
        self.assertEqual(a, b)
        self.assertEqual(plain.read_bytes(), direct.read_bytes())
        self.assertLess(os.stat(direct).st_blocks * 512, 70 * MIB)  # sparse

    def test_a_changed_or_cut_packed_base_is_an_error(self) -> None:
        packed = self.pack()
        wrong = json.loads(json.dumps(self.manifest))
        wrong["image"]["sha256"] = "sha256:" + "0" * 64
        with self.assertRaisesRegex(compose.ComposeError, "SHA-256"):
            compose.compose_packed(packed, wrong, self.dir / "w.img", 96 * MIB, fx.BOOT_FILES)
        packed.write_bytes(packed.read_bytes()[:-1000])
        with self.assertRaisesRegex(compose.ComposeError, "damaged"):
            compose.compose_packed(packed, self.manifest, self.dir / "c.img", 96 * MIB, fx.BOOT_FILES)

    def test_a_failing_seek_is_not_taken_for_the_end_of_the_data(self) -> None:
        def broken(fd: int, pos: int, how: int) -> int:
            raise OSError(errno.EIO, "I/O error")

        with self.base.open("rb") as f:
            for find in (lambda: compose.allocated(self.base, 0, 4096),
                         lambda: list(compose._extents(f.fileno(), 0, 4096, mock.Mock()))):
                with mock.patch("os.lseek", broken), self.assertRaisesRegex(OSError, "I/O error"):
                    find()

    def test_a_full_disk_while_unpacking_leaves_nothing_behind(self) -> None:
        packed, cache = self.pack(), self.dir / "cache"

        def full(src: Path, dst: Path, size: int) -> None:
            dst.write_bytes(b"half")
            raise OSError(errno.ENOSPC, "No space left on device")

        with mock.patch.object(compose, "decompress", full), self.assertRaisesRegex(OSError, "No space"):
            compose.obtain(str(packed), str(compose.manifest_path(self.base)), cache)
        self.assertEqual(list((cache / "base").iterdir()), [])

    def test_boot_files_must_not_bring_cmdline(self) -> None:
        with self.assertRaises(compose.ComposeError):
            compose.boot_partition_files(dict(fx.BOOT_FILES, **{"cmdline.txt": b"x"}), "0" * 32, None)

    def test_boot_gets_no_nvram_store(self) -> None:
        """With the file there, the kext writes to BOOT. Saving has not run on a Pi yet, so it is asked for."""
        files = compose.boot_partition_files(dict(fx.BOOT_FILES), "0" * 32, {})
        self.assertNotIn("PI5NVRAM.BIN", files)


if __name__ == "__main__":
    unittest.main()
