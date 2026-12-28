/* SPDX-License-Identifier: MIT
 *
 * x86 scalar SSE results for Rosetta 2 translated code on the Cortex-A76.
 *
 * Rosetta translates addsd, minss, cmpltsd, roundsd, cvtsd2ss and friends into single AArch64 scalar FP
 * instructions that write the XMM register directly (fadd d0, d0, d1). It relies on the alternate FP mode
 * that Apple cores enable for translated threads (FEAT_AFP's FPCR.NEP and FPCR.AH are the architectural
 * equivalent): the bits above the scalar result are kept, as x86 does, and NaN, min/max and underflow
 * results follow x86. The A76 has neither: it zeroes bits 64..127 (32..127 for single precision) and follows
 * standard Arm rules. A patched translator (rosetta_nep_patch.py) emits these instructions as UNALLOCATED
 * variants that keep every operand field; they trap to the shim, which computes what an M1 computes.
 *
 * Marker encodings (original -> marker; all UNDEFINED on ARMv8.2, all still decoded by Rosetta's own
 * state-recovery decoder because the changed bits are outside its masks):
 *   FP data-processing, 2 source: FMUL FDIV FADD FSUB FMAX FMIN, single or double. Bit 31 (M) set.
 *     1001_1110_00t1_mmmm_oooo_10nn_nnnd_dddd   mask 0xffa00c00 match 0x9e200800, opcode 0..5
 *   FP data-processing, 1 source, Rd == Rn: FSQRT, FCVT single<->double, FRINTN/P/M/Z/A/X/I. Bit 31 set.
 *     1001_1110_00t1_oooo_oo10_000n_nnnn_dddd   mask 0xffa07c00 match 0x9e204000
 *   AdvSIMD scalar compare (register), Rd == Rm: opcode field 11100, U and E select the compare.
 *     FCMEQ (U=0 E=0) -> E=1                    mask 0xffa0fc00 match 0x5ea0e400
 *     FCMGE (U=1 E=0) -> U=0, opcode 11101      mask 0xffa0fc00 match 0x5e20ec00
 *     FCMGT (U=1 E=1) -> U=0, opcode 11101      mask 0xffa0fc00 match 0x5ea0ec00
 *   Estimates (rcpps, rsqrtps, rcpss, rsqrtss), U = 1 for the square root:
 *     FRECPE/FRSQRTE Vd.4S -> Q=0, sz=1         mask 0xdffffc00 match 0x0ee1d800
 *     FRECPE/FRSQRTE Sd    -> opcode 11110      mask 0xdffffc00 match 0x5ea1e800
 *
 * Results (checked against an M1 running the same x86 code, insncheck/sselanes.c, and against an x86 SSE
 * unit, tests/test_nep_emulate.c):
 *   - Bits above the element: from Vn for 2-source operations, from Vd for 1-source operations and compares
 *     (Rosetta emits those only with Rd == Rn or Rd == Rm, so the choice is never ambiguous).
 *   - add/sub/mul/div/sqrt/convert/round: IEEE 754 in the FPCR rounding mode. If an input is a NaN the
 *     result is the first NaN operand, quieted. An invalid operation gives the x86 default NaN (sign bit set).
 *     A result is tiny if it is below the smallest normal after rounding (x86; Arm checks before rounding).
 *   - min/max: the second operand unless the first is strictly smaller (min) or larger (max), so NaN inputs
 *     and equal zeros return the second operand unchanged. Any NaN input raises IOC.
 *   - compares: all-ones or zero element. FCMEQ raises IOC only for a signalling NaN, FCMGE/FCMGT for any NaN.
 * FPCR.DN is not used. FPCR.FZ stands for MXCSR's FTZ and DAZ, see nep_afpcr.
 *
 * x86 PF after an FP compare. Rosetta translates ucomisd/comisd as FCMP + AXFLAG and reads PF (jp, setp,
 * cmovp, lahf, pushf) from NZCV bit 26, which Apple cores set for "unordered" and which is RES0 on every
 * other Arm core: on the A76 PF is always 0, so a NaN compares equal to everything (Node's Math.trunc(NaN)
 * gave -2^31 and Buffer.toString('hex') threw "Index out of range"). The patched translator reads bit 28 (V)
 * instead, as UBFX Wd, Wn, #28, #1 after MRS Xn, NZCV. FCMP sets V only for "unordered" and AXFLAG would clear
 * it, so for translated threads the shim's AXFLAG keeps V (nep_axflag_keep_unordered). Integer PF (after
 * add, cmp, test) then reads as x86 OF instead of the A76's constant 0: wrong either way, and nothing that
 * branches on integer parity was seen in Rosetta's output for compiled code. x86 OF reads 1 after an
 * unordered ucomisd instead of 0; no compiler reads OF after ucomisd.
 *
 * Integer-only C: the EL1 shim must not touch live SIMD&FP registers, EL0's are in the saved context. (fcma_fp.S
 * may, because it puts them back.) No FADD could give these results anyway: the A76 has only the Arm rules.
 */
