/* SPDX-License-Identifier: MIT
 *
 * ARMv8.4-FlagM (FEAT_FlagM) and ARMv8.5-FlagM2 (FEAT_FlagM2) EL0 trap emulation
 * for the Project Malum 26B131 vma2 EL1 shim (Cortex-A76 / ARMv8.2-A).
 *
 * Freestanding C (no libc, no floating-point, no mutable globals; -ffixed-x18
 * and -mgeneral-regs-only safe).
 *
 * Instructions emulated:
 *   FEAT_FlagM  (ID_AA64ISAR0_EL1.TS >= 1):
 *     - CFINV                 0xd500401f
 *     - RMIF  Xn, #imm6, #mask  (w & 0xffe07c10) == 0xba000400
 *     - SETF8 Wn              (w & 0xfffffc1f) == 0x3a00080d
 *     - SETF16 Wn             (w & 0xfffffc1f) == 0x3a00480d
 *   FEAT_FlagM2 (ID_AA64ISAR0_EL1.TS >= 2):
 *     - AXFLAG                0xd500405f
 *     - XAFLAG                0xd500403f
 *
 * Returns:
 *   1 = emulated (ss->cpsr[31:28] updated, ss->pc += 4); 0 = not FlagM/FlagM2, *ss untouched
 */
#ifndef MALUM_FLAGM_EMULATE_H
#define MALUM_FLAGM_EMULATE_H

#include <stdint.h>

/* Included from el0_translate.h, which defines arm_saved_state64_t. */

/* Read general-purpose register Xn where r == 31 denotes XZR/WZR (0), NOT SP.
 * In the Arm ARM A64 ISA, RMIF Xn, SETF8 Wn, and SETF16 Wn all decode Rn == 31
 * via X[n, 64] / X[n, 32] as the zero register (XZR / WZR). */
static inline uint64_t flagm_get_reg(const arm_saved_state64_t *ss, uint32_t r) {
    if (r < 29u) return ss->x[r];
    if (r == 29u) return ss->fp;
    if (r == 30u) return ss->lr;
    return 0ULL; /* XZR */
}

/* Emulate one ARMv8.4-FlagM / ARMv8.5-FlagM2 instruction on the saved EL0 state.
 * Updates only ss->cpsr NZCV bits [31:28] (preserving ss->cpsr[27:0]) and advances
 * ss->pc by 4. Does not touch NEON/FP context slots past arm_saved_state64_t.
 * Returns 1 if handled, 0 if w is not a valid FlagM/FlagM2 encoding. */
