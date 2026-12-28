// void fp_run(uint64_t io[8], const void *insn)
// io[0..1] V0 in, io[2] FPCR, io[3] NZCV in/out, io[4] FPSR out, io[5] X1 in/out, io[6..7] V1 in/out.
// Runs the one-instruction stub at insn (which reads V0/D0 and writes V1 or W1) under the given FPCR, with
// FPSR cleared, and restores the caller's FPCR. Used by fpcheck.c.
.globl _fp_run
.p2align 2
_fp_run:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    mov x9, x0
    mov x10, x1
    mrs x11, fpcr
    ldr q0, [x9]
    ldr q1, [x9, #48]
    ldr x12, [x9, #16]
    msr fpcr, x12
    ldr x12, [x9, #24]
    msr nzcv, x12
    msr fpsr, xzr
    ldr x1, [x9, #40]
    blr x10
    mrs x12, fpsr
    str x12, [x9, #32]
    mrs x12, nzcv
    str x12, [x9, #24]
    str x1, [x9, #40]
    str q1, [x9, #48]
    msr fpcr, x11
    ldp x29, x30, [sp], #16
    ret
