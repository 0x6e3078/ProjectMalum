/* SPDX-License-Identifier: MIT
 *
 * Driver for the bare-metal flagm_fast.S test (tests/flagm_fast_qemu.S has the vectors and the EL0 entry).
 *
 * Each case runs one instruction at EL0, followed by SVC #0, with random x0..x30, NZCV, q0..q31, FPSR and
 * FPCR (rounding mode, FZ), and checks that the state at the SVC equals the C shim's emulation of the
 * instruction on XNU's saved context (core/kernel/el0_translate.h: fp_fast_emulate, then flagm_emulate;
 * themselves checked against the Arm pseudocode by tests/test_flagm_emulate.c and against an M1 by
 * insncheck/fpcheck.c): every general and FP register, NZCV, FPSR, and the PC past the instruction. It also
 * checks which path took the trap: the fast path when the ABI word, the thread, CPACR_EL1 and the kept table
 * say so, the XNU stand-in (which emulates the same way) otherwise.
 *
 * The markers of a patched Rosetta translator for rcpps and rsqrtps are checked the same way (nep_emulate.h).
 *
 * The fast path calls flagm_fp_regs for the FP instructions; this file provides it from el0_translate.h,
 * as malum_el1_shim.c does, and like the shim it is built with -mgeneral-regs-only and -ffixed-x18.
 *
 * Prints "<n> cases, <m> failures" and PASS on the PL011 UART, then powers off through PSCI. */
#include <stdint.h>

#include "el0_translate.h"

struct hframe {
    uint64_t x[31];
    uint64_t elr, spsr, esr;
    uint64_t fpsr, fpcr;
    uint64_t q[32][2];
};
_Static_assert(sizeof(struct hframe) == 800, "frame layout");

void harness_run(const struct hframe *f);
uint64_t harness_cpacr = 3u << 20;

/* What flagm_fast.S reads and calls in place of XNU's data and the shim. */
struct abi {
    uint64_t magic, record, flags;
    uint64_t *kept;
    uint64_t t1_logs, frint;
};
struct abi flagm_trap_abi;
uint64_t flagm_ptov_table[8 * 3];
uint64_t flagm_real_phys_size, flagm_gphys_base, flagm_gvirt_base;
static uint64_t kept_table[16384];
static uint64_t fake_thread[0x300 / 8];

uint32_t flagm_fp_regs(uint32_t w, uint64_t v[2], uint32_t fpcr);
uint32_t flagm_fp_regs(uint32_t w, uint64_t v[2], uint32_t fpcr) {
    return fp_vector_regs(w, v, fpcr);
}

#define MAGIC 0x32534e4350415254ull
#define FLAG_FAST 2ull
#define FLAG_NOP 4ull
#define CPACR_FP_ON (3ull << 20)
#define CPACR_FP_EL1_ONLY (1ull << 20) /* FPEN 0b01: EL0 FP accesses trap, EL1 ones do not */
#define CPACR_FP_OFF 0ull

static volatile uint32_t user_code[64] __attribute__((aligned(4096)));
static volatile uint32_t *code = user_code; /* where the next cases run */

/* The compiler may call these for struct copies. */
void *memcpy(void *d, const void *s, unsigned long n) {
    unsigned char *dp = d;
    const unsigned char *sp = s;
    while (n--)
        *dp++ = *sp++;
    return d;
}
void *memset(void *d, int c, unsigned long n) {
    unsigned char *dp = d;
    while (n--)
        *dp++ = (unsigned char)c;
    return d;
}

