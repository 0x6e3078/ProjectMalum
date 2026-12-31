/* SPDX-License-Identifier: MIT */
/* Software GICv2 virtualizer & BCM2837 ARM-local timer IRQ bridge for Raspberry Pi 3 EL2. */
#include "vgic_bcm2837.h"
#include "pi3_layout.h"

#define VGIC_NUM_IRQS 128u
#define VGIC_NUM_WORDS (VGIC_NUM_IRQS / 32u)
// Guest-visible software IDs from Pumila 66de8f0, not BCM2837 register reads.
#define VIRTUAL_GICD_IIDR 0x0102043bu
#define VIRTUAL_GICC_IIDR 0x0102143bu
#define HCR_VI (1ULL << 7)

#define ARM_LOCAL_TIMER_CTRL(cpu) (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0x40ULL + 4ULL * (cpu)))
#define ARM_LOCAL_IRQ_SRC(cpu) (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0x60ULL + 4ULL * (cpu)))
#define BCM_TIMER_CNTVIRQ_BIT (1u << 3)
#define PPI_VTIMER_ID 27u

static struct {
    uint32_t gicd_ctlr;
    uint32_t igroupr[VGIC_NUM_WORDS];
    uint32_t isenabler[VGIC_NUM_WORDS];
    uint32_t ispendr[VGIC_NUM_WORDS];
    uint32_t isactiver[VGIC_NUM_WORDS];
    uint8_t ipriorityr[VGIC_NUM_IRQS];
    uint8_t itargetsr[VGIC_NUM_IRQS];
    uint32_t icfgr[8];
    uint32_t gicc_ctlr;
    uint32_t gicc_pmr;
    uint32_t gicc_bpr;
} g_vgic;

static uint32_t highest_pending_irq(void) {
    if ((g_vgic.gicd_ctlr & 3u) == 0u || (g_vgic.gicc_ctlr & 3u) == 0u) {
        return 1023u;
    }
    uint32_t best_id = 1023u;
    uint32_t best_prio = g_vgic.gicc_pmr & 0xffu;
    for (uint32_t w = 0; w < VGIC_NUM_WORDS; ++w) {
        uint32_t ready = g_vgic.ispendr[w] & g_vgic.isenabler[w] & ~g_vgic.isactiver[w];
        while (ready != 0u) {
            uint32_t bit = (uint32_t)__builtin_ctz(ready);
            ready &= ~(1u << bit);
            uint32_t id = w * 32u + bit;
            uint32_t prio = g_vgic.ipriorityr[id];
            if (prio < best_prio || (prio == best_prio && id < best_id)) {
                best_id = id;
                best_prio = prio;
            }
        }
    }
    return best_id;
}

void vgic_sync_hcr_vi(void) {
    uint64_t hcr = 0;
    __asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
    if (highest_pending_irq() < 1020u) {
        hcr |= HCR_VI;
    } else {
        hcr &= ~HCR_VI;
    }
    __asm__ volatile("msr hcr_el2, %0\nisb" ::"r"(hcr) : "memory");
}

void vgic_init(void) {
    for (uint32_t i = 0; i < VGIC_NUM_WORDS; ++i) {
        g_vgic.igroupr[i] = 0xffffffffu;
        g_vgic.isenabler[i] = (i == 0u) ? 0x0000ffffu : 0u; /* SGIs enabled */
        g_vgic.ispendr[i] = 0u;
        g_vgic.isactiver[i] = 0u;
    }
    for (uint32_t i = 0; i < VGIC_NUM_IRQS; ++i) {
        g_vgic.ipriorityr[i] = 0u;
        g_vgic.itargetsr[i] = 1u;
    }
    for (uint32_t i = 0; i < 8u; ++i)
        g_vgic.icfgr[i] = 0u;
    g_vgic.gicd_ctlr = 0u;
    g_vgic.gicc_ctlr = 0u;
    g_vgic.gicc_pmr = 0xffu;
    g_vgic.gicc_bpr = 3u;
    ARM_LOCAL_TIMER_CTRL(0) = 0u;
    __asm__ volatile("dsb sy\nisb" ::: "memory");
}

void vgic_handle_phys_irq(void) {
    uint32_t src = ARM_LOCAL_IRQ_SRC(0);
    if (src & BCM_TIMER_CNTVIRQ_BIT) {
        /* Mask physical CNTVIRQ until XNU EOIs PPI 27 to prevent EL2 IRQ storm on level-high CNTV. */
        ARM_LOCAL_TIMER_CTRL(0) &= ~BCM_TIMER_CNTVIRQ_BIT;
        __asm__ volatile("dsb sy\nisb" ::: "memory");
        g_vgic.ispendr[0] |= (1u << PPI_VTIMER_ID);
    }
    vgic_sync_hcr_vi();
}

