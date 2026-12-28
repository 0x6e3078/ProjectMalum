// SPDX-License-Identifier: MIT
//
// Fast path in the EL0 synchronous exception vector (malum_flagm_patch bit 0) for the instructions the
// Cortex-A76 lacks and that trap at high rates:
//   FEAT_FlagM / FEAT_FlagM2: CFINV, RMIF, SETF8, SETF16, AXFLAG, XAFLAG. Rosetta 2 emits one after most
//     flag-setting x86 instructions.
//   FEAT_JSCVT FJCVTZS and FEAT_FRINTTS FRINT32Z/32X/64Z/64X (scalar and vector). JavaScriptCore and V8 emit
//     them for JavaScript number-to-int32 conversions.
//   FEAT_LRCPC2 LDAPUR, LDAPURS and STLUR. Compilers take a Mac for an M1 and emit them for each atomic member of a
//     class: Steam's Chromium ran 800,000 a second while it started.
//   FEAT_SHA3 EOR3 and BCAX, which they emit for two exclusive-ors in a row.
//   The markers for rcpps, rsqrtps, rcpss and rsqrtss from a patched Rosetta translator (nep_emulate.h), on
//     translated threads.
//
// Through XNU each trap costs about 1100 cycles: the vector stub, the full register save (31 GPRs, q0-q31,
// FPSR/FPCR), SCTLR and ACTLR writes with their barriers, sleh_synchronous, the C shim and the same again on
// the way out. Here a FlagM trap costs an exception entry, a translation of ELR_EL1 and an ERET; an FP trap
// also saves the eleven caller-saved registers the C core may use and calls it.
//
// inject_el1_shim.py links this at FLAGM_FAST_VA and points the EL0 synchronous vector (VBAR_EL1 + 0x400),
// which held `b <XNU's EL0 sync stub>`, at flagm_fast_entry. Everything that is not handled here continues
// to that stub with every register and SP_EL1 as the exception left them.
//
// Handled here only when all of these hold; otherwise XNU and the C shim run as before:
//   ESR_EL1.EC == 0 (undefined instruction)
//   the kext ABI at flagm_trap_abi has the magic, the census is off and TRAP_ABI_FLAG_FLAGM_FAST is set
//   the thread is not a translated (x86) thread that still has to be bound to the TSO CPU
//   SPSR_EL1 is AArch64 EL0t and not single-stepping, ELR_EL1 is aligned and translates for EL1
//   FlagM: with TRAP_ABI_FLAG_FLAGM_NOP set, the site is in the kept table (the C shim has seen it and kept
//     it); the word is one of the six instructions
//   FRINT32Z Dd, Dn with the kext's function in the ABI (malum_flagm_patch bit 4), in a native program's own code: the site
//     is in the kept table. The others go to the C shim, which has the kext put a SCVTF there if it can
//     (core/kext/frint_site.h), and so does a kept one every 65,536th time
//   FP: CPACR_EL1.FPEN is 0b11, FP enabled at EL0 and EL1 (XNU sets it at boot and never changes it; its
//     own EL0 entry stores q0-q31 without touching CPACR_EL1); flagm_fp_regs (fp_fast_regs in
//     el0_translate.h, the C shim's own implementation) accepts the word
//
// The FP registers are EL0's here: nothing has touched them since the exception, and nothing after this
// path (it ERETs) reloads them, so Vn is read and Vd written in place. XNU's path instead works on the saved
// context it reloads on the way out, which is why the C shim must not touch live V registers.
//
// LDAPUR and STLUR go to the page's direct-map address after an AT S1E0R or S1E0W of the user's, as in the C shim. What is
// not aligned, not mapped or not allowed goes to the C shim, which makes the data abort of it. So does memory that is not
// write-back, for example a graphics buffer: the direct map is cached, and may only be used for memory that is, too.
//
// Clobbers nothing: x0-x7 (and on the FP path x8-x17 and x30) are spilled below SP_EL1 and restored. Runs
// with every exception masked, as the vector leaves it. Reads XNU's phystokv() data the way a76_cache.S
// does.
.text
.balign 4

