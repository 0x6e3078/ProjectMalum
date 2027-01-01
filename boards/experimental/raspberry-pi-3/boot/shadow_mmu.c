/* SPDX-License-Identifier: MIT */
/* 16 KiB -> 4 KiB Shadow MMU & coherent EL2 identity MMU for BCM2837 (Cortex-A53, TGran16=0).
 *
 * Guest XNU (vma2) builds 3-level 16 KiB Stage-1 page tables (47-bit VA: L1[46:36], L2[35:25], L3[24:14]).
 * Cortex-A53 hardware only supports 4 KiB / 64 KiB granules, so EL2 traps TCR_EL1 / TTBR0_EL1 /
 * TTBR1_EL1 / SCTLR_EL1 / TLBI (via HCR_EL2.TVM | TRVM | TTLB), mirrors active guest 16 KiB tables into
 * 4-level 4 KiB shadow tables (47-bit VA: L0[46:39], L1[38:30], L2[29:21], L3[20:12]), and write-protects
 * live guest PT pages in Stage-2 so guest PTE updates stay synchronized before EL1 uses them.
 */
#include "shadow_mmu.h"
#include "pi3_layout.h"
#include "lse_common.h"
#include "bcm2837_hw.h"

/* EL2 Arena layout inside [PI3_EL2_ARENA_BASE .. PI3_EL2_ARENA_END):
 *   0x00400000 .. 0x00404000 : Stage-2 L1, L2, L2_MMIO + EL2 Stage-1 L1, L2
 *   0x00404000 .. 0x00604000 : Stage-2 4 KiB L3 pages (512 * 4 KiB = 2 MiB covering 0..1 GiB)
 *   0x00604000 .. 0x00684000 : Guest PT metadata array (65,536 * 8 B = 512 KiB)
 *   0x00700000 .. 0x02E00000 : 4 KiB Shadow Stage-1 page-table pool (~39 MiB = 9,984 pages)
 */
#define S2_L1_PA 0x00400000ULL
#define S2_L2_PA 0x00401000ULL
#define S2_L2_MMIO 0x00402000ULL
#define EL2_L1_PA 0x00403000ULL
#define S2_L3_BASE 0x00404000ULL
#define EL2_L2_PA 0x00604000ULL
#define PT_META_PA 0x00608000ULL
#define SHADOW_POOL_PA 0x00700000ULL
#define SHADOW_POOL_END 0x02E00000ULL

#define PT_NONE 0u
#define PT_L1 1u
#define PT_L2 2u
#define PT_L3 3u

typedef struct {
    uint8_t role;      /* PT_NONE, PT_L1, PT_L2, PT_L3 */
    uint8_t root_slot; /* index into g_roots */
    uint8_t shared;    /* also linked from other roots, at the same VA (the commpage's L3) */
    uint8_t pad;
    uint32_t va_hi36; /* VA[46:14] >> 14? Wait: L2 has VA[46:36] (11b), L3 has VA[46:25] (22b)! */
} GuestPtMeta;

#define MAX_SHADOW_ROOTS 256u
typedef struct {
    uint64_t guest_pa;  /* 16 KiB aligned guest root PA (bits [47:14]) */
    uint64_t shadow_l0; /* 4 KiB aligned hardware L0 PA */
    uint8_t is_ttbr1;
    uint8_t valid;
} ShadowRoot;

static volatile GuestPtMeta *const g_pt_meta = (volatile GuestPtMeta *)PT_META_PA;
static ShadowRoot g_roots[MAX_SHADOW_ROOTS];
static uint32_t g_root_count = 0;
static uint64_t g_pool_next = SHADOW_POOL_PA;
static uint64_t g_free_head = 0;  /* freed shadow pages, linked through their first word */
static int g_free_needs_tlbi = 0; /* a freed page may still be in the TLB's walk cache */

/* Single-CPU state (easily expanded to [PI3_MAX_CPUS] when SMP is enabled) */
static uint64_t g_guest_tcr = 0;
static uint64_t g_guest_ttbr0 = 0;
static uint64_t g_guest_ttbr1 = 0;
static uint64_t g_guest_sctlr = 0x30d00800ULL;
static uint64_t g_shadow_ttbr0 = 0;
static uint64_t g_shadow_ttbr1 = 0;

/* Pending software-step state when a Stage-2 PT fault isn't a simple 64-bit STR */
typedef struct {
    int active;
    uint32_t is_dczva;
    uint32_t faults;
    uint64_t fault_pa[2]; /* a store across a page boundary faults on each side */
    uint64_t saved_mdcr;
    uint64_t saved_mdscr;
    uint64_t saved_spsr_mask;
} StepState;

static StepState g_step;

extern void uart_puts_raw(const char *s);
extern void uart_hex_raw(uint64_t v);

static inline void dcache_clean_line(const void *p) {
    __asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");
}

static void dcache_clean_4k(uint64_t pa) {
    for (uint64_t off = 0; off < 0x1000ULL; off += 64ULL)
        dcache_clean_line((const void *)(pa + off));
}

static void zero_4k(uint64_t pa) {
    volatile uint64_t *p = (volatile uint64_t *)pa;
    for (uint32_t i = 0; i < 512u; ++i)
        p[i] = 0ULL;
}

static uint64_t alloc_shadow_4k(void) {
    uint64_t pa = g_free_head;
    if (pa) {
        if (g_free_needs_tlbi) {
            __asm__ volatile("dsb ish\ntlbi vmalle1is\ndsb ish\nisb" ::: "memory");
            g_free_needs_tlbi = 0;
        }
        g_free_head = *(volatile uint64_t *)pa;
    } else {
        if (g_pool_next + 0x1000ULL > SHADOW_POOL_END) {
            bcm_screen_alert();
            uart_puts_raw("[SHADOW-MMU] OUT OF SHADOW PT POOL!\n");
            for (;;)
                __asm__ volatile("wfe");
        }
        pa = g_pool_next;
        g_pool_next += 0x1000ULL;
    }
    zero_4k(pa);
    return pa;
}

/* Unhook the table at parent[idx], if any, and free it. level is the child's: 1, 2 or 3. */
static void shadow_free_entry(uint64_t *parent, uint32_t idx, uint32_t level) {
    const uint64_t e = parent[idx];
    if (e == 0ULL) return;
    parent[idx] = 0ULL;
    dcache_clean_line(&parent[idx]);
    if ((e & 3ULL) != 3ULL) return; /* a 2 MiB block */
    uint64_t *child = (uint64_t *)(e & 0x0000fffffffff000ULL);
    if (level < 3u) {
        for (uint32_t i = 0; i < 512u; ++i)
            shadow_free_entry(child, i, level + 1u);
    }
    child[0] = g_free_head;
    g_free_head = (uint64_t)child;
    g_free_needs_tlbi = 1;
}

