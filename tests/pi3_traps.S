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

    // Full-width IPA above 4 GiB whose low 32 bits fall in RAM must be rejected.
    ldr x9, =0x06008000
    stp xzr, xzr, [x9]
    ldr x0, =0x77770010
    ldr x1, =0x106008000
    mov x2, #8
    mov x3, xzr
    mov x4, #19
    hvc #0
    cbnz x2, fail
    ldr x9, =0x06008000
    ldr x9, [x9]
    cbnz x9, fail

    b stage5_start

stage3_start:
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
    cmp x20, #5
    b.eq el1_sp1_lse_reject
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
    cmp x20, #8
    b.eq el1_sp0_page_in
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

.org 0xb80
el1_sp1_lse_reject:
    mrs x9, esr_el1
    cmp x9, x25
    b.ne fail
    mrs x9, par_el1
    cmp x9, x24
    b.ne fail
    cmp x16, #0x555
    b.ne fail
    cmp x18, #0x666
    b.ne fail
    cmp x0, #0x77
    b.ne fail
    cmp x1, #0x88
    b.ne fail
    cmp x2, x23
    b.ne fail
    cmp sp, x19
    b.ne fail
    mrs x9, elr_el1
    cmp x9, x21
    b.ne fail
    add x9, x9, #4
    msr elr_el1, x9
    mov x22, #1
    eret

// XNU must see the abort as if the atomic itself took it: registers, both stack
// pointers and PAR intact. Then map the page and retry, as its fault path does.
el1_sp0_page_in:
    mrs x9, esr_el1
    cmp x9, x25
    b.ne fail
    mrs x9, far_el1
    cmp x9, x23
    b.ne fail
    mrs x9, elr_el1
    cmp x9, x21
    b.ne fail
    mrs x9, par_el1
    cmp x9, x24
    b.ne fail
    cmp x0, #1
    b.ne fail
    cmp x1, #0x88
    b.ne fail
    cmp x2, x23
    b.ne fail
    cmp x16, #0x555
    b.ne fail
    cmp x18, #0x666
    b.ne fail
    cmp sp, x19
    b.ne fail
    mrs x9, sp_el0
    add x9, x9, #0x4000
    cmp x9, x19
    b.ne fail
    str x26, [x27]
    dsb sy
    tlbi vmalle1
    dsb sy
    isb
    add x22, x22, #1
    eret

stage5_start:
    // Clear guest L3 tables 0x0700c000 and 0x07010000 (16 KiB each).
    ldr x9, =0x0700c000
    ldr x10, =0x07014000
