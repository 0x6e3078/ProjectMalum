/* SPDX-License-Identifier: MIT
 *
 * Dead-flag analysis for FEAT_FlagM / FEAT_FlagM2 sites (CFINV, RMIF, SETF8, SETF16, AXFLAG, XAFLAG).
 *
 * The Cortex-A76 has none of these, so every execution traps into the EL1 shim. Rosetta 2 keeps the x86 carry
 * flag inverted in PSTATE.C (so that SUBS gives x86's CF for CMP/SUB directly) and follows every ADD, logical
 * operation and TEST with a CFINV. Most of those carries are never read: the next flag reader is a B.EQ/B.NE
 * that only looks at Z, and the next flag-setting instruction overwrites C. Such a CFINV can be replaced by a
 * NOP: on every path out of it, the flag it writes is overwritten before anything reads it, so the program
 * cannot tell the difference. The same holds for the other five instructions and the flags they write.
 *
 * flagm_site_nop() answers "may the FlagM instruction at words[idx] become a NOP?" by walking every path
 * forward from it, inside one code page and a window around the site, and tracking which of the flags it
 * writes are still unread and not overwritten. A path is safe once all of them are overwritten. It fails
 * (the answer is no) when a path reads one of them, leaves the window or the page, reaches a call, return,
 * indirect branch, system call, breakpoint or any instruction the decoder below does not know, or when the
 * search runs out of budget. Every unknown counts as "reads all flags", so a decoder gap costs a missed
 * rewrite, never a wrong one.
 *
 * Not covered by "the program cannot tell": a signal delivered between the site and the instruction that
 * overwrites the flag (a fault on a load in between, say) shows the handler the flag's pre-site value. A
 * handler that resumes the thread sees no difference, because the flag is still overwritten before it is
 * read; only one that inspects the flag in the signal context could notice.
 *
 * Freestanding C (no libc, no globals, no floating point): included by the EL1 shim and by host tests. */
#ifndef MALUM_FLAGM_SITES_H
#define MALUM_FLAGM_SITES_H

#include <stdint.h>

#define FS_N 8u /* NZCV bits, in PSTATE[31:28] order */
#define FS_Z 4u
#define FS_C 2u
#define FS_V 1u
#define FS_ALL 15u

#define FS_INSN_NOP 0xd503201fu

/* How control leaves an instruction. */
#define FS_NEXT 0u   /* falls through */
#define FS_BRANCH 1u /* goes to pc + 4 * off only (B, B.AL) */
#define FS_COND 2u   /* goes to pc + 4 * off or falls through (B.cond, CBZ, CBNZ, TBZ, TBNZ) */
#define FS_STOP 3u   /* the analysis cannot follow it: every flag counts as read */

struct fs_insn {
    uint32_t reads; /* flags read */
    uint32_t kills; /* flags written, after the read; a flag both read and written is read first */
    uint32_t kind;
    int32_t off; /* branch offset in instructions for FS_BRANCH / FS_COND */
};

/* Flags a condition code reads. */
static inline uint32_t fs_cond_reads(uint32_t cond) {
    const uint32_t base = (cond >> 1) & 7u;
    if (base == 0u) return FS_Z;               /* EQ NE */
    if (base == 1u) return FS_C;               /* CS CC */
    if (base == 2u) return FS_N;               /* MI PL */
    if (base == 3u) return FS_V;               /* VS VC */
    if (base == 4u) return FS_C | FS_Z;        /* HI LS */
    if (base == 5u) return FS_N | FS_V;        /* GE LT */
    if (base == 6u) return FS_N | FS_Z | FS_V; /* GT LE */
    return 0u;                                 /* AL NV */
}

static inline int32_t fs_sext(uint32_t v, uint32_t bits) {
    const uint32_t sign = 1u << (bits - 1u);
    return (int32_t)((v ^ sign) - sign);
}

/* Flags written by a FlagM / FlagM2 instruction, or 0 if w is not one. RMIF writes the flags in its mask; a
 * zero mask writes nothing and is reported as FS_ALL + 1 so that callers can still tell it is RMIF. */
static inline uint32_t fs_flagm_writes(uint32_t w) {
    if (w == 0xd500401fu) return FS_C;                                                  /* CFINV */
    if (w == 0xd500403fu || w == 0xd500405fu) return FS_ALL;                            /* XAFLAG, AXFLAG */
    if ((w & 0xffffbc1fu) == 0x3a00080du) return FS_N | FS_Z | FS_V;                    /* SETF8, SETF16 */
    if ((w & 0xffe07c10u) == 0xba000400u) return (w & 0xfu) ? (w & 0xfu) : FS_ALL + 1u; /* RMIF */
    return 0u;
}