static inline uint64_t *s2_pte_ptr(uint64_t ipa) {
    if (ipa >= 0x40000000ULL) return 0;
    uint32_t l2_idx = (uint32_t)((ipa >> 21) & 0x1ffu);
    uint32_t l3_idx = (uint32_t)((ipa >> 12) & 0x1ffu);
    return (uint64_t *)(S2_L3_BASE + ((uint64_t)l2_idx << 12) + ((uint64_t)l3_idx << 3));
}

static void s2_set_16k_ap(uint64_t pa16k, uint64_t s2ap) {
    for (uint64_t off = 0; off < 0x4000ULL; off += 0x1000ULL) {
        uint64_t *pte = s2_pte_ptr(pa16k + off);
        if (!pte) continue;
        uint64_t v = *pte;
        if ((v & 3ULL) == 0ULL) continue;
        *pte = (v & ~(3ULL << 6)) | ((s2ap & 3ULL) << 6);
        dcache_clean_line(pte);
    }
    __asm__ volatile("dsb ish" ::: "memory");
    for (uint64_t off = 0; off < 0x4000ULL; off += 0x1000ULL) {
        uint64_t ipa_shifted = (pa16k + off) >> 12;
        __asm__ volatile("tlbi ipas2e1is, %0" ::"r"(ipa_shifted) : "memory");
    }
    __asm__ volatile("dsb ish\ntlbI vmalle1is\ndsb ish\nisb" ::: "memory");
}

static void s2_set_4k_ap(uint64_t pa4k, uint64_t s2ap) {
    uint64_t *pte = s2_pte_ptr(pa4k);
    if (!pte) return;
    uint64_t v = *pte;
    if ((v & 3ULL) == 0ULL) return;
    *pte = (v & ~(3ULL << 6)) | ((s2ap & 3ULL) << 6);
    dcache_clean_line(pte);
    __asm__ volatile("dsb ish" ::: "memory");
    uint64_t ipa_shifted = pa4k >> 12;
    __asm__ volatile("tlbi ipas2e1is, %0\ndsb ish\ntlbi vmalle1is\ndsb ish\nisb" ::"r"(ipa_shifted)
                     : "memory");
}

static uint64_t *shadow_get_or_alloc_table(uint64_t *parent, uint32_t idx) {
    uint64_t e = parent[idx];
    if ((e & 3ULL) == 3ULL) {
        return (uint64_t *)(e & 0x0000fffffffff000ULL);
    }
    uint64_t child = alloc_shadow_4k();
    /* Clean all zeroed child lines to PoC and complete the barrier before publishing parent[idx]. */
    dcache_clean_4k(child);
    __asm__ volatile("dsb ish" ::: "memory");
    parent[idx] = child | 3ULL;
    dcache_clean_line(&parent[idx]);
    __asm__ volatile("dsb ish" ::: "memory");
    return (uint64_t *)child;
}

static void shadow_map_2m_block(uint64_t l0_pa, uint64_t va_2m, uint64_t desc_2m) {
    uint32_t l0_i = (uint32_t)((va_2m >> 39) & 0xffu);
    uint32_t l1_i = (uint32_t)((va_2m >> 30) & 0x1ffu);
    uint32_t l2_i = (uint32_t)((va_2m >> 21) & 0x1ffu);
    uint64_t *l0 = (uint64_t *)l0_pa;
    uint64_t *l1 = shadow_get_or_alloc_table(l0, l0_i);
    uint64_t *l2 = shadow_get_or_alloc_table(l1, l1_i);
    l2[l2_i] = desc_2m;
    dcache_clean_line(&l2[l2_i]);
}

// Complete the break before publishing a different descriptor type at this VA.
// Shadow roots can be shared by ASIDs, so invalidate the full EL1 regime.
static void finish_shadow_break(void) {
    __asm__ volatile("dsb ish\ntlbi vmalle1is\ndsb ish\nisb" ::: "memory");
}

static void shadow_unmap_32m(uint64_t l0_pa, uint64_t va_32m) {
    uint32_t l0_i = (uint32_t)((va_32m >> 39) & 0xffu);
    uint32_t l1_i = (uint32_t)((va_32m >> 30) & 0x1ffu);
    uint32_t l2_base = (uint32_t)((va_32m >> 21) & 0x1f0u);
    uint64_t *l0 = (uint64_t *)l0_pa;
    if ((l0[l0_i] & 3ULL) != 3ULL) return;
    uint64_t *l1 = (uint64_t *)(l0[l0_i] & 0x0000fffffffff000ULL);
    if ((l1[l1_i] & 3ULL) != 3ULL) return;
    uint64_t *l2 = (uint64_t *)(l1[l1_i] & 0x0000fffffffff000ULL);
    int removed = 0;
    for (uint32_t k = 0; k < 16u; ++k) {
        removed |= (int)(l2[l2_base + k] & 1u);
        shadow_free_entry(l2, l2_base + k, 3u);
    }
    if (removed) finish_shadow_break();
}

static void shadow_unmap_64g(uint64_t l0_pa, uint64_t va_64g) {
    uint64_t *l0 = (uint64_t *)l0_pa;
    const uint64_t e = l0[(va_64g >> 39) & 0xffu];
    if ((e & 3ULL) != 3ULL) return;
    uint64_t *l1 = (uint64_t *)(e & 0x0000fffffffff000ULL);
    const uint32_t base = (uint32_t)((va_64g >> 30) & 0x1c0u);
    for (uint32_t k = 0; k < 64u; ++k)
        shadow_free_entry(l1, base + k, 2u);
}

