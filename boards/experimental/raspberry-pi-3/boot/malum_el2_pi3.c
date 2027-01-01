/* SPDX-License-Identifier: MIT */
/* BCM2837 (Raspberry Pi 3 / Cortex-A53) EL2 micro-hypervisor for macOS 27.2.1 vma2. */
#include <stdint.h>
#include "pi3_layout.h"
#include "shadow_mmu.h"
#include "vgic_bcm2837.h"
#include "bcm2837_hw.h"

#define HCR_VM (1ULL << 0)
#define HCR_IMO (1ULL << 4)
#define HCR_VI (1ULL << 7)
#define HCR_DC (1ULL << 12)
#define HCR_TID3 (1ULL << 18)
#define HCR_TSC (1ULL << 19)
#define HCR_TIDCP (1ULL << 20)
#define HCR_TTLB (1ULL << 25)
#define HCR_TVM (1ULL << 26)
#define HCR_TRVM (1ULL << 30)
#define HCR_RW (1ULL << 31)

static void uart_putc(char c) {
    volatile uint32_t *dr = (volatile uint32_t *)(PI3_UART0_PA + 0x00ULL);
    volatile uint32_t *fr = (volatile uint32_t *)(PI3_UART0_PA + 0x18ULL);
    while (*fr & (1u << 5)) {
    }
    *dr = (uint32_t)(unsigned char)c;
    bcm_screen_putc(c);
}

void uart_puts_raw(const char *s) {
    while (*s) {
        if (*s == '\n') uart_putc('\r');
        uart_putc(*s++);
    }
}

void uart_hex_raw(uint64_t v) {
    static const char h[] = "0123456789abcdef";
    uart_puts_raw("0x");
    for (int i = 60; i >= 0; i -= 4)
        uart_putc(h[(v >> i) & 0xf]);
}

static void el2_setup_cpu(uint64_t cpu_id) {
    uint64_t midr = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    uint64_t hcr = HCR_RW | HCR_VM | HCR_IMO | HCR_TVM | HCR_TRVM | HCR_TTLB | HCR_TID3 | HCR_TIDCP | HCR_TSC;
    /* Until the guest turns its MMU on, make its accesses cacheable. EL2 maps the same RAM cacheable, so it could
     * otherwise hold stale copies of the page tables the guest builds. shadow_mmu.c clears this. */
    hcr |= HCR_DC;
    __asm__ volatile("msr hcr_el2, %0" ::"r"(hcr));
    __asm__ volatile("msr cnthctl_el2, %0" ::"r"(3ULL));
    __asm__ volatile("msr cntvoff_el2, %0" ::"r"(0ULL));
    __asm__ volatile("msr cptr_el2, %0" ::"r"(0x33ffULL));
    /* Reset leaves these unknown, and the OS lock on: that would mask the software steps shadow_mmu.c relies on. */
    __asm__ volatile("mrs x9, pmcr_el0\nubfx x9, x9, #11, #5\nmsr mdcr_el2, x9" ::: "x9");
    __asm__ volatile("msr hstr_el2, xzr\nmsr mdscr_el1, xzr\nmsr oslar_el1, xzr");
    __asm__ volatile("msr vpidr_el2, %0" ::"r"(midr));
    __asm__ volatile("msr vmpidr_el2, %0" ::"r"(0x80000000ULL | cpu_id));
    __asm__ volatile("msr sctlr_el1, %0" ::"r"(0x30d00800ULL));
    __asm__ volatile("msr cpacr_el1, %0" ::"r"(3ULL << 20));
    __asm__ volatile("isb");
}

extern void enter_el1_kernel(uint64_t entry_pa, uint64_t x0_arg);

void el2_secondary_main(uint64_t cpu_id) {
    (void)cpu_id;
    for (;;)
        __asm__ volatile("wfe");
}

static uint32_t g_el0_logs = 0;
static uint32_t g_irq_logged = 0;
static uint32_t g_unknown_irq_logged = 0;

