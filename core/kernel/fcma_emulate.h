/* SPDX-License-Identifier: MIT
 *
 * FEAT_FCMA and FEAT_FHM on XNU's saved context. Every Apple chip has both, and libBLAS uses FCMLA and FCADD
 * without asking (cgemm, zgemm and what is built on them); the Cortex-A76 has neither.
 *   FCMLA  Vd.T, Vn.T, Vm.T, #rot       : mask 0xbf20e400, match 0x2e00c400, rot in bits 12:11
 *   FCMLA  Vd.T, Vn.T, Vm.Ts[i], #rot   : mask 0xbf009400, match 0x2f001000, rot in bits 14:13
 *   FCADD  Vd.T, Vn.T, Vm.T, #90|#270   : mask 0xbf20ec00, match 0x2e00e400, rot in bit 12
 *   FMLAL  FMLSL  (vector)              : mask 0xbf60fc00, match 0x0e20ec00, bit 23 = subtract
 *   FMLAL2 FMLSL2 (vector)              : mask 0xbf60fc00, match 0x2e20cc00
 *   FMLAL  FMLSL  (by element)          : mask 0xbfc0b400, match 0x0f800000, bit 14 = subtract
 *   FMLAL2 FMLSL2 (by element)          : mask 0xbfc0b400, match 0x2f808000
 *
 * Each of them is one rounding of a sum or of a sum and a product per lane, on operands that are only moved,
 * negated or widened exactly. So integer code arranges the operands and one FADD or FMLA of the A76 does the
 * arithmetic, in the caller's FPCR (fcma_fp.S). NaNs, flags and rounding then need no code here. Checked against
 * an M1 in every rounding mode with FZ, FZ16 and DN on and off (insncheck/fcmacheck.c).
 *
 * On a translated (x86) thread the results follow the standard rules as well: the A76 has no FPCR.AH or NEP. */
#pragma once
#include "el0_translate.h"

#define FP_LANES_H 1u
#define FP_LANES_S 2u
#define FP_LANES_D 3u
#define FP_LANES_ADD 4u
uint32_t malum_fp_lanes(uint64_t d[2], const uint64_t n[2], const uint64_t m[2], uint64_t fpcr, uint32_t op);

/* DN, FZ, RMode and FZ16: what changes an FADD or FMLA. Leaves out the trap enable bits. */
#define FCMA_FPCR_MASK 0x03c80000u
#define FPCR_FZ16 (1u << 19)

/* r = m turned by rot * 90 degrees: {re, im}, {-im, re}, {-re, -im}, {im, -re} for each pair of lanes. */
static inline void fcma_turn(uint32_t size, uint32_t rot, const uint64_t m[2], uint64_t r[2]) {
    const uint64_t top = 1ULL << 63;
    const int neg_re = rot == 1u || rot == 2u, neg_im = rot >= 2u;
    if (size == 3u) {
        r[0] = m[rot & 1u] ^ (neg_re ? top : 0u);
        r[1] = m[~rot & 1u] ^ (neg_im ? top : 0u);
        return;
    }
    const uint64_t re_sign = size == 1u ? 0x0000800000008000ULL : top >> 32;
    const uint64_t flip = (neg_re ? re_sign : 0u) | (neg_im ? re_sign << (8u << size) : 0u);
    for (uint32_t i = 0; i < 2u; ++i) {
        uint64_t v = m[i];
        if (rot & 1u)
            v = size == 1u ? ((v >> 16) & 0x0000ffff0000ffffULL) | ((v & 0x0000ffff0000ffffULL) << 16)
                           : (v >> 32) | (v << 32);
        r[i] = v ^ flip;
    }
}

/* r = the real (im = 0) or imaginary (im = 1) part of each pair of lanes, in both lanes of the pair. */
static inline void fcma_part(uint32_t size, uint32_t im, const uint64_t n[2], uint64_t r[2]) {
    for (uint32_t i = 0; i < 2u; ++i) {
        if (size == 3u)
            r[i] = n[im];
        else if (size == 2u)
            r[i] = ((n[i] >> (32u * im)) & 0xffffffffULL) * 0x100000001ULL;
        else
            r[i] = ((n[i] >> (16u * im)) & 0x0000ffff0000ffffULL) * 0x10001ULL;
    }
}

/* Half to single precision without rounding or flags. Not FCVTL: it would quiet a signalling NaN before the FMLA
 * can report it, and follow FPCR.AHP, which FMLAL ignores. */
static inline uint32_t fhm_widen(uint32_t h, uint32_t fz16) {
    const uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 31u, f = h & 0x3ffu;
    if (e == 31u) return sign | 0x7f800000u | (f << 13);
    if (e != 0u) return sign | ((e + 112u) << 23) | (f << 13);
    if (f == 0u || fz16) return sign;
    const uint32_t p = 31u - (uint32_t)__builtin_clz(f);
    return sign | ((p + 103u) << 23) | ((f << (23u - p)) & 0x7fffffu);
}

