// SPDX-License-Identifier: MIT
/* Host test for boards/raspberry-pi-5/boot/tlb_pages.h: the boot-arg, and that the kernel is patched at all sites or none. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tlb_pages.h"

static int failures;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
            ++failures;                                                                                      \
        }                                                                                                    \
    } while (0)

#define KC_BYTES 0x3100000u
static uint32_t *g_kc;

static uint32_t *site(unsigned i) {
    return g_kc + (tlb_pages_sites[i].va - TLB_PAGES_KC_VA) / 4u;
}

static void fresh(void) {
    memset(g_kc, 0x5a, KC_BYTES);
    for (unsigned i = 0; i < TLB_PAGES_SITES; ++i)
        *site(i) = tlb_pages_sites[i].from;
}

static int apply(const char *args) {
    return tlb_pages_apply((uint8_t *)g_kc, args, 1024u);
}

/* How many words of the image differ from a fresh one. */
static unsigned changed(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < KC_BYTES / 4u; ++i)
        n += g_kc[i] != 0x5a5a5a5au;
    for (unsigned i = 0; i < TLB_PAGES_SITES; ++i)
        n -= *site(i) == tlb_pages_sites[i].from;
    return n;
}

static int wanted(const char *text) {
    char args[1024] = {0};
    strcpy(args, text);
    return tlb_pages_wanted(args, sizeof(args));
}

int main(void) {
    g_kc = malloc(KC_BYTES);
    if (!g_kc) return 1;

    CHECK(wanted("") && wanted("serial=3 -v") && wanted("malum_tlb_pages=1") && wanted("malum_tlb_pages"));
    CHECK(!wanted("malum_tlb_pages=0") && !wanted("-v malum_tlb_pages=0 serial=3"));
    CHECK(wanted("not_malum_tlb_pages=0") && wanted("malum_tlb_pages=01") && wanted("malum_tlb_pages="));
    CHECK(!wanted("malum_tlb_pages=0 malum_tlb_pages=1") && wanted("malum_tlb_pages=1 malum_tlb_pages=0"));
    /* No terminator inside the buffer: must not read past it. */
    CHECK(!tlb_pages_wanted("malum_tlb_pages=0", 17u) && tlb_pages_wanted("malum_tlb_pages=0", 16u));

    fresh();
    CHECK(changed() == 0u);
    CHECK(apply("serial=3") == TLB_PAGES_ON && changed() == TLB_PAGES_SITES);
    for (unsigned i = 0; i < TLB_PAGES_SITES; ++i)
        CHECK(*site(i) == tlb_pages_sites[i].to);

    fresh();
    CHECK(apply("malum_tlb_pages=0") == TLB_PAGES_OFF && changed() == 0u);

    for (unsigned i = 0; i < TLB_PAGES_SITES; ++i) {
        fresh();
        *site(i) = 0xd503201fu;
        CHECK(apply("") == TLB_PAGES_UNKNOWN_KERNEL && changed() == 1u);
    }
    free(g_kc);
    if (failures) return 1;
    puts("tlb_pages: OK");
    return 0;
}
