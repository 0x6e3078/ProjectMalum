#include <stdio.h>
#include <string.h>
#include "el0_translate.h"

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                               \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static int test_state(void) {
    const arm_saved_state64_t initial = {
        .pc = 0x8000,
        .fp = 0x1000,
        .lr = 0x2000,
        .sp = 0x3000,
        .cpsr = 0xf0000000,
        .x = {0x4000, 0x5000},
    };
    const struct {
        uint32_t word;
        uint64_t pc, lr, x0;
    } cases[] = {
        {0xd65f0bff, 0x2000, 0x2000, 0x4000}, /* retaa */
        {0xd65f0fff, 0x2000, 0x2000, 0x4000}, /* retab */
        {0xd73f0bc1, 0x2000, 0x8004, 0x4000}, /* blraa x30, x1 */
        {0xd63f0c3f, 0x5000, 0x8004, 0x4000}, /* blrabz x1 */
        {0xd71f0fa0, 0x1000, 0x2000, 0x4000}, /* brab x29, x0 */
        {0xd61f081f, 0x4000, 0x2000, 0x4000}, /* braaz x0 */
        {0xdac10020, 0x8004, 0x2000, 0x4000}, /* pacia x0, x1 */
        {0x9ac13000, 0x8004, 0x2000, 0},      /* pacga x0, x0, x1 */
        {0xd53b42a0, 0x8004, 0x2000, 0},      /* mrs x0, dit */
        {0xd53b42bf, 0x8004, 0x2000, 0x4000}, /* mrs xzr, dit */
        {0xd50330ff, 0x8004, 0x2000, 0x4000}, /* sb */
    };
    uint32_t replacement;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        arm_saved_state64_t actual = initial, expected = initial;
        expected.pc = cases[i].pc;
        expected.lr = cases[i].lr;
        expected.x[0] = cases[i].x0;
        CHECK(tier1_rewrite_word(cases[i].word, &replacement));
        CHECK(tier1_emulate(&actual, replacement) == SHIM_HANDLED);
        CHECK(!memcmp(&actual, &expected, sizeof(actual)));
    }
    arm_saved_state64_t state = initial;
    CHECK(!tier1_rewrite_word(0xffffffff, &replacement));
    CHECK(!tier1_rewrite_word(0xd503201f, &replacement));
    CHECK(tier1_rewrite_word(0xd53be0c0, &replacement));
    CHECK(tier1_emulate(&state, replacement) == SHIM_UNHANDLED);
    CHECK(tier1_emulate(&state, 0) == SHIM_UNHANDLED);
    CHECK(!memcmp(&state, &initial, sizeof(state)));
    return 0;
}

