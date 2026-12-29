/* SPDX-License-Identifier: MIT
 *
 * What stays at EL2 under macOS on an RK3588: the way in from rk3588_loader.c, the exception vectors, and the way to the
 * kernel at EL1. rk3588_el2.c says what for. */
    .section .text.head, "ax"
    .global _start
_start:
#ifdef RK3588_DYNAMIC_RAM
    mov     x19, x0                 /* kernel_entry_pa from loader (0 = use KERNEL_ENTRY_PA) */
    mov     x20, x1                 /* boot_args_pa from loader (0 = use BOOT_ARGS_PA) */
#endif
    adrp    x0, stack_end
    add     x0, x0, :lo12:stack_end
    mov     sp, x0
    adr     x0, vectors
    msr     vbar_el2, x0
    isb
    adrp    x0, __bss_start
    add     x0, x0, :lo12:__bss_start
    adrp    x1, __bss_end
    add     x1, x1, :lo12:__bss_end
1:  cmp     x0, x1
    b.hs    2f
    stp     xzr, xzr, [x0], #16
    b       1b
#ifdef RK3588_DYNAMIC_RAM
2:  mov     x0, x19
    mov     x1, x20
    bl      el2_main
    cbnz    x19, 3f
    ldr     x19, =KERNEL_ENTRY_PA
    ldr     x20, =BOOT_ARGS_PA
3:  msr     elr_el2, x19
    mov     x1, #0x3c5              /* EL1 with its own stack pointer, all exceptions masked */
    msr     spsr_el2, x1
    mov     x0, x20
#else
2:  bl      el2_main
    ldr     x1, =KERNEL_ENTRY_PA
    msr     elr_el2, x1
    mov     x1, #0x3c5              /* EL1 with its own stack pointer, all exceptions masked */
    msr     spsr_el2, x1
    ldr     x0, =BOOT_ARGS_PA
#endif
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    isb
    eret

/* struct regs of rk3588_el2.c: x0 to x30 */
.macro save
    sub     sp, sp, #256
    stp     x0, x1, [sp]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30, [sp, #240]
    mov     x0, sp
.endm

from_el1:
    save
    bl      el2_from_el1
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    ldp     x0, x1, [sp], #256
    eret

not_expected:
    save
    b       el2_not_expected

.macro vector to
    .balign 128
    b       \to
.endm
    .balign 2048
vectors:
    .rept 8                         /* from EL2 itself */
    vector  not_expected
    .endr
    vector  from_el1                /* synchronous, from 64-bit code at a lower level */
    .rept 7                         /* its interrupts go to EL1 by themselves; 32-bit code does not exist */
    vector  not_expected
    .endr

    .bss
    .balign 16
    .space  0x2000
stack_end:
