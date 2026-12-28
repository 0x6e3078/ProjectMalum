// SPDX-License-Identifier: MIT
//
// Bare-metal harness for core/kernel/flagm_fast.S on qemu-system-aarch64 -M virt -cpu cortex-a76 (which,
// like the Pi's A76, has no FEAT_FlagM, FEAT_JSCVT or FEAT_FRINTTS). Runs at EL1 with every address
// mapped to itself (mmu_on() in the C driver), so AT S1E1R returns PA == VA.
// tests/flagm_fast_qemu.c is the driver; tests/test_flagm_fast.py builds and
// runs it.
//
// Stand-ins for XNU: the vector table below has flagm_fast_entry at +0x400, as inject_el1_shim.py installs
// it, and flagm_xnu_el0_sync (XNU's EL0 stub, where the fast path sends everything it does not handle) is
// a handler that saves the whole user state, FP registers included, and calls harness_slow() in C. Like
// XNU's own entry, it opens CPACR_EL1.FPEN before it saves them; on the way back to EL0 it sets CPACR_EL1 to
// harness_cpacr, the value the case runs with.
.text
.balign 4
.global _start
_start:
    ldr     x0, =harness_stack_top
    mov     sp, x0
    adr     x0, harness_vectors
    msr     vbar_el1, x0
    mov     x0, #(3 << 20)
    msr     cpacr_el1, x0
    isb
    bl      harness_main
    // PSCI SYSTEM_OFF
    movz    x0, #0x0008
    movk    x0, #0x8400, lsl #16
    hvc     #0
1:  wfi
    b       1b

.balign 2048
harness_vectors:
.rept 8
    .balign 128
    b       harness_bad_vector
.endr
    .balign 128                             // +0x400: lower EL, AArch64, synchronous
    b       flagm_fast_entry
.rept 7
    .balign 128
    b       harness_bad_vector
.endr

harness_bad_vector:
    mrs     x0, esr_el1
    mrs     x1, elr_el1
    bl      harness_bad
1:  b       1b

