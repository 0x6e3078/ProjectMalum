/* SPDX-License-Identifier: MIT
 *
 * Differential test for core/kernel/flagm_sites.h, run on an AArch64 CPU that has FEAT_FlagM2
 * (qemu-aarch64 -cpu max, or an Apple M1 or later).
 *
 * Generates random code of the kind the analysis sees in Rosetta 2 output: flag-setting arithmetic, the six
 * FlagM instructions, flag readers (B.cond, CSEL, ADC, CCMP, MRS NZCV), forward branches, bounded loops and
 * Rosetta-shaped x86 CALLs (STR X24, [X4, #-8]! ; BL) to a function that overwrites NZCV, and plain BLs to
 * a runtime helper that reads the carry (as a Rosetta helper may). Each program ends with MRS X17, NZCV, so
 * the final flags are an output. Every FlagM site that flagm_site_nop() accepts is replaced by a NOP, one at
 * a time and re-analysing the patched code, as the shim does; the original and the patched program then run
 * on the same random inputs and must leave X0..X17 and memory identical. With FS_OPT_CALLS the x86 callee
 * overwriting NZCV is exactly the assumption the option makes; the helper checks that plain BLs still stop it.
 *
 * A mutant run that NOPs every FlagM site checks that the comparison notices when it should.
 *
 * Usage: flagm_sites_diff [programs] [seed]. Prints one summary line and PASS, or the first mismatch. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

#include "flagm_sites.h"

#if !defined(__aarch64__)
#error "flagm_sites_diff runs generated AArch64 code"
#endif

#define MAXW 1024u
#define STACK_BYTES 8192u

/* in/out layout: x0..x17 at [0..17], nzcv at [18] (in only). */
struct regs {
    uint64_t x[19];
};

/* run(in, out, code): load x0..x15, x24 = in->x[16] and NZCV, call code, store x0..x15, x24 -> out->x[16],
 * x17 -> out->x[17]. x4 is the fake x86 stack pointer, x14 holds the return address, x16 the code address. */
void flagm_diff_run(const struct regs *in, struct regs *out, const uint32_t *code);
__asm__(".text\n"
        ".balign 4\n"
        ".global flagm_diff_run\n"
#if defined(__APPLE__)
        ".global _flagm_diff_run\n"
        "_flagm_diff_run:\n"
#endif
        "flagm_diff_run:\n"
        "    stp x29, x30, [sp, #-112]!\n"
        "    stp x19, x20, [sp, #16]\n"
        "    stp x21, x22, [sp, #32]\n"
        "    stp x23, x24, [sp, #48]\n"
        "    stp x25, x26, [sp, #64]\n"
        "    stp x27, x28, [sp, #80]\n"
        "    str x1, [sp, #96]\n"
        "    mov x16, x2\n"
        "    ldr x17, [x0, #144]\n"
        "    msr nzcv, x17\n"
        "    ldr x24, [x0, #128]\n"
        "    ldp x2, x3, [x0, #16]\n"
        "    ldp x4, x5, [x0, #32]\n"
        "    ldp x6, x7, [x0, #48]\n"
        "    ldp x8, x9, [x0, #64]\n"
        "    ldp x10, x11, [x0, #80]\n"
        "    ldp x12, x13, [x0, #96]\n"
        "    ldp x14, x15, [x0, #112]\n"
        "    ldp x0, x1, [x0, #0]\n"
        "    blr x16\n"
        "    ldr x16, [sp, #96]\n"
        "    stp x0, x1, [x16, #0]\n"
        "    stp x2, x3, [x16, #16]\n"
        "    stp x4, x5, [x16, #32]\n"
        "    stp x6, x7, [x16, #48]\n"
        "    stp x8, x9, [x16, #64]\n"
        "    stp x10, x11, [x16, #80]\n"
        "    stp x12, x13, [x16, #96]\n"
        "    stp x14, x15, [x16, #112]\n"
        "    stp x24, x17, [x16, #128]\n"
        "    ldp x19, x20, [sp, #16]\n"
        "    ldp x21, x22, [sp, #32]\n"
        "    ldp x23, x24, [sp, #48]\n"
        "    ldp x25, x26, [sp, #64]\n"
        "    ldp x27, x28, [sp, #80]\n"
        "    ldp x29, x30, [sp], #112\n"
        "    ret\n");

static uint64_t rng_state;
static uint64_t rnd(void) {
    uint64_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rng_state = x;
    return x;
}
static uint32_t rn(uint32_t n) {
    return (uint32_t)(rnd() % n);
}

/* Registers the random instructions may use: not x4 (stack), x14 (return), x15 (loop), x16-x18, x24. */
static const uint32_t pool[] = {0, 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13};
static uint32_t R(void) {
    return pool[rn(sizeof(pool) / sizeof(pool[0]))];
}

