// SPDX-License-Identifier: MIT
//
// uint32_t malum_fp_lanes(uint64_t d[2], const uint64_t n[2], const uint64_t m[2], uint64_t fpcr, uint32_t op)
//
// The one piece of the EL1 shim that uses FP registers: d = d + n * m, or n + m, on all lanes of a vector, under
// the given FPCR. Returns the FPSR exception bits it raised. fcma_emulate.h prepares the operands.
//   op bits 1:0: 1 half, 2 single, 3 double precision; bit 2: add instead of multiply-add
//
// Why this is safe at EL1 (vma2 26B131):
//   - FP is on there. CPACR_EL1 is written once per CPU, with FPEN = 0b11 (0xfffffe0009ed4374); the other writes
//     only change the SME field. The entry of this very trap has stored q0-q31 at EL1.
//   - The live registers belong to nobody by now: the entry has saved EL0's and the return reloads them from the
//     saved context. They are put back all the same, for the kernel code around the shim.
//   - An interrupt from EL1 goes through the same entry and return code (0xfffffe0009ece3e4, 0xfffffe0009ece964):
//     q0-q31, FPSR and FPCR are saved and reloaded, and a preempted thread keeps them in that frame. But that
//     path resets FPCR only when it comes from EL0, so the interrupt handler would run in the user's rounding
//     mode. Interrupts are therefore masked while the user's FPCR is in place.
//   - No exception can start here: the caller leaves the trap enable bits out of fpcr, and all memory is the
//     shim's stack.
#ifdef MALUM_NO_FP16
.arch armv8-a
#else
.arch armv8.2-a+fp16
#endif

#ifdef __APPLE__
#define malum_fp_lanes _malum_fp_lanes
#endif

.text
.globl malum_fp_lanes
.p2align 2
malum_fp_lanes:
#ifndef MALUM_FP_AT_EL0 // the tests run this in a process, which may not touch DAIF
    mrs     x9, daif
    msr     daifset, #3
#endif
    sub     sp, sp, #48
    stp     q0, q1, [sp]
    str     q2, [sp, #32]
    mrs     x10, fpcr
    mrs     x11, fpsr
    cmp     x3, x10                         // writing FPCR is slow, and mostly both are 0
    b.eq    1f
    msr     fpcr, x3
1:  msr     fpsr, xzr
    ldr     q0, [x0]
    ldr     q1, [x1]
    ldr     q2, [x2]
    tbnz    w4, #2, 4f
#ifndef MALUM_NO_FP16
    tbz     w4, #1, 2f
#endif
    tbnz    w4, #0, 3f
    fmla    v0.4s, v1.4s, v2.4s
    b       7f
#ifndef MALUM_NO_FP16
2:  fmla    v0.8h, v1.8h, v2.8h
    b       7f
#endif
3:  fmla    v0.2d, v1.2d, v2.2d
    b       7f
4:
#ifndef MALUM_NO_FP16
    tbz     w4, #1, 5f
#endif
    tbnz    w4, #0, 6f
    fadd    v0.4s, v1.4s, v2.4s
    b       7f
#ifndef MALUM_NO_FP16
5:  fadd    v0.8h, v1.8h, v2.8h
    b       7f
#endif
6:  fadd    v0.2d, v1.2d, v2.2d
7:  mrs     x12, fpsr
    str     q0, [x0]
    msr     fpsr, x11
    cmp     x3, x10
    b.eq    8f
    msr     fpcr, x10
8:  ldr     q2, [sp, #32]
    ldp     q0, q1, [sp]
    add     sp, sp, #48
#ifndef MALUM_FP_AT_EL0
    msr     daif, x9
#endif
    mov     w13, #0x9f                      // IDC IXC UFC OFC DZC IOC
    and     w0, w12, w13
    ret
