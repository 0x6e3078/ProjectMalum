/* vma2_el2.c — 4-Core SMP EL2 Micro-Hypervisor for macOS 27.2.1 (26B131) vma2 on Cortex-A76
 *
 * Design invariants:
 *   - HCR_EL2.VM = 0 ALWAYS (zero Stage-2 overhead; native EL1 16 KiB hardware MMU).
 *   - On BCM2712 (TARGET_PI5), GIC-400 occasionally stops asserting physical nIRQ after early
 *     boot even while PPI 27 (ARM Virtual Timer) or an SGI is pending in GICC_HPPIR.
 *     We trap EL1 WFI (HCR_EL2.TWI; WFE is not trapped) per-CPU and, when EL1 IRQs are unmasked and
 *     ISR_EL1.I == 0 with a real pending PPI 27 or SGI in GIC-400, pulse HCR_EL2.IMO|VI
 *     so EL1 enters its native sleh_irq handler. EL1 clears IMO|VI via HVC 0x77770007 on
 *     sleh_irq entry (or EL2 clears it immediately if a physical IRQ arrives first).
 */
#include <stdint.h>

#ifdef TARGET_PI5
#ifndef MALUM_UART_BASE
#define MALUM_UART_BASE 0x1c00030000ULL /* RP1 UART0; malum_pack.py --console */
#endif
#define UART_BASE MALUM_UART_BASE
#define GICD_BASE 0x107fff9000ULL
#define GICC_BASE 0x107fffa000ULL
#define MAX_CPUS 4
#define EL2_DRAM_HI_BOUND 0x200000000ULL
#elif defined(TARGET_RK3588)
#include "rk3588_topology.h"
#ifndef MALUM_UART_BASE
#define MALUM_UART_BASE 0xfeb50000ULL /* RK3588 UART2 (DW-8250, 1.5 Mbaud) */
#endif
#ifndef MALUM_BOOT_MPIDR
#define MALUM_BOOT_MPIDR 0x000ULL
#endif
#ifndef MALUM_ALLOWED_MPIDR_MASK
#define MALUM_ALLOWED_MPIDR_MASK 0x01u /* Default: cpu_l0 (0x000) only */
#endif
#define UART_BASE MALUM_UART_BASE
#define GICD_BASE 0xfe600000ULL
#define GICR_BASE 0xfe680000ULL
#define MAX_CPUS RK3588_MAX_CPUS
#ifndef EL2_DRAM_LO_BOUND
#define EL2_DRAM_LO_BOUND 0x40000000ULL
#endif
#ifndef EL2_DRAM_HI_BOUND
#define EL2_DRAM_HI_BOUND 0xec000000ULL
#endif
#else
#define UART_BASE 0x09000000ULL
#define MAX_CPUS 4
#endif

#ifndef EL2_DRAM_LO_BOUND
#define EL2_DRAM_LO_BOUND 0x40000000ULL
#endif
#ifndef MALUM_KC_PA
#define MALUM_KC_PA 0x43004000ULL
#endif
#ifndef MALUM_BA_PA
#define MALUM_BA_PA 0x48280000ULL
#endif

#define KERNEL_ENTRY_PA (MALUM_KC_PA + (0x09ed0480ULL - 0x07004000ULL))
#define BOOT_ARGS_PA    MALUM_BA_PA
#define RAMDISK_PA 0x48400000ULL       /* malum_pack.py RD_PA */
#define RAMDISK_STAGE_PA 0x08000000ULL /* malum_pack.py INITRD_STAGE_PA */

#define HCR_IMO   (1ULL << 4)
#define HCR_VI    (1ULL << 7)
#define HCR_TWI   (1ULL << 13)
#define HCR_TWE   (1ULL << 14)
#define HCR_TSC   (1ULL << 19)
#define HCR_TIDCP (1ULL << 20)
#define HCR_RW    (1ULL << 31)

#define RAVYN_HVC_EL0_UNHANDLED   0x77770001ULL
#define RAVYN_HVC_EL0_TIER1       0x77770002ULL
#define RAVYN_HVC_BREADCRUMB      0x77770003ULL
#define RAVYN_HVC_TIMER_RELAY_ACK 0x77770007ULL

static volatile uint64_t g_cpu_entry[MAX_CPUS];
static volatile uint64_t g_cpu_ctx[MAX_CPUS];
static volatile uint64_t g_relay_hcr[MAX_CPUS];
static volatile uint32_t g_relay_active[MAX_CPUS];
static volatile uint64_t g_relay_pulses[MAX_CPUS];

static inline void uart_putc(char c) {
#ifdef MALUM_UART_DW8250
    volatile uint32_t *thr = (volatile uint32_t *)(UART_BASE + 0x00);
    volatile uint32_t *lsr = (volatile uint32_t *)(UART_BASE + 0x14);
    while ((*lsr & (1u << 5)) == 0u) {
    } /* LSR.THRE */
    *thr = (uint32_t)(unsigned char)c;
#else
    volatile uint32_t *dr = (volatile uint32_t *)(UART_BASE + 0x00);
    volatile uint32_t *fr = (volatile uint32_t *)(UART_BASE + 0x18);
    while (*fr & (1u << 5)) {}
    *dr = (uint32_t)(unsigned char)c;
#endif
}

