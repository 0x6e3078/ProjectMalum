// fpcheck: the shim's FEAT_FRINTTS / FEAT_JSCVT emulation (el0_translate.h) against the real instructions.
//
// Runs on Apple silicon, which has both features. Every scalar and vector FRINT32/64 Z/X form and FJCVTZS is
// executed natively and emulated on a synthetic saved context, for every FPCR.RMode with FZ off and on, over
// edge values and a fixed pseudo-random sequence. Compares Vd (all 128 bits) or Wd, NZCV and FPSR. Also checks
// that the reserved neighbours the emulation refuses are UNDEFINED on the hardware.
//
// Build (on the Mac): clang -O2 -I.. fpcheck.c fprun.s -o fpcheck
// Usage: fpcheck [CASES]   (random inputs per form and FPCR setting, default 200000)
//
// Apple cores do not all agree on one case: FJCVTZS of a positive subnormal with FPCR.FZ set. Arm's
// FPToFixedJS() leaves NZCV.Z clear, and so do an M4 (elkir0) and an M5 Max (Cosmo); an M1 sets it. Wd = 0 and
// FPSR.IDC are the same everywhere. The shim follows the specification, so on an M1 this program counts those
// cases as the known M1 difference, not as mismatches. Anything else that differs is still a mismatch.
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "el0_translate.h"

// io[0..1] V0 in, io[2] FPCR, io[3] NZCV in/out, io[4] FPSR out, io[5] X1 in/out, io[6..7] V1 in/out.
void fp_run(uint64_t io[8], const void *insn);

static uint64_t rng_state = 0x2545f4914f6cdd1dULL;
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
static uint32_t fbits(float f) {
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}

static const double d_edges[] = {0.0,
                                 0.5,
                                 1.0,
                                 1.5,
                                 2.5,
                                 0.49999999999999994,
                                 2147483647.0,
                                 2147483647.5,
                                 2147483647.9,
                                 2147483648.0,
                                 2147483648.5,
                                 2147483648.9,
                                 2147483649.0,
                                 4294967295.0,
                                 4294967296.0,
                                 4294967297.5,
                                 4503599627370495.5,
                                 4503599627370496.0,
                                 9007199254740993.0,
                                 9223372036854774784.0,
                                 9223372036854775808.0,
                                 9223372036854777856.0,
                                 18446744073709551616.0,
                                 1.9342813113834067e25,
                                 3.0e25,
                                 1.0e300,
                                 4.9406564584124654e-324,
                                 2.2250738585072009e-308,
                                 2.2250738585072014e-308,
                                 1.7976931348623157e308,
                                 __builtin_inf(),
                                 __builtin_nan("")};

static const float f_edges[] = {0.0f,
                                0.5f,
                                1.5f,
                                2.5f,
                                8388607.5f,
                                16777216.0f,
                                2147483520.0f,
                                2147483648.0f,
                                2147483904.0f,
                                9223371487098961920.0f,
                                9223372036854775808.0f,
                                9223373136366403584.0f,
                                1.0e-45f,
                                1.1754942e-38f,
                                1.17549435e-38f,
                                3.4028235e38f,
                                __builtin_inff(),
                                __builtin_nanf("")};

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
    case 4: {
        const uint64_t e = dbits(d_edges[rnd() % (sizeof d_edges / sizeof d_edges[0])]);
        return e ^ (rnd() & 0x8000000000000000ULL) ^ (rnd() % 4 == 0 ? rnd() % 3 : 0); // and its neighbours
    }
    case 5:
        return 0x7ff0000000000000ULL | (rnd() & 0x800fffffffffffffULL);
    case 6:
        return rnd() & 0x800fffffffffffffULL;
    case 7:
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
    case 3: {
        const uint32_t e = fbits(f_edges[rnd() % (sizeof f_edges / sizeof f_edges[0])]);
        return e ^ ((uint32_t)rnd() & 0x80000000u) ^ (rnd() % 4 == 0 ? (uint32_t)(rnd() % 3) : 0u);
    }
    case 4:
        return 0x7f800000u | ((uint32_t)rnd() & 0x807fffffu);
    case 5:
        return (uint32_t)rnd() & 0x807fffffu;
    case 6:
        return ((uint32_t)rnd() & 0x807fffffu) | (uint32_t)(125 + rnd() % 73) << 23;
    default:
        return (uint32_t)rnd();
    }
}

struct form {
    const char *name;
    uint32_t base; // Rd = Rn = 0
    int dbl, gpr;  // dbl: inputs are doubles; gpr: FJCVTZS (Wd, NZCV)
};

