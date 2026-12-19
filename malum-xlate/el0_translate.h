/* EL0 saved state and instruction translation for the 26B131 vma2 shim. */
#pragma once
#include <stdint.h>
#include "corecrypto_pages.h"

typedef struct {
    uint32_t flavor;
    uint32_t count;
    uint64_t x[29];
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
    uint64_t pc;
    uint32_t cpsr;
    uint32_t pad;
    uint64_t far;
    uint32_t esr;
} __attribute__((packed)) arm_saved_state64_t;

static inline uint64_t get_reg(const arm_saved_state64_t *ss, uint32_t r) {
    if (r < 29) return ss->x[r];
    if (r == 29) return ss->fp;
    if (r == 30) return ss->lr;
    return 0ULL; /* XZR */
}

static inline uint64_t get_reg_sp(const arm_saved_state64_t *ss, uint32_t r) {
    if (r < 29) return ss->x[r];
    if (r == 29) return ss->fp;
    if (r == 30) return ss->lr;
    return ss->sp;
}

static inline void set_reg(arm_saved_state64_t *ss, uint32_t r, uint64_t v) {
    if (r < 29)
        ss->x[r] = v;
    else if (r == 29)
        ss->fp = v;
    else if (r == 30)
        ss->lr = v;
}

static inline void set_reg_sp(arm_saved_state64_t *ss, uint32_t r, uint64_t v) {
    if (r < 29)
        ss->x[r] = v;
    else if (r == 29)
        ss->fp = v;
    else if (r == 30)
        ss->lr = v;
    else
        ss->sp = v;
}

/* Shim return codes understood by the sleh_synchronous hook trampoline. */
#define SHIM_HANDLED 0    /* state updated; return to EL0 */
#define SHIM_UNHANDLED 1  /* continue normal EC=0 dispatch (SIGILL) */
#define SHIM_DATA_ABORT 2 /* ss->esr/ss->far now describe an EL0 data abort; dispatch it */

/* EL0 SIMD&FP state lives in XNU's saved context, not in the live V registers.
 *
 * ss is the base of the thread's arm_context_t (sleh_synchronous's first argument):
 *   +0x000 arm_saved_state64 (flavor 0x15)   +0x130 arm_neon_saved_state64 flavor (0x17)
 *   +0x140 q0..q31, 16 bytes each            +0x340 fpsr   +0x344 fpcr
 * 26B131: the EL0 exception entry spills Q0..Q31 here (stp q0, q1, [x0, #0x140] at
 * 0xfffffe0009ece420) and the return-to-user path reloads them from the same slots
 * (ldp q0, q1, [x0, #0x140] at 0xfffffe0009eceb24). A result written to a live V register
 * would be overwritten on the way out, so emulated instructions read and write these slots. */
#define CTX_NEON_FLAVOR_OFF 0x130u
#define CTX_NEON_Q_OFF 0x140u
#define ARM_NEON_SAVED_STATE64 0x17u

/* 1 if the context carries a 64-bit NEON save area we can read and write. */
static inline int neon_state_ok(const arm_saved_state64_t *ss) {
    return *(const volatile uint32_t *)((const uint8_t *)ss + CTX_NEON_FLAVOR_OFF) == ARM_NEON_SAVED_STATE64;
}

static inline void read_qreg(const arm_saved_state64_t *ss, uint32_t r, uint64_t out[2]) {
    const volatile uint64_t *q =
        (const volatile uint64_t *)((const uint8_t *)ss + CTX_NEON_Q_OFF + 16u * (r & 31u));
    out[0] = q[0];
    out[1] = q[1];
}

static inline void write_qreg(arm_saved_state64_t *ss, uint32_t r, const uint64_t in[2]) {
    volatile uint64_t *q = (volatile uint64_t *)((uint8_t *)ss + CTX_NEON_Q_OFF + 16u * (r & 31u));
    q[0] = in[0];
    q[1] = in[1];
}