static void uart_puts(const char *s) {
    while (*s) {
        if (*s == '\n') uart_putc('\r');
        uart_putc(*s++);
    }
}

static void uart_flush(void) {
#ifdef MALUM_UART_DW8250
    volatile uint32_t *lsr = (volatile uint32_t *)(UART_BASE + 0x14);
    for (uint32_t i = 0; i < 1000000u && ((*lsr & (1u << 6)) == 0u); ++i) { /* LSR.TEMT */
        __asm__ volatile("yield");
    }
#else
    volatile uint32_t *fr = (volatile uint32_t *)(UART_BASE + 0x18);
    for (uint32_t i = 0; i < 1000000u && (*fr & (1u << 3)); ++i) {
        __asm__ volatile("yield");
    }
#endif
}

static void uart_hex(uint64_t v) {
    static const char h[] = "0123456789abcdef";
    uart_puts("0x");
    for (int i = 60; i >= 0; i -= 4) uart_putc(h[(v >> i) & 0xf]);
}

typedef struct {
    uint64_t x[31];
    uint64_t elr;
    uint64_t spsr;
} TrapFrame;

static uint32_t g_sysreg_logs = 0;
static uint32_t g_hvc_logs = 0;
static uint32_t g_t1_logs = 0;
static uint32_t g_unhandled_el0_logs = 0;

static inline uint64_t el2_current_cpu(void) {
    uint64_t vmpidr = 0;
    __asm__ volatile("mrs %0, vmpidr_el2" : "=r"(vmpidr));
#ifdef TARGET_RK3588
    int slot = rk3588_mpidr_to_slot(vmpidr, MALUM_ALLOWED_MPIDR_MASK);
    if (slot < 0) {
        uart_puts("\n[RK3588-EL2 FATAL] Unexpected VMPIDR_EL2=");
        uart_hex(vmpidr);
        uart_puts("\n");
        uart_flush();
        for (;;)
            __asm__ volatile("wfe");
    }
    return (uint64_t)slot;
#else
    uint64_t cpu = vmpidr & 0xffULL;
    return (cpu < MAX_CPUS) ? cpu : 0ULL;
#endif
}

static inline void el2_relay_clear(uint64_t cpu) {
    if (g_relay_active[cpu]) {
        g_relay_active[cpu] = 0u;
        __asm__ volatile("msr hcr_el2, %0\nisb" :: "r"(g_relay_hcr[cpu]) : "memory");
    }
}

#if defined(TARGET_PI5) || defined(TARGET_RK3588)
static inline uint64_t read_cntfrq(void) {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}
#endif

#ifdef TARGET_PI5
static inline uint64_t read_cntpct(void) {
    uint64_t v = 0;
    __asm__ volatile("isb\nmrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static inline uint64_t read_cntv_ctl(void) {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, cntv_ctl_el0" : "=r"(v));
    return v;
}

static inline uint64_t read_isr_el1(void) {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, isr_el1" : "=r"(v));
    return v;
}

#define RAVYN_HVC_SPI_RELAY_SET 0x77770008ULL
#define SPI_RELAY_WORDS 16u
static volatile uint32_t g_spi_relay_mask[SPI_RELAY_WORDS];

/* Returns 1 when GIC-400 has a genuine pending PPI 27 (vtimer), SGI (0..15),
 * or registered SPI (e.g. RP1 MIP0 MSI-X) on this core while physical nIRQ
 * (ISR_EL1.I) is not being asserted. */
static inline int el2_gic_needs_relay(void) {
    if ((read_isr_el1() & 0x80ULL) != 0ULL) {
        return 0;
    }
    volatile uint32_t *gicc = (volatile uint32_t *)GICC_BASE;
    uint32_t hppir = gicc[0x018 / 4] & 0x3ffu;
    if (hppir == 27u) {
        return ((read_cntv_ctl() & 7ULL) == 5ULL) ? 1 : 0;
    }
    if (hppir < 16u) {
        return 1;
    }
    if (hppir >= 32u && hppir < (SPI_RELAY_WORDS * 32u)) {
        if ((g_spi_relay_mask[hppir >> 5] & (1u << (hppir & 31u))) != 0u) {
            return 1;
        }
    }
    return 0;
}

static volatile uint64_t g_wfx_traps[MAX_CPUS];

