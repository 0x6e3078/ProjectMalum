/* SPDX-License-Identifier: MIT
 *
 * x86_64 floating point under Rosetta while a timer signal interrupts it as often as it can. The patched translator
 * replaces one instruction with up to nine (rosetta_hook.c), so a signal often lands in the middle of one: Rosetta
 * must still show the handler a whole x86 state and go on where it was.
 *
 *   clang -arch x86_64 -O2 -o x86signal x86signal.c && ./x86signal [SECONDS]
 *
 * Every round computes the same values, NaN results included, and hashes all 128 bits of each register. The handler
 * uses the same registers itself. Prints the number of rounds, signals and wrong rounds, and exits 1 if any was wrong.
 * The hash is 77916ce61f4fe149 on an M1 and 3890ea4d6e47fd1e on a Pi, where the NaN from the root of a negative number
 * has the other sign.
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

static const uint64_t inputs[16] = {
    0x3ff0000000000000, 0x4008000000000001, 0x7ff0000000000000, 0xfff0000000000000, /* 1, 3, inf, -inf */
    0x7ff8000000000123, 0xfff8000000000456, 0x0000000000000000, 0x8000000000000000, /* NaNs, zeros */
    0xbff8000000000000, 0x41dfffffffc00000, 0xc1e0000000200000, 0x3fb999999999999a,
    0x3f8000007f800000, 0xff800000c0490fdb, 0x7fc0012300000000, 0x4f0000003eaaaaab, /* pairs of floats */
};
static volatile sig_atomic_t signals;
static volatile uint64_t sink;

typedef struct {
    uint64_t v[8][2], flags;
} __attribute__((aligned(16))) result;

/* Every kind of instruction that the hook replaces. */
#define STEPS                                                                                                \
    "addsd %%xmm9, %%xmm0\n mulsd %%xmm8, %%xmm1\n subss %%xmm9, %%xmm2\n divss %%xmm8, %%xmm3\n"            \
    "minsd %%xmm9, %%xmm4\n maxss %%xmm8, %%xmm5\n minps %%xmm9, %%xmm6\n maxpd %%xmm8, %%xmm7\n"            \
    "sqrtsd %%xmm0, %%xmm0\n sqrtss %%xmm1, %%xmm1\n subsd %%xmm2, %%xmm2\n cmpltsd %%xmm9, %%xmm3\n"        \
    "ucomisd %%xmm9, %%xmm0\n setp %%al\n seta %%ah\n movzwl %%ax, %%eax\n leaq (%[f],%[f],2), %[f]\n addq " \
    "%%rax, %[f]\n"                                                                                          \
    "cvttsd2si %%xmm4, %%rax\n addq %%rax, %[f]\n cvttps2dq %%xmm6, %%xmm10\n paddd %%xmm10, %%xmm7\n"       \
    "roundsd $4, %%xmm5, %%xmm5\n cvtsd2ss %%xmm4, %%xmm4\n cvtss2sd %%xmm5, %%xmm5\n"                       \
    "rcpps %%xmm6, %%xmm10\n rsqrtss %%xmm6, %%xmm10\n xorps %%xmm10, %%xmm3\n"

/* One pass over a pair of inputs. */
static __attribute__((noinline)) void compute(const uint64_t a[2], const uint64_t b[2], result *r) {
    uint64_t flags = 0;
    __asm__ volatile(
        "movupd (%[a]), %%xmm8\n movupd (%[b]), %%xmm9\n"
        "movapd %%xmm8, %%xmm0\n movapd %%xmm9, %%xmm1\n movapd %%xmm8, %%xmm2\n movapd %%xmm9, %%xmm3\n"
        "movapd %%xmm8, %%xmm4\n movapd %%xmm9, %%xmm5\n movapd %%xmm8, %%xmm6\n movapd %%xmm9, "
        "%%xmm7\n" STEPS STEPS STEPS STEPS STEPS STEPS STEPS STEPS
        "movapd %%xmm0, (%[r])\n movapd %%xmm1, 16(%[r])\n movapd %%xmm2, 32(%[r])\n movapd %%xmm3, "
        "48(%[r])\n"
        "movapd %%xmm4, 64(%[r])\n movapd %%xmm5, 80(%[r])\n movapd %%xmm6, 96(%[r])\n movapd %%xmm7, "
        "112(%[r])\n"
        : [f] "+r"(flags)
        : [a] "r"(a), [b] "r"(b), [r] "r"(r->v)
        : "rax", "cc", "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
          "xmm9", "xmm10");
    r->flags = flags;
}

static uint64_t once(void) {
    uint64_t h = 0xcbf29ce484222325;
    for (unsigned i = 0; i < 16; i += 2) {
        for (unsigned k = 0; k < 16; k += 2) {
            result r;
            compute(inputs + i, inputs + k, &r);
            const uint64_t *w = &r.v[0][0];
            for (unsigned n = 0; n < 17; ++n) {
                h = (h ^ (n < 16 ? w[n] : r.flags)) * 0x100000001b3;
                h ^= h >> 29;
            }
        }
    }
    return h;
}

static void handler(int number) {
    (void)number;
    result r;
    compute(inputs + 2 * (signals & 7), inputs + 8, &r); /* leaves other values in every register */
    sink = r.flags;
    ++signals;
}

int main(int argc, char **argv) {
    const int seconds = argc > 1 ? atoi(argv[1]) : 10;
    const uint64_t want = once();
    unsigned long rounds = 0, wrong = 0;
    signal(SIGALRM, handler);
    const struct itimerval fast = {{0, 50}, {0, 50}}, off = {{0, 0}, {0, 0}};
    const time_t end = time(NULL) + seconds;
    setitimer(ITIMER_REAL, &fast, NULL);
    do {
        for (int i = 0; i < 100; ++i) {
            const uint64_t got = once();
            ++rounds;
            if (got != want && wrong++ < 5) printf("round %lu: %016llx\n", rounds, (unsigned long long)got);
        }
    } while (time(NULL) < end);
    setitimer(ITIMER_REAL, &off, NULL);
    printf("hash %016llx, %lu rounds, %d signals, %lu wrong\n", (unsigned long long)want, rounds,
           (int)signals, wrong);
    return wrong != 0 || signals < 100;
}
