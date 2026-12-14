/*
 * ravyn_arm64e_el1_shim.c — Pure-EL1 arm64e (PAC/ARMv8.3+) Compatibility Shim for macOS 27.2.1 vma2
 *
 * Runs purely inside XNU at EL1 (HCR_EL2.VM = 0 — ZERO Stage-2 microKVM overhead!).
 * Hooked at sleh_synchronous ESR_EC == 0 (0xfffffe000a0a450c) so syscalls, page faults,
 * interrupts, and all normal ARMv8.2-A instructions incur literally ZERO extra instructions.
 *
 * Tier 1 (Fast Path): On the first EL0 PAC/ARMv8.3 fault in a 16 KiB code page, rewrites all
 *   1-to-1 PAC instructions in that physical page in place via XNU's phystokv direct map,
 *   flushes D/I caches, and returns 0 with PC unchanged. Every 16 KiB code page traps AT MOST
 *   ONCE and runs at 100% native Cortex-A76 speed forever!
 * Tier 3 (Fallback): Emulates non-1:1 instructions (LDRAA/LDRAB, LDAPUR/STLUR, etc.) in place
 *   and advances PC += 4.
 */
#include <stdint.h>

typedef struct {
    uint32_t flavor;
    uint32_t count;
    uint64_t x[29];
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
    uint64_t pc;
    uint32_t cpsr;
    uint32_t pad;
    uint64_t far;
    uint32_t esr;
} __attribute__((packed)) arm_saved_state64_t;

/* XNU vma2 (26B131) phystokv @ 0xfffffe000a09e740 */
typedef uint64_t (*phystokv_fn_t)(uint64_t pa);
#define VMA2_PHYSTOKV_VA 0xfffffe000a09e740ULL

static inline uint64_t get_reg(const arm_saved_state64_t *ss, uint32_t r) {
    if (r < 29) return ss->x[r];
    if (r == 29) return ss->fp;
    if (r == 30) return ss->lr;
    return 0ULL; /* XZR */
}

static inline uint64_t get_reg_sp(const arm_saved_state64_t *ss, uint32_t r) {
    if (r < 29) return ss->x[r];
    if (r == 29) return ss->fp;
    if (r == 30) return ss->lr;
    return ss->sp;
}

static inline void set_reg(arm_saved_state64_t *ss, uint32_t r, uint64_t v) {
    if (r < 29) ss->x[r] = v;
    else if (r == 29) ss->fp = v;
    else if (r == 30) ss->lr = v;
}

static inline void set_reg_sp(arm_saved_state64_t *ss, uint32_t r, uint64_t v) {
    if (r < 29) ss->x[r] = v;
    else if (r == 29) ss->fp = v;
    else if (r == 30) ss->lr = v;
    else ss->sp = v;
}

/* Read/write live EL0 128-bit SIMD register Q0..Q31 safely under -mgeneral-regs-only */
static void read_qreg(uint32_t r, uint64_t out[2]) {
    switch (r & 31u) {
        case  0: __asm__ volatile("str q0,  [%0]" :: "r"(out) : "memory"); break;
        case  1: __asm__ volatile("str q1,  [%0]" :: "r"(out) : "memory"); break;
        case  2: __asm__ volatile("str q2,  [%0]" :: "r"(out) : "memory"); break;
        case  3: __asm__ volatile("str q3,  [%0]" :: "r"(out) : "memory"); break;
        case  4: __asm__ volatile("str q4,  [%0]" :: "r"(out) : "memory"); break;
        case  5: __asm__ volatile("str q5,  [%0]" :: "r"(out) : "memory"); break;
        case  6: __asm__ volatile("str q6,  [%0]" :: "r"(out) : "memory"); break;
        case  7: __asm__ volatile("str q7,  [%0]" :: "r"(out) : "memory"); break;
        case  8: __asm__ volatile("str q8,  [%0]" :: "r"(out) : "memory"); break;
        case  9: __asm__ volatile("str q9,  [%0]" :: "r"(out) : "memory"); break;
        case 10: __asm__ volatile("str q10, [%0]" :: "r"(out) : "memory"); break;
        case 11: __asm__ volatile("str q11, [%0]" :: "r"(out) : "memory"); break;
        case 12: __asm__ volatile("str q12, [%0]" :: "r"(out) : "memory"); break;
        case 13: __asm__ volatile("str q13, [%0]" :: "r"(out) : "memory"); break;
        case 14: __asm__ volatile("str q14, [%0]" :: "r"(out) : "memory"); break;
        case 15: __asm__ volatile("str q15, [%0]" :: "r"(out) : "memory"); break;
        case 16: __asm__ volatile("str q16, [%0]" :: "r"(out) : "memory"); break;
        case 17: __asm__ volatile("str q17, [%0]" :: "r"(out) : "memory"); break;
        case 18: __asm__ volatile("str q18, [%0]" :: "r"(out) : "memory"); break;
        case 19: __asm__ volatile("str q19, [%0]" :: "r"(out) : "memory"); break;
        case 20: __asm__ volatile("str q20, [%0]" :: "r"(out) : "memory"); break;
        case 21: __asm__ volatile("str q21, [%0]" :: "r"(out) : "memory"); break;
        case 22: __asm__ volatile("str q22, [%0]" :: "r"(out) : "memory"); break;
        case 23: __asm__ volatile("str q23, [%0]" :: "r"(out) : "memory"); break;
        case 24: __asm__ volatile("str q24, [%0]" :: "r"(out) : "memory"); break;
        case 25: __asm__ volatile("str q25, [%0]" :: "r"(out) : "memory"); break;
        case 26: __asm__ volatile("str q26, [%0]" :: "r"(out) : "memory"); break;
        case 27: __asm__ volatile("str q27, [%0]" :: "r"(out) : "memory"); break;
        case 28: __asm__ volatile("str q28, [%0]" :: "r"(out) : "memory"); break;
        case 29: __asm__ volatile("str q29, [%0]" :: "r"(out) : "memory"); break;
        case 30: __asm__ volatile("str q30, [%0]" :: "r"(out) : "memory"); break;
        case 31: __asm__ volatile("str q31, [%0]" :: "r"(out) : "memory"); break;
    }
}