static uint32_t vgic_read_word(uint64_t ipa) {
    if (ipa >= PI3_VGICD_IPA && ipa < PI3_VGICD_IPA + 0x1000ULL) {
        uint32_t off = (uint32_t)(ipa - PI3_VGICD_IPA);
        uint32_t w = (off & 0x7fu) >> 2;
        if (off == 0x000u) return g_vgic.gicd_ctlr;
        if (off == 0x004u) return ((PI3_MAX_CPUS - 1u) << 5) | 3u;
        if (off == 0x008u) return VIRTUAL_GICD_IIDR;
        if (off >= 0x080u && off < 0x090u) return g_vgic.igroupr[w];
        if (off >= 0x100u && off < 0x110u) return g_vgic.isenabler[w];
        if (off >= 0x180u && off < 0x190u) return g_vgic.isenabler[w];
        if (off >= 0x200u && off < 0x210u) return g_vgic.ispendr[w];
        if (off >= 0x280u && off < 0x290u) return g_vgic.ispendr[w];
        if (off >= 0x300u && off < 0x310u) return g_vgic.isactiver[w];
        if (off >= 0x380u && off < 0x390u) return g_vgic.isactiver[w];
        if (off >= 0x400u && off < 0x480u) {
            uint32_t b = (off - 0x400u) & ~3u;
            return (uint32_t)g_vgic.ipriorityr[b] | ((uint32_t)g_vgic.ipriorityr[b + 1u] << 8) |
                   ((uint32_t)g_vgic.ipriorityr[b + 2u] << 16) | ((uint32_t)g_vgic.ipriorityr[b + 3u] << 24);
        }
        if (off >= 0x800u && off < 0x880u) {
            uint32_t b = (off - 0x800u) & ~3u;
            return (uint32_t)g_vgic.itargetsr[b] | ((uint32_t)g_vgic.itargetsr[b + 1u] << 8) |
                   ((uint32_t)g_vgic.itargetsr[b + 2u] << 16) | ((uint32_t)g_vgic.itargetsr[b + 3u] << 24);
        }
        if (off >= 0xC00u && off < 0xC20u) return g_vgic.icfgr[(off - 0xC00u) >> 2];
        if (off >= 0xF10u && off < 0xF20u) return g_vgic.ispendr[0] & 0xffffu;
        if (off >= 0xF20u && off < 0xF30u) return g_vgic.ispendr[0] & 0xffffu;
        return 0u;
    }

    uint32_t off = (uint32_t)(ipa - PI3_VGICC_IPA);
    if (off == 0x000u) return g_vgic.gicc_ctlr;
    if (off == 0x004u) return g_vgic.gicc_pmr;
    if (off == 0x008u) return g_vgic.gicc_bpr;
    if (off == 0x00cu) {
        uint32_t id = highest_pending_irq();
        if (id < 1020u) {
            uint32_t w = id >> 5;
            uint32_t mask = 1u << (id & 31u);
            g_vgic.ispendr[w] &= ~mask;
            g_vgic.isactiver[w] |= mask;
            vgic_sync_hcr_vi();
        }
        return id;
    }
    if (off == 0x018u) return highest_pending_irq();
    if (off == 0x0fcu) return VIRTUAL_GICC_IIDR;
    return 0u;
}

