#!/usr/bin/env python3
"""malum_pack.unwrap_trustcache: raw and IM4P-wrapped TrustCache files, as boot_vma2_qemu.py also uses it."""
from __future__ import annotations

import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
from malum_pack import unwrap_trustcache  # noqa: E402


def _der(tag: int, value: bytes) -> bytes:
    n = len(value)
    if n < 0x80:
        return bytes([tag, n]) + value
    length = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([tag, 0x80 | len(length)]) + length + value


def _im4p(payload: bytes) -> bytes:
    body = _der(0x16, b"IM4P") + _der(0x16, b"trst") + _der(0x16, b"1") + _der(0x04, payload)
    return _der(0x30, body)


def _tc_v2(entries: int) -> bytes:
    return struct.pack("<I", 2) + bytes(16) + struct.pack("<I", entries) + bytes(24 * entries)


class UnwrapTrustCacheTest(unittest.TestCase):
    def test_raw_payload_is_returned_unchanged(self):
        raw = _tc_v2(3)
        self.assertEqual(unwrap_trustcache(raw), raw)

    def test_im4p_short_length(self):
        raw = _tc_v2(1)
        self.assertEqual(unwrap_trustcache(_im4p(raw)), raw)

    def test_im4p_long_form_length(self):
        raw = _tc_v2(1000)  # 24,024 B payload: multi-byte DER lengths at both levels
        self.assertEqual(unwrap_trustcache(_im4p(raw)), raw)

    def test_non_im4p_der_is_rejected(self):
        body = _der(0x16, b"IMG4") + _der(0x16, b"trst") + _der(0x16, b"1") + _der(0x04, _tc_v2(1))
        with self.assertRaises(AssertionError):
            unwrap_trustcache(_der(0x30, body))


if __name__ == "__main__":
    unittest.main()
