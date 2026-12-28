/* SPDX-License-Identifier: MIT
 *
 * Host unit tests for core/kernel/flagm_sites.h: the decoder's flag effects for one instruction of each kind
 * it knows, and flagm_site_nop() on hand-written sequences in the shapes Rosetta 2 emits. Encodings are from
 * aarch64-linux-gnu-as. tests/flagm_sites_diff.c runs the same analysis against real execution. */
#include <stdio.h>
#include <stdlib.h>

#include "flagm_sites.h"

static int failures;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                           \
            ++failures;                                                                                      \
        }                                                                                                    \
    } while (0)

enum {
    ADDS = 0xb1000400u,  /* adds x0, x0, #1 */
    SUBS = 0xeb020020u,  /* subs x0, x1, x2 */
    CFINV = 0xd500401fu, /* cfinv */
    BEQ2 = 0x54000040u,  /* b.eq .+8 */
    BHS2 = 0x54000042u,  /* b.hs .+8 */
    CSELCC = 0x9a823020u,
    ADC = 0x9a020020u,
    RET = 0xd65f03c0u,
    RETX24 = 0xd65f0300u,
    PUSH = 0xf81f8c98u, /* str x24, [x4, #-8]! */
    BL = 0x94000040u,
    CBZ2 = 0xb4000040u, /* cbz x0, .+8 */
    SUB1 = 0xd1000421u, /* sub x1, x1, #1 */
    SETF8 = 0x3a00080du,
    SETF16 = 0x3a00486du,
    BMI2 = 0x54000044u,
    RMIF_C = 0xba018402u, /* rmif x0, #3, #2 (C only) */
    RMIF_0 = 0xba000400u, /* rmif x0, #0, #0 */
    AXFLAG = 0xd500405fu,
    XAFLAG = 0xd500403fu,
    FCMP = 0x1e612000u,
    MSRNZCV = 0xd51b4200u,
    MRSNZCV = 0xd53b4200u,
    B2 = 0x14000002u,
    NOP = 0xd503201fu,
    ANDS = 0xf2401c00u,
    TST = 0xea02003fu,
    CCMPNE = 0xfa431804u,
    FCCMPEQ = 0x1e610400u,
    FCSELGT = 0x1e62cc20u,
    FJCVTZS = 0x1e7e0020u,
    LDR = 0xf9400020u,
    BLR = 0xd63f0040u,
    BR = 0xd61f0060u,
    SVC = 0xd4001001u,
    ADD = 0x8b020020u,
    MADD = 0x9b020c20u,
    EOR = 0xca020020u,
    CSETHI = 0x1a9f97e0u,
    SBCS = 0xfa020020u,
    BAL2 = 0x5400004eu,
    SVEADD = 0x04000000u,
};

