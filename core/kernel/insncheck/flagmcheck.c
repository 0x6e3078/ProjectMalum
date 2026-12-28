// SPDX-License-Identifier: MIT
//
// flagmcheck: M1 hardware referee for FEAT_FlagM / FEAT_FlagM2 emulation (flagm_emulate.h),
// modeled on shim_ref/insncheck/fpcheck.c.
//
// Runs on Apple Silicon (e.g. M1 `ssh air`), which implements FEAT_FlagM and FEAT_FlagM2 in hardware.
// Every valid encoding across all six instructions (CFINV, AXFLAG, XAFLAG, SETF8 Wn, SETF16 Wn,
// RMIF Xn,#imm6,#mask — all 32,835 valid 32-bit A64 words, including X0..X28, X29/FP, X30/LR, and
// register 31 XZR/WZR vs non-zero SP/WSP) is executed natively in a MAP_JIT page and compared against
// flagm_emulate() over all 16 NZCV inputs and dense/edge register values:
//   - CFINV, AXFLAG, XAFLAG: all 16 NZCV inputs x multiple CPSR[27:0] patterns
//   - SETF8 Wn:  every 9-bit value (0..511) x all 16 NZCV inputs x upper-bit patterns + all Rn 0..31
//   - SETF16 Wn: every 17-bit value (0..131071) x all 16 NZCV inputs x upper-bit patterns + all Rn 0..31
//   - RMIF Xn:   every imm6 (0..63) x every mask (0..15) x all 16 NZCV inputs x sampled/edge Xn,
//                plus exhaustive Rn=31 (XZR vs SP) over all 64x16x16 combinations and all Rn 0..31
// Also verifies that reserved FlagM/FlagM2 neighbours raise SIGILL on M1 hardware and return 0 from
// flagm_emulate() with saved state untouched, and that valid nearby/random non-FlagM ARM64 encodings
// return 0 without modifying saved state.
//
// Build (on the Mac): xcrun clang -std=c11 -Wall -Wextra -Werror -O2 -I.. flagmcheck.c flagmrun.s -o flagmcheck
// Usage: flagmcheck [RMIF_SAMPLES]   (Xn samples per (imm6, mask, nzcv), default 32)

#define _DARWIN_C_SOURCE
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

#include "el0_translate.h" /* defines arm_saved_state64_t and includes flagm_emulate.h */

struct flagm_io {
    uint64_t x[31];     // 0..240: X0..X30 in/out (X18 is captured live, never written)
    uint64_t sp_actual; // 248: live SP during stub execution ((sp_actual & 0x1ffff) == 0x084f0)
    uint64_t nzcv;      // 256: PSTATE.NZCV (bits 31:28) in/out
    uint64_t scratch;   // 264: jump-scratch register used by stub exit (16 or 17)
};
_Static_assert(sizeof(struct flagm_io) == 34 * 8, "flagm_io layout is shared with flagmrun.s");

void flagm_run(struct flagm_io *io, const void *stub);

static uint64_t rng_state = 0x2545f4914f6cdd1dULL;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state * 2685821657736338717ULL;
}

static uint64_t rotl64(uint64_t v, uint32_t s) {
    s &= 63u;
    return s ? ((v << s) | (v >> (64u - s))) : v;
}

// Reserved / unallocated neighbours of CFINV, XAFLAG, AXFLAG, RMIF, SETF8, SETF16.
// Every entry must raise SIGILL on Apple Silicon hardware AND return 0 from flagm_emulate.
static const uint32_t reserved[] = {
    // CFINV / XAFLAG / AXFLAG with Rt != 31
    0xd5004000u,
    0xd500401eu,
    0xd500403eu,
    0xd500405eu,
    // op1=000, CRn=0100, CRm=0000 with unallocated op2 (011..111)
    0xd500407fu,
    0xd500409fu,
    0xd50040bfu,
    0xd50040dfu,
    0xd50040ffu,
    // op1=000, Rt=31 with unallocated CRn != 0100 (0000, 0001, 0101)
    0xd500001fu,
    0xd500101fu,
    0xd500501fu,
    // RMIF reserved neighbours: sf=0, bit4(o3)=1, bit14(o2)=1, bits13:11!=000, op=1
    0x3a000400u,
    0xba000410u,
    0xba004400u,
    0xba000800u,
    0xba000c00u,
    0xfa000400u,
    // SETF8 / SETF16 reserved neighbours: sf=1, bit15=1, opcode2!=0, bits4:0!=01101
    0xba00080du,
    0xba00480du,
    0x3a00880du,
    0x3a00c80du,
    0x3a01080du,
    0x3a01480du,
    0x3a00080cu,
    0x3a00481fu,
};
enum { NRESERVED = sizeof reserved / sizeof reserved[0] };

