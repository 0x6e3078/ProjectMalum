/* SPDX-License-Identifier: MIT */
#ifndef MALUM_PI3_VGIC_BCM2837_H
#define MALUM_PI3_VGIC_BCM2837_H

#include <stdint.h>
#include "shadow_mmu.h"

void vgic_init(void);
int vgic_handle_mmio(TrapFrame *tf, uint64_t ipa, uint64_t esr);
// Return only unexpected sources still asserted after an attempt to mask them.
uint32_t vgic_handle_phys_irq(void);
void vgic_phys_irq_stats(uint32_t *last_src, uint32_t *unknown_count, uint32_t *unknown_mask);
void vgic_sync_hcr_vi(void);

#endif
