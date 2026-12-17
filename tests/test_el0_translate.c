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

int main(void) {
    CHECK(test_state() == 0);
    uint32_t page[4096] = {0};
    page[0] = 0xd65f0fff;
    page[1] = 0xd503201f;
    page[4095] = 0xd53be0a1;
    CHECK(tier1_rewrite_page(page) == 2);
    CHECK(page[0] == 0xd65f03c0 && page[1] == 0xd503201f && page[4095] == 0xd53be021);
    CHECK(tier1_rewrite_page(page) == 0);

    /* Each input page must remain unchanged, including any code outside __text. */
    for (size_t i = 0; i < sizeof(corecrypto_samples) / sizeof(corecrypto_samples[0]); ++i) {
        CHECK(fread(page, sizeof(page), 1, stdin) == 1);
        CHECK(tier1_rewrite_page(page) == -1);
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
        CHECK(fwrite(page, sizeof(page), 1, stdout) == 1);
    }
    CHECK(getchar() == EOF && !ferror(stdin));
    return 0;
}
