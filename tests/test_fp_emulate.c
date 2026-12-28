/* FEAT_FRINTTS and FEAT_JSCVT emulation (el0_translate.h) against a libm/fenv reference.
 *
 * The reference rounds with the host FPU (rint/rintf under fesetround, trunc, fmod), so it shares no code with
 * the shim's integer-only implementation. Every scalar and vector form runs on every FPCR.RMode with FZ off and
 * on, over edge values and a fixed pseudo-random sequence. The edge results were also checked on an M1
 * (core/kernel/insncheck/fpcheck.c runs the real instructions).
 *
 * Usage: test_fp_emulate [CASES]   (random inputs per form and FPCR setting, default 4000)
 * Prints one line per section and "PASS" at the end; exits non-zero on the first mismatch. */
#include <fenv.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "el0_translate.h"

/* Built with -frounding-math: the reference changes the host rounding mode. */

static uint64_t ctx_mem[0x350 / 8];
static uint64_t before[0x350 / 8];
#define CTX ((arm_saved_state64_t *)ctx_mem)

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state * 2685821657736338717ULL;
}

static uint64_t dbits(double d) {
    uint64_t b;
    memcpy(&b, &d, 8);
    return b;
}
static double bitsd(uint64_t b) {
    double d;
    memcpy(&d, &b, 8);
    return d;
}
static uint32_t fbits(float f) {
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}
static float bitsf(uint32_t b) {
    float f;
    memcpy(&f, &b, 4);
    return f;
}

static const double d_edges[] = {0.0,
                                 -0.0,
                                 0.5,
                                 -0.5,
                                 1.0,
                                 -1.0,
                                 1.5,
                                 -1.5,
                                 2.5,
                                 -2.5,
                                 0.49999999999999994,
                                 -0.49999999999999994,
                                 2147483647.0,
                                 2147483647.5,
                                 2147483647.9,
                                 2147483648.0,
                                 2147483648.5,
                                 -2147483648.0,
                                 -2147483648.5,
                                 -2147483648.9,
                                 -2147483649.0,
                                 -2147483649.5,
                                 4294967295.0,
                                 4294967296.0,
                                 4294967297.5,
                                 4503599627370495.5,
                                 4503599627370496.0,
                                 9007199254740993.0,
                                 9223372036854774784.0,
                                 9223372036854775808.0,
                                 -9223372036854775808.0,
                                 -9223372036854777856.0,
                                 18446744073709551616.0,
                                 1.9342813113834067e25 /* 2^84 */,
                                 3.0e25,
                                 1.0e300,
                                 4.9406564584124654e-324,
                                 -4.9406564584124654e-324,
                                 2.2250738585072009e-308,
                                 -2.2250738585072009e-308,
                                 2.2250738585072014e-308,
                                 1.7976931348623157e308,
                                 -1.7976931348623157e308};

static const float f_edges[] = {0.0f,
                                -0.0f,
                                0.5f,
                                -0.5f,
                                1.5f,
                                -2.5f,
                                2147483520.0f,
                                2147483648.0f,
                                -2147483648.0f,
                                -2147483904.0f,
                                8388607.5f,
                                -8388607.5f,
                                16777216.0f,
                                9223371487098961920.0f,
                                9223372036854775808.0f,
                                -9223372036854775808.0f,
                                -9223373136366403584.0f,
                                1.0e-45f,
                                -1.0e-45f,
                                1.1754942e-38f,
                                1.17549435e-38f,
                                3.4028235e38f};

/* A double biased towards integers, halves, range edges, subnormals, NaN and infinity. */
static uint64_t rnd_double(void) {
    switch (rnd() % 10) {
    case 0:
        return dbits((double)(int32_t)rnd());
    case 1:
        return dbits((double)(int32_t)rnd() + 0.5);
    case 2:
        return dbits((double)(int64_t)rnd());
    case 3:
        return dbits((double)((int64_t)rnd() >> (rnd() % 60)) / (double)(1u << (rnd() % 20)));
    case 4:
        return dbits(d_edges[rnd() % (sizeof d_edges / sizeof d_edges[0])]);
    case 5:
        return 0x7ff0000000000000ULL | (rnd() & 0x800fffffffffffffULL); /* NaN or infinity, either sign */
    case 6:
        return rnd() & 0x800fffffffffffffULL; /* zero or subnormal */
    case 7:                                   /* exponent 2^-2 .. 2^90 */
        return (rnd() & 0x800fffffffffffffULL) | (uint64_t)(1021 + rnd() % 93) << 52;
    default:
        return rnd();
    }
}

