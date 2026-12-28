#!/usr/bin/env python3
"""AppleFairplayTextCrypter::start stub in core/kernel/inject_el1_shim.py: checked, idempotent on reinject."""
from __future__ import annotations

import struct
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import inject_el1_shim as m  # noqa: E402

VA = m.TEXT_CRYPTER_START_VA


def image() -> bytearray:
    """Synthetic kernelcache holding the 26B131 prologue and the 30 s timeout at +0x3c."""
    kc = bytearray(m.off(VA) + 0x100)
    struct.pack_into("<3I", kc, m.off(VA), *m.TEXT_CRYPTER_START_ORIG)
    struct.pack_into("<I", kc, m.off(VA + m.TEXT_CRYPTER_TIMEOUT_OFF), m.TEXT_CRYPTER_TIMEOUT_ORIG)
    return kc


class TestTextCrypterStub(unittest.TestCase):
    def test_constants_match_26b131(self) -> None:
        # Verified against kernelcache.release.vma2 26B131: the fileset symbol
        # __ZN24AppleFairplayTextCrypter5startEP9IOService resolves here.
        self.assertEqual(VA, 0xFFFFFE000966EEA0)
        self.assertEqual(m.off(VA), 0x266AEA0)

    def test_patches_return_false_and_keeps_bti(self) -> None:
        kc = image()
        before = bytes(kc)
        self.assertTrue(m.ensure_text_crypter_stub(kc))
        self.assertEqual(struct.unpack_from("<3I", kc, m.off(VA)), (0xD503245F, 0x52800000, 0xD65F03C0))
        changed = [i for i in range(len(kc)) if kc[i] != before[i]]
        self.assertTrue(changed)
        self.assertTrue(all(m.off(VA) + 4 <= i < m.off(VA) + 12 for i in changed))

    def test_fresh_mode_rejects_already_patched(self) -> None:
        kc = image()
        m.ensure_text_crypter_stub(kc)
        with self.assertRaises(RuntimeError):
            m.ensure_text_crypter_stub(kc)

    def test_reinject_is_idempotent(self) -> None:
        kc = image()
        self.assertTrue(m.ensure_text_crypter_stub(kc, allow_already_patched=True))
        once = bytes(kc)
        self.assertFalse(m.ensure_text_crypter_stub(kc, allow_already_patched=True))
        self.assertEqual(bytes(kc), once)

    def test_rejects_other_function(self) -> None:
        for word_off, word in ((0, 0xD503201F), (8, 0xD10083FF), (m.TEXT_CRYPTER_TIMEOUT_OFF, 0x52800148)):
            kc = image()
            struct.pack_into("<I", kc, m.off(VA) + word_off, word)
            before = bytes(kc)
            with self.assertRaises(RuntimeError):
                m.ensure_text_crypter_stub(kc, allow_already_patched=True)
            self.assertEqual(bytes(kc), before)


if __name__ == "__main__":
    unittest.main()