/* Flag effects and control flow of one A64 instruction. Anything not positively identified is FS_STOP. */
static inline void fs_classify(uint32_t w, struct fs_insn *d) {
    const uint32_t op0 = (w >> 25) & 0xfu;
    d->reads = 0u;
    d->kills = 0u;
    d->kind = FS_NEXT;
    d->off = 0;

    if ((op0 & 0xeu) == 0x8u) { /* data processing, immediate */
        const uint32_t op = (w >> 23) & 7u;
        if (op == 2u) { /* ADD/SUB (immediate): S is bit 29 */
            if (w & (1u << 29)) d->kills = FS_ALL;
        } else if (op == 4u) { /* logical (immediate): opc 11 is ANDS */
            if (((w >> 29) & 3u) == 3u) d->kills = FS_ALL;
        } else if (op == 3u) { /* with tags (MTE), min/max (CSSC) */
            d->kind = FS_STOP;
        } /* ADR/ADRP, move wide, bitfield, extract: no flags */
        return;
    }

    if ((op0 & 0xeu) == 0xau) {                 /* branches, exception generation, system */
        if ((w & 0xfc000000u) == 0x14000000u) { /* B */
            d->kind = FS_BRANCH;
            d->off = fs_sext(w & 0x3ffffffu, 26u);
        } else if ((w & 0x7e000000u) == 0x34000000u) { /* CBZ / CBNZ */
            d->kind = FS_COND;
            d->off = fs_sext((w >> 5) & 0x7ffffu, 19u);
        } else if ((w & 0x7e000000u) == 0x36000000u) { /* TBZ / TBNZ */
            d->kind = FS_COND;
            d->off = fs_sext((w >> 5) & 0x3fffu, 14u);
        } else if ((w & 0xff000000u) == 0x54000000u) { /* B.cond, BC.cond */
            const uint32_t cond = w & 0xfu;
            d->reads = fs_cond_reads(cond);
            d->kind = cond >= 14u ? FS_BRANCH : FS_COND;
            d->off = fs_sext((w >> 5) & 0x7ffffu, 19u);
        } else if ((w & 0xfffff01fu) == 0xd503201fu || (w & 0xfffff01fu) == 0xd503301fu) {
            /* hints (NOP, YIELD, BTI, PAC*SP ...) and barriers (CLREX, DSB, DMB, ISB, SB): no flags */
        } else if (w == 0xd500401fu) { /* CFINV */
            d->reads = FS_C;
            d->kills = FS_C;
        } else if (w == 0xd500403fu) { /* XAFLAG: from Z and C */
            d->reads = FS_Z | FS_C;
            d->kills = FS_ALL;
        } else if (w == 0xd500405fu) { /* AXFLAG: from Z, C and V */
            d->reads = FS_Z | FS_C | FS_V;
            d->kills = FS_ALL;
        } else if ((w & 0xffffffe0u) == 0xd53b4200u) { /* MRS Xt, NZCV */
            d->reads = FS_ALL;
        } else if ((w & 0xffffffe0u) == 0xd51b4200u) { /* MSR NZCV, Xt */
            d->kills = FS_ALL;
        } else if ((w & 0xffd00000u) == 0xd5100000u || (w & 0xffd80000u) == 0xd5080000u) {
            /* other MRS / MSR (register) and SYS / SYSL (DC, IC): no flags */
        } else {
            d->kind = FS_STOP; /* BL, BR, BLR, RET, SVC, BRK, other MSR (immediate) ... */
        }
        return;
    }

    if ((op0 & 0x5u) == 0x4u) {                                  /* loads and stores */
        if ((w & 0x3b200c00u) == 0x19000400u) d->kind = FS_STOP; /* FEAT_MOPS CPY* / SET*: write NZCV */
        return;
    }

    if ((op0 & 0x7u) == 0x5u) {                 /* data processing, register */
        if ((w & 0x1f000000u) == 0x0a000000u) { /* logical (shifted register): opc 11 is ANDS / BICS */
            if (((w >> 29) & 3u) == 3u) d->kills = FS_ALL;
        } else if ((w & 0x1f000000u) == 0x0b000000u) { /* ADD/SUB (shifted / extended register) */
            if (w & (1u << 29)) d->kills = FS_ALL;
        } else if ((w & 0x1fe00000u) == 0x1a000000u) {
            if ((w & 0xfc00u) == 0u) { /* ADC ADCS SBC SBCS */
                d->reads = FS_C;
                if (w & (1u << 29)) d->kills = FS_ALL;
            } else if ((w & 0xffe07c10u) == 0xba000400u) { /* RMIF */
                d->kills = w & 0xfu;
            } else if ((w & 0xffffbc1fu) == 0x3a00080du) { /* SETF8 / SETF16 */
                d->kills = FS_N | FS_Z | FS_V;
            } else {
                d->kind = FS_STOP;
            }
        } else if ((w & 0x1fe00000u) == 0x1a400000u) { /* CCMP / CCMN (register, immediate) */
            d->reads = fs_cond_reads((w >> 12) & 0xfu);
            d->kills = FS_ALL;
        } else if ((w & 0x1fe00000u) == 0x1a800000u) { /* CSEL CSINC CSINV CSNEG */
            d->reads = fs_cond_reads((w >> 12) & 0xfu);
        } else if ((w & 0x1fe00000u) == 0x1ac00000u) { /* data processing (1 and 2 source) */
            if (w & (1u << 29)) d->kills = FS_ALL;     /* SUBPS */
        } else if ((w & 0x1f000000u) == 0x1b000000u) { /* data processing (3 source): no flags */
        } else {
            d->kind = FS_STOP;
        }
        return;
    }

    if ((op0 & 0x7u) == 0x7u) {                 /* SIMD and floating point */
        if ((w & 0xff20fc07u) == 0x1e202000u) { /* FCMP, FCMPE */
            d->kills = FS_ALL;
        } else if ((w & 0xff200c00u) == 0x1e200400u) { /* FCCMP, FCCMPE */
            d->reads = fs_cond_reads((w >> 12) & 0xfu);
            d->kills = FS_ALL;
        } else if ((w & 0xff200c00u) == 0x1e200c00u) { /* FCSEL */
            d->reads = fs_cond_reads((w >> 12) & 0xfu);
        } else if ((w & 0xfffffc00u) == 0x1e7e0000u) { /* FJCVTZS: NZCV = 0Z00 */
            d->kills = FS_ALL;
        }
        return;
    }

    d->kind = FS_STOP; /* reserved, SME, SVE, unallocated */
}