struct prog {
    uint32_t w[MAXW];
    uint32_t n;
    /* forward-branch fixups: instruction index, kind (0 = imm19 at bit 5, 1 = imm14 at bit 5, 2 = imm26),
     * target as a segment number (straight code) or a word index (loop bodies, already resolved) */
    uint32_t fix_at[MAXW], fix_kind[MAXW], fix_seg[MAXW];
    uint32_t nfix;
    uint32_t seg_start[64];
    uint32_t helper_fix[MAXW];
    uint32_t nhelper;
    uint32_t reader_fix[MAXW];
    uint32_t nreader;
};

static void emit(struct prog *p, uint32_t w) {
    if (p->n < MAXW) p->w[p->n++] = w;
}

static uint32_t flagm_insn(void) {
    switch (rn(6)) {
    case 0:
        return 0xd500401fu; /* CFINV */
    case 1:
        return 0xd500405fu; /* AXFLAG */
    case 2:
        return 0xd500403fu; /* XAFLAG */
    case 3:
        return 0x3a00080du | (R() << 5); /* SETF8 */
    case 4:
        return 0x3a00480du | (R() << 5); /* SETF16 */
    default:
        return 0xba000400u | (rn(64) << 15) | (R() << 5) | rn(16); /* RMIF */
    }
}

/* One non-branch instruction. */
static uint32_t body_insn(void) {
    const uint32_t d = R(), a = R(), b = R(), cond = rn(14);
    switch (rn(22)) {
    case 0:
    case 1:
    case 2:
    case 3:
    case 4:
    case 5:
        return flagm_insn();
    case 6:
        return 0xb1000000u | (rn(8) << 10) | (a << 5) | d; /* ADDS imm */
    case 7:
        return 0xf1000000u | (rn(8) << 10) | (a << 5) | d; /* SUBS imm */
    case 8:
        return (rn(2) ? 0xab000000u : 0x2b000000u) | (b << 16) | (a << 5) | d; /* ADDS reg, x or w */
    case 9:
        return (rn(2) ? 0xeb000000u : 0x6b000000u) | (b << 16) | (a << 5) | d; /* SUBS reg */
    case 10:
        return 0xea000000u | (b << 16) | (a << 5) | d; /* ANDS */
    case 11:
        return (rn(2) ? 0xba000000u : 0xfa000000u) | (b << 16) | (a << 5) | d; /* ADCS / SBCS */
    case 12:
        return (rn(2) ? 0xfa400000u : 0xba400000u) | (b << 16) | (cond << 12) | (a << 5) |
               rn(16); /* CCMP/N */
    case 13:
        return (rn(2) ? 0x9a800000u : 0xda800000u) | (b << 16) | (cond << 12) | (rn(2) << 10) | (a << 5) | d;
    case 14:
        return (rn(2) ? 0x9a000000u : 0xda000000u) | (b << 16) | (a << 5) | d; /* ADC / SBC */
    case 15:
        return 0xd53b4200u | d; /* MRS NZCV */
    case 16:
        return rn(4) ? 0xd503201fu : (0xd51b4200u | a); /* NOP, MSR NZCV */
    case 17:
        return 0x8b000000u | (b << 16) | (a << 5) | d; /* ADD */
    case 18:
        return 0xca000000u | (b << 16) | (a << 5) | d; /* EOR */
    case 19:
        return 0x9b000000u | (b << 16) | (R() << 10) | (a << 5) | d; /* MADD */
    case 20:
        return 0xd2800000u | (rn(4) << 5) | d; /* MOVZ #0..3 */
    default:
        return 0xcb000000u | (b << 16) | (a << 5) | d; /* SUB */
    }
}

/* A forward branch from the current position, to segment seg or (seg == ~0) a resolved word. */
static void branch(struct prog *p, uint32_t seg, uint32_t word) {
    const uint32_t k = rn(5);
    uint32_t w, kind;
    if (k == 0) {
        w = 0x14000000u; /* B */
        kind = 2;
    } else if (k == 1) {
        w = (rn(2) ? 0xb4000000u : 0xb5000000u) | R(); /* CBZ / CBNZ */
        kind = 0;
    } else if (k == 2) {
        w = (rn(2) ? 0x36000000u : 0x37000000u) | (rn(32) << 19) | R(); /* TBZ / TBNZ */
        kind = 1;
    } else {
        w = 0x54000000u | rn(16); /* B.cond, AL and NV included */
        kind = 0;
    }
    p->fix_at[p->nfix] = p->n;
    p->fix_kind[p->nfix] = kind;
    p->fix_seg[p->nfix] = seg == ~0u ? (0x80000000u | word) : seg;
    p->nfix++;
    emit(p, w);
}