static void write_qreg(uint32_t r, const uint64_t in[2]) {
    switch (r & 31u) {
        case  0: __asm__ volatile("ldr q0,  [%0]" :: "r"(in) : "memory"); break;
        case  1: __asm__ volatile("ldr q1,  [%0]" :: "r"(in) : "memory"); break;
        case  2: __asm__ volatile("ldr q2,  [%0]" :: "r"(in) : "memory"); break;
        case  3: __asm__ volatile("ldr q3,  [%0]" :: "r"(in) : "memory"); break;
        case  4: __asm__ volatile("ldr q4,  [%0]" :: "r"(in) : "memory"); break;
        case  5: __asm__ volatile("ldr q5,  [%0]" :: "r"(in) : "memory"); break;
        case  6: __asm__ volatile("ldr q6,  [%0]" :: "r"(in) : "memory"); break;
        case  7: __asm__ volatile("ldr q7,  [%0]" :: "r"(in) : "memory"); break;
        case  8: __asm__ volatile("ldr q8,  [%0]" :: "r"(in) : "memory"); break;
        case  9: __asm__ volatile("ldr q9,  [%0]" :: "r"(in) : "memory"); break;
        case 10: __asm__ volatile("ldr q10, [%0]" :: "r"(in) : "memory"); break;
        case 11: __asm__ volatile("ldr q11, [%0]" :: "r"(in) : "memory"); break;
        case 12: __asm__ volatile("ldr q12, [%0]" :: "r"(in) : "memory"); break;
        case 13: __asm__ volatile("ldr q13, [%0]" :: "r"(in) : "memory"); break;
        case 14: __asm__ volatile("ldr q14, [%0]" :: "r"(in) : "memory"); break;
        case 15: __asm__ volatile("ldr q15, [%0]" :: "r"(in) : "memory"); break;
        case 16: __asm__ volatile("ldr q16, [%0]" :: "r"(in) : "memory"); break;
        case 17: __asm__ volatile("ldr q17, [%0]" :: "r"(in) : "memory"); break;
        case 18: __asm__ volatile("ldr q18, [%0]" :: "r"(in) : "memory"); break;
        case 19: __asm__ volatile("ldr q19, [%0]" :: "r"(in) : "memory"); break;
        case 20: __asm__ volatile("ldr q20, [%0]" :: "r"(in) : "memory"); break;
        case 21: __asm__ volatile("ldr q21, [%0]" :: "r"(in) : "memory"); break;
        case 22: __asm__ volatile("ldr q22, [%0]" :: "r"(in) : "memory"); break;
        case 23: __asm__ volatile("ldr q23, [%0]" :: "r"(in) : "memory"); break;
        case 24: __asm__ volatile("ldr q24, [%0]" :: "r"(in) : "memory"); break;
        case 25: __asm__ volatile("ldr q25, [%0]" :: "r"(in) : "memory"); break;
        case 26: __asm__ volatile("ldr q26, [%0]" :: "r"(in) : "memory"); break;
        case 27: __asm__ volatile("ldr q27, [%0]" :: "r"(in) : "memory"); break;
        case 28: __asm__ volatile("ldr q28, [%0]" :: "r"(in) : "memory"); break;
        case 29: __asm__ volatile("ldr q29, [%0]" :: "r"(in) : "memory"); break;
        case 30: __asm__ volatile("ldr q30, [%0]" :: "r"(in) : "memory"); break;
        case 31: __asm__ volatile("ldr q31, [%0]" :: "r"(in) : "memory"); break;
    }
}

static inline uint64_t translate_el0_read(uint64_t va) {
    uint64_t par = 1;
    __asm__ volatile(
        "at s1e0r, %1\n"
        "isb\n"
        "mrs %0, par_el1\n"
        : "=r"(par) : "r"(va) : "memory"
    );
    if (par & 1ULL) return 0ULL;
    return (par & 0x0000fffffffff000ULL) | (va & 0xfffULL);
}

static inline uint64_t translate_el0_write(uint64_t va) {
    uint64_t par = 1;
    __asm__ volatile(
        "at s1e0w, %1\n"
        "isb\n"
        "mrs %0, par_el1\n"
        : "=r"(par) : "r"(va) : "memory"
    );
    if (par & 1ULL) return 0ULL;
    return (par & 0x0000fffffffff000ULL) | (va & 0xfffULL);
}

static inline uint64_t call_phystokv(uint64_t pa) {
    phystokv_fn_t fn = (phystokv_fn_t)VMA2_PHYSTOKV_VA;
    return fn(pa);
}

/* Shim return codes understood by the sleh_synchronous hook trampoline. */
#define SHIM_HANDLED 0    /* state updated; return to EL0 */
#define SHIM_UNHANDLED 1  /* continue normal EC=0 dispatch (SIGILL) */
#define SHIM_DATA_ABORT 2 /* ss->esr/ss->far now describe an EL0 data abort; dispatch it */

/* AT S1E0R / S1E0W probe. Returns raw PAR_EL1 (bit 0 set = translation failed). */
static inline uint64_t at_el0(uint64_t va, int write) {
    uint64_t par = 1;
    if (write) {
        __asm__ volatile("at s1e0w, %1\nisb\nmrs %0, par_el1\n" : "=r"(par) : "r"(va) : "memory");
    } else {
        __asm__ volatile("at s1e0r, %1\nisb\nmrs %0, par_el1\n" : "=r"(par) : "r"(va) : "memory");
    }
    return par;
}

