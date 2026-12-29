# SPDX-License-Identifier: MIT
"""Malum's EL1 shim emulation of FJCVTZS, SHA-3, SHA-512 and FRINT32/64 (el0_translate.h), FCMLA, FCADD and FMLAL
(fcma_emulate.h) against exact models of the Arm pseudocode. The Pi 5's Cortex-A76 and the Altra's Neoverse N1 lack
them all.
macOS check: run el0_simd_probe 0 to 14 there into FILE, then test_el1_simd.py --check-probe FILE."""
import hashlib
import math
import platform
import random
import re
import shutil
import struct
import subprocess
import sys
import unittest
from fractions import Fraction
from pathlib import Path
from tempfile import TemporaryDirectory

import source_tree

XLATE = source_tree.XLATE
M64 = (1 << 64) - 1
IOC, IXC, IDC = 1, 1 << 4, 1 << 7

# Runs the shim's dispatch for these words on one fake thread context per record: 8 words (only the first runs, unless it is one of
# fcma_emulate.h's), fpcr, fpsr, 32 Q registers in; rc, fpsr, cpsr, pc, x0..x30 and the 32 Q registers out.
DRIVER = r"""
#include <stdio.h>
#include <string.h>
#include "el0_translate.h"
#include "fcma_emulate.h"
#define CTX_Q_OFF CTX_NEON_Q_OFF
static volatile uint32_t *ctx_fpsr(arm_saved_state64_t *ss) { return (volatile uint32_t *)((uint8_t *)ss + CTX_FPSR_OFF); }
/* shim_translate's dispatch for these words (malum_el1_shim.c); -1 when it is none of them */
static int fp_emulate(arm_saved_state64_t *ss, const uint32_t *code) {
    uint32_t w = code[0];
    *(uint32_t *)((uint8_t *)ss + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
    if (fp_fast_emulate(ss, w) == SHIM_HANDLED) return SHIM_HANDLED; /* FJCVTZS, FRINT32/64 */
    if ((w & 0xff000000u) == 0xce000000u && sha3_emulate(ss, w) == SHIM_HANDLED) return SHIM_HANDLED;
    if (sha512_run_emulate(ss, &w, 1) == SHIM_HANDLED) return SHIM_HANDLED;
    if (sha512_glue_emulate(ss, w) == SHIM_HANDLED) return SHIM_HANDLED; /* inside a SHA-512 run */
    if ((w & 0x9e000000u) == 0x0e000000u && fcma_run_emulate(ss, code, 8) == SHIM_HANDLED) return SHIM_HANDLED;
    return -1;
}
#ifdef __APPLE__
#define SYMBOL "_"
#else
#define SYMBOL ""
#endif
/* malum_fp_lanes may change nothing but its result and the caller-saved x registers. */
static int fp_lanes_restores(uint64_t fpcr, uint32_t op) {
    uint64_t v[6] = {1, 2, 3, 4, 5, 6}, after[6] = {0}, d[2] = {7, 7}, n[2] = {~0ull / 3, 9}, m[2] = {9, ~0ull / 5};
    uint64_t cr = 0, sr = 0;
    register uint64_t x0 __asm__("x0") = (uint64_t)d;
    register uint64_t x1 __asm__("x1") = (uint64_t)n;
    register uint64_t x2 __asm__("x2") = (uint64_t)m;
    register uint64_t x3 __asm__("x3") = fpcr;
    register uint64_t x4 __asm__("x4") = op;
    __asm__ volatile("mrs x19, fpcr\n msr fpcr, %[cr0]\n msr fpsr, %[sr0]\n ldp q0, q1, [%[v]]\n ldr q2, [%[v], #32]\n"
                     "bl " SYMBOL "malum_fp_lanes\n"
                     "stp q0, q1, [%[after]]\n str q2, [%[after], #32]\n mrs %[cr], fpcr\n mrs %[sr], fpsr\n msr fpcr, x19"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), [cr] "=&r"(cr), [sr] "=&r"(sr)
                     : [v] "r"(v), [after] "r"(after), [cr0] "r"(0x00800000ul), [sr0] "r"(0x08000002ul)
                     : "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x19", "x30",
                       "v0", "v1", "v2", "memory", "cc");
    return !memcmp(v, after, sizeof v) && cr == 0x00800000u && sr == 0x08000002u;
}
int main(void) {
    uint32_t hdr[10];
    for (uint32_t op = 1; op < 8; op++)
        if (op != 4 && !(fp_lanes_restores(0, op) && fp_lanes_restores(0x00800000, op) && fp_lanes_restores(0x03c80000, op))) return 2;
    static uint8_t ctx[0x350] __attribute__((aligned(16)));
    while (fread(hdr, 4, 10, stdin) == 10) {
        memset(ctx, 0, sizeof ctx);
        if (fread(ctx + CTX_Q_OFF, 16, 32, stdin) != 32) return 1;
        memcpy(ctx + CTX_FPCR_OFF, &hdr[8], 4);
        memcpy(ctx + CTX_FPSR_OFF, &hdr[9], 4);
        arm_saved_state64_t *ss = (arm_saved_state64_t *)ctx;
        int32_t rc = fp_emulate(ss, hdr);
        uint32_t fpsr = *ctx_fpsr(ss);
        fwrite(&rc, 4, 1, stdout);
        fwrite(&fpsr, 4, 1, stdout);
        fwrite(&ss->cpsr, 4, 1, stdout);
        fwrite(&ss->pc, 8, 1, stdout);
        fwrite(ss->x, 8, 29, stdout);
        fwrite(&ss->fp, 8, 1, stdout);
        fwrite(&ss->lr, 8, 1, stdout);
        fwrite(ctx + CTX_Q_OFF, 16, 32, stdout);
    }
    return 0;
}
"""


