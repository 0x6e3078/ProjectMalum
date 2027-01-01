/* SPDX-License-Identifier: MIT */
/* Pure ARMv8.0-A emulator for the LSE atomics and cryptography instructions that trap from EL1 on Cortex-A53. */
#include "crypto_common.h"
#include "lse_common.h"

void pi3_vreg_read(uint32_t r, uint64_t out[2]);
void pi3_vreg_write(uint32_t r, const uint64_t in[2]);

/* Cryptography instructions come in runs. Going on to the next one saves its trap; interrupts are masked here,
 * so not for too long. */
#define CRYPTO_RUN_MAX 16u

typedef struct {
    uint64_t x[31];
    uint64_t elr;
    uint64_t spsr;
    uint64_t fallback;
} LseFrame;

static inline uint64_t lse_read_reg(const LseFrame *f, uint32_t r) {
    return (r < 31u) ? f->x[r] : 0ULL;
}

static inline uint64_t lse_read_sp_reg(const LseFrame *f, uint32_t r) {
    return (r < 31u) ? f->x[r] : ((uint64_t)(uintptr_t)f + 288ULL);
}

static inline void lse_write_reg(LseFrame *f, uint32_t r, uint64_t v) {
    if (r < 31u) f->x[r] = v;
}

/* Translate for a write. The emulator runs on SP1, where XNU panics on a data abort instead of paging in, so it
 * must not take one itself. On a fault, set ESR_EL1 and FAR_EL1 as if the atomic had aborted from EL1 (Arm DDI
 * 0487, ESR_EL1 and PAR_EL1); forwarding the original frame then lets XNU resolve the page and retry. */
static int el1_translate_write(uint64_t va, uint64_t *ipa) {
    uint64_t par = 1;
    __asm__ volatile("at s1e1w, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    if (par & 1ULL) {
        /* EC, IL, WnR, DFSC */
        uint64_t esr = (0x25ULL << 26) | (1ULL << 25) | (1ULL << 6) | ((par >> 1) & 63ULL);
        __asm__ volatile("msr far_el1, %0\nmsr esr_el1, %1" ::"r"(va), "r"(esr) : "memory");
        return 0;
    }
    *ipa = (par & 0x0000fffffffff000ULL) | (va & 0xfffULL);
    return 1;
}

static int hvc_lse_el2(uint64_t ipa, uint64_t meta, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                       uint64_t *r0, uint64_t *r1) {
    register uint64_t x0 __asm__("x0") = 0x77770010ULL;
    register uint64_t x1 __asm__("x1") = ipa;
    register uint64_t x2 __asm__("x2") = meta;
    register uint64_t x3 __asm__("x3") = a0;
    register uint64_t x4 __asm__("x4") = a1;
    register uint64_t x5 __asm__("x5") = a2;
    register uint64_t x6 __asm__("x6") = a3;
    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2) : "r"(x3), "r"(x4), "r"(x5), "r"(x6) : "memory");
    // EL2 returns success in x2. Forward rejected operations with the original frame.
    if (!x2) return 0;
    *r0 = x0;
    if (r1) *r1 = x1;
    return 1;
}

static int crypto_emulate(LseFrame *f, uint32_t w) {
    uint32_t done = 0;
    while (pi3_crypto_match(w)) {
        uint64_t d[2], n[2], m[2];
        pi3_vreg_read(w & 31u, d);
        pi3_vreg_read((w >> 5) & 31u, n);
        pi3_vreg_read((w >> 16) & 31u, m);
        (void)pi3_crypto_exec(w, d, n, m);
        pi3_vreg_write(w & 31u, d);
        f->elr += 4ULL;
        /* The next page may not be mapped. */
        if (++done == CRYPTO_RUN_MAX || (f->elr & 0xfffULL) == 0ULL) break;
        w = *(const volatile uint32_t *)f->elr;
    }
    return done != 0u;
}

int malum_el1_lse_emulate(LseFrame *f) {
    uint32_t w = *(const volatile uint32_t *)f->elr;
    uint32_t sz = (w >> 30) & 3u;
    uint32_t bytes = 1u << sz;
    uint32_t rs = (w >> 16) & 31u;
    uint32_t rn = (w >> 5) & 31u;
    uint32_t rt = w & 31u;
    uint64_t addr = lse_read_sp_reg(f, rn);

    if ((w & 0xbfa07c00u) == 0x08207c00u) {
        if ((rs & 1u) || (rt & 1u)) return 0;
        uint64_t ipa;
        if (!el1_translate_write(addr, &ipa)) return 0;
        uint32_t reg_bytes = sz ? 8u : 4u;
        uint64_t c0 = lse_read_reg(f, rs), c1 = lse_read_reg(f, rs + 1u);
        uint64_t n0 = lse_read_reg(f, rt), n1 = lse_read_reg(f, rt + 1u);
        uint64_t old0 = 0, old1 = 0;
        if ((addr & (uint64_t)(reg_bytes * 2u - 1u)) != 0ULL ||
            !pi3_lse_casp_aligned_try((volatile void *)addr, reg_bytes, c0, c1, n0, n1, &old0, &old1, 4u)) {
            uint64_t meta = (uint64_t)reg_bytes | (2ULL << 8);
            if (!hvc_lse_el2(ipa, meta, c0, c1, n0, n1, &old0, &old1)) return 0;
        }
        lse_write_reg(f, rs, old0);
        lse_write_reg(f, rs + 1u, old1);
        f->elr += 4ULL;
        return 1;
    }

    if ((w & 0x3fa07c00u) == 0x08a07c00u) {
        uint64_t ipa;
        if (!el1_translate_write(addr, &ipa)) return 0;
        uint64_t cmp_v = lse_read_reg(f, rs);
        uint64_t new_v = lse_read_reg(f, rt);
        uint64_t old_v = 0;
        if ((addr & (uint64_t)(bytes - 1u)) != 0ULL ||
            !pi3_lse_cas_aligned_try((volatile void *)addr, bytes, cmp_v, new_v, &old_v, 4u)) {
            uint64_t meta = (uint64_t)bytes;
            if (!hvc_lse_el2(ipa, meta, cmp_v, new_v, 0ULL, 0ULL, &old_v, 0)) return 0;
        }
        lse_write_reg(f, rs, old_v);
        f->elr += 4ULL;
        return 1;
    }

    if ((w & 0x3f20fc00u) == 0x38208000u || (w & 0x3f208c00u) == 0x38200000u) {
        uint64_t ipa;
        if (!el1_translate_write(addr, &ipa)) return 0;
        uint32_t opc = ((w & 0x3f20fc00u) == 0x38208000u) ? 8u : ((w >> 12) & 7u);
        uint64_t op_v = lse_read_reg(f, rs);
        uint64_t old_v = 0;
        if ((addr & (uint64_t)(bytes - 1u)) != 0ULL ||
            !pi3_lse_rmw_aligned_try((volatile void *)addr, bytes, opc, op_v, &old_v, 4u)) {
            uint64_t meta = (uint64_t)bytes | (1ULL << 8) | ((uint64_t)opc << 16);
            if (!hvc_lse_el2(ipa, meta, op_v, 0ULL, 0ULL, 0ULL, &old_v, 0)) return 0;
        }
        lse_write_reg(f, rt, old_v);
        f->elr += 4ULL;
        return 1;
    }

    return crypto_emulate(f, w);
}
