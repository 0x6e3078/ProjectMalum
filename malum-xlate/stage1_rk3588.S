/* stage1_rk3588.S — ARM64 Linux Image Stage-1 Relocator for Radxa ROCK 5B (RK3588).
 *
 * Entered from U-Boot booti at EL2 (x0 = firmware FDT PA, MMU=off, D-cache=off, DAIF masked).
 * Enforces Contract 3:
 *   1. Verifies CurrentEL == EL2 before touching any EL2 state.
 *   2. Copies valid firmware FDT into reserved FDT_COPY_PA (outside XNU managed RAM).
 *   3. Relocates EL2 (and in M1 mode: TrustCache, DeviceTree, boot_args, kernelcache, RAMDisk).
 *   4. Verifies external RAMDisk header magic + full IEEE CRC-32 (ARMv8.2-A crc32x/crc32b)
 *      both before and after relocation.
 *   5. Executes complete cache & barrier sequence (dsb sy -> dynamic CTR_EL0.DminLine dc cvac ->
 *      dsb sy -> ic iallu -> dsb sy; isb) before branching to EL2_PA.
 */
.section .text.boot, "ax"
.global _start
_start:
    b       real_start
    .word   0
    .quad   0x80000
    .quad   S1_TOTAL_SZ
    .quad   0x0a
    .quad   0, 0, 0
    .ascii  "ARM\x64"
    .word   0

