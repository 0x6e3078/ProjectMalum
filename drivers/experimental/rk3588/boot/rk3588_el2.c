/* SPDX-License-Identifier: MIT
 *
 * What stays at EL2 under macOS on an RK3588.
 *
 * Apple built this kernel for a virtual machine, so it calls a hypervisor. On this chip there is little for one to do: the
 * GICv3 gives interrupts to EL1 directly, memory is not translated a second time, and TF-A at EL3 switches the board off. What
 * is left: let EL1 have the timer, the interrupt controller's registers and the counters, pass PSCI on to TF-A, and answer the
 * calls of Apple's kernel and of the EL1 shim (core/kernel/malum_el1_shim.c).
 *
 * One core: the kernel's device tree has one CPU, the Cortex-A55 that the boot loader runs on. The MMU is off here, so all memory is
 * Device memory: no unaligned access and no atomics (-mstrict-align).
 *
 * Arm describes the registers in DDI 0487 and IHI 0069, and PSCI in DEN0022. */
#include "rk3588_uart.h"

#define TAG "[RK3588-EL2] "
#define STR_(x) #x
#define STR(x) STR_(x)
#define READ(name)                                                                                           \
    ({                                                                                                       \
        uint64_t v_;                                                                                         \
        __asm__ volatile("mrs %0, " STR(name) : "=r"(v_));                                                   \
        v_;                                                                                                  \
    })
#define WRITE(name, value) __asm__ volatile("msr " STR(name) ", %0" ::"r"((uint64_t)(value)))

#define ICC_SRE_EL2 S3_4_C12_C9_5
#define ICC_IGRPEN1_EL1 S3_0_C12_C12_7
#define ICH_HCR_EL2 S3_4_C12_C11_0

#define HCR_TSC (1ULL << 19)   /* SMC from EL1 comes here */
#define HCR_TIDCP (1ULL << 20) /* and so do registers that are not Arm's: Apple's own */
#define HCR_RW (1ULL << 31)    /* EL1 is 64-bit */
#define ICH_HCR_TALL0 (1u << 11) /* the GIC's registers for Group 0, used at EL1, come here */

#define PSCI_VERSION 0x84000000u
#define PSCI_SYSTEM_OFF 0x84000008u
#define PSCI_SYSTEM_RESET 0x84000009u
#define PSCI_FEATURES 0x8400000au
#define PSCI_1_1 0x00010001u
#define WHICH_HYPERVISOR 0x8300ff01u /* the identity of Apple's own: the kernel does without */
#define NOT_SUPPORTED (~0ULL)

/* The EL1 shim's calls */
#define SHIM_UNHANDLED 0x77770001u /* pc, instruction, physical address: a program gets SIGILL */
#define SHIM_REWROTE 0x77770002u   /* pc, instruction, words replaced on its page */
#define SHIM_NOTE 0x77770003u      /* number, two values */
#define SHIM_RELAYS 0x77770007u    /* this one and the next: only for a GIC that cannot interrupt EL1 */
#define SHIM_RELAY_SET 0x77770008u

struct regs {
    uint64_t x[31];
};

#ifdef RK3588_DYNAMIC_RAM
void el2_main(uint64_t entry_pa, uint64_t boot_args_pa);
#else
void el2_main(void);
#endif
void el2_from_el1(struct regs *r);
void el2_not_expected(const struct regs *r) __attribute__((noreturn));

/* A line for each of the first few times, so that a loop does not fill the console */
static uint32_t g_lines[4];
enum { LINES_UNHANDLED, LINES_REWROTE, LINES_REGISTER, LINES_CALL };
static int again(uint32_t which, uint32_t most) {
    if (g_lines[which] >= most) return 0;
    ++g_lines[which];
    return 1;
}

static void line(const char *what, const char *const names[3], uint64_t a, uint64_t b, uint64_t c) {
    const uint64_t values[3] = {a, b, c};
    uart_puts(TAG);
    uart_puts(what);
    for (uint32_t i = 0; i < 3u && names[i]; ++i) {
        uart_putc(' ');
        uart_puts(names[i]);
        uart_putc('=');
        uart_hex(values[i]);
    }
    uart_puts("\n");
}

static uint64_t firmware(uint64_t function) {
    register uint64_t x0 __asm__("x0") = function;
    __asm__ volatile("smc #0"
                     : "+r"(x0)
                     :
                     : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                       "x14", "x15", "x16", "x17", "memory");
    return x0;
}

