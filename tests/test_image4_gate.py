#!/usr/bin/env python3
"""The AppleImage4 start gate (core/kernel/image4_gate.S) and how inject_el1_shim.py installs it."""
from __future__ import annotations

import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

XLATE = source_tree.XLATE

import inject_el1_shim as m  # noqa: E402

SITE = m.IMAGE4_FINALIZE_CALL_VA
HAVE_BINUTILS = all(shutil.which(f"aarch64-linux-gnu-{t}") for t in ("as", "ld", "objcopy", "nm"))
QEMU = shutil.which("qemu-aarch64") or shutil.which("qemu-aarch64-static")

# Stand-ins for the two kernel functions. argv[1] is the boot-arg's value, or "-" for a boot line without it.
MAIN_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void image4_gate(void *);
static const char *word;
static int expert, waited;
int image4_parse_boot_argn(const char *name, void *out, int size) {
    if (strcmp(name, "malum_image4_wait") || size != 4) exit(9);
    if (*word == '-') return 0;
    int v = atoi(word);
    memcpy(out, &v, 4);
    return 1;
}
void image4_finalize(void *arg) { waited = arg == &expert ? 1 : 2; }
int main(int argc, char **argv) {
    word = argv[argc - 1];
    image4_gate(&expert);
    return waited;
}
"""


def image() -> bytearray:
    kc = bytearray(max(m.off(m.PE_PARSE_BOOT_ARGN_VA), m.off(m.SHIM_VA + m.SHIM_REGION)) + 0x100)
    m.wr32(kc, SITE, 0x94003509)
    for va, words in m.IMAGE4_GATE_CALLEES.values():
        struct.pack_into(f"<{len(words)}I", kc, m.off(va), *words)
    return kc


def fake(shift: int = 0) -> tuple[bytes, dict[str, int]]:
    return struct.pack("<I", 0xD65F03C0) * 8, {"image4_gate": m.IMAGE4_GATE_VA + shift}


class TestInstall(unittest.TestCase):
    def test_slot_and_original_call(self) -> None:
        self.assertEqual(m.IMAGE4_GATE_VA + m.IMAGE4_GATE_SLOT, m.FLAGM_FAST_VA)
        self.assertEqual(m.enc_bl(SITE, m.IMAGE4_GATE_CALLEES["image4_finalize"][0]), 0x94003509)

    def test_fresh(self) -> None:
        kc = image()
        before = bytes(kc)
        self.assertTrue(m.ensure_image4_gate(kc, *fake()))
        self.assertEqual(m.rd32(kc, SITE), m.enc_bl(SITE, m.IMAGE4_GATE_VA))
        slot = range(m.off(m.IMAGE4_GATE_VA), m.off(m.FLAGM_FAST_VA))
        site = range(m.off(SITE), m.off(SITE) + 4)
        self.assertEqual([i for i in range(len(kc)) if kc[i] != before[i] and i not in slot and i not in site], [])
        with self.assertRaises(RuntimeError):
            m.ensure_image4_gate(kc, *fake())  # a fresh inject must see the original call

    def test_reinject_patches_a_cache_from_before_the_gate(self) -> None:
        # Both kinds exist: injected before the wait was known (original call), and with the call as a NOP.
        for word in (0x94003509, m.NOP_INSN):
            kc = image()
            m.wr32(kc, SITE, word)
            self.assertTrue(m.ensure_image4_gate(kc, *fake(), allow_already_patched=True))
            self.assertEqual(m.rd32(kc, SITE), m.enc_bl(SITE, m.IMAGE4_GATE_VA))
            self.assertFalse(m.ensure_image4_gate(kc, *fake(4), allow_already_patched=True))
            self.assertEqual(m.rd32(kc, SITE), m.enc_bl(SITE, m.IMAGE4_GATE_VA + 4))

    def test_refuses_unknown_kernels(self) -> None:
        sites = [(SITE, m.enc_bl(SITE, m.CACHE_VA)), (SITE, m.enc_b(SITE, m.IMAGE4_GATE_VA))]
        for va, word in sites + [(va, 0) for va, _ in m.IMAGE4_GATE_CALLEES.values()]:
            kc = image()
            m.wr32(kc, va, word)
            before = bytes(kc)
            with self.assertRaises(RuntimeError):
                m.ensure_image4_gate(kc, *fake(), allow_already_patched=True)
            self.assertEqual(bytes(kc), before)

    def test_both_modes_of_main_install_it(self) -> None:
        # The wait came back on every --reinject image because only a fresh inject left the call out.
        src = (XLATE / "inject_el1_shim.py").read_text()
        body = src[src.index("\ndef main("):]
        self.assertIn("\n    gate_new = ensure_image4_gate(kc, gate_code, gate_syms, allow_already_patched=args.reinject)", body)


class TestNoAes(unittest.TestCase):
    """A nonce request without the AES accelerator ends with ENOSYS; EAGAIN made XNU's sysctl ask again for good."""

    @staticmethod
    def image() -> bytearray:
        kc = bytearray(m.off(m.IMAGE4_NO_AES_VA) + 0x100)
        fn, words = m.IMAGE4_ENTANGLE_FN
        struct.pack_into("<2I", kc, m.off(fn), *words)
        struct.pack_into("<2I", kc, m.off(m.IMAGE4_NO_AES_VA), *m.IMAGE4_NO_AES_ORIG)
        return kc

    def test_only_the_error_number_changes(self) -> None:
        old, new = m.IMAGE4_NO_AES_ORIG[0], m.IMAGE4_NO_AES_NEW
        self.assertEqual((old & ~(0xFFFF << 5), new & ~(0xFFFF << 5)), (0x52800013, 0x52800013))  # mov w19, #imm16
        self.assertEqual((old >> 5 & 0xFFFF, new >> 5 & 0xFFFF), (35, 78))  # EAGAIN, ENOSYS on macOS
        kc = self.image()
        before = bytes(kc)
        self.assertTrue(m.ensure_image4_no_aes(kc))
        at = m.off(m.IMAGE4_NO_AES_VA)
        self.assertEqual(m.rd32(kc, m.IMAGE4_NO_AES_VA), new)
        self.assertEqual((kc[:at], kc[at + 4:]), (before[:at], before[at + 4:]))

    def test_again_only_with_reinject(self) -> None:
        kc = self.image()
        m.ensure_image4_no_aes(kc)
        done = bytes(kc)
        self.assertFalse(m.ensure_image4_no_aes(kc, allow_already_patched=True))
        with self.assertRaises(RuntimeError):
            m.ensure_image4_no_aes(kc)
        self.assertEqual(bytes(kc), done)

    def test_refuses_unknown_kernels(self) -> None:
        for va in (m.IMAGE4_ENTANGLE_FN[0], m.IMAGE4_NO_AES_VA, m.IMAGE4_NO_AES_VA + 4):
            kc = self.image()
            m.wr32(kc, va, m.NOP_INSN)
            before = bytes(kc)
            with self.assertRaises(RuntimeError):
                m.ensure_image4_no_aes(kc, allow_already_patched=True)
            self.assertEqual(bytes(kc), before)

    def test_main_installs_it(self) -> None:
        src = (XLATE / "inject_el1_shim.py").read_text()
        self.assertIn("\n    aes_new = ensure_image4_no_aes(kc, allow_already_patched=args.reinject)", src[src.index("\ndef main("):])