.equ ABI_MAGIC_OFF, 0
.equ ABI_RECORD_OFF, 8
.equ ABI_FLAGS_OFF, 16
.equ ABI_KEPT_OFF, 24
.equ ABI_FRINT_OFF, 40
.equ ABI_FLAG_FLAGM_FAST_BIT, 1
.equ ABI_FLAG_FLAGM_NOP_BIT, 2
.equ KEPT_SLOT_MASK, 0x3fff
.equ THREAD_TRANSLATED_OFF, 0x120
.equ THREAD_BOUND_PROCESSOR_OFF, 0x270
.equ FP_FAST_WREG, 2
.equ FP_FRAME, 112                          // v[2], x8-x17, x30, the instruction

// x4 = phystokv(x3): ptov_table {pa, va, len} x 8 (len 0 ends it), then gPhysBase/gVirtBase bounded by
// real_phys_size. To .Lxnu if neither covers it. Clobbers x0, x5, x6, x7.
.macro PHYSTOKV
    adrp    x0, flagm_ptov_table
    add     x0, x0, #:lo12:flagm_ptov_table
    add     x5, x0, #0xc0
.Lnext\@:
    ldr     x6, [x0, #0x10]
    cbz     x6, .Lbase\@
    ldr     x7, [x0, #0x0]
    subs    x4, x3, x7
    ccmp    x4, x6, #2, hs
    b.lo    .Lfound\@
    add     x0, x0, #0x18
    cmp     x0, x5
    b.lo    .Lnext\@
    b       .Lbase\@
.Lfound\@:
    ldr     x7, [x0, #0x8]
    add     x4, x7, x4
    b       .Lhave\@
.Lbase\@:
    adrp    x0, flagm_gphys_base
    ldr     x6, [x0, #:lo12:flagm_gphys_base]
    adrp    x0, flagm_real_phys_size
    ldr     x7, [x0, #:lo12:flagm_real_phys_size]
    subs    x4, x3, x6
    ccmp    x4, x7, #2, hs
    b.hs    .Lxnu
    adrp    x0, flagm_gvirt_base
    ldr     x6, [x0, #:lo12:flagm_gvirt_base]
    cbz     x6, .Lxnu
    add     x4, x6, x4
.Lhave\@:
.endm

.global flagm_fast_entry
flagm_fast_entry:
    stp     x0, x1, [sp, #-64]!
    mrs     x0, esr_el1
    lsr     w0, w0, #26
    cbnz    w0, .Lxnu_x01
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]

    adrp    x0, flagm_trap_abi
    add     x0, x0, #:lo12:flagm_trap_abi
    ldr     x1, [x0, #ABI_MAGIC_OFF]
    ldr     x3, .Lmagic
    cmp     x1, x3
    b.ne    .Lxnu
    ldr     x1, [x0, #ABI_RECORD_OFF]
    cbnz    x1, .Lxnu                       // census on: the C shim counts every trap
    ldr     x6, [x0, #ABI_FLAGS_OFF]
    tbz     x6, #ABI_FLAG_FLAGM_FAST_BIT, .Lxnu

    mrs     x1, tpidr_el1                   // current thread
    ldr     x2, [x1, #THREAD_TRANSLATED_OFF]
    tbz     x2, #0, 1f
    ldr     x2, [x1, #THREAD_BOUND_PROCESSOR_OFF]
    cbz     x2, .Lxnu                       // the C shim binds it to the TSO CPU
1:
    mrs     x1, spsr_el1
    tbnz    x1, #21, .Lxnu                  // SS: let XNU deal with single-stepping
    tst     x1, #0x1f
    b.ne    .Lxnu                           // not AArch64 EL0t
    mrs     x2, elr_el1
    tst     x2, #3
    b.ne    .Lxnu
    at      s1e1r, x2
    isb
    mrs     x3, par_el1
    tbnz    x3, #0, .Lxnu
    and     x3, x3, #0x0000fffffffff000
    bfxil   x3, x2, #0, #12                 // x3 = pa

    PHYSTOKV
    ldr     w4, [x4]                        // the instruction

    // x1 = SPSR_EL1 (NZCV in bits 31:28), x2 = ELR_EL1, x3 = pa, w4 = instruction. Free: x0, x5, x6, x7.
    // FJCVTZS, FRINT<32|64><Z|X> scalar, vector (the masks of fp_fast_regs; it rejects the reserved forms).
    and     w5, w4, #0xfffffc00
    mov     w6, #0x1e7e0000
    cmp     w5, w6
    b.eq    .Lfp
    mov     w6, #0x1e680000                 // FRINT32Z Dd, Dn
    orr     w6, w6, #0x4000
    cmp     w5, w6
    b.eq    .Lfrint_site
    adr     x0, .Lfp_words
    ldp     w6, w7, [x0]
    and     w5, w4, w6
    cmp     w5, w7
    b.eq    .Lfp
    ldp     w6, w7, [x0, #8]
    and     w5, w4, w6
    cmp     w5, w7
    b.eq    .Lfp
    ldp     w6, w7, [x0, #16]
    and     w5, w4, w6
    cmp     w5, w7
    b.eq    .Lrcpc2
    ldp     w6, w7, [x0, #24]
    and     w5, w4, w6
    cmp     w5, w7
    b.eq    .Lsha3

    // FlagM. With site rewriting on, only sites the C shim has seen and kept are emulated here; the
    // others go to the C shim, which may rewrite them.
    adrp    x0, flagm_trap_abi
    add     x0, x0, #:lo12:flagm_trap_abi
    ldp     x6, x7, [x0, #ABI_FLAGS_OFF]    // flags, kept table
    tbz     x6, #ABI_FLAG_FLAGM_NOP_BIT, 2f
    cbz     x7, 2f
    lsr     x5, x3, #2
    eor     x5, x5, x3, lsr #16
    and     x5, x5, #KEPT_SLOT_MASK
    ldr     x6, [x7, x5, lsl #3]
    orr     x5, x3, #1
    cmp     x5, x6
    b.ne    .Lestimate                      // not known to be kept: the C shim may rewrite it
2:
    movz    w5, #0x401f
    movk    w5, #0xd500, lsl #16
    cmp     w4, w5
    b.eq    .Lcfinv
    add     w6, w5, #0x20
    cmp     w4, w6
    b.eq    .Lxaflag
    add     w6, w5, #0x40
    cmp     w4, w6
    b.eq    .Laxflag
    ldr     w6, .Lsetf_mask
    and     w6, w4, w6
    ldr     w7, .Lsetf_match
    cmp     w6, w7
    b.eq    .Lsetf
    ldr     w6, .Lrmif_mask
    and     w6, w4, w6
    ldr     w7, .Lrmif_match
    cmp     w6, w7
    b.eq    .Lrmif

.Lestimate:                                 // last, so that FlagM traps don't pay for it
    adr     x0, .Lestimate_words
    ldp     w5, w6, [x0]
    ldr     w7, [x0, #8]
    and     w5, w4, w5
    cmp     w5, w6
    ccmp    w5, w7, #4, ne
    b.ne    .Lxnu
    mrs     x5, tpidr_el1
    ldr     x5, [x5, #THREAD_TRANSLATED_OFF]
    tbnz    x5, #0, .Lfp
    b       .Lxnu

.Lcfinv:                                    // C = NOT C
    eor     x1, x1, #(1 << 29)
    b       .Ldone

.Laxflag:                                   // N = 0, Z = Z | V, C = C & ~V, V = 0
    ubfx    w5, w1, #28, #1                 // V
    ubfx    w6, w1, #29, #1                 // C
    ubfx    w7, w1, #30, #1                 // Z
    orr     w7, w7, w5
    bic     w6, w6, w5
    lsl     w0, w6, #1
    orr     w0, w0, w7, lsl #2
    mrs     x3, tpidr_el1                   // translated thread: V stays ("unordered"), the patched
    ldr     x3, [x3, #THREAD_TRANSLATED_OFF] // translator reads x86 PF from it (nep_emulate.h)
    and     w3, w3, w5
    orr     w0, w0, w3
    bfi     x1, x0, #28, #4
    b       .Ldone

.Lxaflag:                                   // N = ~C & ~Z, Z = Z & C, C = C | Z, V = ~C & Z
    ubfx    w6, w1, #29, #1                 // C
    ubfx    w7, w1, #30, #1                 // Z
    orr     w5, w6, w7                      // C'
    eor     w0, w5, #1                      // N'
    and     w3, w6, w7                      // Z'
    bic     w7, w7, w6                      // V'
    orr     w7, w7, w5, lsl #1
    orr     w7, w7, w3, lsl #2
    orr     w7, w7, w0, lsl #3
    bfi     x1, x7, #28, #4
    b       .Ldone

.Lsetf:                                     // SETF8 / SETF16 Wn: N, Z, V from Wn; C unchanged
    ubfx    w5, w4, #5, #5
    adr     x0, 7f
    b       .Lreadreg
7:
    tbnz    w4, #14, 8f
    lsl     w5, w5, #8                      // SETF8: move bits 8:0 to 16:8 and test them as SETF16 would
8:
    ubfx    w6, w5, #15, #1                 // N
    ubfx    w7, w5, #16, #1
    eor     w7, w7, w6                      // V
    tst     w5, #0xffff
    cset    w0, eq                          // Z
    bfi     x1, x6, #31, #1
    bfi     x1, x0, #30, #1
    bfi     x1, x7, #28, #1
    b       .Ldone

.Lrmif:                                     // RMIF Xn, #imm6, #mask: NZCV<mask> = ROR(Xn, imm6)<mask>
    ubfx    w5, w4, #5, #5
    adr     x0, 9f
    b       .Lreadreg
9:
    ubfx    w6, w4, #15, #6
    ror     x5, x5, x6
    and     w4, w4, #0xf                    // mask
    ubfx    w6, w1, #28, #4
    bic     w6, w6, w4
    and     w5, w5, w4
    orr     w6, w6, w5
    bfi     x1, x6, #28, #4

.Ldone:
    msr     spsr_el1, x1
    add     x2, x2, #4
    msr     elr_el1, x2
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x0, x1, [sp], #64
    eret
    dsb     nsh
    isb

.Lxnu:
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
.Lxnu_x01:
    ldp     x0, x1, [sp], #64
    b       flagm_xnu_el0_sync

// FRINT32Z Dd, Dn. Each site in a program's own code goes to the C shim and the kext once: they put a SCVTF there
// (core/kext/frint_site.h), or remember the site as kept. Those in the shared cache stay as they are. x2 = pc, x3 = pa.
.Lfrint_site:
    mrs     x0, tpidr_el1                   // x86 code is never replaced: it must not take slots of the table,
    ldr     x0, [x0, #THREAD_TRANSLATED_OFF] // where Rosetta's FlagM sites are
    tbnz    x0, #0, .Lfp
    adrp    x0, flagm_trap_abi
    add     x0, x0, #:lo12:flagm_trap_abi
    ldr     x5, [x0, #ABI_FRINT_OFF]     // null: bit 4 of malum_flagm_patch is off
    cbz     x5, .Lfp
    lsr     x5, x2, #31                     // in_shared_cache() in trap_census.hpp
    sub     x5, x5, #3
    cmp     x5, #2
    b.lo    .Lfp
    ldr     x7, [x0, #ABI_KEPT_OFF]
    cbz     x7, .Lfp
    lsr     x5, x3, #2
    eor     x5, x5, x3, lsr #16
    and     x5, x5, #KEPT_SLOT_MASK
    add     x7, x7, x5, lsl #3
    ldr     x6, [x7]
    orr     x5, x3, #1
    eor     x5, x5, x6
    tst     x5, #0xffffffffffff
    b.ne    .Lxnu
    // The table knows a site by its physical address, and nothing takes it out when the page gets other code. So bits 63:48 count
    // how often it came here, and when they are full the kext looks at it again. In a loop that is every few milliseconds.
    mov     x5, #0x1000000000000
    adds    x6, x6, x5
    b.cs    .Lxnu
    str     x6, [x7]
// FJCVTZS / FRINT<32|64><Z|X> / an estimate marker. w4 = instruction.
.Lfp:
    mrs     x0, cpacr_el1
    ubfx    x0, x0, #20, #2
    cmp     x0, #3
    b.ne    .Lxnu                           // FP not enabled at EL0 and EL1: leave it to XNU
    sub     sp, sp, #FP_FRAME
    stp     x8, x9, [sp, #16]
    stp     x10, x11, [sp, #32]
    stp     x12, x13, [sp, #48]
    stp     x14, x15, [sp, #64]
    stp     x16, x17, [sp, #80]
    stp     x30, x4, [sp, #96]
    ubfx    w5, w4, #5, #5                  // Vn to v[0..1] at sp
    mov     x7, sp
    adr     x0, .Lfp_call
    b       .Lvget
.Lfp_call:
    mov     w0, w4
    mov     x1, sp
    mrs     x2, fpcr
    bl      flagm_fp_regs                   // w0 = kind | FPSR bits << 8 | Z << 16; v = Vd or Xd
    ldp     x8, x9, [sp, #16]
    ldp     x10, x11, [sp, #32]
    ldp     x12, x13, [sp, #48]
    ldp     x14, x15, [sp, #64]
    ldp     x16, x17, [sp, #80]
    ldp     x30, x4, [sp, #96]
    ands    w5, w0, #0xff
    b.eq    .Lfp_xnu                        // a reserved form
    ubfx    w6, w0, #8, #8
    cbz     w6, 1f                          // common case: no new FP exception flags
    mrs     x7, fpsr
    orr     x7, x7, x6
    msr     fpsr, x7
1:
    mrs     x1, spsr_el1
    mrs     x2, elr_el1
    cmp     w5, #FP_FAST_WREG
    b.eq    .Lfp_wreg
    and     w5, w4, #31                     // v to Vd
    mov     x7, sp
    adr     x0, .Lfp_done
    b       .Lvput
.Lfp_wreg:                                  // FJCVTZS: Xd = v[0], NZCV = 0Z00
    ubfx    w6, w0, #16, #1
    and     x1, x1, #~0xf0000000
    orr     x1, x1, x6, lsl #30
    ldr     x5, [sp]
    add     sp, sp, #FP_FRAME
    and     w6, w4, #31
    adr     x0, .Ldone
    b       .Lwritereg
.Lfp_done:
    add     sp, sp, #FP_FRAME
    b       .Ldone
.Lfp_xnu:
    add     sp, sp, #FP_FRAME
    b       .Lxnu

// EOR3 Vd = Vn ^ Vm ^ Va, BCAX Vd = Vn ^ (Vm & ~Va). w4 = instruction.
.Lsha3:
    mrs     x0, cpacr_el1
    ubfx    x0, x0, #20, #2
    cmp     x0, #3
    b.ne    .Lxnu
    sub     sp, sp, #48
    ubfx    w5, w4, #5, #5
    mov     x7, sp
    adr     x0, 1f
    b       .Lvget
1:
    ubfx    w5, w4, #16, #5
    add     x7, sp, #16
    adr     x0, 2f
    b       .Lvget
2:
    ubfx    w5, w4, #10, #5
    add     x7, sp, #32
    adr     x0, 3f
    b       .Lvget
3:
    ldp     x0, x5, [sp, #16]               // Vm
    ldp     x6, x7, [sp, #32]               // Va
    tbz     w4, #21, 4f
    bic     x0, x0, x6
    bic     x5, x5, x7
    b       5f
4:
    eor     x0, x0, x6
    eor     x5, x5, x7
5:
    ldp     x6, x7, [sp]                    // Vn
    eor     x0, x0, x6
    eor     x5, x5, x7
    stp     x0, x5, [sp]
    and     w5, w4, #31
    mov     x7, sp
    adr     x0, 6f
    b       .Lvput
6:
    add     sp, sp, #48
    b       .Ldone

// LDAPUR, LDAPURS, STLUR of 1, 2, 4 or 8 bytes. w4 = instruction.
.Lrcpc2:
    ubfx    w5, w4, #22, #2                 // 0 store, 1 load, 2 and 3 load with the sign to 64 and 32 bits
    lsr     w6, w4, #30                     // log2 of the size
    cmp     w5, #2
    b.lo    1f
    add     w7, w5, w6
    cmp     w7, #5
    b.hs    .Lxnu                           // not allocated
1:
    mov     w1, w4                          // SPSR and ELR are read again at the end
    ubfx    w5, w1, #5, #5
    cmp     w5, #31
    b.eq    2f
    adr     x0, 3f
    b       .Lreadreg
2:
    mrs     x5, sp_el0
3:
    sbfx    x6, x1, #12, #9
    add     x2, x5, x6                      // x2 = the address
    lsr     w6, w1, #30
    mov     w7, #1
    lsl     w7, w7, w6
    sub     w7, w7, #1
    tst     x2, x7
    b.ne    .Lxnu
    ubfx    w6, w1, #22, #2
    cbnz    w6, 4f
    at      s1e0w, x2
    b       5f
4:
    at      s1e0r, x2
5:
    isb
    mrs     x3, par_el1
    tbnz    x3, #0, .Lxnu
    lsr     x0, x3, #56                     // PAR_EL1.ATTR: normal write-back, as the direct map has it?
    cmp     x0, #0xff
    b.ne    .Lxnu
    and     x3, x3, #0x0000fffffffff000
    bfxil   x3, x2, #0, #12
    PHYSTOKV
    lsr     w2, w1, #30
    ubfx    w5, w1, #22, #2
    cbnz    w5, .Lldapur
    and     w5, w1, #31
    adr     x0, 6f
    b       .Lreadreg
6:
    cmp     w2, #2
    b.hi    9f
    b.eq    8f
    cbnz    w2, 7f
    stlrb   w5, [x4]
    b       .Lrcpc2_done
7:
    stlrh   w5, [x4]
    b       .Lrcpc2_done
8:
    stlr    w5, [x4]
    b       .Lrcpc2_done
9:
    stlr    x5, [x4]
    b       .Lrcpc2_done
.Lldapur:                                   // LDAR orders more than LDAPR has to
    cmp     w2, #2
    b.hi    4f
    b.eq    3f
    cbnz    w2, 2f
    ldarb   w5, [x4]
    b       5f
2:
    ldarh   w5, [x4]
    b       5f
3:
    ldar    w5, [x4]
    b       5f
4:
    ldar    x5, [x4]
5:
    ubfx    w6, w1, #22, #2
    cmp     w6, #1
    b.eq    6f
    mov     w0, #8
    lsl     w0, w0, w2                      // bits
    neg     w0, w0                          // shifts take it modulo 64
    lsl     x5, x5, x0
    asr     x5, x5, x0
    cmp     w6, #3
    b.ne    6f
    mov     w5, w5
6:
    and     w6, w1, #31
    adr     x0, .Lrcpc2_done
    b       .Lwritereg
.Lrcpc2_done:
    mrs     x1, spsr_el1
    mrs     x2, elr_el1
    b       .Ldone

// 16 bytes at x7 = V[w5], or the other way; returns to x0. Clobbers x6.
.Lvget:
    adr     x6, .Lvgettab
    add     x6, x6, x5, lsl #3
    br      x6
.Lvgettab:
.irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    str     q\n, [x7]
    br      x0
.endr
.Lvput:
    adr     x6, .Lvputtab
    add     x6, x6, x5, lsl #3
    br      x6
.Lvputtab:
.irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    ldr     q\n, [x7]
    br      x0
.endr

// x5 = X[w5] with 31 = XZR, as the instructions here read it; returns to x0. x0-x7 come from the spill
// area (x0 at sp + 0 ... x7 at sp + 56), the rest are still live. Clobbers x5, x6.
.Lreadreg:
    adr     x6, .Lregtab
    add     x6, x6, x5, lsl #3
    br      x6
.Lregtab:
.irp n, 0, 1, 2, 3, 4, 5, 6, 7
    ldr     x5, [sp, #(8 * \n)]
    br      x0
.endr
.irp n, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30
    mov     x5, x\n
    br      x0
.endr
    mov     x5, xzr
    br      x0

// X[w6] = x5, with 31 = XZR (discarded); returns to x0. x0-x7 go to the spill area. Clobbers x7.
.Lwritereg:
    adr     x7, .Lwregtab
    add     x7, x7, x6, lsl #3
    br      x7
.Lwregtab:
.irp n, 0, 1, 2, 3, 4, 5, 6, 7
    str     x5, [sp, #(8 * \n)]
    br      x0
.endr
.irp n, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30
    mov     x\n, x5
    br      x0
.endr
    nop
    br      x0

.balign 8
.Lmagic:
    .quad   0x32534e4350415254              // "TRAPCNS2", TRAP_ABI_MAGIC
.Lfp_words:
    .word   0xffbe7c00, 0x1e284000          // FRINT<32|64><Z|X> scalar: mask, match
    .word   0x9fbfec00, 0x0e21e800          // FRINT<32|64><Z|X> vector: mask, match
    .word   0x3f200c00, 0x19000000          // LDAPUR, LDAPURS, STLUR: mask, match
    .word   0xffc08000, 0xce000000          // EOR3, and with bit 21 BCAX: mask, match
.Lestimate_words:
    .word   0xdffffc00, 0x0ee1d800, 0x5ea1e800 // mask, NEP_ESTIMATE_4S, NEP_ESTIMATE_S
.Lsetf_mask:
    .word   0xffffbc1f
.Lsetf_match:
    .word   0x3a00080d
.Lrmif_mask:
    .word   0xffe07c10
.Lrmif_match:
    .word   0xba000400
