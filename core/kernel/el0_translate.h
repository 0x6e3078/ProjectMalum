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

/* FEAT_SHA512. Apple compilers may assume it on every Mac, so native programs use it without a check; the A76
 * does not have it.
 *   SHA512H   Qd, Qn, Vm.2D    : mask 0xffe0fc00, match 0xce608000
 *   SHA512H2  Qd, Qn, Vm.2D    : mask 0xffe0fc00, match 0xce608400
 *   SHA512SU1 Vd.2D, Vn.2D, Vm.2D : mask 0xffe0fc00, match 0xce608800
 *   SHA512SU0 Vd.2D, Vn.2D     : mask 0xfffffc00, match 0xcec08000
 * Same contract as sha3_emulate. */
static inline uint64_t ror64(uint64_t v, uint32_t n) {
    return (v >> n) | (v << (64u - n));
}

static inline int sha512_emulate(arm_saved_state64_t *ss, uint32_t w) {
    const uint32_t op = w & 0xffe0fc00u;
    const int su0 = (w & 0xfffffc00u) == 0xcec08000u;
    uint64_t n[2], m[2], d[2], r[2];
    if (!(su0 || op == 0xce608000u || op == 0xce608400u || op == 0xce608800u) || !neon_state_ok(ss))
        return SHIM_UNHANDLED;
    read_qreg(ss, (w >> 5) & 31u, n);
    read_qreg(ss, (w >> 16) & 31u, m);
    read_qreg(ss, w & 31u, d);
    if (su0) {
        r[0] = d[0] + (ror64(d[1], 1) ^ ror64(d[1], 8) ^ (d[1] >> 7));
        r[1] = d[1] + (ror64(n[0], 1) ^ ror64(n[0], 8) ^ (n[0] >> 7));
    } else if (op == 0xce608800u) { /* SU1 */
        for (uint32_t i = 0; i < 2u; ++i)
            r[i] = d[i] + m[i] + (ror64(n[i], 19) ^ ror64(n[i], 61) ^ (n[i] >> 6));
    } else if (op == 0xce608000u) { /* H */
        r[1] =
            d[1] + ((m[1] & n[0]) ^ (~m[1] & n[1])) + (ror64(m[1], 14) ^ ror64(m[1], 18) ^ ror64(m[1], 41));
        const uint64_t t = r[1] + m[0];
        r[0] = d[0] + ((t & m[1]) ^ (~t & n[0])) + (ror64(t, 14) ^ ror64(t, 18) ^ ror64(t, 41));
    } else { /* H2 */
        r[1] = d[1] + ((n[0] & m[1]) ^ (n[0] & m[0]) ^ (m[1] & m[0])) +
               (ror64(m[0], 28) ^ ror64(m[0], 34) ^ ror64(m[0], 39));
        r[0] = d[0] + ((r[1] & m[0]) ^ (r[1] & m[1]) ^ (m[1] & m[0])) +
               (ror64(r[1], 28) ^ ror64(r[1], 34) ^ ror64(r[1], 39));
    }
    write_qreg(ss, w & 31u, r);
    ss->pc += 4ULL;
    return SHIM_HANDLED;
}

/* The two plain NEON instructions compilers put between the SHA-512 ones:
 *   EXT Vd.16B, Vn.16B, Vm.16B, #imm4 : mask 0xffe08400, match 0x6e000000
 *   ADD Vd.2D, Vn.2D, Vm.2D           : mask 0xffe0fc00, match 0x4ee08400 */
static inline int sha512_glue_emulate(arm_saved_state64_t *ss, uint32_t w) {
    uint64_t n[2], m[2], r[2];
    const int ext = (w & 0xffe08400u) == 0x6e000000u;
    if (!ext && (w & 0xffe0fc00u) != 0x4ee08400u) return SHIM_UNHANDLED;
    read_qreg(ss, (w >> 5) & 31u, n);
    read_qreg(ss, (w >> 16) & 31u, m);
    if (ext) {
        const uint64_t v[4] = {n[0], n[1], m[0], m[1]};
        const uint32_t at = (w >> 14) & 1u, sh = 8u * ((w >> 11) & 7u);
        for (uint32_t i = 0; i < 2u; ++i)
            r[i] = sh ? (v[at + i] >> sh) | (v[at + i + 1u] << (64u - sh)) : v[at + i];
    } else {
        r[0] = n[0] + m[0];
        r[1] = n[1] + m[1];
    }
    write_qreg(ss, w & 31u, r);
    ss->pc += 4ULL;
    return SHIM_HANDLED;
}