// Valid non-FlagM ARM64 instructions (including adjacent opcodes that differ by 1 bit from FlagM/FlagM2).
static const uint32_t unrelated_valid[] = {
    0xba000000u, // ADCS X0, X0, X0        (differs from RMIF 0xba000400 only in bit 10)
    0xba020020u, // ADCS X0, X1, X2
    0x3a00000du, // ADCS W13, W0, W0       (differs from SETF8 0x3a00080d only in bit 11)
    0x3a00400du, // ADCS W13, W0, W0? / nearby bit 14 set without bit 11
    0x9a020020u, // ADC  X0, X1, X2
    0xda020020u, // SBC  X0, X1, X2
    0xfa020020u, // SBCS X0, X1, X2
    0x3a410000u, // CCMN W0, W1, #0, EQ
    0x7a410000u, // CCMP W0, W1, #0, EQ
    0xfa410800u, // CCMP X0, #1, #0, EQ
    0x1a820020u, // CSEL W0, W1, W2, EQ
    0xd503403fu, // MSR SSBS, #0           (differs from XAFLAG 0xd500403f only in op1)
    0xd503413fu, // MSR SSBS, #1
    0xd503405fu, // MSR DIT, #0            (differs from AXFLAG 0xd500405f only in op1)
    0xd503415fu, // MSR DIT, #1
    0xd500411fu, // CFINV with non-zero CRm (#imm4=1: constrained unpredictable, non-canonical)
    0xd500413fu, // XAFLAG with non-zero CRm (#imm4=1: constrained unpredictable, non-canonical)
    0xd500415fu, // AXFLAG with non-zero CRm (#imm4=1: constrained unpredictable, non-canonical)
    0xd503409fu, // MSR TCO, #0
    0xd50342dfu, // MSR DAIFSet, #2
    0xd50342ffu, // MSR DAIFClr, #2
    0xd51b4200u, // MSR NZCV, X0
    0xd53b4200u, // MRS X0, NZCV
    0xd503201fu, // NOP
    0xd50330ffu, // SB
    0xd503245fu, // BTI c
    0xd65f03c0u, // RET
    0xd65f0bffu, // RETAA
    0x1e684001u, // FRINT32Z D1, D0
    0x1e7e0001u, // FJCVTZS W1, D0
    0xce000000u, // EOR3 V0.16B, V0.16B, V0.16B, V0.16B
    0xf8200400u, // LDRAA X0, [X0]
    0xd9400000u, // LDAPUR X0, [X0]
};
enum { NUNRELATED_FIXED = sizeof unrelated_valid / sizeof unrelated_valid[0] };

// Stub table layout inside MAP_JIT (3 words = 12 bytes per stub):
//   [0]              CFINV
//   [1]              AXFLAG
//   [2]              XAFLAG
//   [3 .. 34]        SETF8  W0..W31 (32)
//   [35 .. 66]       SETF16 W0..W31 (32)
//   [67 .. 32834]    RMIF   X0..X31 x imm6 0..63 x mask 0..15 (32,768)
//   [32835 .. 32860] Reserved encodings (NRESERVED = 26)
enum {
    STUB_WORDS = 3,
    IDX_CFINV = 0,
    IDX_AXFLAG = 1,
    IDX_XAFLAG = 2,
    IDX_SETF8 = 3,
    IDX_SETF16 = IDX_SETF8 + 32,
    IDX_RMIF = IDX_SETF16 + 32,
    IDX_RESERVED = IDX_RMIF + 32 * 64 * 16,
    TOTAL_STUBS = IDX_RESERVED + NRESERVED,
    JIT_BYTES = 0x80000 // 512 KiB (>= TOTAL_STUBS * 12 = 394,332 bytes)
};

