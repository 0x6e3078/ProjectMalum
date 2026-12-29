/* SPDX-License-Identifier: MIT */
/* Real QEMU GICv3 (secure=on, GICD_CTLR.DS == 0) test for malum_gicv3_ns_pe_fiq_init,
 * malum_gicv3_ns_sleh_irq_hook, and malum_dw8250_* in core/kernel/malum_el1_shim.c.
 *
 * Boots at EL3 on qemu-system-aarch64 -M virt,gic-version=3,secure=on,virtualization=on -cpu cortex-a55,
 * configures real GICv3 with Security ON (DS=0) and Group 1 NS OFF initially, drops to EL2 (tiny HVC
 * trap stub) -> EL1 Non-Secure, and drives real ARM virtual timer (PPI 27), PPI 30, and SPI 100 IRQs.
 * Built and executed by tests/test_core_gicv3_dw8250.py.
 */
#include <stdint.h>

extern uint64_t fake_gicd_va, fake_gicr_va, fake_int_ctrl, fake_pl011_va, fake_abi[];
void fake_rtclock_intr(void);
#define MALUM_GICV3_NS 1
#define MALUM_DW8250_UART 1
#define TRAP_ABI_VA (&fake_abi[0])
#define VMA2_GICD_VA_PTR (&fake_gicd_va)
#define VMA2_GICC_VA_PTR (&fake_gicr_va)
#define VMA2_G_INT_CTRL (&fake_int_ctrl)
#define VMA2_RTCLOCK_INTR (&fake_rtclock_intr)
#define VMA2_PL011_BASE_PTR (&fake_pl011_va)
#include "malum_el1_shim.c"

#define QEMU_UART ((volatile uint32_t *)0x09000000UL)
#define QEMU_GICD_PA 0x08000000UL
#define QEMU_GICR_PA 0x080A0000UL
#define QEMU_GICR_SGI_PA (QEMU_GICR_PA + 0x10000UL)

uint64_t fake_gicd_va, fake_gicr_va, fake_int_ctrl, fake_pl011_va, fake_abi[64];
static uint64_t passthru[32], thread[64], cpu_data[80];
static volatile unsigned timer_calls, irq_count;
static volatile uint64_t last_irq_ret;
static volatile uint32_t handed_intid;
static volatile uint64_t last_crumb_id, last_crumb_a0;

static void print(const char *s) {
    for (; *s; ++s)
        *QEMU_UART = (uint32_t)*s;
}

void fake_rtclock_intr(void) {
    timer_calls++;
    /* Disarm virtual timer (IMASK=1, ENABLE=0) just like XNU's rtclock_intr. */
    __asm__ volatile("msr cntv_ctl_el0, %0\nisb" ::"r"(2ULL));
}

void el2_hvc_handler(uint64_t x0, uint64_t x1, uint64_t x2) {
    (void)x2;
    if (x0 == 0x84000008ULL) {
        /* ARM64 semihosting SYS_EXIT (0x18), ADP_Stopped_ApplicationExit (0x20026). */
        uint64_t block[2] = {0x20026ULL, x1};
        register uint64_t r0 __asm__("x0") = 0x18ULL;
        register uint64_t r1 __asm__("x1") = (uint64_t)block;
        __asm__ volatile("hlt #0xf000" : "+r"(r0) : "r"(r1) : "memory");
        for (;;)
            __asm__ volatile("wfi");
    }
    if (x0 == 0x77770003ULL) {
        last_crumb_id = x1;
        last_crumb_a0 = x2;
    }
}

void el1_irq_handler(void) {
    uint64_t ret = malum_gicv3_ns_sleh_irq_hook();
    last_irq_ret = ret;
    irq_count++;
    if (ret != 0ULL) {
        /* Simulate AppleARMGICv3::handleInterrupt acknowledging & EOI'ing the handed-off IRQ. */
        uint64_t iar = 0;
        __asm__ volatile("mrs %0, S3_0_C12_C12_0" : "=r"(iar));
        uint32_t id = (uint32_t)(iar & 0x00ffffffu);
        handed_intid = id;
        if (id < 1020u) {
            __asm__ volatile("msr S3_0_C12_C12_1, %0\nisb" ::"r"(iar));
        }
    }
}

static int wait_for_irq(unsigned prev) {
    __asm__ volatile("msr daifclr, #2\nisb" ::: "memory");
    for (unsigned i = 0; i < 2000000u && irq_count == prev; ++i)
        __asm__ volatile("yield");
    __asm__ volatile("msr daifset, #2\nisb" ::: "memory");
    return irq_count > prev;
}

static int check_case(const char *name, int ok) {
    print(ok ? "ok   " : "FAIL ");
    print(name);
    print("\n");
    return ok ? 0 : 1;
}