/* Turn a failed EL0 access into the data abort the hardware would have raised, so XNU's
 * normal user-abort path runs vm_fault (demand paging, COW) or delivers SIGSEGV/SIGBUS.
 * After a successful fault the instruction re-executes, traps again and is emulated. */
static int raise_el0_dabt(arm_saved_state64_t *ss, uint64_t va, uint64_t par, uint32_t wnr) {
    uint32_t fsc = (uint32_t)((par >> 1) & 0x3fu); /* PAR_EL1.FST == ESR DFSC encoding */
    ss->far = va;
    ss->esr = (0x24u << 26) | (1u << 25) | ((wnr & 1u) << 6) | fsc; /* EC=DABT_EL0, IL=1 */
    return SHIM_DATA_ABORT;
}

/* Resolve n bytes at EL0 va (may span two pages) to kernel direct-map aliases.
 * kva[0] covers the first chunk (len0 bytes), kva[1] the rest. Returns 0 on success,
 * SHIM_DATA_ABORT after filling ss->esr/far, or SHIM_UNHANDLED if phystokv fails. */
static int el0_resolve(arm_saved_state64_t *ss, uint64_t va, uint32_t n, int write, uint64_t kva[2],
                       uint32_t *len0) {
    uint32_t first = 0x1000u - (uint32_t)(va & 0xfffULL);
    if (first > n) first = n;
    *len0 = first;
    kva[1] = 0ULL;
    for (uint32_t part = 0; part < 2u; ++part) {
        if (part == 1u && first == n) break;
        uint64_t a = (part == 0u) ? va : (va + first);
        uint64_t par = at_el0(a, write);
        if (par & 1ULL) return raise_el0_dabt(ss, a, par, write ? 1u : 0u);
        uint64_t k = call_phystokv((par & 0x0000fffffffff000ULL) | (a & 0xfffULL));
        if (k == 0ULL) return SHIM_UNHANDLED;
        kva[part] = k;
    }
    return 0;
}

/* Load n (1/2/4/8) bytes little-endian from EL0. Naturally aligned accesses use a single
 * load (single-copy atomic); unaligned ones go byte by byte and may cross a page. */
static int el0_load(arm_saved_state64_t *ss, uint64_t va, uint32_t n, uint64_t *out) {
    uint64_t kva[2];
    uint32_t len0 = 0;
    int rc = el0_resolve(ss, va, n, 0, kva, &len0);
    if (rc != 0) return rc;
    if ((va & (uint64_t)(n - 1u)) == 0ULL) {
        if (n == 1u)
            *out = *(const volatile uint8_t *)kva[0];
        else if (n == 2u)
            *out = *(const volatile uint16_t *)kva[0];
        else if (n == 4u)
            *out = *(const volatile uint32_t *)kva[0];
        else
            *out = *(const volatile uint64_t *)kva[0];
        return 0;
    }
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const volatile uint8_t *p = (i < len0) ? (const volatile uint8_t *)(kva[0] + i)
                                               : (const volatile uint8_t *)(kva[1] + (i - len0));
        v |= (uint64_t)*p << (8u * i);
    }
    *out = v;
    return 0;
}

/* Store n (1/2/4/8) bytes to EL0. Both pages are translated before anything is written. */
static int el0_store(arm_saved_state64_t *ss, uint64_t va, uint32_t n, uint64_t v) {
    uint64_t kva[2];
    uint32_t len0 = 0;
    int rc = el0_resolve(ss, va, n, 1, kva, &len0);
    if (rc != 0) return rc;
    if ((va & (uint64_t)(n - 1u)) == 0ULL) {
        if (n == 1u)
            *(volatile uint8_t *)kva[0] = (uint8_t)v;
        else if (n == 2u)
            *(volatile uint16_t *)kva[0] = (uint16_t)v;
        else if (n == 4u)
            *(volatile uint32_t *)kva[0] = (uint32_t)v;
        else
            *(volatile uint64_t *)kva[0] = v;
        return 0;
    }
    for (uint32_t i = 0; i < n; ++i) {
        volatile uint8_t *p =
            (i < len0) ? (volatile uint8_t *)(kva[0] + i) : (volatile uint8_t *)(kva[1] + (i - len0));
        *p = (uint8_t)(v >> (8u * i));
    }
    return 0;
}