#ifndef MALUM_NEP_EMULATE_H
#define MALUM_NEP_EMULATE_H

#include <stdint.h>

/* Included from el0_translate.h after read_qreg/write_qreg and the CTX_FPSR/FPCR offsets. */

enum nep_kind { NEP_NONE, NEP_ARITH2, NEP_MINMAX, NEP_UNARY, NEP_FCMEQ, NEP_FCMGE, NEP_FCMGT };

/* The estimate markers; bit 29 is set for the square root. */
#define NEP_ESTIMATE_4S 0x0ee1d800u
#define NEP_ESTIMATE_S 0x5ea1e800u

#define NEP_IOC 0x01u
#define NEP_DZC 0x02u
#define NEP_OFC 0x04u
#define NEP_UFC 0x08u
#define NEP_IXC 0x10u

/* FPCR.RMode, and the FRINT modes that reuse its numbering (FRINTA is 4). */
#define NEP_RN 0u
#define NEP_RP 1u
#define NEP_RM 2u
#define NEP_RZ 3u
#define NEP_RA 4u

/* FP 1-source opcodes (bits 20:15) the translator hook marks: FSQRT 3, FCVT to single 4, to double 5,
 * FRINTN 8, FRINTP 9, FRINTM 10, FRINTZ 11, FRINTA 12, FRINTX 14, FRINTI 15. */
#define NEP_UNARY_OPCODES 0xdf38u

static inline enum nep_kind nep_decode(uint32_t w) {
    if ((w & 0xffa00c00u) == 0x9e200800u) {
        uint32_t opc = (w >> 12) & 15u;
        if (opc <= 3u) return NEP_ARITH2;
        if (opc <= 5u) return NEP_MINMAX;
        return NEP_NONE;
    }
    if ((w & 0xffa07c00u) == 0x9e204000u) {
        uint32_t opc = (w >> 15) & 63u;
        uint32_t dbl = (w >> 22) & 1u;
        if (opc > 15u || ((NEP_UNARY_OPCODES >> opc) & 1u) == 0u) return NEP_NONE;
        if ((opc == 4u && !dbl) || (opc == 5u && dbl)) return NEP_NONE; /* FCVT to its own precision */
        return NEP_UNARY;
    }
    switch (w & 0xffa0fc00u) {
    case 0x5ea0e400u:
        return NEP_FCMEQ;
    case 0x5e20ec00u:
        return NEP_FCMGE;
    case 0x5ea0ec00u:
        return NEP_FCMGT;
    default:
        return NEP_NONE;
    }
}