void test_main(void) {
    unsigned bad = 0;
    volatile uint32_t *gicd = (volatile uint32_t *)QEMU_GICD_PA;
    volatile uint32_t *sgi = (volatile uint32_t *)QEMU_GICR_SGI_PA;

    __asm__ volatile("msr tpidr_el1, %0" ::"r"(thread));
    thread[408 / 8] = (uint64_t)cpu_data;
    fake_gicd_va = QEMU_GICD_PA;
    fake_gicr_va = QEMU_GICR_PA;

    /* 1. Verify GICD_CTLR.DS == 0 (Security ON) and Group 1 NS starts OFF, then pe_fiq_init turns it ON.
     * Note: GICv3 implements the top 5..8 priority bits in ICC_PMR_EL1 (low bits RAZ/WI -> 0xf8 on 5-bit GIC). */
    uint64_t grp1_before = 99, grp1_after = 0, ctlr = 0, pmr = 0;
    __asm__ volatile("mrs %0, S3_0_C12_C12_7" : "=r"(grp1_before));
    int pe_ret = malum_gicv3_ns_pe_fiq_init();
    __asm__ volatile("mrs %0, S3_0_C12_C12_7" : "=r"(grp1_after));
    __asm__ volatile("mrs %0, S3_0_C12_C12_4" : "=r"(ctlr));
    __asm__ volatile("mrs %0, S3_0_C4_C6_0" : "=r"(pmr));
    bad += check_case("pe_fiq_init enables Group 1 NS (DS=0, EOImode=0)",
                      (gicd[0] & GICD_CTLR_DS_BIT) == 0u && grp1_before == 0ULL && pe_ret == 0 &&
                          (grp1_after & 1ULL) == 1ULL && (ctlr & 3ULL) == 0ULL &&
                          (pmr & 0xf0ULL) == 0xf0ULL && last_crumb_id == 0x6110ULL);

    /* Enable PPI 27 (vtimer) in GICR_ISENABLER0 with priority 0. */
    sgi[0x400 / 4 + 27 / 4] = 0u;
    sgi[0x100 / 4] = 1u << 27;
    __asm__ volatile("dsb sy\nisb" ::: "memory");

    /* 2..4. Real virtual timer IRQ in all 3 controller states: no ic, ic without handler, ic with handler. */
    const struct {
        const char *name;
        int has_ic;
        int has_handler;
    } timer_cases[] = {
        {"vtimer PPI 27, no controller", 0, 0},
        {"vtimer PPI 27, controller without handler", 1, 0},
        {"vtimer PPI 27, controller with handler", 1, 1},
    };
    for (unsigned i = 0; i < 3u; ++i) {
        passthru[PASSTHRU_HANDLER_OFF / 8] = timer_cases[i].has_handler ? 0x1234ULL : 0ULL;
        fake_int_ctrl = timer_cases[i].has_ic ? (uint64_t)passthru : 0ULL;
        cpu_data[112 / 8] = 0ULL;
        timer_calls = 0;
        handed_intid = 0;
        last_irq_ret = 0xdeadbeefULL;
        unsigned prev = irq_count;
        __asm__ volatile("msr cntv_tval_el0, %0\nmsr cntv_ctl_el0, %1\nisb" ::"r"(1ULL), "r"(1ULL));
        int fired = wait_for_irq(prev);
        uint32_t rtc_pop = *(volatile uint32_t *)((uint8_t *)cpu_data + 112);
        bad += check_case(timer_cases[i].name, fired && irq_count == prev + 1u && timer_calls == 1u &&
                                                   last_irq_ret == 0ULL && handed_intid == 0u &&
                                                   rtc_pop == 0xffffffffu);
    }

    /* 5. Stray early-boot SPI 100 (ic == 0): must be EOI'd AND masked in GICD_ICENABLER (no storm!). */
    fake_int_ctrl = 0ULL;
    gicd[0x400 / 4 + 100 / 4] = 0u;
    *(volatile uint64_t *)(QEMU_GICD_PA + 0x6000UL + 100UL * 8UL) = 0ULL; /* GICD_IROUTER100 -> Aff0=0 */
    gicd[0x100 / 4 + 100 / 32] = 1u << (100u % 32u);                      /* GICD_ISENABLER */
    gicd[0x200 / 4 + 100 / 32] = 1u << (100u % 32u);                      /* GICD_ISPENDR */
    __asm__ volatile("dsb sy\nisb" ::: "memory");
    {
        unsigned prev = irq_count;
        handed_intid = 0;
        last_irq_ret = 0xdeadbeefULL;
        int fired = wait_for_irq(prev);
        uint32_t still_enabled = gicd[0x100 / 4 + 100 / 32] & (1u << (100u % 32u));
        bad += check_case("early SPI 100 masked in GICD_ICENABLER",
                          fired && irq_count == prev + 1u && last_irq_ret == 0ULL && handed_intid == 0u &&
                              still_enabled == 0u && last_crumb_id == GICV3_CRUMB_EARLY_OTHER &&
                              last_crumb_a0 == 100ULL);
    }

    /* 6. Stray early-boot PPI 30 (handler == 0): must be EOI'd AND masked in GICR_ICENABLER0. */
    passthru[PASSTHRU_HANDLER_OFF / 8] = 0ULL;
    fake_int_ctrl = (uint64_t)passthru;
    sgi[0x400 / 4 + 30 / 4] = 0u;
    sgi[0x100 / 4] = 1u << 30; /* GICR_ISENABLER0 */
    sgi[0x200 / 4] = 1u << 30; /* GICR_ISPENDR0 */
    __asm__ volatile("dsb sy\nisb" ::: "memory");
    {
        unsigned prev = irq_count;
        handed_intid = 0;
        last_irq_ret = 0xdeadbeefULL;
        int fired = wait_for_irq(prev);
        uint32_t still_enabled = sgi[0x100 / 4] & (1u << 30);
        bad += check_case("early PPI 30 masked in GICR_ICENABLER0",
                          fired && irq_count == prev + 1u && last_irq_ret == 0ULL && handed_intid == 0u &&
                              still_enabled == 0u);
    }

    /* 7. SPI 100 once AppleARMGICv3 handler exists: NOT eaten or masked, handed off to controller. */
    passthru[PASSTHRU_HANDLER_OFF / 8] = 0x1234ULL;
    fake_int_ctrl = (uint64_t)passthru;
    gicd[0x100 / 4 + 100 / 32] = 1u << (100u % 32u); /* re-enable SPI 100 */
    gicd[0x200 / 4 + 100 / 32] = 1u << (100u % 32u); /* pend SPI 100 */
    __asm__ volatile("dsb sy\nisb" ::: "memory");
    {
        unsigned prev = irq_count;
        handed_intid = 0;
        last_irq_ret = 0ULL;
        int fired = wait_for_irq(prev);
        uint32_t still_enabled = gicd[0x100 / 4 + 100 / 32] & (1u << (100u % 32u));
        bad += check_case("post-handler SPI 100 passed to AppleARMGICv3",
                          fired && irq_count == prev + 1u && last_irq_ret == (uint64_t)passthru &&
                              handed_intid == 100u && still_enabled != 0u);
    }

    /* 8. DW8250 UART hooks against a memory-backed 32-bit reg-shift=2 register block. */
    {
        volatile uint32_t dw[8] = {0};
        fake_pl011_va = (uint64_t)dw;
        int ok = malum_dw8250_tr0() == 0 && malum_dw8250_rr0() == 0;
        dw[0x14 / 4] = 0x20u; /* LSR.THRE */
        ok &= malum_dw8250_tr0() == 1;
        malum_dw8250_td0('M');
        ok &= dw[0] == 'M';
        dw[0x14 / 4] = 0x01u; /* LSR.DR */
        dw[0] = 0x15Au;
        ok &= malum_dw8250_rr0() == 1 && malum_dw8250_rd0() == 0x5A;
        bad += check_case("dw8250 UART hooks", ok);
    }

    print(bad ? "gicv3_ns_qemu: FAIL\n" : "gicv3_ns_qemu: PASS\n");
    register uint64_t x0 __asm__("x0") = 0x84000008ULL;
    register uint64_t x1 __asm__("x1") = bad ? 1ULL : 0ULL;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1));
}