static inline int tier1_rewrite_word(uint32_t w, uint32_t *out) {
    /* RETAA (0xd65f0bff) / RETAB (0xd65f0fff) -> RET (0xd65f03c0) */
    if (w == 0xd65f0bffu || w == 0xd65f0fffu) {
        *out = 0xd65f03c0u;
        return 1;
    }
    /* BLRAAZ / BLRABZ -> BLR Xn */
    if ((w & 0xfffffc1fu) == 0xd63f081fu || (w & 0xfffffc1fu) == 0xd63f0c1fu) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd63f0000u | (rn << 5);
        return 1;
    }
    /* BLRAA / BLRAB -> BLR Xn */
    if ((w & 0xfffffc00u) == 0xd73f0800u || (w & 0xfffffc00u) == 0xd73f0c00u) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd63f0000u | (rn << 5);
        return 1;
    }
    /* BRAAZ / BRABZ -> BR Xn */
    if ((w & 0xfffffc1fu) == 0xd61f081fu || (w & 0xfffffc1fu) == 0xd61f0c1fu) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd61f0000u | (rn << 5);
        return 1;
    }
    /* BRAA / BRAB -> BR Xn */
    if ((w & 0xfffffc00u) == 0xd71f0800u || (w & 0xfffffc00u) == 0xd71f0c00u) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd61f0000u | (rn << 5);
        return 1;
    }
    /* PACIA/IB/DA/DB, AUTIA/IB/DA/DB, PACIZA/B/DZA/B, AUTIZA/B/DZA/B, XPACI, XPACD -> NOP */
    if ((w & 0xffffc000u) == 0xdac10000u || (w & 0xfffff800u) == 0xdac14000u) {
        *out = 0xd503201fu;
        return 1;
    }
    /* PACGA Xd, Xn, Xm -> MOV Xd, XZR */
    if ((w & 0xffe0fc00u) == 0x9ac03000u) {
        uint32_t rd = w & 31u;
        *out = 0xaa1f03e0u | rd;
        return 1;
    }
    /* FEAT_ECV: MRS Xt, CNTVCTSS_EL0 (0xd53be0c0) -> CNTVCT_EL0 (0xd53be040) */
    if ((w & 0xffffffe0u) == 0xd53be0c0u) {
        *out = 0xd53be040u | (w & 31u);
        return 1;
    }
    /* FEAT_ECV: MRS Xt, CNTPCTSS_EL0 (0xd53be0a0) -> CNTPCT_EL0 (0xd53be020) */
    if ((w & 0xffffffe0u) == 0xd53be0a0u) {
        *out = 0xd53be020u | (w & 31u);
        return 1;
    }
    /* SB (0xd50330ff) -> ISB (0xd5033fdf) */
    if (w == 0xd50330ffu) {
        *out = 0xd5033fdfu;
        return 1;
    }
    /* MSR DIT/SSBS/TCO, Xt (register form) and MSR DIT/TCO, #imm (ARMv8.4/8.5).
     * Immediate forms: DIT = 0xd503405f, TCO = 0xd503409f (imm in CRm, bits 11:8).
     * SSBS #imm is left alone: Cortex-A76 r4 implements FEAT_SSBS natively. Do NOT
     * match op2=6 (0xd50340df), that is MSR DAIFSet, a base ARMv8.0 instruction. */
    if ((w & 0xffffffe0u) == 0xd51b42a0u || (w & 0xffffffe0u) == 0xd51b42c0u ||
        (w & 0xffffffe0u) == 0xd51b42e0u || (w & 0xfffff0ffu) == 0xd503405fu ||
        (w & 0xfffff0ffu) == 0xd503409fu) {
        *out = 0xd503201fu; /* NOP */
        return 1;
    }
    if ((w & 0xffffffe0u) == 0xd53b42a0u || (w & 0xffffffe0u) == 0xd53b42c0u ||
        (w & 0xffffffe0u) == 0xd53b42e0u) {
        uint32_t rt = w & 31u;
        *out = 0xaa1f03e0u | rt; /* MOV Xt, XZR */
        return 1;
    }
    return 0;
}

static void flush_code_page(uint64_t kva_page, uint64_t uva_page) {
    /* Clean D-cache by VA to PoU for the kernel alias, invalidate I-cache for the user VA */
    for (uint64_t off = 0; off < 0x4000ULL; off += 64ULL) {
        uint64_t ka = kva_page + off;
        __asm__ volatile("dc cvau, %0" :: "r"(ka) : "memory");
    }
    __asm__ volatile("dsb ish" ::: "memory");
    /* Invalidate I-cache globally (PoU, inner shareable) so every core & alias sees new insns */
    __asm__ volatile("ic ialluis\ndsb ish\nisb" ::: "memory");
    (void)uva_page;
}

/*
 * Entry point placed at 0xfffffe000a864100 in __TEXT_EXEC trailing space.
 * Returns 0 if handled (sleh_synchronous returns immediately to EL0),
 * returns 1 if not handled (fall through to normal XNU SIGILL).
 */
