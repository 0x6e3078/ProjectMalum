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

// Entry hook for _wimg_to_pte(unsigned int wimg [w0], pmap_paddr_t pa [x1]). XNU zero-fills pages through
// the cacheable physmap, then maps them write-combined, uncached or write-through. Dirty physmap lines
// left in the A76's L1/L2 are evicted later, over whatever the device or the new mapping wrote: 64-byte
// zero strips in app data. Before a non-write-back PTE is built, clean+invalidate the 16 KiB page to PoC
// through its physmap alias. Write-back (wimg & 0xc == 0) costs two instructions and no memory traffic.
// Replays the overwritten mov x8, x0 and resumes at _wimg_to_pte+4. Preserves x0..x7, x17..x30, sp.
.global a76_wimg_to_pte_hook
a76_wimg_to_pte_hook:
    mov     x8, x0
    tst     w8, #0xc
    b.ne    1f
    b       a76_wimg_to_pte_resume
1:
    bic     x9, x1, #0x3fff
    mov     x14, #0x4000
    adr     x16, 2f
    b       a76_clean_managed_pa_range_x16
2:
    b       a76_wimg_to_pte_resume

// Post-zeroing hook in _bzero_phys_internal: replaces both cbz w25, next_chunk sites. A managed page
// (w25 == 0) is zeroed through the cacheable physmap even when its pp_attr wimg (w22) is already
// non-write-back, so clean+invalidate the bytes just zeroed, [pa (x20), pa + count ([sp, #0x28])), to
// PoC before the next chunk. w25 != 0 (zeroed through a per-CPU window) unmaps as before. Preserves
// x0..x8, x17..x30 and sp.
.global a76_bzero_phys_post
a76_bzero_phys_post:
    cbnz    w25, 1f
    tst     w22, #0xc
    b.eq    2f
    mov     x9, x20
    ldr     x14, [sp, #0x28]
    adr     x16, 2f
    b       a76_clean_managed_pa_range_x16
1:
    b       a76_bzero_phys_unmap
2:
    b       a76_bzero_phys_next

// Shared leaf: clean+invalidate [pa, pa + len) to PoC through the physmap, if pa is managed DRAM.
//   In: x9 = pa, x14 = length in bytes, x16 = return address. Clobbers x9..x15 only.
//   Skips len 0 and anything outside [vm_first_phys, vm_last_phys) (MMIO, early boot before the VM is
//   up). Translates like XNU's phystokv(): the ptov_table entries {pa, va, len} first (8 of 0x18 bytes;
//   len 0 ends the table), then gPhysBase/gVirtBase, bounded by real_phys_size.
a76_clean_managed_pa_range_x16:
    cbz     x14, 9f
    adrp    x10, a76_vm_first_phys
    ldr     x11, [x10, #:lo12:a76_vm_first_phys]
    adrp    x10, a76_vm_last_phys
    ldr     x12, [x10, #:lo12:a76_vm_last_phys]
    cmp     x9, x11
    ccmp    x9, x12, #2, hs
    b.hs    9f

    adrp    x11, a76_ptov_table
    add     x11, x11, #:lo12:a76_ptov_table
    add     x12, x11, #0xc0
3:
    ldr     x15, [x11, #0x10]
    cbz     x15, 5f
    ldr     x13, [x11, #0x0]
    subs    x10, x9, x13
    ccmp    x10, x15, #2, hs
    b.lo    4f
    add     x11, x11, #0x18
    cmp     x11, x12
    b.lo    3b
    b       5f
4:
    ldr     x13, [x11, #0x8]
    add     x10, x13, x10
    b       6f

5:
    adrp    x11, a76_gphys_base
    ldr     x12, [x11, #:lo12:a76_gphys_base]
    adrp    x11, a76_real_phys_size
    ldr     x15, [x11, #:lo12:a76_real_phys_size]
    subs    x10, x9, x12
    ccmp    x10, x15, #2, hs
    b.hs    9f
    adrp    x11, a76_gvirt_base
    ldr     x12, [x11, #:lo12:a76_gvirt_base]
    cbz     x12, 9f
    add     x10, x12, x10

6:
    dsb     sy
    mrs     x11, ctr_el0
    ubfx    x11, x11, #16, #4
    mov     x12, #4
    lsl     x12, x12, x11
    sub     x13, x12, #1
    add     x15, x10, x14
    bic     x10, x10, x13
7:
    dc      civac, x10
    add     x10, x10, x12
    cmp     x10, x15
    b.lo    7b
    dsb     sy
9:
    br      x16
