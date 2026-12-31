/* SPDX-License-Identifier: MIT */
/* The ARMv8 Cryptography Extensions (AES, SHA-1, SHA-256, PMULL 64x64) in integer-only C.
 *
 * BCM2837's Cortex-A53 leaves them out, and vma2's corecrypto uses them without a check, so they trap as
 * undefined instructions. lse_el1.c emulates them for the kernel, malum_el1_shim.c for user space.
 *
 * AES looks its S-boxes up in memory, so unlike the real instructions its timing depends on the data. */
#ifndef MALUM_PI3_CRYPTO_COMMON_H
#define MALUM_PI3_CRYPTO_COMMON_H

#include <stdint.h>

/* 1 if w is one of the instructions pi3_crypto_exec() handles. PMULL's .8H form is base NEON and is not. */
static inline int pi3_crypto_match(uint32_t w) {
    return (w & 0xffffcc00u) == 0x4e284800u ||                             /* AESE AESD AESMC AESIMC */
           ((w & 0xffe08c00u) == 0x5e000000u && ((w >> 12) & 7u) != 7u) || /* SHA, three registers */
           ((w & 0xffffcc00u) == 0x5e280800u && ((w >> 12) & 3u) != 3u) || /* SHA, two registers */
           (w & 0xbfe0fc00u) == 0x0ee0e000u;                               /* PMULL PMULL2 .1Q */
}

/* d, n, m: values of Vd, Vn, Vm (bits 63:0 first). Leaves the new Vd in d; d may not overlap n or m.
 * Returns 0, with d untouched, if w is not a cryptography instruction. */
int pi3_crypto_exec(uint32_t w, uint64_t d[2], const uint64_t n[2], const uint64_t m[2]);

#ifdef MALUM_PI3_CRYPTO_EL0 /* needs el0_translate.h */
/* Emulate w for user space on its saved registers. Same contract as sha3_emulate(). */
static inline int pi3_crypto_emulate(arm_saved_state64_t *ss, uint32_t w) {
    uint64_t d[2], n[2], m[2];
    if (!pi3_crypto_match(w) || !neon_state_ok(ss)) return SHIM_UNHANDLED;
    read_qreg(ss, w & 31u, d);
    read_qreg(ss, (w >> 5) & 31u, n);
    read_qreg(ss, (w >> 16) & 31u, m);
    (void)pi3_crypto_exec(w, d, n, m);
    write_qreg(ss, w & 31u, d);
    ss->pc += 4ULL;
    return SHIM_HANDLED;
}
#endif

#endif