// XNU's EL0 synchronous stub, as far as the fast path can tell: the user's registers and SP_EL1 are as the
// exception left them. Frame (struct hframe in the C driver): x0..x30 at 0..240, elr 248, spsr 256, esr 264,
// fpsr 272, fpcr 280, q0..q31 at 288..799.
.global flagm_xnu_el0_sync
flagm_xnu_el0_sync:
    sub     sp, sp, #800
    stp     x0, x1, [sp, #0]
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
    mrs     x0, elr_el1
    mrs     x1, spsr_el1
    mrs     x2, esr_el1
    stp     x0, x1, [sp, #248]
    str     x2, [sp, #264]
    mov     x0, #(3 << 20)
    msr     cpacr_el1, x0
    isb
    mrs     x0, fpsr
    mrs     x1, fpcr
    stp     x0, x1, [sp, #272]
    add     x0, sp, #288
    bl      harness_save_q
    mov     x0, sp
    bl      harness_slow                    // 0: resume EL0 from the frame, 1: back to harness_run's caller
    cbnz    w0, 2f
    add     x0, sp, #288
    bl      harness_load_q
    ldp     x0, x1, [sp, #272]
    msr     fpsr, x0
    msr     fpcr, x1
    adrp    x0, harness_cpacr
    ldr     x0, [x0, #:lo12:harness_cpacr]
    msr     cpacr_el1, x0
    isb
    ldp     x0, x1, [sp, #248]
    msr     elr_el1, x0
    msr     spsr_el1, x1
    ldp     x0, x1, [sp, #0]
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
    add     sp, sp, #800
    eret
2:
    // back into harness_run's caller with its callee-saved registers and stack
    adrp    x0, harness_ctx
    add     x0, x0, #:lo12:harness_ctx
    ldp     x19, x20, [x0, #0]
    ldp     x21, x22, [x0, #16]
    ldp     x23, x24, [x0, #32]
    ldp     x25, x26, [x0, #48]
    ldp     x27, x28, [x0, #64]
    ldp     x29, x30, [x0, #80]
    ldr     x1, [x0, #96]
    mov     sp, x1
    ret

// q0..q31 to / from [x0]. Clobbers nothing else.
harness_save_q:
    stp     q0, q1, [x0, #0]
    stp     q2, q3, [x0, #32]
    stp     q4, q5, [x0, #64]
    stp     q6, q7, [x0, #96]
    stp     q8, q9, [x0, #128]
    stp     q10, q11, [x0, #160]
    stp     q12, q13, [x0, #192]
    stp     q14, q15, [x0, #224]
    stp     q16, q17, [x0, #256]
    stp     q18, q19, [x0, #288]
    stp     q20, q21, [x0, #320]
    stp     q22, q23, [x0, #352]
    stp     q24, q25, [x0, #384]
    stp     q26, q27, [x0, #416]
    stp     q28, q29, [x0, #448]
    stp     q30, q31, [x0, #480]
    ret
harness_load_q:
    ldp     q0, q1, [x0, #0]
    ldp     q2, q3, [x0, #32]
    ldp     q4, q5, [x0, #64]
    ldp     q6, q7, [x0, #96]
    ldp     q8, q9, [x0, #128]
    ldp     q10, q11, [x0, #160]
    ldp     q12, q13, [x0, #192]
    ldp     q14, q15, [x0, #224]
    ldp     q16, q17, [x0, #256]
    ldp     q18, q19, [x0, #288]
    ldp     q20, q21, [x0, #320]
    ldp     q22, q23, [x0, #352]
    ldp     q24, q25, [x0, #384]
    ldp     q26, q27, [x0, #416]
    ldp     q28, q29, [x0, #448]
    ldp     q30, q31, [x0, #480]
    ret

// void harness_run(const struct hframe *f): enter EL0 at f->elr with f->spsr, f->x[0..30], f->q[0..31],
// f->fpsr and f->fpcr, and CPACR_EL1 = harness_cpacr.
.global harness_run
harness_run:
    adrp    x1, harness_ctx
    add     x1, x1, #:lo12:harness_ctx
    stp     x19, x20, [x1, #0]
    stp     x21, x22, [x1, #16]
    stp     x23, x24, [x1, #32]
    stp     x25, x26, [x1, #48]
    stp     x27, x28, [x1, #64]
    stp     x29, x30, [x1, #80]
    mov     x2, sp
    str     x2, [x1, #96]
    mov     x19, x0
    add     x0, x0, #288
    bl      harness_load_q
    mov     x0, x19
    ldp     x1, x2, [x0, #272]
    msr     fpsr, x1
    msr     fpcr, x2
    adrp    x1, harness_cpacr
    ldr     x1, [x1, #:lo12:harness_cpacr]
    msr     cpacr_el1, x1
    isb
    ldp     x1, x2, [x0, #248]
    msr     elr_el1, x1
    msr     spsr_el1, x2
    ldp     x2, x3, [x0, #16]
    ldp     x4, x5, [x0, #32]
    ldp     x6, x7, [x0, #48]
    ldp     x8, x9, [x0, #64]
    ldp     x10, x11, [x0, #80]
    ldp     x12, x13, [x0, #96]
    ldp     x14, x15, [x0, #112]
    ldp     x16, x17, [x0, #128]
    ldp     x18, x19, [x0, #144]
    ldp     x20, x21, [x0, #160]
    ldp     x22, x23, [x0, #176]
    ldp     x24, x25, [x0, #192]
    ldp     x26, x27, [x0, #208]
    ldp     x28, x29, [x0, #224]
    ldr     x30, [x0, #240]
    ldp     x0, x1, [x0, #0]
    eret

.ltorg

.bss
.balign 16
harness_ctx:
    .skip   112
.balign 16
    .skip   65536
harness_stack_top:
