#!/usr/bin/env python3
"""Tests for boards/raspberry-pi-5/installer/install_media.py. No network; the openssl CLI must be on PATH."""
from __future__ import annotations

import hashlib
import io
import json
import os
import plistlib
import shutil
import sys
import tempfile
import threading
import unittest
import zipfile
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import install_media as media  # noqa: E402

try:
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    from cryptography.hazmat.primitives.serialization import Encoding, NoEncryption, PrivateFormat, PublicFormat
except ImportError:  # the reference checks need it; the installer itself does not
    AESGCM = None

HAVE_OPENSSL = shutil.which(media.OPENSSL) is not None


@unittest.skipUnless(AESGCM and HAVE_OPENSSL, "needs the cryptography package and the openssl CLI")
class TestKeyUnwrap(unittest.TestCase):
    def test_aes_gcm_open_matches_reference(self) -> None:
        key, nonce = os.urandom(32), os.urandom(12)
        for message in (os.urandom(32), b"x" * 5, os.urandom(47)):
            sealed = AESGCM(key).encrypt(nonce, message, b"")
            self.assertEqual(media.aes_gcm_open(key, nonce, sealed), message)
            tampered = bytearray(sealed)
            tampered[-1] ^= 1
            with self.assertRaisesRegex(media.MediaError, "did not authenticate"):
                media.aes_gcm_open(key, nonce, bytes(tampered))

    def test_hpke_unwrap_recovers_a_key_sealed_to_the_fcs_key(self) -> None:
        recipient = ec.generate_private_key(ec.SECP256R1())
        ephemeral = ec.generate_private_key(ec.SECP256R1())
        enc = ephemeral.public_key().public_bytes(Encoding.X962, PublicFormat.UncompressedPoint)
        pub = recipient.public_key().public_bytes(Encoding.X962, PublicFormat.UncompressedPoint)
        shared = ephemeral.exchange(ec.ECDH(), recipient.public_key())
        key, nonce = media.wkms.hpke_key_nonce(shared, enc, pub)
        secret = os.urandom(32)
        wrapped = AESGCM(key).encrypt(nonce, secret, b"")
        pem = recipient.private_bytes(Encoding.PEM, PrivateFormat.PKCS8, NoEncryption())
        self.assertEqual(media.hpke_unwrap(pem, enc, wrapped), secret)
        with self.assertRaises(media.MediaError):
            media.hpke_unwrap(pem, enc, wrapped[:-1] + bytes([wrapped[-1] ^ 1]))


class TestAeaHeader(unittest.TestCase):
    def test_rejects_other_profiles(self) -> None:
        with self.assertRaises(media.MediaError):
            media.aea_key(b"AEA1" + (2).to_bytes(4, "little") + (0).to_bytes(4, "little"))
        with self.assertRaises(media.MediaError):
            media.aea_key(b"XXXX" + bytes(8))
        with self.assertRaises(media.MediaError):
            media.aea_key(b"AEA1")

    def test_fcs_url_must_be_https(self) -> None:
        with self.assertRaises(ValueError):
            media.wkms.fetch_fcs_key("http://example.invalid/key.pem")


class TestDecrypt(unittest.TestCase):
    def test_a_full_disk_ends_the_run(self) -> None:
        real = media.subprocess.Popen
        out = mock.Mock()
        out.write.side_effect = OSError(28, "No space left on device")
        caught = []

        def run() -> None:
            try:
                media.decrypt(io.BytesIO(bytes(32 << 20)), 32 << 20, b"k", out, "image")
            except media.MediaError as error:
                caught.append(str(error))

        # cat stands in for /usr/bin/aea.
        with mock.patch.object(media.subprocess, "Popen", lambda cmd, **kw: real(["cat"], **kw)):
            thread = threading.Thread(target=run, daemon=True)
            thread.start()
            thread.join(30)
        self.assertFalse(thread.is_alive(), "decrypt() hung")
        self.assertIn("No space left", caught[0])