static void el2_handle_wfx(TrapFrame *tf, uint32_t iss) {
    tf->elr += 4;
    uint64_t cpu = el2_current_cpu();
    g_wfx_traps[cpu]++;
    if (g_relay_active[cpu]) {
        return;
    }

    const int is_wfe = ((iss & 1u) != 0u);
    if (is_wfe) {
        /* Never stall WFE (EL0 locks or EL1 spinlocks with DAIF.I=1) in EL2, and never
         * inject IMO|VI on an IRQ-masked WFE spinlock. */
        return;
    }
    uint64_t freq = read_cntfrq();
    uint64_t start = read_cntpct();
    /* Cap WFI (machine_idle) poll window to 2 ms; return immediately on real or relayed IRQ. */
    uint64_t limit = freq / 500ULL;

    do {
        if ((read_isr_el1() & 0x80ULL) != 0ULL) {
            return; /* Real physical IRQ arrived; let EL1 take it natively. */
        }
        if (el2_gic_needs_relay()) {
            g_relay_active[cpu] = 1u;
            g_relay_pulses[cpu]++;
            __asm__ volatile("msr hcr_el2, %0\nisb"
                             :: "r"(g_relay_hcr[cpu] | HCR_IMO | HCR_VI) : "memory");
            return;
        }
        __asm__ volatile("yield");
    } while ((read_cntpct() - start) < limit);
}
#endif /* TARGET_PI5 */

static void el2_setup_cpu(uint64_t cpu_id) {
    uint64_t midr = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    uint64_t hcr = HCR_RW | HCR_TIDCP | HCR_TSC;
#ifdef TARGET_PI5
    /* Each PSCI CPU_ON must inherit the same counter rate as the packed Apple DeviceTree. */
    uint64_t hz = read_cntfrq();
    if (hz != 24000000ULL) {
        uart_puts("[EL2] Expected 24 MHz from malum-24mhz.bin, CPU=");
        uart_hex(cpu_id);
        uart_puts(" CNTFRQ=");
        uart_hex(hz);
        uart_puts("\n");
        for (;;)
            __asm__ volatile("wfe");
    }
    /* Trap WFI (machine_idle) only; do NOT trap WFE (HCR_TWE).
     * XNU machine_idle() executes WFI, while WFE is used by EL1 spinlocks (with DAIF.I=1)
     * and EL0 os_unfair_lock/pthread_mutex. Trapping WFE caused a 5 us stall on every
     * contended kernel spinlock and trapped every userland WFE into EL2. */
    hcr |= HCR_TWI; /* HCR_EL2.VM remains 0 ALWAYS */
#elif defined(TARGET_RK3588)
    uint64_t hz = read_cntfrq();
    if (hz != 24000000ULL) {
        uart_puts("[RK3588-EL2 FATAL] Expected 24 MHz CNTFRQ, slot=");
        uart_hex(cpu_id);
        uart_puts(" CNTFRQ=");
        uart_hex(hz);
        uart_puts("\n");
        uart_flush();
        for (;;)
            __asm__ volatile("wfe");
    }
#endif
    if (cpu_id < MAX_CPUS) {
        g_relay_hcr[cpu_id] = hcr;
        g_relay_active[cpu_id] = 0u;
    }
    __asm__ volatile("msr hcr_el2, %0" :: "r"(hcr));
    __asm__ volatile("msr cnthctl_el2, %0" :: "r"(3ULL));
    __asm__ volatile("msr cntvoff_el2, %0" :: "r"(0ULL));
    __asm__ volatile("msr cptr_el2, %0" :: "r"(0x33ffULL));
    __asm__ volatile("msr vpidr_el2, %0" :: "r"(midr));
#ifdef TARGET_RK3588
    /* Preserve real hardware MPIDR_EL1 (Aff1 = 0..7) so XNU pe_fiq_init and AppleARMGICv3
     * match GIC-600 GICR_TYPER affinity values and route SGIs natively. */
    uint64_t hw_mpidr = 0;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(hw_mpidr));
    __asm__ volatile("msr vmpidr_el2, %0" ::"r"(hw_mpidr));
#else
    __asm__ volatile("msr vmpidr_el2, %0" :: "r"(0x80000000ULL | cpu_id));
#endif
#ifdef TARGET_PI5
    /* Enable this core's banked GIC-400 PPI 27 (virtual timer), SGIs 0..15 and CPU interface. */
    volatile uint32_t *gicd = (volatile uint32_t *)GICD_BASE;
    volatile uint32_t *gicc = (volatile uint32_t *)GICC_BASE;
    gicd[0x080 / 4] = 0xffffffffu;   /* GICD_IGROUPR0 = Group 1 (NS) */
    for (uint32_t i = 0; i < 8u; ++i) gicd[(0x400 / 4) + i] = 0u;
    gicd[0x100 / 4] = 0x0800ffffu;   /* GICD_ISENABLER0 = SGIs 0..15 + PPI 27 */
    gicc[0x008 / 4] = 3u;            /* GICC_BPR */
    gicc[0x004 / 4] = 0xffu;         /* GICC_PMR */
    gicc[0x000 / 4] = 7u;            /* GICC_CTLR = EnableGrp0 | EnableGrp1 (FIQEn=0) */
    __asm__ volatile("dsb sy\nisb" ::: "memory");
