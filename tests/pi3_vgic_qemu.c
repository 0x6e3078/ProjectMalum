/* SPDX-License-Identifier: MIT */
/* Standalone QEMU raspi3b test exercising vgic_bcm2837.c on real hardware-modeled BCM2837 IRQs:
 * timer alone, unexpected local sources alone (Mailbox 0 + CNTHPIRQ), and both together.
 */
#include <stdint.h>
#include "pi3_layout.h"
#include "vgic_bcm2837.h"

#define ARM_LOCAL_TIMER_CTRL_REG (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0x40ULL))
#define ARM_LOCAL_MBOX_CTRL_REG (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0x50ULL))
#define ARM_LOCAL_IRQ_SRC_REG (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0x60ULL))
#define ARM_LOCAL_MBOX0_SET_REG (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0x80ULL))
#define ARM_LOCAL_MBOX0_CLR_REG (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0xC0ULL))

#define ESR_MMIO_RD32 ((0x24ULL << 26) | (1ULL << 24) | (2ULL << 22))
#define ESR_MMIO_WR32 (ESR_MMIO_RD32 | (1ULL << 6) | (2ULL << 16))

static volatile uint32_t g_phys_irqs = 0u;
static volatile uint32_t g_last_remaining = 0u;
static volatile uint32_t g_vtimer_irqs = 0u;
static volatile uint32_t g_last_iar = 1023u;

static void semihost_exit(uint64_t code) {
    uint64_t block[2] = {0x20026ULL, code};
    register uint64_t x0 __asm__("x0") = 0x20ULL;
    register uint64_t x1 __asm__("x1") = (uint64_t)(uintptr_t)block;
    __asm__ volatile("hlt #0xf000" : "+r"(x0) : "r"(x1) : "memory");
    for (;;)
        __asm__ volatile("wfe");
}

static uint64_t read_cntpct(void) {
    uint64_t v = 0;
    __asm__ volatile("isb\nmrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static uint64_t read_cntfrq(void) {
    uint64_t f = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 62500000ULL;
}

static void wait_ticks(uint64_t ticks) {
    uint64_t end = read_cntpct() + ticks;
    while (read_cntpct() < end) {
    }
}

static uint64_t el1_hvc(uint64_t a0, uint64_t a1, uint64_t a2) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2)::"memory");
    return x0;
}

static void vgic_write32(uint64_t ipa, uint32_t val) {
    (void)el1_hvc(1ULL, ipa, val);
}

static uint32_t vgic_read32(uint64_t ipa) {
    return (uint32_t)el1_hvc(2ULL, ipa, 0ULL);
}

void el2_handle_irq(TrapFrame *tf) {
    (void)tf;
    g_phys_irqs++;
    g_last_remaining = vgic_handle_phys_irq();
    if (g_last_remaining || g_phys_irqs > 64u) {
        semihost_exit(99ULL);
    }
}

void el2_handle_unhandled(TrapFrame *tf) {
    (void)tf;
    semihost_exit(98ULL);
}

void el2_handle_sync(TrapFrame *tf) {
    uint64_t esr = 0;
    __asm__ volatile("mrs %0, esr_el2" : "=r"(esr));
    uint32_t ec = (uint32_t)((esr >> 26) & 0x3fu);
    if (ec != 0x16u) semihost_exit(97ULL);

    uint64_t cmd = tf->x[0];
    uint64_t saved_elr = tf->elr;
    if (cmd == 1ULL) {
        (void)vgic_handle_mmio(tf, tf->x[1], ESR_MMIO_WR32);
        tf->elr = saved_elr;
        return;
    }
    if (cmd == 2ULL) {
        (void)vgic_handle_mmio(tf, tf->x[1], ESR_MMIO_RD32);
        tf->elr = saved_elr;
        return;
    }
    if (cmd == 3ULL) {
        uint64_t mode = tf->x[1];
        if (mode == 1ULL) {
            /* Unknown alone: Mailbox 0 + CNTHPIRQ without CNTVIRQ. */
            __asm__ volatile("msr cnthp_cval_el2, xzr\nmsr cnthp_ctl_el2, %0\nisb" ::"r"(1ULL));
            ARM_LOCAL_TIMER_CTRL_REG |= (1u << 2);
            ARM_LOCAL_MBOX_CTRL_REG |= 1u;
            ARM_LOCAL_MBOX0_SET_REG = 1u;
            __asm__ volatile("dsb sy\nisb" ::: "memory");
            tf->spsr &= ~(1ULL << 7);
        } else if (mode == 2ULL) {
            __asm__ volatile("msr cnthp_ctl_el2, xzr\nisb");
            ARM_LOCAL_MBOX0_CLR_REG = 1u;
            __asm__ volatile("dsb sy\nisb" ::: "memory");
        } else if (mode == 3ULL) {
            /* Both together: CNTVIRQ and Mailbox 0 asserted on return to EL1. */
            __asm__ volatile("msr cntv_cval_el0, xzr\nmsr cntv_ctl_el0, %0\nisb" ::"r"(1ULL));
            ARM_LOCAL_MBOX_CTRL_REG |= 1u;
            ARM_LOCAL_MBOX0_SET_REG = 1u;
            __asm__ volatile("dsb sy\nisb" ::: "memory");
            tf->spsr &= ~(1ULL << 7);
        }
        return;
    }
    if (cmd == 4ULL) {
        uint32_t last_src = 0, unk_cnt = 0, unk_mask = 0;
        vgic_phys_irq_stats(&last_src, &unk_cnt, &unk_mask);
        tf->x[0] = ((uint64_t)g_phys_irqs << 32) | last_src;
        tf->x[1] = ((uint64_t)unk_cnt << 32) | unk_mask;
        tf->x[2] = ((uint64_t)ARM_LOCAL_MBOX_CTRL_REG << 32) | ARM_LOCAL_TIMER_CTRL_REG;
        tf->x[3] = ((uint64_t)g_last_remaining << 32) | ARM_LOCAL_IRQ_SRC_REG;
        return;
    }
    semihost_exit(cmd ? cmd : 96ULL);
}

