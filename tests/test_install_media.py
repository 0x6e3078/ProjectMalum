#!/usr/bin/env python3
"""Tests for malum-xlate/install_media.py. No network; the openssl CLI must be on PATH."""
from __future__ import annotations

import hashlib
import io
import json
import os
import plistlib
import shutil
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "malum-xlate"))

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

    def test_fcs_url_must_be_https(self) -> None:
        with self.assertRaises(ValueError):
            media.wkms.fetch_fcs_key("http://example.invalid/key.pem")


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
        self.assertFalse(media.verified(self.path, self.digest, "file"))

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