def unpack(bits, dbl):
    """(kind, sign, value) with value an exact Fraction for finite numbers."""
    fb, bias, emax = (52, 1023, 0x7FF) if dbl else (23, 127, 0xFF)
    sign = bits >> (63 if dbl else 31) & 1
    e, f = bits >> fb & emax, bits & ((1 << fb) - 1)
    if e == emax:
        return ("nan" if f else "inf"), sign, None
    if e == 0 and f == 0:
        return "zero", sign, Fraction(0)
    mag = Fraction(f, 1 << fb) * Fraction(2) ** (1 - bias) if e == 0 else \
        Fraction((1 << fb) | f, 1 << fb) * Fraction(2) ** (e - bias)
    return ("denorm" if e == 0 else "norm"), sign, -mag if sign else mag


def encode(v, dbl):
    return struct.unpack("<Q" if dbl else "<I", struct.pack("<d" if dbl else "<f", float(v)))[0]


def round_int(value, rmode):
    fl = math.floor(value)
    err = value - fl
    if rmode == 0:
        up = err > Fraction(1, 2) or (err == Fraction(1, 2) and fl % 2 == 1)
    elif rmode == 1:
        up = err != 0
    elif rmode == 2:
        up = False
    else:
        up = err != 0 and fl < 0
    return fl + (1 if up else 0), err != 0


def ref_frint(bits, dbl, n, rmode, fz):
    """FPRoundIntN: (result bits, fpsr flags). Unlike FPRoundInt it has no exact argument: Z forms signal Inexact too."""
    kind, sign, value = unpack(bits, dbl)
    sbit = 1 << (63 if dbl else 31)
    minint = encode(-(2 ** (n - 1)), dbl)
    if kind in ("nan", "inf"):
        return minint, IOC
    if kind == "zero":
        return bits, 0
    if kind == "denorm" and fz:
        return sign * sbit, IDC
    i, inexact = round_int(value, rmode)
    if i > 2 ** (n - 1) - 1 or i < -(2 ** (n - 1)):
        return minint, IOC
    flags = IXC if inexact else 0
    return (sign * sbit if i == 0 else encode(i, dbl)), flags


def ref_fjcvtzs(bits, fz=False):
    """FJCVTZS: (Wd, Z, fpsr flags)."""
    kind, sign, value = unpack(bits, True)
    if kind == "denorm" and fz:
        return 0, 0, IDC  # FPToFixedJS: value 0.0 with a nonzero fraction field clears Z
    if kind in ("nan", "inf"):
        return 0, 0, IOC
    if kind == "zero":
        return 0, int(sign == 0), 0
    t = math.trunc(value)
    if t > 2 ** 31 - 1 or t < -(2 ** 31):
        return t % 2 ** 32, 0, IOC
    if t != value:
        return t % 2 ** 32, 0, IXC
    return t % 2 ** 32, 1, 0


def ror(v, n):
    return ((v >> n) | (v << (64 - n))) & M64


def ref_sha512(op, d, n, m):
    """SHA512H, SHA512H2, SHA512SU0, SHA512SU1 and the two instructions between them; registers are (lo, hi)."""
    if op == "h":
        def step(w, x, y, z):
            return (w + ((x & y) ^ (~x & z)) + (ror(x, 14) ^ ror(x, 18) ^ ror(x, 41))) & M64
        hi = step(d[1], m[1], n[0], n[1])
        return step(d[0], (hi + m[0]) & M64, m[1], n[0]), hi
    if op == "h2":
        def step(w, x, y, z):
            return (w + ((x & y) ^ (x & z) ^ (y & z)) + (ror(x, 28) ^ ror(x, 34) ^ ror(x, 39))) & M64
        hi = step(d[1], m[0], m[1], n[0])
        return step(d[0], hi, m[0], m[1]), hi
    if op == "su0":
        return tuple((w + (ror(x, 1) ^ ror(x, 8) ^ (x >> 7))) & M64 for w, x in ((d[0], d[1]), (d[1], n[0])))
    if op == "su1":
        return tuple((d[i] + m[i] + (ror(n[i], 19) ^ ror(n[i], 61) ^ (n[i] >> 6))) & M64 for i in (0, 1))
    if op == "add":
        return tuple((n[i] + m[i]) & M64 for i in (0, 1))
    both = (n[0] | n[1] << 64 | m[0] << 128 | m[1] << 192) >> 8 * op  # EXT #op
    return both & M64, both >> 64 & M64