static inline size_t rmif_stub_idx(uint32_t rn, uint32_t imm6, uint32_t mask) {
    return (size_t)IDX_RMIF + (((size_t)rn * 64u + (size_t)imm6) * 16u + (size_t)mask);
}

static void emit_stub(uint32_t *code, size_t idx, uint32_t insn, int use_x16_scratch) {
    uint32_t *p = code + idx * STUB_WORDS;
    p[0] = insn;
    if (use_x16_scratch) {
        p[1] = 0xf9400bf0u; // ldr x16, [sp, #16]
        p[2] = 0xd61f0200u; // br  x16
    } else {
        p[1] = 0xf9400bf1u; // ldr x17, [sp, #16]
        p[2] = 0xd61f0220u; // br  x17
    }
}

static int is_valid_flagm(uint32_t w) {
    return w == 0xd500401fu || w == 0xd500403fu || w == 0xd500405fu || (w & 0xffe07c10u) == 0xba000400u ||
           (w & 0xfffffc1fu) == 0x3a00080du || (w & 0xfffffc1fu) == 0x3a00480du;
}

static int sysctl_int(const char *name) {
    int v = 0;
    size_t n = sizeof v;
    return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : -1;
}

static sigjmp_buf ill_jump;
static void on_ill(int sig) {
    siglongjmp(ill_jump, sig);
}

static void put_ss_reg(arm_saved_state64_t *ss, uint32_t r, uint64_t v) {
    if (r < 29u)
        ss->x[r] = v;
    else if (r == 29u)
        ss->fp = v;
    else if (r == 30u)
        ss->lr = v;
}

struct run_stats {
    unsigned long checked;
    unsigned long mismatches;
    unsigned long r31_checked;
    unsigned long r31_mismatches;
};

static void compare_one(const char *tag, uint32_t w, uint32_t rn_used, uint32_t nzcv_in, uint32_t cpsr_low,
                        uint64_t rn_val, const uint32_t *stub, const uint64_t base_regs[31],
                        struct run_stats *st, unsigned long *sec_bad) {
    struct flagm_io io;
    uint64_t x_before[31];
    for (int i = 0; i < 31; ++i) {
        x_before[i] = base_regs[i];
        io.x[i] = base_regs[i];
    }
    if (rn_used < 31u) {
        x_before[rn_used] = rn_val;
        io.x[rn_used] = rn_val;
    }
    io.sp_actual = 0;
    io.nzcv = (uint64_t)(nzcv_in & 15u) << 28;
    io.scratch = (rn_used == 17u) ? 16u : 17u;

    flagm_run(&io, stub);

    // Check hardware left all non-scratch GPRs untouched and SP had the 0x084f0 low-17-bit sentinel.
    int hw_gpr_bad = ((io.sp_actual & 0x1ffffULL) != 0x084f0ULL);
    for (uint32_t i = 0; i < 31u; ++i) {
        if (i == 18u || i == (uint32_t)io.scratch) continue;
        if (io.x[i] != x_before[i]) {
            hw_gpr_bad = 1;
            break;
        }
    }

    arm_saved_state64_t ss;
    arm_saved_state64_t before;
    memset(&ss, 0, sizeof ss);
    ss.flavor = 0x15u;
    ss.count = 0x44u;
    for (uint32_t i = 0; i < 31u; ++i) {
        uint64_t v = (i == 18u) ? io.x[18] : x_before[i];
        put_ss_reg(&ss, i, v);
    }
    ss.sp = io.sp_actual; // non-zero sentinel SP so Rn==31 would fail if emulator read SP instead of XZR
    const uint64_t pc0 = 0x100004000ULL + ((st->checked & 0xfffUL) << 2);
    const uint32_t cpsr0 = ((nzcv_in & 15u) << 28) | (cpsr_low & 0x0fffffffu);
    ss.pc = pc0;
    ss.cpsr = cpsr0;
    ss.pad = 0xdeadbeefu;
    ss.far = 0x00007ff812345678ULL;
    ss.esr = 0x02000000u;
    memcpy(&before, &ss, sizeof before);

    const int rc = flagm_emulate(&ss, w);
    const uint32_t want_cpsr = (cpsr0 & 0x0fffffffu) | ((uint32_t)io.nzcv & 0xf0000000u);
    int bad = hw_gpr_bad || rc != 1 || ss.pc != pc0 + 4ULL || ss.cpsr != want_cpsr ||
              (io.nzcv & ~0xf0000000ULL) != 0ULL;
    if (!bad) {
        arm_saved_state64_t check_rest = ss;
        check_rest.pc = before.pc;
        check_rest.cpsr = before.cpsr;
        if (memcmp(&check_rest, &before, sizeof before) != 0) bad = 1;
    }

    ++st->checked;
    if (rn_used == 31u) ++st->r31_checked;
    if (bad) {
        ++(*sec_bad);
        if (rn_used == 31u) ++st->r31_mismatches;
        if (++st->mismatches <= 20) {
            uint64_t eff_in = (rn_used == 31u) ? 0ULL : ((rn_used == 18u) ? io.x[18] : rn_val);
            printf("MISMATCH %-8s insn=%#010x rn=%u in=%#018llx sp=%#018llx cpsr0=%#010x | "
                   "hw_nzcv=%#010llx hw_gpr_bad=%d | emu_rc=%d emu_cpsr=%#010x emu_pc=%#llx\n",
                   tag, w, rn_used, (unsigned long long)eff_in, (unsigned long long)io.sp_actual, cpsr0,
                   (unsigned long long)io.nzcv, hw_gpr_bad, rc, ss.cpsr, (unsigned long long)ss.pc);
        }
    }
}

