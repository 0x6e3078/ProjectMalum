// void insncheck_run(struct record *r, const void *stub)
// Load x0-x15, v0-v31 and NZCV from r, clear FPSR, call the stub, store them all back.
// Offsets match struct record in insncheck.c.
.globl _insncheck_run
.p2align 2
_insncheck_run:
    stp x29, x30, [sp, #-112]!
    stp x19, x20, [sp, #16]
    stp d8, d9, [sp, #32]
    stp d10, d11, [sp, #48]
    stp d12, d13, [sp, #64]
    stp d14, d15, [sp, #80]
    mov x19, x0
    mov x20, x1
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    ldr q\n, [x19, #(160 + 16 * \n)]
    .endr
    ldr x9, [x19, #128]
    msr nzcv, x9
    msr fpsr, xzr
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    ldr x\n, [x19, #(8 * \n)]
    .endr
    blr x20
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    str x\n, [x19, #(8 * \n)]
    .endr
    mrs x9, nzcv
    mrs x10, fpsr
    stp x9, x10, [x19, #128]
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    str q\n, [x19, #(160 + 16 * \n)]
    .endr
    ldp x19, x20, [sp, #16]
    ldp d8, d9, [sp, #32]
    ldp d10, d11, [sp, #48]
    ldp d12, d13, [sp, #64]
    ldp d14, d15, [sp, #80]
    ldp x29, x30, [sp], #112
    ret