static inline uint64_t nep_sign_bit(int dbl) {
    return dbl ? (1ULL << 63) : (1ULL << 31);
}
static inline uint64_t nep_inf(int dbl) {
    return dbl ? 0x7ff0000000000000ULL : 0x7f800000ULL;
}
static inline uint64_t nep_default_nan(int dbl) {
    return dbl ? 0xfff8000000000000ULL : 0xffc00000ULL;
}
static inline int nep_is_nan(uint64_t v, int dbl) {
    return dbl ? (v & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL : (v & 0x7fffffffu) > 0x7f800000u;
}
static inline int nep_is_snan(uint64_t v, int dbl) {
    return nep_is_nan(v, dbl) && (v & (dbl ? (1ULL << 51) : (1ULL << 22))) == 0ULL;
}
static inline uint64_t nep_quiet(uint64_t v, int dbl) {
    return v | (dbl ? (1ULL << 51) : (1ULL << 22));
}

/* Ordered comparison of two non-NaN values: -1 a < b, 0 equal (+0 == -0), 1 a > b. */
static inline int nep_cmp(uint64_t a, uint64_t b, int dbl) {
    const uint64_t sign = nep_sign_bit(dbl);
    const uint64_t mag = sign - 1u;
    const uint64_t ma = a & mag, mb = b & mag;
    if (ma == 0u && mb == 0u) return 0;
    const int na = (a & sign) != 0u, nb = (b & sign) != 0u;
    if (na != nb) return na ? -1 : 1;
    if (ma == mb) return 0;
    return ((ma < mb) != na) ? -1 : 1;
}

/* ---- software IEEE arithmetic on binary32 (dbl = 0) and binary64 (dbl = 1) bit patterns ---- */

typedef unsigned __int128 nep_u128;

/* Variable 128-bit shifts, 0 <= n < 128, without the libgcc helpers GCC would call (the shim has none). */
static inline nep_u128 nep_shl(nep_u128 x, int n) {
    uint64_t hi = (uint64_t)(x >> 64), lo = (uint64_t)x;
    if (n >= 64) {
        hi = lo << (n - 64);
        lo = 0u;
    } else if (n > 0) {
        hi = (hi << n) | (lo >> (64 - n));
        lo <<= n;
    }
    return ((nep_u128)hi << 64) | lo;
}
static inline nep_u128 nep_shr(nep_u128 x, int n) {
    uint64_t hi = (uint64_t)(x >> 64), lo = (uint64_t)x;
    if (n >= 64) {
        lo = hi >> (n - 64);
        hi = 0u;
    } else if (n > 0) {
        lo = (lo >> n) | (hi << (64 - n));
        hi >>= n;
    }
    return ((nep_u128)hi << 64) | lo;
}

/* A finite non-zero value as m * 2^(e - 62) with m in [2^62, 2^63). */
static inline void nep_unpack(uint64_t v, int dbl, int *e, uint64_t *m) {
    const int p = dbl ? 53 : 24, bias = dbl ? 1023 : 127;
    const uint64_t frac = v & ((1ULL << (p - 1)) - 1u);
    const int be = (int)((v >> (p - 1)) & (dbl ? 0x7ffu : 0xffu));
    const uint64_t sig = be ? frac | (1ULL << (p - 1)) : frac;
    const int ex = (be ? be : 1) - bias - (p - 1); /* value = sig * 2^ex */
    const int sh = __builtin_clzll(sig) - 1;
    *m = sig << sh;
    *e = ex - sh + 62;
}

static inline int nep_round_up(uint64_t q, uint64_t rem, uint64_t half, int sticky, int sign, uint32_t rm) {
    switch (rm) {
    case NEP_RN:
        return rem > half || (rem == half && (sticky || (q & 1u)));
    case NEP_RP:
        return (rem || sticky) && !sign;
    case NEP_RM:
        return (rem || sticky) && sign;
    default:
        return 0;
    }
}

/* Rounds sign * (m + sticky) * 2^(e - 62), m in [2^62, 2^63), to the format. sticky means a non-zero
 * fraction below m's bit 0. */
static inline uint64_t nep_round_pack(int sign, int e, uint64_t m, int sticky, uint32_t rm, int dbl,
                                      uint32_t *flags) {
    const int p = dbl ? 53 : 24, bias = dbl ? 1023 : 127, emin = 1 - bias;
    const int s = 63 - p; /* bits of m below the result's last place */
    const uint64_t mask = (1ULL << s) - 1u, half = 1ULL << (s - 1);
    const uint64_t sbit = sign ? nep_sign_bit(dbl) : 0u;
    uint64_t q = m >> s, rem = m & mask;
    if (e < emin) {
        /* Tiny unless rounding to p bits, exponent unbounded, reaches 2^emin. */
        const int tiny =
            !(e == emin - 1 && q + (uint64_t)nep_round_up(q, rem, half, sticky, sign, rm) == (1ULL << p));
        const int d = emin - e;
        if (d >= 63) {
            sticky |= m != 0u;
            m = 0u;
        } else {
            sticky |= (m & ((1ULL << d) - 1u)) != 0u;
            m >>= d;
        }
        q = m >> s;
        rem = m & mask;
        if (rem || sticky) *flags |= tiny ? (NEP_UFC | NEP_IXC) : NEP_IXC;
        q += (uint64_t)nep_round_up(q, rem, half, sticky, sign, rm);
        return sbit | q; /* a subnormal, or the smallest normal if rounding carried into bit p - 1 */
    }
    if (rem || sticky) *flags |= NEP_IXC;
    q += (uint64_t)nep_round_up(q, rem, half, sticky, sign, rm);
    if (q >> p) {
        q >>= 1;
        e++;
    }
    if (e > bias) {
        *flags |= NEP_OFC | NEP_IXC;
        const int to_inf = rm == NEP_RN || (rm == NEP_RP && !sign) || (rm == NEP_RM && sign);
        return sbit | (to_inf ? nep_inf(dbl) : nep_inf(dbl) - 1u);
    }
    return sbit | ((uint64_t)(e + bias) << (p - 1)) | (q & ((1ULL << (p - 1)) - 1u));
}

/* Normalizes M (non-zero, value M * 2^(e - 126)) to a 64-bit m for nep_round_pack. */
static inline uint64_t nep_round_wide(int sign, int e, nep_u128 M, int sticky, uint32_t rm, int dbl,
                                      uint32_t *flags) {
    const uint64_t hi = (uint64_t)(M >> 64), lo = (uint64_t)M;
    const int lead = hi ? 127 - __builtin_clzll(hi) : 63 - __builtin_clzll(lo);
    if (lead == 127) {
        sticky |= (int)(lo & 1u);
        M >>= 1;
        e++;
    } else if (lead < 126) {
        M = nep_shl(M, 126 - lead);
        e -= 126 - lead;
    }
    sticky |= (uint64_t)M != 0u;
    return nep_round_pack(sign, e, (uint64_t)(M >> 64), sticky, rm, dbl, flags);
}

static inline uint64_t nep_soft_add(uint64_t a, uint64_t b, int sub, uint32_t rm, int dbl, uint32_t *flags) {
    const uint64_t sb = nep_sign_bit(dbl), mag = sb - 1u, inf = nep_inf(dbl);
    if (sub) b ^= sb;
    int sa = (a & sb) != 0u, sg = (b & sb) != 0u;
    if ((a & mag) == inf || (b & mag) == inf) {
        if ((a & mag) == inf && (b & mag) == inf && sa != sg) {
            *flags |= NEP_IOC;
            return nep_default_nan(dbl);
        }
        return (a & mag) == inf ? a : b;
    }
    if ((a & mag) == 0u && (b & mag) == 0u) return (sa && sg) || (sa != sg && rm == NEP_RM) ? sb : 0u;
    if ((a & mag) == 0u) return b;
    if ((b & mag) == 0u) return a;
    int ea, eb;
    uint64_t ma, mb;
    nep_unpack(a, dbl, &ea, &ma);
    nep_unpack(b, dbl, &eb, &mb);
    if (ea < eb || (ea == eb && ma < mb)) { /* make |a| >= |b| */
        int ti = ea;
        uint64_t tm = ma;
        ea = eb, ma = mb, eb = ti, mb = tm;
        ti = sa, sa = sg, sg = ti;
    }
    const nep_u128 A = (nep_u128)ma << 64;
    nep_u128 B = (nep_u128)mb << 64;
    const int d = ea - eb;
    int sticky = 0;
    if (d >= 128) {
        B = 0u;
        sticky = 1;
    } else if (d > 0) {
        const nep_u128 kept = nep_shr(B, d);
        sticky = nep_shl(kept, d) != B;
        B = kept;
    }
    nep_u128 M;
    if (sa == sg) {
        M = A + B;
    } else {
        M = A - B - (nep_u128)sticky; /* the true value is in (M, M + 1) when sticky */
        if (M == 0u) return rm == NEP_RM ? sb : 0u;
    }
    return nep_round_wide(sa, ea, M, sticky, rm, dbl, flags);
}

static inline uint64_t nep_soft_mul(uint64_t a, uint64_t b, uint32_t rm, int dbl, uint32_t *flags) {
    const uint64_t sb = nep_sign_bit(dbl), mag = sb - 1u, inf = nep_inf(dbl);
    const int sign = ((a ^ b) & sb) != 0u;
    if ((a & mag) == inf || (b & mag) == inf) {
        if ((a & mag) == 0u || (b & mag) == 0u) {
            *flags |= NEP_IOC;
            return nep_default_nan(dbl);
        }
        return (sign ? sb : 0u) | inf;
    }
    if ((a & mag) == 0u || (b & mag) == 0u) return sign ? sb : 0u;
    int ea, eb;
    uint64_t ma, mb;
    nep_unpack(a, dbl, &ea, &ma);
    nep_unpack(b, dbl, &eb, &mb);
    /* ma * mb is in [2^124, 2^126): value = P * 2^(ea + eb - 124) */
    const nep_u128 P = (nep_u128)ma * mb;
    return nep_round_wide(sign, ea + eb + 2, P, 0, rm, dbl, flags);
}

static inline uint64_t nep_soft_div(uint64_t a, uint64_t b, uint32_t rm, int dbl, uint32_t *flags) {
    const uint64_t sb = nep_sign_bit(dbl), mag = sb - 1u, inf = nep_inf(dbl);
    const uint64_t sbit = ((a ^ b) & sb) ? sb : 0u;
    if ((a & mag) == inf) {
        if ((b & mag) == inf) {
            *flags |= NEP_IOC;
            return nep_default_nan(dbl);
        }
        return sbit | inf;
    }
    if ((b & mag) == inf) return sbit;
    if ((b & mag) == 0u) {
        if ((a & mag) == 0u) {
            *flags |= NEP_IOC;
            return nep_default_nan(dbl);
        }
        *flags |= NEP_DZC;
        return sbit | inf;
    }
    if ((a & mag) == 0u) return sbit;
    int ea, eb;
    uint64_t ma, mb;
    nep_unpack(a, dbl, &ea, &ma);
    nep_unpack(b, dbl, &eb, &mb);
    uint64_t q;
    int e = ea - eb, sticky;
    if (!dbl) {
        /* Binary32: ma and mb have 39 trailing zero bits, d in [2^23, 2^24). */
        const uint64_t d = mb >> 39;
        const uint64_t q40 = ma / d;
        const uint64_t r0 = ma - q40 * d;
        const uint64_t q24 = (r0 << 24) / d;
        const uint64_t rem = (r0 << 24) - q24 * d;
        q = (q40 << 24) | q24;
        sticky = rem != 0u;
    } else {
        /* Binary64: exact floor((ma << 63) / mb) using 64-bit div only (no __udivti3). Both
         * estimates divide by a rounded-up divisor, so they are never too large; the first
         * correction loop runs at most twice and the second at most four times. */
        const uint64_t dh = (mb >> 31) + 1ULL;
        const uint64_t d32 = (mb >> 32) + 1ULL;
        const nep_u128 num = (nep_u128)ma << 63;
        const nep_u128 mb_hi = (nep_u128)mb << 32;
        uint64_t q1 = ma / dh;
        q = q1 << 32;
        nep_u128 r = num - (nep_u128)q * mb;
        while (r >= mb_hi) {
            r -= mb_hi;
            q += 1ULL << 32;
        }
        const uint64_t q2 = (uint64_t)(r >> 32) / d32;
        q += q2;
        r -= (nep_u128)q2 * mb;
        while (r >= mb) {
            r -= mb;
            q++;
        }
        sticky = r != 0u;
    }
    if (q >> 63) {
        sticky |= (int)(q & 1u);
        q >>= 1;
    } else {
        e--;
    }
    return nep_round_pack(sbit != 0u, e, q, sticky, rm, dbl, flags);
}

static inline uint64_t nep_soft_sqrt(uint64_t a, uint32_t rm, int dbl, uint32_t *flags) {
    const uint64_t sb = nep_sign_bit(dbl), mag = sb - 1u;
    if ((a & mag) == 0u) return a;
    if (a & sb) {
        *flags |= NEP_IOC;
        return nep_default_nan(dbl);
    }
    if (a == nep_inf(dbl)) return a;
    int ea;
    uint64_t ma;
    nep_unpack(a, dbl, &ea, &ma);
    const int odd = ea & 1;
    if (!dbl) {
        /* Binary32: sig = ma >> 39 in [2^23, 2^24); rem = sig << (27 + odd) in [2^50, 2^52). The
         * radicand of the 128-bit form below is this one times 2^74, so its root is this 26-bit
         * one times 2^37 plus bits far below the last place, which only matter as "inexact". */
        uint64_t rem = (ma >> 39) << (27 + odd), res = 0u, bit = 1ULL << 50;
        while (bit) {
            if (rem >= res + bit) {
                rem -= res + bit;
                res = (res >> 1) + bit;
            } else {
                res >>= 1;
            }
            bit >>= 2;
        }
        return nep_round_pack(0, (ea - odd) / 2, res << 37, rem != 0u, rm, dbl, flags);
    }
    nep_u128 rem = nep_shl((nep_u128)ma, 62 + odd), res = 0u, bit = (nep_u128)1 << 126;
    while (bit > rem)
        bit >>= 2;
    while (bit) {
        if (rem >= res + bit) {
            rem -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return nep_round_pack(0, (ea - odd) / 2, (uint64_t)res, rem != 0u, rm, dbl, flags);
}

/* FCVT between binary64 (dbl = 1 source) and binary32. NaNs are handled by the caller. */
static inline uint64_t nep_soft_cvt(uint64_t a, int from_dbl, uint32_t rm, uint32_t *flags) {
    const uint64_t sb = nep_sign_bit(from_dbl), mag = sb - 1u;
    const int sign = (a & sb) != 0u;
    const uint64_t out_sign = sign ? nep_sign_bit(!from_dbl) : 0u;
    if ((a & mag) == 0u) return out_sign;
    if ((a & mag) == nep_inf(from_dbl)) return out_sign | nep_inf(!from_dbl);
    int e;
    uint64_t m;
    nep_unpack(a, from_dbl, &e, &m);
    return nep_round_pack(sign, e, m, 0, rm, !from_dbl, flags);
}

/* FRINT in mode NEP_RN/RP/RM/RZ/RA; raises IXC for an inexact result only when asked (FRINTX). */
static inline uint64_t nep_soft_frint(uint64_t a, uint32_t mode, int raise_ixc, int dbl, uint32_t *flags) {
    const int p = dbl ? 53 : 24, bias = dbl ? 1023 : 127;
    const uint64_t sb = nep_sign_bit(dbl), mag = sb - 1u;
    const int sign = (a & sb) != 0u;
    const int be = (int)((a & mag) >> (p - 1));
    if (be >= bias + p - 1 || (a & mag) == 0u) return a; /* already integral, or infinite, or zero */
    uint64_t r;
    int up;
    if (be < bias) { /* 0 < |a| < 1 */
        const int ge_half = be == bias - 1, gt_half = ge_half && (a & ((1ULL << (p - 1)) - 1u)) != 0u;
        switch (mode) {
        case NEP_RN:
            up = gt_half;
            break;
        case NEP_RA:
            up = ge_half;
            break;
        case NEP_RP:
            up = !sign;
            break;
        case NEP_RM:
            up = sign;
            break;
        default:
            up = 0;
            break;
        }
        r = (a & sb) | (up ? (uint64_t)bias << (p - 1) : 0u);
    } else {
        const int n = bias + p - 1 - be; /* fraction bits, 1 .. p - 1 */
        const uint64_t mask = (1ULL << n) - 1u, half = 1ULL << (n - 1), rem = a & mask, t = a & ~mask;
        switch (mode) {
        case NEP_RN:
            up = rem > half || (rem == half && ((t >> n) & 1u));
            break;
        case NEP_RA:
            up = rem >= half;
            break;
        case NEP_RP:
            up = rem && !sign;
            break;
        case NEP_RM:
            up = rem && sign;
            break;
        default:
            up = 0;
            break;
        }
        r = up ? t + (1ULL << n) : t; /* a carry out of the fraction bumps the exponent, as it should */
    }
    if (raise_ixc && r != a) *flags |= NEP_IXC;
    return r;
}

/* The x86 result of a 2-source operation with a NaN input: the first NaN, quieted. */
static inline uint64_t nep_nan2(uint64_t a, uint64_t b, int dbl, uint32_t *flags) {
    if (nep_is_snan(a, dbl) || nep_is_snan(b, dbl)) *flags |= NEP_IOC;
    return nep_quiet(nep_is_nan(a, dbl) ? a : b, dbl);
}

/* FP 1-source opcode `opc` on a (precision dbl). Returns the result in the result's precision. */
static inline uint64_t nep_unary(uint32_t opc, uint64_t a, uint32_t rm, int dbl, uint32_t *flags) {
    if (nep_is_nan(a, dbl)) {
        if (nep_is_snan(a, dbl)) *flags |= NEP_IOC;
        a = nep_quiet(a, dbl);
        if (opc == 4u) return ((a >> 32) & 0x80000000u) | 0x7f800000u | ((a >> 29) & 0x7fffffu);
        if (opc == 5u) return ((a & 0x80000000u) << 32) | 0x7ff0000000000000ULL | ((a & 0x7fffffu) << 29);
        return a;
    }
    switch (opc) {
    case 3u:
        return nep_soft_sqrt(a, rm, dbl, flags);
    case 4u:
    case 5u:
        return nep_soft_cvt(a, dbl, rm, flags);
    case 12u:
        return nep_soft_frint(a, NEP_RA, 0, dbl, flags);
    case 14u:
        return nep_soft_frint(a, rm, 1, dbl, flags);
    case 15u:
        return nep_soft_frint(a, rm, 0, dbl, flags);
    default: /* 8..11: FRINTN, FRINTP, FRINTM, FRINTZ */
        return nep_soft_frint(a, opc - 8u, 0, dbl, flags);
    }
}

/* RCPPS / RSQRTPS on one binary32 value, as an M1 computes them for a translated thread: the exact value for the
 * middle of the input's step (12 fraction bits), rounded to 12 fraction bits. Like FEAT_RPRES's estimates, where
 * the A76's own FRECPE and FRSQRTE have 8. No flags. Checked against an M1 for every fraction. */
static inline uint32_t nep_rcp_estimate(uint32_t v) {
    const uint32_t sign = v & 0x80000000u, e = (v >> 23) & 0xffu;
    if (nep_is_nan(v, 0)) return (uint32_t)nep_quiet(v, 0);
    if (e == 0u) return sign | 0x7f800000u; /* zeros, and denormals too */
    if (e >= 253u) return sign;             /* the result would be denormal */
    const uint32_t mid = 8193u + 2u * ((v >> 11) & 0xfffu);
    const uint32_t r = ((1u << 27) / mid + 1u) >> 1; /* 4096 .. 8191 */
    return sign | ((253u - e) << 23) | ((r - 4096u) << 11);
}

static inline uint32_t nep_rsqrt_estimate(uint32_t v) {
    /* 8192 / sqrt(1 + k/64) and 8192 / sqrt(2 + k/32) */
    static const uint16_t knots[2][65] = {
        {8192, 8129, 8067, 8006, 7947, 7890, 7833, 7778, 7723, 7670, 7618, 7567, 7517, 7469, 7420, 7373, 7327,
         7282, 7237, 7194, 7151, 7108, 7067, 7026, 6986, 6947, 6908, 6870, 6833, 6796, 6760, 6724, 6689, 6654,
         6620, 6587, 6554, 6521, 6489, 6457, 6426, 6396, 6365, 6336, 6306, 6277, 6249, 6220, 6193, 6165, 6138,
         6111, 6085, 6059, 6033, 6008, 5983, 5958, 5933, 5909, 5885, 5862, 5838, 5815, 5793},
        {5793, 5748, 5704, 5661, 5620, 5579, 5539, 5500, 5461, 5424, 5387, 5351, 5316, 5281, 5247, 5214, 5181,
         5149, 5118, 5087, 5056, 5026, 4997, 4968, 4940, 4912, 4885, 4858, 4831, 4805, 4780, 4754, 4730, 4705,
         4681, 4657, 4634, 4611, 4588, 4566, 4544, 4522, 4501, 4480, 4459, 4439, 4418, 4398, 4379, 4359, 4340,
         4321, 4303, 4284, 4266, 4248, 4230, 4213, 4196, 4178, 4162, 4145, 4128, 4112, 4096},
    };
    const uint32_t sign = v & 0x80000000u, e = (v >> 23) & 0xffu;
    if (nep_is_nan(v, 0)) return (uint32_t)nep_quiet(v, 0);
    if (e == 0u) return sign | 0x7f800000u;
    if (sign) return (uint32_t)nep_default_nan(0);
    if (e == 255u) return 0u;
    const uint32_t i = (v >> 11) & 0xfffu, wide = (e & 1u) ^ 1u; /* the value is in [2, 4) */
    const uint16_t *const k = &knots[wide][i >> 6];
    uint32_t r = k[0] - ((uint32_t)(k[0] - k[1]) * (i & 63u) >> 6);
    /* The largest r with (r - 1/2) * sqrt(mid) <= 8192. The line between two knots is off by one at most. */
    const uint64_t mid = (uint64_t)(8193u + 2u * i) << wide;
    while ((uint64_t)(2u * r - 1u) * (2u * r - 1u) * mid > (1ULL << 41))
        r--;
    while ((uint64_t)(2u * r + 1u) * (2u * r + 1u) * mid <= (1ULL << 41))
        r++;
    return (((380u - e) >> 1) << 23) + ((r - 4096u) << 11); /* r = 8192 carries into the exponent */
}

/* The estimate markers on register values: v = Vn in, Vd out. Returns 0, v untouched, for any other word. */
static inline int nep_estimate_regs(uint32_t w, uint64_t v[2]) {
    const uint32_t form = w & 0xdffffc00u;
    if (form != NEP_ESTIMATE_4S && form != NEP_ESTIMATE_S) return 0;
    const uint32_t root = w & 0x20000000u;
    const int lanes = form == NEP_ESTIMATE_4S ? 4 : 1;
    uint64_t out[2] = {0u, 0u};
    for (int i = 0; i < lanes; i++) {
        const uint32_t x = (uint32_t)(v[i >> 1] >> (32 * (i & 1)));
        out[i >> 1] |= (uint64_t)(root ? nep_rsqrt_estimate(x) : nep_rcp_estimate(x)) << (32 * (i & 1));
    }
    v[0] = out[0];
    v[1] = out[1];
    return 1;
}

/* Apple's AFPCR_EL0 (S3_6_C15_C2_5), where Rosetta keeps MXCSR's DAZ (bit 0) and FTZ (bit 1). The A76 has no such
 * register. FPCR.FZ is the closest it has when both are on: it flushes denormal inputs and results. With only one
 * of them on nothing is flushed. ldmxcsr writes AFPCR and then FPCR with FZ clear, so both writes are done here;
 * next is the word after w, or 0. */
#define NEP_FPCR_FZ (1u << 24)
static inline int nep_afpcr(arm_saved_state64_t *ss, uint32_t w, uint32_t next) {
    if ((w & 0xffdfffe0u) != 0xd51ef2a0u) return SHIM_UNHANDLED;
    if (!neon_state_ok(ss)) return SHIM_UNHANDLED;
    volatile uint32_t *fpcr = (volatile uint32_t *)((uint8_t *)ss + CTX_FPCR_OFF);
    ss->pc += 4ULL;
    if (w & (1u << 21)) {
        set_reg(ss, w & 31u, (*fpcr & NEP_FPCR_FZ) ? 3ULL : 0ULL);
        return SHIM_HANDLED;
    }
    const uint32_t fz = (get_reg(ss, w & 31u) & 3ULL) == 3ULL ? NEP_FPCR_FZ : 0u;
    uint32_t value = *fpcr;
    if ((next & 0xffffffe0u) == 0xd51b4400u) { /* MSR FPCR, Xt */
        value = (uint32_t)get_reg(ss, next & 31u);
        ss->pc += 4ULL;
    }
    *fpcr = (value & ~NEP_FPCR_FZ) | fz;
    return SHIM_HANDLED;
}

/* A denormal becomes a zero with its sign. */
static inline int nep_flush(uint64_t *v, int dbl) {
    const uint64_t mag = *v & (nep_sign_bit(dbl) - 1u);
    if (mag == 0u || mag >= (dbl ? 1ULL << 52 : 1ULL << 23)) return 0;
    *v &= nep_sign_bit(dbl);
    return 1;
}

/* Emulates one marked instruction on the saved context and advances PC. Returns SHIM_UNHANDLED, with the
 * state untouched, for any other word or when the context has no NEON save area. */
static inline int nep_emulate(arm_saved_state64_t *ss, uint32_t w) {
    const enum nep_kind kind = nep_decode(w);
    if (!neon_state_ok(ss)) return SHIM_UNHANDLED;
    const uint32_t rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
    if (kind == NEP_NONE) {
        uint64_t v[2];
        read_qreg(ss, rn, v);
        if (!nep_estimate_regs(w, v)) return SHIM_UNHANDLED;
        write_qreg(ss, rd, v);
        ss->pc += 4ULL;
        return SHIM_HANDLED;
    }
    const uint32_t opc1 = (w >> 15) & 63u;
    /* Element size of the inputs: ftype (bit 22) for FP data-processing, sz (bit 22) for compares. */
    const int dbl = (int)((w >> 22) & 1u);
    const uint32_t fpcr = *(const volatile uint32_t *)((const uint8_t *)ss + CTX_FPCR_OFF);
    const uint32_t rmode = (fpcr >> 22) & 3u;
    uint64_t vn[2], vm[2], vd[2];
    read_qreg(ss, rn, vn);
    read_qreg(ss, rm, vm);
    read_qreg(ss, rd, vd);
    const uint64_t lane_mask = dbl ? ~0ULL : 0xffffffffULL;
    uint64_t a = vn[0] & lane_mask, b = vm[0] & lane_mask;
    if (fpcr & NEP_FPCR_FZ) {
        nep_flush(&a, dbl);
        nep_flush(&b, dbl);
    }
    uint64_t res;
    uint32_t flags = 0u;
    int res_dbl = dbl; /* element size of the result */
    uint64_t out[2] = {vd[0], vd[1]};

    if (kind == NEP_ARITH2) {
        const uint32_t opc = (w >> 12) & 15u;
        if (nep_is_nan(a, dbl) || nep_is_nan(b, dbl))
            res = nep_nan2(a, b, dbl, &flags);
        else if (opc == 0u)
            res = nep_soft_mul(a, b, rmode, dbl, &flags);
        else if (opc == 1u)
            res = nep_soft_div(a, b, rmode, dbl, &flags);
        else
            res = nep_soft_add(a, b, opc == 3u, rmode, dbl, &flags);
        out[0] = vn[0];
        out[1] = vn[1];
    } else if (kind == NEP_MINMAX) {
        const int is_min = ((w >> 12) & 15u) == 5u;
        if (nep_is_nan(a, dbl) || nep_is_nan(b, dbl)) {
            flags = NEP_IOC;
            res = b;
        } else {
            const int c = nep_cmp(a, b, dbl);
            res = (is_min ? c < 0 : c > 0) ? a : b;
        }
        out[0] = vn[0];
        out[1] = vn[1];
    } else if (kind == NEP_UNARY) {
        if (opc1 == 4u || opc1 == 5u) res_dbl = opc1 == 5u; /* FCVT: result precision is the opcode's */
        res = nep_unary(opc1, a, rmode, dbl, &flags);
    } else {
        const int an = nep_is_nan(a, dbl), bn = nep_is_nan(b, dbl);
        int t = 0;
        if (an || bn) {
            if (kind != NEP_FCMEQ || nep_is_snan(a, dbl) || nep_is_snan(b, dbl)) flags = NEP_IOC;
        } else {
            const int c = nep_cmp(a, b, dbl);
            t = kind == NEP_FCMEQ ? c == 0 : kind == NEP_FCMGE ? c >= 0 : c > 0;
        }
        res = t ? lane_mask : 0u;
    }
    if ((fpcr & NEP_FPCR_FZ) && kind <= NEP_UNARY && nep_flush(&res, res_dbl)) flags |= NEP_UFC | NEP_IXC;
    if (res_dbl) {
        out[0] = res;
    } else {
        out[0] = (out[0] & 0xffffffff00000000ULL) | (res & 0xffffffffULL);
    }
    write_qreg(ss, rd, out);
    *(volatile uint32_t *)((uint8_t *)ss + CTX_FPSR_OFF) |= flags;
    ss->pc += 4ULL;
    return SHIM_HANDLED;
}

/* AXFLAG on a translated thread, after flagm_emulate: put back the V flag it cleared (cpsr_before is the
 * saved CPSR before emulation), so that V carries "unordered" to the patched translator's PF read. */
#define NEP_AXFLAG 0xd500405fu
static inline void nep_axflag_keep_unordered(arm_saved_state64_t *ss, uint32_t cpsr_before) {
    ss->cpsr |= cpsr_before & 0x10000000u;
}

#endif /* MALUM_NEP_EMULATE_H */