void el1_irq_handler(void) {
    uint32_t iar = vgic_read32(PI3_VGICC_IPA + 0x0cu);
    g_last_iar = iar;
    if ((iar & 0x3ffu) == 27u) {
        __asm__ volatile("msr cntv_ctl_el0, xzr\nisb");
        g_vtimer_irqs++;
    }
    if (iar < 1020u) vgic_write32(PI3_VGICC_IPA + 0x10u, iar);
}

static int wait_vtimer(uint32_t target) {
    uint64_t deadline = read_cntpct() + read_cntfrq() / 2u;
    while (g_vtimer_irqs < target) {
        if (read_cntpct() > deadline) return 0;
    }
    return 1;
}

static void fail(uint64_t stage) {
    (void)el1_hvc(stage, 0ULL, 0ULL);
}

static void read_stats(uint32_t *phys, uint32_t *last_src, uint32_t *unk_cnt, uint32_t *unk_mask,
                       uint32_t *timer_ctrl, uint32_t *mbox_ctrl, uint32_t *irq_src, uint32_t *rem) {
    register uint64_t x0 __asm__("x0") = 4ULL;
    register uint64_t x1 __asm__("x1") = 0ULL;
    register uint64_t x2 __asm__("x2") = 0ULL;
    register uint64_t x3 __asm__("x3") = 0ULL;
    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::"memory");
    *phys = (uint32_t)(x0 >> 32);
    *last_src = (uint32_t)x0;
    *unk_cnt = (uint32_t)(x1 >> 32);
    *unk_mask = (uint32_t)x1;
    *timer_ctrl = (uint32_t)x2;
    *mbox_ctrl = (uint32_t)(x2 >> 32);
    *irq_src = (uint32_t)x3;
    *rem = (uint32_t)(x3 >> 32);
}

extern char el1_vectors[];

