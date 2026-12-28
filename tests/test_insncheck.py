#!/usr/bin/env python3
"""core/kernel/insncheck: stub generation and result comparison, and the EL1 shim's x18 contract."""
from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
sys.path.insert(0, str(REPO_ROOT / "core/kernel/insncheck"))

import compare  # noqa: E402
import gen_stubs  # noqa: E402
import inject_el1_shim  # noqa: E402

# (mask, value) of each A64 encoding class the generator is allowed to emit, keyed by name prefix.
ENCODINGS = {
    "ldra": (0xFF200400, 0xF8200400),
    "fjcvtzs": (0xFFFFFC00, 0x1E7E0000),
    "ldapur/stlur": (0x3F200C00, 0x19000000),
    "eor3": (0xFFE08000, 0xCE000000),
    "bcax": (0xFFE08000, 0xCE200000),
    "rax1": (0xFFE0FC00, 0xCE608C00),
    "xar": (0xFFE00000, 0xCE800000),
    "frint32z s": (0xFFFFFC00, 0x1E284000),
    "frint64x d": (0xFFFFFC00, 0x1E69C000),
}


def record(**fields: int) -> bytes:
    values = [0] * len(compare.FIELDS)
    for name, value in fields.items():
        values[compare.FIELDS.index(name.replace("_", "."))] = value
    return compare.RECORD.pack(*values)


class TestGenStubs(unittest.TestCase):
    def test_deterministic(self) -> None:
        self.assertEqual(gen_stubs.build(), gen_stubs.build())

    def test_encodings_match_their_names(self) -> None:
        seen = set()
        for name, words in gen_stubs.build():
            for prefix, (mask, value) in ENCODINGS.items():
                if name.startswith(prefix):
                    self.assertEqual(words[0] & mask, value, f"{name}: {words[0]:#010x}")
                    seen.add(prefix)
        self.assertEqual(seen, set(ENCODINGS))

    def test_only_loaded_registers_are_named(self) -> None:
        # GPR fields of the instructions with a general-purpose Rt must stay within x0-x15.
        for name, words in gen_stubs.build():
            if name.startswith(("ldra", "ldapur/stlur", "fjcvtzs")):
                self.assertLess(words[0] & 0x1F, 16, name)
            if name.startswith(("ldra", "ldapur/stlur")):
                self.assertIn(words[0] >> 5 & 0x1F, (12, 13), name)

    def test_render_has_three_words_per_stub(self) -> None:
        stubs = gen_stubs.build()
        text = gen_stubs.render(stubs)
        self.assertEqual(len(re.findall(r"^\.long 0x[0-9a-f]{8}$", text, re.M)), 3 * len(stubs))
        self.assertEqual(text.count(".asciz"), len(stubs))
        self.assertIn(f"_count: .long {len(stubs)}", text)
        pair = next(words for name, words in stubs if name == "fcvt then frint32z")
        self.assertIn(f".long 0x{pair[0]:08x}\n.long 0x{pair[1]:08x}\n.long 0x{gen_stubs.RET:08x}", text)


class TestCompare(unittest.TestCase):
    names = ["eor3", "eor3", "fjcvtzs"]

    def test_identical_results(self) -> None:
        data = record(x0=1) * 6
        self.assertEqual(compare.compare(data, data, self.names), (["eor3", "fjcvtzs"], []))

    def test_value_difference_is_reported_per_kind(self) -> None:
        reference = record(v3_lo=0x15, v3_hi=0x2A) * 6
        test = record(v3_lo=0xDEAD, v3_hi=0xBEEF) * 3 + reference[: 3 * compare.RECORD.size]
        same, report = compare.compare(reference, test, self.names)
        self.assertEqual(same, ["fjcvtzs"])
        self.assertEqual(len(report), 1)
        self.assertIn("DIFFERS eor3: 3 of 4 (3 values)", report[0])
        self.assertIn("stub 0 case 0: v3.lo 0x15 vs 0xdead, v3.hi 0x2a vs 0xbeef", report[0])

    def test_signal_and_fpsr_differences_are_classified(self) -> None:
        reference = record() * 4 + record(x1=7, fpsr=0x10) * 2
        test = record(signal=4) * 4 + record(x1=7) * 2
        same, report = compare.compare(reference, test, self.names)
        self.assertEqual(same, [])
        self.assertIn("4 signal 0 on reference, 4 on test", report[0])
        self.assertIn("DIFFERS fjcvtzs: 2 of 2 (2 FPSR only)", report[1])

    def test_mismatched_or_truncated_files_are_rejected(self) -> None:
        data = record() * 6
        for bad in (data[:-8], data + record(), b""):
            with self.assertRaises(ValueError):
                compare.compare(data, bad, self.names)
        with self.assertRaises(ValueError):
            compare.compare(data[:-8], data[:-8], self.names)


@unittest.skipUnless(
    shutil.which("aarch64-linux-gnu-gcc") and shutil.which("aarch64-linux-gnu-objdump"),
    "aarch64 cross toolchain not installed",
)
class TestShimLeavesX18Alone(unittest.TestCase):
    def test_flag_is_set(self) -> None:
        self.assertIn("-ffixed-x18", inject_el1_shim.SHIM_CFLAGS)

    def test_no_x18_in_compiled_shim(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            obj = Path(td) / "shim.o"
            subprocess.run(
                ["aarch64-linux-gnu-gcc", *inject_el1_shim.SHIM_CFLAGS, "-c",
                 str(REPO_ROOT / "core/kernel/malum_el1_shim.c"), "-o", str(obj)],
                check=True,
            )
            listing = subprocess.run(
                ["aarch64-linux-gnu-objdump", "-d", "--no-show-raw-insn", str(obj)],
                capture_output=True, text=True, check=True,
            ).stdout
        uses = [line.strip() for line in listing.splitlines() if re.search(r"\b[xw]18\b", line)]
        self.assertEqual(uses, [])


if __name__ == "__main__":
    unittest.main()
