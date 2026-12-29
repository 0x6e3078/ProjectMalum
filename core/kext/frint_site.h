/* SPDX-License-Identifier: MIT
 *
 * FRINT32Z in code that JavaScriptCore generates. For each number that has to be an integer (Math.floor, an index) it asks
 * whether the number was one already:
 *
 *     fcvtzs   Wn, Da        (or fcvtns)
 *     frint32z Ds, Da
 *     fcmp     Da, Ds
 *     b.ne     somewhere else
 *
 * A Cortex-A76 has no FRINT32Z, and the exception for it takes 120 ns. Here SCVTF Ds, Wn does as well: Da equals Ds after
 * both if Da is an integer in the range of int32_t, and after neither if not (a fraction, out of range, NaN).
 *
 * Ds itself is another value than FRINT32Z's in two cases: where the branch is taken, and for a Da of -0.0 (+0.0 instead
 * of -0.0, which FCMP calls equal). JavaScriptCore does not read Ds after the comparison. This is what emits FRINT32Z for doubles
 * in WebKit (Source/JavaScriptCore, read on 28 December 2026, not the version in macOS 27.2.1):
 *   assembler/MacroAssemblerARM64.h, branchConvertDoubleToInt32(): Ds is the assembler's own scratch register; with
 *     negZeroCheck it then tests the sign bit in Da
 *   ftl/FTLLowerDFGToB3.cpp, the callers of tryDoubleToInt32AsDouble(): the value is only an operand of the comparison
 *   dfg/DFGSpeculativeJIT.cpp, compileArithMod(), and b3/B3LowerMacros.cpp, for %: only compared, too, but without an FCVTZS
 *     before it, so these stay as they are
 * All of them do the same with SCVTF on processors without FEAT_FRINTTS, so Ds is +0.0 for -0.0 there, too.
 *
 * Freestanding C (no libc, no globals): included by jit_code.cpp and by tests/frint_site_diff.c. */
#ifndef MALUM_FRINT_SITE_H
#define MALUM_FRINT_SITE_H

#include <stdint.h>

/* What to put in the place of the FRINT32Z at p[0], or 0. p[-1] to p[2] have to be there. */
static inline uint32_t frint_site(const volatile uint32_t *p) {
    const uint32_t w = p[0], before = p[-1], s = w & 31u, a = w >> 5 & 31u, n = before & 31u;
    if ((w & 0xfffffc00u) != 0x1e684000u || s == a || n == 31u) return 0u;
    if (before != (0x1e780000u | a << 5 | n) && before != (0x1e600000u | a << 5 | n)) return 0u;
    if (p[1] != (0x1e602000u | s << 16 | a << 5) || (p[2] & 0xff00001fu) != 0x54000001u) return 0u;
    return 0x1e620000u | n << 5 | s;
}

#endif /* MALUM_FRINT_SITE_H */
