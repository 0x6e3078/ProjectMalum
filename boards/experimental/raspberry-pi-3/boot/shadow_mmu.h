/* SPDX-License-Identifier: MIT */
#ifndef MALUM_PI3_SHADOW_MMU_H
#define MALUM_PI3_SHADOW_MMU_H

#include <stdint.h>
#include "pi3_layout.h"

// EL2 reads the complete guest table through its identity mapping. Exclude
// private EL2 memory below the guest and the panic, video and MMIO regions.
static inline int guest_table_in_ram(uint64_t pa) {
    return !(pa & 0x3fffULL) && pa >= PI3_PHYS_BASE && pa <= PI3_PANIC_PA - 0x4000ULL;
}

// The EL1 fallback translates only the first byte. Natural alignment keeps
// the whole operation in one translated 4 KiB page, including both CASP words.
static inline int guest_lse_valid(uint64_t ipa, uint64_t meta) {
    uint32_t bytes = meta & 0xffu;
    uint32_t kind = (meta >> 8) & 0xffu;
    uint64_t opc = meta >> 16;
    if (!bytes || bytes > 8u || (bytes & (bytes - 1u))) return 0;
    if (kind > 2u || opc > (kind == 1u ? 8u : 0u)) return 0;
    if (kind == 2u && bytes < 4u) return 0;
    uint32_t width = kind == 2u ? 2u * bytes : bytes;
    return ipa >= PI3_PHYS_BASE && ipa <= PI3_PANIC_PA - width && !(ipa & (width - 1u));
}

typedef struct {
    uint64_t x[31];
    uint64_t elr;
    uint64_t spsr;
} TrapFrame;

/* Initialize EL2 1:1 cacheable MMU, Stage-2 4 KiB identity map, and Shadow MMU arena. */
void shadow_mmu_init(void);

/* Enable per-CPU EL2 MMU + Stage-2 on secondary cores (future SMP). */
void shadow_mmu_init_cpu(void);

/* Intercept EL1 MSR/MRS sysregs & TLBI operations (EC=0x18). Returns 1 if handled. */
int shadow_mmu_handle_sysreg(TrapFrame *tf, uint32_t iss);

/* Handle Stage-2 Data Abort on write-protected guest 16 KiB page tables (EC=0x24). Returns 1 if handled. */
int shadow_mmu_handle_s2_dabt(TrapFrame *tf, uint64_t esr, uint64_t far, uint64_t hpfar);

/* Handle EL1 Software Step completion after single-stepping a complex PT write (EC=0x32). Returns 1 if handled. */
int shadow_mmu_handle_step(TrapFrame *tf);

/* Re-apply Stage-2 RO protection cleanly when syncing or auditing. */
void shadow_mmu_sync_active_roots(void);

/* HVC 0x77770010: x1 is the guest IPA, x2 holds byte width, kind and op in successive bytes.
 * Return x2=1 with the old value in x0 (and x1 for CASP), or x2=0 to forward to XNU. */
void shadow_mmu_lse_hvc(TrapFrame *tf);

/* Debug dump guest 16K + shadow 4K walk for a TTBR0 user VA. */
void shadow_mmu_debug_walk_user(uint64_t va);

#endif
