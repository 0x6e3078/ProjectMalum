// SPDX-License-Identifier: MIT
/* Page-sized TLB flushes for XNU on Cortex-A76 (vma2 26B131). After Pectin (github.com/Cosmo/pectin,
 * fe76fc6) by Cosmo; patching at boot, the checks and the off switch are ours.
 *
 * Apple's kernel flushes 2 to 2^21 pages with one range TLBI. The A76 has none (no FEAT_TLBIRANGE), so
 * malum_xlate.py turns each into TLBI VMALLE1IS: unmapping two pages empties the TLB of all four cores.
 * flush_mmu_tlb_region_asid_async also has a loop that flushes page by page, used for a single page.
 * Send up to 256 pages through it, and more through the flush by ASID next to it. The two range flushes
 * that Apple does on one core only become TLBI VMALLE1, which stays on that core.
 *
 * EL2 does this before it enters the kernel, so no core can be running the code. */
#ifndef MALUM_TLB_PAGES_H
#define MALUM_TLB_PAGES_H

#include <stdint.h>

#define TLB_PAGES_KC_VA 0xfffffe0007004000ULL /* the kernelcache's first byte */

struct tlb_pages_site {
    uint64_t va;
    uint32_t from, to;
};

static const struct tlb_pages_site tlb_pages_sites[] = {
    {0xfffffe000a0825ccULL, 0xf148015fu, 0xf104015fu}, /* cmp x10, #0x200000 -> cmp x10, #256 */
    {0xfffffe000a0825f0ULL, 0x54000483u, 0x14000024u}, /* b.lo -> b: any count takes the page loop */
    {0xfffffe000a08adb0ULL, 0xd508831fu, 0xd508871fu}, /* was tlbi rvaae1: VMALLE1IS -> VMALLE1 */
    {0xfffffe000a08adecULL, 0xd508831fu, 0xd508871fu}, /* the same */
};
#define TLB_PAGES_SITES (sizeof(tlb_pages_sites) / sizeof(tlb_pages_sites[0]))

enum tlb_pages_result { TLB_PAGES_ON, TLB_PAGES_OFF, TLB_PAGES_UNKNOWN_KERNEL };

/* 0 if the boot-args say malum_tlb_pages=0. Like XNU, the first occurrence counts. */
static inline int tlb_pages_wanted(const volatile char *args, uint32_t size) {
    static const char key[] = "malum_tlb_pages=";
    const uint32_t len = sizeof(key) - 1u;
    for (uint32_t i = 0; i < size && args[i]; ++i) {
        if (i != 0u && args[i - 1u] != ' ') continue;
        uint32_t n = 0;
        while (n < len && i + n < size && args[i + n] == key[n])
            ++n;
        if (n < len) continue;
        if (i + n >= size || args[i + n] != '0') return 1;
        return !(i + n + 1u >= size || args[i + n + 1u] == '\0' || args[i + n + 1u] == ' ');
    }
    return 1;
}

/* All sites or none: a kernel with any other word at one of them is left alone. */
static inline enum tlb_pages_result tlb_pages_apply(volatile uint8_t *kc, const volatile char *args,
                                                    uint32_t args_size) {
    if (!tlb_pages_wanted(args, args_size)) return TLB_PAGES_OFF;
    for (uint32_t i = 0; i < TLB_PAGES_SITES; ++i) {
        const volatile uint32_t *word =
            (const volatile uint32_t *)(kc + (tlb_pages_sites[i].va - TLB_PAGES_KC_VA));
        if (*word != tlb_pages_sites[i].from) return TLB_PAGES_UNKNOWN_KERNEL;
    }
    for (uint32_t i = 0; i < TLB_PAGES_SITES; ++i)
        *(volatile uint32_t *)(kc + (tlb_pages_sites[i].va - TLB_PAGES_KC_VA)) = tlb_pages_sites[i].to;
    return TLB_PAGES_ON;
}

#endif