static inline int flagm_emulate(arm_saved_state64_t *ss, uint32_t w) {
    uint32_t new_nzcv;

    if (w == 0xd500401fu) {
        /* CFINV: 1101_0101_0000_0000_0100_0000_000_11111 (CRm == 0000, Rt == 11111)
         * PSTATE.C = NOT(PSTATE.C); N, Z, V unchanged. */
        ss->cpsr ^= (1u << 29);
        ss->pc += 4ULL;
        return 1;
    }

    if (w == 0xd500405fu) {
        /* AXFLAG: 1101_0101_0000_0000_0100_0000_010_11111 (CRm == 0000, Rt == 11111)
         * Arm FP condition flags -> external (x86) format:
         *   Z' = Z OR V, C' = C AND NOT(V), N' = 0, V' = 0 (from old PSTATE.NZCV). */
        const uint32_t old_z = (ss->cpsr >> 30) & 1u;
        const uint32_t old_c = (ss->cpsr >> 29) & 1u;
        const uint32_t old_v = (ss->cpsr >> 28) & 1u;
        const uint32_t z = (old_z | old_v) & 1u;
        const uint32_t c = (old_c & ~old_v) & 1u;
        new_nzcv = (z << 2) | (c << 1);
        ss->cpsr = (ss->cpsr & ~0xf0000000u) | (new_nzcv << 28);
        ss->pc += 4ULL;
        return 1;
    }

    if (w == 0xd500403fu) {
        /* XAFLAG: 1101_0101_0000_0000_0100_0000_001_11111 (CRm == 0000, Rt == 11111)
         * External (x86) FP condition flags -> Arm format:
         *   N' = NOT(C) AND NOT(Z)
         *   Z' = Z AND C
         *   C' = C OR Z
         *   V' = NOT(C) AND Z   (all evaluated from old PSTATE.Z and PSTATE.C). */
        const uint32_t old_z = (ss->cpsr >> 30) & 1u;
        const uint32_t old_c = (ss->cpsr >> 29) & 1u;
        const uint32_t n = (~old_c & ~old_z) & 1u;
        const uint32_t z = (old_z & old_c) & 1u;
        const uint32_t c = (old_c | old_z) & 1u;
        const uint32_t v = (~old_c & old_z) & 1u;
        new_nzcv = (n << 3) | (z << 2) | (c << 1) | v;
        ss->cpsr = (ss->cpsr & ~0xf0000000u) | (new_nzcv << 28);
        ss->pc += 4ULL;
        return 1;
    }

    if ((w & 0xffe07c10u) == 0xba000400u) {
        /* RMIF Xn, #imm6, #mask:
         *   1_0_1_11010000_imm6[20:15]_00001[14:10]_Rn[9:5]_0[4]_mask[3:0]
         *   sf (bit 31) == 1 (sf == 0 is UNDEFINED); bit 4 (o2) == 0 (1 is UNDEFINED);
         *   Rn == 31 reads XZR (0).
         *   tmp = ROR64(Xn, imm6)<3:0>; for each bit k in 3..0 where mask<k> == 1,
         *   write tmp<k> into NZCV<k> (3=N, 2=Z, 1=C, 0=V). */
        const uint32_t imm6 = (w >> 15) & 0x3fu;
        const uint32_t rn = (w >> 5) & 0x1fu;
        const uint32_t mask = w & 0xfu;
        const uint64_t xn = flagm_get_reg(ss, rn);
        const uint64_t rot = imm6 ? ((xn >> imm6) | (xn << (64u - imm6))) : xn;
        const uint32_t tmp = (uint32_t)rot & 0xfu;
        const uint32_t old_nzcv = (ss->cpsr >> 28) & 0xfu;
        new_nzcv = (old_nzcv & ~mask) | (tmp & mask);
        ss->cpsr = (ss->cpsr & ~0xf0000000u) | (new_nzcv << 28);
        ss->pc += 4ULL;
        return 1;
    }

    if ((w & 0xfffffc1fu) == 0x3a00080du) {
        /* SETF8 Wn:
         *   0_0_1_11010000_0000_0_0010_Rn[9:5]_0_1101
         *   sf (bit 31) == 0 (sf == 1 is UNDEFINED); sz (bit 14) == 0; Rn == 31 reads WZR (0).
         *   N' = Wn<7>, Z' = (Wn<7:0> == 0), C' = C (unchanged), V' = Wn<8> EOR Wn<7>. */
        const uint32_t rn = (w >> 5) & 0x1fu;
        const uint32_t wn = (uint32_t)flagm_get_reg(ss, rn);
        const uint32_t n = (wn >> 7) & 1u;
        const uint32_t z = ((wn & 0xffu) == 0u) ? 1u : 0u;
        const uint32_t c = (ss->cpsr >> 29) & 1u;
        const uint32_t v = ((wn >> 8) ^ n) & 1u;
        new_nzcv = (n << 3) | (z << 2) | (c << 1) | v;
        ss->cpsr = (ss->cpsr & ~0xf0000000u) | (new_nzcv << 28);
        ss->pc += 4ULL;
        return 1;
    }

    if ((w & 0xfffffc1fu) == 0x3a00480du) {
        /* SETF16 Wn:
         *   0_0_1_11010000_0000_1_0010_Rn[9:5]_0_1101
         *   sf (bit 31) == 0 (sf == 1 is UNDEFINED); sz (bit 14) == 1; Rn == 31 reads WZR (0).
         *   N' = Wn<15>, Z' = (Wn<15:0> == 0), C' = C (unchanged), V' = Wn<16> EOR Wn<15>. */
        const uint32_t rn = (w >> 5) & 0x1fu;
        const uint32_t wn = (uint32_t)flagm_get_reg(ss, rn);
        const uint32_t n = (wn >> 15) & 1u;
        const uint32_t z = ((wn & 0xffffu) == 0u) ? 1u : 0u;
        const uint32_t c = (ss->cpsr >> 29) & 1u;
        const uint32_t v = ((wn >> 16) ^ n) & 1u;
        new_nzcv = (n << 3) | (z << 2) | (c << 1) | v;
        ss->cpsr = (ss->cpsr & ~0xf0000000u) | (new_nzcv << 28);
        ss->pc += 4ULL;
        return 1;
    }

    return 0;
}

#endif /* MALUM_FLAGM_EMULATE_H */