/* FEAT_SHA3 (emitted by Apple arm64e clang in SecurityAgent, apsd, etc.):
 *   EOR3 Vd.16B, Vn.16B, Vm.16B, Va.16B : 1100_1110_000_mmmmm_0_aaaaa_nnnnn_ddddd (mask 0xffe08000, match 0xce000000)
 *   BCAX Vd.16B, Vn.16B, Vm.16B, Va.16B : 1100_1110_001_mmmmm_0_aaaaa_nnnnn_ddddd (mask 0xffe08000, match 0xce200000)
 *   RAX1 Vd.2D,  Vn.2D,  Vm.2D          : 1100_1110_011_mmmmm_100011_nnnnn_ddddd  (mask 0xffe0fc00, match 0xce608c00)
 *   XAR  Vd.2D,  Vn.2D,  Vm.2D, #imm6   : 1100_1110_100_mmmmm_iiiiii_nnnnn_ddddd  (mask 0xffe00000, match 0xce800000)
 * Operates on the saved context and advances PC. Returns SHIM_UNHANDLED, with the state
 * untouched, for any other word or when the context has no NEON save area. */
static inline int sha3_emulate(arm_saved_state64_t *ss, uint32_t w) {
    uint32_t rd = w & 31u;
    uint32_t rn = (w >> 5) & 31u;
    uint32_t rm = (w >> 16) & 31u;
    uint32_t ra = (w >> 10) & 31u;
    uint64_t vn[2], vm[2], va[2] = {0, 0}, vd[2];
    int eor3 = (w & 0xffe08000u) == 0xce000000u;
    int bcax = (w & 0xffe08000u) == 0xce200000u;
    int rax1 = (w & 0xffe0fc00u) == 0xce608c00u;
    int xar = (w & 0xffe00000u) == 0xce800000u;
    if (!(eor3 || bcax || rax1 || xar) || !neon_state_ok(ss)) return SHIM_UNHANDLED;
    read_qreg(ss, rn, vn);
    read_qreg(ss, rm, vm);
    if (eor3 || bcax) read_qreg(ss, ra, va);
    for (uint32_t i = 0; i < 2u; ++i) {
        if (eor3) {
            vd[i] = vn[i] ^ vm[i] ^ va[i]; /* Vd = Vn ^ Vm ^ Va */
        } else if (bcax) {
            vd[i] = vn[i] ^ (vm[i] & ~va[i]); /* Vd = Vn ^ (Vm & ~Va) */
        } else if (rax1) {
            vd[i] = vn[i] ^ ((vm[i] << 1) | (vm[i] >> 63)); /* Vd = Vn ^ ROL64(Vm, 1) */
        } else {
            uint32_t imm6 = (w >> 10) & 63u; /* Vd = ROR64(Vn ^ Vm, imm6) */
            uint64_t t = vn[i] ^ vm[i];
            vd[i] = imm6 ? ((t >> imm6) | (t << (64u - imm6))) : t;
        }
    }
    write_qreg(ss, rd, vd);
    ss->pc += 4ULL;
    return SHIM_HANDLED;
}

/* FEAT_FRINTTS (ARMv8.5), scalar and vector: FRINT32Z / FRINT32X / FRINT64Z / FRINT64X Sd|Dd, Sn|Dn
 *   0001_1110_0t_1_0100_oo_10000_nnnnn_ddddd   (mask 0xff3e7c00, match 0x1e284000)
 *   t (bit 22): 0 single, 1 double. oo (16:15): bit 15 set = X (FPCR rounding mode), clear = Z (toward
 *   zero); bit 16 set = 64-bit integer range, clear = 32-bit.
 * JavaScriptCore's arm64e JIT emits these unconditionally (every Apple core has them); the A76 does not.
 * Rounds to an integral value; NaN, infinity and results outside the 32/64-bit integer range give -2^31 or -2^63
 * and set FPSR.IOC. All four forms set FPSR.IXC when the result differs from the input (the Z forms
 * too: an M1 does, checked with insncheck).
 * Integer-only: the shim is built with -mgeneral-regs-only. */
