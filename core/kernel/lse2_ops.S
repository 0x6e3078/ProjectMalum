// SPDX-License-Identifier: MIT
//
// Atomic access to user memory from EL1, for lse2_emulate.h.
//
//   uint32_t malum_user_read(const void *va, uint64_t v[2], uint32_t pair)
//   uint32_t malum_user_cas(void *va, uint64_t old[2], const uint64_t new[2], uint32_t pair)
//   uint32_t malum_user_store(void *va, uint64_t value, uint32_t bytes)     STLR of 1, 2, 4 or 8 aligned bytes
//
// 16 aligned bytes if pair, else 8. 0: done, old[] is what was there. 14 (EFAULT): the page could not be used.
//
// They use the user's own address, so the access is checked against the page table when it happens: vma2 maps every
// page EL0 may not write as read-only for EL1 too (pmap's AP values are 0xc0, and 0x80 for execute-only). The caller
// clears PSTATE.PAN around the call where implemented. Without LSE, malum_user_cas also returns 1 on
// reservation loss. In that case old[] is unchanged and the caller must retry the access.
//
// malum_lse2_start to malum_lse2_end is an entry of XNU's table of code that may fault on user memory. For a fault in
// there the kernel's abort handler first tries vm_fault and repeats the instruction; if that fails it sets x0 = 14
// and goes to 0xfffffe0009ed52fc (mov sp, x29; ldp x29, x30, [sp], #16; ret), so a frame must exist at each access.
#ifdef MALUM_NO_LSE
.arch armv8-a
#else
.arch armv8.2-a
#endif

#ifdef __APPLE__
#define malum_user_read _malum_user_read
#define malum_user_cas _malum_user_cas
#define malum_user_store _malum_user_store
#endif

.text
.p2align 2
.globl malum_lse2_start, malum_lse2_end, malum_user_read, malum_user_cas, malum_user_store
malum_lse2_start:
malum_user_read:
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp
    cbz     w2, 1f
    ldaxp   x9, x10, [x0]
    clrex
    b       2f
1:  ldar    x9, [x0]
    mov     x10, #0
2:  stp     x9, x10, [x1]
    mov     w0, #0
    ldp     x29, x30, [sp], #16
    ret

malum_user_cas:
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp
    ldp     x4, x5, [x1]
    ldp     x6, x7, [x2]
#ifdef MALUM_NO_LSE
    // Loss of exclusivity returns 1 to lse2_access, which retries via EL0. Never
    // return an unvalidated LDAXP pair: even a mismatch can be a torn read.
    cbz     w3, 1f
    ldaxp   x9, x10, [x0]
    cmp     x9, x4
    ccmp    x10, x5, #0, eq
    csel    x6, x6, x9, eq
    csel    x7, x7, x10, eq
    stlxp   w11, x6, x7, [x0]
    cbnz    w11, 3f
    mov     x4, x9
    mov     x5, x10
    b       2f
1:  ldaxr   x9, [x0]
    cmp     x9, x4
    mov     x4, x9
    b.eq    4f
    clrex
    b       2f
4:  stlxr   w11, x6, [x0]
    cbz     w11, 2f
3:  mov     w0, #1
    ldp     x29, x30, [sp], #16
    ret
#else
    cbz     w3, 1f
    caspal  x4, x5, x6, x7, [x0]
    b       2f
1:  casal   x4, x6, [x0]
#endif
2:  stp     x4, x5, [x1]
    mov     w0, #0
    ldp     x29, x30, [sp], #16
    ret

malum_user_store:
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp
    tbnz    w2, #3, 8f
    tbnz    w2, #2, 4f
    tbnz    w2, #1, 2f
    stlrb   w1, [x0]
    b       1f
2:  stlrh   w1, [x0]
    b       1f
4:  stlr    w1, [x0]
    b       1f
8:  stlr    x1, [x0]
1:  mov     w0, #0
    ldp     x29, x30, [sp], #16
    ret
malum_lse2_end:

#if !defined(MALUM_LSE2_TEST) && !defined(__APPLE__)
// XNU's abort handler for EL1 (from 0xfffffe000a0a6008) panics on fault codes above 0x30 without looking at that
// table. Another thread can replace the page by uncached memory just before the CASP, which then ends in 0x35
// (unsupported atomic). With a table entry (x27) go on where the handler deals with alignment faults. The
// xnu_ addresses are in lse2_emulate.h.
.globl malum_lse2_kernel_fault
malum_lse2_kernel_fault:
    cmp     w3, #0x30
    b.hi    1f
    b       xnu_fault_code_low
1:  cbz     x27, 2f
    b       xnu_fault_recover
2:  b       xnu_fault_panic
#endif
