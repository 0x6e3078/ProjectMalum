/* SPDX-License-Identifier: MIT */
/* BCM2837 (Cortex-A53 / ARMv8.0-A) EL2 entry and vector table for macOS 27.2.1 vma2. */
.section .text.boot, "ax"
.global _start
_start:
    mrs x10, mpidr_el1
    and x10, x10, #0xff

    /* Per-CPU 16 KiB EL2 stack below 0x00080000 */
    ldr x0, =0x0007f000
    lsl x1, x10, #14
    sub sp, x0, x1

    adr x0, el2_vectors
    msr vbar_el2, x0
    isb

    cbz x10, 1f
    mov x0, x10
    bl el2_secondary_main
0:  wfe
    b 0b

1:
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

.balign 2048
.global el2_vectors
el2_vectors:
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled

    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled

    .balign 128
    b el2_sync_a64
    .balign 128
    b el2_irq_a64
    .balign 128
    b el2_unhandled
    .balign 128
    b el2_unhandled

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

.global enter_el1_kernel
enter_el1_kernel:
    msr elr_el2, x0
    mov x0, #0x3c5        /* EL1h, DAIF masked */
    msr spsr_el2, x0
    mov x0, x1
    mov x1, xzr
    mov x2, xzr
    mov x3, xzr
    isb
    eret