class TestVerified(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.path = Path(self.tmp.name) / "file.bin"
        self.path.write_bytes(b"payload")
        self.digest = "sha256:" + hashlib.sha256(b"payload").hexdigest()

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_hashes_once_then_trusts_the_stamp_until_the_file_changes(self) -> None:
        self.assertTrue(media.verified(self.path, self.digest, "file"))
        with mock.patch.object(media, "digest_stream", side_effect=AssertionError("rehashed")):
            self.assertTrue(media.verified(self.path, self.digest, "file"))
        self.path.write_bytes(b"PAYLOAD")
        # An equal-length rewrite can land in the same filesystem clock tick.
        os.utime(self.path, ns=(1, 1))
        self.assertFalse(media.stamped(self.path, self.digest))
        self.assertFalse(media.verified(self.path, self.digest, "file"))

    def test_a_damaged_stamp_means_not_cached(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            for name in media.DTBS:
                Path(tmp, name).write_bytes(b"dtb")
                Path(tmp, name + ".verified").write_text("{")
            self.assertFalse(media.dtbs_cached(Path(tmp)))

    def test_wrong_digest_and_symlink(self) -> None:
        self.assertFalse(media.verified(self.path, "sha256:" + "0" * 64, "file"))
        link = Path(self.tmp.name) / "link"
        link.symlink_to(self.path)
        self.assertFalse(media.verified(link, self.digest, "file"))

    def test_digest_stream_counts_bytes(self) -> None:
        with self.assertRaises(media.MediaError):
            media.digest_stream(io.BytesIO(b"abc"), 4, "x", "sha256")
        sink = bytearray()
        self.assertEqual(media.digest_stream(io.BytesIO(b"abc"), 3, "x", None, sink.extend), "")
        self.assertEqual(bytes(sink), b"abc")


class TestIpswChecks(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.cache = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_wrong_size_is_refused_without_hashing(self) -> None:
        path = self.cache / "x.ipsw"
        path.write_bytes(b"short")
        with self.assertRaisesRegex(media.MediaError, "is not the"):
            media.check_ipsw(path)

    def test_oversized_partial_download_is_refused(self) -> None:
        part = media.ipsw_path(self.cache).with_name(media.IPSW_NAME + ".part")
        part.parent.mkdir(parents=True)
        with part.open("wb") as f:
            f.truncate(media.IPSW_BYTES + 1)
        with self.assertRaisesRegex(media.MediaError, "not a partial download"):
            media.download_ipsw(self.cache)

    def test_a_damaged_download_does_not_stay_in_the_way(self) -> None:
        part = media.ipsw_path(self.cache).with_name(media.IPSW_NAME + ".part")
        part.parent.mkdir(parents=True)
        for size, kept in ((media.IPSW_BYTES - 1, True), (media.IPSW_BYTES, False)):
            with part.open("wb") as f:
                f.truncate(size)
            with mock.patch.object(media, "fetch"), mock.patch.object(media, "verified", return_value=False), \
                    mock.patch.object(media.shutil, "disk_usage", return_value=mock.Mock(free=10 ** 12)), \
                    self.assertRaisesRegex(media.MediaError, "Run the same command"):
                media.download_ipsw(self.cache)
            self.assertEqual(part.exists(), kept)

    def test_manifest_must_match_the_pin(self) -> None:
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w") as z:
            z.writestr("BuildManifest.plist", plistlib.dumps({"BuildIdentities": []}))
        with zipfile.ZipFile(buf) as z, self.assertRaisesRegex(media.MediaError, "pinned 26B131 manifest"):
            media.manifest_identity(z)

    def test_lock_allows_one_run_per_cache(self) -> None:
        with media.Lock(self.cache):
            with self.assertRaisesRegex(media.MediaError, "another malum-install"):
                with media.Lock(self.cache):
                    pass
        with media.Lock(self.cache):
            pass

    def test_stamp_format(self) -> None:
        path = self.cache / "f"
        path.write_bytes(b"1")
        media.mark_verified(path, "sha256:x")
        stamp = json.loads((self.cache / "f.verified").read_text())
        self.assertEqual(stamp["digest"], "sha256:x")
        self.assertEqual(stamp["size"], 1)


class TestCurl(unittest.TestCase):
    """The download on a Mac: curl is started again until the file is whole or the network stays away."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.part = Path(self.tmp.name) / "x.part"
        self.now, self.waits = 0.0, []
        for patch in (mock.patch.object(media.sys, "platform", "darwin"), mock.patch.object(media, "CURL", __file__),
                      mock.patch.object(media.time, "sleep", self.sleep),
                      mock.patch.object(media.time, "monotonic", lambda: self.now),
                      mock.patch.object(media.events, "CURRENT", mock.Mock())):
            patch.start()
            self.addCleanup(patch.stop)
        self.addCleanup(self.tmp.cleanup)

    def sleep(self, seconds: float) -> None:
        self.waits.append(seconds)
        self.now += seconds

    def fetch(self, *tries) -> int:
        """tries: (new bytes, exit code, HTTP status) of each start of curl; the last one repeats."""
        left, count = list(tries), 0

        def curl(url, part, total, label):
            nonlocal count
            count += 1
            new, code, status = left.pop(0) if len(left) > 1 else left[0]
            with part.open("ab") as f:
                f.write(b"x" * new)
            return code, status
        with mock.patch.object(media, "_curl", curl):
            media.fetch("https://example.invalid/x", self.part, 100, "Downloading")
        return count

    def test_goes_on_after_the_network_was_gone(self) -> None:
        self.assertEqual(self.fetch((40, 56, "206"), (0, 6, "000"), (0, 7, "000"), (30, 28, "206"), (30, 0, "206")), 5)
        self.assertEqual(self.part.stat().st_size, 100)
        self.assertEqual(self.waits, [1, 2, 4, 1])  # new bytes start the waits from the beginning

    def test_a_whole_file_needs_no_network(self) -> None:
        self.part.write_bytes(b"x" * 100)
        self.assertEqual(self.fetch((0, 6, "000")), 0)

    def test_gives_up_after_a_while(self) -> None:
        with self.assertRaisesRegex(media.MediaError, "no connection for 15 min.*Run the same command to resume"):
            self.fetch((40, 56, "206"), (0, 6, "000"))
        self.assertEqual(max(self.waits), 30)
        self.assertEqual(self.part.stat().st_size, 40)

    def test_an_answer_of_the_server_is_final(self) -> None:
        with self.assertRaisesRegex(media.MediaError, "HTTP 404"):
            self.fetch((0, 22, "404"))
        with self.assertRaisesRegex(media.MediaError, "HTTP 404"):  # what macOS's curl says over HTTP/2
            self.fetch((0, 56, "404"))
        with self.assertRaisesRegex(media.MediaError, "curl exit 23"):  # the disk is full
            self.fetch((10, 23, "206"))
        self.assertEqual(self.waits, [])
        self.assertEqual(self.fetch((0, 22, "503"), (90, 0, "206")), 2)
        self.part.unlink()
        self.assertEqual(self.fetch((0, 56, "503"), (100, 0, "200")), 2)

    def test_what_is_left_of_the_ipsw(self) -> None:
        cache = Path(self.tmp.name)
        self.assertEqual(media.ipsw_left(cache), media.IPSW_BYTES)
        final = media.ipsw_path(cache)
        final.parent.mkdir()
        part = final.with_name(final.name + ".part")
        part.write_bytes(b"x" * 1000)
        self.assertEqual(media.ipsw_left(cache), media.IPSW_BYTES - 1000)
        part.rename(final)
        self.assertEqual(media.ipsw_left(cache), 0)


class TestUrllibFetch(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.part = Path(self.tmp.name) / "x.part"
        self.addCleanup(self.tmp.cleanup)

    def _serve(self, responses: list):
        import http.server
        left = list(responses)

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def do_GET(self):
                status, length, body = left.pop(0) if len(left) > 1 else left[0]
                self.send_response(status)
                if length is not None:
                    self.send_header("Content-Length", str(length))
                self.end_headers()
                self.wfile.write(body)

        srv = http.server.HTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        return f"http://127.0.0.1:{srv.server_address[1]}/f"

    def test_resumes_after_truncated_response(self) -> None:
        url = self._serve([(200, 10, b"0123"), (206, 6, b"456789")])
        with mock.patch.object(media.time, "sleep", lambda _s: None):
            media._urllib_fetch(url, self.part, 10, "test", tries=3)
        self.assertEqual(self.part.read_bytes(), b"0123456789")

    def test_restarts_when_server_ignores_range_after_truncation(self) -> None:
        url = self._serve([(200, 10, b"0123"), (200, 10, b"0123456789")])
        with mock.patch.object(media.time, "sleep", lambda _s: None):
            media._urllib_fetch(url, self.part, 10, "test", tries=3)
        self.assertEqual(self.part.read_bytes(), b"0123456789")

    def test_raises_when_download_keeps_truncating(self) -> None:
        url = self._serve([(200, 10, b"0123"), (206, 6, b"")])
        with mock.patch.object(media.time, "sleep", lambda _s: None), \
                self.assertRaisesRegex(media.MediaError, "short download"):
            media._urllib_fetch(url, self.part, 10, "test", tries=3)
        self.assertEqual(self.part.stat().st_size, 4)


class TestPins(unittest.TestCase):
    def test_pins_are_well_formed(self) -> None:
        for _, digest in media.IMAGES.values():
            if digest:
                self.assertRegex(digest, r"^sha256:[0-9a-f]{64}$")
        self.assertRegex(media.IPSW_DIGEST, r"^sha256:[0-9a-f]{64}$")
        self.assertTrue(media.IPSW_URL.startswith("https://updates.cdn-apple.com/"))
        self.assertEqual(len(media.DTBS), 5)
        self.assertTrue(all(len(v) == 64 for v in media.DTBS.values()))


if __name__ == "__main__":
    unittest.main()
