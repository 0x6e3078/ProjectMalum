/* SPDX-License-Identifier: MIT
 * Entry, exception vectors and the MMU switch of the Altra's EL2 stub, altra_el2.c. */

/* altra_loader enters here on the boot CPU, at EL2 with the MMU and the data cache off. */
.section .text.head, "ax"
.global _start
_start:
    adrp x1, el2_boot_stack_end
    add  x1, x1, :lo12:el2_boot_stack_end
    mov  sp, x1
    adr  x0, el2_vectors
    msr  vbar_el2, x0
    isb
    adrp x0, __bss_start
    add  x0, x0, :lo12:__bss_start
    adrp x1, __bss_end
    add  x1, x1, :lo12:__bss_end
1:  cmp  x0, x1
    b.hs 2f
    stp  xzr, xzr, [x0], #16
    b    1b
2:  bl   el2_main
3:  wfe
    b    3b

/* The firmware's CPU_ON enters here at EL2; x0 is the CPU's number. */
.global el2_cpu_entry
.hidden el2_cpu_entry
el2_cpu_entry:
    adrp x1, el2_cpu_stacks
    add  x1, x1, :lo12:el2_cpu_stacks
    add  x2, x0, #1
    add  x1, x1, x2, lsl #12
    mov  sp, x1
    adr  x1, el2_vectors
    msr  vbar_el2, x1
    isb
    adrp x1, el2_mmu_ready
    ldr  x1, [x1, :lo12:el2_mmu_ready]
    cbz  x1, 1f
    bl   el2_mmu_on              /* leaves x0 alone */
1:  bl   el2_cpu_main
2:  wfe
    b    2b

/* x0 = entry, x1 = its first argument */
.global el2_enter_el1
.hidden el2_enter_el1
el2_enter_el1:
    msr  elr_el2, x0
    mov  x0, #0x3c5              /* EL1h, all interrupts masked */
    msr  spsr_el2, x0
    mov  x0, x1
    mov  x1, xzr
    mov  x2, xzr
    mov  x3, xzr
    isb
    eret

/* This CPU's EL2 MMU and caches on, with el2_pt. Uses only x9 and x10, and no memory. */
.global el2_mmu_on
.hidden el2_mmu_on
el2_mmu_on:
    mov  x9, #0x04ff             /* MAIR: 0 = write-back, 1 = Device-nGnRE */
    msr  mair_el2, x9
    movz x9, #0x3510             /* 48-bit addresses, 4 KiB pages, write-back inner shareable walks */
    movk x9, #0x8085, lsl #16    /* 48-bit output, and the bits that are always 1 */
    msr  tcr_el2, x9
    adrp x9, el2_pt
    add  x9, x9, :lo12:el2_pt
    msr  ttbr0_el2, x9
    dsb  sy
    isb
    tlbi alle2
    dsb  sy
    isb
    mrs  x9, sctlr_el2
    mov  x10, #0x1005            /* I, C, M */
    orr  x9, x9, x10
    msr  sctlr_el2, x9
    isb
    ret

.macro vector to
    .balign 128
    b    \to
.endm

.balign 2048
el2_vectors:
    .rept 8                      /* from EL2 itself */
    vector el2_unexpected
    .endr
    vector el2_sync              /* from 64-bit EL1 or EL0 */
    vector el2_interrupt
    .rept 6                      /* FIQ, SError, and all of 32-bit */
    vector el2_unexpected
    .endr

/* struct regs of altra_el2.c. C keeps x19 to x29, but a call's argument can be in any of them. */
.macro save_all
    sub  sp, sp, #256
    stp  x0,  x1,  [sp, #0]
    stp  x2,  x3,  [sp, #16]
    stp  x4,  x5,  [sp, #32]
    stp  x6,  x7,  [sp, #48]
    stp  x8,  x9,  [sp, #64]
    stp  x10, x11, [sp, #80]
    stp  x12, x13, [sp, #96]
    stp  x14, x15, [sp, #112]
    stp  x16, x17, [sp, #128]
    stp  x18, x19, [sp, #144]
    stp  x20, x21, [sp, #160]
    stp  x22, x23, [sp, #176]
    stp  x24, x25, [sp, #192]
    stp  x26, x27, [sp, #208]
    stp  x28, x29, [sp, #224]
    str  x30,      [sp, #240]
.endm

.macro restore_all
    ldr  x30,      [sp, #240]
    ldp  x28, x29, [sp, #224]
    ldp  x26, x27, [sp, #208]
    ldp  x24, x25, [sp, #192]
    ldp  x22, x23, [sp, #176]
    ldp  x20, x21, [sp, #160]
    ldp  x18, x19, [sp, #144]
    ldp  x16, x17, [sp, #128]
    ldp  x14, x15, [sp, #112]
    ldp  x12, x13, [sp, #96]
    ldp  x10, x11, [sp, #80]
    ldp  x8,  x9,  [sp, #64]
    ldp  x6,  x7,  [sp, #48]
    ldp  x4,  x5,  [sp, #32]
    ldp  x2,  x3,  [sp, #16]
    ldp  x0,  x1,  [sp, #0]
    add  sp, sp, #256
.endm

el2_sync:
    save_all
    mov  x0, sp
    bl   el2_from_el1
    restore_all
    eret

el2_interrupt:
    save_all
    bl   el2_irq
    restore_all
    eret

el2_unexpected:
    save_all
    mov  x0, sp
    bl   el2_not_expected

.section .bss
.balign 16
    .space 16384
el2_boot_stack_end:
.balign 4096
el2_cpu_stacks:                  /* 4 KiB for each of MAX_CPUS */
    .space 128 * 4096
