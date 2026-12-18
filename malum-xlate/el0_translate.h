/* EL0 saved state and instruction translation for the 26B131 vma2 shim. */
#pragma once
#include <stdint.h>
#include "corecrypto_pages.h"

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
    if (r < 29)
        ss->x[r] = v;
    else if (r == 29)
        ss->fp = v;
    else if (r == 30)
        ss->lr = v;
}

static inline void set_reg_sp(arm_saved_state64_t *ss, uint32_t r, uint64_t v) {
    if (r < 29)
        ss->x[r] = v;
    else if (r == 29)
        ss->fp = v;
    else if (r == 30)
        ss->lr = v;
    else
        ss->sp = v;
}

/* Shim return codes understood by the sleh_synchronous hook trampoline. */
#define SHIM_HANDLED 0    /* state updated; return to EL0 */
#define SHIM_UNHANDLED 1  /* continue normal EC=0 dispatch (SIGILL) */
#define SHIM_DATA_ABORT 2 /* ss->esr/ss->far now describe an EL0 data abort; dispatch it */

/* EL0 SIMD&FP state lives in XNU's saved context, not in the live V registers.
 *
 * ss is the base of the thread's arm_context_t (sleh_synchronous's first argument):
 *   +0x000 arm_saved_state64 (flavor 0x15)   +0x130 arm_neon_saved_state64 flavor (0x17)
 *   +0x140 q0..q31, 16 bytes each            +0x340 fpsr   +0x344 fpcr
 * 26B131: the EL0 exception entry spills Q0..Q31 here (stp q0, q1, [x0, #0x140] at
 * 0xfffffe0009ece420) and the return-to-user path reloads them from the same slots
 * (ldp q0, q1, [x0, #0x140] at 0xfffffe0009eceb24). A result written to a live V register
 * would be overwritten on the way out, so emulated instructions read and write these slots. */
#define CTX_NEON_FLAVOR_OFF 0x130u
#define CTX_NEON_Q_OFF 0x140u
#define ARM_NEON_SAVED_STATE64 0x17u

/* 1 if the context carries a 64-bit NEON save area we can read and write. */
static inline int neon_state_ok(const arm_saved_state64_t *ss) {
    return *(const volatile uint32_t *)((const uint8_t *)ss + CTX_NEON_FLAVOR_OFF) == ARM_NEON_SAVED_STATE64;
}

static inline void read_qreg(const arm_saved_state64_t *ss, uint32_t r, uint64_t out[2]) {
    const volatile uint64_t *q =
        (const volatile uint64_t *)((const uint8_t *)ss + CTX_NEON_Q_OFF + 16u * (r & 31u));
    out[0] = q[0];
    out[1] = q[1];
}

static inline void write_qreg(arm_saved_state64_t *ss, uint32_t r, const uint64_t in[2]) {
    volatile uint64_t *q = (volatile uint64_t *)((uint8_t *)ss + CTX_NEON_Q_OFF + 16u * (r & 31u));
    q[0] = in[0];
    q[1] = in[1];
}

/* FEAT_SHA3 (emitted by Apple arm64e clang in SecurityAgent, apsd, etc.):
 *   EOR3 Vd.16B, Vn.16B, Vm.16B, Va.16B : 1100_1110_000_mmmmm_0_aaaaa_nnnnn_ddddd (mask 0xffe08000, match 0xce000000)
 *   BCAX Vd.16B, Vn.16B, Vm.16B, Va.16B : 1100_1110_001_mmmmm_0_aaaaa_nnnnn_ddddd (mask 0xffe08000, match 0xce200000)
 *   RAX1 Vd.2D,  Vn.2D,  Vm.2D          : 1100_1110_011_mmmmm_100011_nnnnn_ddddd  (mask 0xffe0fc00, match 0xce608c00)
 *   XAR  Vd.2D,  Vn.2D,  Vm.2D, #imm6   : 1100_1110_100_mmmmm_iiiiii_nnnnn_ddddd  (mask 0xffe00000, match 0xce800000)
 * Operates on the saved context and advances PC. Returns SHIM_UNHANDLED, with the state
 * untouched, for any other word or when the context has no NEON save area. */