__asm__(".section .text.boot, \"ax\"\n"
        ".global _start\n"
        "_start:\n"
        /* EL3: configure QEMU virt GICv3 with Security ON (DS=0), Group 1 NS enabled in GICD/GICR,
     * and ICC_IGRPEN1_EL1 explicitly OFF so malum_gicv3_ns_pe_fiq_init must enable it. */
        "  ldr x0, =0x08000000\n" /* GICD */
        "  mov w1, #0x33\n"       /* ARE_NS|ARE_S|EnableGrp1NS|EnableGrp0, DS=0 */
        "  str w1, [x0, #0x00]\n"
        "  mov w2, #0xffffffff\n"
        "  str w2, [x0, #0x84]\n" /* GICD_IGROUPR1..3 = Group 1 NS */
        "  str w2, [x0, #0x88]\n"
        "  str w2, [x0, #0x8c]\n"
        "  str wzr, [x0, #0xd04]\n" /* GICD_IGRPMODR1..3 = Non-Secure */
        "  str wzr, [x0, #0xd08]\n"
        "  str wzr, [x0, #0xd0c]\n"
        "  ldr x0, =0x080A0000\n" /* GICR0 RD_base */
        "  ldr w1, [x0, #0x14]\n" /* GICR_WAKER */
        "  bic w1, w1, #2\n"      /* clear ProcessorSleep */
        "  str w1, [x0, #0x14]\n"
        "1: ldr w1, [x0, #0x14]\n"
        "  tbnz w1, #2, 1b\n"       /* wait ChildrenAsleep == 0 */
        "  ldr x0, =0x080B0000\n"   /* GICR0 SGI_base */
        "  str w2, [x0, #0x80]\n"   /* GICR_IGROUPR0 = Group 1 NS */
        "  str wzr, [x0, #0xd00]\n" /* GICR_IGRPMODR0 = Non-Secure */
        "  dsb sy\n"
        "  mov x1, #0xf\n"
        "  msr S3_6_C12_C12_5, x1\n" /* ICC_SRE_EL3 = Enable|DIB|DFB|SRE */
        "  isb\n"
        "  mov x1, #0x501\n" /* SCR_EL3 = RW(10)|HCE(8)|NS(0) */
        "  msr scr_el3, x1\n"
        "  isb\n"
        "  msr S3_0_C12_C12_7, xzr\n" /* ICC_IGRPEN1_EL1 = 0 (OFF at start!) */
        "  isb\n"
        "  adr x1, el2_entry\n"
        "  msr elr_el3, x1\n"
        "  mov x1, #0x3c9\n" /* EL2h, DAIF masked */
        "  msr spsr_el3, x1\n"
        "  eret\n"
        "\n"
        "el2_entry:\n"
        "  adrp x0, el2_stack_top\n"
        "  add x0, x0, :lo12:el2_stack_top\n"
        "  mov sp, x0\n"
        "  mov x1, #0xf\n"
        "  msr S3_4_C12_C9_5, x1\n" /* ICC_SRE_EL2 = Enable|DIB|DFB|SRE */
        "  adr x1, el2_vectors\n"
        "  msr vbar_el2, x1\n"
        "  mov x1, #(1 << 31)\n" /* HCR_EL2 = RW (AArch64 EL1, native IRQs) */
        "  msr hcr_el2, x1\n"
        "  mov x1, #3\n"
        "  msr cnthctl_el2, x1\n"
        "  msr cntvoff_el2, xzr\n"
        "  isb\n"
        "  adr x1, el1_entry\n"
        "  msr elr_el2, x1\n"
        "  mov x1, #0x3c5\n" /* EL1h, DAIF masked */
        "  msr spsr_el2, x1\n"
        "  eret\n"
        "\n"
        "el1_entry:\n"
        "  adrp x0, stack_top\n"
        "  add x0, x0, :lo12:stack_top\n"
        "  mov sp, x0\n"
        "  adr x1, el1_vectors\n"
        "  msr vbar_el1, x1\n"
        "  isb\n"
        "  bl test_main\n"
        "2: wfi\n"
        "  b 2b\n"
        "\n"
        ".balign 2048\n"
        "el2_vectors:\n"
        "  .space 0x400\n" /* skip Current EL SP0/SPx */
        /* Lower EL AArch64 sync (HVC from EL1) @ +0x400 */
        "  stp x29, x30, [sp, #-32]!\n"
        "  stp x0, x1, [sp, #16]\n"
        "  bl el2_hvc_handler\n"
        "  ldp x0, x1, [sp, #16]\n"
        "  ldp x29, x30, [sp], #32\n"
        "  eret\n"
        "\n"
        ".balign 2048\n"
        "el1_vectors:\n"
        "  .space 0x280\n" /* Current EL SPx IRQ @ +0x280 */
        "  stp x0, x1, [sp, #-160]!\n"
        "  stp x2, x3, [sp, #16]\n"
        "  stp x4, x5, [sp, #32]\n"
        "  stp x6, x7, [sp, #48]\n"
        "  stp x8, x9, [sp, #64]\n"
        "  stp x10, x11, [sp, #80]\n"
        "  stp x12, x13, [sp, #96]\n"
        "  stp x14, x15, [sp, #112]\n"
        "  stp x16, x17, [sp, #128]\n"
        "  stp x29, x30, [sp, #144]\n"
        "  bl el1_irq_handler\n"
        "  ldp x29, x30, [sp, #144]\n"
        "  ldp x16, x17, [sp, #128]\n"
        "  ldp x14, x15, [sp, #112]\n"
        "  ldp x12, x13, [sp, #96]\n"
        "  ldp x10, x11, [sp, #80]\n"
        "  ldp x8, x9, [sp, #64]\n"
        "  ldp x6, x7, [sp, #48]\n"
        "  ldp x4, x5, [sp, #32]\n"
        "  ldp x2, x3, [sp, #16]\n"
        "  ldp x0, x1, [sp], #160\n"
        "  eret\n"
        "\n"
        ".bss\n"
        ".balign 16\n"
        ".space 16384\n"
        "el2_stack_top:\n"
        ".space 16384\n"
        "stack_top:\n"
        ".text\n");