def sha512_block(msg):
    """SHA-512 of a message shorter than 112 bytes, made of the models above as compilers use the instructions."""
    primes = [p for p in range(2, 410) if all(p % q for q in range(2, p))]

    def root(p, k):  # first 64 bits of the fraction of the k-th root
        lo, hi = 0, p << 64
        while hi - lo > 1:
            mid = (lo + hi) // 2
            lo, hi = (mid, hi) if mid ** k <= p << 64 * k else (lo, mid)
        return lo & M64
    init = [root(p, 2) for p in primes[:8]]
    ks = [root(p, 3) for p in primes[:80]]
    words = struct.unpack(">16Q", msg + b"\x80" + bytes(119 - len(msg)) + struct.pack(">Q", 8 * len(msg)))
    w = [tuple(words[i:i + 2]) for i in range(0, 16, 2)]
    ab, cd, ef, gh = start = [tuple(init[i:i + 2]) for i in range(0, 8, 2)]
    for i in range(40):
        if i >= 8:
            new = ref_sha512("su0", w[0], w[1], None)
            w = w[1:] + [ref_sha512("su1", new, w[7], ref_sha512(8, None, w[4], w[5]))]
        t = ref_sha512("add", None, w[min(i, 7)], (ks[2 * i], ks[2 * i + 1]))
        t = ref_sha512("add", None, ref_sha512(8, None, t, t), gh)
        t = ref_sha512("h", t, ref_sha512(8, None, ef, gh), ref_sha512(8, None, cd, ef))
        ab, cd, ef, gh = ref_sha512("h2", t, cd, ab), ab, ref_sha512("add", None, cd, t), ef
    return struct.pack(">8Q", *((a + b) & M64 for s, e in zip(start, (ab, cd, ef, gh)) for a, b in zip(s, e)))


# Fraction bits and exponent bits of half, single and double precision, by the size field of the instructions
FORMATS = {1: (10, 5), 2: (23, 8), 3: (52, 11)}
FZ16, FZ, DN = 1 << 19, 1 << 24, 1 << 25


def split(bits, size, fpcr, flags, widen=False):
    """FPUnpack: (kind, sign, value, fraction). widen: a half that FMLAL reads as a single."""
    fb, eb = FORMATS[size]
    sign, e, f = bits >> (fb + eb) & 1, bits >> fb & ((1 << eb) - 1), bits & ((1 << fb) - 1)
    if e == (1 << eb) - 1:
        kind = "inf" if f == 0 else "qnan" if f >> (fb - 1) else "snan"
        return kind, sign, None, f << 13 if widen else f
    if e == 0 and f and fpcr & (FZ16 if size == 1 else FZ):
        flags.add("" if size == 1 else "idc")  # halves are flushed without a flag
        f = 0
    value = Fraction(f if e == 0 else f | 1 << fb) * Fraction(2) ** (max(e, 1) - (1 << (eb - 1)) + 1 - fb)
    return "num", sign, -value if sign else value, f


def round_to(value, size, fpcr, flags):
    """FPRound of a value other than zero."""
    fb, eb = FORMATS[size]
    sign, mag, rmode, emin = value < 0, abs(value), fpcr >> 22 & 3, 2 - (1 << (eb - 1))
    sbit = sign << (fb + eb)
    e = mag.numerator.bit_length() - mag.denominator.bit_length()
    if mag < Fraction(2) ** e:
        e -= 1
    if e < emin and fpcr & (FZ16 if size == 1 else FZ):
        flags.add("ufc")
        return sbit
    exact = mag / Fraction(2) ** (max(e, emin) - fb)
    n, inexact = round_int(-exact if sign else exact, rmode)
    n = abs(n)
    if inexact:
        flags.update({"ixc", "ufc"} if e < emin else {"ixc"})
    if n > (1 << fb + 1) - 1:
        n, e = n >> 1, e + 1
    if e > (1 << (eb - 1)) - 1:
        flags.update({"ofc", "ixc"})
        to_inf = rmode == 0 or rmode == (2 if sign else 1)
        return sbit | (((1 << eb) - 1) << fb) - (0 if to_inf else 1)
    return sbit | n + (max(e, emin) - emin << fb)  # the leading one of a normal number is one exponent step