#endif
    uint64_t pfr0 = 0;
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    if (((pfr0 >> 24) & 0xfULL) != 0ULL) {
        /* GICv3 system register interface present */
        __asm__ volatile("msr S3_4_C12_C9_5, %0" :: "r"(0xfULL)); /* ICC_SRE_EL2 */
        __asm__ volatile("msr S3_4_C12_C11_0, %0" :: "r"(0ULL));  /* ICH_HCR_EL2 */
    }
    __asm__ volatile("msr sctlr_el1, %0" :: "r"(0x30d00800ULL));
    __asm__ volatile("msr cpacr_el1, %0" :: "r"(3ULL << 20));
    __asm__ volatile("isb");
}

#if defined(TARGET_PI5) || defined(TARGET_RK3588)
/* Clean physical address range [pa, pa+len) from the boot CPU's PIPT caches to PoC
 * so secondary cores starting with SCTLR_EL1.M=0 (non-cacheable) see ResetHandlerData,
 * CpuDataEntries, cpu_data_t, const_boot_args, and cpu_ttep. */
static void el2_clean_poc_range(uint64_t pa, uint64_t len) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t stride = 4ULL << ((ctr >> 16) & 0xfULL);
    uint64_t p = pa & ~(stride - 1ULL);
    uint64_t end = pa + len;
    while (p < end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += stride;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void el2_flush_xnu_smp_handoff(void) {
    /* Offsets from KC_PA (0x43004000 -> 0x43890000, 0x438a4c40, 0x438a8000, 0x43930000). */
    const uint64_t reset_data_pa = MALUM_KC_PA + 0x0088c000ULL;
    const uint64_t boot_args_pa  = MALUM_KC_PA + 0x008a0c40ULL;
    const uint64_t boot_pt_pa    = MALUM_KC_PA + 0x008a4000ULL;
    const uint64_t cpu_ttep_pa   = MALUM_KC_PA + 0x0092c000ULL;

    el2_clean_poc_range(reset_data_pa, 0x100ULL);
    el2_clean_poc_range(boot_args_pa,  0x1000ULL);
    el2_clean_poc_range(boot_pt_pa,    0x20000ULL);
    el2_clean_poc_range(cpu_ttep_pa,   0x100ULL);

    uint64_t entries_pa = *(volatile uint64_t *)(reset_data_pa + 8ULL);
    if (entries_pa >= EL2_DRAM_LO_BOUND && entries_pa < EL2_DRAM_HI_BOUND) {
        el2_clean_poc_range(entries_pa, 0x200ULL);
        for (uint32_t i = 0; i < 32u; ++i) {
            uint64_t cd_pa = *(volatile uint64_t *)(entries_pa + (uint64_t)i * 16ULL);
            if (cd_pa >= EL2_DRAM_LO_BOUND && cd_pa < EL2_DRAM_HI_BOUND) {
                el2_clean_poc_range(cd_pa, 0x1000ULL);
            }
        }
    }
}
#endif

extern void el2_secondary_trampoline(void);

static inline uint64_t psci_smc4(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}

void el2_handle_unhandled(TrapFrame *tf);

void el2_handle_irq(TrapFrame *tf) {
    uint64_t cpu = el2_current_cpu();
    if (g_relay_active[cpu]) {
        /* Physical IRQ arrived during the brief IMO|VI handoff window:
         * drop IMO|VI and return to EL1 so hardware delivers the IRQ natively. */
        el2_relay_clear(cpu);
        return;
    }
    el2_handle_unhandled(tf);
}

void el2_handle_sync(TrapFrame *tf) {
    uint64_t esr = 0, far = 0;
    __asm__ volatile("mrs %0, esr_el2" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el2" : "=r"(far));
    uint32_t ec  = (uint32_t)((esr >> 26) & 0x3f);
    uint32_t iss = (uint32_t)(esr & 0x1ffffff);

#ifdef TARGET_PI5
    if (ec == 0x01u) {
        el2_handle_wfx(tf, iss);
        return;
    }
#endif

    if (ec == 0x18u) {
        uint32_t is_read = iss & 1u;
        uint32_t rt      = (iss >> 5) & 31u;
        if (g_sysreg_logs < 24) {
            g_sysreg_logs++;
            uart_puts("[EL2 SYSREG] ");
            uart_puts(is_read ? "MRS " : "MSR ");
            uart_hex(iss); uart_puts(" @ "); uart_hex(tf->elr); uart_puts("\n");
        }
        if (is_read && rt < 31) tf->x[rt] = 0;
        tf->elr += 4;
        return;
    }

    if (ec == 0x16u || ec == 0x17u) {
        uint64_t fid = tf->x[0];
        if (fid == RAVYN_HVC_TIMER_RELAY_ACK) {
            el2_relay_clear(el2_current_cpu());
            tf->x[0] = 0ULL;
        } else if (fid == 0xc4000003ULL) {
            /* PSCI_CPU_ON(target_mpidr, entry_pa, context_id) */
#ifdef TARGET_RK3588
            uint64_t target_mpidr = tf->x[1];
            uint64_t entry = tf->x[2];
            uint64_t ctx = tf->x[3];
            uart_puts("[EL2 SMP] PSCI_CPU_ON mpidr=");
            uart_hex(target_mpidr);
            uart_puts(" entry=");
            uart_hex(entry);
            uart_puts(" ctx=");
            uart_hex(ctx);
            uart_puts("\n");
            int slot = -1;
            int64_t admit = rk3588_validate_cpu_on(target_mpidr, MALUM_BOOT_MPIDR, MALUM_ALLOWED_MPIDR_MASK,
                                                   g_cpu_entry, &slot);
            if (admit == RK3588_PSCI_SUCCESS) {
                const uint64_t u_slot = (uint64_t)slot;
                g_cpu_ctx[u_slot] = ctx;
                __asm__ volatile("dmb ishst" ::: "memory");
                g_cpu_entry[u_slot] = entry;
                __asm__ volatile("dsb ishst" ::: "memory");
                __asm__ volatile("dc civac, %0\ndc civac, %1\ndsb sy" ::"r"(&g_cpu_ctx[u_slot]),
                                 "r"(&g_cpu_entry[u_slot])
                                 : "memory");
                el2_flush_xnu_smp_handoff();
                uint64_t psci_mpidr = target_mpidr & RK3588_MPIDR_AFF_MASK;
                uint64_t rc = psci_smc4(0xc4000003ULL, psci_mpidr,
                                        (uint64_t)(uintptr_t)el2_secondary_trampoline, u_slot);
                uart_puts("[EL2 SMP] smc PSCI_CPU_ON rc=");
                uart_hex(rc);
                uart_puts("\n");
                if (rc != 0ULL && rc != (uint64_t)-4LL) {
                    g_cpu_entry[u_slot] = 0ULL;
                    g_cpu_ctx[u_slot] = 0ULL;
                    __asm__ volatile("dc civac, %0\ndc civac, %1\ndsb sy" ::"r"(&g_cpu_ctx[u_slot]),
                                     "r"(&g_cpu_entry[u_slot])
                                     : "memory");
                    tf->x[0] = rc;
                } else {
                    __asm__ volatile("sev" ::: "memory");
                    tf->x[0] = 0ULL;
                }
            } else {
                uart_puts("[EL2 SMP] PSCI_CPU_ON rejected rc=");
                uart_hex((uint64_t)admit);
                uart_puts("\n");
                tf->x[0] = (uint64_t)admit;
            }
#else
            uint64_t target = tf->x[1] & 0xffULL;
            uint64_t entry  = tf->x[2];
            uint64_t ctx    = tf->x[3];
            uart_puts("[EL2 SMP] PSCI_CPU_ON cpu="); uart_hex(target);
            uart_puts(" entry="); uart_hex(entry);
            uart_puts(" ctx="); uart_hex(ctx); uart_puts("\n");
            if (target > 0 && target < MAX_CPUS) {
                g_cpu_ctx[target] = ctx;
                __asm__ volatile("dmb ishst" ::: "memory");
                g_cpu_entry[target] = entry;
                __asm__ volatile("dsb ishst" ::: "memory");
                /* Wake secondary CPU via firmware/QEMU PSCI SMC into our EL2 trampoline */
                __asm__ volatile("dc civac, %0\ndc civac, %1\ndsb sy"
                                 :: "r"(&g_cpu_ctx[target]), "r"(&g_cpu_entry[target]) : "memory");
#ifdef TARGET_PI5
                el2_flush_xnu_smp_handoff();
                uint64_t psci_mpidr = target << 8; /* BCM2712 Cortex-A76 uses Aff1 = core ID */
#else
                uint64_t psci_mpidr = target;
#endif
                uint64_t rc = psci_smc4(0xc4000003ULL, psci_mpidr,
                                        (uint64_t)(uintptr_t)el2_secondary_trampoline, target);
                uart_puts("[EL2 SMP] smc PSCI_CPU_ON rc="); uart_hex(rc); uart_puts("\n");
                __asm__ volatile("sev" ::: "memory");
                tf->x[0] = (rc == 0 || rc == (uint64_t)-4LL) ? 0ULL : rc;
            } else {
                tf->x[0] = (uint64_t)-2LL; /* INVALID_PARAMETERS */
            }
#endif
        } else if (fid == RAVYN_HVC_BREADCRUMB) {
            uart_puts("[BREADCRUMB] id="); uart_hex(tf->x[1]);
            uart_puts(" a0="); uart_hex(tf->x[2]);
            uart_puts(" a1="); uart_hex(tf->x[3]); uart_puts("\n");
            tf->x[0] = 0ULL;
        } else if (fid == RAVYN_HVC_EL0_TIER1) {
            if (g_t1_logs < 12) {
                g_t1_logs++;
                uart_puts("[EL1-(e) TIER1] pc="); uart_hex(tf->x[1]);
                uart_puts(" insn="); uart_hex(tf->x[2]);
                uart_puts(" page_rewrites="); uart_hex(tf->x[3]); uart_puts("\n");
            }
            tf->x[0] = 0ULL;
        } else if (fid == RAVYN_HVC_EL0_UNHANDLED) {
            if (g_unhandled_el0_logs < 24) {
                g_unhandled_el0_logs++;
                uart_puts("[EL1-(e) UNHANDLED EL0] pc="); uart_hex(tf->x[1]);
                uart_puts(" insn="); uart_hex(tf->x[2]);
                uart_puts(" pa="); uart_hex(tf->x[3]); uart_puts("\n");
            }
            tf->x[0] = 0ULL;
        } else if (fid == 0x77770008ULL) {
#ifdef TARGET_PI5
            const uint32_t intid = (uint32_t)tf->x[1];
            const uint32_t en = (uint32_t)tf->x[2];
            if (intid >= 32u && intid < (SPI_RELAY_WORDS * 32u)) {
                const uint32_t w = intid >> 5;
                const uint32_t bit = 1u << (intid & 31u);
                if (en) {
                    g_spi_relay_mask[w] |= bit;
                    /* Route this SPI to all 4 Cortex-A76 cores (GIC-400 1-N model)
                     * so any idle core in WFI/EL2 delivers it immediately. */
                    volatile uint32_t *gicd = (volatile uint32_t *)GICD_BASE;
                    const uint32_t reg = (0x800u / 4u) + (intid >> 2);
                    const uint32_t shift = (intid & 3u) * 8u;
                    uint32_t cur = gicd[reg];
                    cur = (cur & ~(0xffu << shift)) | (0x0fu << shift);
                    gicd[reg] = cur;
                    __asm__ volatile("dsb sy\nisb" ::: "memory");
                } else {
                    g_spi_relay_mask[w] &= ~bit;
                }
                tf->x[0] = 0ULL;
            } else {
                tf->x[0] = (uint64_t)-2LL;
            }
#else
            tf->x[0] = 0ULL;
#endif
        } else if ((fid & 0xffff0000ULL) == 0xc1000000ULL) {
            tf->x[0] = 0ULL;
        } else if (fid == 0x84000008ULL || fid == 0x84000009ULL) {
            /* PSCI SYSTEM_OFF / SYSTEM_RESET: advertised by PSCI_FEATURES below, so they
             * must actually reach firmware. On success neither call returns. */
            uart_puts(fid == 0x84000008ULL ? "[EL2] PSCI SYSTEM_OFF\n" : "[EL2] PSCI SYSTEM_RESET\n");
            uart_flush();
            uint64_t rc = psci_smc4(fid, 0ULL, 0ULL, 0ULL);
            uart_puts("[EL2] PSCI rc=");
            uart_hex(rc);
            uart_puts("\n");
            uart_flush();
            tf->x[0] = rc;
        } else if (fid == 0x84000000ULL) {
            tf->x[0] = 0x00010001ULL; /* PSCI 1.1 */
        } else if (fid == 0x8400000aULL) {
            tf->x[0] = (tf->x[1] == 0xc4000003ULL || tf->x[1] == 0x84000008ULL ||
                        tf->x[1] == 0x84000009ULL) ? 0ULL : (uint64_t)-1LL;
        } else {
            if (g_hvc_logs < 8) {
                g_hvc_logs++;
                uart_puts("[EL2 HVC/SMC] fid="); uart_hex(fid);
                uart_puts(" @ "); uart_hex(tf->elr); uart_puts("\n");
            }
            tf->x[0] = (uint64_t)-1LL;
        }
        if (ec == 0x17u) tf->elr += 4;
        return;
    }

    uart_puts("\n[EL2 UNEXPECTED SYNC] EC="); uart_hex(ec);
    uart_puts(" ESR="); uart_hex(esr);
    uart_puts(" ELR="); uart_hex(tf->elr);
    uart_puts(" FAR="); uart_hex(far); uart_puts("\n");
    for (;;) __asm__ volatile("wfe");
}

void el2_handle_unhandled(TrapFrame *tf) {
    uint64_t esr = 0, far = 0;
    __asm__ volatile("mrs %0, esr_el2" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el2" : "=r"(far));
    uart_puts("\n[EL2 UNHANDLED] ESR="); uart_hex(esr);
    uart_puts(" ELR="); uart_hex(tf->elr);
    uart_puts(" FAR="); uart_hex(far); uart_puts("\n");
    for (;;) __asm__ volatile("wfe");
}

extern void enter_el1_kernel(uint64_t entry_pa, uint64_t x0_arg);

#ifdef MALUM_EL2_RAMDISK_CHECK
static uint64_t apfs_fletcher64(const volatile uint32_t *blk) {
    uint64_t s1 = 0, s2 = 0;
    for (int i = 2; i < 1024; ++i) {
        s1 = (s1 + blk[i]) % 0xFFFFFFFFULL;
        s2 = (s2 + s1) % 0xFFFFFFFFULL;
    }
    uint64_t c1 = 0xFFFFFFFFULL - ((s1 + s2) % 0xFFFFFFFFULL);
    uint64_t c2 = 0xFFFFFFFFULL - ((s1 + c1) % 0xFFFFFFFFULL);
    return (c2 << 32) | c1;
}

/* Verify the ramdisk's APFS container superblock (Fletcher-64) at the firmware's load address
 * and after stage 1 copied it, and report where the two first differ. */
static void el2_check_ramdisk(void) {
    const volatile uint32_t *src = (const volatile uint32_t *)RAMDISK_STAGE_PA;
    const volatile uint32_t *dst = (const volatile uint32_t *)RAMDISK_PA;
    if (dst[8] != 0x4253584EU) return; /* no "NXSB" at +32: no ramdisk staged */
    uart_puts("[PI5-M27-EL2] Ramdisk NXSB cksum stored=");
    uart_hex(dst[0] | ((uint64_t)dst[1] << 32));
    uart_puts(" staged=");
    uart_hex(apfs_fletcher64(src));
    uart_puts(" copied=");
    uart_hex(apfs_fletcher64(dst));
    uart_puts("\n");
    uint64_t diffs = 0, first = ~0ULL;
    for (uint64_t i = 0; i < 1024; ++i) {
        if (src[i] != dst[i]) {
            if (first == ~0ULL) first = i;
            ++diffs;
        }
    }
    if (first != ~0ULL) {
        uart_puts("[PI5-M27-EL2] Ramdisk copy differs: words=");
        uart_hex(diffs);
        uart_puts(" first@");
        uart_hex(first * 4);
        uart_puts(" staged=");
        uart_hex(src[first]);
        uart_puts(" copied=");
        uart_hex(dst[first]);
        uart_puts("\n");
    }
}
#endif

#ifdef TARGET_RK3588
extern void _start(void);

#if MALUM_BOOT_MPIDR != 0
/* Reset core cpu_l0 (0x000) hands off boot to MALUM_BOOT_MPIDR (e.g. A76 0x400) via PSCI_CPU_ON
 * and then powers itself down via PSCI_CPU_OFF so only the selected topology enters XNU. */
void el2_rk3588_handoff_to_boot_cpu(void) {
    uart_puts("\n[RK3588-EL2] Pivoting boot from cpu_l0 (0x0) -> target MPIDR=");
    uart_hex(MALUM_BOOT_MPIDR);
    uart_puts("\n");
    uart_flush();
    uint64_t rc = psci_smc4(0xc4000003ULL, MALUM_BOOT_MPIDR, (uint64_t)(uintptr_t)_start, 0ULL);
    if (rc != 0ULL) {
        uart_puts("[RK3588-EL2 FATAL] Boot pivot PSCI_CPU_ON failed rc=");
        uart_hex(rc);
        uart_puts("\n");
        uart_flush();
        for (;;)
            __asm__ volatile("wfe");
    }
    /* Power down original reset core; if firmware returns, halt cleanly in WFE. */
    (void)psci_smc4(0x84000002ULL, 0ULL, 0ULL, 0ULL);
    for (;;)
        __asm__ volatile("wfe");
}
#endif

static void rk3588_log_cpu_and_gic_inventory(uint64_t slot) {
    uint64_t midr = 0, mpidr = 0, mmfr0 = 0, pfr0 = 0, isar0 = 0, isar1 = 0, ctr = 0, cntfrq = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(isar1));
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    uart_puts("[RK3588-EL2] slot=");
    uart_hex(slot);
    uart_puts(" MIDR=");
    uart_hex(midr);
    uart_puts(" MPIDR=");
    uart_hex(mpidr);
    uart_puts(" CNTFRQ=");
    uart_hex(cntfrq);
    uart_puts("\n[RK3588-EL2] MMFR0=");
    uart_hex(mmfr0);
    uart_puts(" PFR0=");
    uart_hex(pfr0);
    uart_puts(" CTR=");
    uart_hex(ctr);
    uart_puts("\n[RK3588-EL2] ISAR0=");
    uart_hex(isar0);
    uart_puts(" ISAR1=");
    uart_hex(isar1);
    uart_puts("\n");

    volatile uint32_t *gicd = (volatile uint32_t *)GICD_BASE;
    const uint64_t gicr_pa = GICR_BASE + (slot << 17);
    volatile uint32_t *gicr_rd = (volatile uint32_t *)gicr_pa;
    volatile uint32_t *gicr_sgi = (volatile uint32_t *)(gicr_pa + 0x10000ULL);
    uint64_t typer = *(volatile uint64_t *)(gicr_pa + 0x08ULL);
    uart_puts("[RK3588-EL2] GICD_CTLR=");
    uart_hex(gicd[0]);
    uart_puts(" GICR_TYPER=");
    uart_hex(typer);
    uart_puts(" WAKER=");
    uart_hex(gicr_rd[0x14 / 4]);
    uart_puts("\n[RK3588-EL2] GICR_IGROUPR0=");
    uart_hex(gicr_sgi[0x80 / 4]);
    uart_puts(" ISENABLER0=");
    uart_hex(gicr_sgi[0x100 / 4]);
    uart_puts(" IPRIORITYR6=");
    uart_hex(gicr_sgi[0x418 / 4]);
    uart_puts("\n");
}
#endif

void el2_secondary_main(uint64_t cpu_id) {
    if (cpu_id >= MAX_CPUS) { for (;;) __asm__ volatile("wfe"); }
    while (g_cpu_entry[cpu_id] == 0) {
        __asm__ volatile("wfe" ::: "memory");
    }
    __asm__ volatile("dmb ish" ::: "memory");
    uint64_t entry = g_cpu_entry[cpu_id];
    uint64_t ctx   = g_cpu_ctx[cpu_id];
    el2_setup_cpu(cpu_id);
#ifdef TARGET_RK3588
    rk3588_log_cpu_and_gic_inventory(cpu_id);
#endif
    uart_puts("[EL2 SMP] Secondary CPU online -> EL1 cpu="); uart_hex(cpu_id); uart_puts("\n");
    enter_el1_kernel(entry, ctx);
}

void el2_main(void) {
    for (uint32_t i = 0; i < MAX_CPUS; ++i) {
        g_cpu_entry[i]    = 0ULL;
        g_cpu_ctx[i]      = 0ULL;
        g_relay_hcr[i]    = 0ULL;
        g_relay_active[i] = 0u;
        g_relay_pulses[i] = 0ULL;
#ifdef TARGET_PI5
        g_wfx_traps[i]    = 0ULL;
#endif
    }
    g_sysreg_logs = 0u;
    g_hvc_logs = 0u;
    g_t1_logs = 0u;
    g_unhandled_el0_logs = 0u;

    uart_puts("\n============================================================\n");
#ifdef TARGET_RK3588
    int boot_slot = rk3588_mpidr_to_slot(MALUM_BOOT_MPIDR, MALUM_ALLOWED_MPIDR_MASK);
    if (boot_slot < 0) {
        uart_puts("[RK3588-EL2 FATAL] MALUM_BOOT_MPIDR not in MALUM_ALLOWED_MPIDR_MASK\n");
        uart_flush();
        for (;;)
            __asm__ volatile("wfe");
    }
    uart_puts("[RK3588-M27-EL2] Radxa ROCK 5B (RK3588) EL2 Micro-Hypervisor Online!\n");
    uart_puts("[RK3588-M27-EL2] Target: Apple macOS 27.2.1 (26B131) vma2 | boot_mpidr=");
    uart_hex(MALUM_BOOT_MPIDR);
    uart_puts(" mask=");
    uart_hex(MALUM_ALLOWED_MPIDR_MASK);
    uart_puts("\n");

    el2_setup_cpu((uint64_t)boot_slot);
    rk3588_log_cpu_and_gic_inventory((uint64_t)boot_slot);

#ifdef MALUM_M0_PROBE_ONLY
    uart_puts("[RK3588-M0] Hardware inventory complete; halting cleanly (no XNU entry).\n");
    uart_puts("============================================================\n");
    uart_flush();
    for (;;)
        __asm__ volatile("wfe");
#endif

    uart_puts("[RK3588-M27-EL2] Entering macOS 27.2.1 (26B131) EL1 @ ");
    uart_hex(KERNEL_ENTRY_PA);
    uart_puts(" boot_args=");
    uart_hex(BOOT_ARGS_PA);
    uart_puts("\n");
    uart_puts("============================================================\n");
    uart_flush();
    enter_el1_kernel(KERNEL_ENTRY_PA, BOOT_ARGS_PA);
#else
    uart_puts("[PI5-M27-EL2] 4-Core SMP Cortex-A76 EL2 Micro-Hypervisor Online!\n");
    uart_puts("[PI5-M27-EL2] Target: Apple macOS 27.2.1 (26B131) vma2\n");

    uint64_t midr = 0, mmfr0 = 0, cntfrq = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    uart_puts("[PI5-M27-EL2] MIDR="); uart_hex(midr);
    uart_puts(" MMFR0="); uart_hex(mmfr0);
    uart_puts(" CNTFRQ="); uart_hex(cntfrq); uart_puts("\n");

    el2_setup_cpu(0);
#ifdef MALUM_EL2_RAMDISK_CHECK
    el2_check_ramdisk();
#endif

    uart_puts("[PI5-M27-EL2] Entering macOS 27.2.1 (26B131) EL1 @ ");
    uart_hex(KERNEL_ENTRY_PA);
    uart_puts(" boot_args="); uart_hex(BOOT_ARGS_PA); uart_puts("\n");
    uart_puts("============================================================\n");

    enter_el1_kernel(KERNEL_ENTRY_PA, BOOT_ARGS_PA);
#endif
}