static uint64_t answer(const uint64_t *x, uint64_t pc) {
    static const char *const kProgram[3] = {"pc", "insn", "pa"}, *const kPage[3] = {"pc", "insn", "words"},
                             *const kNote[3] = {"id", "a", "b"}, *const kCall[3] = {"function", "pc", 0};
    const uint64_t function = x[0];
    switch (function) {
    case SHIM_UNHANDLED:
        if (again(LINES_UNHANDLED, 24u)) line("unknown instruction", kProgram, x[1], x[2], x[3]);
        return 0;
    case SHIM_REWROTE:
        if (again(LINES_REWROTE, 12u)) line("rewrote a page", kPage, x[1], x[2], x[3]);
        return 0;
    case SHIM_NOTE:
        line("note", kNote, x[1], x[2], x[3]);
        return 0;
    case SHIM_RELAYS:
    case SHIM_RELAY_SET:
        return 0;
    case PSCI_VERSION:
        return PSCI_1_1;
    case PSCI_FEATURES:
        return x[1] == PSCI_SYSTEM_OFF || x[1] == PSCI_SYSTEM_RESET ? 0ULL : NOT_SUPPORTED;
    case PSCI_SYSTEM_OFF:
    case PSCI_SYSTEM_RESET:
        uart_puts(function == PSCI_SYSTEM_OFF ? TAG "off\n" : TAG "restart\n");
        uart_flush();
        return firmware(function);
    case WHICH_HYPERVISOR:
        return NOT_SUPPORTED;
    default:
        /* Apple's calls about pointer authentication keys (0xc1000005 and others). There are no keys on this CPU, and the kernel stops if
         * the answer is not 0. */
        if ((function & 0xffff0000ULL) == 0xc1000000ULL) return 0;
        if (again(LINES_CALL, 8u)) line("unknown call", kCall, function, pc, 0);
        return NOT_SUPPORTED;
    }
}

void el2_from_el1(struct regs *r) {
    static const char *const kRegister[3] = {"iss", "pc", 0};
    const uint64_t esr = READ(esr_el2), pc = READ(elr_el2);
    const uint32_t why = (uint32_t)(esr >> 26) & 0x3fu, iss = (uint32_t)esr & 0x1ffffffu;
    switch (why) {
    case 0x16: /* HVC: ELR is after it already */
        r->x[0] = answer(r->x, pc);
        return;
    case 0x17: /* SMC: ELR is at it */
        r->x[0] = answer(r->x, pc);
        break;
    case 0x18: { /* a register that this CPU does not have, or one for Group 0: reads 0, ignores writes */
        const uint32_t to = (iss >> 5) & 31u;
        if (again(LINES_REGISTER, 24u))
            line(iss & 1u ? "register read" : "register write", kRegister, iss, pc, 0);
        if ((iss & 1u) && to != 31u) r->x[to] = 0;
        break;
    }
    default:
        el2_not_expected(r);
    }
    WRITE(elr_el2, pc + 4u);
}

void el2_not_expected(const struct regs *r) {
    static const char *const kFirst[3] = {"esr", "elr", "far"}, *const kSecond[3] = {"spsr", "x0", "x30"};
    line("stopped by an exception", kFirst, READ(esr_el2), READ(elr_el2), READ(far_el2));
    line("registers", kSecond, READ(spsr_el2), r->x[0], r->x[30]);
    for (;;)
        __asm__ volatile("wfe");
}

#ifdef RK3588_DYNAMIC_RAM
void el2_main(uint64_t entry_pa, uint64_t boot_args_pa) {
    static const char *const kCpu[3] = {"midr", "mpidr", "cntfrq"}, *const kKernel[3] = {"entry", "boot_args",
                                                                                         0};
    if (!entry_pa) {
        entry_pa = KERNEL_ENTRY_PA;
        boot_args_pa = BOOT_ARGS_PA;
    }
#else
void el2_main(void) {
    static const char *const kCpu[3] = {"midr", "mpidr", "cntfrq"}, *const kKernel[3] = {"entry", "boot_args",
                                                                                         0};
#endif
    uart_puts("\n");
    line("macOS 27.2.1 (26B131) on one core", kCpu, READ(midr_el1), READ(mpidr_el1), READ(cntfrq_el0));

    WRITE(hcr_el2, HCR_RW | HCR_TIDCP | HCR_TSC);
    WRITE(vttbr_el2, 0);
    WRITE(cnthctl_el2, 3); /* EL1 may use the physical counter and timer */
    WRITE(cntvoff_el2, 0);
    WRITE(cptr_el2, 0x33ff);                       /* no trap for FP and SIMD: the bits that have to be 1 */
    WRITE(mdcr_el2, (READ(pmcr_el0) >> 11) & 31u); /* HPMN: every counter belongs to EL1; no debug traps */
    WRITE(vpidr_el2, READ(midr_el1));
    WRITE(vmpidr_el2, 0x80000000u); /* cpu0 of the device tree; it is core 0 of the GIC, too */
    WRITE(ICC_SRE_EL2, 0xf);        /* EL1 has the GIC's CPU interface as registers */
    __asm__ volatile("isb");
    /* The boot loader may have left these on, and an interrupt before the kernel's driver is there never ends. */
    WRITE(ICC_IGRPEN1_EL1, 0);
    /* No virtual interrupts. Group 0 is Secure here, so the kernel gets nothing from its registers, and the Orange Pi 5's
     * TF-A resets the board when it writes one. */
    WRITE(ICH_HCR_EL2, ICH_HCR_TALL0);
    WRITE(sctlr_el1, 0x30d00800); /* MMU and caches off: the bits that have to be 1 */
    WRITE(cpacr_el1, 3u << 20);   /* FP and SIMD on */
    __asm__ volatile("isb");

#ifdef RK3588_DYNAMIC_RAM
    line("kernel", kKernel, entry_pa, boot_args_pa, 0);
#else
    line("kernel", kKernel, KERNEL_ENTRY_PA, BOOT_ARGS_PA, 0);
#endif
    uart_flush();
}