static void shadow_map_4k_page(uint64_t l0_pa, uint64_t va_4k, uint64_t desc_4k) {
    uint32_t l0_i = (uint32_t)((va_4k >> 39) & 0xffu);
    uint32_t l1_i = (uint32_t)((va_4k >> 30) & 0x1ffu);
    uint32_t l2_i = (uint32_t)((va_4k >> 21) & 0x1ffu);
    uint32_t l3_i = (uint32_t)((va_4k >> 12) & 0x1ffu);
    uint64_t *l0 = (uint64_t *)l0_pa;
    uint64_t *l1 = shadow_get_or_alloc_table(l0, l0_i);
    uint64_t *l2 = shadow_get_or_alloc_table(l1, l1_i);
    /* If previously a 2 MiB block sat at l2[l2_i], split it into 512 * 4 KiB pages */
    if ((l2[l2_i] & 3ULL) == 1ULL) {
        uint64_t old_block = l2[l2_i];
        uint64_t blk_pa = old_block & 0x0000ffffffe00000ULL;
        uint64_t attrs = (old_block & ~0x0000ffffffe00fffULL) | (old_block & 0xffcULL) | 3ULL;
        uint64_t new_l3 = alloc_shadow_4k();
        uint64_t *l3p = (uint64_t *)new_l3;
        for (uint32_t m = 0; m < 512u; ++m)
            l3p[m] = (blk_pa + ((uint64_t)m << 12)) | attrs;
        l3p[l3_i] = desc_4k;
        // Finish all eight descriptors in each A53 cache line before cleaning it.
        for (uint32_t m = 0; m < 512u; m += 8u)
            dcache_clean_line(&l3p[m]);
        l2[l2_i] = 0;
        dcache_clean_line(&l2[l2_i]);
        finish_shadow_break();
        l2[l2_i] = new_l3 | 3ULL;
        dcache_clean_line(&l2[l2_i]);
        __asm__ volatile("dsb ish\nisb" ::: "memory");
        return;
    }
    uint64_t *l3 = shadow_get_or_alloc_table(l2, l2_i);
    l3[l3_i] = desc_4k;
    dcache_clean_line(&l3[l3_i]);
}

/* Convert guest 16 KiB leaf descriptor attributes to ARMv8.0 4 KiB leaf attributes.
 * Keep UXN (bit 54), PXN (bit 53), lower attrs [11:2] (nG, AF, SH, AP, NS, AttrIndx).
 * Strip Contiguous (bit 52) and upper software/IMPDEF bits [63:55].
 */
static inline uint64_t convert_leaf_attrs(uint64_t g_pte, uint64_t type_bits) {
    uint64_t upper = g_pte & ((1ULL << 54) | (1ULL << 53));
    uint64_t lower = g_pte & 0xffcULL;
    return upper | lower | type_bits;
}

/* Does this root still reach pt_pa as a table of this role at this VA? Reads the guest's own tables, which
 * cannot have changed unnoticed: they are write-protected for as long as they are linked. */
static int pt_linked(uint32_t slot, uint64_t pt_pa, uint8_t role, uint32_t va_hi36) {
    if (!g_roots[slot].valid) return 0;
    uint64_t pa = g_roots[slot].guest_pa;
    if (role == PT_L1) return pa == pt_pa;
    uint64_t e = ((const volatile uint64_t *)pa)[(role == PT_L2 ? va_hi36 : va_hi36 >> 11) & 0x7ffu];
    pa = e & 0x0000ffffffffc000ULL;
    if ((e & 3ULL) != 3ULL || !guest_table_in_ram(pa)) return 0;
    if (role == PT_L2) return pa == pt_pa;
    e = ((const volatile uint64_t *)pa)[va_hi36 & 0x7ffu];
    return (e & 3ULL) == 3ULL && (e & 0x0000ffffffffc000ULL) == pt_pa;
}

static int root_is_current(uint64_t guest_pa) {
    return guest_pa == (g_guest_ttbr0 & 0x0000ffffffffc000ULL) ||
           guest_pa == (g_guest_ttbr1 & 0x0000ffffffffc000ULL);
}

static void release_root(uint32_t slot) {
    uint64_t root = g_roots[slot].shadow_l0 | 3ULL;
    g_roots[slot].valid = 0;
    shadow_free_entry(&root, 0u, 0u);
}

/* Is the tracked page still a page table? Nothing tells us when the guest frees one, so look for a link to it.
 * Anything unlinked can be forgotten, because linking it again (or loading it into a TTBR) reads all of it.
 * The same goes for a root that no TTBR holds, so changing one drops its shadow; the next TTBR write rebuilds it. */
static int pt_is_live(uint64_t pt_pa) {
    volatile GuestPtMeta *m = &g_pt_meta[pt_pa >> 14];
    if (m->role == PT_L1) {
        if (root_is_current(pt_pa)) return 1;
        for (uint32_t i = 0; i < g_root_count; ++i) {
            if (g_roots[i].valid && g_roots[i].guest_pa == pt_pa) release_root(i);
        }
        return 0;
    }
    if (pt_linked(m->root_slot, pt_pa, m->role, m->va_hi36)) return 1;
    for (uint32_t i = 0; m->shared && i < g_root_count; ++i) {
        if (pt_linked(i, pt_pa, m->role, m->va_hi36)) {
            m->root_slot = (uint8_t)i;
            return 1;
        }
    }
    return 0;
}

/* About to write to a tracked page: if it is no longer a page table, stop tracking it. Returns 1 if so. */
static int release_if_dead(uint64_t pt_pa) {
    if (pt_is_live(pt_pa)) return 0;
    g_pt_meta[pt_pa >> 14].role = PT_NONE;
    s2_set_16k_ap(pt_pa, 3ULL);
    return 1;
}

static void register_guest_pt(uint64_t pt_pa, uint8_t role, uint8_t root_slot, uint32_t va_hi36) {
    /* Callers validate the table before both registration and traversal. */
    volatile GuestPtMeta *m = &g_pt_meta[pt_pa >> 14];
    const int tracked = m->role != PT_NONE;
    if (tracked && pt_is_live(pt_pa)) {
        if (m->role != role || m->va_hi36 != va_hi36) {
            bcm_screen_alert();
            uart_puts_raw("[SHADOW-MMU] PAGE TABLE LINKED AT TWO ADDRESSES! pa=");
            uart_hex_raw(pt_pa);
            uart_puts_raw("\n");
            for (;;)
                __asm__ volatile("wfe");
        }
        if (m->root_slot != root_slot) m->shared = 1;
        return;
    }
    m->role = role;
    m->root_slot = root_slot;
    m->shared = 0;
    m->va_hi36 = va_hi36;
    if (!tracked) s2_set_16k_ap(pt_pa, 1ULL); /* RO in Stage-2 */
}