#define CTX_FPSR_OFF 0x340u
#define CTX_FPCR_OFF 0x344u

/* Round the IEEE value b (fb fraction bits, eb exponent bits) to an integral value of the same format.
 * lim: 31 or 63. rmode: FPCR.RMode (0 nearest-even, 1 +inf, 2 -inf, 3 zero). *flags gets IOC (bit 0) and
 * IXC (bit 4) as the instruction would raise them (IXC only meaningful for the X forms). */
static inline uint64_t frint_core(uint64_t b, uint32_t fb, uint32_t eb, uint32_t lim, uint32_t rmode,
                                  uint32_t *flags) {
    const uint64_t one = 1u;
    const uint32_t tb = 1u + eb + fb;
    const uint64_t sign = (b >> (tb - 1u)) & 1u;
    const uint64_t emax = (one << eb) - 1u;
    const int64_t bias = (int64_t)((one << (eb - 1u)) - 1u);
    const uint64_t ef = (b >> fb) & emax;
    const uint64_t frac = b & ((one << fb) - 1u);
    const uint64_t minv = (one << (tb - 1u)) | ((uint64_t)(bias + (int64_t)lim) << fb); /* -2^lim */
    *flags = 0u;
    if (ef == emax) {
        *flags = 1u; /* NaN or infinity */
        return minv;
    }
    const int64_t e = (int64_t)ef - bias;
    const uint64_t mant = (ef ? (one << fb) : 0u) | frac;
    if (e >= (int64_t)fb) {
        /* already integral; only the range can fail. -2^lim itself is in range. */
        if (e > (int64_t)lim || (e == (int64_t)lim && !(sign && frac == 0u))) {
            *flags = 1u;
            return minv;
        }
        return b;
    }
    uint64_t ip = 0u;
    int up = 0;
    int inexact = 0;
    if (e < 0) {
        inexact = mant != 0u;
        if (rmode == 0u)
            up = (e == -1) && (frac != 0u); /* above one half; exactly one half goes to even 0 */
        else if (rmode == 1u)
            up = inexact && !sign;
        else if (rmode == 2u)
            up = inexact && sign;
    } else {
        const uint32_t shift = fb - (uint32_t)e; /* 1..fb */
        const uint64_t rem = mant & ((one << shift) - 1u);
        const uint64_t half = one << (shift - 1u);
        ip = mant >> shift;
        inexact = rem != 0u;
        if (rmode == 0u)
            up = (rem > half) || (rem == half && (ip & 1u));
        else if (rmode == 1u)
            up = inexact && !sign;
        else if (rmode == 2u)
            up = inexact && sign;
    }
    ip += (uint64_t)up;
    if ((!sign && ip > (one << lim) - 1u) || (sign && ip > (one << lim))) {
        *flags = 1u;
        return minv;
    }
    if (inexact) *flags = 0x10u;
    if (ip == 0u) return sign << (tb - 1u); /* keeps the sign of zero */
    const uint32_t p = 63u - (uint32_t)__builtin_clzll(ip);
    const uint64_t rf = (ip << (fb - p)) & ((one << fb) - 1u);
    return (sign << (tb - 1u)) | ((uint64_t)((int64_t)p + bias) << fb) | rf;
}