void el1_main(void) {
    __asm__ volatile("msr vbar_el1, %0\nisb" ::"r"(el1_vectors));
    vgic_write32(PI3_VGICD_IPA + 0x000u, 1u);
    vgic_write32(PI3_VGICC_IPA + 0x000u, 1u);
    vgic_write32(PI3_VGICC_IPA + 0x004u, 0xffu);
    vgic_write32(PI3_VGICD_IPA + 0x100u, 1u << 27);

    uint32_t phys = 0, last_src = 0, unk_cnt = 0, unk_mask = 0, tctrl = 0, mctrl = 0, src = 0, rem = 0;

    /* 1. Timer alone: delivery and EOI re-enable across two ticks. */
    __asm__ volatile("msr cntv_tval_el0, %0\nmsr cntv_ctl_el0, %1\nisb" ::"r"(1000ULL), "r"(1ULL));
    __asm__ volatile("msr daifclr, #2\nisb");
    if (!wait_vtimer(1u)) fail(10ULL);
    __asm__ volatile("msr daifset, #2\nisb");
    read_stats(&phys, &last_src, &unk_cnt, &unk_mask, &tctrl, &mctrl, &src, &rem);
    if (g_last_iar != 27u || phys != 1u || unk_cnt != 0u || unk_mask != 0u || !(tctrl & (1u << 3)))
        fail(11ULL);

    __asm__ volatile("msr cntv_tval_el0, %0\nmsr cntv_ctl_el0, %1\nisb" ::"r"(1000ULL), "r"(1ULL));
    __asm__ volatile("msr daifclr, #2\nisb");
    if (!wait_vtimer(2u)) fail(12ULL);
    __asm__ volatile("msr daifset, #2\nisb");
    read_stats(&phys, &last_src, &unk_cnt, &unk_mask, &tctrl, &mctrl, &src, &rem);
    if (phys != 2u || unk_cnt != 0u || !(tctrl & (1u << 3))) fail(13ULL);

    /* 2. Unknown alone: Mailbox 0 + CNTHPIRQ masked on first IRQ without repeated loop or PPI 27. */
    (void)el1_hvc(3ULL, 1ULL, 0ULL);
    wait_ticks(read_cntfrq() / 200u);
    __asm__ volatile("msr daifset, #2\nisb");
    (void)el1_hvc(3ULL, 2ULL, 0ULL);
    read_stats(&phys, &last_src, &unk_cnt, &unk_mask, &tctrl, &mctrl, &src, &rem);
    if (phys != 3u || g_vtimer_irqs != 2u || unk_cnt != 1u || unk_mask != ((1u << 4) | (1u << 2)) ||
        (tctrl & (1u << 2)) || (mctrl & 1u) || src != 0u || rem != 0u) {
        fail(20ULL);
    }

    /* 3. Timer + unknown together: unknown masked, timer delivered, EOI re-enables only CNTVIRQ. */
    (void)el1_hvc(3ULL, 3ULL, 0ULL);
    if (!wait_vtimer(3u)) fail(30ULL);
    wait_ticks(read_cntfrq() / 200u);
    __asm__ volatile("msr daifset, #2\nisb");
    (void)el1_hvc(3ULL, 2ULL, 0ULL);
    read_stats(&phys, &last_src, &unk_cnt, &unk_mask, &tctrl, &mctrl, &src, &rem);
    if (phys != 4u || g_last_iar != 27u || last_src != ((1u << 3) | (1u << 4)) || unk_cnt != 2u ||
        unk_mask != ((1u << 4) | (1u << 2)) || !(tctrl & (1u << 3)) || (tctrl & (1u << 2)) || (mctrl & 1u) ||
        rem != 0u) {
        fail(31ULL);
    }

    /* Verify virtual timer still fires cleanly after combined handling. */
    __asm__ volatile("msr cntv_tval_el0, %0\nmsr cntv_ctl_el0, %1\nisb" ::"r"(1000ULL), "r"(1ULL));
    __asm__ volatile("msr daifclr, #2\nisb");
    if (!wait_vtimer(4u)) fail(32ULL);
    __asm__ volatile("msr daifset, #2\nisb");
    read_stats(&phys, &last_src, &unk_cnt, &unk_mask, &tctrl, &mctrl, &src, &rem);
    if (phys != 5u || unk_cnt != 2u) fail(33ULL);

    semihost_exit(0ULL);
}

extern char el1_start[];

void el2_main(void) {
    vgic_init();
    __asm__ volatile("msr cnthctl_el2, %0\nmsr cntvoff_el2, xzr\nmsr cptr_el2, %1" ::"r"(3ULL),
                     "r"(0x33ffULL));
    __asm__ volatile("msr hcr_el2, %0\nisb" ::"r"((1ULL << 31) | (1ULL << 4)));
    __asm__ volatile("msr elr_el2, %0\nmsr spsr_el2, %1\nisb\neret" ::"r"(el1_start), "r"(0x3c5ULL));
}