static uint32_t rnd_float(void) {
    switch (rnd() % 9) {
    case 0:
        return fbits((float)(int32_t)rnd());
    case 1:
        return fbits((float)((int32_t)rnd() >> (rnd() % 31)) + 0.5f);
    case 2:
        return fbits((float)(int64_t)rnd());
    case 3:
        return fbits(f_edges[rnd() % (sizeof f_edges / sizeof f_edges[0])]);
    case 4:
        return 0x7f800000u | ((uint32_t)rnd() & 0x807fffffu);
    case 5:
        return (uint32_t)rnd() & 0x807fffffu;
    case 6: /* exponent 2^-2 .. 2^70 */
        return ((uint32_t)rnd() & 0x807fffffu) | (uint32_t)(125 + rnd() % 73) << 23;
    default:
        return (uint32_t)rnd();
    }
}

static const int fe_modes[4] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};

/* Reference FRINT<lim+1><Z|X> on one element. */
static uint64_t ref_frint(uint64_t b, int dbl, int lim, int rmode, int fz, uint32_t *fl) {
    *fl = 0u;
    if (dbl) {
        const double x = bitsd(b);
        const double minv = -ldexp(1.0, lim);
        if (isnan(x) || isinf(x)) {
            *fl = FPSR_IOC;
            return dbits(minv);
        }
        if (fz && fpclassify(x) == FP_SUBNORMAL) {
            *fl = FPSR_IDC;
            return dbits(copysign(0.0, x));
        }
        fesetround(fe_modes[rmode]);
        volatile double vx = x;
        const double r = rint(vx);
        fesetround(FE_TONEAREST);
        if (r < minv || r >= -minv) {
            *fl = FPSR_IOC;
            return dbits(minv);
        }
        if (r != x) *fl = FPSR_IXC;
        return dbits(r);
    }
    const float x = bitsf((uint32_t)b);
    const float minv = -ldexpf(1.0f, lim);
    if (isnan(x) || isinf(x)) {
        *fl = FPSR_IOC;
        return fbits(minv);
    }
    if (fz && fpclassify(x) == FP_SUBNORMAL) {
        *fl = FPSR_IDC;
        return fbits(copysignf(0.0f, x));
    }
    fesetround(fe_modes[rmode]);
    volatile float vx = x;
    const float r = rintf(vx);
    fesetround(FE_TONEAREST);
    if (r < minv || r >= -minv) {
        *fl = FPSR_IOC;
        return fbits(minv);
    }
    if (r != x) *fl = FPSR_IXC;
    return fbits(r);
}

/* Reference FJCVTZS: returns Wd, sets *z (NZCV.Z) and *fl. */
static uint32_t ref_fjcvtzs(uint64_t b, int fz, uint32_t *z, uint32_t *fl) {
    const double x = bitsd(b);
    *z = 0u;
    *fl = 0u;
    if (isnan(x) || isinf(x)) {
        *fl = FPSR_IOC;
        return 0u;
    }
    if (fz && fpclassify(x) == FP_SUBNORMAL) {
        *fl = FPSR_IDC; /* flushed to zero, Z clear for both signs (FPToFixedJS; an M1 sets it for +) */
        return 0u;
    }
    const double t = trunc(x);
    const int in_range = t >= -2147483648.0 && t <= 2147483647.0;
    const uint32_t res = (uint32_t)(int64_t)fmod(t, 4294967296.0);
    if (!in_range)
        *fl = FPSR_IOC;
    else if (t != x)
        *fl = FPSR_IXC;
    *z = (in_range && t == x && !(x == 0.0 && signbit(x))) ? 1u : 0u;
    return res;
}

