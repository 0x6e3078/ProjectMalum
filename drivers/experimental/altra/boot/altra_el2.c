/* SPDX-License-Identifier: MIT
 *
 * What stays at EL2 under macOS on an Ampere Altra.
 *
 * Apple built this kernel for a virtual machine. Three things that its hypervisor does have to be done here:
 *
 *   - Interrupts. The kernel uses the GIC's Group 0 and takes its timer as a Group 0 FIQ. On the Altra that group belongs to EL3. So
 *     every interrupt comes here as Group 1, and goes on to the kernel through a list register of the virtual CPU interface.
 *   - Core numbers. The kernel looks at MPIDR_EL1[15:0] only, which repeats on the Altra, where cores differ in Aff2. It gets the
 *     number of the core's redistributor instead, here and in its device tree. An SGI from the kernel names its target by that
 *     number, so it traps here and is sent again with the real one.
 *   - PSCI, and the calls of Apple's kernel and of the EL1 shim (core/kernel/malum_el1_shim.c).
 *
 * Memory is not translated a second time (HCR_EL2.VM = 0). The packer compiles this for one machine and passes its addresses with -D.
 *
 * Arm describes the registers in DDI 0487 and IHI 0069, and PSCI in DEN0022. */
#include <stdint.h>

#define TAG "[ALTRA-EL2] "
#define STR_(x) #x
#define STR(x) STR_(x)
#define READ(name)                                                                                           \
    ({                                                                                                       \
        uint64_t v_;                                                                                         \
        __asm__ volatile("mrs %0, " STR(name) : "=r"(v_));                                                   \
        v_;                                                                                                  \
    })
#define WRITE(name, value) __asm__ volatile("msr " STR(name) ", %0" ::"r"((uint64_t)(value)))

#define ICC_IAR1_EL1 S3_0_C12_C12_0
#define ICC_EOIR1_EL1 S3_0_C12_C12_1
#define ICC_CTLR_EL1 S3_0_C12_C12_4
#define ICC_IGRPEN1_EL1 S3_0_C12_C12_7
#define ICC_DIR_EL1 S3_0_C12_C11_1
#define ICC_SGI1R_EL1 S3_0_C12_C11_5
#define ICC_PMR_EL1 S3_0_C4_C6_0
#define ICC_SRE_EL2 S3_4_C12_C9_5
#define ICH_HCR_EL2 S3_4_C12_C11_0
#define ICH_VTR_EL2 S3_4_C12_C11_1
#define ICH_VMCR_EL2 S3_4_C12_C11_7
#define ICH_LR0_EL2 S3_4_C12_C12_0
#define ICH_LR1_EL2 S3_4_C12_C12_1
#define ICH_LR2_EL2 S3_4_C12_C12_2
#define ICH_LR3_EL2 S3_4_C12_C12_3

#define HCR_FMO (1ULL << 3) /* these two also give EL1 the virtual CPU interface for its ICC_* registers */
#define HCR_IMO (1ULL << 4)
#define HCR_TSC (1ULL << 19)   /* SMC from EL1 comes here */
#define HCR_TIDCP (1ULL << 20) /* and so do registers that are not Arm's: Apple's own */
#define HCR_RW (1ULL << 31)    /* EL1 is 64-bit */

#define PSCI_VERSION 0x84000000u
#define PSCI_SYSTEM_OFF 0x84000008u
#define PSCI_SYSTEM_RESET 0x84000009u
#define PSCI_FEATURES 0x8400000au
#define PSCI_CPU_ON 0xc4000003u
#define PSCI_1_1 0x00010001u
#define NOT_SUPPORTED (~0ULL)
#define INVALID_PARAMETERS (~1ULL)
#define ALREADY_ON (~3ULL)

/* KERNEL_CPUS, from altra_pack.py: how many entries CpuDataEntries has */