static void sync_guest_l3_entry(uint8_t root_slot, uint64_t va_32m_base, uint32_t l3_idx, uint64_t g_pte) {
    uint64_t l0_pa = g_roots[root_slot].shadow_l0;
    uint64_t va_16k = va_32m_base | ((uint64_t)l3_idx << 14);
    if ((g_pte & 3ULL) == 3ULL) {
        uint64_t pa_base = g_pte & 0x0000ffffffffc000ULL;
        uint64_t attrs = convert_leaf_attrs(g_pte, 3ULL);
        for (uint32_t m = 0; m < 4u; ++m) {
            shadow_map_4k_page(l0_pa, va_16k + ((uint64_t)m << 12), (pa_base + ((uint64_t)m << 12)) | attrs);
        }
    } else {
        for (uint32_t m = 0; m < 4u; ++m) {
            uint64_t va_4k = va_16k + ((uint64_t)m << 12);
            uint32_t l0_i = (uint32_t)((va_4k >> 39) & 0xffu);
            uint32_t l1_i = (uint32_t)((va_4k >> 30) & 0x1ffu);
            uint32_t l2_i = (uint32_t)((va_4k >> 21) & 0x1ffu);
            uint32_t l3_i = (uint32_t)((va_4k >> 12) & 0x1ffu);
            uint64_t *l0 = (uint64_t *)l0_pa;
            if ((l0[l0_i] & 3ULL) != 3ULL) continue;
            uint64_t *l1 = (uint64_t *)(l0[l0_i] & 0x0000fffffffff000ULL);
            if ((l1[l1_i] & 3ULL) != 3ULL) continue;
            uint64_t *l2 = (uint64_t *)(l1[l1_i] & 0x0000fffffffff000ULL);
            if ((l2[l2_i] & 3ULL) != 3ULL) continue;
            uint64_t *l3 = (uint64_t *)(l2[l2_i] & 0x0000fffffffff000ULL);
            l3[l3_i] = 0ULL;
            dcache_clean_line(&l3[l3_i]);
        }
    }
}

static void sync_guest_l3_table(uint8_t root_slot, uint64_t l3_pa, uint64_t va_32m_base) {
    // The parent already removed the previous mapping. An out-of-RAM descriptor
    // leaves it unmapped, even if the low bits resemble a valid table.
    if (!guest_table_in_ram(l3_pa)) return;
    register_guest_pt(l3_pa, PT_L3, root_slot, (uint32_t)(va_32m_base >> 25));
    const volatile uint64_t *g_l3 = (const volatile uint64_t *)l3_pa;
    for (uint32_t i = 0; i < 2048u; ++i) {
        uint64_t pte = g_l3[i];
        if ((pte & 1ULL) == 0ULL) continue;
        sync_guest_l3_entry(root_slot, va_32m_base, i, pte);
    }
}

static void sync_guest_l2_entry(uint8_t root_slot, uint64_t va_64g_base, uint32_t l2_idx, uint64_t g_pte) {
    uint64_t l0_pa = g_roots[root_slot].shadow_l0;
    uint64_t va_32m = va_64g_base | ((uint64_t)l2_idx << 25);
    uint64_t kind = g_pte & 3ULL;
    shadow_unmap_32m(l0_pa, va_32m); /* the entry may have held another table or block */
    if (kind == 1ULL) {
        /* 32 MiB block -> 16 * 2 MiB hardware L2 blocks */
        uint64_t pa_base = g_pte & 0x0000fffffe000000ULL;
        uint64_t attrs = convert_leaf_attrs(g_pte, 1ULL);
        for (uint32_t k = 0; k < 16u; ++k) {
            shadow_map_2m_block(l0_pa, va_32m + ((uint64_t)k << 21), (pa_base + ((uint64_t)k << 21)) | attrs);
        }
    } else if (kind == 3ULL) {
        uint64_t l3_pa = g_pte & 0x0000ffffffffc000ULL;
        sync_guest_l3_table(root_slot, l3_pa, va_32m);
    }
}

static void sync_guest_l2_table(uint8_t root_slot, uint64_t l2_pa, uint64_t va_64g_base) {
    if (!guest_table_in_ram(l2_pa)) return;
    register_guest_pt(l2_pa, PT_L2, root_slot, (uint32_t)(va_64g_base >> 36));
    const volatile uint64_t *g_l2 = (const volatile uint64_t *)l2_pa;
    for (uint32_t i = 0; i < 2048u; ++i) {
        uint64_t pte = g_l2[i];
        if ((pte & 1ULL) == 0ULL) continue;
        sync_guest_l2_entry(root_slot, va_64g_base, i, pte);
    }
}

static void sync_guest_l1_entry(uint8_t root_slot, uint32_t l1_idx, uint64_t g_pte) {
    uint64_t va_64g = ((uint64_t)l1_idx << 36);
    shadow_unmap_64g(g_roots[root_slot].shadow_l0, va_64g);
    if ((g_pte & 3ULL) != 3ULL) return;
    uint64_t l2_pa = g_pte & 0x0000ffffffffc000ULL;
    sync_guest_l2_table(root_slot, l2_pa, va_64g);
}

static uint64_t shadow_root_for_guest(uint64_t guest_ttbr, uint8_t is_ttbr1) {
    uint64_t root_pa = guest_ttbr & 0x0000ffffffffc000ULL;
    if (!guest_table_in_ram(root_pa)) return 0ULL;

    for (uint32_t i = 0; i < g_root_count; ++i) {
        if (g_roots[i].valid && g_roots[i].guest_pa == root_pa && g_roots[i].is_ttbr1 == is_ttbr1) {
            return (guest_ttbr & 0xffff000000000000ULL) | g_roots[i].shadow_l0;
        }
    }

    uint32_t free_slot = 0;
    while (free_slot < g_root_count && g_roots[free_slot].valid)
        ++free_slot;
    if (free_slot >= MAX_SHADOW_ROOTS) {
        bcm_screen_alert();
        uart_puts_raw("[SHADOW-MMU] OUT OF SHADOW ROOTS!\n");
        for (;;)
            __asm__ volatile("wfe");
    }
    if (free_slot == g_root_count) ++g_root_count;
    uint8_t slot = (uint8_t)free_slot;
    uint64_t l0 = alloc_shadow_4k();
    dcache_clean_4k(l0);
    g_roots[slot].guest_pa = root_pa;
    g_roots[slot].shadow_l0 = l0;
    g_roots[slot].is_ttbr1 = is_ttbr1;
    g_roots[slot].valid = 1;

    register_guest_pt(root_pa, PT_L1, slot, 0u);
    const volatile uint64_t *g_l1 = (const volatile uint64_t *)root_pa;
    for (uint32_t i = 0; i < 2048u; ++i) {
        uint64_t pte = g_l1[i];
        if ((pte & 3ULL) == 3ULL) {
            sync_guest_l1_entry(slot, i, pte);
        }
    }
    __asm__ volatile("dsb ish\ntlbI vmalle1is\ndsb ish\nisb" ::: "memory");
    return (guest_ttbr & 0xffff000000000000ULL) | l0;
}

static uint64_t convert_tcr_to_4k(uint64_t g_tcr) {
    /* Replace TG0[15:14]=10 (16K) -> 00 (4K) and TG1[31:30]=01 (16K) -> 10 (4K).
     * Keep T0SZ, T1SZ, IPS, AS, TBI0/1, SH, ORGN, IRGN, A1, EPD0/1. Clear unsupported ARMv8.1+ upper bits.
     */
    uint64_t tcr = g_tcr & 0x0000007fffffffffULL;
    tcr &= ~((3ULL << 14) | (3ULL << 30));
    tcr |= (2ULL << 30); /* TG1 = 4 KiB */
    return tcr;
}