struct form {
    const char *name;
    uint32_t base;          /* Rd = Rn = 0 */
    int dbl, lim, x, lanes; /* lanes 0: scalar */
};

static const struct form forms[] = {
    {"frint32z s", 0x1e284000u, 0, 31, 0, 0},    {"frint32x s", 0x1e28c000u, 0, 31, 1, 0},
    {"frint64z s", 0x1e294000u, 0, 63, 0, 0},    {"frint64x s", 0x1e29c000u, 0, 63, 1, 0},
    {"frint32z d", 0x1e684000u, 1, 31, 0, 0},    {"frint32x d", 0x1e68c000u, 1, 31, 1, 0},
    {"frint64z d", 0x1e694000u, 1, 63, 0, 0},    {"frint64x d", 0x1e69c000u, 1, 63, 1, 0},
    {"frint32z v.2s", 0x0e21e800u, 0, 31, 0, 2}, {"frint32x v.2s", 0x2e21e800u, 0, 31, 1, 2},
    {"frint64z v.2s", 0x0e21f800u, 0, 63, 0, 2}, {"frint64x v.2s", 0x2e21f800u, 0, 63, 1, 2},
    {"frint32z v.4s", 0x4e21e800u, 0, 31, 0, 4}, {"frint32x v.4s", 0x6e21e800u, 0, 31, 1, 4},
    {"frint64z v.4s", 0x4e21f800u, 0, 63, 0, 4}, {"frint64x v.4s", 0x6e21f800u, 0, 63, 1, 4},
    {"frint32z v.2d", 0x4e61e800u, 1, 31, 0, 2}, {"frint32x v.2d", 0x6e61e800u, 1, 31, 1, 2},
    {"frint64z v.2d", 0x4e61f800u, 1, 63, 0, 2}, {"frint64x v.2d", 0x6e61f800u, 1, 63, 1, 2},
};

