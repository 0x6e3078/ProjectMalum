/* SPDX-License-Identifier: MIT */
/* EL1 payload that runs under boards/raspberry-pi-5/boot/malum_el2.{S,c} on qemu-system-aarch64 -M virt,gic-version=2 with four
 * Cortex-A76 cores. tests/test_el2_irq.py builds it once per case and passes what EL2 must have chosen:
 *   EXPECT_NATIVE 1  every core takes its interrupts itself: WFI never enters EL2
 *   EXPECT_NATIVE 0  the relay: WFI traps, by malum_native_irq=0 or because the delivery check failed
 *   DEAF 1           ISR_EL1 stays 0 for EL2's reads (see the test), so waking up depends on the relay's pulse
 * The MMU stays off. */
#include <stdint.h>

#define GICD ((volatile uint32_t *)0x08000000UL)
#define GICC ((volatile uint32_t *)0x08010000UL)
#define UART ((volatile uint32_t *)0x09000000UL)
#define ABI ((volatile uint64_t *)0x46d1e000UL) /* SHIM_ABI_PA */
#define ABI_MAGIC 0x32534e4350415254ULL
#define SPI 40u

extern char payload_secondary[];
/* Placed at BOOT_CMDLINE_PA by the linker script. */
__attribute__((section(".cmdline"), used)) const char cmdline[1024] = CMDLINE;
__attribute__((section(".abi"), used)) uint64_t abi_words[20] = {ABI_MAGIC};

static volatile uint32_t taken[4], last[4], done[4];

struct hvc {
    uint64_t x0, x1, x2, x3;
};

static struct hvc hvc(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    register uint64_t x0 __asm__("x0") = a;
    register uint64_t x1 __asm__("x1") = b;
    register uint64_t x2 __asm__("x2") = c;
    register uint64_t x3 __asm__("x3") = d;
    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : : "memory");
    return (struct hvc){x0, x1, x2, x3};
}

static uint64_t now(void) {
    uint64_t v;
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static unsigned cpu(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(v));
    return v & 3u;
}

static void print(const char *s) {
    for (; *s; ++s)
        *UART = (uint32_t)*s;
}

static void fail(const char *what, uint64_t v) {
    print("\nel2_irq: FAIL ");
    print(what);
    print(" 0x");
    for (int i = 60; i >= 0; i -= 4)
        *UART = (uint32_t) "0123456789abcdef"[(v >> i) & 15u];
    print("\n");
    hvc(0x84000008u, 0, 0, 0);
    for (;;)
        __asm__ volatile("wfi");
}

/* The IRQ vector. Same order as malum_gicv2_sleh_irq_hook(): acknowledge the relay first, if there is one. */
void payload_irq(void) {
    const unsigned c = cpu();
    if (ABI[8] != 1u) hvc(0x77770007u, 0, 0, 0);
    const uint32_t iar = GICC[3], id = iar & 0x3ffu;
    if (id >= 1020u) return;
    if (id == 27u) __asm__ volatile("msr cntv_ctl_el0, xzr\nisb");
    last[c] = id;
    ++taken[c];
    GICC[4] = iar;
}

/* machine_idle(): WFI with IRQs masked, then open the window. */
static void idle_until(uint32_t want, const char *what) {
    const unsigned c = cpu();
    const uint32_t before = taken[c];
    const uint64_t start = now();
    while (taken[c] == before) {
        __asm__ volatile("dsb sy\nwfi\nmsr daifclr, #2\nisb\nmsr daifset, #2");
        if (now() - start > 24000000u) fail(what, last[c]);
    }
    if (last[c] != want) fail(what, last[c]);
}

static void timer(uint64_t ticks) {
    __asm__ volatile("msr cntv_cval_el0, %0\nmsr cntv_ctl_el0, %1\nisb" ::"r"(now() + ticks), "r"(1UL));
}

static void check_cpu(void) {
    const unsigned c = cpu();
    for (int i = 0; i < 20; ++i) {
        timer(24000); /* 1 ms */
        idle_until(27u, "timer");
    }
    GICD[0xf00 / 4] = 2u << 24 | 0x8001u;
    __asm__ volatile("dsb sy");
    idle_until(1u, "sgi");

    const struct hvc st = hvc(0x77770020u, c, 0, 0);
    const uint64_t want = EXPECT_NATIVE ? (c ? 0xdu : 0x1du) : 0u;
    if (st.x0 != 0) fail("stats call", st.x0);
    if (EXPECT_NATIVE && st.x1 != want) fail("mode", st.x1);
    if (!EXPECT_NATIVE && (st.x1 & 1u)) fail("mode", st.x1);
    if (EXPECT_NATIVE ? (st.x2 | st.x3) != 0 : st.x3 == 0) fail("wfi traps", st.x3);
    /* A working nIRQ can still lose the race between the relay's ISR_EL1 and GICC_HPPIR reads, so the forced
     * relay may count a few. */
    if (DEAF && st.x2 < 10u) fail("relayed", st.x2);
}