__attribute__((section(".text.entry")))
int ravyn_arm64e_el1_shim(arm_saved_state64_t *ss, uint32_t esr) {
    (void)esr;
    /* Only handle 64-bit EL0 (flavor == 0x15 / ARM_SAVED_STATE64 and CPSR.M[3:0] == 0) */
    if (ss->flavor != 0x15u) return 1;
    if ((ss->cpsr & 0xfu) != 0u) return 1;

    uint64_t pc = ss->pc;
    if ((pc & 3ULL) != 0ULL) return 1;

    uint64_t pa = translate_el0_read(pc);
    if (pa == 0ULL) return 1;

    uint64_t kva = call_phystokv(pa);
    if (kva == 0ULL) return 1;

    uint32_t w = *(volatile uint32_t *)kva;
    uint32_t repl = 0;

    /* === TIER 1: 1-to-1 in-place rewrite of the entire 16 KiB code page === */
    if (tier1_rewrite_word(w, &repl)) {
        /* Verify kernel direct map is writable before modifying */
        uint64_t kva_page = kva & ~0x3fffULL;
        uint64_t par_w = 1;
        __asm__ volatile("at s1e1w, %1\nisb\nmrs %0, par_el1\n" : "=r"(par_w) : "r"(kva_page) : "memory");
        if ((par_w & 1ULL) == 0ULL) {
            volatile uint32_t *p = (volatile uint32_t *)kva_page;
            uint32_t cnt = 0;
            for (uint32_t i = 0; i < 4096u; ++i) {
                uint32_t iw = p[i];
                uint32_t ir = 0;
                if (tier1_rewrite_word(iw, &ir)) {
                    p[i] = ir;
                    cnt++;
                }
            }
            flush_code_page(kva_page, pc & ~0x3fffULL);
            /* Optional boot trace of first few translated EL0 pages (capped in EL2) */
            register uint64_t r0 __asm__("x0") = 0x77770002ULL;
            register uint64_t r1 __asm__("x1") = pc;
            register uint64_t r2 __asm__("x2") = (uint64_t)w;
            register uint64_t r3 __asm__("x3") = (uint64_t)cnt;
            __asm__ volatile("hvc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3));
            /* Re-execute PC directly as native ARMv8.2-A! */
            return 0;
        }
        /* Fallback if somehow read-only in direct map: emulate single instruction */
        if (w == 0xd65f0bffu || w == 0xd65f0fffu) {
            ss->pc = ss->lr;
            return 0;
        }
        if ((w & 0xfffffc1fu) == 0xd63f081fu || (w & 0xfffffc1fu) == 0xd63f0c1fu ||
            (w & 0xfffffc00u) == 0xd73f0800u || (w & 0xfffffc00u) == 0xd73f0c00u) {
            uint32_t rn = (w >> 5) & 31u;
            uint64_t tgt = get_reg(ss, rn);
            ss->lr = pc + 4ULL;
            ss->pc = tgt;
            return 0;
        }
        if ((w & 0xfffffc1fu) == 0xd61f081fu || (w & 0xfffffc1fu) == 0xd61f0c1fu ||
            (w & 0xfffffc00u) == 0xd71f0800u || (w & 0xfffffc00u) == 0xd71f0c00u) {
            uint32_t rn = (w >> 5) & 31u;
            ss->pc = get_reg(ss, rn);
            return 0;
        }
        if ((w & 0xffe0fc00u) == 0x9ac03000u) {
            set_reg(ss, w & 31u, 0ULL);
        }
        ss->pc = pc + 4ULL;
        return 0;
    }

    /* === TIER 3: Non-1:1 ARMv8.3/8.4 instructions === */

    /* 1. LDRAA / LDRAB: 1111_1000_0M1S_iiii_iiii_iW10_nnnn_tttt
     *    mask = 0xff200400, match = 0xf8200400. Pointer authentication is not checked
     *    (Cortex-A76 has no FEAT_PAuth); the PAC field is stripped and the load is done. */
    if ((w & 0xff200400u) == 0xf8200400u) {
        uint32_t rt = w & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t wb = (w >> 11) & 1u;
        uint32_t imm9 = (w >> 12) & 0x1ffu;
        uint32_t sbit = (w >> 22) & 1u;
        int64_t simm = (int64_t)((sbit << 9) | imm9);
        if (sbit) simm |= ~0x3ffLL;
        uint64_t base = get_reg_sp(ss, rn);
        /* Strip PAC signature bits from user pointer (bit 55 == 0 -> 48-bit VA) */
        if ((base & (1ULL << 55)) == 0ULL) base &= 0x0000ffffffffffffULL;
        uint64_t addr = base + (uint64_t)(simm * 8LL);
        uint64_t val = 0;
        int rc = el0_load(ss, addr, 8u, &val);
        if (rc != 0) return rc;
        set_reg(ss, rt, val);
        if (wb) set_reg_sp(ss, rn, addr);
        ss->pc = pc + 4ULL;
        return SHIM_HANDLED;
    }

    /* 1b. FEAT_JSCVT: FJCVTZS Wd, Dn (0x1e7e0000 mask 0xfffffc00).
     *    Wd = low 32 bits of the value truncated toward zero (0 for NaN/Inf/|x| >= 2^84);
     *    NZCV = 0Z00 with Z set only when the conversion is exact and fits in int32
     *    (no fraction, no overflow, not -0.0, not NaN/Inf). */
    if ((w & 0xfffffc00u) == 0x1e7e0000u) {
        uint64_t cpacr = 0;
        __asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
        if (((cpacr >> 20) & 3u) != 3u) {
            __asm__ volatile("msr cpacr_el1, %0\nisb" :: "r"(cpacr | (3ULL << 20)));
        }
        uint32_t rd = w & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint64_t qv[2];
        read_qreg(rn, qv);
        uint64_t bits = qv[0];
        uint32_t sign = (uint32_t)(bits >> 63);
        int32_t exp = (int32_t)((bits >> 52) & 0x7ffu) - 1023;
        uint64_t frac = bits & 0x000fffffffffffffULL;
        uint32_t res = 0u;
        uint32_t zflag = 0u;
        if (exp == 1024 || exp >= 84) {
            res = 0u; /* NaN/Inf, or every integer bit below 2^32 is zero */
        } else if (exp < 0) {
            res = 0u;
            zflag = (bits == 0ULL) ? 1u : 0u; /* +0.0 exact; -0.0 and |x| < 1 are not */
        } else {
            uint64_t mant = (1ULL << 52) | frac;
            /* Only the low 32 bits of the magnitude matter for Wd; a uint64 shift keeps them. */
            uint64_t mag = (exp >= 52) ? (mant << (exp - 52)) : (mant >> (52 - exp));
            int has_frac = (exp < 52) && ((mant & ((1ULL << (52 - exp)) - 1ULL)) != 0ULL);
            res = sign ? (uint32_t)(0u - (uint32_t)mag) : (uint32_t)mag;
            /* In int32 range iff |x| < 2^31, or x == -2^31 exactly. */
            int in_range = (exp < 31) || (exp == 31 && sign && frac == 0ULL);
            zflag = (!has_frac && in_range) ? 1u : 0u;
        }
        set_reg(ss, rd, (uint64_t)res);
        ss->cpsr = (ss->cpsr & ~0xf0000000u) | (zflag ? 0x40000000u : 0u);
        ss->pc = pc + 4ULL;
        return SHIM_HANDLED;
    }

    /* 2. FEAT_LRCPC2: LDAPUR* / STLUR* (8/16/32/64-bit, unscaled signed imm9)
     *    Encoding: ss_011001_oo_0_iiiiiiiii_00_nnnnn_ttttt, mask 0x3f200c00, match 0x19000000.
     *    Release/acquire ordering is provided by DMB ISH before the store / after the load. */
    if ((w & 0x3f200c00u) == 0x19000000u) {
        uint32_t sz   = (w >> 30) & 3u;
        uint32_t opc  = (w >> 22) & 3u;
        uint32_t imm9 = (w >> 12) & 0x1ffu;
        int64_t simm  = (imm9 & 0x100u) ? (int64_t)(imm9 | ~0x1ffULL) : (int64_t)imm9;
        uint32_t rn   = (w >> 5) & 31u;
        uint32_t rt   = w & 31u;
        uint64_t addr = get_reg_sp(ss, rn) + (uint64_t)simm;
        uint32_t nbytes = 1u << sz;
        /* Unallocated: LDAPURSW-style opc=3 at 32 bits, sign-extending opc>=2 at 64 bits. */
        if ((sz == 2u && opc == 3u) || (sz == 3u && opc >= 2u)) return SHIM_UNHANDLED;
        if (opc == 0u) {
            /* STLUR */
            __asm__ volatile("dmb ish" ::: "memory");
            int rc = el0_store(ss, addr, nbytes, get_reg(ss, rt));
            if (rc != 0) return rc;
            __asm__ volatile("dmb ish" ::: "memory");
            ss->pc = pc + 4ULL;
            return SHIM_HANDLED;
        }
        /* LDAPUR / LDAPURS*: opc=1 zero-extend, opc=2 sign-extend to 64, opc=3 sign-extend to 32 */
        uint64_t raw = 0;
        int rc = el0_load(ss, addr, nbytes, &raw);
        if (rc != 0) return rc;
        uint64_t v = raw;
        if (opc != 1u && sz < 3u) {
            uint32_t bitsz = 8u * nbytes;
            int64_t sx = (int64_t)(raw << (64u - bitsz)) >> (64u - bitsz);
            v = (opc == 2u) ? (uint64_t)sx : (uint64_t)(uint32_t)sx;
        }
        __asm__ volatile("dmb ish" ::: "memory");
        set_reg(ss, rt, v);
        ss->pc = pc + 4ULL;
        return SHIM_HANDLED;
    }

    /* 3. FEAT_SHA3 (ARMv8.2-SHA3, emitted by Apple arm64e clang in SecurityAgent/apsd/etc.):
     *    - EOR3 Vd.16B, Vn.16B, Vm.16B, Va.16B : 1100_1110_000_mmmmm_0_aaaaa_nnnnn_ddddd (mask 0xffe08000, match 0xce000000)
     *    - BCAX Vd.16B, Vn.16B, Vm.16B, Va.16B : 1100_1110_001_mmmmm_0_aaaaa_nnnnn_ddddd (mask 0xffe08000, match 0xce200000)
     *    - RAX1 Vd.2D,  Vn.2D,  Vm.2D          : 1100_1110_011_mmmmm_100011_nnnnn_ddddd  (mask 0xffe0fc00, match 0xce608c00)
     *    - XAR  Vd.2D,  Vn.2D,  Vm.2D, #imm6   : 1100_1110_100_mmmmm_iiiiii_nnnnn_ddddd  (mask 0xffe00000, match 0xce800000) */
    if ((w & 0xff000000u) == 0xce000000u) {
        uint64_t cpacr = 0;
        __asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
        if (((cpacr >> 20) & 3u) != 3u) {
            __asm__ volatile("msr cpacr_el1, %0\nisb" :: "r"(cpacr | (3ULL << 20)));
        }
        uint32_t rd = w & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rm = (w >> 16) & 31u;
        uint64_t vn[2], vm[2], va[2], vd[2];
        if ((w & 0xffe08000u) == 0xce000000u) {
            /* EOR3: Vd = Vn ^ Vm ^ Va */
            uint32_t ra = (w >> 10) & 31u;
            read_qreg(rn, vn);
            read_qreg(rm, vm);
            read_qreg(ra, va);
            vd[0] = vn[0] ^ vm[0] ^ va[0];
            vd[1] = vn[1] ^ vm[1] ^ va[1];
            write_qreg(rd, vd);
            ss->pc = pc + 4ULL;
            return 0;
        }
        if ((w & 0xffe08000u) == 0xce200000u) {
            /* BCAX: Vd = Vn ^ (Vm & ~Va) */
            uint32_t ra = (w >> 10) & 31u;
            read_qreg(rn, vn);
            read_qreg(rm, vm);
            read_qreg(ra, va);
            vd[0] = vn[0] ^ (vm[0] & ~va[0]);
            vd[1] = vn[1] ^ (vm[1] & ~va[1]);
            write_qreg(rd, vd);
            ss->pc = pc + 4ULL;
            return 0;
        }
        if ((w & 0xffe0fc00u) == 0xce608c00u) {
            /* RAX1: Vd[i] = Vn[i] ^ ROL64(Vm[i], 1) */
            read_qreg(rn, vn);
            read_qreg(rm, vm);
            vd[0] = vn[0] ^ ((vm[0] << 1) | (vm[0] >> 63));
            vd[1] = vn[1] ^ ((vm[1] << 1) | (vm[1] >> 63));
            write_qreg(rd, vd);
            ss->pc = pc + 4ULL;
            return 0;
        }
        if ((w & 0xffe00000u) == 0xce800000u) {
            /* XAR: Vd[i] = ROR64(Vn[i] ^ Vm[i], imm6) */
            uint32_t imm6 = (w >> 10) & 63u;
            read_qreg(rn, vn);
            read_qreg(rm, vm);
            uint64_t t0 = vn[0] ^ vm[0];
            uint64_t t1 = vn[1] ^ vm[1];
            if (imm6 == 0u) {
                vd[0] = t0;
                vd[1] = t1;
            } else {
                vd[0] = (t0 >> imm6) | (t0 << (64u - imm6));
                vd[1] = (t1 >> imm6) | (t1 << (64u - imm6));
            }
            write_qreg(rd, vd);
            ss->pc = pc + 4ULL;
            return 0;
        }
    }

    /* SMP race guard: another core may have just finished Tier-1 page rewriting
     * between this core's instruction fetch (which trapped on PAC/BTI/ECV) and
     * our load of *kva here. If *kva is now a rewritten ARMv8.2 instruction,
     * invalidate I-cache and cleanly retry ss->pc instead of raising SIGILL! */
    if (w == 0xd503201fu || w == 0xd65f03c0u || w == 0xd5033fdfu ||
        (w & 0xfffffc1fu) == 0xd63f0000u || (w & 0xfffffc1fu) == 0xd61f0000u ||
        (w & 0xffffffe0u) == 0xaa1f03e0u || (w & 0xffffffe0u) == 0xd53be040u ||
        (w & 0xffffffe0u) == 0xd53be020u) {
        __asm__ volatile("ic ialluis\ndsb ish\nisb" ::: "memory");
        return 0;
    }

    /* Unhandled EL0 EC=0 opcode: log first 16 via HVC before normal SIGILL */
    {
        register uint64_t r0 __asm__("x0") = 0x77770001ULL;
        register uint64_t r1 __asm__("x1") = pc;
        register uint64_t r2 __asm__("x2") = (uint64_t)w;
        register uint64_t r3 __asm__("x3") = pa;
        __asm__ volatile("hvc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3));
    }
    return 1;
}

/*
 * Universal GICv2 / GICv3 helpers for pe_fiq.c and sleh_fiq (Raspberry Pi 5 GIC-400 + Orange Pi GICv3!)
 * XNU globals populated by pe_fiq_init:
 *   g_gicd_va @ 0xfffffe000ac7d8f8 (reg[0])
 *   g_gicc_va @ 0xfffffe000ac7d900 (reg[1] = GICC on GICv2, GICR on GICv3)
 */
#define VMA2_GICD_VA_PTR 0xfffffe000ac7d8f8ULL
#define VMA2_GICC_VA_PTR 0xfffffe000ac7d900ULL

static inline void hvc_crumb(uint64_t id, uint64_t a0, uint64_t a1) {
    register uint64_t x0 __asm__("x0") = 0x77770003ULL;
    register uint64_t x1 __asm__("x1") = id;
    register uint64_t x2 __asm__("x2") = a0;
    register uint64_t x3 __asm__("x3") = a1;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
}

static inline int has_gicv3_sysregs(void) {
    uint64_t pfr0 = 0;
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    return (((pfr0 >> 24) & 0xfULL) != 0ULL);
}

/* Called at 0xfffffe000a7f7b24 in pe_fiq_init.
 * Returns 1 if GICv2 handled (caller jumps straight to epilogue 0xfffffe000a7f7c88),
 * returns 0 if GICv3 (caller continues stock GICR/ICC setup). */
__attribute__((section(".text.gicv2")))
int ravyn_gicv2_pe_fiq_init(void) {
    if (has_gicv3_sysregs()) return 0;
    volatile uint32_t *gicd = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICD_VA_PTR);
    volatile uint32_t *gicc = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICC_VA_PTR);
    if (!gicd || !gicc) return 1;
    /* Route all SGIs/PPIs as Group 1 IRQs (matches Pi 5 ATF Non-Secure GIC-400!)
     * FIQEn=0 ensures SGI #1 IPIs, SPIs, and PPI 27 all arrive on IRQ -> sleh_irq. */
    gicd[0x000 / 4] = 3u;               /* GICD_CTLR = EnableGrp0 | EnableGrp1 */
    gicd[0x080 / 4] = 0xffffffffu;      /* GICD_IGROUPR0 = Group 1 (RAZ/WI in NS) */
    for (uint32_t i = 0; i < 8; ++i) {
        gicd[(0x400 / 4) + i] = 0u;     /* GICD_IPRIORITYR0..7 */
    }
    gicd[0x100 / 4] = 0x0800ffffu;      /* GICD_ISENABLER0: SGIs 0..15 + PPI 27 (vtimer) */
    gicc[0x008 / 4] = 3u;               /* GICC_BPR */
    gicc[0x004 / 4] = 0xffu;            /* GICC_PMR = 0xff */
    gicc[0x000 / 4] = 7u;               /* GICC_CTLR = EnableGrp0 | EnableGrp1 (FIQEn=0!) */
    __asm__ volatile("dsb sy\nisb" ::: "memory");
    hvc_crumb(0x6100ULL, ((uint64_t)gicd[0] << 32) | gicd[0x100/4], ((uint64_t)gicc[0] << 32) | gicc[1]);
    return 1;
}