/* Issue #36: SHA3 results must land in the saved NEON context that XNU reloads on ERET. */
static int test_sha3(void) {
    static uint64_t ctx[0x350 / 8];
    static uint64_t before[0x350 / 8];
    arm_saved_state64_t *ss = (arm_saved_state64_t *)ctx;
    uint64_t *q = ctx + CTX_NEON_Q_OFF / 8;
    static const uint64_t inputs[3][2] = {
        {0x0123456789abcdefULL, 0xfedcba9876543210ULL}, /* v1 */
        {0x0f0f0f0f0f0f0f0fULL, 0x8000000000000001ULL}, /* v2 */
        {0x00ff00ff00ff00ffULL, 0xffff0000ffff0000ULL}, /* v3 */
    };
    const struct {
        uint32_t word, rd;
        uint64_t lo, hi;
    } cases[] = {
        /* Expected values were checked against the real instructions under qemu-aarch64 -cpu max. */
        /* eor3 v0.16b, v1.16b, v2.16b, v3.16b */
        {0xce020c20, 0, 0x0ed34a97865bc21fULL, 0x8123ba9889ab3211ULL},
        /* bcax v4.16b, v1.16b, v2.16b, v3.16b */
        {0xce220c24, 4, 0x0e234a6786abc2efULL, 0xfedcba9876543211ULL},
        /* rax1 v31.2d, v1.2d, v2.2d */
        {0xce628c3f, 31, 0x1f3d5b7997b5d3f1ULL, 0xfedcba9876543213ULL},
        /* xar v5.2d, v1.2d, v2.2d, #8 */
        {0xce822025, 5, 0xe00e2c4a6886a4c2ULL, 0x117edcba98765432ULL},
        /* xar v6.2d, v1.2d, v2.2d, #0 */
        {0xce820026, 6, 0x0e2c4a6886a4c2e0ULL, 0x7edcba9876543211ULL},
        /* eor3 v3.16b, v1.16b, v2.16b, v3.16b (destination aliases an input) */
        {0xce020c23, 3, 0x0ed34a97865bc21fULL, 0x8123ba9889ab3211ULL},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        memset(ctx, 0xa5, sizeof(ctx));
        *(uint32_t *)((uint8_t *)ctx + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
        memcpy(q + 2, inputs, sizeof(inputs));
        ss->pc = 0x8000;
        memcpy(before, ctx, sizeof(ctx));
        CHECK(sha3_emulate(ss, cases[i].word) == SHIM_HANDLED);
        CHECK(ss->pc == 0x8004);
        CHECK(q[2 * cases[i].rd] == cases[i].lo && q[2 * cases[i].rd + 1] == cases[i].hi);
        /* Nothing else in the context may change. */
        ss->pc = 0x8000;
        q[2 * cases[i].rd] = before[CTX_NEON_Q_OFF / 8 + 2 * cases[i].rd];
        q[2 * cases[i].rd + 1] = before[CTX_NEON_Q_OFF / 8 + 2 * cases[i].rd + 1];
        CHECK(!memcmp(ctx, before, sizeof(ctx)));
    }
    /* No NEON save area, or a non-SHA3 word (sha512h, eor3 with bit 15 set): leave everything alone. */
    memset(ctx, 0, sizeof(ctx));
    memcpy(before, ctx, sizeof(ctx));
    CHECK(sha3_emulate(ss, 0xce020c20) == SHIM_UNHANDLED);
    *(uint32_t *)((uint8_t *)ctx + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
    memcpy(before, ctx, sizeof(ctx));
    CHECK(sha3_emulate(ss, 0xce628020) == SHIM_UNHANDLED);
    CHECK(sha3_emulate(ss, 0xce028c20) == SHIM_UNHANDLED);
    CHECK(!memcmp(ctx, before, sizeof(ctx)));
    return 0;
}

int main(void) {
    CHECK(test_state() == 0);
    CHECK(test_sha3() == 0);
    uint32_t page[4096] = {0};
    page[0] = 0xd65f0fff;
    page[1] = 0xd503201f;
    page[4095] = 0xd53be0a1;
    CHECK(tier1_rewrite_page(page, 0) == 2);
    CHECK(page[0] == 0xd65f03c0 && page[1] == 0xd503201f && page[4095] == 0xd53be021);
    CHECK(tier1_rewrite_page(page, 0) == 0);
    page[2] = 0xd65f0bff;
    CHECK(tier1_rewrite_page(page, 1) == 1 && page[2] == 0xd65f03c0);

    /* Each input page must remain unchanged, including any code outside __text, unless the caller says the
     * integrity test is off; then it gets exactly the ordinary full-page rewrite modelled below. */
    static uint32_t allowed[4096];
    for (size_t i = 0; i < sizeof(corecrypto_samples) / sizeof(corecrypto_samples[0]); ++i) {
        CHECK(fread(page, sizeof(page), 1, stdin) == 1);
        memcpy(allowed, page, sizeof(page));
        CHECK(tier1_rewrite_page(page, 0) == -1);
        CHECK(!memcmp(allowed, page, sizeof(page)));
        CHECK(tier1_rewrite_page(allowed, 1) >= 0);
        CHECK(fwrite(page, sizeof(page), 1, stdout) == 1);
        /* Model the old full-page scan separately to reproduce the corruption. */
        for (size_t j = 0; j < 4096; ++j) {
            uint32_t replacement;
            if (tier1_rewrite_word(page[j], &replacement)) {
                arm_saved_state64_t state = {.pc = j * 4};
                CHECK(tier1_emulate(&state, replacement) == SHIM_HANDLED);
                page[j] = replacement;
            }
        }
        CHECK(!memcmp(allowed, page, sizeof(page)));
        CHECK(fwrite(page, sizeof(page), 1, stdout) == 1);
    }
    CHECK(getchar() == EOF && !ferror(stdin));
    return 0;
}