static inline int frint_emulate(arm_saved_state64_t *ss, uint32_t w) {
    /* scalar: 0001_1110_0t_1_0100_oo_10000_nnnnn_ddddd  (mask 0xff3e7c00, match 0x1e284000)
     *   t (bit 22) double, oo (16:15): bit 15 X, bit 16 64-bit range.
     * vector: 0QU0_1110_0s_1_0000_1111_b_10_nnnnn_ddddd (mask 0x9fbfec00, match 0x0e21e800)
     *   Q (30) 128-bit, U (29) X, s (22) 64-bit lanes, b (12) 64-bit range. s=1 with Q=0 is reserved. */
    uint32_t dbl, xform, lim, lanes;
    if ((w & 0xff3e7c00u) == 0x1e284000u) {
        dbl = (w >> 22) & 1u;
        xform = (w >> 15) & 1u;
        lim = ((w >> 16) & 1u) ? 63u : 31u;
        lanes = 0u; /* scalar */
    } else if ((w & 0x9fbfec00u) == 0x0e21e800u) {
        uint32_t q = (w >> 30) & 1u;
        dbl = (w >> 22) & 1u;
        xform = (w >> 29) & 1u;
        lim = ((w >> 12) & 1u) ? 63u : 31u;
        if (dbl && !q) return SHIM_UNHANDLED;
        lanes = (dbl || !q) ? 2u : 4u;
    } else {
        return SHIM_UNHANDLED;
    }
    if (!neon_state_ok(ss)) return SHIM_UNHANDLED;
    volatile uint32_t *fpsr = (volatile uint32_t *)((uint8_t *)ss + CTX_FPSR_OFF);
    const uint32_t fpcr = *(const volatile uint32_t *)((const uint8_t *)ss + CTX_FPCR_OFF);
    const uint32_t rmode = xform ? ((fpcr >> 22) & 3u) : 3u;
    uint64_t v[2], r[2] = {0u, 0u};
    uint32_t fl = 0u, f1 = 0u;
    read_qreg(ss, (w >> 5) & 31u, v);
    if (lanes == 0u) {
        r[0] = dbl ? frint_core(v[0], 52u, 11u, lim, rmode, &fl)
                   : frint_core(v[0] & 0xffffffffu, 23u, 8u, lim, rmode, &fl);
    } else if (dbl) {
        for (uint32_t i = 0; i < 2u; ++i) {
            r[i] = frint_core(v[i], 52u, 11u, lim, rmode, &f1);
            fl |= f1;
        }
    } else {
        for (uint32_t i = 0; i < lanes; ++i) {
            uint64_t e = (v[i >> 1] >> (32u * (i & 1u))) & 0xffffffffu;
            r[i >> 1] |= frint_core(e, 23u, 8u, lim, rmode, &f1) << (32u * (i & 1u));
            fl |= f1;
        }
    }
    write_qreg(ss, w & 31u, r); /* scalar and 64-bit vector forms zero the rest of Vd */
    *fpsr |= fl;
    ss->pc += 4ULL;
    return SHIM_HANDLED;
}

/* FEAT_JSCVT: FJCVTZS Wd, Dn. Returns Wd: the low 32 bits of the value truncated toward zero (0 for
 * NaN, infinity and |x| >= 2^84). *z gets NZCV.Z: set only when the conversion is exact and fits in
 * int32 (no fraction, no overflow, not -0.0, not NaN/infinity). *flags gets the FPSR bits: IOC (bit 0)
 * for NaN, infinity or a value outside int32, otherwise IXC (bit 4) when there is a fraction, including
 * subnormals. -0.0 raises nothing. Matches an M1 (insncheck). */