1:
    stp xzr, xzr, [x9], #16
    cmp x9, x10
    b.lo 1b

    ldr x9, =0x1122334455667788
    ldr x10, =0x08008000
    str x9, [x10]
    ldr x9, =0x5555666677778888
    ldr x10, =0x0800c000
    str x9, [x10]
    ldr x9, =0x9999aaaabbbbcccc
    ldr x10, =0x08010000
    str x9, [x10]
    mov x9, #41
    ldr x10, =0x08014000
    str x9, [x10]
    ldr x10, =0x08018000
    str x9, [x10]

    // 0x0700c000: L3[0]=RW 0x08004000, L3[1]=unmapped, L3[2]=RO 0x08008000, L3[3]=RW 0x106008000.
    ldr x9, =0x0700c000
    ldr x10, =0x08004703
    str x10, [x9, #0]
    ldr x10, =0x08008783
    str x10, [x9, #16]
    ldr x10, =0x106008703
    str x10, [x9, #24]

    // Re-enable EL1 MMU with L2[4] pointing to tracked L3 table 0x0700c000.
    mrs x14, sctlr_el1
    orr x14, x14, #1
    dsb sy
    msr sctlr_el1, x14
    isb

    // Stage 5: an atomic write to a read-only mapping reaches XNU as a write permission fault, frame intact.
    mov x20, #5
    // Seed PAR with a different successful translation. Check it at XNU entry
    // and after a successful write through a stage-2 tracked page.
    at s1e1r, x19
    isb
    mrs x24, par_el1
    tbnz x24, #0, fail
    ldr x9, =0x08008000
    ldr x10, [x9]
    ldr x11, =0x1122334455667788
    cmp x10, x11
    b.ne fail
    mov x16, #0x555
    mov x18, #0x666
    mov x0, #0x77
    mov x1, #0x88
    ldr x2, =0x08008000
    mov x23, x2
    adr x21, ro_lse_site
    ldr x25, =0x9600004f // ESR: data abort from EL1, write, level 3 permission fault
    mov x22, xzr
    cmp x0, x0
ro_lse_site:
    .inst 0xf8200041 // ldadd x0, x1, [x2]
    cmp x22, #1
    b.ne fail
    cmp x16, #0x555
    b.ne fail
    cmp x18, #0x666
    b.ne fail
    cmp x0, #0x77
    b.ne fail
    cmp x1, #0x88
    b.ne fail
    cmp x2, x23
    b.ne fail
    cmp sp, x19
    b.ne fail
    ldr x10, [x2]
    ldr x11, =0x1122334455667788
    cmp x10, x11
    b.ne fail

    // Unaligned atomic write to >= 4 GiB IPA must also reject without touching low-32-bit alias 0x06008000.
    ldr x2, =0x0800c004
    mov x23, x2
    adr x21, hi_lse_site
    ldr x25, =0x96000043 // level 3 address size fault: the output address is beyond TCR_EL1.IPS
    mov x22, xzr
    cmp x0, x0
hi_lse_site:
    .inst 0xf8200041 // ldadd x0, x1, [x2]
    cmp x22, #1
    b.ne fail
    ldr x9, =0x06008000
    ldr x9, [x9]
    cbnz x9, fail

    // EL2 refuses an unaligned atomic on a writable page. XNU gets the undefined instruction, not an abort.
    ldr x2, =0x06008004
    mov x23, x2
    adr x21, unaligned_lse_site
    mov x25, #0x02000000
    mov x22, xzr
    cmp x0, x0
unaligned_lse_site:
    .inst 0xf8200041 // ldadd x0, x1, [x2]
    cmp x22, #1
    b.ne fail
    ldr x9, =0x06008000
    ldp x9, x10, [x9]
    orr x9, x9, x10
    cbnz x9, fail

    // Stage 6: writable guest mapping works under EL2 page-table tracking (tracked L3[1] @ 0x0700c008).
    mov x20, #6
    ldr x0, =0x0800c703
    mov x1, #0x99
    ldr x2, =0x0700c008
    .inst 0xf8200041 // ldadd x0, x1, [x2]
    cbnz x1, fail
    mrs x9, par_el1
    cmp x9, x24
    b.ne fail
    ldr x9, [x2]
    cmp x9, x0
    b.ne fail
    ldr x9, =0x08004000
    ldr x10, [x9]
    ldr x11, =0x5555666677778888
    cmp x10, x11
    b.ne fail

    // Stage 7: unlink 0x0700c000 to recycle its shadow L3 page, then map a new L3 table 0x07010000.
    mov x20, #7
    ldr x9, =0x07010000
    ldr x10, =0x08010703
    str x10, [x9]
    ldr x13, =0x07008000
    str xzr, [x13, #32] // unmap L2[4] (0x08000000), freeing its shadow L3 page
    ldr x10, =0x07010003
    str x10, [x13, #40]
    dsb sy
    isb
    ldr x9, =0x0a000000
    ldr x10, [x9]
    ldr x11, =0x9999aaaabbbbcccc
    cmp x10, x11
    b.ne fail
    at s1e1r, x9
    isb
    mrs x10, par_el1
    tbnz x10, #0, fail
    ldr x9, =0x0a004000
    at s1e1r, x9
    isb
    mrs x10, par_el1
    tbz x10, #0, fail

    // Stage 8: an atomic from EL1t on an unmapped, then on a read-only page. XNU resolves the abort
    // and the retried instruction takes effect once.
    mov x20, #8
    ldr x27, =0x07010008 // L3[1], unmapped
    ldr x9, =0x08018783
    str x9, [x27, #8]    // L3[2], read-only
    dsb sy
    isb
    mrs x24, par_el1
    msr spsel, #0
    mov x16, #0x555
    mov x18, #0x666
    mov x0, #1
    mov x1, #0x88
    mov x22, xzr
    ldr x2, =0x0a004000
    mov x23, x2
    ldr x25, =0x96000047 // level 3 translation fault
    ldr x26, =0x08014703
    adr x21, unmapped_lse_site
unmapped_lse_site:
    .inst 0xf8200041 // ldadd x0, x1, [x2]
    cmp x22, #1
    b.ne fail
    cmp x1, #41
    b.ne fail
    ldr x9, [x2]
    cmp x9, #42
    b.ne fail

    mov x1, #0x88
    ldr x2, =0x0a008000
    mov x23, x2
    ldr x25, =0x9600004f // level 3 permission fault
    ldr x26, =0x08018703
    add x27, x27, #8
    adr x21, cow_lse_site
cow_lse_site:
    .inst 0xf8200041 // ldadd x0, x1, [x2]
    cmp x22, #2
    b.ne fail
    cmp x1, #41
    b.ne fail
    ldr x9, [x2]
    cmp x9, #42
    b.ne fail
    msr spsel, #1

    mrs x14, sctlr_el1
    bic x14, x14, #1
    msr sctlr_el1, x14
    isb
    b stage3_start
.ltorg