static void test_classify(void) {
    static const struct {
        uint32_t w, reads, kills, kind;
    } cases[] = {
        {ADDS, 0, FS_ALL, FS_NEXT},
        {SUBS, 0, FS_ALL, FS_NEXT},
        {CFINV, FS_C, FS_C, FS_NEXT},
        {BEQ2, FS_Z, 0, FS_COND},
        {BHS2, FS_C, 0, FS_COND},
        {CSELCC, FS_C, 0, FS_NEXT},
        {ADC, FS_C, 0, FS_NEXT},
        {RET, 0, 0, FS_STOP},
        {RETX24, 0, 0, FS_STOP},
        {PUSH, 0, 0, FS_NEXT},
        {BL, 0, 0, FS_STOP},
        {CBZ2, 0, 0, FS_COND},
        {SUB1, 0, 0, FS_NEXT},
        {SETF8, 0, FS_N | FS_Z | FS_V, FS_NEXT},
        {SETF16, 0, FS_N | FS_Z | FS_V, FS_NEXT},
        {BMI2, FS_N, 0, FS_COND},
        {RMIF_C, 0, FS_C, FS_NEXT},
        {RMIF_0, 0, 0, FS_NEXT},
        {AXFLAG, FS_Z | FS_C | FS_V, FS_ALL, FS_NEXT},
        {XAFLAG, FS_Z | FS_C, FS_ALL, FS_NEXT},
        {FCMP, 0, FS_ALL, FS_NEXT},
        {MSRNZCV, 0, FS_ALL, FS_NEXT},
        {MRSNZCV, FS_ALL, 0, FS_NEXT},
        {B2, 0, 0, FS_BRANCH},
        {NOP, 0, 0, FS_NEXT},
        {ANDS, 0, FS_ALL, FS_NEXT},
        {TST, 0, FS_ALL, FS_NEXT},
        {CCMPNE, FS_Z, FS_ALL, FS_NEXT},
        {FCCMPEQ, FS_Z, FS_ALL, FS_NEXT},
        {FCSELGT, FS_N | FS_Z | FS_V, 0, FS_NEXT},
        {FJCVTZS, 0, FS_ALL, FS_NEXT},
        {LDR, 0, 0, FS_NEXT},
        {BLR, 0, 0, FS_STOP},
        {BR, 0, 0, FS_STOP},
        {SVC, 0, 0, FS_STOP},
        {ADD, 0, 0, FS_NEXT},
        {MADD, 0, 0, FS_NEXT},
        {EOR, 0, 0, FS_NEXT},
        {CSETHI, FS_C | FS_Z, 0, FS_NEXT},
        {SBCS, FS_C, FS_ALL, FS_NEXT},
        {BAL2, 0, 0, FS_BRANCH},
        {SVEADD, 0, 0, FS_STOP},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        struct fs_insn d;
        fs_classify(cases[i].w, &d);
        if (d.kind == FS_STOP) continue; /* a stop's reads and kills are not used */
        if (d.reads != cases[i].reads || d.kills != cases[i].kills || d.kind != cases[i].kind) {
            printf("FAIL classify %08x: reads %x kills %x kind %u\n", cases[i].w, d.reads, d.kills, d.kind);
            ++failures;
        }
    }
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        struct fs_insn d;
        fs_classify(cases[i].w, &d);
        CHECK((d.kind == FS_STOP) == (cases[i].kind == FS_STOP));
    }
    struct fs_insn d;
    fs_classify(BEQ2, &d);
    CHECK(d.off == 2);
    fs_classify(0xb5ffffc1u, &d); /* cbnz x1, .-8 */
    CHECK(d.kind == FS_COND && d.off == -2);
    CHECK(fs_flagm_writes(CFINV) == FS_C && fs_flagm_writes(RMIF_0) == FS_ALL + 1u &&
          fs_flagm_writes(SETF16) == (FS_N | FS_Z | FS_V) && fs_flagm_writes(ADDS) == 0u);
    printf("classify: ok\n");
}

/* flagm_site_nop on prog (n words, site at idx) with and without FS_OPT_CALLS. */
static void expect(const char *name, const uint32_t *prog, uint32_t n, uint32_t idx, int strict, int calls) {
    uint32_t why = 0;
    const int got_strict = flagm_site_nop(prog, n, idx, 0u, &why);
    const int got_calls = flagm_site_nop(prog, n, idx, FS_OPT_CALLS, &why);
    if (got_strict != strict || got_calls != calls) {
        printf("FAIL %s: strict %d (want %d) calls %d (want %d) why %08x\n", name, got_strict, strict,
               got_calls, calls, why);
        ++failures;
    }
}

#define N(a) ((uint32_t)(sizeof(a) / sizeof((a)[0])))