static void ctx_reset(uint32_t fpcr, uint32_t fpsr) {
    for (size_t i = 0; i < sizeof ctx_mem / 8; ++i)
        ctx_mem[i] = rnd();
    *(uint32_t *)((uint8_t *)ctx_mem + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
    *(uint32_t *)((uint8_t *)ctx_mem + CTX_FPCR_OFF) = fpcr;
    *(uint32_t *)((uint8_t *)ctx_mem + CTX_FPSR_OFF) = fpsr;
    CTX->flavor = 0x15u;
    CTX->pc = 0x100000000ULL;
}

static uint64_t *qreg(uint32_t r) {
    return ctx_mem + (CTX_NEON_Q_OFF / 8) + 2u * r;
}

static uint32_t fpsr_of(void) {
    return *(uint32_t *)((uint8_t *)ctx_mem + CTX_FPSR_OFF);
}

/* Only Vd (or Wd and NZCV), FPSR and the PC may change. */
static int rest_unchanged(uint32_t rd, int vreg) {
    static uint64_t a[0x350 / 8];
    memcpy(a, ctx_mem, sizeof a);
    if (vreg) {
        a[CTX_NEON_Q_OFF / 8 + 2u * rd] = before[CTX_NEON_Q_OFF / 8 + 2u * rd];
        a[CTX_NEON_Q_OFF / 8 + 2u * rd + 1u] = before[CTX_NEON_Q_OFF / 8 + 2u * rd + 1u];
    } else {
        arm_saved_state64_t *s = (arm_saved_state64_t *)a;
        const arm_saved_state64_t *o = (const arm_saved_state64_t *)before;
        set_reg(s, rd, get_reg(o, rd));
        s->cpsr = o->cpsr;
    }
    ((arm_saved_state64_t *)a)->pc = ((const arm_saved_state64_t *)before)->pc;
    *(uint32_t *)((uint8_t *)a + CTX_FPSR_OFF) = *(const uint32_t *)((const uint8_t *)before + CTX_FPSR_OFF);
    return memcmp(a, before, sizeof a) == 0;
}

static unsigned long checked;

static int check_frint(const struct form *f, uint32_t rd, uint32_t rn, uint32_t fpcr, uint32_t fpsr0,
                       const uint64_t in[2]) {
    const uint32_t w = f->base | rn << 5 | rd;
    ctx_reset(fpcr, fpsr0);
    qreg(rn)[0] = in[0];
    qreg(rn)[1] = in[1];
    memcpy(before, ctx_mem, sizeof before);
    const int rmode = f->x ? (int)((fpcr >> 22) & 3u) : 3;
    const int fz = (fpcr & FPCR_FZ) != 0u;
    uint64_t exp[2] = {0u, 0u};
    uint32_t fl = 0u, f1;
    if (f->lanes == 0) {
        exp[0] = ref_frint(f->dbl ? in[0] : (in[0] & 0xffffffffu), f->dbl, f->lim, rmode, fz, &fl);
    } else if (f->dbl) {
        for (int i = 0; i < 2; ++i) {
            exp[i] = ref_frint(in[i], 1, f->lim, rmode, fz, &f1);
            fl |= f1;
        }
    } else {
        for (int i = 0; i < f->lanes; ++i) {
            const uint64_t e = (in[i >> 1] >> (32 * (i & 1))) & 0xffffffffu;
            exp[i >> 1] |= ref_frint(e, 0, f->lim, rmode, fz, &f1) << (32 * (i & 1));
            fl |= f1;
        }
    }
    const int rc = fp_fast_emulate(CTX, w);
    ++checked;
    if (rc != SHIM_HANDLED || qreg(rd)[0] != exp[0] || qreg(rd)[1] != exp[1] || fpsr_of() != (fpsr0 | fl) ||
        CTX->pc != 0x100000004ULL || !rest_unchanged(rd, 1)) {
        fprintf(stderr,
                "MISMATCH %s (%#010x) fpcr=%#x in=%016llx:%016llx got rc=%d %016llx:%016llx fpsr=%#x"
                " want %016llx:%016llx fpsr=%#x\n",
                f->name, w, fpcr, (unsigned long long)in[1], (unsigned long long)in[0], rc,
                (unsigned long long)qreg(rd)[1], (unsigned long long)qreg(rd)[0], fpsr_of(),
                (unsigned long long)exp[1], (unsigned long long)exp[0], fpsr0 | fl);
        return 1;
    }
    return 0;
}

static int check_fjcvtzs(uint32_t rd, uint32_t rn, uint32_t fpcr, uint32_t fpsr0, uint64_t in) {
    const uint32_t w = 0x1e7e0000u | rn << 5 | rd;
    ctx_reset(fpcr, fpsr0);
    qreg(rn)[0] = in;
    memcpy(before, ctx_mem, sizeof before);
    uint32_t z, fl;
    const uint32_t res = ref_fjcvtzs(in, (fpcr & FPCR_FZ) != 0u, &z, &fl);
    const uint32_t cpsr0 = CTX->cpsr;
    const uint64_t want_rd = rd == 31u ? 0u : (uint64_t)res; /* WZR discards the result */
    const int rc = fp_fast_emulate(CTX, w);
    ++checked;
    if (rc != SHIM_HANDLED || get_reg(CTX, rd) != want_rd ||
        CTX->cpsr != ((cpsr0 & 0x0fffffffu) | (z ? 0x40000000u : 0u)) || fpsr_of() != (fpsr0 | fl) ||
        CTX->pc != 0x100000004ULL || !rest_unchanged(rd, 0)) {
        fprintf(stderr,
                "MISMATCH fjcvtzs (%#010x) fpcr=%#x in=%016llx got rc=%d w=%#llx cpsr=%#x fpsr=%#x"
                " want w=%#llx z=%u fpsr=%#x\n",
                w, fpcr, (unsigned long long)in, rc, (unsigned long long)get_reg(CTX, rd), CTX->cpsr,
                fpsr_of(), (unsigned long long)want_rd, z, fpsr0 | fl);
        return 1;
    }
    return 0;
}

/* Results an M1 gives (fpcheck.c), so the reference itself is pinned down at the edges. The one exception is
 * FJCVTZS of a positive subnormal with FZ: Z is clear, as in Arm's pseudocode and on an M4. */
static int check_known(void) {
    static const struct {
        uint32_t w, fpcr;
        double in, out;
        uint32_t fpsr;
    } k[] = {
        {0x1e684000u, 0u, 2147483647.2, 2147483647.0, FPSR_IXC},
        {0x1e684000u, 0u, 2147483648.0, -2147483648.0, FPSR_IOC},
        {0x1e684000u, 0u, -2147483648.9, -2147483648.0, FPSR_IXC},
        {0x1e684000u, 0u, -2147483649.0, -2147483648.0, FPSR_IOC},
        {0x1e684000u, 0u, -0.3, -0.0, FPSR_IXC},
        {0x1e684000u, 0u, NAN, -2147483648.0, FPSR_IOC},
        {0x1e68c000u, 0u, 2.5, 2.0, FPSR_IXC},
        {0x1e68c000u, 1u << 22, 2.5, 3.0, FPSR_IXC},
        {0x1e68c000u, 2u << 22, -2.5, -3.0, FPSR_IXC},
        {0x1e68c000u, 1u << 22, 2147483647.5, -2147483648.0, FPSR_IOC},
        {0x1e69c000u, 0u, 9223372036854775808.0, -9223372036854775808.0, FPSR_IOC},
        {0x1e694000u, 0u, -9223372036854775808.0, -9223372036854775808.0, 0u},
        {0x1e684000u, FPCR_FZ, 4.9406564584124654e-324, 0.0, FPSR_IDC},
        {0x1e684000u, FPCR_FZ, -4.9406564584124654e-324, -0.0, FPSR_IDC},
        {0x1e684000u, 0u, -4.9406564584124654e-324, -0.0, FPSR_IXC},
        {0x1e284000u, 0u, 2147483648.0, -2147483648.0, FPSR_IOC}, /* single */
        {0x1e294000u, 0u, -9223372036854775808.0, -9223372036854775808.0, 0u},
        {0x1e28c000u, 3u << 22, -7.75, -7.0, FPSR_IXC},
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        const int sgl = !((k[i].w >> 22) & 1u);
        const uint64_t in = sgl ? fbits((float)k[i].in) : dbits(k[i].in);
        const uint64_t out = sgl ? fbits((float)k[i].out) : dbits(k[i].out);
        ctx_reset(k[i].fpcr, 0u);
        qreg(0)[0] = in | (sgl ? (rnd() << 32) : 0u);
        qreg(0)[1] = rnd();
        if (fp_fast_emulate(CTX, k[i].w | 1u) != SHIM_HANDLED || qreg(1)[0] != out || qreg(1)[1] != 0u ||
            fpsr_of() != k[i].fpsr) {
            fprintf(stderr, "KNOWN %zu: %#010x in=%#llx got %#llx fpsr=%#x\n", i, k[i].w | 1u,
                    (unsigned long long)in, (unsigned long long)qreg(1)[0], fpsr_of());
            return 1;
        }
    }
    static const struct {
        uint64_t in;
        uint32_t fpcr, w, z, fpsr;
    } j[] = {
        {0x41dfffffffc00000ULL /* 2147483647 */, 0u, 0x7fffffffu, 1u, 0u},
        {0x41e0000000000000ULL /* 2^31 */, 0u, 0x80000000u, 0u, FPSR_IOC},
        {0xc1e0000000000000ULL /* -2^31 */, 0u, 0x80000000u, 1u, 0u},
        {0x41f0000000100000ULL /* 2^32 + 1 */, 0u, 1u, 0u, FPSR_IOC},
        {0xc00c000000000000ULL /* -3.5 */, 0u, 0xfffffffdu, 0u, FPSR_IXC},
        {0x8000000000000000ULL /* -0.0 */, 0u, 0u, 0u, 0u},
        {0x0000000000000000ULL /* +0.0 */, 0u, 0u, 1u, 0u},
        {0x0000000000000001ULL /* min subnormal */, 0u, 0u, 0u, FPSR_IXC},
        {0x0000000000000001ULL /* min subnormal, FZ */, FPCR_FZ, 0u, 0u, FPSR_IDC},
        {0x000fffffffffffffULL /* max subnormal, FZ */, FPCR_FZ, 0u, 0u, FPSR_IDC},
        {0x0000000000000000ULL /* +0.0, FZ */, FPCR_FZ, 0u, 1u, 0u},
        {0x8000000000000001ULL /* -min subnormal, FZ */, FPCR_FZ, 0u, 0u, FPSR_IDC},
        {0xc1e0000000100000ULL /* -2147483648.5 truncates into range */, 0u, 0x80000000u, 0u, FPSR_IXC},
        {0x4530000000000000ULL /* 2^84 */, 0u, 0u, 0u, FPSR_IOC},
        {0x44effffffffffffeULL /* just under 2^80: Wd keeps the low 32 bits */, 0u, 0xf0000000u, 0u,
         FPSR_IOC},
        {0xc4effffffffffffeULL /* its negation */, 0u, 0x10000000u, 0u, FPSR_IOC},
        {0x7ff0000000000000ULL /* +inf */, 0u, 0u, 0u, FPSR_IOC},
    };
    for (size_t i = 0; i < sizeof j / sizeof j[0]; ++i) {
        ctx_reset(j[i].fpcr, 0u);
        CTX->cpsr = 0xf0000000u;
        qreg(2)[0] = j[i].in;
        if (fp_fast_emulate(CTX, 0x1e7e0043u /* fjcvtzs w3, d2 */) != SHIM_HANDLED || CTX->x[3] != j[i].w ||
            CTX->cpsr != (j[i].z ? 0x40000000u : 0u) || fpsr_of() != j[i].fpsr) {
            fprintf(stderr, "KNOWN fjcvtzs %zu: in=%#llx got w=%#llx cpsr=%#x fpsr=%#x\n", i,
                    (unsigned long long)j[i].in, (unsigned long long)CTX->x[3], CTX->cpsr, fpsr_of());
            return 1;
        }
    }
    return 0;
}

/* Every word the fast path claims is one of the forms above, and no word it claims is one the Tier 1 or Tier 3
 * decoders after it match. Exhaustive over the free bits of each encoding; random words elsewhere. */
static int check_decode(void) {
    unsigned long claimed = 0;
    ctx_reset(0u, 0u);
    memcpy(before, ctx_mem, sizeof before);
    for (uint32_t hi = 0; hi < 0x10000u; ++hi) {
        for (uint32_t lo = 0; lo < 0x10000u; lo += 0x400u) { /* bits 15:10; Rn/Rd fixed */
            const uint32_t w = hi << 16 | lo | 0x3e2u;
            const int rc = fp_fast_emulate(CTX, w);
            const int is_frint_s = (w & 0xffbe7c00u) == 0x1e284000u;
            const int is_frint_v = (w & 0x9fbfec00u) == 0x0e21e800u && !((w >> 22) & 1u && !((w >> 30) & 1u));
            const int is_fjcvtzs = (w & 0xfffffc00u) == 0x1e7e0000u;
            if ((rc == SHIM_HANDLED) != (is_frint_s || is_frint_v || is_fjcvtzs)) {
                fprintf(stderr, "DECODE %#010x rc=%d\n", w, rc);
                return 1;
            }
            if (rc != SHIM_HANDLED) {
                if (memcmp(ctx_mem, before, sizeof before)) {
                    fprintf(stderr, "DECODE %#010x changed state but was not handled\n", w);
                    return 1;
                }
                continue;
            }
            ++claimed;
            memcpy(ctx_mem, before, sizeof before);
            uint32_t repl;
            if (tier1_rewrite_word(w, &repl) || (w & 0xff200400u) == 0xf8200400u ||
                (w & 0x3f200c00u) == 0x19000000u || (w & 0xff000000u) == 0xce000000u) {
                fprintf(stderr, "DECODE %#010x overlaps a later decoder\n", w);
                return 1;
            }
        }
    }
    /* 8 scalar FRINT + 12 vector FRINT + 1 FJCVTZS opcode patterns per (Rn, Rd). */
    if (claimed != 21u) {
        fprintf(stderr, "DECODE claimed %lu patterns, want 21\n", claimed);
        return 1;
    }
    /* Reserved neighbours must stay SIGILL: half precision / ftype 10, and vector sz=1 with Q=0. */
    static const uint32_t reserved[] = {0x1ee84000u, 0x1ea84000u, 0x1ee9c000u, 0x0e61e800u, 0x2e61f800u};
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; ++i) {
        ctx_reset(0u, 0u);
        if (fp_fast_emulate(CTX, reserved[i]) != SHIM_UNHANDLED) {
            fprintf(stderr, "DECODE reserved %#010x was emulated\n", reserved[i]);
            return 1;
        }
    }
    /* No NEON save area: nothing is emulated. */
    ctx_reset(0u, 0u);
    *(uint32_t *)((uint8_t *)ctx_mem + CTX_NEON_FLAVOR_OFF) = 0u;
    if (fp_fast_emulate(CTX, 0x1e68401fu) != SHIM_UNHANDLED ||
        fp_fast_emulate(CTX, 0x1e7e0000u) != SHIM_UNHANDLED) {
        fprintf(stderr, "DECODE emulated without a NEON save area\n");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    const int cases = argc > 1 ? atoi(argv[1]) : 4000;
    if (check_known()) return 1;
    printf("known values: ok\n");
    if (check_decode()) return 1;
    printf("decode: ok\n");
    for (uint32_t cfg = 0; cfg < 8u; ++cfg) {
        const uint32_t fpcr = (cfg & 3u) << 22 | ((cfg & 4u) ? FPCR_FZ : 0u);
        for (size_t fi = 0; fi < sizeof forms / sizeof forms[0]; ++fi) {
            const struct form *f = &forms[fi];
            const size_t nedge =
                f->dbl ? sizeof d_edges / sizeof d_edges[0] : sizeof f_edges / sizeof f_edges[0];
            for (size_t k = 0; k < nedge + (size_t)cases; ++k) {
                uint64_t in[2];
                if (k < nedge) {
                    const uint64_t e = f->dbl ? dbits(d_edges[k]) : fbits(f_edges[k]);
                    const uint64_t neg = f->dbl ? dbits(-d_edges[k]) : fbits(-f_edges[k]);
                    in[0] = f->dbl ? e : (e | neg << 32);
                    in[1] = f->dbl ? neg
                                   : (fbits(f_edges[(k + 1) % nedge]) |
                                      (uint64_t)fbits(f_edges[(k + 2) % nedge]) << 32);
                } else if (f->dbl) {
                    in[0] = rnd_double();
                    in[1] = rnd_double();
                } else {
                    in[0] = rnd_float() | (uint64_t)rnd_float() << 32;
                    in[1] = rnd_float() | (uint64_t)rnd_float() << 32;
                }
                const uint32_t rd = (uint32_t)rnd() & 31u;
                const uint32_t rn = (k & 3u) == 0u ? rd : ((uint32_t)rnd() & 31u); /* a quarter alias Rd */
                const uint32_t fpsr0 = (k & 7u) == 0u ? ((uint32_t)rnd() & 0x9fu) : 0u;
                if (check_frint(f, rd, rn, fpcr, fpsr0, in)) return 1;
            }
        }
        const size_t nedge = sizeof d_edges / sizeof d_edges[0];
        for (size_t k = 0; k < 2u * nedge + 4u * (size_t)cases; ++k) {
            const uint64_t in =
                k < 2u * nedge ? dbits((k & 1u) ? -d_edges[k / 2] : d_edges[k / 2]) : rnd_double();
            const uint32_t fpsr0 = (k & 7u) == 0u ? ((uint32_t)rnd() & 0x9fu) : 0u;
            if (check_fjcvtzs((uint32_t)rnd() & 31u, (uint32_t)rnd() & 31u, fpcr, fpsr0, in)) return 1;
        }
        printf("fpcr %#010x: ok\n", fpcr);
    }
    printf("%lu emulations matched the reference\nPASS\n", checked);
    return 0;
}