__attribute__((section(".text.gicv2")))
uint64_t ravyn_gic_read_iar0(void) {
    if (has_gicv3_sysregs()) {
        uint64_t v = 0;
        __asm__ volatile("mrs %0, S3_0_C12_C8_0" : "=r"(v));
        return v;
    }
    volatile uint32_t *gicc = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICC_VA_PTR);
    if (!gicc) return 0x3ffULL;
    return (uint64_t)gicc[0x00c / 4]; /* GICC_IAR */
}

__attribute__((section(".text.gicv2")))
void ravyn_gic_write_eoir0(uint64_t iar) {
    if (has_gicv3_sysregs()) {
        __asm__ volatile("msr S3_0_C12_C8_1, %0\nisb" :: "r"(iar));
        return;
    }
    volatile uint32_t *gicc = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICC_VA_PTR);
    if (gicc) {
        gicc[0x010 / 4] = (uint32_t)iar; /* GICC_EOIR */
        __asm__ volatile("dsb sy\nisb" ::: "memory");
    }
}

/* Replaces AppleARMGICv2::initSharedInterface (0xfffffe0007fb06c8): its loops call
 * writeReg32() without the base, so they store to literal 0x408/0x808. */
__attribute__((section(".text.gicv2")))
void ravyn_gicv2_init_dist(uint8_t *self) {
    uint32_t num_irqs = *(volatile uint32_t *)(self + 168);
    volatile uint32_t *gicd = *(volatile uint32_t * volatile *)(self + 208);
    if (!gicd) return;
    uint32_t grp_regs = (num_irqs + 31u) >> 5;
    for (uint32_t i = 1; i < grp_regs; ++i) {
        gicd[(0x080 / 4) + i] = 0xffffffffu;  /* GICD_IGROUPR -> Group 1 */
    }
    uint32_t regs = (num_irqs + 3u) >> 2;
    for (uint32_t i = 8; i < regs; ++i) {
        gicd[(0x400 / 4) + i] = 0u;           /* GICD_IPRIORITYR */
        gicd[(0x800 / 4) + i] = 0x01010101u;  /* GICD_ITARGETSR -> CPU0 */
    }
    gicd[0x000 / 4] = 3u;                     /* GICD_CTLR = EnableGrp0 | EnableGrp1 */
    __asm__ volatile("dsb sy\nisb" ::: "memory");
}