/* Emulate the SHA-512 instruction code[0] and go on through the ones after it, so that a round costs one trap
 * and not one per instruction. Stops at the first other word or after `words`, which the caller limits to the
 * page it looked up. */
static inline int sha512_run_emulate(arm_saved_state64_t *ss, const volatile uint32_t *code, uint32_t words) {
    if (words == 0u || sha512_emulate(ss, code[0]) != SHIM_HANDLED) return SHIM_UNHANDLED;
    for (uint32_t i = 1; i < words; ++i) {
        const uint32_t w = code[i];
        if (sha512_emulate(ss, w) != SHIM_HANDLED && sha512_glue_emulate(ss, w) != SHIM_HANDLED) break;
    }
    return SHIM_HANDLED;
}

/* FEAT_FRINTTS (ARMv8.5), scalar and vector: FRINT32Z / FRINT32X / FRINT64Z / FRINT64X Sd|Dd, Sn|Dn
 *   0001_1110_00t_1_0100_oo_10000_nnnnn_ddddd   (mask 0xffbe7c00, match 0x1e284000)
 *   t (bit 22): 0 single, 1 double; bit 23 set (half precision, reserved) is unallocated. oo (16:15): bit 15
 *   set = X (FPCR rounding mode), clear = Z (toward zero); bit 16 set = 64-bit integer range, clear = 32-bit.
 * JavaScriptCore's arm64e JIT emits these unconditionally; the A76 does not have them. Its
 * MacroAssemblerARM64::collectCPUFeatures reads hw.optional.arm.FEAT_FRINTTS and FEAT_JSCVT, but only the
 * DotProd result is ever consulted, so masking the sysctls changes nothing. branchConvertDoubleToInt32 emits
 * fcvtzs, frint32z d31 and an fcmp for every checked double-to-int32 conversion.
 * Rounds to an integral value; NaN, infinity and results outside the 32/64-bit integer range give -2^31 or -2^63
 * and set FPSR.IOC. All four forms set FPSR.IXC when the result differs from the input (the Z forms
 * too). With FPCR.FZ a subnormal input is flushed: the result is a zero of the same sign and FPSR.IDC is set
 * instead. Checked against an M1 for every FPCR.RMode, with FZ on and off (insncheck/fpcheck.c).
 * Integer-only: the shim is built with -mgeneral-regs-only. */
#define CTX_FPSR_OFF 0x340u
#define CTX_FPCR_OFF 0x344u
#define FPSR_IOC 0x01u
#define FPSR_IXC 0x10u
#define FPSR_IDC 0x80u
#define FPCR_FZ (1u << 24)

/* Round the IEEE value b (fb fraction bits, eb exponent bits) to an integral value of the same format.
 * lim: 31 or 63. rmode: FPCR.RMode (0 nearest-even, 1 +inf, 2 -inf, 3 zero). fz: FPCR.FZ. *flags gets the
 * FPSR bits the instruction raises (IOC, IXC or IDC). */
static inline uint64_t frint_core(uint64_t b, uint32_t fb, uint32_t eb, uint32_t lim, uint32_t rmode,
                                  uint32_t fz, uint32_t *flags) {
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
        *flags = FPSR_IOC; /* NaN or infinity */
        return minv;
    }
    if (ef == 0u && frac != 0u && fz) {
        *flags = FPSR_IDC; /* subnormal input flushed to zero */
        return sign << (tb - 1u);
    }
    const int64_t e = (int64_t)ef - bias;
    const uint64_t mant = (ef ? (one << fb) : 0u) | frac;
    if (e >= (int64_t)fb) {
        /* already integral; only the range can fail. -2^lim itself is in range. */
        if (e > (int64_t)lim || (e == (int64_t)lim && !(sign && frac == 0u))) {
            *flags = FPSR_IOC;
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
        *flags = FPSR_IOC;
        return minv;
    }
    if (inexact) *flags = FPSR_IXC;
    if (ip == 0u) return sign << (tb - 1u); /* keeps the sign of zero */
    const uint32_t p = 63u - (uint32_t)__builtin_clzll(ip);
    const uint64_t rf = (ip << (fb - p)) & ((one << fb) - 1u);
    return (sign << (tb - 1u)) | ((uint64_t)((int64_t)p + bias) << fb) | rf;
}