static inline int sha3_emulate(arm_saved_state64_t *ss, uint32_t w) {
    uint32_t rd = w & 31u;
    uint32_t rn = (w >> 5) & 31u;
    uint32_t rm = (w >> 16) & 31u;
    uint32_t ra = (w >> 10) & 31u;
    uint64_t vn[2], vm[2], va[2] = {0, 0}, vd[2];
    int eor3 = (w & 0xffe08000u) == 0xce000000u;
    int bcax = (w & 0xffe08000u) == 0xce200000u;
    int rax1 = (w & 0xffe0fc00u) == 0xce608c00u;
    int xar = (w & 0xffe00000u) == 0xce800000u;
    if (!(eor3 || bcax || rax1 || xar) || !neon_state_ok(ss)) return SHIM_UNHANDLED;
    read_qreg(ss, rn, vn);
    read_qreg(ss, rm, vm);
    if (eor3 || bcax) read_qreg(ss, ra, va);
    for (uint32_t i = 0; i < 2u; ++i) {
        if (eor3) {
            vd[i] = vn[i] ^ vm[i] ^ va[i]; /* Vd = Vn ^ Vm ^ Va */
        } else if (bcax) {
            vd[i] = vn[i] ^ (vm[i] & ~va[i]); /* Vd = Vn ^ (Vm & ~Va) */
        } else if (rax1) {
            vd[i] = vn[i] ^ ((vm[i] << 1) | (vm[i] >> 63)); /* Vd = Vn ^ ROL64(Vm, 1) */
        } else {
            uint32_t imm6 = (w >> 10) & 63u; /* Vd = ROR64(Vn ^ Vm, imm6) */
            uint64_t t = vn[i] ^ vm[i];
            vd[i] = imm6 ? ((t >> imm6) | (t << (64u - imm6))) : t;
        }
    }
    write_qreg(ss, rd, vd);
    ss->pc += 4ULL;
    return SHIM_HANDLED;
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

/* The caller supplies the aligned 16 KiB direct-map alias containing the fault.
 * FNV-1a over bytes inside __text even on the two partial pages. A match only
 * vetoes writes to this page, regardless of the fault offset or dyld slide. */
static inline int corecrypto_page(const volatile uint32_t *page) {
    const volatile uint8_t *sample = (const volatile uint8_t *)page + CORECRYPTO_SAMPLE_OFFSET;
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (uint32_t i = 0; i < CORECRYPTO_SAMPLE_SIZE; ++i)
        hash = (hash ^ sample[i]) * 0x100000001b3ULL;
    for (uint32_t i = 0; i < sizeof(corecrypto_samples) / sizeof(corecrypto_samples[0]); ++i)
        if (hash == corecrypto_samples[i]) return 1;
    return 0;
}

/* Return -1 to emulate, or the number of replacements. Zero still requires
 * cache maintenance when another core has already rewritten the page. */
static inline int tier1_rewrite_page(volatile uint32_t *page) {
    if (corecrypto_page(page)) return -1;
    int count = 0;
    for (uint32_t i = 0; i < 4096u; ++i) {
        uint32_t replacement;
        if (tier1_rewrite_word(page[i], &replacement)) {
            page[i] = replacement;
            ++count;
        }
    }
    return count;
}

/* Apply the decoded ARMv8.2 substitution to the saved state. As on the
 * rewrite path, no pointer authentication or PSTATE feature is provided. */
static inline int tier1_emulate(arm_saved_state64_t *ss, uint32_t replacement) {
    uint32_t branch = replacement & 0xfffffc1fu;
    if (replacement == 0xd65f03c0u) {
        ss->pc = ss->lr;
    } else if (branch == 0xd61f0000u || branch == 0xd63f0000u) {
        uint64_t target = get_reg(ss, (replacement >> 5) & 31u);
        if (branch == 0xd63f0000u) ss->lr = ss->pc + 4ULL;
        ss->pc = target;
    } else if ((replacement & 0xffffffe0u) == 0xaa1f03e0u) {
        set_reg(ss, replacement & 31u, 0ULL);
        ss->pc += 4ULL;
    } else if (replacement == 0xd503201fu || replacement == 0xd5033fdfu) {
        /* NOP or ISB. The shim issues the barrier before returning to EL0. */
        ss->pc += 4ULL;
    } else {
        /* EL1 reads would circumvent EL0 counter access controls. */
        return SHIM_UNHANDLED;
    }
    return SHIM_HANDLED;
}
