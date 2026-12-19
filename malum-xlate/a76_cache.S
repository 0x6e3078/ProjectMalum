// Cortex-A76 cache maintenance for the 26B131 vma2 kernelcache. inject_el1_shim.py links this at a
// fixed slot at the top of the EL1 shim region and branches XNU's own routines into it. Stock vma2 XNU
// assumes Apple's coherent fabric and 128-byte D-cache lines; the A76 has 64-byte lines.
// Ported from Pectin (github.com/Cosmo/pectin, 967b21c, kernel/patch.py ASM_COHERENCY_FIX).
.text
.balign 4

// CleanPoC_DcacheRegion_internal and its nobarrier variant step 128 bytes, so on the A76 they clean
// only every other line. These replace both loops with one that steps by the CTR_EL0.DminLine size.
// ABI as the originals: x0 = va, x1 = length. Clobber only x0, x1, x2, x9, x10, x11. length 0 is a no-op.
.global a76_clean_poc_dcache_region
a76_clean_poc_dcache_region:
    cbz     x1, 2f
    dsb     sy
    mrs     x9, ctr_el0
    ubfx    x9, x9, #16, #4
    mov     x10, #4
    lsl     x10, x10, x9
    sub     x11, x10, #1
    add     x2, x0, x1
    bic     x0, x0, x11
1:
    dc      civac, x0
    add     x0, x0, x10
    cmp     x0, x2
    b.lo    1b
2:
    dsb     sy
    ret

.global a76_clean_poc_dcache_region_nobarrier
a76_clean_poc_dcache_region_nobarrier:
    cbz     x1, 2f
    mrs     x9, ctr_el0
    ubfx    x9, x9, #16, #4
    mov     x10, #4
    lsl     x10, x10, x9
    sub     x11, x10, #1
    add     x2, x0, x1
    bic     x0, x0, x11
1:
    dc      civac, x0
    add     x0, x0, x10
    cmp     x0, x2
    b.lo    1b
2:
    ret