void payload_secondary_main(void) {
    const unsigned c = cpu();
    GICC[1] = 0xffu;
    check_cpu();
    done[c] = 1;
    for (;;)
        __asm__ volatile("wfi");
}

void payload_main(void) {
    uint64_t isr;
    __asm__ volatile("mrs %0, isr_el1" : "=r"(isr));
    if (isr) fail("left pending", isr);
    if ((GICC[6] & 0x3ffu) != 1023u) fail("left pending in the GIC", GICC[6]);
    if (GICC[5] != 0xffu) fail("left active", GICC[5]);
    if (GICD[0x104 / 4] & 1u) fail("left enabled", GICD[0x104 / 4]);
    if (ABI[8] != EXPECT_NATIVE) fail("shim switch", ABI[8]);
    if (hvc(0x77770020u, 4, 0, 0).x0 != (uint64_t)-2) fail("stats range", 4);
    check_cpu();

    /* An SPI registered the way the drivers do it, taken by this core. */
    if (hvc(0x77770008u, SPI, 1, 0).x0 != 0) fail("route", SPI);
    if (((volatile uint8_t *)GICD)[0x800 + SPI] != 0xf) fail("targets", GICD[0x828 / 4]);
    GICD[(0x100 + SPI / 32 * 4) / 4] = 1u << (SPI % 32);
    GICD[(0x200 + SPI / 32 * 4) / 4] = 1u << (SPI % 32);
    __asm__ volatile("dsb sy");
    idle_until(SPI, "spi");
    /* QEMU keeps it pending for the other targets; on GIC-400 the first acknowledge clears it for all. */
    GICD[(0x180 + SPI / 32 * 4) / 4] = 1u << (SPI % 32);
    GICD[(0x280 + SPI / 32 * 4) / 4] = 1u << (SPI % 32);
    __asm__ volatile("dsb sy");

    for (uint64_t c = 1; c < 4; ++c) {
        if (hvc(0xc4000003u, c, (uint64_t)payload_secondary, c).x0 != 0) fail("cpu_on", c);
        const uint64_t start = now();
        while (!done[c])
            if (now() - start > 24000000u * 5) fail("secondary", c);
    }
    if (ABI[8] != EXPECT_NATIVE) fail("shim switch after CPU_ON", ABI[8]);
    print("\nel2_irq: PASS\n");
    hvc(0x84000008u, 0, 0, 0);
    for (;;)
        __asm__ volatile("wfi");
}

__asm__(".section .payload, \"ax\"\n"
        ".global payload_start\n"
        "payload_start:\n"
        "  mov x19, xzr\n"
        "  b 1f\n"
        ".global payload_secondary\n"
        "payload_secondary:\n"
        "  mov x19, x0\n"
        "1: ldr x1, =payload_stacks\n"
        "  add x2, x19, #1\n"
        "  add x1, x1, x2, lsl #14\n"
        "  mov sp, x1\n"
        "  adr x1, payload_vectors\n"
        "  msr vbar_el1, x1\n"
        "  isb\n"
        "  cbnz x19, 2f\n"
        "  bl payload_main\n"
        "2: bl payload_secondary_main\n"
        ".balign 2048\n"
        "payload_vectors:\n"
        ".rept 5\n .balign 128\n b .\n.endr\n"
        ".balign 128\n" /* current EL, SPx, IRQ */
        "  sub sp, sp, #192\n"
        "  stp x0, x1, [sp]\n  stp x2, x3, [sp, #16]\n  stp x4, x5, [sp, #32]\n  stp x6, x7, [sp, #48]\n"
        "  stp x8, x9, [sp, #64]\n  stp x10, x11, [sp, #80]\n  stp x12, x13, [sp, #96]\n"
        "  stp x14, x15, [sp, #112]\n  stp x16, x17, [sp, #128]\n  stp x18, x30, [sp, #144]\n"
        "  mrs x0, elr_el1\n  mrs x1, spsr_el1\n  stp x0, x1, [sp, #160]\n"
        "  b payload_irq_tail\n"
        ".rept 10\n .balign 128\n b .\n.endr\n"
        "payload_irq_tail:\n"
        "  bl payload_irq\n"
        "  ldp x0, x1, [sp, #160]\n  msr elr_el1, x0\n  msr spsr_el1, x1\n"
        "  ldp x18, x30, [sp, #144]\n  ldp x16, x17, [sp, #128]\n  ldp x14, x15, [sp, #112]\n"
        "  ldp x12, x13, [sp, #96]\n  ldp x10, x11, [sp, #80]\n  ldp x8, x9, [sp, #64]\n"
        "  ldp x6, x7, [sp, #48]\n  ldp x4, x5, [sp, #32]\n  ldp x2, x3, [sp, #16]\n  ldp x0, x1, [sp]\n"
        "  add sp, sp, #192\n"
        "  eret\n"
        ".ltorg\n"
        ".section .payload_bss, \"aw\", %nobits\n"
        ".balign 16\n"
        "payload_stacks: .skip 65536\n"
        ".text\n");