static inline uint32_t fhm_half(const uint64_t v[2], uint32_t i) {
    return (uint32_t)(v[i >> 2] >> (16u * (i & 3u))) & 0xffffu;
}

/* Same contract as sha3_emulate. */
static inline int fcma_emulate(arm_saved_state64_t *ss, uint32_t w) {
    const uint32_t q = (w >> 30) & 1u, size = (w >> 22) & 3u, h = (w >> 11) & 1u, l = (w >> 21) & 1u;
    const int mla = (w & 0xbf20e400u) == 0x2e00c400u, add = (w & 0xbf20ec00u) == 0x2e00e400u;
    const int mla_e = (w & 0xbf009400u) == 0x2f001000u;
    const int fhm = (w & 0xbf60fc00u) == 0x0e20ec00u || (w & 0xbf60fc00u) == 0x2e20cc00u;
    const int fhm_e = (w & 0xbfc0b400u) == 0x0f800000u || (w & 0xbfc0b400u) == 0x2f808000u;
    if (mla || add) {
        if (size == 0u || (size == 3u && !q)) return SHIM_UNHANDLED;
    } else if (mla_e) {
        if (size == 0u || size == 3u || (size == 2u && (l || !q)) || (size == 1u && h && !q))
            return SHIM_UNHANDLED;
    } else if (!fhm && !fhm_e) {
        return SHIM_UNHANDLED;
    }
#ifdef MALUM_NO_FP16
    /* Widening a half-precision FMA and rounding again can change the result.
     * FHM already computes in single precision with exact input conversion. */
    if (!fhm && !fhm_e && size == FP_LANES_H) return SHIM_UNHANDLED;
#endif
    if (!neon_state_ok(ss)) return SHIM_UNHANDLED;

    const uint32_t fpcr = *(const volatile uint32_t *)((const uint8_t *)ss + CTX_FPCR_OFF);
    uint64_t d[2], n[2], m[2], a[2], b[2];
    uint32_t op;
    read_qreg(ss, w & 31u, d);
    read_qreg(ss, (w >> 5) & 31u, n);
    read_qreg(ss, (w >> 16) & (fhm_e ? 15u : 31u), m);
    if (fhm || fhm_e) {
        const uint32_t upper = (w >> 29) & 1u, fz16 = fpcr & FPCR_FZ16;
        const uint32_t sub = (fhm ? w >> 8 : w << 1) & 0x8000u; /* bit 23 or 14, as the sign of a half */
        const uint32_t index = (h << 2) | (l << 1) | ((w >> 20) & 1u);
        a[0] = a[1] = b[0] = b[1] = 0u;
        for (uint32_t i = 0; i < (2u << q); ++i) {
            const uint32_t from = i + (upper ? 2u << q : 0u), to = 32u * (i & 1u);
            a[i >> 1] |= (uint64_t)fhm_widen(fhm_half(n, from) ^ sub, fz16) << to;
            b[i >> 1] |= (uint64_t)fhm_widen(fhm_half(m, fhm_e ? index : from), fz16) << to;
        }
        op = FP_LANES_S;
    } else {
        const uint32_t rot = mla ? (w >> 11) & 3u : mla_e ? (w >> 13) & 3u : ((w >> 11) & 2u) | 1u;
        if (mla_e && size == 1u) {
            const uint32_t at = (h << 1) | l;
            m[0] = m[1] = ((m[at >> 1] >> (32u * (at & 1u))) & 0xffffffffULL) * 0x100000001ULL;
        } else if (mla_e) {
            m[0] = m[1] = m[h];
        }
        fcma_turn(size, rot, m, b);
        if (add) {
            a[0] = n[0];
            a[1] = n[1];
        } else {
            fcma_part(size, rot & 1u, n, a);
        }
        op = size | (add ? FP_LANES_ADD : 0u);
    }
    /* The 64-bit forms clear the upper half of Vd: 0 + 0 * 0 and 0 + 0 give that, and no flags. */
    if (!q) d[1] = a[1] = b[1] = 0u;
    const uint32_t flags = malum_fp_lanes(d, a, b, fpcr & FCMA_FPCR_MASK, op);
    write_qreg(ss, w & 31u, d);
    *(volatile uint32_t *)((uint8_t *)ss + CTX_FPSR_OFF) |= flags;
    ss->pc += 4ULL;
    return SHIM_HANDLED;
}

/* As sha512_run_emulate. libBLAS writes 8 to 32 of these in a row. What comes between is mostly LD1, which would
 * need its own address lookups and faults, so a run ends there. */
static inline int fcma_run_emulate(arm_saved_state64_t *ss, const volatile uint32_t *code, uint32_t words) {
    uint32_t i = 0;
    while (i < words && fcma_emulate(ss, code[i]) == SHIM_HANDLED)
        ++i;
    return i != 0u ? SHIM_HANDLED : SHIM_UNHANDLED;
}