@unittest.skipUnless(HAVE_BINUTILS, "aarch64 binutils not installed")
class TestCode(unittest.TestCase):
    def test_links_and_leaves_only_for_the_two_functions(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            code, syms = m.link_image4_gate(Path(td))
        self.assertEqual(syms["image4_gate"], m.IMAGE4_GATE_VA)
        text = code[: code.index(b"malum_image4_wait\0")]
        words = struct.unpack(f"<{len(text) // 4}I", text)
        targets = {m.branch_target(m.IMAGE4_GATE_VA + 4 * i, w) for i, w in enumerate(words)} - {None}
        self.assertEqual(targets, {va for va, _ in m.IMAGE4_GATE_CALLEES.values()})

    @unittest.skipUnless(QEMU and shutil.which("aarch64-linux-gnu-gcc"), "qemu-aarch64 or aarch64 gcc not installed")
    def test_boot_arg_selects_the_wait(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            c, exe = Path(td) / "main.c", Path(td) / "gate"
            c.write_text(MAIN_C)
            subprocess.run(["aarch64-linux-gnu-gcc", "-static", "-O1", str(c), str(XLATE / "image4_gate.S"), "-o", str(exe)],
                           check=True)
            got = {w: subprocess.run([QEMU, str(exe), w], check=False).returncode for w in ("-", "0", "1")}
        self.assertEqual(got, {"-": 0, "0": 0, "1": 1})


if __name__ == "__main__":
    unittest.main()