def ref_sum(terms, size, fpcr, flags, product):
    """FPAdd (terms n, m) or FPMulAdd (terms a, n, m), on what split() returns."""
    fb, eb = FORMATS[size]
    inf, default = ((1 << eb) - 1) << fb, ((1 << eb + 1) - 1) << (fb - 1)
    a, (n, m) = terms[0], terms[-2:]
    bad = product and {n[0], m[0]} == {"num", "inf"} and 0 in (n[2], m[2])  # 0 * infinity
    for kind in ("snan", "qnan"):
        for t in terms:
            if t[0] == kind:
                if kind == "snan" or (bad and a[0] == "qnan"):
                    flags.add("ioc")
                if fpcr & DN or (kind == "qnan" and bad and a[0] == "qnan"):
                    return default
                return t[1] << (fb + eb) | inf | t[3] | 1 << (fb - 1)
    if product:
        sign = n[1] ^ m[1]
        p = ("inf", sign, None) if "inf" in (n[0], m[0]) else ("num", sign, n[2] * m[2])
    else:
        a, p = n, m
    if bad or (a[0] == p[0] == "inf" and a[1] != p[1]):
        flags.add("ioc")
        return default
    for t in (a, p):
        if t[0] == "inf":
            return t[1] << (fb + eb) | inf
    total = a[2] + p[2]
    if total == 0:
        both = a[2] == p[2] == 0 and a[1] == p[1]
        return (a[1] if both else int(fpcr >> 22 & 3 == 2)) << (fb + eb)
    return round_to(total, size, fpcr, flags)


def ref_fcma(op, size, q, rot, index, fpcr, d, n, m):
    """FCMLA ("mla"), FCADD ("add"), FMLAL ("fhm": rot = upper half + 2 * subtract). index: None for the vector form.
    d, n, m and the result are whole registers. Returns (Vd, FPSR bits)."""
    flags, esize = set(), 8 << size
    part = 1 if op == "fhm" else size  # of n and m

    def lane(v, i, s):
        return v >> (i * (8 << s)) & ((1 << (8 << s)) - 1)

    def neg(v, s):
        return v ^ 1 << ((8 << s) - 1)
    out, count = 0, (128 if q else 64) // esize
    for i in range(count):
        if op == "fhm":
            at = i + (count if rot & 1 else 0)
            x, y = lane(n, at, 1), lane(m, at if index is None else index, 1)
            x = neg(x, 1) if rot & 2 else x
        else:
            im = i & 1
            pair = i - im if index is None else 2 * index
            y = lane(m, pair + (im ^ rot & 1), size)  # {re, im}, {-im, re}, {-re, -im}, {im, -re}
            y = neg(y, size) if rot in ((2, 3) if im else (1, 2)) else y
            x = lane(n, i if op == "add" else i - im + (rot & 1), size)
        terms = [] if op == "add" else [split(lane(d, i, size), size, fpcr, flags)]
        terms += [split(v, part, fpcr, flags, op == "fhm") for v in (x, y)]
        out |= ref_sum(terms, size, fpcr, flags, op != "add") << i * esize
    return out, sum({"ioc": 1, "ofc": 4, "ufc": 8, "ixc": 16, "idc": 128}.get(f, 0) for f in flags)


def fcma_forms():
    """(word with registers 0, op, size, q, rot, index) of every allocated form."""
    for size, q in ((1, 0), (1, 1), (2, 0), (2, 1), (3, 1)):
        base = q << 30 | size << 22
        for rot in range(4):
            yield 0x2E00C400 | base | rot << 11, "mla", size, q, rot, None
        for rot in (1, 3):
            yield 0x2E00E400 | base | (rot >> 1) << 12, "add", size, q, rot, None
    for size, q, indexes in ((1, 0, 2), (1, 1, 4), (2, 1, 2)):
        for index in range(indexes):
            place = (index & 1) << 21 | (index >> 1) << 11 if size == 1 else index << 11
            for rot in range(4):
                yield 0x2F001000 | q << 30 | size << 22 | place | rot << 13, "mla", size, q, rot, index
    for q in (0, 1):
        for rot in range(4):
            yield (0x2E20CC00 if rot & 1 else 0x0E20EC00) | q << 30 | (rot >> 1) << 23, "fhm", 2, q, rot, None
            for index in range(8):
                place = (index & 1) << 20 | (index >> 1 & 1) << 21 | (index >> 2) << 11
                yield (0x2F808000 if rot & 1 else 0x0F800000) | q << 30 | (rot >> 1) << 14 | place, "fhm", 2, q, rot, index