static const struct form forms[] = {
    {"frint32z s", 0x1e284000u, 0, 0},  {"frint32x s", 0x1e28c000u, 0, 0},
    {"frint64z s", 0x1e294000u, 0, 0},  {"frint64x s", 0x1e29c000u, 0, 0},
    {"frint32z d", 0x1e684000u, 1, 0},  {"frint32x d", 0x1e68c000u, 1, 0},
    {"frint64z d", 0x1e694000u, 1, 0},  {"frint64x d", 0x1e69c000u, 1, 0},
    {"frint32z 2s", 0x0e21e800u, 0, 0}, {"frint32x 2s", 0x2e21e800u, 0, 0},
    {"frint64z 2s", 0x0e21f800u, 0, 0}, {"frint64x 2s", 0x2e21f800u, 0, 0},
    {"frint32z 4s", 0x4e21e800u, 0, 0}, {"frint32x 4s", 0x6e21e800u, 0, 0},
    {"frint64z 4s", 0x4e21f800u, 0, 0}, {"frint64x 4s", 0x6e21f800u, 0, 0},
    {"frint32z 2d", 0x4e61e800u, 1, 0}, {"frint32x 2d", 0x6e61e800u, 1, 0},
    {"frint64z 2d", 0x4e61f800u, 1, 0}, {"frint64x 2d", 0x6e61f800u, 1, 0},
    {"fjcvtzs", 0x1e7e0000u, 1, 1},
};
enum { NFORMS = sizeof forms / sizeof forms[0] };

// Reserved neighbours: half precision / ftype 10 scalar, vector sz=1 with Q=0.
static const uint32_t reserved[] = {0x1ee84001u, 0x1ea84001u, 0x1ee9c001u, 0x0e61e801u, 0x2e61f801u};
enum { NRESERVED = sizeof reserved / sizeof reserved[0] };

static sigjmp_buf ill_jump;
static void on_ill(int sig) {
    siglongjmp(ill_jump, sig);
}

static uint64_t ctx[0x350 / 8];

