// trapbench: wall time per trapped FRINT32Z / FJCVTZS / CFINV on the system under test, to compare shim builds.
//
// Each case calls a stub of 64 copies of one instruction N times, from the binary's own (readable) text page
// and from a MAP_JIT page (JavaScriptCore's JIT code lives in one; on Malum such pages may be execute-only to
// EL0, which the shim handles differently, so both are timed). frintz is the native control: its time is
// the loop overhead. Run it with the trap census off (no malum_trapstat), on an otherwise idle system, and
// compare the "ns/insn" columns between two boots. CFINV takes the EL0-vector fast path with
// malum_flagm_patch=1 (in the text stub, only the last of its 64 can become a NOP with =2: each of the others
// is followed by a CFINV, which reads the carry).
//
// Build (on the Mac): clang -O2 trapbench.c tbrun.s -o trapbench
// Usage: trapbench [N]   (stub calls per case, default 20000: 1.28M instructions)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>

extern const uint32_t tb_text_stubs[], tb_text_end[];
void tb_run(const void *stub, uint64_t n, uint64_t out[2], double in);

enum { STUB_WORDS = 65, NSTUBS = 5 };
static const char *const names[NSTUBS] = {"frint32z d1, d0", "fjcvtzs w1, d0", "frint32z v1.4s, v0.4s",
                                          "cfinv", "frintz d1, d0 (native)"};

static sigjmp_buf probe_jump;
static void on_fault(int sig) {
    siglongjmp(probe_jump, sig);
}

static int sysctl_int(const char *name) {
    int v = -1;
    size_t n = sizeof v;
    return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : -1;
}

static double time_case(const uint32_t *stub, uint64_t n, uint64_t out[2]) {
    tb_run(stub, n / 10 + 1, out, 1234.75); // warm up (and fault the page in)
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    tb_run(stub, n, out, 1234.75);
    const uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    return (double)t / (double)(n * 64u);
}

int main(int argc, char **argv) {
    const uint64_t n = argc > 1 ? strtoull(argv[1], NULL, 0) : 20000u;
    if ((size_t)(tb_text_end - tb_text_stubs) != (size_t)STUB_WORDS * NSTUBS) {
        fprintf(stderr, "stub layout mismatch\n");
        return 2;
    }
    printf("hw.optional.arm.FEAT_FRINTTS=%d FEAT_JSCVT=%d FEAT_FlagM=%d\n",
           sysctl_int("hw.optional.arm.FEAT_FRINTTS"), sysctl_int("hw.optional.arm.FEAT_JSCVT"),
           sysctl_int("hw.optional.arm.FEAT_FlagM"));

    uint32_t *jit =
        mmap(NULL, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (jit == MAP_FAILED) {
        perror("mmap MAP_JIT");
        return 1;
    }
    pthread_jit_write_protect_np(0);
    memcpy(jit, tb_text_stubs, sizeof(uint32_t) * STUB_WORDS * NSTUBS);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(jit, 0x4000);
    // Can this thread read its JIT page while it is executable? (Execute-only pages fault.)
    struct sigaction action = {.sa_handler = on_fault};
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    int readable = 0;
    if (sigsetjmp(probe_jump, 1) == 0) readable = *(volatile uint32_t *)jit == tb_text_stubs[0];
    printf("MAP_JIT page readable while executable: %s\n", readable ? "yes" : "no (execute-only)");

    int bad = 0;
    for (int page = 0; page < 2; ++page) {
        const uint32_t *base = page ? jit : tb_text_stubs;
        for (int s = 0; s < NSTUBS; ++s) {
            uint64_t out[2] = {0, 0};
            const double ns = time_case(base + s * STUB_WORDS, n, out);
            double d1;
            memcpy(&d1, &out[1], 8);
            float lane;
            memcpy(&lane, &out[1], 4);
            // frint32z / frintz of 1234.75 is 1234; fjcvtzs gives 1234 in w1; the 4s form sees the double's
            // two halves as floats: the low half 0x00000000 rounds to 0. cfinv leaves d1 and x1 alone.
            const int ok = s == 1 ? out[0] == 1234u : s == 2 ? lane == 0.0f : s == 3 ? 1 : d1 == 1234.0;
            bad |= !ok;
            printf("%-5s %-24s %8.1f ns/insn%s\n", page ? "jit" : "text", names[s], ns,
                   ok ? "" : "  WRONG RESULT");
        }
    }
    return bad;
}