/* The EL1 shim's calls */
#define SHIM_UNHANDLED 0x77770001u /* pc, instruction, physical address: a program gets SIGILL */
#define SHIM_REWROTE 0x77770002u   /* pc, instruction, words replaced on its page */
#define SHIM_NOTE 0x77770003u      /* number, two values */
#define SHIM_RELAYS 0x77770007u    /* this one and the next: only for a GIC that cannot interrupt EL1 */
#define SHIM_RELAY_SET 0x77770008u

#define MAX_CPUS 128u   /* as many as el2_cpu_stacks has room for */
#define GICR_FRAME 0x20000ULL
#define NO_CPU (~0ULL)

/* Where the kernel of 26B131 keeps what a CPU reads before its caches are on */
#define KERNEL_ENTRY_VA 0xfffffe0009ed0480ULL
#define KERNEL_PA(va) (KERNEL_ENTRY_PA + ((va) - KERNEL_ENTRY_VA))
#define RESET_HANDLER_DATA KERNEL_PA(0xfffffe0007890000ULL)
#define CONST_BOOT_ARGS KERNEL_PA(0xfffffe00078a4c40ULL)
#define BOOT_PAGE_TABLES KERNEL_PA(0xfffffe00078a8000ULL)
#define CPU_TTEP KERNEL_PA(0xfffffe0007930000ULL)

struct regs {
    uint64_t x[31];
};

__attribute__((visibility("hidden"))) extern char _start[], __bss_end[], el2_cpu_entry[];
__attribute__((visibility("hidden"))) extern void el2_mmu_on(void);
extern void el2_enter_el1(uint64_t entry, uint64_t argument) __attribute__((noreturn));

void el2_main(void);
void el2_cpu_main(uint64_t cpu) __attribute__((noreturn));
void el2_from_el1(struct regs *r);
void el2_irq(void);
void el2_not_expected(const struct regs *r) __attribute__((noreturn));

static uint32_t g_affinity[MAX_CPUS]; /* GICR_TYPER[63:32]: Aff3.Aff2.Aff1.Aff0 */
static uint64_t g_cpus;
static uint64_t g_ram, g_ram_end; /* what the kernel gets */
static volatile uint64_t g_entry[MAX_CPUS], g_argument[MAX_CPUS];

static inline volatile uint32_t *mmio32(uint64_t pa) {
    return (volatile uint32_t *)(uintptr_t)pa;
}

/* An SBSA Generic UART, which has a PL011's data and flag registers. Firmware has set it up. */
static void uart_putc(char c) {
    while (*mmio32(UART_BASE + 0x18) & (1u << 5)) {
    }
    *mmio32(UART_BASE) = (uint8_t)c;
}

static void uart_puts(const char *s) {
    for (; *s; ++s) {
        if (*s == '\n') uart_putc('\r');
        uart_putc(*s);
    }
}