static void x86_call(struct prog *p) {
    emit(p, 0xf81f8c98u); /* STR X24, [X4, #-8]! */
    p->helper_fix[p->nhelper++] = p->n;
    emit(p, 0x94000000u); /* BL helper */
}

static void helper_call(struct prog *p) {
    p->reader_fix[p->nreader++] = p->n;
    emit(p, 0x94000000u); /* BL reader */
}

static void gen(struct prog *p) {
    memset(p, 0, sizeof(*p));
    emit(p, 0xaa1e03eeu); /* MOV X14, X30 */
    const uint32_t nseg = 2u + rn(10);
    for (uint32_t s = 0; s < nseg; ++s) {
        p->seg_start[s] = p->n;
        if (rn(4) == 0) {
            /* loop: MOVZ X15, #k; body; SUB X15, X15, #1; CBNZ X15, body */
            emit(p, 0xd2800000u | ((1u + rn(4)) << 5) | 15u);
            const uint32_t body = p->n, len = 2u + rn(12);
            /* body word slots, with forward branches inside the body only (resolved below) */
            uint32_t pending[16], np = 0;
            for (uint32_t i = 0; i < len; ++i) {
                if (rn(6) == 0 && np < 16) {
                    pending[np++] = p->nfix;
                    branch(p, ~0u, 0);
                } else if (rn(16) == 0) {
                    x86_call(p);
                } else {
                    emit(p, body_insn());
                }
            }
            const uint32_t sub = p->n;
            for (uint32_t i = 0; i < np; ++i) {
                const uint32_t at = p->fix_at[pending[i]];
                p->fix_seg[pending[i]] = 0x80000000u | (at + 1u + rn(sub - at));
            }
            emit(p, 0xd10005efu);                                               /* SUB X15, X15, #1 */
            emit(p, 0xb500000fu | ((uint32_t)((body - p->n) & 0x7ffffu) << 5)); /* CBNZ X15, body */
        } else {
            const uint32_t len = 1u + rn(20);
            for (uint32_t i = 0; i < len; ++i) {
                const uint32_t k = rn(10);
                if (k == 0)
                    branch(p, s + 1u + rn(nseg - s), 0); /* a later segment, or nseg = the end */
                else if (k == 1)
                    x86_call(p);
                else if (k == 2 && rn(2))
                    helper_call(p);
                else
                    emit(p, body_insn());
            }
        }
    }
    const uint32_t end = p->n;
    p->seg_start[nseg] = end;
    emit(p, 0xd53b4211u); /* MRS X17, NZCV */
    emit(p, 0xd65f01c0u); /* RET X14 */
    const uint32_t helper = p->n;
    emit(p, 0xeb0a013fu); /* CMP X9, X10: the callee overwrites NZCV */
    emit(p, 0xd65f03c0u); /* RET */
    const uint32_t reader = p->n;
    emit(p, 0x9a1f01adu); /* ADC X13, X13, XZR: a runtime helper that uses the carry */
    emit(p, 0xd65f03c0u); /* RET */
    for (uint32_t i = 0; i < p->nfix; ++i) {
        const uint32_t at = p->fix_at[i];
        const uint32_t tgt =
            (p->fix_seg[i] & 0x80000000u) ? (p->fix_seg[i] & 0x7fffffffu) : p->seg_start[p->fix_seg[i]];
        const uint32_t off = tgt - at;
        if (p->fix_kind[i] == 2)
            p->w[at] |= off & 0x3ffffffu;
        else if (p->fix_kind[i] == 1)
            p->w[at] |= (off & 0x3fffu) << 5;
        else
            p->w[at] |= (off & 0x7ffffu) << 5;
    }
    for (uint32_t i = 0; i < p->nhelper; ++i)
        p->w[p->helper_fix[i]] |= (helper - p->helper_fix[i]) & 0x3ffffffu;
    for (uint32_t i = 0; i < p->nreader; ++i)
        p->w[p->reader_fix[i]] |= (reader - p->reader_fix[i]) & 0x3ffffffu;
}

static uint32_t *code_mem;
static uint8_t *stack_mem;

static void load_code(const uint32_t *w, uint32_t n) {
#if defined(__APPLE__)
    pthread_jit_write_protect_np(0);
#endif
    memcpy(code_mem, w, n * 4u);
#if defined(__APPLE__)
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code_mem, n * 4u);
#else
    __builtin___clear_cache((char *)code_mem, (char *)(code_mem + n));
#endif
}

static void run_prog(const uint32_t *w, uint32_t n, const struct regs *in, struct regs *out,
                     uint8_t *stack_out) {
    struct regs r = *in;
    memset(stack_mem, 0, STACK_BYTES);
    r.x[4] = (uint64_t)(uintptr_t)(stack_mem + STACK_BYTES);
    load_code(w, n);
    flagm_diff_run(&r, out, code_mem);
    out->x[4] -= (uint64_t)(uintptr_t)stack_mem; /* compare the stack pointer as an offset */
    memcpy(stack_out, stack_mem, STACK_BYTES);
}

