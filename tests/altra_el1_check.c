// SPDX-License-Identifier: MIT
/* Stands in for macOS's kernel in test_altra_boot.py: starts the other CPUs, sends each 200 SGIs, and takes the timer as a Group 0
 * FIQ. All of that passes through the Altra's EL2 stub. */
#include <stdint.h>

#define CPUS 4u
#define ROUNDS 200u
#define TIMER 27u /* the virtual timer's PPI */
#define READ(name)                                                                                           \
    ({                                                                                                       \
        uint64_t v_;                                                                                         \
        __asm__ volatile("mrs %0, " #name : "=r"(v_));                                                       \
        v_;                                                                                                  \
    })
#define WRITE(name, value) __asm__ volatile("msr " #name ", %0\nisb" ::"r"((uint64_t)(value)))

extern char other_cpu[];
void check(const uint64_t *boot_args);
void other(uint64_t argument);
static volatile uint32_t g_up[CPUS], g_got[CPUS];

__asm__(".section .text.head, \"ax\"\n"
        ".global _start\n"
        "_start:\n"
        "    adrp x1, stacks\n"
        "    add x1, x1, #4096\n"
        "    mov sp, x1\n"
        "    b check\n"
        ".global other_cpu\n"
        "other_cpu:\n"
        "    mrs x2, mpidr_el1\n"
        "    and x2, x2, #0xff\n"
        "    adrp x1, stacks\n"
        "    add x2, x2, #1\n"
        "    add x1, x1, x2, lsl #12\n"
        "    mov sp, x1\n"
        "    b other\n"
        ".bss\n"
        ".balign 4096\n"
        "stacks: .space 4096 * 4\n"
        ".text\n");

static void put(const char *s) {
    while (*s)
        *(volatile uint32_t *)UART_BASE = (uint8_t)*s++;
}

static void put_number(const char *name, uint64_t v) {
    put(name);
    for (int shift = 60; shift >= 0; shift -= 4)
        *(volatile uint32_t *)UART_BASE = "0123456789abcdef"[v >> shift & 15u];
    put("\n");
}

static uint64_t hypervisor(uint64_t f, uint64_t a, uint64_t b, uint64_t c) {
    register uint64_t x0 __asm__("x0") = f, x1 __asm__("x1") = a, x2 __asm__("x2") = b, x3 __asm__("x3") = c;
    __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}

static uint64_t sgi_page(void) {
    return GICR_BASE + (READ(mpidr_el1) & 0xffu) * 0x20000u + 0x10000u;
}

static void interrupts_on(uint32_t which) {
    *(volatile uint32_t *)(sgi_page() + 0x080) = 0xffffffffu; /* GICR_IGROUPR0: as on the Altra, no Group 0 for us */
    *(volatile uint32_t *)(sgi_page() + 0x100) = which;       /* GICR_ISENABLER0 */
    WRITE(S3_0_C4_C6_0, 0xff);                                /* ICC_PMR_EL1 */
    WRITE(S3_0_C12_C12_6, 1);                                 /* ICC_IGRPEN0_EL1 */
    WRITE(S3_0_C12_C12_7, 1);                                 /* ICC_IGRPEN1_EL1 */
}

void other(uint64_t argument) {
    const uint64_t cpu = READ(mpidr_el1) & 0xffu;
    interrupts_on(0xffffu);
    g_up[cpu] = argument == 0x100u + cpu ? 1u : 2u;
    for (;;) {
        __asm__ volatile("dsb sy\nwfi");
        const uint64_t intid = READ(S3_0_C12_C12_0); /* ICC_IAR1_EL1 */
        if (intid >= 1020u) continue;
        WRITE(S3_0_C12_C12_1, intid); /* ICC_EOIR1_EL1 */
        if (intid == 3u) g_got[cpu]++;
    }
}

static const char *timer(void) {
    for (uint32_t i = 0; i < 3u; ++i) { /* a second one only comes if the first was ended in the real GIC, too */
        WRITE(cntv_tval_el0, 1000);
        WRITE(cntv_ctl_el0, 1);
        while (!(READ(isr_el1) & (1u << 6))) /* a pending FIQ; they are masked */
            __asm__ volatile("yield");
        const uint64_t intid = READ(S3_0_C12_C8_0); /* ICC_IAR0_EL1 */
        WRITE(cntv_ctl_el0, 0);
        WRITE(S3_0_C12_C8_1, intid); /* ICC_EOIR0_EL1 */
        if (intid != TIMER) return "the FIQ is not the timer's\n";
    }
    return 0;
}

static const char *run(void) {
    if (hypervisor(0x84000000u, 0, 0, 0) != 0x10001u) return "PSCI_VERSION\n";
    if (hypervisor(0xc1000005u, 0, 0, 0) != 0u) return "Apple's call\n";
    if (hypervisor(0xc4000003u, 99, 0, 0) != (uint64_t)-2) return "CPU_ON of a CPU that is not there\n";
    interrupts_on(0xffffu | 1u << TIMER);
    for (uint64_t cpu = 1; cpu < CPUS; ++cpu) {
        if (hypervisor(0xc4000003u, cpu, (uint64_t)other_cpu, 0x100u + cpu) != 0u) return "CPU_ON\n";
        while (g_up[cpu] == 0u)
            __asm__ volatile("yield");
        if (g_up[cpu] != 1u) return "CPU_ON's argument\n";
    }
    for (uint32_t round = 1; round <= ROUNDS; ++round) {
        for (uint64_t cpu = 1; cpu < CPUS; ++cpu)
            WRITE(S3_0_C12_C11_5, 3u << 24 | 1u << cpu); /* ICC_SGI1R_EL1 */
        for (uint64_t cpu = 1; cpu < CPUS; ++cpu)
            while (g_got[cpu] != round)
                __asm__ volatile("yield");
    }
    return timer();
}

void check(const uint64_t *boot_args) {
    put_number("EL1 boot_args.physBase ", boot_args[2]);
    put_number("EL1 clock ", *(volatile uint32_t *)CLOCK);
    put_number("EL1 VMPIDR ", READ(mpidr_el1));
    const char *const wrong = run();
    put(wrong ? "EL1 FAILED: " : "EL1 PASSED\n");
    if (wrong) put(wrong);
    hypervisor(0x84000008u, 0, 0, 0);
    for (;;)
        __asm__ volatile("wfi");
}
