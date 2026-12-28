"""Decrypt an Apple AEA archive (profile 1) as a stream that can be stopped and continued.

An archive is a chain of clusters: the header authenticates the first cluster, and each cluster the next one. A
Cursor is one link of that chain, so a run that was interrupted can go on at the last cluster it finished without
trusting anything it hasn't checked: a cluster that doesn't belong there fails its MAC.

AES comes from OpenSSL's libcrypto, which Python's own ssl module already needs, or else from the cryptography package.
"""
from __future__ import annotations

import ctypes
import ctypes.util
import hashlib
import hmac
import struct
import sys
import zlib
from typing import NamedTuple

from lzfse_decoder import LzfseDecoder

CHECKSUM_BYTES = {0: 0, 1: 8, 2: 32}  # none, murmur, SHA-256
MURMUR, SHA256 = 1, 2


class AeaError(ValueError):
    pass


class Cursor(NamedTuple):
    """Where the next cluster starts, and the MAC it must have."""
    cluster: int
    archive_offset: int
    offset: int  # in the decrypted data
    mac: str


def hkdf_extract(salt: bytes, key: bytes) -> bytes:
    """HKDF-SHA256 (RFC 5869)."""
    return hmac.digest(salt or bytes(32), key, "sha256")


def hkdf_expand(prk: bytes, info: bytes, length: int) -> bytes:
    out, block, i = b"", b"", 1
    while len(out) < length:
        block = hmac.digest(prk, block + info + bytes([i]), "sha256")
        out, i = out + block, i + 1
    return out[:length]


def hkdf(key: bytes, salt: bytes, info: bytes, length: int) -> bytes:
    return hkdf_expand(hkdf_extract(salt, key), info, length)


def _mac(key: bytes, data: bytes, salt: bytes = b"") -> bytes:
    mac = hmac.new(key, salt, hashlib.sha256)
    mac.update(data)
    mac.update(struct.pack("<Q", len(salt)))
    return mac.digest()


def _libcrypto():
    if sys.platform == "darwin":  # macOS ends a process that loads its libcrypto without a version
        return None
    name = ctypes.util.find_library("crypto")
    if not name:
        return None
    lib = ctypes.CDLL(name)
    try:
        lib.EVP_CIPHER_CTX_new.restype = lib.EVP_aes_256_ctr.restype = ctypes.c_void_p
        lib.EVP_CIPHER_CTX_free.argtypes = [ctypes.c_void_p]
        lib.EVP_CIPHER_CTX_free.restype = None
        lib.EVP_DecryptInit_ex.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_char_p,
                                           ctypes.c_char_p]
        lib.EVP_DecryptUpdate.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_int),
                                          ctypes.c_char_p, ctypes.c_int]
    except AttributeError:
        return None
    return lib


_LIBCRYPTO = _libcrypto()


def available() -> bool:
    """Whether this computer has an AES that aes_ctr() can use."""
    if _LIBCRYPTO is not None:
        return True
    try:
        import cryptography.hazmat.primitives.ciphers  # noqa: F401
    except ImportError:
        return False
    return True


def aes_ctr(key: bytes, iv: bytes, data: bytes) -> bytes:
    if len(key) != 32 or len(iv) != 16:
        raise AeaError("bad AES parameters")
    if _LIBCRYPTO is None:
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        return Cipher(algorithms.AES(key), modes.CTR(iv)).decryptor().update(data)
    out, done = ctypes.create_string_buffer(len(data) or 1), ctypes.c_int()
    context = _LIBCRYPTO.EVP_CIPHER_CTX_new()
    try:
        if not (context and _LIBCRYPTO.EVP_DecryptInit_ex(context, _LIBCRYPTO.EVP_aes_256_ctr(), None, key, iv) == 1 and
                _LIBCRYPTO.EVP_DecryptUpdate(context, out, ctypes.byref(done), data, len(data)) == 1 and
                done.value == len(data)):
            raise AeaError("OpenSSL couldn't decrypt")
    finally:
        _LIBCRYPTO.EVP_CIPHER_CTX_free(context)
    return out.raw[:len(data)]


def auth_data(head: bytes) -> bytes:
    """The authenticated plain data in front of an archive; it says where the key is."""
    if len(head) < 12:
        raise AeaError("not an AEA archive")
    magic, profile, length = struct.unpack_from("<4sII", head)
    if magic != b"AEA1" or profile & 0xFFFFFF != 1:
        raise AeaError("not an AEA profile 1 archive")
    if len(head) < 12 + length + 144:
        raise AeaError("the AEA header is cut off")
    return head[12:12 + length]