static void uart_hex(uint64_t v) {
    uart_puts("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        uart_putc("0123456789abcdef"[(v >> shift) & 15u]);
}

static void uart_flush(void) {
    for (uint32_t i = 0; i < 1000000u && (*mmio32(UART_BASE + 0x18) & (1u << 3)); ++i)
        __asm__ volatile("yield");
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

/* A line for each of the first few times, so that a loop does not fill the console */
static uint32_t g_lines[5];
enum { LINES_UNHANDLED, LINES_REWROTE, LINES_REGISTER, LINES_CALL, LINES_LOST };
static int again(uint32_t which, uint32_t most) {
    if (g_lines[which] >= most) return 0;
    ++g_lines[which];
    return 1;
}

static void clean(uint64_t pa, uint64_t bytes) {
    for (uint64_t p = pa & ~63ULL; p < pa + bytes; p += 64u)
        __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t firmware(uint64_t function, uint64_t a, uint64_t b, uint64_t c) {
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = a;
    register uint64_t x2 __asm__("x2") = b;
    register uint64_t x3 __asm__("x3") = c;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
                       "x17", "memory");
    return x0;
}

/* ---- Core numbers ---- */

static uint64_t this_cpu(void) {
    return READ(vmpidr_el2) & 0xffu;
}

static uint64_t redistributor(uint64_t cpu) {
    return GICR_BASE + cpu * GICR_FRAME;
}

static uint64_t mpidr_of(uint64_t cpu) {
    const uint64_t affinity = g_affinity[cpu];
    return (affinity & 0xffffffu) | (affinity >> 24) << 32;
}

/* Notes the affinity of each redistributor, and returns the number of this CPU's. */
static uint64_t find_cpus(void) {
    const uint64_t mpidr = READ(mpidr_el1) & 0xff00ffffffULL;
    uint64_t self = NO_CPU;
    for (uint64_t i = 0; i < MAX_CPUS && i < GICR_BYTES / GICR_FRAME; ++i) {
        const uint64_t type = *(volatile uint64_t *)(uintptr_t)(redistributor(i) + 8u); /* GICR_TYPER */
        g_affinity[i] = (uint32_t)(type >> 32);
        g_cpus = i + 1u;
        if (mpidr_of(i) == mpidr) self = i;
        if (type & (1u << 4)) break; /* the last one */
    }
    return self;
}

/* ---- Interrupts ---- */

#define PRIORITY 0x80u
#define LR_PENDING (1ULL << 62)
#define LR_HARDWARE (1ULL << 61) /* the kernel's end of interrupt is the real one's, too */
#define LR_GROUP1 (1ULL << 60)

static uint64_t list_register(uint32_t n) {
    switch (n) {
    case 0:
        return READ(ICH_LR0_EL2);
    case 1:
        return READ(ICH_LR1_EL2);
    case 2:
        return READ(ICH_LR2_EL2);
    default:
        return READ(ICH_LR3_EL2);
    }
}

static void set_list_register(uint32_t n, uint64_t v) {
    switch (n) {
    case 0:
        WRITE(ICH_LR0_EL2, v);
        break;
    case 1:
        WRITE(ICH_LR1_EL2, v);
        break;
    case 2:
        WRITE(ICH_LR2_EL2, v);
        break;
    default:
        WRITE(ICH_LR3_EL2, v);
        break;
    }
}

static uint32_t list_registers(void) {
    const uint32_t there = (uint32_t)(READ(ICH_VTR_EL2) & 31u) + 1u;
    return there < 4u ? there : 4u;
}

static void start_interrupts(uint64_t cpu) {
    const uint64_t frame = redistributor(cpu), sgis = frame + 0x10000u;
    *mmio32(GICD_BASE) |= (1u << 4) | (1u << 1); /* GICD_CTLR: ARE_NS, EnableGrp1A */
    *mmio32(frame + 0x14) &= ~(1u << 1);         /* GICR_WAKER.ProcessorSleep */
    while (*mmio32(frame + 0x14) & (1u << 2)) {
    }
    *mmio32(sgis + 0x180) = 0xffffffffu; /* GICR_ICENABLER0: the kernel turns on what it wants */
    for (uint32_t i = 0; i < 8u; ++i)
        *mmio32(sgis + 0x400 + 4u * i) = PRIORITY * 0x01010101u;

    WRITE(ICC_PMR_EL1, 0xff);
    WRITE(ICC_CTLR_EL1, READ(ICC_CTLR_EL1) | 2u); /* EOImode: EOIR only lowers the priority */
    WRITE(ICC_IGRPEN1_EL1, 1);
    WRITE(ICH_VMCR_EL2, 0);
    for (uint32_t i = 0; i < list_registers(); ++i)
        set_list_register(i, 0);
    WRITE(ICH_HCR_EL2, 1);
    WRITE(hcr_el2, READ(hcr_el2) | HCR_IMO | HCR_FMO);
    __asm__ volatile("dsb sy\nisb");
}

static void deactivate(uint64_t intid) {
    WRITE(ICC_DIR_EL1, intid);
    __asm__ volatile("isb");
}

static void pass_on(uint64_t intid) {
    static const char *const kLost[3] = {"intid", 0, 0};
    /* The kernel sets GICR_IGROUPR0 to 0x81ffffff: 25 to 30, the timers among them, are Group 0. */
    uint64_t entry = LR_PENDING | (uint64_t)PRIORITY << 48 | intid;
    if (intid < 25u || intid > 30u) entry |= LR_GROUP1;
    if (intid >= 16u) entry |= LR_HARDWARE | intid << 32;

    const uint32_t count = list_registers();
    uint32_t empty = count;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t now = list_register(i);
        if (now >> 62 == 0u) {
            if (empty == count) empty = i;
        } else if ((uint32_t)now == intid) { /* an SGI again before the kernel is done with the last one */
            set_list_register(i, now | LR_PENDING);
            deactivate(intid);
            return;
        }
    }
    if (empty == count) { /* one with a level comes again; an SGI is lost */
        if (again(LINES_LOST, 8u)) line("no list register left", kLost, intid, 0, 0);
        deactivate(intid);
        return;
    }
    set_list_register(empty, entry);
    if (intid < 16u) deactivate(intid);
}

void el2_irq(void) {
    const uint64_t intid = READ(ICC_IAR1_EL1);
    if (intid >= 1020u) return;
    WRITE(ICC_EOIR1_EL1, intid);
    __asm__ volatile("isb");
    pass_on(intid);
}

/* The kernel's write to ICC_SGI1R_EL1. RS * 16 and the bits of the target list are our core numbers. */
static void send_sgis(uint64_t value) {
    static const char *const kAll[3] = {"value", 0, 0};
    const uint64_t first = (value >> 44 & 15u) * 16u, intid = value >> 24 & 15u;
    if (value & (1ULL << 40)) { /* to every other CPU: this kernel never asks for that */
        if (again(LINES_LOST, 8u)) line("no SGI to all CPUs", kAll, value, 0, 0);
        return;
    }
    __asm__ volatile("dsb ishst" ::: "memory");
    for (uint64_t i = 0; i < 16u; ++i) {
        if (!(value >> i & 1u) || first + i >= g_cpus) continue;
        const uint64_t to = g_affinity[first + i];
        WRITE(ICC_SGI1R_EL1, intid << 24 | 1ULL << (to & 15u) | (to >> 8 & 0xffu) << 16 |
                                 (to >> 16 & 0xffu) << 32 | (to >> 4 & 15u) << 44 | (to >> 24) << 48);
    }
    __asm__ volatile("isb");
}

/* ---- EL2's own memory ----
 *
 * With the MMU off every access of this stub goes to the RAM, which costs microseconds in each trap, and an SGI traps on both CPUs. Mapped
 * one to one are the kernel's memory and this stub in front of it, and the UART and the GIC as devices. Nothing else, so EL2 cannot
 * read the firmware's memory ahead of time. */
#define TABLES 20u
#define PT_VALID 1ULL
#define PT_TABLE 3ULL
#define PT_NORMAL ((1ULL << 10) | (3ULL << 8) | (1ULL << 6))                /* AF, inner shareable, MAIR 0 */
#define PT_DEVICE ((1ULL << 54) | (1ULL << 10) | (1ULL << 6) | (1ULL << 2)) /* XN, AF, MAIR 1 */
#define PT_ADDRESS 0x0000fffffffff000ULL
__attribute__((aligned(4096), visibility("hidden"))) uint64_t el2_pt[TABLES][512];
__attribute__((visibility("hidden"))) uint64_t el2_mmu_ready; /* read by each CPU before its MMU is on */
static uint32_t g_tables;

/* With blocks of 1 GiB and 2 MiB, and pages. 0: no table is left, or something is mapped there already. */
static int map(uint64_t pa, uint64_t end, uint64_t attributes) {
    pa &= ~0xfffULL;
    end = (end + 0xfffu) & ~0xfffULL;
    while (pa < end) {
        uint64_t *table = el2_pt[0];
        for (uint32_t shift = 39u;; shift -= 9u) {
            uint64_t *entry = &table[pa >> shift & 511u];
            const uint64_t size = 1ULL << shift;
            if (shift <= 30u && (pa & (size - 1u)) == 0u && end - pa >= size && *entry == 0u) {
                *entry = pa | attributes | (shift == 12u ? PT_TABLE : PT_VALID);
                pa += size;
                break;
            }
            if (shift == 12u) return 0;
            if (*entry == 0u) {
                if (g_tables == TABLES) return 0;
                *entry = (uint64_t)(uintptr_t)el2_pt[g_tables++] | PT_TABLE;
            } else if ((*entry & 3u) != PT_TABLE) {
                return 0;
            }
            table = (uint64_t *)(uintptr_t)(*entry & PT_ADDRESS);
        }
    }
    return 1;
}

/* On the boot CPU, before another one runs */
static void start_caches(void) {
    static const char *const kTables[3] = {"tables", 0, 0};
    const uint64_t stub = (uint64_t)(uintptr_t)_start, stub_end = (uint64_t)(uintptr_t)__bss_end;
    g_tables = 1u;
    const int ok = stub_end <= g_ram && map(stub, stub_end, PT_NORMAL) && map(g_ram, g_ram_end, PT_NORMAL) &&
                   map(UART_BASE, UART_BASE + 0x1000u, PT_DEVICE) &&
                   map(GICD_BASE, GICD_BASE + 0x10000u, PT_DEVICE) &&
                   map(GICR_BASE, GICR_BASE + GICR_BYTES, PT_DEVICE);
    el2_mmu_ready = ok ? 1u : 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    clean(stub, stub_end - stub); /* no line may stay with what this memory held before */
    if (ok) el2_mmu_on();
    line(ok ? "caches on" : "caches stay off", kTables, g_tables, 0, 0);
}

/* ---- Calls from EL1 ---- */

static void set_up_el1(uint64_t cpu) {
    WRITE(hcr_el2, HCR_RW | HCR_TIDCP | HCR_TSC);
    WRITE(cnthctl_el2, 3); /* EL1 may use the physical counter and timer */
    WRITE(cntvoff_el2, 0);
    WRITE(cptr_el2, 0x33ff);                       /* no trap for FP and SIMD: the bits that have to be 1 */
    WRITE(mdcr_el2, (READ(pmcr_el0) >> 11) & 31u); /* HPMN: every counter belongs to EL1; no debug traps */
    WRITE(vpidr_el2, READ(midr_el1));
    WRITE(vmpidr_el2, 0x80000000u | cpu);
    WRITE(ICC_SRE_EL2, 0xf); /* the GIC's CPU interface as registers */
    /* The VMID tags EL1's TLB entries even without a second translation. It is unknown after reset, and a TLBI for all CPUs only
     * reaches those with the same one. */
    WRITE(vttbr_el2, 0);
    __asm__ volatile("isb\ntlbi alle1\ndsb nsh");
    WRITE(sctlr_el1, 0x30d00800); /* MMU and caches off: the bits that have to be 1 */
    WRITE(cpacr_el1, 3u << 20);   /* FP and SIMD on */
    __asm__ volatile("isb");
}

/* A CPU starts with its caches off, so what the kernel has written for it must be in the RAM. */
static void clean_for_new_cpu(void) {
    clean(RESET_HANDLER_DATA, 0x100u);
    clean(CONST_BOOT_ARGS, 0x1000u);
    clean(BOOT_PAGE_TABLES, 0x20000u);
    clean(CPU_TTEP, 0x100u);
    const uint64_t entries = *(volatile uint64_t *)(uintptr_t)(RESET_HANDLER_DATA + 8u); /* CpuDataEntries */
    if (entries < g_ram || entries > g_ram_end - KERNEL_CPUS * 16u) return;
    clean(entries, KERNEL_CPUS * 16u);
    for (uint32_t i = 0; i < KERNEL_CPUS; ++i) {
        const uint64_t cpu_data = *(volatile uint64_t *)(uintptr_t)(entries + i * 16u);
        if (cpu_data >= g_ram && cpu_data <= g_ram_end - 0x1000u) clean(cpu_data, 0x1000u);
    }
}

static uint64_t cpu_on(uint64_t cpu, uint64_t entry, uint64_t argument) {
    static const char *const kOn[3] = {"cpu", "entry", "answer"};
    if (cpu >= g_cpus || cpu == this_cpu()) return INVALID_PARAMETERS;
    g_argument[cpu] = argument;
    g_entry[cpu] = entry;
    __asm__ volatile("dsb ish" ::: "memory");
    clean((uint64_t)(uintptr_t)&g_argument[cpu], 8u);
    clean((uint64_t)(uintptr_t)&g_entry[cpu], 8u);
    clean_for_new_cpu();
    const uint64_t answer = firmware(PSCI_CPU_ON, mpidr_of(cpu), (uint64_t)(uintptr_t)el2_cpu_entry, cpu);
    line("CPU_ON", kOn, cpu, entry, answer);
    return answer == ALREADY_ON ? 0u : answer;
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
        return x[1] == PSCI_CPU_ON || x[1] == PSCI_SYSTEM_OFF || x[1] == PSCI_SYSTEM_RESET ? 0ULL
                                                                                           : NOT_SUPPORTED;
    case PSCI_CPU_ON:
        return cpu_on(x[1] & 0xffu, x[2], x[3]);
    case PSCI_SYSTEM_OFF:
    case PSCI_SYSTEM_RESET:
        uart_puts(function == PSCI_SYSTEM_OFF ? TAG "off\n" : TAG "restart\n");
        uart_flush();
        return firmware(function, 0, 0, 0);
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
    case 0x18: { /* MRS or MSR */
        const uint32_t with = (iss >> 5) & 31u;
        if ((iss & ~(31u << 5)) ==
            ((3u << 20) | (5u << 17) | (12u << 10) | (11u << 1))) { /* to ICC_SGI1R_EL1 */
            send_sgis(with != 31u ? r->x[with] : 0u);
            break;
        }
        /* A register that this CPU does not have: reads 0, ignores writes */
        if (again(LINES_REGISTER, 24u))
            line(iss & 1u ? "register read" : "register write", kRegister, iss, pc, 0);
        if ((iss & 1u) && with != 31u) r->x[with] = 0;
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

void el2_cpu_main(uint64_t cpu) {
    set_up_el1(cpu);
    start_interrupts(cpu);
    el2_enter_el1(g_entry[cpu], g_argument[cpu]);
}

void el2_main(void) {
    static const char *const kCpu[3] = {"midr", "mpidr", "cntfrq"},
                             *const kGic[3] = {"redistributors", "ours", 0},
                             *const kKernel[3] = {"entry", "ram", "end"};
    uart_puts("\n");
    line("macOS 27.2.1 (26B131)", kCpu, READ(midr_el1), READ(mpidr_el1), READ(cntfrq_el0));
    const uint64_t self = find_cpus();
    line("interrupt controller", kGic, g_cpus, self, 0);
    if (self == NO_CPU) {
        uart_puts(TAG "no redistributor for this CPU\n");
        return;
    }
    const volatile uint64_t *const args = (const volatile uint64_t *)(uintptr_t)BOOT_ARGS_PA;
    g_ram = args[2]; /* boot_args.physBase and memSize */
    g_ram_end = g_ram + args[3];
    set_up_el1(self);
    start_interrupts(self);
    start_caches();
    line("kernel", kKernel, KERNEL_ENTRY_PA, g_ram, g_ram_end);
    uart_flush();
    el2_enter_el1(KERNEL_ENTRY_PA, BOOT_ARGS_PA);
}