/* Search limits. The window is FS_WINDOW instructions starting FS_BEHIND before the site (so short loops
 * around it are followed), clipped to the page. */
#define FS_WINDOW 512u
#define FS_BEHIND 192u
#define FS_STACK 32u
#define FS_STEPS 2048u

/* Why a search failed, for diagnostics (fs_flags_dead_after's *why; otherwise the instruction word that
 * read a tracked flag or could not be followed). */
#define FS_WHY_WINDOW 0xffffffffu /* a path left the window or the page */
#define FS_WHY_BUDGET 0xfffffffeu /* FS_STEPS or FS_STACK ran out */

/* Options for fs_flags_dead_after.
 *
 * FS_OPT_CALLS: treat function calls and returns as overwriting every flag. Both the x86-64 psABI ("the
 * status flags are not preserved across calls") and AAPCS64 (NZCV is not preserved) say no flag is passed
 * into or out of a function, so compiled code never reads a flag across a call or a return; hand-written
 * assembly with a private convention (a helper returning a result in CF to its own caller) could. Recognized:
 *   RET Xn                                   a return (Rosetta 2 returns with RET X24 after its return-stack
 *                                            check; native code with RET)
 *   STR X24, [X4, #-8]! ; BL                 Rosetta 2's translation of an x86 CALL: push the x86 return
 *                                            address onto the x86 stack (RSP is X4), then branch to the callee
 *   RET Xn ; BL                              the slow path of that return check, reached when the predicted
 *                                            return address was wrong: it finishes the same x86 RET
 * Any other BL, BLR or BR (Rosetta's runtime helpers, indirect jumps) still stops the search. */
#define FS_OPT_CALLS 1u

#define FS_INSN_RET_MASK 0xfffffc1fu /* RET Xn */
#define FS_INSN_RET 0xd65f0000u
#define FS_INSN_ROSETTA_PUSH_RET 0xf81f8c98u /* STR X24, [X4, #-8]! */

