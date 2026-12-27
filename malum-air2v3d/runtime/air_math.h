/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
/* AIR's arithmetic functions that need more than one NIR instruction: the ones OpenCL C and Metal's
 * <metal_math> and <metal_integer> share. */
#ifndef MF_AIR_MATH_H
#define MF_AIR_MATH_H

#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_builtin_builder.h"

/* 'op' is the name without "air." and the type ("hypot", "add_sat"), 'a' its operands. 'is_signed': the
 * integer functions' ".s." form. NULL if it is none of them. */
nir_def *mf_air_math(nir_builder *b, const char *op, nir_def *const *a, unsigned count, bool is_signed);

/* The same for the functions whose precision OpenCL C asks more of than Metal: sin, atan2, fmod and others. The
 * native_ and half_ forms do not need these. */
nir_def *mf_air_precise_math(nir_builder *b, const char *op, nir_def *const *a, unsigned count);

/* OpenCL's remainder(x, y), and its quotient's low bits with its sign (remquo) */
nir_def *mf_air_remainder(nir_builder *b, nir_def *x, nir_def *y, nir_def **quotient);

/* An integer converted to 'bits' bits, clamped to what they can hold. */
nir_def *mf_air_int_sat(nir_builder *b, nir_def *x, bool from_signed, bool to_signed, unsigned bits);

/* A 32-bit float converted to an integer: to nearest even ('e'), up ('p'), down ('n') or to zero ('z').
 * Values the type cannot hold are clamped, and NaN is 0. */
nir_def *mf_air_float_to_int(nir_builder *b, nir_def *x, char round, bool to_signed, unsigned bits);

/* A 32-bit float as a half, rounded as above. */
nir_def *mf_air_round_half(nir_builder *b, nir_def *x, char round);

/* The sign of the gamma function at x as an integer (lgamma_r). */
nir_def *mf_air_gamma_sign(nir_builder *b, nir_def *x);

/* Code run only where 'cond' holds, whether the control flow is structured already or still one nir_block per
 * LLVM block (before nir_lower_goto_ifs), where it is a block that jumps to a join block. mf_if_end continues
 * after it, with what mf_if_begin returned. */
nir_block *mf_if_begin(nir_builder *b, nir_def *cond);
void mf_if_end(nir_builder *b, nir_block *join);

/* A loop, in the same two modes: mf_loop_begin, then mf_loop_break_if once, then mf_loop_end. */
struct mf_loop {
    nir_block *head, *exit;
};
struct mf_loop mf_loop_begin(nir_builder *b);
void mf_loop_break_if(nir_builder *b, struct mf_loop *l, nir_def *done);
void mf_loop_end(nir_builder *b, const struct mf_loop *l);

#endif
