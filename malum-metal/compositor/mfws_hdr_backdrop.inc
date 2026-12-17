static nir_def *
half_round_away_at_ties(nir_builder *b, nir_def *value)
{
   nir_def *exp = nir_iand_imm(b, nir_ushr_imm(b, value, 23), 255);
   nir_def *bounded = nir_umin(b, nir_umax(b, exp, nir_imm_int(b, 102)), nir_imm_int(b, 113));
   nir_def *midpoint = nir_ishl(b, nir_imm_int(b, 1), nir_isub(b, nir_imm_int(b, 125), bounded));
   nir_def *significand = nir_ior_imm(b, nir_iand_imm(b, value, 0x7fffff), 0x800000);
   nir_def *discard = nir_iand(b, significand, nir_iadd_imm(b, nir_ishl_imm(b, midpoint, 1), -1));
   nir_def *inside = nir_ult(b, nir_iadd_imm(b, exp, -102), nir_imm_int(b, 41));
   nir_def *bump = nir_iand(b, inside, nir_ieq(b, midpoint, discard));
   return nir_f2f32(b, nir_f2f16_rtne(b, nir_iadd(b, value, nir_b2i32(b, bump))));
}

/* At the measured half-texel coordinates, QuartzCore's sampler truncates
 * the four values to 17 fractional bits at their shared maximum exponent. */
static nir_def *
hdr_backdrop_half_texel(nir_builder *b, nir_def *x, nir_def *y, nir_def *w, nir_def *h, nir_def *pitch)
{
   const unsigned fmt = MFWS_FMT_RGBA16F_RAW;
   nir_def *lx = nir_iadd_imm(b, x, -1), *ly = nir_iadd_imm(b, y, -1);
   nir_def *a = fetch(b, 0, fmt, lx, ly, w, h, pitch);
   nir_def *c = fetch(b, 0, fmt, x, ly, w, h, pitch);
   nir_def *d = fetch(b, 0, fmt, lx, y, w, h, pitch);
   nir_def *e = fetch(b, 0, fmt, x, y, w, h, pitch);
   nir_def *max_bits = nir_umax(b, nir_umax(b, nir_iand_imm(b, a, 0x7fffffff), nir_iand_imm(b, c, 0x7fffffff)),
                               nir_umax(b, nir_iand_imm(b, d, 0x7fffffff), nir_iand_imm(b, e, 0x7fffffff)));
   nir_def *source_finite = nir_ult(b, max_bits, nir_imm_int(b, 0x7f800000));
   nir_def *exp = nir_umin(b, nir_umax(b, nir_ushr_imm(b, max_bits, 23), nir_imm_int(b, 103)), nir_imm_int(b, 142));
   nir_def *scale = nir_ishl_imm(b, nir_isub(b, nir_imm_int(b, 271), exp), 23);
   /* Nonfinite lanes don't use integer alignment. An IEEE sum gives the
    * observed infinity or NaN, and avoids f2i of an infinite input. */
   nir_def *special = nir_fadd(b, nir_fadd(b, a, c), nir_fadd(b, d, e));
   nir_def *zero = nir_imm_float(b, 0.0);
   a = nir_bcsel(b, source_finite, a, zero);
   c = nir_bcsel(b, source_finite, c, zero);
   d = nir_bcsel(b, source_finite, d, zero);
   e = nir_bcsel(b, source_finite, e, zero);
   nir_def *a_fixed = nir_f2i32(b, nir_fmul(b, a, scale));
   nir_def *c_fixed = nir_f2i32(b, nir_fmul(b, c, scale));
   nir_def *d_fixed = nir_f2i32(b, nir_fmul(b, d, scale));
   nir_def *e_fixed = nir_f2i32(b, nir_fmul(b, e, scale));
   nir_def *sum = nir_iadd(b, nir_iadd(b, a_fixed, c_fixed), nir_iadd(b, d_fixed, e_fixed));
   nir_def *unscale = nir_ishl_imm(b, nir_iadd_imm(b, exp, -19), 23);
   nir_def *interpolated = half_round_away_at_ties(b, nir_fmul(b, nir_i2f32(b, sum), unscale));
   return nir_bcsel(b, source_finite, interpolated, special);
}

static nir_def *
hdr_backdrop_quarter(nir_builder *b, nir_def *uv)
{
   nir_def *pi = ubo_load(b, 4, 1, nir_imm_int(b, 16));
   nir_def *w = nir_channel(b, pi, 0), *h = nir_channel(b, pi, 1), *pitch = nir_channel(b, pi, 2);
   nir_def *x = nir_f2i32(b, nir_ffloor(b, nir_fadd_imm(b, nir_channel(b, uv, 0), 0.5)));
   nir_def *y = nir_f2i32(b, nir_ffloor(b, nir_fadd_imm(b, nir_channel(b, uv, 1), 0.5)));
   nir_variable *index = nir_local_variable_create(b->impl, glsl_int_type(), "hdr_backdrop_tap");
   nir_variable *acc = nir_local_variable_create(b->impl, glsl_vec4_type(), "hdr_backdrop_sum");
   nir_store_var(b, index, nir_imm_int(b, 0), 1);
   nir_store_var(b, acc, nir_imm_vec4(b, 0, 0, 0, 0), 15);
   nir_loop *loop = nir_push_loop(b);
   nir_def *k = nir_load_var(b, index);
   nir_break_if(b, nir_ige_imm(b, k, 4));
   nir_def *sx = nir_iadd(b, x, nir_bcsel(b, nir_ieq_imm(b, nir_iand_imm(b, k, 1), 0),
                                         nir_imm_int(b, -1), nir_imm_int(b, 1)));
   nir_def *sy = nir_iadd(b, y, nir_bcsel(b, nir_ieq_imm(b, nir_iand_imm(b, k, 2), 0),
                                         nir_imm_int(b, 1), nir_imm_int(b, -1)));
   nir_def *sample = hdr_backdrop_half_texel(b, sx, sy, w, h, pitch);
   /* Quarter weighting preserves exact finite-half rounding when the
    * f32 sum with the half accumulator is narrowed after each tap. */
   nir_def *sum = nir_fadd(b, nir_load_var(b, acc), nir_fmul_imm(b, sample, 0.25));
   nir_store_var(b, acc, nir_f2f32(b, nir_f2f16_rtne(b, sum)), 15);
   nir_store_var(b, index, nir_iadd_imm(b, k, 1), 1);
   nir_pop_loop(b, loop);
   nir_def *out = nir_load_var(b, acc);
   nir_def *nan = nir_ult(b, nir_imm_int(b, 0x7f800000), nir_iand_imm(b, out, 0x7fffffff));
   return nir_bcsel(b, nan, nir_imm_int(b, 0x7fc00000), out);
}