__asm__(".section .text.boot, \"ax\"\n"
        ".global _start\n"
        "_start:\n"
        "  mrs x10, mpidr_el1\n"
        "  and x10, x10, #0xff\n"
        "  cbz x10, 1f\n"
        "0: wfe\n"
        "  b 0b\n"
        "1: ldr x0, =0x0007f000\n"
        "  mov sp, x0\n"
        "  adr x0, el2_vectors\n"
        "  msr vbar_el2, x0\n"
        "  adrp x0, __bss_start\n"
        "  add x0, x0, :lo12:__bss_start\n"
        "  adrp x1, __bss_end\n"
        "  add x1, x1, :lo12:__bss_end\n"
        "2: cmp x0, x1\n"
        "  b.hs 3f\n"
        "  stp xzr, xzr, [x0], #16\n"
        "  b 2b\n"
        "3: bl el2_main\n"
        "  b 0b\n"
        ".macro SAVE_FRAME\n"
        "  sub sp, sp, #272\n"
        "  stp x0, x1, [sp, #0]\n  stp x2, x3, [sp, #16]\n  stp x4, x5, [sp, #32]\n"
        "  stp x6, x7, [sp, #48]\n  stp x8, x9, [sp, #64]\n  stp x10, x11, [sp, #80]\n"
        "  stp x12, x13, [sp, #96]\n  stp x14, x15, [sp, #112]\n  stp x16, x17, [sp, #128]\n"
        "  stp x18, x19, [sp, #144]\n  stp x20, x21, [sp, #160]\n  stp x22, x23, [sp, #176]\n"
        "  stp x24, x25, [sp, #192]\n  stp x26, x27, [sp, #208]\n  stp x28, x29, [sp, #224]\n"
        "  mrs x0, elr_el2\n  mrs x1, spsr_el2\n"
        "  stp x30, x0, [sp, #240]\n  str x1, [sp, #256]\n"
        ".endm\n"
        ".macro RESTORE_FRAME\n"
        "  ldr x1, [sp, #256]\n  ldp x30, x0, [sp, #240]\n"
        "  msr spsr_el2, x1\n  msr elr_el2, x0\n"
        "  ldp x28, x29, [sp, #224]\n  ldp x26, x27, [sp, #208]\n  ldp x24, x25, [sp, #192]\n"
        "  ldp x22, x23, [sp, #176]\n  ldp x20, x21, [sp, #160]\n  ldp x18, x19, [sp, #144]\n"
        "  ldp x16, x17, [sp, #128]\n  ldp x14, x15, [sp, #112]\n  ldp x12, x13, [sp, #96]\n"
        "  ldp x10, x11, [sp, #80]\n  ldp x8, x9, [sp, #64]\n  ldp x6, x7, [sp, #48]\n"
        "  ldp x4, x5, [sp, #32]\n  ldp x2, x3, [sp, #16]\n  ldp x0, x1, [sp, #0]\n"
        "  add sp, sp, #272\n"
        "  eret\n"
        ".endm\n"
        ".balign 2048\n"
        "el2_vectors:\n"
        ".rept 8\n .balign 128\n b el2_bad\n.endr\n"
        ".balign 128\n b el2_sync\n"
        ".balign 128\n b el2_irq\n"
        ".rept 6\n .balign 128\n b el2_bad\n.endr\n"
        "el2_sync: SAVE_FRAME\n mov x0, sp\n bl el2_handle_sync\n RESTORE_FRAME\n"
        "el2_irq: SAVE_FRAME\n mov x0, sp\n bl el2_handle_irq\n RESTORE_FRAME\n"
        "el2_bad: SAVE_FRAME\n mov x0, sp\n bl el2_handle_unhandled\n b 0b\n"
        ".global el1_start\n"
        "el1_start:\n"
        "  ldr x0, =el1_stack_top\n"
        "  mov sp, x0\n"
        "  bl el1_main\n"
        "  b .\n"
        ".balign 2048\n"
        "el1_vectors:\n"
        ".rept 5\n .balign 128\n b .\n.endr\n"
        ".balign 128\n"
        "  sub sp, sp, #192\n"
        "  stp x0, x1, [sp, #0]\n  stp x2, x3, [sp, #16]\n  stp x4, x5, [sp, #32]\n"
        "  stp x6, x7, [sp, #48]\n  stp x8, x9, [sp, #64]\n  stp x10, x11, [sp, #80]\n"
        "  stp x12, x13, [sp, #96]\n  stp x14, x15, [sp, #112]\n  stp x16, x17, [sp, #128]\n"
        "  stp x18, x30, [sp, #144]\n"
        "  mrs x0, elr_el1\n  mrs x1, spsr_el1\n  stp x0, x1, [sp, #160]\n"
        "  bl el1_irq_handler\n"
        "  ldp x0, x1, [sp, #160]\n  msr elr_el1, x0\n  msr spsr_el1, x1\n"
        "  ldp x18, x30, [sp, #144]\n  ldp x16, x17, [sp, #128]\n  ldp x14, x15, [sp, #112]\n"
        "  ldp x12, x13, [sp, #96]\n  ldp x10, x11, [sp, #80]\n  ldp x8, x9, [sp, #64]\n"
        "  ldp x6, x7, [sp, #48]\n  ldp x4, x5, [sp, #32]\n  ldp x2, x3, [sp, #16]\n"
        "  ldp x0, x1, [sp, #0]\n  add sp, sp, #192\n  eret\n"
        ".bss\n.balign 16\n.space 16384\nel1_stack_top:\n.text\n");