static void test_sites(void) {
    /* Rosetta's ADD: adds; cfinv; then only Z is read before the next SUBS overwrites C. */
    const uint32_t zonly[] = {ADDS, CFINV, BEQ2, NOP, SUBS, MRSNZCV};
    expect("z-only", zonly, N(zonly), 1, 1, 1);
    /* ... but a JB / JAE (C) or SETB (CSEL CC) or ADC reads the carry. */
    const uint32_t bhs[] = {ADDS, CFINV, BHS2, NOP, SUBS, MRSNZCV};
    expect("b.hs", bhs, N(bhs), 1, 0, 0);
    const uint32_t csel[] = {ADDS, CFINV, CSELCC, SUBS, MRSNZCV};
    expect("csel", csel, N(csel), 1, 0, 0);
    const uint32_t adc[] = {ADDS, CFINV, ADC, SUBS, MRSNZCV};
    expect("adc", adc, N(adc), 1, 0, 0);
    /* Reads on only one side of a branch still count. */
    const uint32_t cbz[] = {CFINV, CBZ2, SUBS, BHS2, NOP, MRSNZCV};
    expect("cbz-target", cbz, N(cbz), 0, 0, 0);
    /* Returns and calls: only with FS_OPT_CALLS, and only Rosetta's CALL shape or a RET. */
    const uint32_t ret[] = {ADDS, CFINV, RET};
    expect("ret", ret, N(ret), 1, 0, 1);
    const uint32_t retx24[] = {ADDS, CFINV, BEQ2, NOP, RETX24, SUBS};
    expect("ret-x24", retx24, N(retx24), 1, 0, 1);
    const uint32_t call[] = {ADDS, CFINV, PUSH, BL};
    expect("x86-call", call, N(call), 1, 0, 1);
    const uint32_t helper[] = {ADDS, CFINV, ADD, BL};
    expect("helper-bl", helper, N(helper), 1, 0, 0);
    const uint32_t blr[] = {ADDS, CFINV, BLR};
    expect("blr", blr, N(blr), 1, 0, 0);
    const uint32_t br[] = {ADDS, CFINV, BR};
    expect("br", br, N(br), 1, 0, 0);
    const uint32_t svc[] = {ADDS, CFINV, SVC};
    expect("svc", svc, N(svc), 1, 0, 0);
    /* A loop back to the CFINV reads its own carry. */
    const uint32_t loop[] = {CFINV, SUB1, 0xb5ffffc1u /* cbnz x1, .-8 */, SUBS, MRSNZCV};
    expect("loop-self", loop, N(loop), 0, 0, 0);
    /* A loop that does not touch C ends at the SUBS after it. */
    const uint32_t loop2[] = {CFINV, SUB1, 0xb5ffffe1u /* cbnz x1, .-4 */, SUBS, MRSNZCV};
    expect("loop", loop2, N(loop2), 0, 1, 1);
    /* SETF8 leaves C alone: a carry read after it is not a read of SETF8's flags. */
    const uint32_t setf_c[] = {SETF8, BHS2, NOP, SUBS, MRSNZCV};
    expect("setf8-c", setf_c, N(setf_c), 0, 1, 1);
    const uint32_t setf_n[] = {SETF16, BMI2, NOP, SUBS, MRSNZCV};
    expect("setf16-n", setf_n, N(setf_n), 0, 0, 0);
    /* Flags die independently: RMIF writes only C, CCMP NE reads Z, then FCMP writes all. */
    const uint32_t rmif[] = {RMIF_C, CCMPNE, FCMP, MRSNZCV};
    expect("rmif-c", rmif, N(rmif), 0, 1, 1); /* CCMP reads only Z (NE) and writes all four either way */
    const uint32_t rmif2[] = {RMIF_C, BEQ2, NOP, FCMP, MRSNZCV};
    expect("rmif-c-beq", rmif2, N(rmif2), 0, 1, 1);
    const uint32_t rmif0[] = {RMIF_0, MRSNZCV};
    expect("rmif-empty", rmif0, N(rmif0), 0, 1, 1);
    /* AXFLAG / XAFLAG write all four. */
    const uint32_t ax[] = {AXFLAG, FCMP, MRSNZCV};
    expect("axflag-fcmp", ax, N(ax), 0, 1, 1);
    const uint32_t ax2[] = {AXFLAG, BEQ2, NOP, FCMP};
    expect("axflag-beq", ax2, N(ax2), 0, 0, 0);
    const uint32_t xa[] = {XAFLAG, CSETHI, SUBS};
    expect("xaflag-cset", xa, N(xa), 0, 0, 0);
    /* A later FlagM instruction reads what it modifies. */
    const uint32_t two[] = {CFINV, CFINV, SUBS};
    expect("cfinv-cfinv", two, N(two), 0, 0, 0);
    expect("cfinv-cfinv-2", two, N(two), 1, 1, 1);
    const uint32_t xax[] = {CFINV, XAFLAG, SUBS};
    expect("cfinv-xaflag", xax, N(xax), 0, 0, 0);
    /* MSR NZCV overwrites, MRS NZCV reads. */
    const uint32_t msr[] = {CFINV, MSRNZCV, MRSNZCV};
    expect("msr", msr, N(msr), 0, 1, 1);
    const uint32_t mrs[] = {CFINV, MRSNZCV, SUBS};
    expect("mrs", mrs, N(mrs), 0, 0, 0);
    /* B and B.AL are followed; their targets count. */
    const uint32_t b[] = {CFINV, B2, BHS2, SUBS};
    expect("b", b, N(b), 0, 1, 1);
    const uint32_t bal[] = {CFINV, BAL2, ADC, SUBS};
    expect("b.al", bal, N(bal), 0, 1, 1);
    /* Falling off the end of the page, an unknown instruction, or a branch out of the window: kept. */
    const uint32_t end[] = {ADDS, CFINV, BEQ2, NOP};
    expect("page-end", end, N(end), 1, 0, 0);
    const uint32_t sve[] = {CFINV, SVEADD, SUBS};
    expect("sve", sve, N(sve), 0, 0, 0);
    const uint32_t far[] = {CFINV, 0x14000400u /* b .+0x1000 */, SUBS};
    expect("far-branch", far, N(far), 0, 0, 0);
    /* Loads, stores, FJCVTZS, CSEL on a dead flag. */
    const uint32_t misc[] = {CFINV, LDR, MADD, EOR, BEQ2, FCSELGT, FJCVTZS};
    expect("misc", misc, N(misc), 0, 1, 1);
    /* Not a FlagM instruction, or out of range. */
    expect("not-flagm", zonly, N(zonly), 0, 0, 0);
    expect("out-of-range", zonly, N(zonly), 99, 0, 0);
    /* More pending branch targets than FS_STACK: kept. */
    uint32_t deep[64];
    deep[0] = CFINV;
    for (uint32_t i = 1; i < 63; ++i)
        deep[i] = 0xb4000020u; /* cbz x0, .+4 */
    deep[63] = SUBS;
    uint32_t why = 0;
    CHECK(!flagm_site_nop(deep, 64, 0, FS_OPT_CALLS, &why));
    CHECK(why == FS_WHY_BUDGET);
    CHECK(!flagm_site_nop(end, N(end), 1, 0u, &why) && why == FS_WHY_WINDOW);
    CHECK(!flagm_site_nop(bhs, N(bhs), 1, 0u, &why) && why == BHS2);
    printf("sites: ok\n");
}