/* FRINT32Z/32X/64Z/64X on the 128-bit value v (Vn in, the new Vd out; the scalar and 64-bit vector forms
 * zero the rest). Returns 0 for any other word or a reserved form, v untouched.
 *   scalar: 0001_1110_00t_1_0100_oo_10000_nnnnn_ddddd  (mask 0xffbe7c00, match 0x1e284000)
 *     t (bit 22) double, oo (16:15): bit 15 X, bit 16 64-bit range.
 *   vector: 0QU0_1110_0s_1_0000_1111_b_10_nnnnn_ddddd (mask 0x9fbfec00, match 0x0e21e800)
 *     Q (30) 128-bit, U (29) X, s (22) 64-bit lanes, b (12) 64-bit range. s=1 with Q=0 is reserved. */
static inline int frint_regs(uint32_t w, uint64_t v[2], uint32_t fpcr, uint32_t *flags) {
    uint32_t dbl, xform, lim, lanes;
    if ((w & 0xffbe7c00u) == 0x1e284000u) {
        dbl = (w >> 22) & 1u;
        xform = (w >> 15) & 1u;
        lim = ((w >> 16) & 1u) ? 63u : 31u;
        lanes = 0u; /* scalar */
    } else if ((w & 0x9fbfec00u) == 0x0e21e800u) {
        uint32_t q = (w >> 30) & 1u;
        dbl = (w >> 22) & 1u;
        xform = (w >> 29) & 1u;
        lim = ((w >> 12) & 1u) ? 63u : 31u;
        if (dbl && !q) return 0;
        lanes = (dbl || !q) ? 2u : 4u;
    } else {
        return 0;
    }
    const uint32_t rmode = xform ? ((fpcr >> 22) & 3u) : 3u;
    const uint32_t fz = (fpcr & FPCR_FZ) != 0u;
    uint64_t r[2] = {0u, 0u};
    uint32_t fl = 0u, f1 = 0u;
    if (lanes == 0u) {
        r[0] = dbl ? frint_core(v[0], 52u, 11u, lim, rmode, fz, &fl)
                   : frint_core(v[0] & 0xffffffffu, 23u, 8u, lim, rmode, fz, &fl);
    } else if (dbl) {
        for (uint32_t i = 0; i < 2u; ++i) {
            r[i] = frint_core(v[i], 52u, 11u, lim, rmode, fz, &f1);
            fl |= f1;
        }
    } else {
        for (uint32_t i = 0; i < lanes; ++i) {
            uint64_t e = (v[i >> 1] >> (32u * (i & 1u))) & 0xffffffffu;
            r[i >> 1] |= frint_core(e, 23u, 8u, lim, rmode, fz, &f1) << (32u * (i & 1u));
            fl |= f1;
        }
    }
    v[0] = r[0];
    v[1] = r[1];
    *flags = fl;
    return 1;
}

/* FEAT_JSCVT: FJCVTZS Wd, Dn. Returns Wd: the low 32 bits of the value truncated toward zero (0 for
 * NaN, infinity and |x| >= 2^84). *z gets NZCV.Z: set only when the conversion is exact and fits in
 * int32 (no fraction, no overflow, not -0.0, not NaN/infinity). *flags gets the FPSR bits: IOC
 * for NaN, infinity or a value outside int32, otherwise IXC when there is a fraction, including
 * subnormals. -0.0 raises nothing. With FPCR.FZ (fz) a subnormal is flushed to zero and raises IDC
 * instead of IXC: result 0, and Z stays clear for both signs, because FPToFixedJS() clears it when the
 * value is 0.0 but the operand's fraction isn't. An M4 and an M5 Max do the same; an M1 sets Z for a
 * positive subnormal, the one case where it differs (insncheck/fpcheck.c). */