void el2_handle_irq(TrapFrame *tf) {
    uint32_t remaining = vgic_handle_phys_irq();
    uint32_t last_src = 0, unknown_count = 0, unknown_mask = 0;
    vgic_phys_irq_stats(&last_src, &unknown_count, &unknown_mask);
    if (!g_irq_logged && (last_src & (1u << 3))) {
        g_irq_logged = 1;
        uart_puts_raw("[PI3-IRQ] first virtual timer IRQ delivered via vGICv2\n");
    }
    uint32_t newly_seen = unknown_mask & ~g_unknown_irq_logged;
    if (newly_seen) {
        g_unknown_irq_logged |= newly_seen;
        uart_puts_raw("[PI3-IRQ] masked unexpected local IRQ src=");
        uart_hex_raw(last_src);
        uart_puts_raw(" mask=");
        uart_hex_raw(unknown_mask);
        uart_puts_raw(" count=");
        uart_hex_raw(unknown_count);
        uart_puts_raw("\n");
    }
    if (remaining) {
        bcm_screen_alert();
        uart_puts_raw("[PI3-IRQ] unmasked local IRQ stuck src=");
        uart_hex_raw(remaining);
        uart_puts_raw(" ELR=");
        uart_hex_raw(tf->elr);
        uart_puts_raw("\n");
        for (;;)
            __asm__ volatile("wfe");
    }
}