static uint64_t sanitize_sctlr(uint64_t g_sctlr) {
    /* Preserve ARMv8.0-A control bits; drop upper PAC/BTI bits [63:30] to avoid unknown behavior on A53. */
    return (g_sctlr & 0x3fffffffULL) | 0x30d00800ULL;
}

void shadow_mmu_init_cpu(void) {
    /* Enable EL2 1:1 cacheable identity MMU so EL2 and EL1 share coherent WB-cacheable L1/L2 D-caches. */
    uint64_t mair_el2 = 0x00000000000000ffULL; /* Attr0 = Normal WBWA, Attr1 = Device-nGnRnE */
    /* TCR_EL2: T0SZ=25 (39-bit = 512 GiB), IRGN0=WBWA, ORGN0=WBWA, SH0=IS, TG0=4K, PS=40-bit */
    uint64_t tcr_el2 =
        25ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (2ULL << 16) | (1ULL << 23) | (1ULL << 31);
    __asm__ volatile("msr mair_el2, %0\nmsr tcr_el2, %1\nmsr ttbr0_el2, %2\nisb" ::"r"(mair_el2),
                     "r"(tcr_el2), "r"(EL2_L1_PA)
                     : "memory");
    uint64_t sctlr_el2 = 0;
    __asm__ volatile("mrs %0, sctlr_el2" : "=r"(sctlr_el2));
    sctlr_el2 |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12); /* M | C | I */
    __asm__ volatile("dsb sy\ntlbI alle2\ndsb sy\nisb\nmsr sctlr_el2, %0\nisb" ::"r"(sctlr_el2) : "memory");

    /* Stage-2 VTCR_EL2 + VTTBR_EL2 */
    uint64_t vtcr =
        25ULL | (1ULL << 6) | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (2ULL << 16) | (1ULL << 31);
    __asm__ volatile(
        "msr vtcr_el2, %0\nmsr vttbr_el2, %1\ndsb sy\ntlbI vmalls12e1is\ndsb sy\nisb" ::"r"(vtcr),
        "r"(S2_L1_PA)
        : "memory");
}

void shadow_mmu_init(void) {
    /* 1. Zero PT metadata + build EL2 1:1 identity map covering [0 .. 2 GiB) */
    volatile uint64_t *meta = (volatile uint64_t *)PT_META_PA;
    for (uint32_t i = 0; i < (65536u * sizeof(GuestPtMeta)) / 8u; ++i)
        meta[i] = 0ULL;

    zero_4k(EL2_L1_PA);
    zero_4k(EL2_L2_PA);
    uint64_t *el2_l1 = (uint64_t *)EL2_L1_PA;
    uint64_t *el2_l2 = (uint64_t *)EL2_L2_PA;
    el2_l1[0] = EL2_L2_PA | 3ULL;
    /* 1..2 GiB (0x40000000..0x7FFFFFFF) as 1 GiB Device-nGnRnE block for ARM-local 0x40000000 */
    el2_l1[1] = 0x40000000ULL | (1ULL << 2) | (1ULL << 10) | 1ULL;
    for (uint32_t b = 0; b < 512u; ++b) {
        uint64_t pa = (uint64_t)b << 21;
        if (pa < PI3_ARM_IO_BASE) {
            /* Normal WBWA (AttrIndx=0), SH=IS (3<<8), AF=1 (1<<10) */
            el2_l2[b] = pa | (0ULL << 2) | (3ULL << 8) | (1ULL << 10) | 1ULL;
        } else {
            /* Device-nGnRnE (AttrIndx=1), AF=1 */
            el2_l2[b] = pa | (1ULL << 2) | (1ULL << 10) | 1ULL;
        }
    }

    /* 2. Build 4 KiB-granule Stage-2 identity map */
    zero_4k(S2_L1_PA);
    zero_4k(S2_L2_PA);
    zero_4k(S2_L2_MMIO);
    uint64_t *s2_l1 = (uint64_t *)S2_L1_PA;
    uint64_t *s2_l2 = (uint64_t *)S2_L2_PA;
    uint64_t *s2_l2_hi = (uint64_t *)S2_L2_MMIO;
    s2_l1[0] = S2_L2_PA | 3ULL;
    s2_l1[1] = S2_L2_MMIO | 3ULL;
    (void)s2_l2_hi;

    for (uint32_t b = 0; b < 512u; ++b) {
        uint64_t l3_page = S2_L3_BASE + ((uint64_t)b << 12);
        s2_l2[b] = l3_page | 3ULL;
        uint64_t *pt = (uint64_t *)l3_page;
        for (uint32_t p = 0; p < 512u; ++p) {
            uint64_t pa = ((uint64_t)b << 21) | ((uint64_t)p << 12);
            if (pa < SHADOW_POOL_PA) {
                pt[p] = 0ULL;
            } else if (pa < PI3_EL2_ARENA_END) {
                /* Shadow Stage-1 pool must be readable (S2AP=RO=1) by EL1 hardware PT walks */
                pt[p] = pa | (0xFULL << 2) | (1ULL << 6) | (3ULL << 8) | (1ULL << 10) | 3ULL;
            } else if (pa < PI3_ARM_IO_BASE) {
                pt[p] = pa | (0xFULL << 2) | (3ULL << 6) | (3ULL << 8) | (1ULL << 10) | 3ULL;
            } else if (pa == PI3_VGICD_IPA || pa == PI3_VGICC_IPA || pa == (PI3_VGICC_IPA + 0x1000ULL)) {
                pt[p] = 0ULL;
            } else {
                pt[p] = pa | (0ULL << 2) | (3ULL << 6) | (1ULL << 10) | 3ULL;
            }
        }
    }

    __asm__ volatile("dsb sy" ::: "memory");
    shadow_mmu_init_cpu();
}

void shadow_mmu_sync_active_roots(void) {
    if (g_guest_ttbr0) {
        g_shadow_ttbr0 = shadow_root_for_guest(g_guest_ttbr0, 0u);
        __asm__ volatile("msr ttbr0_el1, %0" ::"r"(g_shadow_ttbr0) : "memory");
    }
    if (g_guest_ttbr1) {
        g_shadow_ttbr1 = shadow_root_for_guest(g_guest_ttbr1, 1u);
        __asm__ volatile("msr ttbr1_el1, %0" ::"r"(g_shadow_ttbr1) : "memory");
    }
    __asm__ volatile("dsb ish\ntlbI vmalle1is\ndsb ish\nisb" ::: "memory");
}