real_start:
    mov     x17, x0                     /* save U-Boot firmware FDT PA */
    mov     x18, #0                     /* copied FDT totalsize (0 if none) */
    msr     daifset, #0xf
    ldr     x20, =S1_UART2_PA
    adr     x0, msg_banner
    bl      puts

    /* Contract 3: verify CurrentEL == EL2 before touching any EL2 state */
    mrs     x9, CurrentEL
    lsr     x9, x9, #2
    cmp     x9, #2
    b.ne    bad_el
    adr     x0, msg_el2_ok
    bl      puts

    /* Copy valid firmware FDT into reserved FDT_COPY_PA (outside XNU managed RAM) */
    cbz     x17, fdt_none
    tst     x17, #7
    b.ne    fdt_none
    ldr     w3, [x17, #0]
    ldr     w4, =0xedfe0dd0             /* 0xd00dfeed big-endian */
    cmp     w3, w4
    b.ne    fdt_none
    ldr     w5, [x17, #4]
    rev     w5, w5                      /* totalsize */
    cmp     w5, #0x28
    b.lo    fdt_none
    ldr     w6, =S1_FDT_COPY_MAX
    cmp     w5, w6
    b.hi    fdt_none
    mov     x0, x17
    ldr     x1, =S1_FDT_COPY_PA
    add     w2, w5, #3
    bic     w2, w2, #3
    uxtw    x2, w2
    bl      copy4
    uxtw    x18, w5
    adr     x0, msg_fdt_ok
    bl      puts
    b       fdt_done
fdt_none:
    adr     x0, msg_fdt_none
    bl      puts
fdt_done:

    /* Copy EL2 micro-hypervisor -> S1_EL2_PA */
    adr     x10, _start
    ldr     x11, =S1_EL2_OFF
    add     x0, x10, x11
    ldr     x1, =S1_EL2_PA
    ldr     x2, =S1_EL2_COPY_SZ
    bl      copy64

#if !S1_M0_PROBE
    /* Copy TrustCache -> S1_TC_PA */
    adr     x10, _start
    ldr     x11, =S1_TC_OFF
    add     x0, x10, x11
    ldr     x1, =S1_TC_PA
    ldr     x2, =S1_TC_COPY_SZ
    bl      copy64

    /* Copy DeviceTree -> S1_DT_PA */
    adr     x10, _start
    ldr     x11, =S1_DT_OFF
    add     x0, x10, x11
    ldr     x1, =S1_DT_PA
    ldr     x2, =S1_DT_COPY_SZ
    bl      copy64

    /* Record private FDT copy <S1_FDT_COPY_PA, fdt_sz> in /chosen/firmware-fdt if copied */
    cbz     x18, skip_fdt_prop
    ldr     x9, =(S1_DT_PA + S1_OFF_FDT)
    ldr     x1, =S1_FDT_COPY_PA
    str     w1, [x9, #0]
    lsr     x2, x1, #32
    str     w2, [x9, #4]
    str     w18, [x9, #8]
    str     wzr, [x9, #12]
skip_fdt_prop:

    /* Copy boot_args -> S1_BA_PA */
    adr     x10, _start
    ldr     x11, =S1_BA_OFF
    add     x0, x10, x11
    ldr     x1, =S1_BA_PA
    ldr     x2, =S1_BA_COPY_SZ
    bl      copy64

    /* Copy kernelcache -> S1_KC_PA */
    adr     x0, msg_copy_kc
    bl      puts
    ldr     x0, =S1_KC_PA
    bl      puthex
    adr     x0, msg_nl
    bl      puts
    adr     x10, _start
    ldr     x11, =S1_KC_OFF
    add     x0, x10, x11
    ldr     x1, =S1_KC_PA
    ldr     x2, =S1_KC_COPY_SZ
    bl      copy64

#if S1_RTC_SCRATCH_PA != 0
    /* Bring-up shim (M1): zero 16 KiB RAM scratch page for ApplePL031RTC and seed RTCDR (+0x00) */
    ldr     x0, =S1_RTC_SCRATCH_PA
    ldr     x1, =S1_RTC_SCRATCH_SZ
1:  stp     xzr, xzr, [x0], #16
    subs    x1, x1, #16
    b.hi    1b
    ldr     x0, =S1_RTC_SCRATCH_PA
    ldr     w1, =S1_RTC_EPOCH
    str     w1, [x0, #0]
#endif
#endif

#if S1_RD_SZ > 0
    /* Verify preloaded RAMDisk magic and full IEEE CRC-32 at S1_INITRD_STAGE_PA */
    ldr     x0, =(S1_INITRD_STAGE_PA + S1_RD_MAGIC_OFF)
    ldr     x19, [x0]
    ldr     x3, =S1_RD_MAGIC_U64
    cmp     x19, x3
    b.ne    rd_pre_fail
    ldr     x0, =S1_INITRD_STAGE_PA
    ldr     x1, =S1_RD_SZ
    bl      crc32_ieee
    mov     x19, x0
    ldr     w1, =S1_RD_CRC32
    cmp     w0, w1
    b.ne    rd_pre_fail
#if !S1_M0_PROBE
    adr     x0, msg_copy_rd
    bl      puts
    ldr     x0, =S1_RD_PA
    bl      puthex
    adr     x0, msg_nl
    bl      puts
    ldr     x0, =S1_INITRD_STAGE_PA
    ldr     x1, =S1_RD_PA
    ldr     x2, =S1_RD_COPY_SZ
    bl      copy64
    ldr     x0, =S1_RD_PA
    ldr     x1, =S1_RD_SZ
    bl      crc32_ieee
    mov     x19, x0
    ldr     w1, =S1_RD_CRC32
    cmp     w0, w1
    b.ne    rd_post_fail
    adr     x0, msg_rd_ok
    bl      puts
#endif
#endif

    /* Contract 3: complete cache & barrier sequence before jumping to EL2 */
    adr     x0, msg_jump
    bl      puts
    dsb     sy
    cbz     x18, skip_fl_fdt
    ldr     x0, =S1_FDT_COPY_PA
    add     x1, x0, x18
    bl      clean_poc_range
skip_fl_fdt:
    ldr     x0, =S1_EL2_PA
    ldr     x1, =(S1_EL2_PA + S1_EL2_COPY_SZ)
    bl      clean_poc_range
#if !S1_M0_PROBE
#if S1_RTC_SCRATCH_PA != 0
    ldr     x0, =S1_RTC_SCRATCH_PA
    ldr     x1, =(S1_RTC_SCRATCH_PA + S1_RTC_SCRATCH_SZ)
    bl      clean_poc_range
#endif
    ldr     x0, =S1_PHYS_BASE
    ldr     x1, =S1_TOP_KD
    bl      clean_poc_range
#endif
    dsb     sy
    ic      iallu
    dsb     sy
    isb

    ldr     x1, =S1_EL2_PA
    br      x1

bad_el:
    mov     x19, x9
    adr     x0, msg_bad_el
    bl      puts
    mov     x0, x19
    bl      puthex
    adr     x0, msg_nl
    bl      puts
halt_forever:
    wfe
    b       halt_forever

#if S1_RD_SZ > 0
rd_pre_fail:
    adr     x0, msg_rd_pre_fail
    bl      puts
    mov     x0, x19
    bl      puthex
    adr     x0, msg_nl
    bl      puts
    b       halt_forever

#if !S1_M0_PROBE
rd_post_fail:
    adr     x0, msg_rd_post_fail
    bl      puts
    mov     x0, x19
    bl      puthex
    adr     x0, msg_nl
    bl      puts
    b       halt_forever
#endif
#endif

/* Clean [x0, x1) to PoC using CTR_EL0.DminLine stride */
clean_poc_range:
    cmp     x0, x1
    b.hs    2f
    mrs     x2, ctr_el0
    ubfx    x2, x2, #16, #4
    mov     x3, #4
    lsl     x3, x3, x2
    sub     x4, x3, #1
    bic     x0, x0, x4
1:  dc      cvac, x0
    add     x0, x0, x3
    cmp     x0, x1
    b.lo    1b
2:  ret

copy4:
    cbz     x2, 2f
1:  ldr     w3, [x0], #4
    str     w3, [x1], #4
    subs    x2, x2, #4
    b.hi    1b
2:  ret

copy64:
    cbz     x2, 2f
1:  ldp     x3, x4, [x0], #16
    ldp     x5, x6, [x0], #16
    stp     x3, x4, [x1], #16
    stp     x5, x6, [x1], #16
    ldp     x3, x4, [x0], #16
    ldp     x5, x6, [x0], #16
    stp     x3, x4, [x1], #16
    stp     x5, x6, [x1], #16
    subs    x2, x2, #64
    b.hi    1b
2:  ret

#if S1_RD_SZ > 0
/* Hardware IEEE 802.3 CRC-32 (ARMv8.2-A crc32x/crc32b): x0 = ptr, x1 = len -> w0 */
crc32_ieee:
    mov     w2, #0xffffffff
1:  cmp     x1, #16
    b.lo    2f
    ldp     x4, x5, [x0], #16
    crc32x  w2, w2, x4
    crc32x  w2, w2, x5
    sub     x1, x1, #16
    b       1b
2:  cbz     x1, 3f
    ldrb    w4, [x0], #1
    crc32b  w2, w2, w4
    subs    x1, x1, #1
    b.ne    2b
3:  mvn     w0, w2
    ret
#endif

/* DW-8250 UART2 puts (x20 = UART2_PA, LSR=+0x14 bit 5 THRE, THR=+0x00) */
puts:
    ldrb    w1, [x0], #1
    cbz     w1, 2f
1:  ldr     w2, [x20, #0x14]
    tbz     w2, #5, 1b
    str     w1, [x20, #0x00]
    b       puts
2:  ret

/* Print 64-bit hex x0 via DW-8250 (clobbers x0-x5) */
puthex:
    mov     x3, x0
    mov     x4, #60
1:  lsr     x5, x3, x4
    and     x5, x5, #0xf
    cmp     x5, #10
    b.lo    2f
    add     x5, x5, #('a' - 10)
    b       3f
2:  add     x5, x5, #'0'
3:  ldr     w2, [x20, #0x14]
    tbz     w2, #5, 3b
    str     w5, [x20, #0x00]
    subs    x4, x4, #4
    b.ge    1b
    ret

msg_banner:       .asciz "\r\n[RK3588-S1] Stage-1 Relocator Online on Radxa ROCK 5B (UART2 DW-8250)!\r\n"
msg_el2_ok:       .asciz "[RK3588-S1] CurrentEL == EL2 verified.\r\n"
msg_bad_el:       .asciz "[RK3588-S1] FATAL: CurrentEL != EL2, got 0x"
msg_fdt_ok:       .asciz "[RK3588-S1] Firmware FDT copied to reserved 0x40100000.\r\n"
msg_fdt_none:     .asciz "[RK3588-S1] No valid firmware FDT in x0.\r\n"
#if !S1_M0_PROBE
msg_copy_kc:      .asciz "[RK3588-S1] Relocating macOS 27.2.1 (26B131) vma2 -> 0x"
#endif
#if S1_RD_SZ > 0
#if !S1_M0_PROBE
msg_copy_rd:      .asciz "[RK3588-S1] Preload RAMDisk CRC-32 OK; relocating -> 0x"
msg_rd_ok:        .asciz "[RK3588-S1] Relocated RAMDisk CRC-32 verified.\r\n"
msg_rd_post_fail: .asciz "[RK3588-S1] FATAL: Relocated RAMDisk CRC-32 mismatch, got 0x"
#endif
msg_rd_pre_fail:  .asciz "[RK3588-S1] FATAL: Preloaded RAMDisk missing/corrupt @ 0x10000000, got 0x"
#endif
msg_jump:         .asciz "[RK3588-S1] Cleaning PoC caches & branching to EL2 @ 0x40080000...\r\n"
msg_nl:           .asciz "\r\n"
.balign 4