void el2_handle_unhandled(TrapFrame *tf) {
    uint64_t esr = 0, far = 0;
    __asm__ volatile("mrs %0, esr_el2" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el2" : "=r"(far));
    bcm_screen_alert();
    uart_puts_raw("[PI3-EL2 UNHANDLED] ESR=");
    uart_hex_raw(esr);
    uart_puts_raw(" ELR=");
    uart_hex_raw(tf->elr);
    uart_puts_raw(" FAR=");
    uart_hex_raw(far);
    uart_puts_raw("\n");
    for (;;)
        __asm__ volatile("wfe");
}

void el2_handle_sync(TrapFrame *tf) {
    uint64_t esr = 0, far = 0, hpfar = 0;
    __asm__ volatile("mrs %0, esr_el2" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el2" : "=r"(far));
    __asm__ volatile("mrs %0, hpfar_el2" : "=r"(hpfar));
    uint32_t ec = (uint32_t)((esr >> 26) & 0x3f);
    uint32_t iss = (uint32_t)(esr & 0x1ffffff);

    if (ec == 0x24u) {
        if (shadow_mmu_handle_s2_dabt(tf, esr, far, hpfar)) return;
        uint64_t ipa = ((hpfar >> 4) << 12) | (far & 0xfffULL);
        if (vgic_handle_mmio(tf, ipa, esr)) return;
        /* AppleVirtualPlatformARMPE probes hardcoded PV MMIO/string regs in [0x00400000..0x004FFFFF] (RAZ/WI). */
        if (ipa >= 0x00400000ULL && ipa < 0x00500000ULL) {
            uint32_t isv = (uint32_t)((esr >> 24) & 1u);
            uint32_t wnr = (uint32_t)((esr >> 6) & 1u);
            uint32_t srt = (uint32_t)((esr >> 16) & 31u);
            if (isv && !wnr && srt < 31u) tf->x[srt] = 0ULL;
            tf->elr += 4;
            return;
        }
    }

    if (ec == 0x32u) {
        if (shadow_mmu_handle_step(tf)) return;
    }

    if (ec == 0x16u || ec == 0x17u) {
        uint64_t fid = tf->x[0];
        if (fid == 0x77770010ULL) {
            shadow_mmu_lse_hvc(tf);
            if (ec == 0x17u) tf->elr += 4;
            return;
        }
        if ((fid & 0xffff0000ULL) == 0xc1000000ULL || fid == 0x77770007ULL || fid == 0x77770003ULL) {
            tf->x[0] = 0ULL;
            if (ec == 0x17u) tf->elr += 4;
            return;
        }
        if (fid == 0x77770001ULL || fid == 0x77770002ULL) {
            if (g_el0_logs < 8u) {
                g_el0_logs++;
                uart_puts_raw(fid == 0x77770001ULL ? "[PI3-EL0 UNHANDLED] pc=" : "[PI3-EL0 TIER1] pc=");
                uart_hex_raw(tf->x[1]);
                uart_puts_raw(" insn=");
                uart_hex_raw(tf->x[2]);
                uart_puts_raw(" arg=");
                uart_hex_raw(tf->x[3]);
                if (fid == 0x77770001ULL && g_el0_logs == 1u) {
                    uint64_t t0 = 0, tcr = 0, sctlr = 0;
                    __asm__ volatile("mrs %0, ttbr0_el1\nmrs %1, tcr_el1\nmrs %2, sctlr_el1"
                                     : "=r"(t0), "=r"(tcr), "=r"(sctlr));
                    uart_puts_raw(" ttbr0=");
                    uart_hex_raw(t0);
                    uart_puts_raw(" tcr=");
                    uart_hex_raw(tcr);
                    uart_puts_raw(" sctlr=");
                    uart_hex_raw(sctlr);
                    uint64_t va = tf->x[1];
                    uint64_t *pt = (uint64_t *)(t0 & 0x0000fffffffff000ULL);
                    uart_puts_raw("\n  [WALK] l0=");
                    uint64_t e0 = pt[(va >> 39) & 0xff];
                    uart_hex_raw(e0);
                    if ((e0 & 3) == 3) {
                        uint64_t e1 = ((uint64_t *)(e0 & 0x0000fffffffff000ULL))[(va >> 30) & 0x1ff];
                        uart_puts_raw(" l1=");
                        uart_hex_raw(e1);
                        if ((e1 & 3) == 3) {
                            uint64_t e2 = ((uint64_t *)(e1 & 0x0000fffffffff000ULL))[(va >> 21) & 0x1ff];
                            uart_puts_raw(" l2=");
                            uart_hex_raw(e2);
                            if ((e2 & 3) == 3) {
                                uint64_t e3 = ((uint64_t *)(e2 & 0x0000fffffffff000ULL))[(va >> 12) & 0x1ff];
                                uart_puts_raw(" l3=");
                                uart_hex_raw(e3);
                            }
                        }
                    }
                    uint64_t par_hw = 1, par_u = 1;
                    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1"
                                     : "=r"(par_hw)
                                     : "r"(va)
                                     : "memory");
                    __asm__ volatile("at s1e0r, %1\nisb\nmrs %0, par_el1" : "=r"(par_u) : "r"(va) : "memory");
                    uart_puts_raw(" s1e1r=");
                    uart_hex_raw(par_hw);
                    uart_puts_raw(" s1e0r=");
                    uart_hex_raw(par_u);
                    shadow_mmu_debug_walk_user(va);
                    uint64_t esr1 = 0, elr1 = 0, far1 = 0;
                    __asm__ volatile("mrs %0, esr_el1\nmrs %1, elr_el1\nmrs %2, far_el1"
                                     : "=r"(esr1), "=r"(elr1), "=r"(far1));
                    uart_puts_raw("\n  [EL1] esr=");
                    uart_hex_raw(esr1);
                    uart_puts_raw(" elr=");
                    uart_hex_raw(elr1);
                    uart_puts_raw(" far=");
                    uart_hex_raw(far1);
                }
                uart_puts_raw("\n");
            }
            tf->x[0] = 0ULL;
            if (ec == 0x17u) tf->elr += 4;
            return;
        }
        if (fid == 0x84000000ULL) {
            tf->x[0] = 0x00010001ULL;
        } else if (fid == 0x84000008ULL || fid == 0x84000009ULL) {
            bcm_screen_alert();
            uart_puts_raw(fid == 0x84000008ULL ? "\n[PI3-EL2] PSCI SYSTEM_OFF\n"
                                               : "\n[PI3-EL2] PSCI SYSTEM_RESET\n");
            for (;;)
                __asm__ volatile("wfe");
        } else {
            if (fid != 0x8300ff01ULL) {
                uart_puts_raw("[PI3-EL2 HVC/SMC] fid=");
                uart_hex_raw(fid);
                uart_puts_raw(" @ ");
                uart_hex_raw(tf->elr);
                uart_puts_raw("\n");
            }
            tf->x[0] = (uint64_t)-1LL;
        }
        if (ec == 0x17u) tf->elr += 4;
        return;
    }

    if (ec == 0x18u && shadow_mmu_handle_sysreg(tf, iss)) return;

    bcm_screen_alert();
    uart_puts_raw("\n[PI3-EL2 SYNC] EC=");
    uart_hex_raw(ec);
    uart_puts_raw(" ESR=");
    uart_hex_raw(esr);
    uart_puts_raw(" ELR=");
    uart_hex_raw(tf->elr);
    uart_puts_raw(" FAR=");
    uart_hex_raw(far);
    uart_puts_raw(" HPFAR=");
    uart_hex_raw(hpfar);
    uart_puts_raw("\n");
    for (;;)
        __asm__ volatile("wfe");
}

void el2_main(void) {
    bcm_uart_init();
    bcm_screen_init();
    uart_puts_raw("\nMALUM " PI3_COMMIT " BOARD ");
    uint32_t revision = bcm_board_revision();
    if (revision)
        uart_hex_raw(revision);
    else
        uart_puts_raw("UNAVAILABLE");
    uart_puts_raw("\n");
#ifdef MALUM_PI3_SD
    bcm_led_blink(3u, 150u); /* our code is running */
#endif
    const uint64_t mem_end = bcm_arm_mem_end();
    uart_puts_raw("\n============================================================\n");
    uart_puts_raw("[PI3-M27-EL2] BCM2837 Cortex-A53 EL2 + Shadow MMU\n");
    uint64_t midr = 0, revidr = 0, mmfr0 = 0, cntfrq = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, revidr_el1" : "=r"(revidr));
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    uart_puts_raw("[PI3-M27-EL2] MIDR=");
    uart_hex_raw(midr);
    uart_puts_raw(" REVIDR=");
    uart_hex_raw(revidr);
    uart_puts_raw("\n[PI3-M27-EL2] MMFR0=");
    uart_hex_raw(mmfr0);
    uart_puts_raw(" CNTFRQ=");
    uart_hex_raw(cntfrq);
    uart_puts_raw("\n[PI3-M27-EL2] RAM_END=");
    uart_hex_raw(mem_end);
    uart_puts_raw("\n");
    bcm_hardware_test(mem_end);
#ifdef MALUM_PI3_SD
    if (mem_end != 0ULL && mem_end < PI3_MEM_TOP) {
        uart_puts_raw(
            "[PI3-SD] Not enough RAM: this needs a 1 GB Pi 3 with gpu_mem=16 in config.txt. Stopped.\n");
        for (;;)
            __asm__ volatile("wfe");
    }
#endif

    shadow_mmu_init();
    bcm_check_payload();
    vgic_init();
    el2_setup_cpu(0);
    uart_puts_raw("[PI3-M27-EL2] Shadow MMU + coherent EL2 MMU active; entering vma2 EL1 @ ");
    uart_hex_raw(PI3_KC_ENTRY_PA);
    uart_puts_raw(" boot_args=");
    uart_hex_raw(PI3_BA_PA);
    uart_puts_raw("\n");
    uart_puts_raw("============================================================\n");

    bcm_screen_to_guest();
    enter_el1_kernel(PI3_KC_ENTRY_PA, PI3_BA_PA);
}
