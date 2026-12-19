#!/usr/bin/env python3
"""Cortex-A76 cache-maintenance hooks in malum-xlate/inject_el1_shim.py (a76_cache.S)."""
from __future__ import annotations

import shutil
import struct
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "malum-xlate"))

import inject_el1_shim as m  # noqa: E402

NOP = 0xD503201F


def image() -> bytearray:
    """Synthetic kernelcache with every hook site holding its original 26B131 words."""
    end = max(m.off(va) + 4 * len(orig) for va, orig, _ in m.CACHE_HOOKS)
    kc = bytearray(max(end, m.off(m.CACHE_VA + m.CACHE_SLOT)) + 0x100)
    kc[m.off(m.CACHE_VA):m.off(m.CACHE_VA) + 16] = b"\xa5" * 16  # stale bytes the install must replace
    for va, orig, _ in m.CACHE_HOOKS:
        struct.pack_into(f"<{len(orig)}I", kc, m.off(va), *orig)
    return kc


def fake_code(shift: int = 0) -> tuple[bytes, dict[str, int]]:
    names = sorted({sym for _, _, sym in m.CACHE_HOOKS})
    syms = {name: m.CACHE_VA + shift + 0x40 * i for i, name in enumerate(names)}
    return struct.pack("<I", 0xD65F03C0) * (0x40 * len(names) // 4), syms


class TestCacheSlot(unittest.TestCase):
    def test_slot_is_the_top_of_the_shim_region(self) -> None:
        self.assertEqual(m.CACHE_VA + m.CACHE_SLOT, m.SHIM_VA + m.SHIM_REGION)
        self.assertEqual(m.CACHE_VA % 64, 0)

    def test_install_routes_every_site(self) -> None:
        kc = image()
        code, syms = fake_code()
        self.assertEqual(m.ensure_cache_support(kc, code, syms), len(m.CACHE_HOOKS))
        for va, orig, sym in m.CACHE_HOOKS:
            got = struct.unpack_from(f"<{len(orig)}I", kc, m.off(va))
            self.assertEqual(got[0], m.enc_b(va, syms[sym]))
            self.assertEqual(got[1:], orig[1:])
        slot = kc[m.off(m.CACHE_VA):m.off(m.CACHE_VA) + m.CACHE_SLOT]
        self.assertEqual(bytes(slot[:len(code)]), code)
        self.assertEqual(set(struct.unpack(f"<{(m.CACHE_SLOT - len(code)) // 4}I", slot[len(code):])), {NOP})

    def test_fresh_mode_rejects_patched_image(self) -> None:
        kc = image()
        m.ensure_cache_support(kc, *fake_code())
        with self.assertRaises(RuntimeError):
            m.ensure_cache_support(kc, *fake_code())

    def test_reinject_is_idempotent_and_follows_moved_symbols(self) -> None:
        kc = image()
        m.ensure_cache_support(kc, *fake_code(), allow_already_patched=True)
        once = bytes(kc)
        self.assertEqual(m.ensure_cache_support(kc, *fake_code(), allow_already_patched=True), 0)
        self.assertEqual(bytes(kc), once)
        code, moved = fake_code(shift=0x10)
        self.assertEqual(m.ensure_cache_support(kc, code, moved, allow_already_patched=True), 0)
        for va, _, sym in m.CACHE_HOOKS:
            self.assertEqual(m.rd32(kc, va), m.enc_b(va, moved[sym]))

    def test_unknown_site_is_refused_before_any_write(self) -> None:
        for va, orig, _ in m.CACHE_HOOKS:
            kc = image()
            struct.pack_into("<I", kc, m.off(va) + 4 * (len(orig) - 1), NOP)
            before = bytes(kc)
            with self.assertRaises(RuntimeError):
                m.ensure_cache_support(kc, *fake_code(), allow_already_patched=True)
            self.assertEqual(bytes(kc), before)


@unittest.skipUnless(shutil.which("aarch64-linux-gnu-as") and shutil.which("aarch64-linux-gnu-ld"),
                     "aarch64 binutils not installed")
class TestCacheLink(unittest.TestCase):
    def test_links_inside_the_slot(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            code, syms = m.link_cache_support(Path(td))
        self.assertLessEqual(len(code), m.CACHE_SLOT)
        for _, _, sym in m.CACHE_HOOKS:
            self.assertIn(sym, syms)
            self.assertTrue(m.CACHE_VA <= syms[sym] < m.CACHE_VA + len(code))
        words = struct.unpack(f"<{len(code) // 4}I", code)
        self.assertIn(0xD53B0029, words)  # mrs x9, ctr_el0: the stride comes from DminLine
        self.assertNotIn(0x91020000, words)  # add x0, x0, #0x80: no fixed 128-byte stride

    def test_kernel_references_resolve(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            code, _ = m.link_cache_support(Path(td))
        words = struct.unpack(f"<{len(code) // 4}I", code)
        branches, data = set(), set()
        for i, w in enumerate(words):
            pc = m.CACHE_VA + 4 * i
            target = m.branch_target(pc, w)
            if target is not None:
                branches.add(target)
            if (w & 0x9F000000) == 0x90000000:  # adrp, then ldr x / add on the same register
                imm = (((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3)
                page = (pc & ~0xFFF) + ((imm - (1 << 21) if imm & (1 << 20) else imm) << 12)
                nxt = words[i + 1]
                lo12 = ((nxt >> 10) & 0xFFF) * (8 if (nxt & 0xFFC00000) == 0xF9400000 else 1)
                data.add(page + lo12)
        globals_ = {v for k, v in m.CACHE_DEFSYMS.items() if not k.endswith(("_resume", "_next", "_unmap"))}
        self.assertEqual(data, globals_)
        resumes = {v for k, v in m.CACHE_DEFSYMS.items() if k.endswith(("_resume", "_next", "_unmap"))}
        self.assertLessEqual(resumes, branches)
        self.assertEqual(m.CACHE_DEFSYMS["a76_wimg_to_pte_resume"], m.WIMG_TO_PTE_VA + 4)


if __name__ == "__main__":
    unittest.main()