void shadow_mmu_debug_walk_user(uint64_t va) {
    uint64_t g_l1_pa = g_guest_ttbr0 & 0x0000ffffffffc000ULL;
    uart_puts_raw("\n  [GWALK] g_ttbr0=");
    uart_hex_raw(g_guest_ttbr0);
    if (guest_table_in_ram(g_l1_pa)) {
        uint64_t ge1 = ((const volatile uint64_t *)g_l1_pa)[(va >> 36) & 0x7ffu];
        uart_puts_raw(" gL1=");
        uart_hex_raw(ge1);
        if ((ge1 & 3u) == 3u) {
            uint64_t gl2_pa = ge1 & 0x0000ffffffffc000ULL;
            if (!guest_table_in_ram(gl2_pa)) return;
            uint64_t ge2 = ((const volatile uint64_t *)gl2_pa)[(va >> 25) & 0x7ffu];
            uart_puts_raw(" gL2=");
            uart_hex_raw(ge2);
            if ((ge2 & 3u) == 3u) {
                uint64_t gl3_pa = ge2 & 0x0000ffffffffc000ULL;
                if (!guest_table_in_ram(gl3_pa)) return;
                uint64_t ge3 = ((const volatile uint64_t *)gl3_pa)[(va >> 14) & 0x7ffu];
                uart_puts_raw(" gL3=");
                uart_hex_raw(ge3);
                uart_puts_raw(" role3=");
                uart_hex_raw(g_pt_meta[gl3_pa >> 14].role);
                uint32_t nz = 0;
                for (uint32_t k = 0; k < 2048u; ++k) {
                    if (((const volatile uint64_t *)gl3_pa)[k]) nz++;
                }
                uart_puts_raw(" nz3=");
                uart_hex_raw(nz);
                for (uint32_t k = 0; k < 2048u; ++k) {
                    uint64_t v = ((const volatile uint64_t *)gl3_pa)[k];
                    if (v) {
                        uart_puts_raw("\n    first_gL3 idx=");
                        uart_hex_raw(k);
                        uart_puts_raw(" va=");
                        uart_hex_raw(((va >> 25) << 25) | ((uint64_t)k << 14));
                        uart_puts_raw(" pte=");
                        uart_hex_raw(v);
                        break;
                    }
                }
            }
        }
    }
}

int shadow_mmu_handle_sysreg(TrapFrame *tf, uint32_t iss) {
    uint32_t is_read = iss & 1u;
    uint32_t rt = (iss >> 5) & 31u;
    uint32_t op0 = (iss >> 20) & 3u;
    uint32_t op2 = (iss >> 17) & 7u;
    uint32_t op1 = (iss >> 14) & 7u;
    uint32_t crn = (iss >> 10) & 15u;
    uint32_t crm = (iss >> 1) & 15u;
    uint64_t val = (rt < 31u) ? tf->x[rt] : 0ULL;

    /* HCR_EL2.TID3: ID registers */
    if (is_read && op0 == 3u && op1 == 0u && crn == 0u) {
        uint64_t v = 0;
        if (crm == 7u && op2 == 0u) {
            /* ID_AA64MMFR0_EL1: TGran16 = 1 (bits 23:20) so XNU accepts 16K pages */
            v = 0x00101122ULL;
        } else if (crm == 4u && op2 == 0u) {
            __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(v));
        } else if (crm == 4u && op2 == 1u) {
            __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(v));
        } else if (crm == 6u && op2 == 0u) {
            __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(v));
        } else if (crm == 6u && op2 == 1u) {
            __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(v));
        } else if (crm == 7u && op2 == 1u) {
            __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(v));
        } else if (crm == 7u && op2 == 2u) {
            __asm__ volatile("mrs %0, id_aa64mmfr2_el1" : "=r"(v));
        }
        if (rt < 31u) tf->x[rt] = v;
        tf->elr += 4;
        return 1;
    }

    // TRVM traps reads of both translated and directly backed EL1 registers.
    if (is_read) {
        if (op0 != 3u || op1 != 0u) return 0;
        if (crn == 2u && crm == 0u && op2 <= 2u)
            val = op2 == 0u ? g_guest_ttbr0 : op2 == 1u ? g_guest_ttbr1 : g_guest_tcr;
        else if (crn == 1u && crm == 0u && op2 == 0u)
            val = g_guest_sctlr;
        else if (crn == 10u && crm == 2u && op2 == 0u)
            __asm__ volatile("mrs %0, mair_el1" : "=r"(val));
        else if (crn == 10u && crm == 3u && op2 == 0u)
            __asm__ volatile("mrs %0, amair_el1" : "=r"(val));
        else if (crn == 13u && crm == 0u && op2 == 1u)
            __asm__ volatile("mrs %0, contextidr_el1" : "=r"(val));
        else if (crn == 5u && crm == 1u && op2 == 0u)
            __asm__ volatile("mrs %0, afsr0_el1" : "=r"(val));
        else if (crn == 5u && crm == 1u && op2 == 1u)
            __asm__ volatile("mrs %0, afsr1_el1" : "=r"(val));
        else if (crn == 5u && crm == 2u && op2 == 0u)
            __asm__ volatile("mrs %0, esr_el1" : "=r"(val));
        else if (crn == 6u && crm == 0u && op2 == 0u)
            __asm__ volatile("mrs %0, far_el1" : "=r"(val));
        else
            return 0;
        if (rt < 31u) tf->x[rt] = val;
        tf->elr += 4;
        return 1;
    }

    /* HCR_EL2.TTLB: TLBI instructions (op0 == 1, crn == 8) */
    if (op0 == 1u && crn == 8u) {
        /* Execute full EL1 TLB invalidation on hardware (covers shadowed 4K entries cleanly) */
        __asm__ volatile("dsb ish\ntlbI vmalle1is\ndsb ish\nisb" ::: "memory");
        tf->elr += 4;
        return 1;
    }

    if (op0 == 3u && op1 == 0u) {
        /* TCR_EL1: crn=2, crm=0, op2=2 */
        if (crn == 2u && crm == 0u && op2 == 2u) {
            g_guest_tcr = val;
            uint64_t hw_tcr = convert_tcr_to_4k(val);
            __asm__ volatile("msr tcr_el1, %0\nisb" ::"r"(hw_tcr) : "memory");
            tf->elr += 4;
            return 1;
        }
        /* TTBR0_EL1: crn=2, crm=0, op2=0 */
        if (crn == 2u && crm == 0u && op2 == 0u) {
            g_guest_ttbr0 = val;
            if (g_guest_sctlr & 1ULL) {
                g_shadow_ttbr0 = shadow_root_for_guest(val, 0u);
                __asm__ volatile("msr ttbr0_el1, %0\nisb" ::"r"(g_shadow_ttbr0) : "memory");
            }
            tf->elr += 4;
            return 1;
        }
        /* TTBR1_EL1: crn=2, crm=0, op2=1 */
        if (crn == 2u && crm == 0u && op2 == 1u) {
            g_guest_ttbr1 = val;
            if (g_guest_sctlr & 1ULL) {
                g_shadow_ttbr1 = shadow_root_for_guest(val, 1u);
                __asm__ volatile("msr ttbr1_el1, %0\nisb" ::"r"(g_shadow_ttbr1) : "memory");
            }
            tf->elr += 4;
            return 1;
        }
        /* MAIR_EL1: crn=10, crm=2, op2=0 */
        if (crn == 10u && crm == 2u && op2 == 0u) {
            __asm__ volatile("msr mair_el1, %0\nisb" ::"r"(val) : "memory");
            tf->elr += 4;
            return 1;
        }
        /* SCTLR_EL1: crn=1, crm=0, op2=0 */
        if (crn == 1u && crm == 0u && op2 == 0u) {
            uint64_t was_on = g_guest_sctlr & 1ULL;
            g_guest_sctlr = val;
            if ((val & 1ULL) && !was_on) {
                shadow_mmu_sync_active_roots();
            }
            uint64_t hw_sctlr = sanitize_sctlr(val);
            __asm__ volatile("dsb ish\nmsr sctlr_el1, %0\nisb" ::"r"(hw_sctlr) : "memory");
            if ((val & 1ULL) != was_on) {
                /* HCR_EL2.DC is for the MMU-off phase only (see el2_setup_cpu) and overrides SCTLR_EL1.M. */
                uint64_t hcr = 0;
                __asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
                hcr = (val & 1ULL) ? hcr & ~(1ULL << 12) : hcr | (1ULL << 12);
                __asm__ volatile("msr hcr_el2, %0\nisb\ntlbi vmalle1is\ndsb ish\nisb" ::"r"(hcr) : "memory");
            }
            tf->elr += 4;
            return 1;
        }
        /* CONTEXTIDR_EL1 / AMAIR_EL1 / AFSR0/1_EL1 / ESR_EL1 */
        if (crn == 5u && crm == 2u && op2 == 0u) {
            __asm__ volatile("msr esr_el1, %0\nisb" ::"r"(val) : "memory");
            tf->elr += 4;
            return 1;
        }
        if (crn == 13u && crm == 0u && op2 == 1u) {
            __asm__ volatile("msr contextidr_el1, %0\nisb" ::"r"(val) : "memory");
            tf->elr += 4;
            return 1;
        }
        if (crn == 10u && crm == 3u && op2 == 0u)
            __asm__ volatile("msr amair_el1, %0" ::"r"(val) : "memory");
        else if (crn == 5u && crm == 1u && op2 == 0u)
            __asm__ volatile("msr afsr0_el1, %0" ::"r"(val) : "memory");
        else if (crn == 5u && crm == 1u && op2 == 1u)
            __asm__ volatile("msr afsr1_el1, %0" ::"r"(val) : "memory");
        else if (crn == 6u && crm == 0u && op2 == 0u)
            __asm__ volatile("msr far_el1, %0" ::"r"(val) : "memory");
        else
            return 0;
        __asm__ volatile("isb" ::: "memory");
        tf->elr += 4;
        return 1;
    }
    return 0;
}

