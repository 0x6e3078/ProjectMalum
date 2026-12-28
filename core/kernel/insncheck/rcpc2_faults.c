/* SPDX-License-Identifier: MIT */
/* What LDAPUR and STLUR do where the memory is not simply there, and how long they, EOR3 and BCAX take. The A76 has none of them;
 * core/kernel/flagm_fast.S emulates them in the exception vector and leaves everything special to the EL1 shim and XNU.
 * Exits 0 if all is as on a Mac.
 *
 *   clang -O2 -o rcpc2_faults core/kernel/insncheck/rcpc2_faults.c && ./rcpc2_faults */
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static sigjmp_buf back;
static volatile sig_atomic_t caught;
static void *volatile caught_at;
static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)context;
    caught = sig;
    caught_at = info->si_addr;
    siglongjmp(back, 1);
}
/* 32 bits from p + 8, and to it */
static uint32_t load(const void *p) {
    uint32_t v;
    __asm__ volatile("mov x1, %1\n.inst 0x99400000 | 8 << 12 | 1 << 5 | 0\nmov %w0, w0"
                     : "=r"(v)
                     : "r"(p)
                     : "x0", "x1", "memory");
    return v;
}
static void store(void *p, uint32_t v) {
    __asm__ volatile("mov x1, %0\nmov w0, %w1\n.inst 0x99000000 | 8 << 12 | 1 << 5 | 0" ::"r"(p), "r"(v)
                     : "x0", "x1", "memory");
}
static int bad;
static void say(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    bad += !ok;
}
/* the signal that a load from p + 8, or a store to it, ends in; 0 for none */
static int fault(char *p, int write) {
    caught = 0;
    caught_at = 0;
    if (!sigsetjmp(back, 1)) {
        if (write)
            store(p, 1);
        else
            (void)load(p);
    }
    return caught;
}
static double ns(void) {
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

int main(void) {
    struct sigaction a = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &a, 0);
    sigaction(SIGBUS, &a, 0);
    sigaction(SIGILL, &a, 0);
    const size_t page = (size_t)getpagesize();
    char *p = mmap(0, 4 * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);

    say(load(p) == 0, "a page that nobody has touched reads as zero");
    store(p + page, 77);
    say(load(p + page) == 77, "and takes a store");
    say(fault((char *)8, 0) == SIGSEGV && caught_at == (void *)16, "a load from an address without memory");
    say(fault((char *)8, 1) == SIGSEGV && caught_at == (void *)16, "a store there");
    mprotect(p + page, page, PROT_READ);
    say(fault(p + page, 1) == SIGBUS && caught_at == p + page + 8 && load(p + page) == 77,
        "a store into a page that may be read only");
    mprotect(p + 2 * page, page, PROT_NONE);
    say(fault(p + 2 * page, 0) == SIGBUS, "a load from a page that may not be read");

    /* a page shared after fork(): the child's store makes a copy */
    store(p, 5);
    const pid_t child = fork();
    if (child == 0) {
        store(p, 6);
        _exit(load(p) == 6 ? 0 : 1);
    }
    int status = 1;
    waitpid(child, &status, 0);
    say(status == 0 && load(p) == 5, "a store after fork() stays in its process");

    uint32_t n = 200000;
    double t = ns();
    for (uint32_t i = 0; i < n; i++)
        (void)load(p);
    const double loads = (ns() - t) / n;
    t = ns();
    for (uint32_t i = 0; i < n; i++)
        store(p, i);
    const double stores = (ns() - t) / n;
    t = ns();
    for (uint32_t i = 0; i < n; i++)
        __asm__ volatile(".inst 0xce020c20" ::: "v0"); /* eor3 v0, v1, v2, v3 */
    printf("ns each: LDAPUR %.0f, STLUR %.0f, EOR3 %.0f\n", loads, stores, (ns() - t) / n);
    puts(bad ? "FAILED" : "all good");
    return bad != 0;
}