class Archive:
    """head is the start of the archive (up to the first cluster at least), key its symmetric key."""

    def __init__(self, head: bytes, key: bytes, archive_size: int) -> None:
        auth = auth_data(head)
        at = 12 + len(auth)
        salt, root_mac, root, first = (head[at + a:at + b] for a, b in ((0, 32), (32, 64), (64, 112), (112, 144)))
        self.key = hkdf(key, salt, b"AEA_AMK" + head[4:8], 32)
        header_key = hkdf(self.key, b"", b"AEA_RHEK", 80)
        if not hmac.compare_digest(_mac(header_key[:32], root, first + auth), root_mac):
            raise AeaError("the AEA header doesn't match its key")
        (self.size, packed, self.segment, self.segments, compression,
         self.checksum) = struct.unpack_from("<QQIIBB", aes_ctr(header_key[32:64], header_key[64:], root))
        if packed != archive_size:
            raise AeaError(f"the archive has {archive_size} bytes, its header says {packed}")
        self.compression = chr(compression)
        if self.compression not in "-ez" or self.checksum not in CHECKSUM_BYTES or not (
                0 < self.segment <= 1 << 26 and 0 < self.segments <= 1 << 16):
            raise AeaError(f"unsupported AEA layout ({self.compression!r}, checksum {self.checksum}, "
                           f"{self.segments} segments of {self.segment})")
        self.lzfse = LzfseDecoder() if self.compression == "e" else None
        self.start = Cursor(0, at + 144, 0, first.hex())

    def clusters(self, read, cursor: Cursor | None = None):
        """(offset, data, Cursor or None) of each segment from cursor on, or from the start.

        read(count) returns the archive's next count bytes, from cursor.archive_offset on. Nothing is given out
        before its MAC was right. Only the last segment of a cluster comes with a Cursor: a later run can go on
        there."""
        cursor = cursor or self.start
        entry = 8 + CHECKSUM_BYTES[self.checksum]
        while cursor.offset < self.size:
            key = hkdf(self.key, b"", b"AEA_CK" + struct.pack("<I", cursor.cluster), 32)
            header_key = hkdf(key, b"", b"AEA_CHEK", 80)
            head = self._take(read, (entry + 32) * self.segments + 32)
            table, macs = head[:entry * self.segments], head[entry * self.segments:]
            if not hmac.compare_digest(_mac(header_key[:32], table, macs), bytes.fromhex(cursor.mac)):
                raise AeaError(f"cluster {cursor.cluster} failed its check")
            table = aes_ctr(header_key[32:64], header_key[64:], table)
            segment_key = hkdf_extract(b"", key)
            sizes = [(i, *struct.unpack_from("<II", table, i * entry)) for i in range(self.segments)]
            sizes = [(i, size, packed) for i, size, packed in sizes if size]
            if not sizes or sum(size for _, size, _ in sizes) > self.size - cursor.offset or any(
                    size > self.segment or packed > size for _, size, packed in sizes):
                raise AeaError(f"cluster {cursor.cluster} has impossible sizes")
            offset, cluster = cursor.offset, cursor.cluster
            cursor = Cursor(cluster + 1, cursor.archive_offset + len(head) + sum(packed for _, _, packed in sizes),
                            offset + sum(size for _, size, _ in sizes), macs[:32].hex())
            for i, size, packed in sizes:
                data = self._segment(hkdf_expand(segment_key, b"AEA_SK" + struct.pack("<I", i), 80),
                                     self._take(read, packed), macs[32 + 32 * i:64 + 32 * i], size,
                                     table[i * entry + 8:(i + 1) * entry])
                yield offset, data, cursor if i == sizes[-1][0] else None
                offset += size

    @staticmethod
    def _take(read, count: int) -> bytes:
        data = read(count)
        if len(data) != count:
            raise AeaError("the archive is cut off")
        return data

    def _segment(self, key: bytes, packed: bytes, mac: bytes, size: int, checksum: bytes) -> bytes:
        if not hmac.compare_digest(_mac(key[:32], packed), mac):
            raise AeaError("a segment failed its check")
        data = aes_ctr(key[32:64], key[64:], packed)
        if len(packed) != size:
            if self.compression == "e":
                data = self.lzfse.decode(data, size)
            elif self.compression == "z":
                data = zlib.decompress(data)
        if len(data) != size or self.checksum == SHA256 and hashlib.sha256(data).digest() != checksum:
            raise AeaError("a segment doesn't have the contents it should")
        return data
