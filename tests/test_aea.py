#!/usr/bin/env python3
"""aea.py and ipsw_stream.py with archives made here and a server that hangs up."""
from __future__ import annotations

import contextlib
import hashlib
import io
import os
import struct
import sys
import tempfile
import unittest
import zipfile
import zlib
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import aea  # noqa: E402
import install_events as events  # noqa: E402
import install_media as media  # noqa: E402
import ipsw_stream as stream  # noqa: E402

KEY, SALT, AUTH = bytes(range(32)), bytes(range(32, 64)), b"auth data"
SEGMENT, SEGMENTS = 4096, 4
DATA = b"".join(hashlib.sha256(bytes([i % 256, i // 256])).digest() for i in range(500)) + b"\xab" * 50_000  # 66,000 bytes


def archive(data: bytes = DATA, compression: str = "z") -> bytes:
    """An AEA profile 1 archive; the reverse of what aea.py does (AES-CTR is its own reverse)."""
    main = aea.hkdf(KEY, SALT, b"AEA_AMK" + struct.pack("<I", 1), 32)
    chunks = [data[i:i + SEGMENT] for i in range(0, len(data), SEGMENT)]
    clusters = [chunks[i:i + SEGMENTS] for i in range(0, len(chunks), SEGMENTS)]
    out, following = b"", os.urandom(32)  # the last cluster points at nothing
    for number, cluster in reversed(list(enumerate(clusters))):
        key = aea.hkdf(main, b"", b"AEA_CK" + struct.pack("<I", number), 32)
        header_key = aea.hkdf(key, b"", b"AEA_CHEK", 80)
        table, macs, body = b"", following, b""
        for i in range(SEGMENTS):
            chunk = cluster[i] if i < len(cluster) else b""
            segment_key = aea.hkdf(key, b"", b"AEA_SK" + struct.pack("<I", i), 80)
            packed = zlib.compress(chunk) if compression == "z" else chunk
            packed = packed if len(packed) < len(chunk) else chunk
            packed = aea.aes_ctr(segment_key[32:64], segment_key[64:], packed)
            table += struct.pack("<II", len(chunk), len(packed)) + hashlib.sha256(chunk).digest()
            macs += aea._mac(segment_key[:32], packed)
            body += packed
        table = aea.aes_ctr(header_key[32:64], header_key[64:], table)
        following = aea._mac(header_key[:32], table, macs)
        out = table + macs + body + out
    header_key = aea.hkdf(main, b"", b"AEA_RHEK", 80)
    size = 12 + len(AUTH) + 144 + len(out)
    root = struct.pack("<QQIIBB", len(data), size, SEGMENT, SEGMENTS, ord(compression), aea.SHA256).ljust(48, b"\0")
    root = aea.aes_ctr(header_key[32:64], header_key[64:], root)
    return (struct.pack("<4sII", b"AEA1", 1, len(AUTH)) + AUTH + SALT + aea._mac(header_key[:32], root, following + AUTH) +
            root + following + out)


def unpack(packed: bytes, cursor=None) -> tuple:
    a = aea.Archive(packed, KEY, len(packed))
    source = io.BytesIO(packed)
    source.seek((cursor or a.start).archive_offset)
    parts, cursors = [], []
    for offset, data, finished in a.clusters(source.read, cursor):
        parts.append((offset, data))
        cursors += [finished] if finished else []
    return parts, cursors


class AeaTest(unittest.TestCase):
    def test_hkdf_rfc_5869(self):
        self.assertEqual(aea.hkdf(b"\x0b" * 22, bytes(range(13)), bytes(range(0xF0, 0xFA)), 42).hex(),
                         "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865")

    def test_aes_ctr_sp800_38a(self):
        key = bytes.fromhex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4")
        iv = bytes.fromhex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff")
        plain = bytes.fromhex("6bc1bee22e409f96e93d7e117393172a")
        self.assertEqual(aea.aes_ctr(key, iv, plain).hex(), "601ec313775789a5b7a7f504bbf3d228")
        with contextlib.suppress(ImportError):
            import cryptography  # noqa: F401
            with mock.patch.object(aea, "_LIBCRYPTO", None):
                self.assertEqual(aea.aes_ctr(key, iv, plain).hex(), "601ec313775789a5b7a7f504bbf3d228")

    def test_whole_archive_in_order(self):
        for compression in "z-":
            parts, cursors = unpack(archive(compression=compression))
            self.assertEqual(b"".join(data for _, data in parts), DATA)
            self.assertEqual([offset for offset, _ in parts], list(range(0, len(DATA), SEGMENT)))
            self.assertEqual(cursors[-1].offset, len(DATA))
            self.assertEqual(len(cursors), -(-len(DATA) // (SEGMENT * SEGMENTS)))

    def test_goes_on_at_every_cursor(self):
        packed = archive()
        for cursor in unpack(packed)[1]:
            parts, _ = unpack(packed, aea.Cursor(*list(cursor)))
            self.assertEqual(b"".join(data for _, data in parts), DATA[cursor.offset:])

    def test_a_cursor_of_another_place_is_refused(self):
        packed = archive()
        first, second = unpack(packed)[1][:2]
        with self.assertRaisesRegex(aea.AeaError, "failed its check"):
            unpack(packed, second._replace(mac=first.mac))
        with self.assertRaisesRegex(aea.AeaError, "failed its check"):
            unpack(packed, second._replace(cluster=1, offset=first.offset))

    def test_every_changed_byte_is_noticed(self):
        packed = archive(DATA[:20_000] + bytes(20_000))
        for at in list(range(0, 180, 7)) + list(range(180, len(packed), 997)) + [len(packed) - 1]:
            changed = bytearray(packed)
            changed[at] ^= 0x10
            with self.assertRaises(aea.AeaError, msg=str(at)):
                unpack(bytes(changed))

    def test_cut_off(self):
        packed = archive()
        with self.assertRaisesRegex(aea.AeaError, "header says"):
            unpack(packed[:-1])
        a, source = aea.Archive(packed, KEY, len(packed)), io.BytesIO(packed[:-1])
        source.seek(a.start.archive_offset)
        with self.assertRaisesRegex(aea.AeaError, "cut off"):
            list(a.clusters(source.read))
        with self.assertRaises(aea.AeaError):
            aea.Archive(packed[:100], KEY, len(packed))

    def test_wrong_key(self):
        packed = archive()
        with self.assertRaisesRegex(aea.AeaError, "doesn't match its key"):
            aea.Archive(packed, bytes(32), len(packed))


class Server:
    """urlopen for one file. drops: how many bytes each answer gives before the connection breaks."""

    def __init__(self, data: bytes, drops: list = (), status: int = 206) -> None:
        self.data, self.drops, self.status, self.starts = data, list(drops), status, []

    def __call__(self, request, timeout):
        start = int(request.get_header("Range")[6:-1])
        self.starts.append(start)
        drop = self.drops.pop(0) if self.drops else None
        if isinstance(drop, Exception):
            raise drop
        body = io.BytesIO(self.data[start:] if drop is None else self.data[start:start + drop])
        body.status = self.status
        body.headers = {"Content-Range": f"bytes {start}-{len(self.data) - 1}/{len(self.data)}"}
        return body


class RemoteTest(unittest.TestCase):
    def setUp(self):
        self.addCleanup(events.set_reporter, events.CURRENT)
        events.set_reporter(events.Reporter(out=io.StringIO(), err=io.StringIO()))

    def remote(self, server: Server, **options) -> stream.Remote:
        self.pauses = []
        return stream.Remote("https://x/y", len(server.data), urlopen=server, sleep=self.pauses.append, **options)

    def test_reads_on_after_lost_connections(self):
        server = Server(DATA, [1000, OSError("no route"), 0, 5000])
        self.assertEqual(io.BufferedReader(self.remote(server), 700).read(), DATA)
        self.assertEqual(server.starts, [0, 1000, 1000, 1000, 6000])
        self.assertEqual(self.pauses, [1, 2, 4, 1])

    def test_one_request_while_reading_on(self):
        server = Server(DATA)
        remote = self.remote(server)
        for at in (0, 100, 200, 5000, 5100):
            remote.seek(at)
            self.assertEqual(remote.read(100), DATA[at:at + 100])
        self.assertEqual(server.starts, [0, 5000])

    def test_gives_up_when_nothing_comes_any_more(self):
        remote = self.remote(Server(DATA, [OSError("down")] * 9), patience=-1)
        with self.assertRaisesRegex(media.MediaError, "Run the same command to resume"):
            remote.read(10)

    def test_refuses_a_whole_file_or_another_size(self):
        with self.assertRaisesRegex(media.MediaError, "isn't the file"):
            self.remote(Server(DATA, status=200)).read(10)
        remote = self.remote(Server(DATA))
        remote.size += 1
        with self.assertRaisesRegex(media.MediaError, "isn't the file"):
            remote.read(10)


class ImageTest(unittest.TestCase):
    """write_image() with an IPSW made here."""

    def setUp(self):
        self.addCleanup(events.set_reporter, events.CURRENT)
        events.set_reporter(events.Reporter(out=io.StringIO(), err=io.StringIO()))
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)
        self.packed = archive()
        raw = io.BytesIO()
        with zipfile.ZipFile(raw, "w") as z:
            z.writestr("BuildManifest.plist", b"manifest")
            z.writestr("os.aea", self.packed)
            z.writestr("app.dmg", b"app" * 1000, zipfile.ZIP_DEFLATED)
        self.ipsw_bytes = raw.getvalue()
        self.manifest = {"OS": {"Info": {"Path": "os.aea"}, "Digest": b""},
                         "App": {"Info": {"Path": "app.dmg"}, "Digest": hashlib.sha384(b"app" * 1000).digest()}}
        for patch in (mock.patch.object(media, "manifest_identity", lambda _: self.manifest),
                      mock.patch.object(media, "aea_key", lambda _: KEY),
                      mock.patch.dict(media.IMAGES, {"OS": ("os.dmg", "sha256:" + hashlib.sha256(DATA).hexdigest()),
                                                     "App": ("app.dmg", None)})):
            patch.start()
            self.addCleanup(patch.stop)
        self.target = (self.dir / "target").open("wb+", buffering=0)
        self.addCleanup(self.target.close)
        self.target.write(b"\xee" * 100_000)

    def ipsw(self, *drops, patience: float = 900) -> stream.Ipsw:
        self.server = Server(self.ipsw_bytes, drops)
        found = stream.Ipsw(remote=stream.Remote("https://x/y", len(self.ipsw_bytes), patience, self.server,
                                                 lambda _: None))
        self.addCleanup(found.raw.close)
        return found

    def resume(self, target: str = "drive 1") -> stream.Resume:
        return stream.Resume(self.dir / "resume", target)

    def content(self) -> bytes:
        return os.pread(self.target.fileno(), len(DATA), 512)

    def test_writes_exactly_there(self):
        stream.write_image(self.ipsw(), "OS", self.target.fileno(), 512, self.resume())
        self.assertEqual(self.content(), DATA)
        self.assertEqual(os.pread(self.target.fileno(), 512, 0), b"\xee" * 512)
        self.assertEqual(os.pread(self.target.fileno(), 512, 512 + len(DATA)), b"\xee" * 512)
        self.assertEqual(stream.image_size(self.ipsw(), "OS"), len(DATA))

    def interrupted(self) -> list:
        """A run that ends in the middle of the third cluster."""
        ipsw, resume = self.ipsw(), self.resume()
        cut = unpack(self.packed)[1][1].archive_offset + 100
        reader = ipsw.reader

        def failing(key, start):
            read, position = reader(key, start), start

            def limited(count):
                nonlocal position
                position += count
                if start and position > cut:
                    raise media.MediaError("the network is gone")
                return read(count)
            return limited

        with mock.patch.object(ipsw, "reader", failing), self.assertRaisesRegex(media.MediaError, "network is gone"):
            stream.write_image(ipsw, "OS", self.target.fileno(), 512, resume)
        return self.resume().get("OS")

    def test_goes_on_after_an_interruption(self):
        cursor = self.interrupted()
        self.assertEqual(cursor, list(unpack(self.packed)[1][1]))
        ipsw = self.ipsw()
        with mock.patch.object(ipsw, "reader", wraps=ipsw.reader) as reader:
            stream.write_image(ipsw, "OS", self.target.fileno(), 512, self.resume())
        self.assertEqual(reader.call_args.args, ("OS", cursor[1]))
        self.assertEqual(self.content(), DATA)

    def test_starts_over_on_another_drive_and_on_a_damaged_note(self):
        self.interrupted()
        self.assertIsNone(self.resume("drive 2").get("OS"))
        (self.dir / "resume").write_text("{\"target\": ")
        self.assertIsNone(self.resume().get("OS"))

    def test_a_drive_changed_in_between_is_written_again(self):
        self.interrupted()
        os.pwrite(self.target.fileno(), b"another system", 600)
        stream.write_image(self.ipsw(), "OS", self.target.fileno(), 512, self.resume())
        self.assertEqual(self.content(), DATA)

    def test_a_drive_that_forgets_is_reported(self):
        real = os.pread

        def faulty(fd, count, offset):
            data = real(fd, count, offset)
            return b"\0" + data[1:]

        ipsw, resume = self.ipsw(), self.resume()
        with mock.patch.object(stream.os, "pread", faulty), self.assertRaises(media.MediaError) as caught:
            stream.write_image(ipsw, "OS", self.target.fileno(), 512, resume)
        self.assertEqual(caught.exception.code, events.WRITE)
        self.assertIsNone(self.resume().get("OS"))

    def test_a_write_error_ends_the_run(self):
        with mock.patch.object(stream, "write_all", side_effect=OSError("I/O error")), \
                self.assertRaisesRegex(media.MediaError, "writing failed: I/O error"):
            stream.write_image(self.ipsw(), "OS", self.target.fileno(), 512, self.resume())

    def test_compressed_part(self):
        stream.write_image(self.ipsw(), "App", self.target.fileno(), 0, self.resume())
        self.assertEqual(os.pread(self.target.fileno(), 3000, 0), b"app" * 1000)
        self.manifest["App"]["Digest"] = bytes(48)
        with self.assertRaisesRegex(media.MediaError, "doesn't match its manifest"):
            stream.write_image(self.ipsw(), "App", self.target.fileno(), 0, self.resume())
        with self.assertRaisesRegex(media.MediaError, "is compressed"):
            self.ipsw().reader("App", 0)


if __name__ == "__main__":
    unittest.main()