/* A whole page: the window limits how far a search goes, sites at the page edges and the step budget. */
static void test_page(void) {
    static uint32_t page[4096];
    for (uint32_t i = 0; i < 4096; ++i)
        page[i] = NOP;
    page[0] = CFINV;
    page[4095] = SUBS;
    uint32_t why = 0;
    CHECK(!flagm_site_nop(page, 4096, 0, 0u, &why) && why == FS_WHY_WINDOW); /* SUBS is past the window */
    page[FS_WINDOW - FS_BEHIND - 1] = SUBS;
    CHECK(flagm_site_nop(page, 4096, 0, 0u, &why));
    page[4094] = CFINV;
    CHECK(flagm_site_nop(page, 4096, 4094, 0u, &why)); /* the SUBS on the last word kills C */
    page[4095] = RET;
    CHECK(!flagm_site_nop(page, 4096, 4094, 0u, &why) &&
          flagm_site_nop(page, 4096, 4094, FS_OPT_CALLS, &why));
    /* A loop back to before the site, inside the window. */
    for (uint32_t i = 0; i < 4096; ++i)
        page[i] = NOP;
    page[2000] = SUB1;
    page[2001] = CFINV;
    page[2002] = 0xb5ffffc1u; /* cbnz x1, 2000 */
    page[2003] = SUBS;
    CHECK(!flagm_site_nop(page, 4096, 2001, 0u, &why)); /* reaches the CFINV again */
    page[2001] = SETF8;
    page[2000] = BHS2; /* the carry read in the loop is not SETF8's */
    CHECK(flagm_site_nop(page, 4096, 2001, 0u, &why));
    printf("page: ok\n");
}

int main(void) {
    test_classify();
    test_sites();
    test_page();
    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