static void vgic_write_val(uint64_t ipa, uint32_t val, uint32_t sas) {
    if (ipa >= PI3_VGICD_IPA && ipa < PI3_VGICD_IPA + 0x1000ULL) {
        uint32_t off = (uint32_t)(ipa - PI3_VGICD_IPA);
        uint32_t bytes = 1u << sas;
        if (off >= 0x400u && off < 0x480u) {
            uint32_t base = off - 0x400u;
            for (uint32_t i = 0; i < bytes && base + i < VGIC_NUM_IRQS; ++i) {
                g_vgic.ipriorityr[base + i] = (uint8_t)(val >> (8u * i));
            }
            vgic_sync_hcr_vi();
            return;
        }
        if (off >= 0x800u && off < 0x880u) {
            uint32_t base = off - 0x800u;
            for (uint32_t i = 0; i < bytes && base + i < VGIC_NUM_IRQS; ++i) {
                if (base + i >= 32u) g_vgic.itargetsr[base + i] = (uint8_t)(val >> (8u * i));
            }
            return;
        }
        if (off >= 0xF20u && off < 0xF30u && sas == 0u) {
            uint32_t sgi = off - 0xF20u;
            if (val != 0u) g_vgic.ispendr[0] |= (1u << sgi);
            vgic_sync_hcr_vi();
            return;
        }
        uint32_t w = (off & 0x7fu) >> 2;
        if (off == 0x000u) {
            g_vgic.gicd_ctlr = val & 3u;
        } else if (off >= 0x080u && off < 0x090u) {
            g_vgic.igroupr[w] = val;
        } else if (off >= 0x100u && off < 0x110u) {
            g_vgic.isenabler[w] |= val;
            if (w == 0u && (val & (1u << PPI_VTIMER_ID))) {
                ARM_LOCAL_TIMER_CTRL(0) |= BCM_TIMER_CNTVIRQ_BIT;
                __asm__ volatile("dsb sy\nisb" ::: "memory");
            }
        } else if (off >= 0x180u && off < 0x190u) {
            g_vgic.isenabler[w] &= ~(val & ((w == 0u) ? ~0xffffu : ~0u));
            if (w == 0u && (val & (1u << PPI_VTIMER_ID))) {
                ARM_LOCAL_TIMER_CTRL(0) &= ~BCM_TIMER_CNTVIRQ_BIT;
                __asm__ volatile("dsb sy\nisb" ::: "memory");
            }
        } else if (off >= 0x200u && off < 0x210u) {
            g_vgic.ispendr[w] |= val;
        } else if (off >= 0x280u && off < 0x290u) {
            g_vgic.ispendr[w] &= ~val;
        } else if (off >= 0x300u && off < 0x310u) {
            g_vgic.isactiver[w] |= val;
        } else if (off >= 0x380u && off < 0x390u) {
            g_vgic.isactiver[w] &= ~val;
        } else if (off >= 0xC00u && off < 0xC20u) {
            g_vgic.icfgr[(off - 0xC00u) >> 2] = val;
        } else if (off == 0xF00u) {
            uint32_t filter = (val >> 24) & 3u;
            uint32_t target = (val >> 16) & 0xffu;
            if (filter != 0u || (target & 1u) != 0u) {
                g_vgic.ispendr[0] |= (1u << (val & 15u));
            }
        } else if (off >= 0xF10u && off < 0xF20u) {
            uint32_t base_sgi = off - 0xF10u;
            for (uint32_t i = 0; i < 4u; ++i) {
                if ((val >> (8u * i)) & 0xffu) g_vgic.ispendr[0] &= ~(1u << (base_sgi + i));
            }
        } else if (off >= 0xF20u && off < 0xF30u) {
            uint32_t base_sgi = off - 0xF20u;
            for (uint32_t i = 0; i < 4u; ++i) {
                if ((val >> (8u * i)) & 0xffu) g_vgic.ispendr[0] |= (1u << (base_sgi + i));
            }
        }
        vgic_sync_hcr_vi();
        return;
    }

    uint32_t off = (uint32_t)(ipa - PI3_VGICC_IPA);
    if (off == 0x000u) {
        g_vgic.gicc_ctlr = val & 0x7ffu;
    } else if (off == 0x004u) {
        g_vgic.gicc_pmr = val & 0xffu;
    } else if (off == 0x008u) {
        g_vgic.gicc_bpr = val & 7u;
    } else if (off == 0x010u || off == 0x1000u) {
        uint32_t id = val & 0x3ffu;
        if (id < VGIC_NUM_IRQS) {
            g_vgic.isactiver[id >> 5] &= ~(1u << (id & 31u));
            if (id == PPI_VTIMER_ID && (g_vgic.isenabler[0] & (1u << PPI_VTIMER_ID))) {
                ARM_LOCAL_TIMER_CTRL(0) |= BCM_TIMER_CNTVIRQ_BIT;
                __asm__ volatile("dsb sy\nisb" ::: "memory");
            }
        }
    }
    vgic_sync_hcr_vi();
}

int vgic_handle_mmio(TrapFrame *tf, uint64_t ipa, uint64_t esr) {
    if (ipa < PI3_VGICD_IPA || ipa >= PI3_VGICC_IPA + 0x2000ULL) return 0;
    uint32_t isv = (uint32_t)((esr >> 24) & 1u);
    uint32_t sas = (uint32_t)((esr >> 22) & 3u);
    uint32_t wnr = (uint32_t)((esr >> 6) & 1u);
    uint32_t srt = (uint32_t)((esr >> 16) & 31u);
    if (!isv) {
        tf->elr += 4;
        return 1;
    }
    if (wnr) {
        uint32_t val = (srt < 31u) ? (uint32_t)tf->x[srt] : 0u;
        vgic_write_val(ipa, val, sas);
    } else {
        uint32_t v = vgic_read_word(ipa & ~3ULL);
        uint32_t shift = (uint32_t)(ipa & 3ULL) * 8u;
        v >>= shift;
        if (sas == 0u)
            v &= 0xffu;
        else if (sas == 1u)
            v &= 0xffffu;
        if (srt < 31u) tf->x[srt] = (uint64_t)v;
    }
    tf->elr += 4;
    return 1;
}
