// SPDX-License-Identifier: MIT
// llvm.fshl and llvm.fshr, after LLVM's language reference. LLVM makes them from two shifts and an or, so any shader
// that rotates bits can have them.
#pragma once

#include "compiler/nir/nir_builder.h"

/* 'high' and 'low' side by side as one number of twice the width, shifted by 'count' modulo the width: its upper half
 * after a shift to the left, its lower half after one to the right. */
static inline nir_def *air_funnel_shift(nir_builder *b, bool left, nir_def *high, nir_def *low,
                                        nir_def *count) {
    const unsigned bits = high->bit_size;
    if (bits == 1) return left ? high : low; /* a count modulo 1 is 0 */
    nir_def *n = nir_iand_imm(b, nir_u2u32(b, count), bits - 1);
    /* The other half moves by bits - n, which for n = 0 is no valid count: by 1 first, then by bits - 1 - n. */
    nir_def *rest = nir_isub_imm(b, bits - 1, n);
    return left ? nir_ior(b, nir_ishl(b, high, n), nir_ushr(b, nir_ushr_imm(b, low, 1), rest))
                : nir_ior(b, nir_ushr(b, low, n), nir_ishl(b, nir_ishl_imm(b, high, 1), rest));
}
