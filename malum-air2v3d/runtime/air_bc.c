/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
#include "air_bc.h"

static nir_def *rgb565(nir_builder *b, nir_def *word, unsigned at) {
    nir_def *c[3];
    static const uint8_t shift[3] = {11, 5, 0}, bits[3] = {5, 6, 5};
    for (unsigned i = 0; i < 3; i++)
        c[i] = nir_fmul_imm(b, nir_u2f32(b, nir_ubitfield_extract_imm(b, word, at + shift[i], bits[i])),
                            1.0 / ((1 << bits[i]) - 1));
    return nir_vec(b, c, 3);
}

/* The two colours and two between them. In a BC1 block whose first colour is not the larger one, the third is
 * their average and the fourth transparent black. */
static nir_def *color_block(nir_builder *b, bool bc1, nir_def *ends, nir_def *indices, nir_def *texel) {
    nir_def *index = nir_iand_imm(b, nir_ushr(b, indices, nir_ishl_imm(b, texel, 1)), 3);
    nir_def *c0 = rgb565(b, ends, 0), *c1 = rgb565(b, ends, 16);
    nir_def *second = nir_ieq_imm(b, nir_iand_imm(b, index, 1), 1), *between = nir_uge_imm(b, index, 2);
    nir_def *t =
        nir_bcsel(b, between, nir_bcsel(b, second, nir_imm_float(b, 2.0f / 3), nir_imm_float(b, 1.0f / 3)),
                  nir_b2f32(b, second));
    nir_def *alpha = nir_imm_float(b, 1.0f), *black = nir_imm_false(b);
    if (bc1) {
        nir_def *three = nir_uge(b, nir_ushr_imm(b, ends, 16), nir_iand_imm(b, ends, 0xffff));
        t = nir_bcsel(b, nir_iand(b, three, between), nir_imm_float(b, 0.5f), t);
        black = nir_iand(b, three, nir_ieq_imm(b, index, 3));
        alpha = nir_bcsel(b, black, nir_imm_float(b, 0.0f), alpha);
    }
    nir_def *c = nir_flrp(b, c0, c1, nir_replicate(b, t, 3));
    if (bc1) c = nir_bcsel(b, black, nir_imm_vec3(b, 0, 0, 0), c);
    return nir_vec4(b, nir_channel(b, c, 0), nir_channel(b, c, 1), nir_channel(b, c, 2), alpha);
}

/* One channel: two values and six (or four, 0 and 1) between them, in 3-bit indices from bit 16 */
static nir_def *channel_block(nir_builder *b, bool is_signed, nir_def *lo, nir_def *hi, nir_def *texel) {
    nir_def *at = nir_iadd_imm(b, nir_imul_imm(b, texel, 3), 16);
    nir_def *low = nir_ior(b, nir_ushr(b, lo, at), nir_ishl(b, hi, nir_isub_imm(b, 32, at)));
    nir_def *index = nir_iand_imm(
        b, nir_bcsel(b, nir_uge_imm(b, at, 32), nir_ushr(b, hi, nir_iadd_imm(b, at, -32)), low), 7);
    nir_def *e[2], *v[2];
    for (unsigned i = 0; i < 2; i++) {
        e[i] = is_signed ? nir_ibitfield_extract_imm(b, lo, i * 8, 8)
                         : nir_ubitfield_extract_imm(b, lo, i * 8, 8);
        v[i] = is_signed
                   ? nir_fmax(b, nir_fmul_imm(b, nir_i2f32(b, e[i]), 1.0 / 127), nir_imm_float(b, -1.0f))
                   : nir_fmul_imm(b, nir_u2f32(b, e[i]), 1.0 / 255);
    }
    nir_def *eight = nir_ilt(b, e[1], e[0]);
    nir_def *step = nir_bcsel(b, eight, nir_imm_float(b, 1.0f / 7), nir_imm_float(b, 1.0f / 5));
    nir_def *t = nir_bcsel(b, nir_ult_imm(b, index, 2), nir_u2f32(b, index),
                           nir_fmul(b, nir_u2f32(b, nir_iadd_imm(b, index, -1)), step));
    nir_def *r = nir_flrp(b, v[0], v[1], t);
    nir_def *end = nir_bcsel(b, nir_ieq_imm(b, index, 6), nir_imm_float(b, is_signed ? -1.0f : 0.0f),
                             nir_imm_float(b, 1.0f));
    return nir_bcsel(b, nir_iand(b, nir_inot(b, eight), nir_uge_imm(b, index, 6)), end, r);
}

nir_def *mf_bc_texel(nir_builder *b, unsigned kind, bool is_signed, nir_def *block, nir_def *x, nir_def *y) {
    nir_def *w[4] = {NULL}, *zero = nir_imm_float(b, 0.0f), *one = nir_imm_float(b, 1.0f);
    for (unsigned i = 0; i < block->num_components; i++)
        w[i] = nir_channel(b, block, i);
    nir_def *texel = nir_ior(b, nir_ishl_imm(b, y, 2), x);
    if (kind == 1) return color_block(b, true, w[0], w[1], texel);
    nir_def *first = kind == 2 ? NULL : channel_block(b, is_signed, w[0], w[1], texel);
    if (kind == 4) return nir_vec4(b, first, zero, zero, one);
    if (kind == 5) return nir_vec4(b, first, channel_block(b, is_signed, w[2], w[3], texel), zero, one);
    if (kind == 2) {
        nir_def *word = nir_bcsel(b, nir_uge_imm(b, texel, 8), w[1], w[0]);
        nir_def *at = nir_ishl_imm(b, nir_iand_imm(b, texel, 7), 2);
        first = nir_fmul_imm(b, nir_u2f32(b, nir_iand_imm(b, nir_ushr(b, word, at), 15)), 1.0 / 15);
    }
    return nir_vector_insert_imm(b, color_block(b, false, w[2], w[3], texel), first, 3);
}
