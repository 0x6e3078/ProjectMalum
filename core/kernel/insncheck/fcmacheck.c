// fcmacheck: the shim's FCMLA / FCADD / FMLAL / FMLSL emulation (fcma_emulate.h, fcma_fp.S) against the real ones.
//
// Runs on Apple silicon, which has FEAT_FCMA and FEAT_FHM. Goes through every form: size, 64 or 128 bits, rotation,
// index. A word the hardware runs must be emulated, with the same Vd (all 128 bits) and FPSR for every FPCR.RMode with
// FZ, FZ16 and DN off and on, over random values with many NaNs, infinities, subnormals and zeros. A reserved one must
// be refused.
//
// Build (on the Mac): clang -O2 -DMALUM_FP_AT_EL0 -I.. fcmacheck.c ../fcma_fp.S -o fcmacheck
// Usage: fcmacheck [CASES]   (random inputs per form and FPCR setting, default 2000)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "fcma_emulate.h"

static uint64_t rng_state = 0x2545f4914f6cdd1dULL;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state * 2685821657736338717ULL;
}

static uint64_t element(int eb, int fb) {
    const uint64_t top = (1ULL << eb) - 1, quiet = 1ULL << (fb - 1);
    uint64_t e = top / 2 - 8 + rnd() % 16, f = rnd() & ((1ULL << fb) - 1);
    switch (rnd() % 12) {
    case 0:
        e = top, f = 0; // infinity
        break;
    case 1:
        e = top, f |= quiet;
        break;
    case 2:
        e = top, f = (f & ~quiet) | 1; // signalling NaN
        break;
    case 3:
        e = f = 0;
        break;
    case 4:
        e = 0; // subnormal
        break;
    case 5:
        e = top - 1;
        break;
    case 6:
        e = 1 + rnd() % 3;
        break;
    case 7:
        e = rnd() % top;
        break;
    }
    return (rnd() & 1) << (eb + fb) | e << fb | f;
}

static void fill(uint64_t v[2], uint32_t size) {
    static const int eb[] = {0, 5, 8, 11}, fb[] = {0, 10, 23, 52};
    v[0] = v[1] = 0;
    for (uint32_t i = 0; i < 16u >> size; i++)
        v[i * (8u << size) / 64] |= element(eb[size], fb[size]) << (i * (8u << size) % 64);
}

static uint32_t *jit;
static void put_insn(uint32_t w) {
    pthread_jit_write_protect_np(0);
    jit[0] = w;
    jit[1] = 0xd65f03c0; // ret
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(jit, 8);
}

// v[0..1] = V0, v[2..3] = V1, v[4..5] = V2; the instruction writes V0. Returns FPSR.
static uint64_t run_native(uint64_t v[6], uint64_t fpcr) {
    uint64_t sr;
    __asm__ volatile(
        "ldp q0, q1, [%1]\n ldr q2, [%1, #32]\n mrs x10, fpcr\n msr fpcr, %2\n msr fpsr, xzr\n blr %3\n"
        "mrs %0, fpsr\n msr fpcr, x10\n str q0, [%1]"
        : "=&r"(sr)
        : "r"(v), "r"(fpcr), "r"(jit)
        : "x10", "x30", "v0", "v1", "v2", "memory");
    return sr;
}

static sigjmp_buf jump;
static void on_sigill(int sig) {
    siglongjmp(jump, sig);
}
static int undefined(void) {
    uint64_t v[6] = {0};
    if (sigsetjmp(jump, 1)) return 1;
    run_native(v, 0);
    return 0;
}

// The encodings, and the bits in them that select a form
static const struct {
    uint32_t match, select;
    int fhm;
} kinds[] = {
    {0x2e00c400u, 0x40c01800u, 0}, // FCMLA
    {0x2e00e400u, 0x40c01000u, 0}, // FCADD
    {0x2f001000u, 0x40e06800u, 0}, // FCMLA by element
    {0x0e20ec00u, 0x40800000u, 1}, // FMLAL, FMLSL
    {0x2e20cc00u, 0x40800000u, 1}, // FMLAL2, FMLSL2
    {0x0f800000u, 0x40304800u, 1}, // the same by element
    {0x2f808000u, 0x40304800u, 1},
};

int main(int argc, char **argv) {
    const int cases = argc > 1 ? atoi(argv[1]) : 2000;
    static uint64_t ctx[0x350 / 8];
    arm_saved_state64_t *ss = (arm_saved_state64_t *)ctx;
    *(uint32_t *)((uint8_t *)ctx + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
    jit = mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (jit == MAP_FAILED) return perror("mmap"), 2;
    signal(SIGILL, on_sigill);

    long total = 0, bad = 0;
    int forms = 0, reserved = 0;
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        const uint32_t select = kinds[k].select;
        uint32_t bits = 0;
        // Every subset of the selecting bits
        do {
            const uint32_t w = kinds[k].match | bits | 2 << 16 | 1 << 5; // V0, V1, V2
            const uint32_t size = kinds[k].fhm ? 2 : w >> 22 & 3, part = kinds[k].fhm ? 1 : size;
            bits = (bits - select) & select;
            const int handled = fcma_emulate(ss, w) == SHIM_HANDLED;
            put_insn(w);
            if (undefined() == handled)
                bad++, printf("BAD %08x: the shim %s it\n", w, handled ? "runs" : "refuses");
            if (!handled) {
                reserved++;
                continue;
            }
            forms++;
            for (uint32_t mode = 0; mode < 32; mode++) {
                const uint32_t fpcr =
                    (mode & 3) << 22 | (mode >> 2 & 1) << 24 | (mode >> 3 & 1) << 19 | (mode >> 4 & 1) << 25;
                memcpy((uint8_t *)ctx + CTX_FPCR_OFF, &fpcr, 4);
                for (int i = 0; i < cases; i++, total++) {
                    uint64_t v[6], in[6], got[2];
                    fill(v, size), fill(v + 2, part), fill(v + 4, part);
                    memcpy(in, v, sizeof in);
                    for (uint32_t r = 0; r < 3; r++)
                        write_qreg(ss, r, v + 2 * r);
                    *(uint32_t *)((uint8_t *)ctx + CTX_FPSR_OFF) = 0;
                    fcma_emulate(ss, w);
                    read_qreg(ss, 0, got);
                    const uint32_t sr = *(uint32_t *)((uint8_t *)ctx + CTX_FPSR_OFF);
                    const uint64_t want = run_native(v, fpcr);
                    if (memcmp(got, v, 16) || sr != want) {
                        if (bad++ < 10)
                            printf("BAD %08x fpcr %08x d %016llx%016llx n %016llx%016llx m %016llx%016llx: "
                                   "shim %016llx%016llx %x, hardware %016llx%016llx %llx\n",
                                   w, fpcr, in[1], in[0], in[3], in[2], in[5], in[4], got[1], got[0], sr,
                                   v[1], v[0], want);
                    }
                }
            }
        } while (bits);
    }
    printf("%d forms, %d reserved, %ld cases, %ld bad: %s\n", forms, reserved, total, bad,
           bad ? "FAIL" : "PASS");
    return bad != 0;
}