def fp_element(size, rng):
    fb, eb = FORMATS[size]
    top, f = (1 << eb) - 1, rng.getrandbits(fb)
    e, f = rng.choice((
        (top, 0), (top, f | 1 << (fb - 1)), (top, (f & ~(1 << (fb - 1))) | 1), (0, 0), (0, f), (0, 1), (top - 1, f), (top - 1, (1 << fb) - 1),
        (rng.randrange(1, 4), f), (1, 0), *[(min(top // 2 - 8 + rng.randrange(16), top - 1), f)] * 6, *[(rng.randrange(1, top), f)] * 4))
    return rng.getrandbits(1) << (fb + eb) | e << fb | f


def fp_vector(size, rng):
    return sum(fp_element(size, rng) << i * (8 << size) for i in range(16 >> size))


def interesting(dbl, rng):
    """Bit patterns at the edges FRINT and FJCVTZS care about, then random ones."""
    vals = [0.0, -0.0, 0.5, -0.5, 1.5, 2.5, -2.5, 0.49999997, 1e-40, -1e-40, 3.0, -7.75,
            2.0 ** 31 - 1, 2.0 ** 31, -(2.0 ** 31), -(2.0 ** 31) - 1, 2.0 ** 31 - 0.5, -(2.0 ** 31) - 0.5,
            2.0 ** 63, -(2.0 ** 63), 2.0 ** 62 * 1.5, -(2.0 ** 64), 2.0 ** 84, 2.0 ** 52 + 1, 4503599627370495.5,
            float("inf"), float("-inf"), float("nan")]
    out = []
    for v in vals:
        try:
            out.append(encode(v, dbl))
        except OverflowError:
            pass
    width = 64 if dbl else 32
    out += [1, (1 << (width - 1)) | 1, (1 << (width - 1)) - 1]  # denormals, largest NaN
    for _ in range(300):
        e = rng.choice([rng.randrange(1 << (11 if dbl else 8)), (1023 if dbl else 127) + rng.randrange(-3, 66)])
        fb = 52 if dbl else 23
        out.append(rng.getrandbits(1) << (width - 1) | (e & ((1 << (11 if dbl else 8)) - 1)) << fb | rng.getrandbits(fb))
    return out


NATIVE = platform.machine() in ("aarch64", "arm64") and shutil.which("gcc")
QEMU = shutil.which("qemu-aarch64") or shutil.which("qemu-aarch64-static")
CROSS = shutil.which("aarch64-linux-gnu-gcc") and QEMU


@unittest.skipUnless(NATIVE or CROSS, "needs an arm64 host compiler, or aarch64-linux-gnu-gcc and qemu-aarch64")
class El1SimdTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.td = TemporaryDirectory()
        src = Path(cls.td.name) / "driver.c"
        src.write_text(DRIVER)
        exe = Path(cls.td.name) / "driver"
        cc = ["gcc"] if NATIVE else ["aarch64-linux-gnu-gcc", "-static"]
        subprocess.run([*cc, "-O1", "-DMALUM_FP_AT_EL0", *XLATE.includes, str(src), str(XLATE / "fcma_fp.S"), "-o", str(exe)], check=True)
        cls.cmd = [str(exe)] if NATIVE else [QEMU, str(exe)]

    @classmethod
    def tearDownClass(cls):
        cls.td.cleanup()

    def run_words(self, cases):
        return [(rc, fpsr, cpsr, x, q) for rc, fpsr, cpsr, _, x, q in self.run_code([((w,), f, 0, r) for w, f, r in cases])]

    def run_code(self, cases):
        """cases: (words, fpcr, fpsr, {reg: (lo, hi)}) -> [(rc, fpsr, cpsr, pc, x[31], q[32])]"""
        data = []
        for words, fpcr, fpsr, regs in cases:
            q = [regs.get(i, (0x1111111111111111 * (i % 15 + 1) & M64, ~i & M64)) for i in range(32)]
            data.append(struct.pack("<10I", *words, *[0] * (8 - len(words)), fpcr, fpsr) + b"".join(struct.pack("<QQ", *v) for v in q))
        out = subprocess.run(self.cmd, input=b"".join(data), capture_output=True, check=True).stdout
        rec = 20 + 31 * 8 + 32 * 16
        self.assertEqual(len(out), rec * len(cases))
        res = []
        for k in range(len(cases)):
            r = out[k * rec:(k + 1) * rec]
            rc, fpsr, cpsr, pc = struct.unpack_from("<iIIQ", r)
            x = struct.unpack_from("<31Q", r, 20)
            q = [struct.unpack_from("<QQ", r, 20 + 31 * 8 + 16 * i) for i in range(32)]
            res.append((rc, fpsr, cpsr, pc, x, q))
        return res

    def test_frint_scalar(self):
        rng = random.Random(1)
        cases, want = [], []
        for dbl in (0, 1):
            for bits in interesting(dbl, rng):
                for n64 in (0, 1):
                    for x in (0, 1):
                        rmode = rng.randrange(4)
                        fz = rng.random() < 0.3
                        fpcr = rmode << 22 | (1 << 24 if fz else 0)
                        word = 0x1E284000 | dbl << 22 | n64 << 16 | x << 15 | 2 << 5 | 2  # Vd = Vn = 2
                        hi = rng.getrandbits(64)
                        lo = bits | (rng.getrandbits(32) << 32 if not dbl else 0)
                        cases.append((word, fpcr, {2: (lo, hi)}))
                        want.append(ref_frint(bits, dbl, 64 if n64 else 32, rmode if x else 3, fz))
        for (rc, fpsr, _, _, q), (bits, flags), (word, fpcr, regs) in zip(self.run_words(cases), want, cases):
            with self.subTest(word=hex(word), fpcr=hex(fpcr), input=hex(regs[2][0])):
                self.assertEqual(rc, 0)
                self.assertEqual(q[2], (bits, 0))  # the rest of the register is cleared
                self.assertEqual(fpsr, flags)

    def test_frint_vector(self):
        rng = random.Random(2)
        cases, want = [], []
        for _ in range(400):
            dbl, q, n64, x = rng.randrange(2), rng.randrange(2), rng.randrange(2), rng.randrange(2)
            if dbl and not q:
                continue
            rmode = rng.randrange(4)
            pool = interesting(dbl, rng)
            lanes = [rng.choice(pool) for _ in range(2 if dbl else 4)]
            lo, hi = (lanes[0], lanes[1]) if dbl else (lanes[0] | lanes[1] << 32, lanes[2] | lanes[3] << 32)
            word = 0x0E21E800 | q << 30 | x << 29 | dbl << 22 | n64 << 12 | 5 << 5 | 7
            cases.append((word, rmode << 22, {5: (lo, hi)}))
            used = lanes if dbl or q else lanes[:2]
            outs = [ref_frint(b, dbl, 64 if n64 else 32, rmode if x else 3, False) for b in used]
            if dbl:
                r = (outs[0][0], outs[1][0])
            else:
                r = (outs[0][0] | outs[1][0] << 32, (outs[2][0] | outs[3][0] << 32) if q else 0)
            flags = 0
            for _, f in outs:
                flags |= f
            want.append((r, flags))
        for (rc, fpsr, _, _, qs), (r, flags), (word, _, _) in zip(self.run_words(cases), want, cases):
            with self.subTest(word=hex(word)):
                self.assertEqual(rc, 0)
                self.assertEqual(qs[7], r)
                self.assertEqual(fpsr, flags)

    def test_frint_reserved_2s_double(self):
        (rc, *_), = self.run_words([(0x0E61E800 | 1 << 5 | 3, 0, {})])
        self.assertEqual(rc, -1)

    def test_fjcvtzs(self):
        rng = random.Random(3)
        bits = [(b, fz) for b in interesting(1, rng) for fz in (0, 1)]
        cases = [(0x1E7E0000 | 4 << 5 | 9, fz << 24, {4: (b, rng.getrandbits(64))}) for b, fz in bits]
        for (rc, fpsr, cpsr, x, _), (b, fz) in zip(self.run_words(cases), bits):
            wd, z, flags = ref_fjcvtzs(b, fz)
            with self.subTest(input=hex(b), fz=fz):
                self.assertEqual(rc, 0)
                self.assertEqual(x[9], wd)
                self.assertEqual(cpsr >> 28, 4 if z else 0)
                self.assertEqual(fpsr, flags)

    def test_sha3(self):
        rng = random.Random(4)
        rol = lambda v, s: ((v << s) | (v >> (64 - s))) & M64 if s else v  # noqa: E731
        cases, want = [], []
        for _ in range(50):
            n, m, a = ((rng.getrandbits(64), rng.getrandbits(64)) for _ in range(3))
            imm = rng.randrange(64)
            cases += [
                (0xCE000000 | 3 << 16 | 4 << 10 | 1 << 5 | 1, 0, {1: n, 3: m, 4: a}),  # EOR3 V1, V1, V3, V4
                (0xCE200000 | 3 << 16 | 4 << 10 | 1 << 5 | 2, 0, {1: n, 3: m, 4: a}),  # BCAX V2, V1, V3, V4
                (0xCE608C00 | 3 << 16 | 1 << 5 | 3, 0, {1: n, 3: m}),                  # RAX1 V3, V1, V3
                (0xCE800000 | 3 << 16 | imm << 10 | 1 << 5 | 6, 0, {1: n, 3: m}),       # XAR V6, V1, V3, #imm
            ]
            want += [
                (1, tuple(n[i] ^ m[i] ^ a[i] for i in (0, 1))),
                (2, tuple(n[i] ^ (m[i] & ~a[i] & M64) for i in (0, 1))),
                (3, tuple(n[i] ^ rol(m[i], 1) for i in (0, 1))),
                (6, tuple(rol(n[i] ^ m[i], (64 - imm) % 64) for i in (0, 1))),
            ]
        for (rc, fpsr, _, _, q), (rd, r), (word, _, _) in zip(self.run_words(cases), want, cases):
            with self.subTest(word=hex(word)):
                self.assertEqual(rc, 0)
                self.assertEqual(q[rd], r)
                self.assertEqual(fpsr, 0)

    def test_sha512(self):
        for msg in (b"", b"abc", bytes(range(111))):
            self.assertEqual(sha512_block(msg), hashlib.sha512(msg).digest())  # the models are right
        rng = random.Random(5)
        words = {"h": 0xCE608000, "h2": 0xCE608400, "su1": 0xCE608800, "su0": 0xCEC08000, "add": 0x4EE08400}
        words |= {i: 0x6E000000 | i << 11 for i in range(16)}  # EXT #i
        cases, want = [], []
        for _ in range(60):
            for op, base in words.items():
                d, n, m = (rng.randrange(32) for _ in range(3))  # often the same register twice
                regs = {r: (rng.getrandbits(64), rng.getrandbits(64)) for r in (d, n, m)}
                cases.append((base | (0 if op == "su0" else m << 16) | n << 5 | d, 0, regs))
                want.append((d, ref_sha512(op, regs[d], regs[n], regs[m])))
        for (rc, fpsr, _, _, q), (rd, r), (word, _, regs) in zip(self.run_words(cases), want, cases):
            with self.subTest(word=hex(word)):
                self.assertEqual(rc, 0)
                self.assertEqual(q[rd], r)
                self.assertEqual(fpsr, 0)
                for i, v in regs.items():
                    self.assertTrue(i == rd or q[i] == v)

    def test_sha512_neighbours_refused(self):
        # SU0 with a set bit in Rm's place, H with bit 12 set, EXT and ADD of 64-bit vectors, ADD V.4S
        words = (0xCEC18000, 0xCE609000, 0x2E000000, 0x0EE08400, 0x4EA08400, 0xCE608C00 ^ 0x1000)
        for (rc, *_), word in zip(self.run_words([(w, 0, {}) for w in words]), words):
            self.assertEqual(rc, -1, hex(word))

    def test_fcma(self):
        rng = random.Random(6)
        cases, want = [], []
        for word, op, size, q, rot, index in fcma_forms():
            for k in range(64):  # every rounding mode with each of FZ, FZ16 and DN on and off, twice
                fpcr = (k & 3) << 22 | (k >> 2 & 1) << 24 | (k >> 3 & 1) << 19 | (k >> 4 & 1) << 25
                d, n = rng.randrange(32), rng.randrange(32)
                m = rng.randrange(16 if op == "fhm" and index is not None else 32)
                regs = {r: fp_vector(rng.choice((1, 2)) if op == "fhm" else size, rng) for r in (d, n, m)}
                old = rng.choice((0, 1 << 27, 0x9F))  # stays
                extra = rng.choice((0, 0x9F00, 1 << 26))  # trap enable bits and AHP change nothing
                res, flags = ref_fcma(op, size, q, rot, index, fpcr, regs[d], regs[n], regs[m])
                cases.append(((word | m << 16 | n << 5 | d,), fpcr | extra, old, {r: (v & M64, v >> 64) for r, v in regs.items()}))
                want.append((d, res, flags | old))
        for (rc, fpsr, _, pc, _, q), (rd, r, flags), (words, fpcr, _, regs) in zip(self.run_code(cases), want, cases):
            if (rc, pc, q[rd], fpsr) != (0, 4, (r & M64, r >> 64), flags) or any(q[i] != v for i, v in regs.items() if i != rd):
                self.fail(f"{words[0]:#x} fpcr={fpcr:#x} {regs}: got {q[rd]} {fpsr:#x}, want {r & M64, r >> 64} {flags:#x}")

    def test_fcma_fpcr_has_no_trap_enables(self):
        """An FP exception that the user asked to trap must not be taken at EL1."""
        mask = int(re.search(r"FCMA_FPCR_MASK (0x[0-9a-f]+)u", (XLATE / "fcma_emulate.h").read_text()).group(1), 16)
        self.assertEqual(mask, 3 << 22 | FZ | FZ16 | DN)

    def test_fcma_run(self):
        """One trap goes on through the instructions that follow, up to the first other one."""
        rng = random.Random(7)
        forms = [f for f in fcma_forms() if f[2] == 2]
        nop = 0xD503201F
        cases, want = [], []
        for k in range(200):
            v = [fp_vector(2, rng) for _ in range(4)]
            regs = {i: (x & M64, x >> 64) for i, x in enumerate(v)}
            count, words, flags = k % 9, [], 0
            for _ in range(count):
                word, op, size, q, rot, index = rng.choice(forms)
                d, n, m = (rng.randrange(4) for _ in range(3))
                words.append(word | m << 16 | n << 5 | d)
                v[d], f = ref_fcma(op, size, q, rot, index, 0, v[d], v[n], v[m])
                flags |= f
            words = (words + [nop] + [forms[0][0]] * 8)[:8]
            cases.append((words, 0, 0, regs))
            want.append((0 if count else -1, 4 * count, flags, [(x & M64, x >> 64) for x in v]))
        for (rc, fpsr, _, pc, _, q), w in zip(self.run_code(cases), want):
            self.assertEqual((rc, pc, fpsr, q[:4]), w)

    def test_fcma_reserved_refused(self):
        words = [0x2E00C400, 0x6E00E400, 0x2EC0C400, 0x2EC0E400,  # size 0; .1d
                 0x2F001000, 0x6FC01000, 0x2F801000, 0x6FA01000, 0x2F401800,  # size 0, .2d; .2s; L set; .4h[2]
                 0x0E60EC00, 0x4EE0EC00, 0x0E20E800 ^ 0x2000, 0x0E20CC00, 0x2E20EC00,  # FMLAL's neighbours
                 0x0F400000, 0x0F802000, 0x0FC00000, 0x4E20CC00, 0x4E20D400]  # FMLA and FADD run natively
        for (rc, fpsr, _, _, q), word in zip(self.run_words([(w, 0, {}) for w in words]), words):
            self.assertEqual((rc, fpsr), (-1, 0), hex(word))

    def test_other_words_untouched(self):
        (rc, fpsr, _, _, q), = self.run_words([(0xD503201F, 0, {})])  # NOP
        self.assertEqual(rc, -1)
        self.assertEqual(fpsr, 0)


def probe_cases():
    """Expected output lines of el0_simd_probe.c, case by case."""
    n, m, a = (0x0123456789ABCDEF, 0xFEDCBA9876543210), (0x0F0F0F0F0F0F0F0F, 0xF00FF00FF00FF00F), \
        (0x3333333333333333, 0xAAAAAAAAAAAAAAAA)
    rol = lambda v, s: ((v << s) | (v >> (64 - s))) & M64  # noqa: E731
    vec = [
        (tuple(n[i] ^ m[i] ^ a[i] for i in (0, 1)), 0),
        (tuple(n[i] ^ (m[i] & ~a[i] & M64) for i in (0, 1)), 0),
        (tuple(n[i] ^ rol(m[i], 1) for i in (0, 1)), 0),
        (tuple(rol(n[i] ^ m[i], 64 - 13) for i in (0, 1)), 0),
    ]
    for bits, x, n64, rm in ((0x41E0000000100000, 0, 0, 3), (0xC1E0000000100000, 0, 0, 3),
                             (0xBFD3333333333333, 1, 0, 0), (0x4004000000000000, 1, 1, 0)):
        r, f = ref_frint(bits, 1, 64 if n64 else 32, rm if x else 3, False)
        vec.append(((r, 0), f))
    lanes = [ref_frint(b, 0, 32, 1, False) for b in (0xBF000000, 0x40200000, 0xCF000001, 0x5F000000)]
    vec.append(((lanes[0][0] | lanes[1][0] << 32, lanes[2][0] | lanes[3][0] << 32),
                lanes[0][1] | lanes[1][1] | lanes[2][1] | lanes[3][1]))
    d = [ref_frint(b, 1, 64, 3, False) for b in (0xC3E0000000000000, 0x43E0000000000000)]
    vec.append(((d[0][0], d[1][0]), d[0][1] | d[1][1]))
    r, f = ref_frint(0, 0, 64, 3, False)
    vec.append(((r, 0), f))
    lines = [f"{k} {q[0]:016x} {q[1]:016x} fpsr={f:x} nzcv=0 w8=5a5a" for k, (q, f) in enumerate(vec)]
    for k, bits in enumerate((0x41E0000000100000, 0xC1E0000000100000, 0x4004000000000000, 0x7FF8000000000000), 11):
        wd, z, f = ref_fjcvtzs(bits)
        lines.append(f"{k} {'a5' * 8} {'a5' * 8} fpsr={f:x} nzcv={4 if z else 0:x} w8={wd:x}")
    return lines


if __name__ == "__main__" and len(sys.argv) == 3 and sys.argv[1] == "--check-probe":
    got = Path(sys.argv[2]).read_text().splitlines()
    bad = 0
    for k, want in enumerate(probe_cases()):
        line = got[k] if k < len(got) else "(missing)"
        ok = line == want
        bad += not ok
        print(("ok   " if ok else "FAIL ") + line + ("" if ok else f"\n     want {want}"))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    unittest.main()