static void sync_guest_pt_entry_at(uint64_t fault_pa) {
    const uint64_t pt_pa = fault_pa & ~0x3fffULL;
    GuestPtMeta meta = g_pt_meta[fault_pa >> 14];
    uint32_t pte_idx = (uint32_t)((fault_pa & 0x3fffULL) >> 3);
    uint64_t val = *(const volatile uint64_t *)(fault_pa & ~7ULL);
    if (meta.role == PT_NONE) return;

    /* Usually one root; a shared table is mirrored into every root that links it. */
    const int every = meta.shared || meta.role == PT_L1;
    for (uint32_t slot = every ? 0u : meta.root_slot; slot < (every ? g_root_count : meta.root_slot + 1u);
         ++slot) {
        if (!pt_linked(slot, pt_pa, meta.role, meta.va_hi36)) continue;
        if (meta.role == PT_L1)
            sync_guest_l1_entry((uint8_t)slot, pte_idx, val);
        else if (meta.role == PT_L2)
            sync_guest_l2_entry((uint8_t)slot, (uint64_t)meta.va_hi36 << 36, pte_idx, val);
        else
            sync_guest_l3_entry((uint8_t)slot, (uint64_t)meta.va_hi36 << 25, pte_idx, val);
    }

    if (meta.role != PT_L3 || every) {
        __asm__ volatile("dsb ish\ntlbi vmalle1is\ndsb ish\nisb" ::: "memory");
        return;
    }
    uint64_t va_16k = ((uint64_t)meta.va_hi36 << 25) | ((uint64_t)pte_idx << 14);
    if (g_roots[meta.root_slot].is_ttbr1) va_16k |= 0xffff800000000000ULL;
    __asm__ volatile("dsb ish" ::: "memory");
    for (uint32_t m = 0; m < 4u; ++m) {
        uint64_t v = ((va_16k + ((uint64_t)m << 12)) >> 12) & 0x00000fffffffffffULL;
        __asm__ volatile("tlbi vaae1is, %0" ::"r"(v) : "memory");
    }
    __asm__ volatile("dsb ish\nisb" ::: "memory");
}

void shadow_mmu_lse_hvc(TrapFrame *tf) {
    uint64_t ipa = tf->x[1];
    uint64_t meta = tf->x[2];
    uint32_t bytes = (uint32_t)(meta & 0xffu);
    uint32_t kind = (uint32_t)((meta >> 8) & 0xffu);
    uint32_t opc = (uint32_t)((meta >> 16) & 0xffu);
    tf->x[2] = guest_lse_valid(ipa, meta);
    if (!tf->x[2]) return;
    if (g_pt_meta[ipa >> 14].role != PT_NONE) (void)release_if_dead(ipa & ~0x3fffULL);
    if (kind == 2u) {
        uint64_t old0 = 0, old1 = 0;
        pi3_lse_casp_split((volatile void *)ipa, (volatile void *)ipa, bytes * 2u, bytes, tf->x[3], tf->x[4],
                           tf->x[5], tf->x[6], &old0, &old1);
        sync_guest_pt_entry_at(ipa);
        if (bytes == 8u) sync_guest_pt_entry_at(ipa + bytes);
        tf->x[0] = old0;
        tf->x[1] = old1;
        return;
    }
    uint64_t old_v =
        (kind == 0u)
            ? pi3_lse_cas_split((volatile void *)ipa, (volatile void *)ipa, bytes, bytes, tf->x[3], tf->x[4])
            : pi3_lse_rmw_split((volatile void *)ipa, (volatile void *)ipa, bytes, bytes, opc, tf->x[3]);
    sync_guest_pt_entry_at(ipa);
    tf->x[0] = old_v;
}