int main(int argc, char **argv) {
    const long rmif_samples = argc > 1 ? atol(argv[1]) : 32L;
    if (rmif_samples < 20) {
        fprintf(stderr, "usage: %s [RMIF_SAMPLES >= 20]\n", argv[0]);
        return 2;
    }

    const int feat_flagm = sysctl_int("hw.optional.arm.FEAT_FlagM");
    const int feat_flagm2 = sysctl_int("hw.optional.arm.FEAT_FlagM2");
    printf("hw.optional.arm.FEAT_FlagM=%d FEAT_FlagM2=%d\n", feat_flagm, feat_flagm2);
    if (feat_flagm != 1 || feat_flagm2 != 1) {
        fprintf(stderr, "host CPU lacks FEAT_FlagM / FEAT_FlagM2 hardware support\n");
        return 1;
    }

    uint32_t *code =
        mmap(NULL, JIT_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (code == MAP_FAILED) {
        perror("mmap MAP_JIT");
        return 1;
    }

    pthread_jit_write_protect_np(0);
    emit_stub(code, IDX_CFINV, 0xd500401fu, 0);
    emit_stub(code, IDX_AXFLAG, 0xd500405fu, 0);
    emit_stub(code, IDX_XAFLAG, 0xd500403fu, 0);
    for (uint32_t rn = 0; rn < 32u; ++rn) {
        emit_stub(code, (size_t)IDX_SETF8 + rn, 0x3a00080du | (rn << 5), rn == 17u);
        emit_stub(code, (size_t)IDX_SETF16 + rn, 0x3a00480du | (rn << 5), rn == 17u);
        for (uint32_t imm6 = 0; imm6 < 64u; ++imm6) {
            for (uint32_t mask = 0; mask < 16u; ++mask) {
                const uint32_t w = 0xba000400u | (imm6 << 15) | (rn << 5) | mask;
                emit_stub(code, rmif_stub_idx(rn, imm6, mask), w, rn == 17u);
            }
        }
    }
    for (int i = 0; i < NRESERVED; ++i) {
        emit_stub(code, (size_t)IDX_RESERVED + (size_t)i, reserved[i], 0);
    }
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code, JIT_BYTES);

    // 1. Reserved neighbours: must trap with SIGILL on M1 hardware AND return 0 from flagm_emulate.
    stack_t alt_stack = {.ss_sp = malloc(SIGSTKSZ), .ss_size = SIGSTKSZ};
    if (!alt_stack.ss_sp || sigaltstack(&alt_stack, NULL) != 0) {
        perror("sigaltstack");
        return 1;
    }
    struct sigaction action = {.sa_handler = on_ill, .sa_flags = SA_ONSTACK};
    sigaction(SIGILL, &action, NULL);

    for (int i = 0; i < NRESERVED; ++i) {
        static struct flagm_io io;
        memset(&io, 0, sizeof io);
        io.scratch = 17u;
        int sig = sigsetjmp(ill_jump, 1);
        if (sig == 0) {
            flagm_run(&io, code + ((size_t)IDX_RESERVED + (size_t)i) * STUB_WORDS);
        }
        arm_saved_state64_t ss, before;
        for (size_t b = 0; b < sizeof ss; ++b)
            ((uint8_t *)&ss)[b] = (uint8_t)rnd();
        memcpy(&before, &ss, sizeof before);
        const int rc = flagm_emulate(&ss, reserved[i]);
        if (sig != SIGILL || rc != 0 || memcmp(&ss, &before, sizeof before) != 0) {
            printf("RESERVED %#010x: hardware signal %d (want SIGILL=%d), emulation rc %d\n", reserved[i],
                   sig, SIGILL, rc);
            return 1;
        }
    }
    printf("reserved encodings (%d): UNDEFINED on hardware, refused by flagm_emulate\n", NRESERVED);

    // 2. Unrelated valid ARM64 encodings + 65,536 random non-FlagM words: must return 0, state untouched.
    unsigned long unrelated_checked = 0;
    for (int i = 0; i < NUNRELATED_FIXED + 65536; ++i) {
        uint32_t w;
        if (i < NUNRELATED_FIXED) {
            w = unrelated_valid[i];
        } else {
            do {
                w = (uint32_t)rnd();
            } while (is_valid_flagm(w));
        }
        arm_saved_state64_t ss, before;
        for (size_t b = 0; b < sizeof ss; ++b)
            ((uint8_t *)&ss)[b] = (uint8_t)rnd();
        memcpy(&before, &ss, sizeof before);
        const int rc = flagm_emulate(&ss, w);
        if (rc != 0 || memcmp(&ss, &before, sizeof before) != 0) {
            printf("UNRELATED %#010x: wrongly claimed or mutated state (rc=%d)\n", w, rc);
            return 1;
        }
        ++unrelated_checked;
    }
    printf("unrelated encodings (%lu): refused by flagm_emulate, state untouched\n", unrelated_checked);

    uint64_t base_regs[31];
    for (int i = 0; i < 31; ++i)
        base_regs[i] = rnd();

    static const uint32_t cpsr_lows[8] = {
        0x00000000u, 0x0fffffffu, 0x0ffffff0u, 0x05555550u,
        0x0aaaaaa0u, 0x05a5a5a0u, 0x0a5a53c0u, 0x013579b0u,
    };
    struct run_stats st = {0, 0, 0, 0};

    // 3. CFINV, AXFLAG, XAFLAG over all 16 NZCV inputs x 8 CPSR[27:0] patterns.
    static const struct {
        const char *name;
        uint32_t insn;
        size_t stub_idx;
    } flag_ops[3] = {
        {"cfinv", 0xd500401fu, IDX_CFINV},
        {"axflag", 0xd500405fu, IDX_AXFLAG},
        {"xaflag", 0xd500403fu, IDX_XAFLAG},
    };
    for (int op = 0; op < 3; ++op) {
        unsigned long bad = 0;
        const unsigned long c0 = st.checked;
        for (uint32_t li = 0; li < 8u; ++li) {
            for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
                compare_one(flag_ops[op].name, flag_ops[op].insn, 32u, nzcv, cpsr_lows[li], 0ULL,
                            code + flag_ops[op].stub_idx * STUB_WORDS, base_regs, &st, &bad);
            }
        }
        printf("%-8s: %lu cases, %s\n", flag_ops[op].name, st.checked - c0, bad ? "MISMATCH" : "ok");
    }

    // 4. SETF8 Wn: every 9-bit value (0..511) x all 16 NZCV inputs x 3 upper-bit patterns,
    //    plus all 32 registers Rn=0..31 (including FP, LR, and W31=WZR vs non-zero WSP).
    {
        unsigned long bad = 0;
        const unsigned long c0 = st.checked;
        static const uint16_t edges9[16] = {
            0x000u, 0x001u, 0x002u, 0x055u, 0x07fu, 0x080u, 0x081u, 0x0aau,
            0x0feu, 0x0ffu, 0x100u, 0x101u, 0x17fu, 0x180u, 0x1feu, 0x1ffu,
        };
        for (uint32_t u = 0; u < 3u; ++u) {
            for (uint32_t v9 = 0; v9 < 512u; ++v9) {
                for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
                    const uint32_t rn = (v9 * 7u + nzcv + u * 11u) % 31u;
                    const uint64_t upper = (u == 0u) ? 0ULL : (u == 1u) ? ~0x1ffULL : (rnd() << 9);
                    const uint64_t val = upper | (uint64_t)v9;
                    const uint32_t w = 0x3a00080du | (rn << 5);
                    compare_one("setf8", w, rn, nzcv, cpsr_lows[(v9 + nzcv) & 3u], val,
                                code + ((size_t)IDX_SETF8 + rn) * STUB_WORDS, base_regs, &st, &bad);
                }
            }
        }
        for (uint32_t rn = 0; rn < 32u; ++rn) {
            const uint32_t w = 0x3a00080du | (rn << 5);
            for (uint32_t ei = 0; ei < 16u; ++ei) {
                for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
                    const uint64_t val = (rnd() << 9) | (uint64_t)edges9[ei];
                    compare_one("setf8", w, rn, nzcv, cpsr_lows[ei & 3u], val,
                                code + ((size_t)IDX_SETF8 + rn) * STUB_WORDS, base_regs, &st, &bad);
                }
            }
        }
        printf("%-8s: %lu cases, %s\n", "setf8", st.checked - c0, bad ? "MISMATCH" : "ok");
    }

    // 5. SETF16 Wn: every 17-bit value (0..131071) x all 16 NZCV inputs (cycling upper bits 0 / ~0 / random),
    //    plus all 32 registers Rn=0..31 (including FP, LR, and W31=WZR vs non-zero WSP).
    {
        unsigned long bad = 0;
        const unsigned long c0 = st.checked;
        static const uint32_t edges17[16] = {
            0x00000u, 0x00001u, 0x000ffu, 0x00100u, 0x05555u, 0x07fffu, 0x08000u, 0x08001u,
            0x0aaaau, 0x0fffeu, 0x0ffffu, 0x10000u, 0x10001u, 0x17fffu, 0x18000u, 0x1ffffu,
        };
        for (uint32_t v17 = 0; v17 < 131072u; ++v17) {
            for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
                const uint32_t rn = (v17 + nzcv) % 31u;
                const uint32_t u = (v17 + nzcv) % 3u;
                const uint64_t upper = (u == 0u) ? 0ULL : (u == 1u) ? ~0x1ffffULL : (rnd() << 17);
                const uint64_t val = upper | (uint64_t)v17;
                const uint32_t w = 0x3a00480du | (rn << 5);
                compare_one("setf16", w, rn, nzcv, cpsr_lows[(v17 ^ nzcv) & 3u], val,
                            code + ((size_t)IDX_SETF16 + rn) * STUB_WORDS, base_regs, &st, &bad);
            }
        }
        for (uint32_t rn = 0; rn < 32u; ++rn) {
            const uint32_t w = 0x3a00480du | (rn << 5);
            for (uint32_t ei = 0; ei < 16u; ++ei) {
                for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
                    const uint64_t val = (rnd() << 17) | (uint64_t)edges17[ei];
                    compare_one("setf16", w, rn, nzcv, cpsr_lows[ei & 3u], val,
                                code + ((size_t)IDX_SETF16 + rn) * STUB_WORDS, base_regs, &st, &bad);
                }
            }
        }
        printf("%-8s: %lu cases, %s\n", "setf16", st.checked - c0, bad ? "MISMATCH" : "ok");
    }

    // 6. RMIF Xn, #imm6, #mask:
    //    - Every imm6 (0..63) x every mask (0..15) x all 16 NZCV inputs x rmif_samples Xn values
    //    - Exhaustive Rn=31 (XZR vs SP) over all 64 imm6 x 16 mask x 16 NZCV combinations
    //    - Exhaustive encoding sweep over all 32,768 (Rn=0..31, imm6=0..63, mask=0..15) words
    {
        unsigned long bad = 0;
        const unsigned long c0 = st.checked;
        static const uint64_t x_edges[16] = {
            0x0000000000000000ULL, 0xffffffffffffffffULL, 0x0000000000000001ULL, 0x8000000000000000ULL,
            0x8000000000000001ULL, 0x7fffffffffffffffULL, 0x0000000080000000ULL, 0x0000000100000000ULL,
            0x000000000000000fULL, 0xf0f0f0f00f0f0f0fULL, 0x0123456789abcdefULL, 0xfedcba9876543210ULL,
            0x5555555555555555ULL, 0xaaaaaaaaaaaaaaaaULL, 0xc000000000000003ULL,
            0x9000000000000006ULL, // wrap-around bits across 63..0
        };
        for (uint32_t imm6 = 0; imm6 < 64u; ++imm6) {
            for (uint32_t mask = 0; mask < 16u; ++mask) {
                const uint32_t rn = (imm6 * 17u + mask) % 31u;
                const uint32_t w = 0xba000400u | (imm6 << 15) | (rn << 5) | mask;
                const uint32_t *stub = code + rmif_stub_idx(rn, imm6, mask) * STUB_WORDS;
                for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
                    for (long s = 0; s < rmif_samples; ++s) {
                        uint64_t xn;
                        if (s < 16) {
                            xn = x_edges[s];
                        } else if (s < 20) {
                            // Place exact 4-bit pattern directly at bits (imm6+3 : imm6) mod 64
                            const uint64_t nib = (uint64_t)((s * 5 + (long)nzcv + (long)mask) & 15);
                            xn = (s & 1) ? ~rotl64(~nib, imm6) : rotl64(nib, imm6);
                        } else {
                            xn = rnd();
                        }
                        compare_one("rmif", w, rn, nzcv, cpsr_lows[(s + (long)nzcv) & 7], xn, stub, base_regs,
                                    &st, &bad);
                    }
                }
            }
        }
        // Exhaustive Rn == 31 (XZR vs non-zero SP) across every (imm6, mask, nzcv)
        for (uint32_t imm6 = 0; imm6 < 64u; ++imm6) {
            for (uint32_t mask = 0; mask < 16u; ++mask) {
                const uint32_t w = 0xba000400u | (imm6 << 15) | (31u << 5) | mask;
                const uint32_t *stub = code + rmif_stub_idx(31u, imm6, mask) * STUB_WORDS;
                for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
                    compare_one("rmif", w, 31u, nzcv, cpsr_lows[nzcv & 3u], 0ULL, stub, base_regs, &st, &bad);
                }
            }
        }
        // Every single (Rn=0..31, imm6=0..63, mask=0..15) RMIF opcode word
        for (uint32_t rn = 0; rn < 32u; ++rn) {
            for (uint32_t imm6 = 0; imm6 < 64u; ++imm6) {
                for (uint32_t mask = 0; mask < 16u; ++mask) {
                    const uint32_t w = 0xba000400u | (imm6 << 15) | (rn << 5) | mask;
                    const uint32_t *stub = code + rmif_stub_idx(rn, imm6, mask) * STUB_WORDS;
                    const uint32_t nzcv = (rn + imm6 + mask) & 15u;
                    const uint64_t xn = rotl64((uint64_t)((rn ^ mask ^ 0xau) & 15u), imm6) | (rnd() << 4);
                    compare_one("rmif", w, rn, nzcv, cpsr_lows[rn & 3u], xn, stub, base_regs, &st, &bad);
                }
            }
        }
        printf("%-8s: %lu cases, %s\n", "rmif", st.checked - c0, bad ? "MISMATCH" : "ok");
    }

    printf("register 31 (XZR/WZR vs non-zero SP/WSP): %lu cases, %lu mismatches\n", st.r31_checked,
           st.r31_mismatches);
    printf("%lu cases, %lu mismatches\n", st.checked, st.mismatches);
    free(alt_stack.ss_sp);
    munmap(code, JIT_BYTES);
    if (st.mismatches != 0) return 1;
    printf("PASS\n");
    return 0;
}