static inline uint32_t fjcvtzs_core(uint64_t bits, uint32_t fz, uint32_t *z, uint32_t *flags) {
    const uint32_t sign = (uint32_t)(bits >> 63);
    const int32_t exp = (int32_t)((bits >> 52) & 0x7ffu) - 1023;
    const uint64_t frac = bits & 0x000fffffffffffffULL;
    *z = 0u;
    *flags = 0u;
    if (exp == 1024 || exp >= 84) {
        *flags = FPSR_IOC; /* NaN/infinity, or every integer bit below 2^32 is zero and it overflows */
        return 0u;
    }
    if (exp < 0) {
        if ((bits << 1) == 0ULL) {
            *z = sign ? 0u : 1u; /* +0.0 exact; -0.0 is not, and raises nothing */
        } else if (exp == -1023 && fz) {
            *flags = FPSR_IDC; /* subnormal flushed to zero: not exact, unlike +0.0 */
        } else {
            *flags = FPSR_IXC; /* 0 < |x| < 1, subnormals included */
        }
        return 0u;
    }
    const uint64_t mant = (1ULL << 52) | frac;
    /* Only the low 32 bits of the magnitude matter for Wd; a uint64 shift keeps them. */
    const uint64_t mag = (exp >= 52) ? (mant << (exp - 52)) : (mant >> (52 - exp));
    const int has_frac = (exp < 52) && ((mant & ((1ULL << (52 - exp)) - 1ULL)) != 0ULL);
    /* In int32 range iff the truncated value is: |x| < 2^31, or -2^31 - 1 < x <= -2^31 (a fraction below
     * -2^31 truncates to -2^31 and only raises IXC). */
    const int in_range = (exp < 31) || (exp == 31 && sign && (frac >> 21) == 0ULL);
    if (!in_range) {
        *flags = FPSR_IOC;
    } else if (has_frac) {
        *flags = FPSR_IXC;
    }
    *z = (!has_frac && in_range) ? 1u : 0u;
    return sign ? (uint32_t)(0u - (uint32_t)mag) : (uint32_t)mag;
}

#include "flagm_emulate.h" /* FEAT_FlagM / FEAT_FlagM2, emitted by Rosetta 2 */
#include "nep_emulate.h"   /* x86 scalar FP results for Rosetta 2 (Apple's alternate FP mode) */

/* What fp_fast_regs did (bits 7:0 of its result): nothing, wrote Vd, or wrote Wd and NZCV. */
#define FP_FAST_NONE 0u
#define FP_FAST_VREG 1u
#define FP_FAST_WREG 2u

/* FEAT_FRINTTS and FEAT_JSCVT on register values, v = Vn (both halves) in. Returns
 *   FP_FAST_VREG: v = the new Vd;
 *   FP_FAST_WREG (FJCVTZS Wd, Dn; mask 0xfffffc00, match 0x1e7e0000): v[0] = the new Xd (Wd zero-extended),
 *     and NZCV becomes 0Z00;
 * with the FPSR bits the instruction raises in bits 15:8 and Z in bit 16; FP_FAST_NONE (v untouched) for
 * any other word. The one implementation behind fp_fast_emulate (XNU's saved context, C shim) and
 * flagm_fast.S (live registers, EL0 vector). */
static inline uint32_t fp_fast_regs(uint32_t w, uint64_t v[2], uint32_t fpcr) {
    uint32_t fl = 0u, z = 0u;
    if ((w & 0xfffffc00u) == 0x1e7e0000u) {
        v[0] = (uint64_t)fjcvtzs_core(v[0], (fpcr & FPCR_FZ) != 0u, &z, &fl);
        return FP_FAST_WREG | (fl << 8) | (z << 16);
    }
    if (!frint_regs(w, v, fpcr, &fl)) return FP_FAST_NONE;
    return FP_FAST_VREG | (fl << 8);
}

/* What flagm_fast.S calls in the EL0 vector: fp_fast_regs and, for translated threads only, the estimate markers. */
static inline uint32_t fp_vector_regs(uint32_t w, uint64_t v[2], uint32_t fpcr) {
    const uint32_t r = fp_fast_regs(w, v, fpcr);
    return r != FP_FAST_NONE ? r : nep_estimate_regs(w, v) ? FP_FAST_VREG : FP_FAST_NONE;
}

/* The shim's first check on every trapped word: FEAT_FRINTTS and FEAT_JSCVT, the steady-state traps from
 * JavaScriptCore's JIT and runtime (Safari: about 13k FRINTTS a second). Neither overlaps any Tier 1 or
 * other Tier 3 encoding, so handling them before those decoders changes no other result. Works on XNU's
 * saved context, which XNU reloads every register from on the way out. */
