// SPDX-License-Identifier: MIT
// Private EL1 payload for QEMU. No Apple inputs. EL2 enters with the MMU off.
.text
.global _start
_start:
    ldr x19, =0x06000000
    mov sp, x19
    sub x9, x19, #0x4000
    msr sp_el0, x9
    adr x9, vectors
    msr vbar_el1, x9
    isb

    // EL2 defers programming hardware roots and substitutes 4 KiB granules.
    // The guest must see the original values, including each ASID.
    mov x20, #1
    ldr x9, =0x0002000007000000
    msr ttbr0_el1, x9
    add x10, x9, #0x4000
    msr ttbr1_el1, x10
    ldr x11, =0x40118011
    msr tcr_el1, x11
    isb
    mrs x12, ttbr0_el1
    cmp x9, x12
    b.ne fail
    mrs x12, ttbr1_el1
    cmp x10, x12
    b.ne fail
    mrs x12, tcr_el1
    cmp x11, x12
    b.ne fail
    mrs xzr, tcr_el1

    // Map code, stack and tables with 32 MiB identity blocks. Re-read the
    // TTBR after EL2 installs its shadow and feed the guest value back to it.
    ldr x13, =0x07000000
    ldr x14, =0x07008003
    str x14, [x13]
    add x13, x13, #0x8000
    ldr x14, =0x04000701
    ldr x15, =0x06000701
    stp x14, x15, [x13, #16]
    ldr x14, =0x08000701
    str x14, [x13, #32]
    mov x14, #0xff
    msr mair_el1, x14
    mrs x14, sctlr_el1
    orr x14, x14, #1
    dsb sy
    msr sctlr_el1, x14
    isb
    mrs x12, sctlr_el1
    cmp x14, x12
    b.ne fail
    mrs x12, ttbr0_el1
    cmp x9, x12
    b.ne fail
    msr ttbr0_el1, x12
    isb

    // Replace the third block with a guest table mapping a different page.
    mov x14, #0x08000000
    str xzr, [x14]
    mov x15, #42
    str x15, [x14, #0x4000]
    ldr x15, =0x08004703
    str x15, [x13, #0x4000]
    ldr x15, =0x0700c003
    str x15, [x13, #32]
    dsb sy
    isb
    ldr x15, [x14]
    cmp x15, #42
    b.ne fail
    mrs x14, sctlr_el1
    bic x14, x14, #1
    msr sctlr_el1, x14
    isb

    // A rejected HVC must report failure even if the old contents were zero.
    mov x20, #2
    ldr x0, =0x77770010
    ldr x1, =0x02f03ff8
    mov x2, #8
    mov x3, xzr
    mov x4, #17
    hvc #0
    cbnz x2, fail
    ldr x9, [x1]
    cbnz x9, fail
    ldr x0, =0x77770010
    ldr x1, =0x3daffff8
    mov x2, #0x208
    hvc #0
    cbnz x2, fail
    ldr x0, =0x77770010
    ldr x9, =0x3daffff0
    mov x1, x9
    mov x2, #0x208
    mov x4, xzr
    mov x5, #42
    mov x6, #43
    stp xzr, xzr, [x9]
    hvc #0
    cmp x2, #1
    b.ne fail
    ldp x10, x11, [x9]
    cmp x10, #42
    b.ne fail
    cmp x11, #43
    b.ne fail

    // Real undefined instructions from EL1h and EL1t exercise both full saves.
    mov x20, #3
    mov x16, #0x123
    mov x0, #0x456
    cmp x0, x0
    udf #0
    b fail

.global xnu_el1_sp1_sync
xnu_el1_sp1_sync:
    b.ne fail
    cmp x20, #3
    b.ne fail
    cmp x16, #0x123
    b.ne fail
    cmp x0, #0x456
    b.ne fail
    cmp sp, x19
    b.ne fail
    mov x20, #4
    msr spsel, #0
    udf #0
    b fail

.global xnu_el1_sp0_sync
xnu_el1_sp0_sync:
    cmp x20, #4
    b.ne fail
    cmp x16, #0x123
    b.ne fail
    cmp sp, x19
    b.ne fail
    mov x20, #0
fail:
    // Arm semihosting SYS_EXIT_EXTENDED with the failing stage as exit code.
    mov x0, #0x20
    ldr x1, =0x20026
    stp x1, x20, [sp, #-16]!
    mov x1, sp
    hlt #0xf000
    b .
.ltorg
// The vma2 entry is 0x480 bytes into a 2 KiB vector alignment unit.
.org 0x380
vectors:
    b malum_lse_el1_sp0_entry
.org 0x580
    b malum_lse_el1_sp1_entry