/* Replaces AppleARMGICv2::initBankedInterface (0xfffffe0007fb072c): same missing-base
 * writeReg32() calls, storing to literal 0x400/0x800. */
__attribute__((section(".text.gicv2")))
void ravyn_gicv2_init_cpu(uint8_t *self) {
    volatile uint32_t *gicd = *(volatile uint32_t * volatile *)(self + 208);
    volatile uint32_t *gicc = *(volatile uint32_t * volatile *)(self + 216);
    if (gicd) {
        gicd[0x080 / 4] = 0xffffffffu;        /* GICD_IGROUPR0 -> Group 1 */
        for (uint32_t i = 0; i < 8; ++i) {
            gicd[(0x400 / 4) + i] = 0u;       /* SGI/PPI priorities */
        }
        gicd[0x100 / 4] = 0x0800ffffu;        /* Enable SGIs 0..15 + PPI 27 (vtimer) */
    }
    if (gicc) {
        gicc[0x008 / 4] = 3u;                 /* GICC_BPR */
        gicc[0x004 / 4] = 0xffu;              /* GICC_PMR */
        gicc[0x000 / 4] = 7u;                 /* GICC_CTLR = EnableGrp0 | EnableGrp1 (FIQEn=0!) */
    }
    __asm__ volatile("dsb sy\nisb" ::: "memory");
}