static uint32_t read_guest_el1_insn(uint64_t elr) {
    uint64_t par = 1;
    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(elr) : "memory");
    if (par & 1ULL) return 0u;
    uint64_t pc_ipa = (par & 0x0000fffffffff000ULL) | (elr & 0xfffULL);
    if (pc_ipa >= 0x40000000ULL) return 0u;
    return *(const volatile uint32_t *)pc_ipa;
}

int shadow_mmu_handle_s2_dabt(TrapFrame *tf, uint64_t esr, uint64_t far, uint64_t hpfar) {
    uint32_t dfsc = (uint32_t)(esr & 0x3fu);
    uint32_t wnr = (uint32_t)((esr >> 6) & 1u);
    uint64_t ipa = ((hpfar >> 4) << 12) | (far & 0xfffULL);

    /* Only handle Stage-2 permission fault on writes to tracked guest PT pages */
    if (!wnr || (dfsc >> 2) != 0x3u || ipa >= 0x40000000ULL) return 0;

    uint32_t meta_idx = (uint32_t)(ipa >> 14);
    if (g_pt_meta[meta_idx].role == PT_NONE || release_if_dead(ipa & ~0x3fffULL)) {
        s2_set_4k_ap(ipa & ~0xfffULL, 3ULL);
        if (g_step.active) tf->spsr |= 1ULL << 21; /* SPSR.SS = 1: the store being stepped has yet to run */
        return 1;
    }

    uint32_t isv = (uint32_t)((esr >> 24) & 1u);
    uint32_t sas = (uint32_t)((esr >> 22) & 3u);
    uint32_t srt = (uint32_t)((esr >> 16) & 31u);
    if (isv && sas == 3u && (ipa & 7ULL) == 0ULL) {
        uint64_t val = (srt < 31u) ? tf->x[srt] : 0ULL;
        *(volatile uint64_t *)ipa = val;
        sync_guest_pt_entry_at(ipa);
        tf->elr += 4;
        return 1;
    }

    uint32_t insn = read_guest_el1_insn(tf->elr);
    /* Fast path STLR Xt, [Xn|SP] (reports ISV=0 in ESR_EL2 on Cortex-A53) */
    if ((insn & 0xfffffc00u) == 0xc89ffc00u && (ipa & 7ULL) == 0ULL) {
        uint32_t rt = insn & 31u;
        uint64_t val = (rt < 31u) ? tf->x[rt] : 0ULL;
        __asm__ volatile("dmb ish" ::: "memory");
        *(volatile uint64_t *)ipa = val;
        sync_guest_pt_entry_at(ipa);
        tf->elr += 4;
        return 1;
    }

    /* Exclusive stores (STXR/STLXR/STXP/STLXP): ERET clears the exclusive monitor,
     * so failing cleanly lets lse_el1.c fall back to HVC 0x77770010 atomic in EL2. */
    if ((insn & 0x3fe07c00u) == 0x08007c00u || (insn & 0xbfe00000u) == 0x88200000u) {
        uint32_t ws = (insn >> 16) & 31u;
        if (ws < 31u) tf->x[ws] = 1ULL;
        tf->elr += 4;
        return 1;
    }

    /* Complex store (STP, post-index, DC ZVA): single-step one instruction at EL1 */
    if (g_step.active) {
        /* The stepped store went on into the next page and faulted there too. It is still being stepped, so the
         * debug registers already hold the step state; saving them now would leave stepping on for good. */
        if (g_step.faults >= 2u) return 0;
        g_step.fault_pa[g_step.faults++] = ipa;
        s2_set_4k_ap(ipa & ~0xfffULL, 3ULL);
        tf->spsr |= 1ULL << 21; /* SPSR.SS = 1 */
        return 1;
    }
    uint64_t mdcr = 0, mdscr = 0;
    __asm__ volatile("mrs %0, mdcr_el2" : "=r"(mdcr));
    __asm__ volatile("mrs %0, mdscr_el1" : "=r"(mdscr));
    g_step.active = 1;
    g_step.is_dczva = ((insn & 0xffffffe0u) == 0xd50b7420u) ? 1u : 0u;
    g_step.fault_pa[0] = ipa;
    g_step.faults = 1;
    g_step.saved_mdcr = mdcr;
    g_step.saved_mdscr = mdscr;
    g_step.saved_spsr_mask = tf->spsr & (0xfULL << 6);

    s2_set_4k_ap(ipa & ~0xfffULL, 3ULL);
    __asm__ volatile("msr mdcr_el2, %0" ::"r"(mdcr | (1ULL << 8)) : "memory");   /* TDE = 1 */
    __asm__ volatile("msr mdscr_el1, %0" ::"r"(mdscr | (1ULL << 0)) : "memory"); /* SS = 1 */
    tf->spsr |= (1ULL << 21) | (0xfULL << 6); /* SPSR.SS = 1, mask DAIF during step */
    return 1;
}

int shadow_mmu_handle_step(TrapFrame *tf) {
    if (!g_step.active) return 0;
    g_step.active = 0;
    __asm__ volatile("msr mdcr_el2, %0" ::"r"(g_step.saved_mdcr) : "memory");
    __asm__ volatile("msr mdscr_el1, %0" ::"r"(g_step.saved_mdscr) : "memory");
    tf->spsr = (tf->spsr & ~((1ULL << 21) | (0xfULL << 6))) | g_step.saved_spsr_mask;

    for (uint32_t k = 0; k < g_step.faults; ++k) {
        /* DC ZVA writes 64 bytes; the largest store pair, STP Qt1, Qt2, writes 32, or 5 entries if unaligned.
         * Syncing an entry that was not written changes nothing. */
        const uint64_t pa = g_step.is_dczva ? g_step.fault_pa[k] & ~63ULL : g_step.fault_pa[k] & ~7ULL;
        const uint32_t entries = g_step.is_dczva ? 8u : 5u;
        s2_set_4k_ap(pa & ~0xfffULL, 1ULL);
        for (uint32_t i = 0; i < entries && (pa & 0xfffULL) + i * 8ULL < 0x1000ULL; ++i)
            sync_guest_pt_entry_at(pa + i * 8ULL);
    }
    return 1;
}
