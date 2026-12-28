// Stubs and runner for trapbench.c. Each stub is 64 copies of one instruction and a RET; the instructions
// read only d0 / x2 and write only d1 / x1 (CFINV: only NZCV).
.section __TEXT,__text
.p2align 14
.globl _tb_text_stubs, _tb_text_end
_tb_text_stubs:
    .rept 64
    .inst 0x1e684001 // frint32z d1, d0
    .endr
    ret
    .rept 64
    .inst 0x1e7e0001 // fjcvtzs w1, d0
    .endr
    ret
    .rept 64
    .inst 0x4e21e801 // frint32z v1.4s, v0.4s
    .endr
    ret
    .rept 64
    .inst 0xd500401f // cfinv (FEAT_FlagM; Rosetta 2's most frequent trap)
    .endr
    ret
    .rept 64
    .inst 0x1e65c001 // frintz d1, d0 (ARMv8.0: never traps; loop overhead)
    .endr
    ret
_tb_text_end:

// void tb_run(const void *stub, uint64_t n, uint64_t out[2], double in): call stub n times with d0 = in and
// x2 = out, then store x1 to out[0] and d1 to out[1].
.p2align 2
.globl _tb_run
_tb_run:
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    mov x19, x0
    mov x20, x1
1:
    blr x19
    subs x20, x20, #1
    b.ne 1b
    str x1, [x2]
    str d1, [x2, #8]
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #32
    ret