/* 1 if the FS_STOP instruction at words[at] is a call or return boundary that FS_OPT_CALLS lets through. */
static inline int fs_call_boundary(const volatile uint32_t *words, uint32_t at, uint32_t w) {
    if ((w & FS_INSN_RET_MASK) == FS_INSN_RET) return 1;
    if ((w & 0xfc000000u) != 0x94000000u || at == 0u) return 0; /* BL */
    const uint32_t prev = words[at - 1u];
    return prev == FS_INSN_ROSETTA_PUSH_RET || (prev & FS_INSN_RET_MASK) == FS_INSN_RET;
}

/* 1 if the flags in `need` (FS_* bits) are dead after the instruction at words[idx]: on every path from
 * words[idx + 1], each of them is overwritten before it is read. words holds nwords instructions (a code
 * page). See the top of this file for what counts as a read; opts (FS_OPT_*) widens it. On failure *why (if
 * why is not null) gets the reason. */
static inline int fs_flags_dead_after(const volatile uint32_t *words, uint32_t nwords, uint32_t idx,
                                      uint32_t need, uint32_t opts, uint32_t *why) {
    uint32_t why_local = 0u;
    if (why == 0) why = &why_local;
    *why = FS_WHY_WINDOW;
    if (idx >= nwords) return 0;
    need &= FS_ALL;
    if (need == 0u) return 1;
    const uint32_t lo = idx > FS_BEHIND ? idx - FS_BEHIND : 0u;
    const uint32_t hi = (nwords - lo > FS_WINDOW) ? lo + FS_WINDOW : nwords;
    uint64_t seen[FS_WINDOW / 16u]; /* 4 bits per slot: the flags already followed from that slot */
    for (uint32_t i = 0; i < FS_WINDOW / 16u; ++i)
        seen[i] = 0u;
    uint32_t stack_at[FS_STACK];
    uint32_t stack_live[FS_STACK];
    uint32_t sp = 0u, steps = 0u;
    uint32_t at = idx + 1u, live = need;
    for (;;) {
        /* follow one path until every tracked flag is overwritten or the path joins one already followed */
        while (live != 0u) {
            if (at < lo || at >= hi) return 0;
            const uint32_t rel = at - lo;
            const uint32_t shift = (rel & 15u) * 4u;
            const uint32_t prev = (uint32_t)(seen[rel >> 4] >> shift) & FS_ALL;
            live &= ~prev; /* flags are independent: only the ones not yet followed from here need a look */
            if (live == 0u) break;
            seen[rel >> 4] |= (uint64_t)live << shift;
            if (++steps > FS_STEPS) {
                *why = FS_WHY_BUDGET;
                return 0;
            }
            const uint32_t w = words[at];
            struct fs_insn d;
            fs_classify(w, &d);
            if (d.kind == FS_STOP && (opts & FS_OPT_CALLS) != 0u && fs_call_boundary(words, at, w)) break;
            if (d.kind == FS_STOP || (d.reads & live) != 0u) {
                *why = w;
                return 0;
            }
            live &= ~d.kills;
            if (live == 0u) break;
            if (d.kind == FS_NEXT) {
                at += 1u;
            } else {
                const int64_t target = (int64_t)at + d.off;
                if (target < (int64_t)lo || target >= (int64_t)hi) return 0;
                if (d.kind == FS_COND) {
                    if (sp == FS_STACK) {
                        *why = FS_WHY_BUDGET;
                        return 0;
                    }
                    stack_at[sp] = (uint32_t)target;
                    stack_live[sp] = live;
                    ++sp;
                    at += 1u;
                } else {
                    at = (uint32_t)target;
                }
            }
        }
        if (sp == 0u) return 1;
        --sp;
        at = stack_at[sp];
        live = stack_live[sp];
    }
}

/* 1 if the FlagM / FlagM2 instruction at words[idx] can be replaced by a NOP: every flag it writes is dead
 * after it. 0 for any other word. */
static inline int flagm_site_nop(const volatile uint32_t *words, uint32_t nwords, uint32_t idx, uint32_t opts,
                                 uint32_t *why) {
    if (idx >= nwords) return 0;
    const uint32_t need = fs_flagm_writes(words[idx]);
    if (need == 0u) return 0;
    if (need > FS_ALL) return 1; /* RMIF with an empty mask writes nothing */
    return fs_flags_dead_after(words, nwords, idx, need, opts, why);
}

#endif /* MALUM_FLAGM_SITES_H */
