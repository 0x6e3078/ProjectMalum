/* vma2_el2.S — 4-Core SMP ARMv8.2-A (Cortex-A76) EL2 Micro-Hypervisor for macOS 27.2.1 (26B131) vma2 */
.section .text.boot, "ax"
.global _start
_start:
#ifdef TARGET_RK3588
#ifndef MALUM_BOOT_MPIDR
#define MALUM_BOOT_MPIDR 0x000
#endif
    mrs x10, mpidr_el1
    /* Extract full affinity (Aff3/2/1/0); reject anything outside Aff1 0..7 (Aff0/2/3 == 0) */
    ldr x11, =0x000000ff00ffffff
    and x12, x10, x11
    bic x13, x12, #0x700
    cbnz x13, el2_bad_mpidr
    lsr x10, x12, #8
    cmp x10, #8
    b.hs el2_bad_mpidr

    /* Per-CPU 16 KiB EL2 stack below 0x4007f000:
     * slot 0..7 -> [0x4005f000 .. 0x4007f000) */
    ldr x0, =0x4007f000
    lsl x1, x10, #14
    sub sp, x0, x1

    /* Install EL2 vector table on EVERY CPU */
    adr x0, el2_vectors
    msr vbar_el2, x0
    isb

    ldr x11, =MALUM_BOOT_MPIDR
    cmp x12, x11
    b.eq 1f
#if MALUM_BOOT_MPIDR != 0
    /* Reset core cpu_l0 (0x000) pivots boot to MALUM_BOOT_MPIDR (e.g. A76 0x400) and powers off */
    cbz x12, rk3588_boot_handoff
#endif
    /* Secondary CPU: enter C secondary wait loop */
    mov x0, x10
    bl el2_secondary_main
0:  wfe
    b 0b

#if MALUM_BOOT_MPIDR != 0
rk3588_boot_handoff:
    bl el2_rk3588_handoff_to_boot_cpu
el2_handoff_halt:
    wfe
    b el2_handoff_halt
#endif

el2_bad_mpidr:
    wfe
    b el2_bad_mpidr
#else
    mrs x10, mpidr_el1
    and x10, x10, #0xff

    /* Per-CPU 16 KiB EL2 stack below 0x40080000:
     * cpu0: 0x4007f000, cpu1: 0x4007b000, cpu2: 0x40077000, cpu3: 0x40073000 */
    ldr x0, =0x4007f000
    lsl x1, x10, #14
    sub sp, x0, x1

    /* Install EL2 vector table on EVERY CPU */
    adr x0, el2_vectors
    msr vbar_el2, x0
    isb

    cbz x10, 1f
    /* Secondary CPU: enter C secondary wait loop */
    mov x0, x10
    bl el2_secondary_main
0:  wfe
    b 0b
#endif

1:
    /* Zero .bss explicitly on CPU0 before entering C */
    adrp x0, __bss_start
    add  x0, x0, :lo12:__bss_start
    adrp x1, __bss_end
    add  x1, x1, :lo12:__bss_end
3:  cmp  x0, x1
    b.hs 4f
    stp  xzr, xzr, [x0], #16
    b    3b
4:
    bl el2_main
2:  wfe
    b 2b

.macro SAVE_REGS
    sub sp, sp, #272
    stp x0,  x1,  [sp, #0]
    stp x2,  x3,  [sp, #16]
    stp x4,  x5,  [sp, #32]
    stp x6,  x7,  [sp, #48]
    stp x8,  x9,  [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    mrs x0, elr_el2
    mrs x1, spsr_el2
    stp x30, x0,  [sp, #240]
    str x1,       [sp, #256]
.endm

.macro RESTORE_REGS
    ldr x1,       [sp, #256]
    ldp x30, x0,  [sp, #240]
    msr spsr_el2, x1
    msr elr_el2,  x0
    ldp x28, x29, [sp, #224]
    ldp x26, x27, [sp, #208]
    ldp x24, x25, [sp, #192]
    ldp x22, x23, [sp, #176]
    ldp x20, x21, [sp, #160]
    ldp x18, x19, [sp, #144]
    ldp x16, x17, [sp, #128]
    ldp x14, x15, [sp, #112]
    ldp x12, x13, [sp, #96]
    ldp x10, x11, [sp, #80]
    ldp x8,  x9,  [sp, #64]
    ldp x6,  x7,  [sp, #48]
    ldp x4,  x5,  [sp, #32]
    ldp x2,  x3,  [sp, #16]
    ldp x0,  x1,  [sp, #0]
    add sp, sp, #272
    eret
.endm

/* ARMv8 EL2 Vector Table — every slot strictly 1 instruction (<= 128 bytes) */
.balign 2048
.global el2_vectors
el2_vectors:
    /* Current EL SP0 (+0x000..+0x1ff) */
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    /* Current EL SPx (+0x200..+0x3ff) */
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    /* Lower EL AArch64 (+0x400..+0x5ff) */
    .balign 128
    b el2_sync_a64
    .balign 128
    b el2_irq_a64
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    /* Lower EL AArch32 (+0x600..+0x7ff) */
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled

el2_sync_a64:
    SAVE_REGS
    mov x0, sp
    bl el2_handle_sync
    RESTORE_REGS

el2_irq_a64:
    SAVE_REGS
    mov x0, sp
    bl el2_handle_irq
    RESTORE_REGS

el2_unhandled:
    SAVE_REGS
    mov x0, sp
    bl el2_handle_unhandled
3:  wfe
    b 3b

.global el2_secondary_trampoline
el2_secondary_trampoline:
    /* Entered directly at EL2 from PSCI_CPU_ON (x0 = cpu_id / slot) */
    mov x10, x0
#ifdef TARGET_RK3588
    cmp x10, #8
    b.hs el2_bad_mpidr
#endif
    ldr x1, =0x4007f000
    lsl x2, x10, #14
    sub sp, x1, x2
    adr x1, el2_vectors
    msr vbar_el2, x1
    isb
    mov x0, x10
    bl el2_secondary_main
9:  wfe
    b 9b

.global enter_el1_kernel
enter_el1_kernel:
    /* x0 = entry_pa, x1 = x0_arg */
    msr elr_el2, x0
    mov x0, #0x3c5        /* EL1h, DAIF masked */
    msr spsr_el2, x0
    mov x0, x1
    mov x1, xzr
    mov x2, xzr
    mov x3, xzr
    isb
    eret
