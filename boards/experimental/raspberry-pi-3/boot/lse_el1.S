// SPDX-License-Identifier: MIT
// Pure ARMv8.0-A EL1 trampoline for LSE atomic and cryptography emulation for Cortex-A53 (BCM2837).
// Installed ahead of XNU's VBAR_EL1+0x000 (el1_sp0_sync) and VBAR_EL1+0x200 (el1_sp1_sync).
// ESR_EL1 is not put back: the outer value is gone before this code starts (see XNU_FLEH_SAVED_STATE_READS), and
// EL2 traps writes to it (HCR_EL2.TVM), which would double the cost of every emulated instruction. Only an atomic
// on a page that can't be written sets it, with FAR_EL1, to forward a data abort.
// Preserves x18 (XNU platform register) and all registers/NZCV when forwarding to XNU.
.text
.balign 4

.global malum_lse_el1_sp0_entry
malum_lse_el1_sp0_entry:
    stp     x0, x1, [sp, #-16]!
    mrs     x0, esr_el1
    lsr     w0, w0, #26
    cbnz    w0, .Lpass_sp0
    ldp     x0, x1, [sp], #16
    sub     sp, sp, #288
    stp     x0, x1, [sp, #0]
    mov     x0, #0
    b       .Lcommon_save
.Lpass_sp0:
    ldp     x0, x1, [sp], #16
    b       xnu_el1_sp0_sync

.global malum_lse_el1_sp1_entry
malum_lse_el1_sp1_entry:
    stp     x0, x1, [sp, #-16]!
    mrs     x0, esr_el1
    lsr     w0, w0, #26
    cbnz    w0, .Lpass_sp1
    ldp     x0, x1, [sp], #16
    sub     sp, sp, #288
    stp     x0, x1, [sp, #0]
    mov     x0, #1
    b       .Lcommon_save
.Lpass_sp1:
    ldp     x0, x1, [sp], #16
    b       xnu_el1_sp1_sync

.Lcommon_save:
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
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
    mrs     x1, elr_el1
    mrs     x2, spsr_el1
    stp     x30, x1,  [sp, #240]
    str     x2,       [sp, #256]
    str     x0,       [sp, #264]   // SP0/SP1 vector selector

    // The write probe and nested EL2 faults can both change PAR_EL1.
    // Guest x19 is already saved and the C call preserves our copy.
    mrs     x19, par_el1
    mov     x0, sp
    bl      malum_el1_lse_emulate
    msr     par_el1, x19
    cbz     w0, .Lnot_lse

    ldr     x2,       [sp, #256]
    ldp     x30, x1,  [sp, #240]
    msr     spsr_el1, x2
    msr     elr_el1,  x1
    ldp     x28, x29, [sp, #224]
    ldp     x26, x27, [sp, #208]
    ldp     x24, x25, [sp, #192]
    ldp     x22, x23, [sp, #176]
    ldp     x20, x21, [sp, #160]
    ldp     x18, x19, [sp, #144]
    ldp     x16, x17, [sp, #128]
    ldp     x14, x15, [sp, #112]
    ldp     x12, x13, [sp, #96]
    ldp     x10, x11, [sp, #80]
    ldp     x8,  x9,  [sp, #64]
    ldp     x6,  x7,  [sp, #48]
    ldp     x4,  x5,  [sp, #32]
    ldp     x2,  x3,  [sp, #16]
    ldp     x0,  x1,  [sp, #0]
    add     sp, sp, #288
    eret

.Lnot_lse:
    ldp     x2, x0,   [sp, #256]
    msr     nzcv, x2
    ldp     x30, x1,  [sp, #240]
    msr     spsr_el1, x2
    msr     elr_el1,  x1
    ldp     x28, x29, [sp, #224]
    ldp     x26, x27, [sp, #208]
    ldp     x24, x25, [sp, #192]
    ldp     x22, x23, [sp, #176]
    ldp     x20, x21, [sp, #160]
    ldp     x18, x19, [sp, #144]
    ldp     x16, x17, [sp, #128]
    ldp     x14, x15, [sp, #112]
    ldp     x12, x13, [sp, #96]
    ldp     x10, x11, [sp, #80]
    ldp     x8,  x9,  [sp, #64]
    ldp     x6,  x7,  [sp, #48]
    ldp     x4,  x5,  [sp, #32]
    ldp     x2,  x3,  [sp, #16]
    // Select the vector before restoring x0. No guest register is scratch at XNU entry.
    cbnz    x0, .Lpass_sp1_full
    ldp     x0, x1, [sp], #288
    b       xnu_el1_sp0_sync
.Lpass_sp1_full:
    ldp     x0, x1, [sp], #288
    b       xnu_el1_sp1_sync