static inline uint32_t fjcvtzs_core(uint64_t bits, uint32_t *z, uint32_t *flags) {
    const uint32_t sign = (uint32_t)(bits >> 63);
    const int32_t exp = (int32_t)((bits >> 52) & 0x7ffu) - 1023;
    const uint64_t frac = bits & 0x000fffffffffffffULL;
    *z = 0u;
    *flags = 0u;
    if (exp == 1024 || exp >= 84) {
        *flags = 1u; /* NaN/infinity, or every integer bit below 2^32 is zero and it overflows */
        return 0u;
    }
    if (exp < 0) {
        if ((bits << 1) == 0ULL) {
            *z = sign ? 0u : 1u; /* +0.0 exact; -0.0 is not, and raises nothing */
        } else {
            *flags = 0x10u; /* 0 < |x| < 1, subnormals included */
        }
        return 0u;
    }
    const uint64_t mant = (1ULL << 52) | frac;
    /* Only the low 32 bits of the magnitude matter for Wd; a uint64 shift keeps them. */
    const uint64_t mag = (exp >= 52) ? (mant << (exp - 52)) : (mant >> (52 - exp));
    const int has_frac = (exp < 52) && ((mant & ((1ULL << (52 - exp)) - 1ULL)) != 0ULL);
    /* In int32 range iff |x| < 2^31, or x == -2^31 exactly. */
    const int in_range = (exp < 31) || (exp == 31 && sign && frac == 0ULL);
    if (!in_range) {
        *flags = 1u;
    } else if (has_frac) {
        *flags = 0x10u;
    }
    *z = (!has_frac && in_range) ? 1u : 0u;
    return sign ? (uint32_t)(0u - (uint32_t)mag) : (uint32_t)mag;
}

static inline int tier1_rewrite_word(uint32_t w, uint32_t *out) {
    /* RETAA (0xd65f0bff) / RETAB (0xd65f0fff) -> RET (0xd65f03c0) */
    if (w == 0xd65f0bffu || w == 0xd65f0fffu) {
        *out = 0xd65f03c0u;
        return 1;
    }
    /* BLRAAZ / BLRABZ -> BLR Xn */
    if ((w & 0xfffffc1fu) == 0xd63f081fu || (w & 0xfffffc1fu) == 0xd63f0c1fu) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd63f0000u | (rn << 5);
        return 1;
    }
    /* BLRAA / BLRAB -> BLR Xn */
    if ((w & 0xfffffc00u) == 0xd73f0800u || (w & 0xfffffc00u) == 0xd73f0c00u) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd63f0000u | (rn << 5);
        return 1;
    }
    /* BRAAZ / BRABZ -> BR Xn */
    if ((w & 0xfffffc1fu) == 0xd61f081fu || (w & 0xfffffc1fu) == 0xd61f0c1fu) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd61f0000u | (rn << 5);
        return 1;
    }
    /* BRAA / BRAB -> BR Xn */
    if ((w & 0xfffffc00u) == 0xd71f0800u || (w & 0xfffffc00u) == 0xd71f0c00u) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd61f0000u | (rn << 5);
        return 1;
    }
    /* PACIA/IB/DA/DB, AUTIA/IB/DA/DB, PACIZA/B/DZA/B, AUTIZA/B/DZA/B, XPACI, XPACD -> NOP */
    if ((w & 0xffffc000u) == 0xdac10000u || (w & 0xfffff800u) == 0xdac14000u) {
        *out = 0xd503201fu;
        return 1;
    }
    /* PACGA Xd, Xn, Xm -> MOV Xd, XZR */
    if ((w & 0xffe0fc00u) == 0x9ac03000u) {
        uint32_t rd = w & 31u;
        *out = 0xaa1f03e0u | rd;
        return 1;
    }
    /* FEAT_ECV: MRS Xt, CNTVCTSS_EL0 (0xd53be0c0) -> CNTVCT_EL0 (0xd53be040) */
    if ((w & 0xffffffe0u) == 0xd53be0c0u) {
        *out = 0xd53be040u | (w & 31u);
        return 1;
    }
    /* FEAT_ECV: MRS Xt, CNTPCTSS_EL0 (0xd53be0a0) -> CNTPCT_EL0 (0xd53be020) */
    if ((w & 0xffffffe0u) == 0xd53be0a0u) {
        *out = 0xd53be020u | (w & 31u);
        return 1;
    }
    /* SB (0xd50330ff) -> ISB (0xd5033fdf) */
    if (w == 0xd50330ffu) {
        *out = 0xd5033fdfu;
        return 1;
    }
    /* MSR DIT/SSBS/TCO, Xt (register form) and MSR DIT/TCO, #imm (ARMv8.4/8.5).
     * Immediate forms: DIT = 0xd503405f, TCO = 0xd503409f (imm in CRm, bits 11:8).
     * SSBS #imm is left alone: Cortex-A76 r4 implements FEAT_SSBS natively. Do NOT
     * match op2=6 (0xd50340df), that is MSR DAIFSet, a base ARMv8.0 instruction. */
    if ((w & 0xffffffe0u) == 0xd51b42a0u || (w & 0xffffffe0u) == 0xd51b42c0u ||
        (w & 0xffffffe0u) == 0xd51b42e0u || (w & 0xfffff0ffu) == 0xd503405fu ||
        (w & 0xfffff0ffu) == 0xd503409fu) {
        *out = 0xd503201fu; /* NOP */
        return 1;
    }
    if ((w & 0xffffffe0u) == 0xd53b42a0u || (w & 0xffffffe0u) == 0xd53b42c0u ||
        (w & 0xffffffe0u) == 0xd53b42e0u) {
        uint32_t rt = w & 31u;
        *out = 0xaa1f03e0u | rt; /* MOV Xt, XZR */
        return 1;
    }
    return 0;
}