/* ---- UART ---- */
static void putc_(char c) {
    *(volatile uint32_t *)0x09000000ul = (uint32_t)c;
}
static void puts_(const char *s) {
    while (*s)
        putc_(*s++);
}
static void puthex(uint64_t v) {
    puts_("0x");
    for (int i = 60; i >= 0; i -= 4)
        putc_("0123456789abcdef"[(v >> i) & 15]);
}
static void putdec(uint64_t v) {
    char b[24];
    int n = 0;
    do {
        b[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        putc_(b[--n]);
}

void harness_bad(uint64_t esr, uint64_t elr) {
    puts_("FAIL: unexpected exception esr=");
    puthex(esr);
    puts_(" elr=");
    puthex(elr);
    puts_("\n");
    for (;;)
        __asm__ volatile("wfi");
}

/* ---- the C shim's emulation on an XNU-style saved context (arm_context_t) ---- */
static uint64_t ctxbuf[0x350 / 8];

/* Emulate the word at f->elr on f as the C shim would: FP, then FlagM, else skip it. */
static void emulate(struct hframe *f, uint32_t w) {
    arm_saved_state64_t *ss = (arm_saved_state64_t *)ctxbuf;
    uint8_t *b = (uint8_t *)ctxbuf;
    memset(ctxbuf, 0, sizeof ctxbuf);
    ss->flavor = 0x15u;
    for (int i = 0; i < 29; ++i)
        ss->x[i] = f->x[i];
    ss->fp = f->x[29];
    ss->lr = f->x[30];
    ss->pc = f->elr;
    ss->cpsr = (uint32_t)f->spsr;
    *(uint32_t *)(b + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
    memcpy(b + CTX_NEON_Q_OFF, f->q, sizeof f->q);
    *(uint32_t *)(b + CTX_FPSR_OFF) = (uint32_t)f->fpsr;
    *(uint32_t *)(b + CTX_FPCR_OFF) = (uint32_t)f->fpcr;
    const uint32_t cpsr_before = ss->cpsr;
    if (fp_fast_emulate(ss, w) == SHIM_HANDLED ||
        ((fake_thread[0x120 / 8] & 1u) != 0u && nep_emulate(ss, w) == SHIM_HANDLED)) {
    } else if (!flagm_emulate(ss, w)) {
        ss->pc += 4; /* any other undefined instruction: skip it */
    } else if (w == 0xd500405fu && (fake_thread[0x120 / 8] & 1u) != 0u) {
        ss->cpsr |= cpsr_before & 0x10000000u; /* the C shim's AXFLAG keeps V on translated threads */
    }
    for (int i = 0; i < 29; ++i)
        f->x[i] = ss->x[i];
    f->x[29] = ss->fp;
    f->x[30] = ss->lr;
    f->elr = ss->pc;
    f->spsr = (f->spsr & ~0xf0000000ull) | (ss->cpsr & 0xf0000000u);
    memcpy(f->q, b + CTX_NEON_Q_OFF, sizeof f->q);
    f->fpsr = *(uint32_t *)(b + CTX_FPSR_OFF);
}

/* ---- the XNU stand-in ---- */
static uint32_t slow_ec0;    /* EC 0 traps that reached it */
static struct hframe result; /* the state at the SVC */

/* 0: resume EL0 from f; 1: return from harness_run. */
int harness_slow(struct hframe *f) {
    const uint32_t ec = (uint32_t)(f->esr >> 26) & 0x3fu;
    if (ec == 0x15u) {
        result = *f;
        return 1;
    }
    if (ec != 0u) harness_bad(f->esr, f->elr);
    ++slow_ec0;
    emulate(f, *(volatile uint32_t *)f->elr);
    return 0;
}

/* ---- cases ---- */
static uint64_t rng = 0x2545f4914f6cdd1dull;
static uint64_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

/* 32 bits that are often a float near the int32 / int64 limits, integral, a half, zero, subnormal or not
 * finite. */
static uint32_t rnd_f32(void) {
    const uint32_t s = (uint32_t)(rnd() & 1) << 31;
    const uint32_t m = (uint32_t)rnd() & 0x7fffffu;
    switch (rnd() % 6) {
    case 0:
        return (uint32_t)rnd();
    case 1:
        return s | (uint32_t)(120 + rnd() % 72) << 23 | m;
    case 2: /* integral or a half */
        return s | (uint32_t)(126 + rnd() % 66) << 23 | (m & ~0xffffu);
    case 3:
        return s | (rnd() & 1 ? 0u : m);
    case 4:
        return s | 0x7f800000u | (rnd() & 1 ? m : 0u);
    default:
        return s | (uint32_t)(157 + rnd() % 4) << 23 | (m & ~0xffu); /* about 2^30 .. 2^33 */
    }
}

static uint64_t rnd_f64(void) {
    const uint64_t s = (rnd() & 1) << 63;
    const uint64_t m = rnd() & 0xfffffffffffffull;
    switch (rnd() % 7) {
    case 0:
        return rnd();
    case 1:
        return s | (1015 + rnd() % 75) << 52 | m;
    case 2:
        return s | (1022 + rnd() % 70) << 52 | (m & ~0xffffffffull);
    case 3:
        return s | (rnd() & 1 ? 0u : m);
    case 4:
        return s | 0x7ff0000000000000ull | (rnd() & 1 ? m : 0u);
    case 5:
        return s | (1053 + rnd() % 4) << 52 | (m & ~0xfffull); /* about 2^30 .. 2^33 */
    default:
        return (uint64_t)rnd_f32() | (uint64_t)rnd_f32() << 32;
    }
}

static uint32_t cases, failures;

static void fail(const char *what, uint32_t insn, uint64_t got, uint64_t want) {
    if (failures++ < 20) {
        puts_("FAIL ");
        puts_(what);
        puts_(" case=");
        putdec(cases);
        puts_(" insn=");
        puthex(insn);
        puts_(" got=");
        puthex(got);
        puts_(" want=");
        puthex(want);
        puts_("\n");
    }
}

/* Run insn at EL0 once. want_fast: 1 = must not reach the XNU stand-in, 0 = must, -1 = either. */
static void run_case(uint32_t insn, uint64_t spsr_extra, int want_fast) {
    code[0] = insn;
    code[1] = 0xd4000001u; /* svc #0 */
    __asm__ volatile("dsb sy\nic iallu\ndsb sy\nisb" ::: "memory");
    struct hframe in;
    memset(&in, 0, sizeof in);
    for (int i = 0; i < 31; ++i) {
        const uint64_t k = rnd() & 3;
        in.x[i] = k == 0 ? 0 : k == 1 ? (rnd() & 0x1ffff) : rnd();
    }
    for (int i = 0; i < 32; ++i) {
        in.q[i][0] = rnd_f64();
        in.q[i][1] = rnd_f64();
    }
    in.elr = (uint64_t)(uintptr_t)code;
    in.spsr = ((rnd() & 0xf) << 28) | spsr_extra; /* EL0t */
    in.fpsr = rnd() & 0x9fu;
    in.fpcr = (rnd() & 7u) << 22; /* RMode, FZ */

    struct hframe want = in;
    emulate(&want, insn);
    want.elr += 4; /* the SVC */

    slow_ec0 = 0;
    harness_run(&in);
    ++cases;
    for (int i = 0; i < 31; ++i)
        if (result.x[i] != want.x[i])
            fail("register", insn, (uint64_t)i << 56 | (result.x[i] & 0xffffffffffffffull), want.x[i]);
    for (int i = 0; i < 32; ++i)
        for (int h = 0; h < 2; ++h)
            if (result.q[i][h] != want.q[i][h])
                fail(h ? "q (high)" : "q (low)", insn,
                     (uint64_t)i << 56 | (result.q[i][h] & 0xffffffffffffffull), want.q[i][h]);
    if ((result.spsr & 0xf0000000ull) != (want.spsr & 0xf0000000ull))
        fail("nzcv", insn, result.spsr, want.spsr);
    if ((uint32_t)result.fpsr != (uint32_t)want.fpsr) fail("fpsr", insn, result.fpsr, want.fpsr);
    if ((uint32_t)result.fpcr != (uint32_t)in.fpcr) fail("fpcr", insn, result.fpcr, in.fpcr);
    if (result.elr != want.elr) fail("pc", insn, result.elr, want.elr);
    if (want_fast == 1 && slow_ec0 != 0) fail("took the slow path", insn, slow_ec0, 0);
    if (want_fast == 0 && slow_ec0 != 1) fail("took the fast path", insn, slow_ec0, 1);
}

static uint32_t random_flagm(void) {
    const uint32_t rn = (uint32_t)(rnd() & 31);
    switch (rnd() % 6) {
    case 0:
        return 0xd500401fu;
    case 1:
        return 0xd500405fu;
    case 2:
        return 0xd500403fu;
    case 3:
        return 0x3a00080du | (rn << 5);
    case 4:
        return 0x3a00480du | (rn << 5);
    default:
        return 0xba000400u | ((uint32_t)(rnd() & 63) << 15) | (rn << 5) | (uint32_t)(rnd() & 15);
    }
}

/* FJCVTZS Wd, Dn; FRINT<32|64><Z|X> Sd/Dd; FRINT<32|64><Z|X> Vd.<2S|4S|2D> (class 0, 1, 2). The vector
 * form with 64-bit lanes and Q = 0 is reserved; reserved_ok = 0 avoids it. */
static uint32_t fp_word(uint32_t cls, uint32_t n, uint32_t d, int reserved_ok) {
    if (cls == 0) return 0x1e7e0000u | n << 5 | d;
    if (cls == 1) return 0x1e284000u | (uint32_t)(rnd() & 1) << 22 | (uint32_t)(rnd() & 3) << 15 | n << 5 | d;
    uint32_t q = (uint32_t)(rnd() & 1), s = (uint32_t)(rnd() & 1);
    if (!reserved_ok && s && !q) q = 1;
    return 0x0e21e800u | q << 30 | (uint32_t)(rnd() & 1) << 29 | s << 22 | (uint32_t)(rnd() & 1) << 12 |
           n << 5 | d;
}

static uint32_t kept_slot(uint64_t pa) {
    return (uint32_t)((pa >> 2) ^ (pa >> 16)) & 16383u;
}

static void every_flagm(int want_fast) {
    run_case(0xd500401fu, 0, want_fast);
    run_case(0xd500405fu, 0, want_fast);
    run_case(0xd500403fu, 0, want_fast);
    for (uint32_t rn = 0; rn < 32; ++rn)
        for (int k = 0; k < 4; ++k) {
            run_case(0x3a00080du | (rn << 5), 0, want_fast);
            run_case(0x3a00480du | (rn << 5), 0, want_fast);
            run_case(0xba000400u | ((uint32_t)(rnd() & 63) << 15) | (rn << 5) | (uint32_t)(rnd() & 15), 0,
                     want_fast);
        }
    for (int k = 0; k < 400; ++k)
        run_case(random_flagm(), 0, want_fast);
}

/* Every register as Vn/Dn and as Vd/Wd for each class, then random words. */
static void every_fp(int want_fast, int random_cases) {
    for (uint32_t cls = 0; cls < 3; ++cls)
        for (uint32_t r = 0; r < 32; ++r) {
            run_case(fp_word(cls, r, (uint32_t)(rnd() & 31), 0), 0, want_fast);
            run_case(fp_word(cls, (uint32_t)(rnd() & 31), r, 0), 0, want_fast);
        }
    for (int k = 0; k < random_cases; ++k)
        run_case(fp_word((uint32_t)(rnd() % 3), (uint32_t)(rnd() & 31), (uint32_t)(rnd() & 31), 0), 0,
                 want_fast);
}

/* FRECPE and FRSQRTE markers, Vd.4S and Sd, with every register as source and destination. */
static void every_estimate(int want_fast) {
    for (uint32_t r = 0; r < 128; ++r) {
        const uint32_t form = ((r & 32) ? NEP_ESTIMATE_S : NEP_ESTIMATE_4S) | ((r & 64) ? 1u << 29 : 0u);
        run_case(form | (r & 31) << 5 | (uint32_t)(rnd() & 31), 0, want_fast);
        run_case(form | (uint32_t)(rnd() & 31) << 5 | (r & 31), 0, want_fast);
    }
}

/* FRINT32Z Dd, Dn with the kext's function there: each site goes to XNU, the C shim and the kext until it is in the kept table. */
static void frint_sites(void) {
    const uint32_t frint = 0x1e684000u;
    const uint64_t pa = (uint64_t)(uintptr_t)user_code;
    uint64_t *const slot = &kept_table[kept_slot(pa)];
    flagm_trap_abi.kept = kept_table;
    flagm_trap_abi.flags = FLAG_FAST;
    *slot = 0;
    run_case(frint | 1u << 5 | 2u, 0, 1); /* no function: nobody would replace it */
    flagm_trap_abi.frint = 0x1234;
    for (uint32_t r = 0; r < 32; ++r) {
        run_case(frint | r << 5 | (uint32_t)(rnd() & 31), 0, 0);
        run_case(frint | (uint32_t)(rnd() & 31) << 5 | r, 0, 0);
    }
    /* only this instruction */
    static const uint32_t others[] = {0x1e284000u, 0x1e68c000u, 0x1e694000u, 0x1e69c000u,
                                      0x1e7e0000u, 0x0e21e800u, 0x4e61e800u};
    for (uint32_t i = 0; i < sizeof others / sizeof *others; ++i)
        run_case(others[i] | 3u << 5 | 4u, 0, 1);
    /* kept: emulated here, and as right as before */
    *slot = pa; /* without the tag bit: not a hit */
    run_case(frint | 5u << 5 | 6u, 0, 0);
    *slot = pa | 1u;
    for (uint64_t k = 0; k < 300; ++k) {
        run_case(frint | (uint32_t)(rnd() & 1023), 0, 1);
        if (*slot != ((pa | 1u) | (k + 1u) << 48)) fail("count", frint, *slot, k + 1u);
    }
    /* Its 65,536th time it goes to XNU, so that a mark that was left by other code does not stay. */
    code[0] = frint | 5u << 5 | 6u;
    code[1] = 0xf1000400u; /* subs x0, x0, #1 */
    code[2] = 0x54ffffc1u; /* b.ne code[0] */
    code[3] = 0xd4000001u; /* svc #0 */
    __asm__ volatile("dsb sy\nic iallu\ndsb sy\nisb" ::: "memory");
    static struct hframe in;
    in.x[0] = 65535u - 300u;
    in.elr = pa;
    slow_ec0 = 0;
    harness_run(&in);
    if (slow_ec0 != 0u) fail("looked at again too early", frint, slow_ec0, 0);
    in.x[0] = 1u;
    harness_run(&in);
    if (slow_ec0 != 1u) fail("a kept site is not looked at again", frint, slow_ec0, 1);
    if (*slot != ((pa | 1u) | 0xffffull << 48)) fail("only the kext starts the count anew", frint, *slot, 0);
    *slot = pa | 1u; /* as it does */
    run_case(frint | 5u << 5 | 6u, 0, 1);
    *slot = (pa + 4u) | 1u;
    run_case(frint | 5u << 5 | 6u, 0, 0);
    *slot = 0;
    /* no table */
    flagm_trap_abi.kept = 0;
    run_case(frint | 7u << 5 | 8u, 0, 1);
    flagm_trap_abi.kept = kept_table;
    /* x86 programs never get there */
    fake_thread[0x120 / 8] = 1;
    fake_thread[0x270 / 8] = 0xfffffe0012345678ull;
    run_case(frint | 9u << 5 | 10u, 0, 1);
    fake_thread[0x120 / 8] = 0;
    fake_thread[0x270 / 8] = 0;
    /* nor do libraries in the shared cache, 0x180000000 to 0x27fffffff: its borders */
    static const struct {
        uint64_t at;
        int fast;
    } places[] = {{0x17ffff000ull, 0},
                  {0x180000000ull, 1},
                  {0x200000000ull, 1},
                  {0x27ffff000ull, 1},
                  {0x280000000ull, 0}};
    const uint64_t length = flagm_ptov_table[2];
    flagm_ptov_table[2] = 0x280000000ull;
    for (uint32_t i = 0; i < sizeof places / sizeof *places; ++i) {
        code = (volatile uint32_t *)places[i].at;
        run_case(frint | 11u << 5 | 12u, 0, places[i].fast);
    }
    code = user_code;
    flagm_ptov_table[2] = length;
    flagm_trap_abi.frint = 0;
    flagm_trap_abi.kept = 0;
}

void harness_main(void) {
    puts_("flagm_fast: start\n");
    flagm_ptov_table[0] = 0x40000000ull; /* pa */
    flagm_ptov_table[1] = 0x40000000ull; /* va: with the MMU off the direct map is the identity */
    flagm_ptov_table[2] = 0x40000000ull; /* len */
    __asm__ volatile("msr tpidr_el1, %0" ::"r"(fake_thread));

    /* No kext ABI: everything goes to XNU. */
    every_flagm(0);
    every_fp(0, 200);
    /* The ABI, fast path on: everything is handled in the vector. */
    flagm_trap_abi.magic = MAGIC;
    flagm_trap_abi.flags = FLAG_FAST;
    every_flagm(1);
    every_fp(1, 3000);
    /* Not handled here (UDF #0, an SVE word, the reserved FRINT32Z Vd.1D form): to XNU, registers untouched. */
    run_case(0x00000000u, 0, 0);
    run_case(0x04000000u, 0, 0);
    for (uint32_t r = 0; r < 32; r += 5)
        run_case(0x0e61e800u | r << 5 | (31u - r), 0, 0);
    every_estimate(0); /* only translated threads have them */
    /* CPACR_EL1.FPEN 0b00, FP trapped at EL0 and EL1: FP traps go to XNU (a fast path that touched the FP
     * registers would take an EL1 FP trap and stop in harness_bad), FlagM stays fast. 0b01, FP trapped at
     * EL0 only: EL0 has no FP access to emulate, so XNU too. */
    harness_cpacr = CPACR_FP_OFF;
    every_fp(0, 200);
    run_case(0xd500401fu, 0, 1);
    harness_cpacr = CPACR_FP_EL1_ONLY;
    every_fp(0, 20);
    harness_cpacr = CPACR_FP_ON;
    /* Gates. */
    flagm_trap_abi.flags = 0;
    run_case(0xd500401fu, 0, 0);
    run_case(fp_word(0, 1, 2, 0), 0, 0);
    flagm_trap_abi.flags = FLAG_FAST | 1u;
    run_case(0xd500401fu, 0, 1);
    run_case(fp_word(1, 3, 4, 0), 0, 1);
    flagm_trap_abi.record = 0x1234;
    run_case(0xd500401fu, 0, 0); /* census on */
    run_case(fp_word(2, 5, 6, 0), 0, 0);
    flagm_trap_abi.record = 0;
    flagm_trap_abi.magic = MAGIC ^ 1;
    run_case(0xd500401fu, 0, 0);
    run_case(fp_word(0, 7, 8, 0), 0, 0);
    flagm_trap_abi.magic = MAGIC;
    /* SPSR.SS cannot be set here: ERET clears PSTATE.SS unless MDSCR_EL1.SS is on. */
    fake_thread[0x120 / 8] = 1; /* translated, not yet bound */
    run_case(0xd500401fu, 0, 0);
    run_case(fp_word(1, 9, 10, 0), 0, 0);
    every_estimate(0);
    /* AXFLAG through the C shim keeps V (the x86 "unordered" the patched Rosetta reads PF from) */
    for (int k = 0; k < 32; ++k)
        run_case(0xd500405fu, 0, 0);
    fake_thread[0x270 / 8] = 0xfffffe0012345678ull; /* bound */
    run_case(0xd500401fu, 0, 1);
    run_case(fp_word(1, 9, 10, 0), 0, 1);
    every_estimate(1);
    flagm_trap_abi.kept = kept_table; /* site rewriting on: they are not in the kept table */
    flagm_trap_abi.flags = FLAG_FAST | FLAG_NOP;
    every_estimate(1);
    flagm_trap_abi.kept = 0;
    flagm_trap_abi.flags = FLAG_FAST;
    /* and through the fast path */
    for (int k = 0; k < 32; ++k)
        run_case(0xd500405fu, 0, 1);
    fake_thread[0x120 / 8] = 0;
    fake_thread[0x270 / 8] = 0;
    /* Site rewriting on: only FlagM sites in the kept table are emulated here; FP traps are never kept or
     * rewritten and stay fast. */
    flagm_trap_abi.kept = kept_table;
    flagm_trap_abi.flags = FLAG_FAST | FLAG_NOP;
    const uint64_t pa = (uint64_t)(uintptr_t)user_code;
    run_case(0xd500401fu, 0, 0);
    every_fp(1, 300);
    kept_table[kept_slot(pa)] = pa; /* without the tag bit: not a hit */
    run_case(0xd500401fu, 0, 0);
    kept_table[kept_slot(pa)] = pa | 1u;
    every_flagm(1);
    every_fp(1, 300);
    kept_table[kept_slot(pa) ^ 1] = pa | 1u; /* the wrong slot */
    kept_table[kept_slot(pa)] = 0;
    run_case(0xd500401fu, 0, 0);
    flagm_trap_abi.kept = 0; /* NOP flag without a table: the fast path handles everything */
    run_case(0xd500401fu, 0, 1);
    frint_sites();
    flagm_trap_abi.flags = FLAG_FAST | FLAG_NOP;
    /* An address the direct map does not cover: to XNU. */
    flagm_ptov_table[2] = 0x1000;
    run_case(0xd500401fu, 0, 0);
    run_case(fp_word(0, 11, 12, 0), 0, 0);
    flagm_ptov_table[2] = 0;
    flagm_gphys_base = 0x40000000ull;
    flagm_gvirt_base = 0x40000000ull;
    flagm_real_phys_size = 0x40000000ull; /* the gPhysBase/gVirtBase fallback */
    run_case(0xd500401fu, 0, 1);
    run_case(fp_word(0, 11, 12, 0), 0, 1);
    flagm_gvirt_base = 0;
    run_case(0xd500401fu, 0, 0);

    putdec(cases);
    puts_(" cases, ");
    putdec(failures);
    puts_(" failures\n");
    puts_(failures ? "FAIL\n" : "flagm_fast: PASS\n");
}
