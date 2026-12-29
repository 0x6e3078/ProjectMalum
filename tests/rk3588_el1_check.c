/* SPDX-License-Identifier: MIT
 *
 * Stands in for the kernel in tests/test_rk3588_boot.py: started by drivers/experimental/rk3588/boot/, it checks at EL1 what
 * macOS relies on, and ends the machine through the EL2 stub's PSCI call. */
#include "rk3588_uart.h"

__asm__(
    ".section .text.head, \"ax\"\n"
    ".global _start\n"
    "_start: adrp x1, stack_end\n"
    "add x1, x1, :lo12:stack_end\n"
    "mov sp, x1\n"
    "b check\n"
    /* call(x0 to x3 in x[], 0 for HVC and 1 for SMC): the other registers have to come back as they were */
    ".text\n"
    "call: stp x29, x30, [sp, #-112]!\n"
    "stp x19, x20, [sp, #16]\n stp x21, x22, [sp, #32]\n stp x23, x24, [sp, #48]\n"
    "stp x25, x26, [sp, #64]\n stp x27, x28, [sp, #80]\n str x0, [sp, #96]\n"
    "mov x5, x1\n"
    ".irp n, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30\n"
    "mov x\\n, #\\n * 97\n"
    ".endr\n"
    "ldp x2, x3, [x0, #16]\n ldp x0, x1, [x0]\n"
    "mov x4, #4 * 97\n"
    "cbnz x5, 1f\n hvc #0\n b 2f\n"
    "1: smc #0\n"
    "2: mov x5, #0\n"
    ".irp n, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, "
    "30\n"
    "sub x\\n, x\\n, #\\n * 97\n orr x5, x5, x\\n\n"
    ".endr\n"
    "ldr x4, [sp, #96]\n str x0, [x4]\n mov x0, x5\n"
    "ldp x19, x20, [sp, #16]\n ldp x21, x22, [sp, #32]\n ldp x23, x24, [sp, #48]\n"
    "ldp x25, x26, [sp, #64]\n ldp x27, x28, [sp, #80]\n ldp x29, x30, [sp], #112\n ret\n"
    ".bss\n .balign 16\n .space 8192\n stack_end:\n .text\n");

uint64_t call(uint64_t x[4], uint64_t smc);
void check(uint64_t boot_args);

static uint32_t g_wrong;
static void is(const char *what, uint64_t got, uint64_t want) {
    if (got == want) return;
    ++g_wrong;
    uart_puts("WRONG ");
    uart_puts(what);
    uart_puts(": ");
    uart_hex(got);
    uart_puts("\n");
}

#define READ(name)                                                                                           \
    ({                                                                                                       \
        uint64_t v_ = 1;                                                                                     \
        __asm__ volatile("mrs %0, " name : "=r"(v_));                                                        \
        v_;                                                                                                  \
    })

void check(uint64_t boot_args) {
    static const struct {
        uint64_t function, argument, answer;
    } calls[] = {
        {0x84000000u, 0, 0x00010001u},  /* PSCI_VERSION */
        {0x8400000au, 0x84000008u, 0},  /* PSCI_FEATURES: off, */
        {0x8400000au, 0x84000009u, 0},  /* restart, */
        {0x8400000au, 0xc4000003u, -1}, /* no other CPUs */
        {0xc4000003u, 1, -1},
        {0xc1000005u, 1, 0}, /* pointer authentication keys: the kernel stops if this is not 0 */
        {0x77770001u, 1, 0}, /* the EL1 shim's */
        {0x77770002u, 1, 0},
        {0x77770003u, 1, 0},
        {0x77770007u, 1, 0},
        {0x77770008u, 1, 0},
        {0x8300ff01u, 0, -1}, /* which hypervisor */
        {0x12345678u, 0, -1},
    };
    is("boot_args", boot_args, BOOT_ARGS_PA);
    is("exception level", READ("CurrentEL"), 1u << 2);
    is("MMU and caches off", READ("sctlr_el1") & 0x1005u, 0);
    is("cpu number", READ("mpidr_el1"), 0x80000000u);
    for (uint32_t smc = 0; smc < 2u; ++smc)
        for (uint32_t i = 0; i < sizeof(calls) / sizeof(calls[0]); ++i) {
            uint64_t x[4] = {calls[i].function, calls[i].argument, 2, 3};
            is("registers after a call", call(x, smc), 0);
            is("answer", x[0], calls[i].answer);
        }
    /* What an exception at EL2 would stop */
    is("GIC registers", READ("S3_0_C12_C12_5") & 1u, 1);         /* ICC_SRE_EL1 */
    is("interrupts of group 1", READ("S3_0_C12_C12_7") & 1u, 0); /* ICC_IGRPEN1_EL1 */
    /* Both can be written in QEMU, so 0 means that the EL2 stub took the write */
    __asm__ volatile("msr S3_0_C12_C8_3, %0" ::"r"(7ULL)); /* ICC_BPR0_EL1 */
    is("ICC_BPR0_EL1", READ("S3_0_C12_C8_3"), 0);
    __asm__ volatile("msr S3_0_C12_C12_6, %0" ::"r"(1ULL)); /* ICC_IGRPEN0_EL1 */
    is("ICC_IGRPEN0_EL1", READ("S3_0_C12_C12_6"), 0);
    (void)READ("cntpct_el0");
    __asm__ volatile("msr cntp_ctl_el0, xzr");
    __asm__ volatile("fmov d0, xzr" ::: "v0");
    is("event counters", READ("pmcr_el0") >> 11 & 31u, COUNTERS);
    /* A register of Apple's own */
    is("another maker's register", READ("S3_7_C15_C0_0"), 0);
    __asm__ volatile("msr S3_7_C15_C0_0, xzr");
    uart_puts("EL1: device tree ");
    uart_hex(*(const volatile uint64_t *)FDT_PA);
    uart_puts(" ");
    uart_hex(*(const volatile uint64_t *)(FDT_PA + 0x1230u));
    uart_puts("\n");
    uart_puts(g_wrong ? "EL1: FAILED\n" : "EL1: good\n");
    uint64_t off[4] = {0x84000008u};
    (void)call(off, 0);
    uart_puts("EL1: still on\n");
}