/* The caller supplies the aligned 16 KiB direct-map alias containing the fault.
 * FNV-1a over bytes inside __text even on the two partial pages. A match only
 * vetoes writes to this page, regardless of the fault offset or dyld slide. */
static inline int corecrypto_page(const volatile uint32_t *page) {
    const volatile uint8_t *sample = (const volatile uint8_t *)page + CORECRYPTO_SAMPLE_OFFSET;
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (uint32_t i = 0; i < CORECRYPTO_SAMPLE_SIZE; ++i)
        hash = (hash ^ sample[i]) * 0x100000001b3ULL;
    for (uint32_t i = 0; i < sizeof(corecrypto_samples) / sizeof(corecrypto_samples[0]); ++i)
        if (hash == corecrypto_samples[i]) return 1;
    return 0;
}

/* Return -1 to emulate, or the number of replacements. Zero still requires
 * cache maintenance when another core has already rewritten the page.
 * corecrypto_ok: the kext found that this boot never runs the userspace corecrypto
 * integrity test (see TRAP_ABI_FLAG_CORECRYPTO_RW in malum_el1_shim.c), so its pages
 * are rewritten like any other. */
static inline int tier1_rewrite_page(volatile uint32_t *page, int corecrypto_ok) {
    if (!corecrypto_ok && corecrypto_page(page)) return -1;
    int count = 0;
    for (uint32_t i = 0; i < 4096u; ++i) {
        uint32_t replacement;
        if (tier1_rewrite_word(page[i], &replacement)) {
            page[i] = replacement;
            ++count;
        }
    }
    return count;
}

/* Apply the decoded ARMv8.2 substitution to the saved state. As on the
 * rewrite path, no pointer authentication or PSTATE feature is provided. */
static inline int tier1_emulate(arm_saved_state64_t *ss, uint32_t replacement) {
    uint32_t branch = replacement & 0xfffffc1fu;
    if (replacement == 0xd65f03c0u) {
        ss->pc = ss->lr;
    } else if (branch == 0xd61f0000u || branch == 0xd63f0000u) {
        uint64_t target = get_reg(ss, (replacement >> 5) & 31u);
        if (branch == 0xd63f0000u) ss->lr = ss->pc + 4ULL;
        ss->pc = target;
    } else if ((replacement & 0xffffffe0u) == 0xaa1f03e0u) {
        set_reg(ss, replacement & 31u, 0ULL);
        ss->pc += 4ULL;
    } else if (replacement == 0xd503201fu || replacement == 0xd5033fdfu) {
        /* NOP or ISB. The shim issues the barrier before returning to EL0. */
        ss->pc += 4ULL;
    } else {
        /* EL1 reads would circumvent EL0 counter access controls. */
        return SHIM_UNHANDLED;
    }
    return SHIM_HANDLED;
}