/* Non-Secure GICv2 delivers ARM Virtual Timer PPI 27 as an IRQ (not FIQ),
 * BOTH during early boot (before AppleARMGICv2 attaches) AND after IOKit starts.
 * Hooked at sleh_irq (0xfffffe000a0a7e38):
 *   Returns 0 if handled here (trampoline jumps to 0xfffffe000a0a7e64),
 *   Returns gInterruptController (in x0) to dispatch via handleInterrupt (0xfffffe000a0a7e40). */
#define VMA2_RTCLOCK_INTR  0xfffffe000a0b17e4ULL
#define VMA2_G_INT_CTRL    0xfffffe000ac7d8d0ULL

__attribute__((section(".text.gicv2")))
uint64_t ravyn_gicv2_sleh_irq_hook(void) {
    uint64_t ic = *(volatile uint64_t *)VMA2_G_INT_CTRL;
    if (has_gicv3_sysregs()) {
        return ic;
    }
    /* Clear any EL2 WFX virtual-IRQ relay pulse (HCR_EL2.IMO|VI) on entry to sleh_irq.
     * Harmless no-op on QEMU; guarantees IMO|VI never leaks past sleh_irq on Pi 5. */
    {
        register uint64_t r0 __asm__("x0") = 0x77770007ULL;
        __asm__ volatile("hvc #0" : "+r"(r0) :: "memory");
    }
    volatile uint32_t *gicc = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICC_VA_PTR);
    if (!gicc) return ic;
    uint32_t hppir = gicc[0x018 / 4] & 0x3ffu; /* Non-destructive peek (GICC_HPPIR) */
    if (ic == 0ULL && hppir != 27u) {
        hvc_crumb(0x6200ULL, hppir, gicc[0x000 / 4]);
    }
    if (hppir == 27u || ic == 0ULL) {
        uint32_t iar = gicc[0x00c / 4]; /* GICC_IAR */
        uint32_t intid = iar & 0x3ffu;
        if (intid == 27u) {
            uint64_t tpidr = 0;
            __asm__ volatile("mrs %0, tpidr_el1" : "=r"(tpidr));
            uint64_t cpu_data = *(volatile uint64_t *)(tpidr + 408);
            if (cpu_data) {
                *(volatile uint32_t *)(cpu_data + 112) = 0xffffffffu;
            }
            if (cpu_data && *(volatile uint64_t *)(cpu_data + 560) == 0ULL) {
                uint64_t mp = 0;
                __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mp));
                hvc_crumb(0x6300ULL, mp, iar);
            }
            ((void (*)(void))VMA2_RTCLOCK_INTR)();
        }
        if (intid < 1020u) {       /* 1020..1023 are special/spurious IDs: never EOI them */
            gicc[0x010 / 4] = iar; /* GICC_EOIR */
            __asm__ volatile("dsb sy\nisb" ::: "memory");
        }
        /* HPPIR is only a peek: an interrupt that became pending between the HPPIR read and
         * the IAR read can be the one IAR acknowledged. Once the controller exists, hand it
         * back instead of dropping it: re-pend it in the distributor (SGIs keep their source
         * CPU) and let the normal handleInterrupt path acknowledge it again. */
        if (intid != 27u && intid < 1020u && ic != 0ULL) {
            volatile uint32_t *gicd = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICD_VA_PTR);
            if (gicd) {
                if (intid < 16u) {
                    volatile uint8_t *spendsgir = (volatile uint8_t *)gicd + 0xf20u + intid;
                    *spendsgir = (uint8_t)(1u << ((iar >> 10) & 7u));
                } else {
                    gicd[(0x200u / 4u) + (intid / 32u)] = 1u << (intid % 32u); /* GICD_ISPENDR */
                }
                __asm__ volatile("dsb sy\nisb" ::: "memory");
            } else {
                hvc_crumb(0x6400ULL, iar, 0ULL);
            }
            return ic;
        }
        return 0ULL;
    }
    return ic;
}