int main(int argc, char **argv) {
    const long cases = argc > 1 ? atol(argv[1]) : 200000;
    uint32_t *code =
        mmap(NULL, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (code == MAP_FAILED) {
        perror("mmap MAP_JIT");
        return 1;
    }
    pthread_jit_write_protect_np(0);
    for (int i = 0; i < NFORMS; ++i) {
        code[2 * i] = forms[i].base | 1u; // Vd/Wd = 1, Vn/Dn = 0
        code[2 * i + 1] = 0xd65f03c0u;    // ret
    }
    for (int i = 0; i < NRESERVED; ++i) {
        code[2 * (NFORMS + i)] = reserved[i];
        code[2 * (NFORMS + i) + 1] = 0xd65f03c0u;
    }
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code, 0x4000);

    struct sigaction action = {.sa_handler = on_ill};
    sigaction(SIGILL, &action, NULL);
    for (int i = 0; i < NRESERVED; ++i) {
        static uint64_t io[8];
        memset(io, 0, sizeof io);
        int sig = sigsetjmp(ill_jump, 1);
        if (sig == 0) fp_run(io, &code[2 * (NFORMS + i)]);
        __asm__ volatile("msr fpcr, xzr");
        memset(ctx, 0, sizeof ctx);
        *(uint32_t *)((uint8_t *)ctx + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
        const int rc = fp_fast_emulate((arm_saved_state64_t *)ctx, reserved[i]);
        if (sig != SIGILL || rc != SHIM_UNHANDLED) {
            printf("RESERVED %#010x: hardware signal %d, emulation rc %d\n", reserved[i], sig, rc);
            return 1;
        }
    }
    printf("reserved encodings: UNDEFINED on hardware, refused by the emulation\n");

    unsigned long checked = 0, mismatches = 0, known_m1 = 0;
    static unsigned long form_bad[8][NFORMS];
    for (uint32_t cfg = 0; cfg < 8u; ++cfg) {
        const uint64_t fpcr = (uint64_t)(cfg & 3u) << 22 | ((cfg & 4u) ? FPCR_FZ : 0u);
        unsigned long cfg_bad = 0;
        for (int fi = 0; fi < NFORMS; ++fi) {
            const struct form *f = &forms[fi];
            const long nedge = f->dbl ? (long)(sizeof d_edges / sizeof d_edges[0])
                                      : (long)(sizeof f_edges / sizeof f_edges[0]);
            for (long k = 0; k < 2 * nedge + cases; ++k) {
                uint64_t io[8] = {0};
                if (k < 2 * nedge) {
                    const uint64_t s = (k & 1) ? 0x8000000000000000ULL : 0u;
                    if (f->dbl) {
                        io[0] = dbits(d_edges[k / 2]) ^ s;
                        io[1] = dbits(d_edges[(k / 2 + 1) % nedge]) ^ (s ^ 0x8000000000000000ULL);
                    } else {
                        const uint64_t a = fbits(f_edges[k / 2]) ^ (uint32_t)(s >> 32);
                        const uint64_t b = fbits(f_edges[(k / 2 + 1) % nedge]);
                        io[0] = a | b << 32;
                        io[1] = fbits(f_edges[(k / 2 + 2) % nedge]) | a << 32;
                    }
                } else if (f->dbl) {
                    io[0] = rnd_double();
                    io[1] = rnd_double();
                } else {
                    io[0] = rnd_float() | (uint64_t)rnd_float() << 32;
                    io[1] = rnd_float() | (uint64_t)rnd_float() << 32;
                }
                const uint64_t nzcv0 = (rnd() & 15u) << 28;
                const uint64_t x1 = rnd(), v1lo = rnd(), v1hi = rnd();
                io[2] = fpcr;
                io[3] = nzcv0;
                io[5] = x1;
                io[6] = v1lo;
                io[7] = v1hi;
                const uint64_t in0 = io[0], in1 = io[1];
                fp_run(io, &code[2 * fi]);

                memset(ctx, 0, sizeof ctx);
                arm_saved_state64_t *ss = (arm_saved_state64_t *)ctx;
                ss->flavor = 0x15u;
                ss->pc = 0x10000;
                ss->cpsr = (uint32_t)nzcv0;
                ss->x[1] = x1;
                *(uint32_t *)((uint8_t *)ctx + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
                *(uint32_t *)((uint8_t *)ctx + CTX_FPCR_OFF) = (uint32_t)fpcr;
                uint64_t *q = ctx + CTX_NEON_Q_OFF / 8;
                q[0] = in0;
                q[1] = in1;
                q[2] = v1lo;
                q[3] = v1hi;
                const int rc = fp_fast_emulate(ss, f->base | 1u);
                const uint32_t fpsr = *(uint32_t *)((uint8_t *)ctx + CTX_FPSR_OFF);
                int bad = rc != SHIM_HANDLED || ss->pc != 0x10004 || fpsr != (uint32_t)io[4];
                if (f->gpr)
                    bad |= ss->x[1] != io[5] || ss->cpsr != (uint32_t)io[3] || q[2] != v1lo || q[3] != v1hi;
                else
                    bad |= q[2] != io[6] || q[3] != io[7] || ss->x[1] != x1 || ss->cpsr != (uint32_t)nzcv0;
                ++checked;
                const int pos_subnormal = in0 != 0u && in0 < 0x0010000000000000ULL;
                if (bad && f->gpr && (fpcr & FPCR_FZ) && pos_subnormal && io[3] == 0x40000000u &&
                    ss->cpsr == 0u) {
                    ss->cpsr = 0x40000000u; // the M1's Z: everything else has to match
                    if (rc == SHIM_HANDLED && ss->pc == 0x10004 && fpsr == (uint32_t)io[4] &&
                        ss->x[1] == io[5] && q[2] == v1lo && q[3] == v1hi) {
                        ++known_m1;
                        continue;
                    }
                    ss->cpsr = 0u;
                }
                if (bad) {
                    ++cfg_bad;
                    ++form_bad[cfg][fi];
                    if (++mismatches <= 20)
                        printf("MISMATCH %s fpcr=%#llx in=%016llx:%016llx hw v1=%016llx:%016llx x1=%#llx "
                               "nzcv=%#llx"
                               " fpsr=%#llx | emu v1=%016llx:%016llx x1=%#llx nzcv=%#x fpsr=%#x\n",
                               f->name, (unsigned long long)fpcr, (unsigned long long)in1,
                               (unsigned long long)in0, (unsigned long long)io[7], (unsigned long long)io[6],
                               (unsigned long long)io[5], (unsigned long long)io[3],
                               (unsigned long long)io[4], (unsigned long long)q[3], (unsigned long long)q[2],
                               (unsigned long long)ss->x[1], ss->cpsr, fpsr);
                }
            }
        }
        printf("fpcr %#010llx: %s\n", (unsigned long long)fpcr, cfg_bad ? "MISMATCH" : "ok");
        for (int fi = 0; fi < NFORMS; ++fi)
            if (form_bad[cfg][fi]) printf("  %s: %lu mismatches\n", forms[fi].name, form_bad[cfg][fi]);
    }
    printf("%lu cases, %lu mismatches\n", checked, mismatches);
    if (known_m1)
        printf("known M1 difference: %lu positive subnormals with FZ, where fjcvtzs sets Z (not an error)\n",
               known_m1);
    if (mismatches) return 1;
    printf("PASS\n");
    return 0;
}