static void random_regs(struct regs *r) {
    for (uint32_t i = 0; i < 19; ++i) {
        const uint32_t k = rn(4);
        r->x[i] = k == 0   ? 0u
                  : k == 1 ? (rnd() & 0x1ff)
                  : k == 2 ? (uint64_t) - (int64_t)(rnd() & 0xff)
                           : rnd();
    }
    r->x[15] = 0;
    r->x[18] = (uint64_t)rn(16) << 28;
}

static void dump(const struct prog *p, const uint32_t *patched) {
    for (uint32_t i = 0; i < p->n; ++i)
        printf("  %4u: %08x%s\n", i, p->w[i], patched && patched[i] != p->w[i] ? "  -> nop" : "");
}

int main(int argc, char **argv) {
    const uint32_t programs = argc > 1 ? (uint32_t)strtoul(argv[1], 0, 0) : 3000u;
    rng_state = argc > 2 ? strtoull(argv[2], 0, 0) : 0x9e3779b97f4a7c15ull;
    if (rng_state == 0) rng_state = 1;
#if defined(__APPLE__)
    code_mem =
        mmap(0, MAXW * 4u, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
#else
    code_mem = mmap(0, MAXW * 4u, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    stack_mem = malloc(STACK_BYTES);
    uint8_t *st_a = malloc(STACK_BYTES), *st_b = malloc(STACK_BYTES);
    if (code_mem == MAP_FAILED || !stack_mem || !st_a || !st_b) {
        printf("FAIL: no memory\n");
        return 2;
    }
    static struct prog p;
    static uint32_t cur[MAXW];
    uint64_t sites = 0, nops[2] = {0, 0}, runs = 0, mutant_runs = 0, mutant_caught = 0;
    for (uint32_t t = 0; t < programs; ++t) {
        gen(&p);
        struct regs in[4], ref[4];
        static uint8_t ref_stack[4][STACK_BYTES];
        for (uint32_t k = 0; k < 4; ++k) {
            random_regs(&in[k]);
            run_prog(p.w, p.n, &in[k], &ref[k], ref_stack[k]);
        }
        for (uint32_t i = 0; i < p.n; ++i)
            sites += fs_flagm_writes(p.w[i]) != 0u;
        for (uint32_t mode = 0; mode < 3; ++mode) {
            memcpy(cur, p.w, p.n * 4u);
            uint32_t changed = 0;
            /* sites in random order, each decided on the code as patched so far */
            const uint32_t start = rn(p.n);
            for (uint32_t j = 0; j < p.n; ++j) {
                const uint32_t i = (start + j) % p.n;
                if (fs_flagm_writes(cur[i]) == 0u) continue;
                const int nop = mode == 2 ? 1 : flagm_site_nop(cur, p.n, i, mode == 1 ? FS_OPT_CALLS : 0u, 0);
                if (nop) {
                    cur[i] = FS_INSN_NOP;
                    ++changed;
                }
            }
            if (mode < 2) nops[mode] += changed;
            if (changed == 0) continue;
            int differs = 0;
            for (uint32_t k = 0; k < 4 && !differs; ++k) {
                struct regs out;
                run_prog(cur, p.n, &in[k], &out, st_b);
                differs = memcmp(out.x, ref[k].x, 18 * sizeof(uint64_t)) != 0 ||
                          memcmp(st_b, ref_stack[k], STACK_BYTES) != 0;
                if (differs && mode < 2) {
                    printf("FAIL: program %u mode %s input %u differs\n", t, mode ? "calls" : "strict", k);
                    for (uint32_t r = 0; r < 18; ++r)
                        if (out.x[r] != ref[k].x[r])
                            printf("  x%u: %016llx != %016llx\n", r, (unsigned long long)out.x[r],
                                   (unsigned long long)ref[k].x[r]);
                    dump(&p, cur);
                    return 1;
                }
            }
            if (mode < 2)
                ++runs;
            else {
                ++mutant_runs;
                mutant_caught += differs;
            }
        }
    }
    printf(
        "programs=%u sites=%llu nop_strict=%llu nop_calls=%llu patched_runs=%llu mutant_caught=%llu/%llu\n",
        programs, (unsigned long long)sites, (unsigned long long)nops[0], (unsigned long long)nops[1],
        (unsigned long long)runs, (unsigned long long)mutant_caught, (unsigned long long)mutant_runs);
    if (nops[0] == 0 || nops[1] <= nops[0] || mutant_caught * 4 < mutant_runs) {
        printf("FAIL: the test is not exercising the analysis\n");
        return 1;
    }
    printf("PASS\n");
    return 0;
}
