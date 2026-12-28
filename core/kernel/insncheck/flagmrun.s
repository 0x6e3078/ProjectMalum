// SPDX-License-Identifier: MIT
//
// void flagm_run(struct flagm_io *io, const void *stub)
//
// Runs a 3-word MAP_JIT stub (<insn>; ldr xS, [sp, #16]; br xS) on Apple Silicon
// hardware with X0..X17, X19..X30, and PSTATE.NZCV loaded from *io (except the
// single jump-scratch register xS = x17 or x16, never equal to the instruction's Rn).
// X18 is reserved by the Darwin arm64 platform ABI and is never modified; its live
// value is recorded into io->x[18] before the stub executes so Rn == 18 tests match.
//
// SP is temporarily positioned >= 128 KiB below the caller frame on the live thread
// stack with low 17 bits fixed to 0x084f0 (16-byte aligned, non-zero in bits 7:4,
// bit 7 != bit 8, and bit 15 != bit 16) and recorded into io->sp_actual so any
// accidental SP/WSP read for Rn == 31 in RMIF / SETF8 / SETF16 visibly diverges
// from XZR / WZR.
//
// Offsets in struct flagm_io (272 bytes):
//   0..240 : x[0..30]
//   248    : sp_actual
//   256    : nzcv
//   264    : scratch (16 when insn tests X17/W17, 17 otherwise)

.section __TEXT,__text
.globl _flagm_run
.p2align 2
_flagm_run:
    stp x29, x30, [sp, #-96]!
    stp x27, x28, [sp, #16]
    stp x25, x26, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x21, x22, [sp, #64]
    stp x19, x20, [sp, #80]

    mov x9, sp
    sub x10, x9, #0x20, lsl #12
    bic x10, x10, #0x1ffff
    movz x11, #0x84f0
    orr x10, x10, x11
    mov sp, x10

    str x10, [x0, #248]
    str x18, [x0, #144]
    stp x9, x0, [sp, #0]

    ldr x12, [x0, #264]
    cmp x12, #16
    b.eq L_use_x16

    adr x12, L_ret_x17
    str x12, [sp, #16]
    mov x17, x1
    mov x16, x0
    ldr x12, [x16, #256]
    msr nzcv, x12
    ldp x2, x3, [x16, #16]
    ldp x4, x5, [x16, #32]
    ldp x6, x7, [x16, #48]
    ldp x8, x9, [x16, #64]
    ldp x10, x11, [x16, #80]
    ldp x12, x13, [x16, #96]
    ldp x14, x15, [x16, #112]
    ldp x19, x20, [x16, #152]
    ldp x21, x22, [x16, #168]
    ldp x23, x24, [x16, #184]
    ldp x25, x26, [x16, #200]
    ldp x27, x28, [x16, #216]
    ldp x29, x30, [x16, #232]
    ldp x0, x1, [x16, #0]
    ldr x16, [x16, #128]
    br x17

L_ret_x17:
    str x16, [sp, #24]
    mrs x17, nzcv
    ldr x16, [sp, #8]
    str x17, [x16, #256]
    stp x0, x1, [x16, #0]
    stp x2, x3, [x16, #16]
    stp x4, x5, [x16, #32]
    stp x6, x7, [x16, #48]
    stp x8, x9, [x16, #64]
    stp x10, x11, [x16, #80]
    stp x12, x13, [x16, #96]
    stp x14, x15, [x16, #112]
    ldr x17, [sp, #24]
    str x17, [x16, #128]
    stp x19, x20, [x16, #152]
    stp x21, x22, [x16, #168]
    stp x23, x24, [x16, #184]
    stp x25, x26, [x16, #200]
    stp x27, x28, [x16, #216]
    stp x29, x30, [x16, #232]
    b L_restore

L_use_x16:
    adr x12, L_ret_x16
    str x12, [sp, #16]
    mov x16, x1
    mov x17, x0
    ldr x12, [x17, #256]
    msr nzcv, x12
    ldp x2, x3, [x17, #16]
    ldp x4, x5, [x17, #32]
    ldp x6, x7, [x17, #48]
    ldp x8, x9, [x17, #64]
    ldp x10, x11, [x17, #80]
    ldp x12, x13, [x17, #96]
    ldp x14, x15, [x17, #112]
    ldp x19, x20, [x17, #152]
    ldp x21, x22, [x17, #168]
    ldp x23, x24, [x17, #184]
    ldp x25, x26, [x17, #200]
    ldp x27, x28, [x17, #216]
    ldp x29, x30, [x17, #232]
    ldp x0, x1, [x17, #0]
    ldr x17, [x17, #136]
    br x16

L_ret_x16:
    str x17, [sp, #24]
    mrs x16, nzcv
    ldr x17, [sp, #8]
    str x16, [x17, #256]
    stp x0, x1, [x17, #0]
    stp x2, x3, [x17, #16]
    stp x4, x5, [x17, #32]
    stp x6, x7, [x17, #48]
    stp x8, x9, [x17, #64]
    stp x10, x11, [x17, #80]
    stp x12, x13, [x17, #96]
    stp x14, x15, [x17, #112]
    ldr x16, [sp, #24]
    str x16, [x17, #136]
    stp x19, x20, [x17, #152]
    stp x21, x22, [x17, #168]
    stp x23, x24, [x17, #184]
    stp x25, x26, [x17, #200]
    stp x27, x28, [x17, #216]
    stp x29, x30, [x17, #232]

L_restore:
    ldr x9, [sp, #0]
    mov sp, x9
    ldp x19, x20, [sp, #80]
    ldp x21, x22, [sp, #64]
    ldp x23, x24, [sp, #48]
    ldp x25, x26, [sp, #32]
    ldp x27, x28, [sp, #16]
    ldp x29, x30, [sp], #96
    ret