static inline int fp_fast_emulate(arm_saved_state64_t *ss, uint32_t w) {
    /* Every other trapped word leaves before the context is read. These are the masks of
     * fp_fast_regs and frint_regs. */
    if ((w & 0xfffffc00u) != 0x1e7e0000u && (w & 0xffbe7c00u) != 0x1e284000u &&
        (w & 0x9fbfec00u) != 0x0e21e800u)
        return SHIM_UNHANDLED;
    if (!neon_state_ok(ss)) return SHIM_UNHANDLED;
    const uint32_t fpcr = *(const volatile uint32_t *)((const uint8_t *)ss + CTX_FPCR_OFF);
    uint64_t v[2];
    read_qreg(ss, (w >> 5) & 31u, v);
    const uint32_t r = fp_fast_regs(w, v, fpcr);
    if ((r & 0xffu) == FP_FAST_NONE) return SHIM_UNHANDLED;
    if ((r & 0xffu) == FP_FAST_WREG) {
        set_reg(ss, w & 31u, v[0]);
        ss->cpsr = (ss->cpsr & ~0xf0000000u) | (((r >> 16) & 1u) ? 0x40000000u : 0u);
    } else {
        write_qreg(ss, w & 31u, v); /* scalar and 64-bit vector forms zero the rest of Vd */
    }
    *(volatile uint32_t *)((uint8_t *)ss + CTX_FPSR_OFF) |= (r >> 8) & 0xffu;
    ss->pc += 4ULL;
    return SHIM_HANDLED;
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

/* LDRAA/LDRAB (1111_1000_0M1S_iiii_iiii_iW10_nnnn_tttt) as the plain load that does the same without FEAT_PAuth: 1 and the
 * instruction, or 0 when the offset does not fit into one. With write-back that is LDR Xt, [Xn, #imm]!, else LDR
 * Xt, [Xn, #imm] or LDUR. Not part of tier1_rewrite_word(): the pattern is 8 bits wide, too few to look for in a whole page
 * that may hold data as well. */
static inline int ldraa_plain(uint32_t w, uint32_t *out) {
    if ((w & 0xff200400u) != 0xf8200400u) return 0;
    const uint32_t rt = w & 31u, rn = (w >> 5) & 31u;
    int32_t offset = (int32_t)(((w >> 13) & 0x200u) | ((w >> 12) & 0x1ffu));
    if (offset & 0x200) offset -= 0x400;
    offset *= 8;
    const uint32_t unscaled = ((uint32_t)offset & 0x1ffu) << 12, registers = rn << 5 | rt;
    if (w & (1u << 11)) {
        if (offset < -256 || offset > 255 || (rn == rt && rn != 31u)) return 0;
        *out = 0xf8400c00u | unscaled | registers;
    } else if (offset >= 0) {
        *out = 0xf9400000u | (uint32_t)(offset / 8) << 10 | registers;
    } else {
        if (offset < -256) return 0;
        *out = 0xf8400000u | unscaled | registers;
    }
    return 1;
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

/* 1 if the page holds arm64e code: a pointer-authenticated return, call or jump. Only Apple's own programs are
 * arm64e. Other developers' apps are arm64, yet can hold a stray XPACI (Chromium's return address helper). */
static inline int arm64e_page(const volatile uint32_t *page) {
    for (uint32_t i = 0; i < 4096u; ++i) {
        uint32_t w = page[i];
        if ((w >> 25) != 0x6bu) continue;
        if (w == 0xd65f0bffu || w == 0xd65f0fffu || (w & 0xfffff800u) == 0xd73f0800u ||
            (w & 0xfffff800u) == 0xd71f0800u || (w & 0xfffff81fu) == 0xd63f081fu ||
            (w & 0xfffff81fu) == 0xd61f081fu)
            return 1;
    }
    return 0;
}

/* Is w, an LDRAA/LDRAB at pc after the word before, an instruction of Apple's libraries? A program can jump anywhere in the
 * shared cache, also to a constant that looks like an LDRAA (27.2 has 10,000 of them), and a rewrite changes it for all
 * programs. The real ones load from an object's class: the word before is LDR Xn, [...], which loads their base
 * register. That is so for all 21 in 27.2 (libc++abi) and for none of the constants. Outside the shared cache there is
 * nothing to tell them apart by, so those stay emulated. */
static inline int ldraa_in_library(uint64_t pc, uint32_t before, uint32_t w) {
    const uint32_t rn = (w >> 5) & 31u;
    return pc - 0x180000000ULL < 0x100000000ULL && /* XNU: SHARED_REGION_BASE_ARM64, _SIZE_ARM64 */
           rn != 31u && (before & 0xffc0001fu) == (0xf9400000u | rn);
}

/* Must the page around a trapped word stay as it is? A rewrite changes the copy of the file in memory that every
 * reader gets, so a signed app stops matching its signature, and data between the code can be hit. That was the
 * end of Spotify. The counter reads have no emulation and still need the rewrite. */
static inline int tier1_keep_page(const volatile uint32_t *page, uint32_t replacement) {
    return (replacement & 0xffffff00u) != 0xd53be000u && !arm64e_page(page);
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
