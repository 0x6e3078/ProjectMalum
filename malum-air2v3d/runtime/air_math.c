/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
/* air_math.c - see air_math.h. V3D has no fused multiply-add and flushes denormals. */
#include "air_math.h"

#include <math.h>
#include <string.h>

/* keeps the tests for NaN, and the sums whose rounding error is wanted */
#define PRECISE (nir_fp_exact | nir_fp_preserve_sz_inf_nan)
#define F(x) nir_imm_float(b, (float)(x))
#define nir_feq_imm(b, x, y) nir_feq(b, x, nir_imm_float(b, (float)(y)))
#define nir_flt_imm(b, x, y) nir_flt(b, x, nir_imm_float(b, (float)(y)))

static nir_block *append_block(nir_builder *b) {
    nir_block *block = nir_block_create(b->impl);
    exec_list_push_tail(&b->impl->body, &block->cf_node.node);
    block->cf_node.parent = &b->impl->cf_node;
    return block;
}

nir_block *mf_if_begin(nir_builder *b, nir_def *cond) {
    if (b->impl->structured) {
        nir_push_if(b, cond);
        return NULL;
    }
    nir_block *then_block = append_block(b), *join = append_block(b);
    nir_goto_if(b, then_block, cond, join);
    b->cursor = nir_after_block(then_block);
    return join;
}

void mf_if_end(nir_builder *b, nir_block *join) {
    if (!join) {
        nir_pop_if(b, NULL);
        return;
    }
    nir_goto(b, join);
    b->cursor = nir_after_block(join);
}

struct mf_loop mf_loop_begin(nir_builder *b) {
    struct mf_loop l = {0};
    if (b->impl->structured) {
        nir_push_loop(b);
        return l;
    }
    l.head = append_block(b);
    nir_goto(b, l.head);
    b->cursor = nir_after_block(l.head);
    return l;
}

void mf_loop_break_if(nir_builder *b, struct mf_loop *l, nir_def *done) {
    if (b->impl->structured) {
        nir_break_if(b, done);
        return;
    }
    nir_block *body = append_block(b);
    l->exit = append_block(b);
    nir_goto_if(b, l->exit, done, body);
    b->cursor = nir_after_block(body);
}

void mf_loop_end(nir_builder *b, const struct mf_loop *l) {
    if (b->impl->structured) {
        nir_pop_loop(b, NULL);
        return;
    }
    nir_goto(b, l->head);
    b->cursor = nir_after_block(l->exit);
}

static nir_def *fsign_of(nir_builder *b, nir_def *magnitude, nir_def *sign) {
    return nir_ior(b, nir_iand_imm(b, magnitude, 0x7fffffff), nir_iand_imm(b, sign, 0x80000000ll));
}

static nir_def *polynomial(nir_builder *b, nir_def *x, const float *c, unsigned n) {
    nir_def *p = F(c[n - 1]);
    for (unsigned i = n - 1; i--;)
        p = nir_fadd_imm(b, nir_fmul(b, p, x), c[i]);
    return p;
}

static nir_def *ln(nir_builder *b, nir_def *x) {
    return nir_fmul_imm(b, nir_flog2(b, x), M_LN2);
}

static nir_def *exp_e(nir_builder *b, nir_def *x) {
    return nir_fexp2(b, nir_fmul_imm(b, x, M_LOG2E));
}

/* ln(1 + x): the rounding error of 1 + x cancels in x / ((1 + x) - 1). */
static nir_def *log1p_(nir_builder *b, nir_def *x) {
    nir_def *u = nir_fadd_imm(b, x, 1.0);
    nir_def *d = nir_fadd_imm(b, u, -1.0);
    nir_def *r = nir_fmul(b, ln(b, u), nir_fdiv(b, x, d));
    r = nir_bcsel(b, nir_feq_imm(b, d, 0.0), x, r);
    return nir_bcsel(b, nir_feq_imm(b, u, INFINITY), u, r);
}

/* e^x - 1: Taylor's series up to 0.5, where the exponential would cancel */
static nir_def *expm1_(nir_builder *b, nir_def *x) {
    static const float c[] = {1.0f,       1.0f / 2,   1.0f / 6,    1.0f / 24,
                              1.0f / 120, 1.0f / 720, 1.0f / 5040, 1.0f / 40320};
    return nir_bcsel(b, nir_flt_imm(b, nir_fabs(b, x), 0.5), nir_fmul(b, x, polynomial(b, x, c, 8)),
                     nir_fadd_imm(b, exp_e(b, x), -1.0));
}

static nir_def *hypot_(nir_builder *b, nir_def *x, nir_def *y) {
    x = nir_fabs(b, x);
    y = nir_fabs(b, y);
    nir_def *big = nir_fmax(b, x, y);
    nir_def *r = nir_fdiv(b, nir_fmin(b, x, y), big);
    nir_def *h = nir_fmul(b, big, nir_fsqrt(b, nir_fadd_imm(b, nir_fmul(b, r, r), 1.0)));
    h = nir_bcsel(b, nir_ior(b, nir_fneu(b, x, x), nir_fneu(b, y, y)), F(NAN), h);
    return nir_bcsel(b, nir_ior(b, nir_feq_imm(b, big, 0.0), nir_feq_imm(b, big, INFINITY)), big, h);
}

static nir_def *cbrt_(nir_builder *b, nir_def *x) {
    nir_def *a = nir_fabs(b, x);
    nir_def *y = nir_fexp2(b, nir_fmul_imm(b, nir_flog2(b, a), 1.0 / 3.0));
    /* one step of Newton's method */
    y = nir_fsub(b, y, nir_fmul_imm(b, nir_fsub(b, y, nir_fdiv(b, a, nir_fmul(b, y, y))), 1.0 / 3.0));
    y = nir_bcsel(b, nir_ior(b, nir_feq_imm(b, a, 0.0), nir_feq_imm(b, a, INFINITY)), a, y);
    return fsign_of(b, y, x);
}

/* erf(x) / x in x^2 up to 1, and erfc(x) e^(x^2) / t in t = 1 / (1 + x / 2) above: Chebyshev interpolations,
 * relative errors 1.3e-9 and 5.5e-11 */
static nir_def *erf_(nir_builder *b, nir_def *x, bool complement) {
    static const float near0[] = {1.12837917f,    -0.376126267f,    0.112835947f,   -0.026854212f,
                                  0.00518908742f, -0.000801686429f, 7.87587506e-05f};
    static const float far[] = {0.282096103f, 0.282050154f,  0.247505452f, 0.170396578f,
                                0.117386743f, -0.133910703f, 0.284355311f, -0.655547971f,
                                0.658014229f, -0.310511437f, 0.0581546906f};
    nir_def *a = nir_fmin(b, nir_fabs(b, x), F(10.5));
    nir_def *inner = nir_fmul(b, x, polynomial(b, nir_fmul(b, x, x), near0, ARRAY_SIZE(near0)));
    nir_def *t = nir_frcp(b, nir_fadd_imm(b, nir_fmul_imm(b, a, 0.5), 1.0));
    nir_def *tail = nir_fmul(b, exp_e(b, nir_fneg(b, nir_fmul(b, a, a))),
                             nir_fmul(b, t, polynomial(b, t, far, ARRAY_SIZE(far))));
    nir_def *outer;
    if (complement) {
        inner = nir_fsub_imm(b, 1.0, inner);
        outer = nir_bcsel(b, nir_flt_imm(b, x, 0.0), nir_fsub_imm(b, 2.0, tail), tail);
    } else {
        outer = fsign_of(b, nir_fsub_imm(b, 1.0, tail), x);
    }
    nir_def *r = nir_bcsel(b, nir_flt_imm(b, a, 1.0), inner, outer);
    return nir_bcsel(b, nir_fneu(b, x, x), x, r);
}

/* ln(gamma(x)) for x > 0: Stirling's series from 7 on, gamma(x) = gamma(x + 7) / (x (x + 1) ... (x + 6)) below.
 * 'divisor' receives the product (1 where it is not used). */
static nir_def *stirling(nir_builder *b, nir_def *x, nir_def **divisor) {
    nir_def *small = nir_flt_imm(b, x, 7.0);
    nir_def *p = x;
    for (unsigned i = 1; i < 7; i++)
        p = nir_fmul(b, p, nir_fadd_imm(b, x, i));
    *divisor = nir_bcsel(b, small, p, F(1.0));
    nir_def *z = nir_bcsel(b, small, nir_fadd_imm(b, x, 7.0), x);
    static const float c[] = {1.0f / 12, -1.0f / 360, 1.0f / 1260};
    nir_def *r = nir_frcp(b, z);
    nir_def *s = nir_fmul(b, r, polynomial(b, nir_fmul(b, r, r), c, 3));
    return nir_fadd(b, nir_fsub(b, nir_fmul(b, nir_fadd_imm(b, z, -0.5), ln(b, z)), z),
                    nir_fadd_imm(b, s, 0.91893853320467274178 /* ln(2 pi) / 2 */));
}

static nir_def *sinpi_(nir_builder *b, nir_def *x) {
    nir_def *r = nir_fsub(b, x, nir_fmul_imm(b, nir_fround_even(b, nir_fmul_imm(b, x, 0.5)), 2.0));
    return nir_fsin(b, nir_fmul_imm(b, r, M_PI));
}

static nir_def *gamma_(nir_builder *b, nir_def *x, bool logarithm) {
    /* gamma(x) gamma(1 - x) = pi / sin(pi x) below 1/2 */
    nir_def *mirror = nir_flt_imm(b, x, 0.5), *divisor;
    nir_def *z = nir_bcsel(b, mirror, nir_fsub_imm(b, 1.0, x), x);
    nir_def *l = stirling(b, z, &divisor);
    nir_def *s = sinpi_(b, x);
    nir_def *pole = nir_iand(b, nir_fge(b, F(0.0), x), nir_feq(b, x, nir_ffloor(b, x)));
    nir_def *huge = nir_feq_imm(b, nir_fabs(b, x), INFINITY);
    if (logarithm) {
        l = nir_fsub(b, l, ln(b, divisor));
        l = nir_bcsel(b, mirror, nir_fsub(b, ln(b, nir_fdiv(b, F(M_PI), nir_fabs(b, s))), l), l);
        return nir_bcsel(b, nir_ior(b, pole, huge), F(INFINITY), l);
    }
    nir_def *g = nir_fdiv(b, exp_e(b, l), divisor);
    g = nir_bcsel(b, mirror, nir_fdiv(b, F(M_PI), nir_fmul(b, s, g)), g);
    g = nir_bcsel(b, nir_feq_imm(b, x, 0.0), nir_frcp(b, x), nir_bcsel(b, pole, F(NAN), g));
    return nir_bcsel(b, nir_feq_imm(b, x, INFINITY), x, g);
}

nir_def *mf_air_gamma_sign(nir_builder *b, nir_def *x) {
    nir_def *f = nir_fmul_imm(b, nir_ffloor(b, x), 0.5);
    nir_def *odd = nir_fneu(b, f, nir_ffloor(b, f));
    return nir_bcsel(b, nir_iand(b, nir_flt_imm(b, x, 0.0), odd), nir_imm_int(b, -1), nir_imm_int(b, 1));
}

/* |x|^y for a whole number y, negative for a negative x and an odd y */
static nir_def *signed_power(nir_builder *b, nir_def *x, nir_def *y, nir_def *odd) {
    nir_def *p = nir_fexp2(b, nir_fmul(b, y, nir_flog2(b, nir_fabs(b, x))));
    return nir_bcsel(b, odd, fsign_of(b, p, x), p);
}

static nir_def *pow_(nir_builder *b, nir_def *x, nir_def *y) {
    nir_def *whole = nir_feq(b, y, nir_ffloor(b, y));
    nir_def *half = nir_fmul_imm(b, y, 0.5);
    nir_def *odd = nir_iand(b, whole, nir_fneu(b, half, nir_ffloor(b, half)));
    nir_def *p = signed_power(b, x, y, odd);
    nir_def *negative = nir_iand(b, nir_flt_imm(b, x, 0.0), nir_fneu(b, x, F(-INFINITY)));
    p = nir_bcsel(b, nir_iand(b, negative, nir_inot(b, whole)), F(NAN), p);
    return nir_bcsel(b, nir_ior(b, nir_feq_imm(b, y, 0.0), nir_feq_imm(b, x, 1.0)), F(1.0), p);
}

static nir_def *nextafter_(nir_builder *b, nir_def *x, nir_def *y) {
    nir_def *zero = nir_feq_imm(b, x, 0.0);
    nir_def *away = nir_ieq(b, nir_flt(b, x, y), nir_flt(b, F(0.0), x));
    nir_def *r = nir_bcsel(b, away, nir_iadd_imm(b, x, 1), nir_iadd_imm(b, x, -1));
    r = nir_bcsel(b, zero, nir_ior_imm(b, nir_iand_imm(b, y, 0x80000000ll), 1), r);
    r = nir_bcsel(b, nir_feq(b, x, y), y, r);
    return nir_bcsel(b, nir_fneu(b, x, x), x, nir_bcsel(b, nir_fneu(b, y, y), y, r));
}

static nir_def *logb_(nir_builder *b, nir_def *x) {
    nir_def *e = nir_iand_imm(b, nir_ushr_imm(b, x, 23), 0xff);
    nir_def *r = nir_i2f32(b, nir_iadd_imm(b, e, -127));
    r = nir_bcsel(b, nir_ieq_imm(b, e, 0), F(-INFINITY), r);
    return nir_bcsel(b, nir_ieq_imm(b, e, 255), nir_fmul(b, x, x), r);
}

static nir_def *float_math(nir_builder *b, const char *op, nir_def *const *a, unsigned count) {
    nir_def *x = a[0], *y = count > 1 ? a[1] : NULL;
    if (count == 1) {
        if (!strcmp(op, "acosh")) {
            nir_def *t = nir_fadd_imm(b, x, -1.0);
            nir_def *r = log1p_(b, nir_fadd(b, t, nir_fsqrt(b, nir_fmul(b, t, nir_fadd_imm(b, t, 2.0)))));
            return nir_bcsel(b, nir_fge(b, x, F(1e18)), nir_fadd_imm(b, ln(b, x), M_LN2), r);
        }
        if (!strcmp(op, "asinh")) {
            nir_def *m = nir_fabs(b, x), *q = nir_fmul(b, m, m);
            nir_def *r = log1p_(
                b,
                nir_fadd(b, m, nir_fdiv(b, q, nir_fadd_imm(b, nir_fsqrt(b, nir_fadd_imm(b, q, 1.0)), 1.0))));
            return fsign_of(b, nir_bcsel(b, nir_fge(b, m, F(1e18)), nir_fadd_imm(b, ln(b, m), M_LN2), r), x);
        }
        if (!strcmp(op, "cbrt")) return cbrt_(b, x);
        if (!strcmp(op, "erf") || !strcmp(op, "erfc")) return erf_(b, x, op[3] == 'c');
        if (!strcmp(op, "expm1")) return expm1_(b, x);
        if (!strcmp(op, "log1p")) return log1p_(b, x);
        if (!strcmp(op, "logb")) return logb_(b, x);
        if (!strcmp(op, "lgamma") || !strcmp(op, "tgamma")) return gamma_(b, x, op[0] == 'l');
        return NULL;
    }
    if (!strcmp(op, "hypot")) return hypot_(b, x, y);
    if (!strcmp(op, "mad")) return nir_fadd(b, nir_fmul(b, x, y), a[2]);
    if (!strcmp(op, "nextafter")) return nextafter_(b, x, y);
    if (!strcmp(op, "pow")) return pow_(b, x, y);
    if (!strcmp(op, "pown") || !strcmp(op, "rootn")) {
        nir_def *n = nir_i2f32(b, y), *odd = nir_ine_imm(b, nir_iand_imm(b, y, 1), 0);
        if (op[0] == 'p') return nir_bcsel(b, nir_ieq_imm(b, y, 0), F(1.0), signed_power(b, x, n, odd));
        nir_def *r = signed_power(b, x, nir_frcp(b, n), odd);
        nir_def *none =
            nir_ior(b, nir_ieq_imm(b, y, 0), nir_iand(b, nir_flt_imm(b, x, 0.0), nir_inot(b, odd)));
        return nir_bcsel(b, none, F(NAN), r);
    }
    return NULL;
}

nir_def *mf_air_int_sat(nir_builder *b, nir_def *x, bool from_signed, bool to_signed, unsigned bits) {
    const unsigned have = x->bit_size;
    if (from_signed && !to_signed) x = nir_imax(b, x, nir_imm_intN_t(b, 0, have));
    if (bits < have || (bits == have && !from_signed && to_signed)) {
        const uint64_t top = to_signed ? (1ull << (bits - 1)) - 1 : (1ull << bits) - 1;
        if (from_signed && to_signed) x = nir_imax(b, x, nir_imm_intN_t(b, -(int64_t)top - 1, have));
        nir_def *limit = nir_imm_intN_t(b, top, have);
        x = from_signed ? nir_imin(b, x, limit) : nir_umin(b, x, limit);
    }
    return from_signed ? nir_i2iN(b, x, bits) : nir_u2uN(b, x, bits);
}

nir_def *mf_air_float_to_int(nir_builder *b, nir_def *x, char round, bool to_signed, unsigned bits) {
    x = round == 'e'   ? nir_fround_even(b, x)
        : round == 'p' ? nir_fceil(b, x)
        : round == 'n' ? nir_ffloor(b, x)
                       : x;
    const uint32_t relaxed = b->fp_math_ctrl;
    b->fp_math_ctrl |= PRECISE;
    /* the first value past the type */
    const double top = ldexp(1.0, to_signed ? bits - 1 : bits);
    const uint64_t most = to_signed ? (1ull << (bits - 1)) - 1 : UINT64_MAX >> (64 - bits);
    nir_def *r;
    if (bits == 64)
        r = to_signed ? nir_f2i64(b, x) : nir_f2u64(b, x);
    else
        r = to_signed ? nir_i2iN(b, nir_f2i32(b, x), bits) : nir_u2uN(b, nir_f2u32(b, x), bits);
    r = nir_bcsel(b, nir_fge(b, x, F(top)), nir_imm_intN_t(b, most, bits), r);
    r = nir_bcsel(b, to_signed ? nir_flt(b, x, F(-top)) : nir_flt(b, x, F(0.0)),
                  nir_imm_intN_t(b, to_signed ? 1ull << (bits - 1) : 0, bits), r);
    r = nir_bcsel(b, nir_fneu(b, x, x), nir_imm_intN_t(b, 0, bits), r);
    b->fp_math_ctrl = relaxed;
    return r;
}

nir_def *mf_air_round_half(nir_builder *b, nir_def *x, char round) {
    nir_def *h = nir_f2f16(b, x);
    if (round == 'e') return h;
    nir_def *back = nir_f2f32(b, h), *up = nir_flt(b, back, x), *down = nir_flt(b, x, back);
    nir_def *negative = nir_ilt_imm(b, x, 0);
    nir_def *wrong = round == 'p' ? up : round == 'n' ? down : nir_bcsel(b, negative, up, down);
    /* the next half towards zero is one less, away from it one more */
    nir_def *less = round == 'p' ? negative : round == 'n' ? nir_inot(b, negative) : NULL;
    nir_def *next = nir_iadd_imm(b, h, -1);
    if (less) next = nir_bcsel(b, less, next, nir_iadd_imm(b, h, 1));
    /* past zero towards the other sign */
    nir_def *zero = nir_ieq_imm(b, nir_iand_imm(b, h, 0x7fff), 0);
    if (round != 'z') next = nir_bcsel(b, zero, nir_imm_intN_t(b, round == 'p' ? 0x0001 : 0x8001, 16), next);
    return nir_bcsel(b, wrong, next, h);
}

/* a + b clamped to the type */
static nir_def *add_sat(nir_builder *b, nir_def *x, nir_def *y, bool sg) {
    if (!sg) return nir_iadd(b, nir_umin(b, x, nir_inot(b, y)), y);
    const unsigned bits = x->bit_size;
    nir_def *r = nir_iadd(b, x, y);
    nir_def *over = nir_ilt_imm(b, nir_iand(b, nir_ixor(b, x, r), nir_ixor(b, y, r)), 0);
    nir_def *limit =
        nir_ixor(b, nir_ishr_imm(b, x, bits - 1), nir_imm_intN_t(b, (1ull << (bits - 1)) - 1, bits));
    return nir_bcsel(b, over, limit, r);
}

static nir_def *sub_sat(nir_builder *b, nir_def *x, nir_def *y, bool sg) {
    if (!sg) return nir_isub(b, nir_umax(b, x, y), y);
    const unsigned bits = x->bit_size;
    nir_def *r = nir_isub(b, x, y);
    nir_def *over = nir_ilt_imm(b, nir_iand(b, nir_ixor(b, x, y), nir_ixor(b, x, r)), 0);
    nir_def *limit =
        nir_ixor(b, nir_ishr_imm(b, x, bits - 1), nir_imm_intN_t(b, (1ull << (bits - 1)) - 1, bits));
    return nir_bcsel(b, over, limit, r);
}

static nir_def *mul_hi(nir_builder *b, nir_def *x, nir_def *y, bool sg) {
    const unsigned bits = x->bit_size;
    if (bits == 32 || bits == 64) return sg ? nir_imul_high(b, x, y) : nir_umul_high(b, x, y);
    nir_def *p =
        sg ? nir_imul(b, nir_i2i32(b, x), nir_i2i32(b, y)) : nir_imul(b, nir_u2u32(b, x), nir_u2u32(b, y));
    return nir_u2uN(b, nir_ushr_imm(b, p, bits), bits);
}

static nir_def *mad_sat(nir_builder *b, nir_def *x, nir_def *y, nir_def *z, bool sg) {
    const unsigned bits = x->bit_size;
    if (bits < 32) {
        nir_def *p = sg ? nir_iadd(b, nir_imul(b, nir_i2i32(b, x), nir_i2i32(b, y)), nir_i2i32(b, z))
                        : nir_iadd(b, nir_imul(b, nir_u2u32(b, x), nir_u2u32(b, y)), nir_u2u32(b, z));
        return mf_air_int_sat(b, p, sg, sg, bits);
    }
    nir_def *lo = nir_imul(b, x, y), *hi = mul_hi(b, x, y, sg);
    nir_def *sum = nir_iadd(b, lo, z);
    nir_def *carry = nir_b2iN(b, nir_ult(b, sum, z), bits);
    hi = nir_iadd(b, hi, carry);
    if (!sg) return nir_bcsel(b, nir_ieq_imm(b, hi, 0), sum, nir_imm_intN_t(b, -1, bits));
    hi = nir_iadd(b, hi, nir_ishr_imm(b, z, bits - 1));
    nir_def *fits = nir_ieq(b, hi, nir_ishr_imm(b, sum, bits - 1));
    nir_def *limit =
        nir_ixor(b, nir_ishr_imm(b, hi, bits - 1), nir_imm_intN_t(b, (1ull << (bits - 1)) - 1, bits));
    return nir_bcsel(b, fits, sum, limit);
}

static nir_def *int_math(nir_builder *b, const char *op, nir_def *const *a, unsigned count, bool sg) {
    nir_def *x = a[0], *y = count > 1 ? a[1] : NULL;
    if (count == 1) return !strcmp(op, "abs") ? sg ? nir_iabs(b, x) : x : NULL;
    if (!strcmp(op, "abs_diff"))
        return sg ? nir_isub(b, nir_imax(b, x, y), nir_imin(b, x, y))
                  : nir_isub(b, nir_umax(b, x, y), nir_umin(b, x, y));
    if (!strcmp(op, "add_sat")) return add_sat(b, x, y, sg);
    if (!strcmp(op, "sub_sat")) return sub_sat(b, x, y, sg);
    if (!strcmp(op, "hadd") || !strcmp(op, "rhadd")) {
        nir_def *d = nir_ixor(b, x, y);
        d = sg ? nir_ishr_imm(b, d, 1) : nir_ushr_imm(b, d, 1);
        return op[0] == 'h' ? nir_iadd(b, nir_iand(b, x, y), d) : nir_isub(b, nir_ior(b, x, y), d);
    }
    if (!strcmp(op, "mul_hi")) return mul_hi(b, x, y, sg);
    if (!strcmp(op, "mad_hi")) return nir_iadd(b, mul_hi(b, x, y, sg), a[2]);
    if (!strcmp(op, "mad_sat")) return mad_sat(b, x, y, a[2], sg);
    if (!strcmp(op, "mul24") || !strcmp(op, "mad24")) {
        if (sg) {
            x = nir_ishr_imm(b, nir_ishl_imm(b, x, 8), 8);
            y = nir_ishr_imm(b, nir_ishl_imm(b, y, 8), 8);
        } else {
            x = nir_iand_imm(b, x, 0xffffff);
            y = nir_iand_imm(b, y, 0xffffff);
        }
        return count == 3 ? nir_iadd(b, nir_imul(b, x, y), a[2]) : nir_imul(b, x, y);
    }
    return NULL;
}

nir_def *mf_air_math(nir_builder *b, const char *op, nir_def *const *a, unsigned count, bool is_signed) {
    static const char *const integer[] = {"abs",    "abs_diff", "add_sat", "sub_sat", "hadd", "rhadd",
                                          "mul_hi", "mad_hi",   "mad_sat", "mul24",   "mad24"};
    for (unsigned i = 0; i < ARRAY_SIZE(integer); i++)
        if (!strcmp(op, integer[i])) return int_math(b, op, a, count, is_signed);
    if (!count || a[0]->bit_size > 32) return NULL;
    const uint32_t relaxed = b->fp_math_ctrl;
    b->fp_math_ctrl |= PRECISE;
    const unsigned bits = a[0]->bit_size;
    nir_def *r = NULL;
    if (bits == 32) {
        r = float_math(b, op, a, count);
    } else if (strcmp(op, "nextafter")) {
        nir_def *w[3];
        for (unsigned i = 0; i < count && i < 3; i++)
            w[i] = a[i]->bit_size == bits ? nir_f2f32(b, a[i]) : a[i];
        r = float_math(b, op, w, count);
        r = r ? nir_f2f16(b, r) : NULL;
    }
    b->fp_math_ctrl = relaxed;
    return r;
}

static nir_def *any(nir_builder *b, nir_def *v) {
    nir_def *r = nir_channel(b, v, 0);
    for (unsigned i = 1; i < v->num_components; i++)
        r = nir_ior(b, r, nir_channel(b, v, i));
    return r;
}

/* x = quadrant * pi / 2 + r with r in [-pi / 4, pi / 4] */
static nir_def *reduce_quadrant(nir_builder *b, nir_def *x, nir_def **quadrant) {
    /* pi / 2 in parts of 11 bits, whose products with a quadrant below 2^13 are exact */
    static const float part[] = {0x1.92p+0f, 0x1.fb4p-12f, 0x1.444p-24f, 0x1.68c234p-39f};
    nir_def *q = nir_fround_even(b, nir_fmul_imm(b, x, M_2_PI)), *r = x;
    for (unsigned i = 0; i < ARRAY_SIZE(part); i++)
        r = nir_fsub(b, r, nir_fmul_imm(b, q, part[i]));
    *quadrant = nir_f2i32(b, q);

    nir_function_impl *impl = nir_shader_get_entrypoint(b->shader);
    const unsigned n = x->num_components;
    nir_variable *rv = nir_local_variable_create(impl, glsl_vector_type(GLSL_TYPE_FLOAT, n), "r");
    nir_variable *qv = nir_local_variable_create(impl, glsl_vector_type(GLSL_TYPE_INT, n), "quadrant");
    nir_store_var(b, rv, r, nir_component_mask(n));
    nir_store_var(b, qv, *quadrant, nir_component_mask(n));
    nir_def *a = nir_fabs(b, x);
    nir_def *large = nir_iand(b, nir_fge(b, a, F(8192.0)), nir_flt_imm(b, a, INFINITY));
    nir_block *join = mf_if_begin(b, any(b, large));
    {
        /* Payne and Hanek: only the bits of 2 / pi that do not make whole turns are multiplied. 'bit' is where they
       * begin, for x = m 2^(e - 23) the one worth 2^(25 - e). */
        static const uint32_t two_over_pi[] = {0,          0xa2f9836e, 0x4e441529, 0xfc2757d1,
                                               0xf534ddc0, 0xdb629599, 0x3c439041, 0xfe5163ab};
        nir_def *m = nir_ior_imm(b, nir_iand_imm(b, x, 0x7fffff), 0x800000);
        nir_def *bit = nir_iadd_imm(b, nir_iand_imm(b, nir_ushr_imm(b, x, 23), 0xff), -127 - 25 + 32);
        nir_def *word = nir_ushr_imm(b, bit, 5), *shift = nir_iand_imm(b, bit, 31);
        nir_def *w[4], *f[3];
        for (unsigned i = 0; i < 4; i++) {
            w[i] = nir_imm_int(b, two_over_pi[i]);
            for (unsigned k = 1; k < 5; k++)
                w[i] = nir_bcsel(b, nir_ieq_imm(b, word, k), nir_imm_int(b, two_over_pi[i + k]), w[i]);
        }
        nir_def *aligned = nir_ieq_imm(b, shift, 0), *back = nir_isub_imm(b, 32, shift);
        for (unsigned i = 0; i < 3; i++)
            f[i] = nir_bcsel(b, aligned, w[i],
                             nir_ior(b, nir_ishl(b, w[i], shift), nir_ushr(b, w[i + 1], back)));
        /* the fraction of a turn as 64 bits */
        nir_def *mid = nir_imul(b, m, f[1]);
        nir_def *lo = nir_iadd(b, mid, nir_umul_high(b, m, f[2]));
        nir_def *hi = nir_iadd(b, nir_imul(b, m, f[0]), nir_umul_high(b, m, f[1]));
        hi = nir_iadd(b, hi, nir_b2i32(b, nir_ult(b, lo, mid)));
        nir_def *turn = nir_ushr_imm(b, nir_iadd_imm(b, hi, 0x20000000), 30);
        /* what is left of it in quarters, signed: its magnitude as a float */
        nir_def *rh = nir_ior(b, nir_ishl_imm(b, hi, 2), nir_ushr_imm(b, lo, 30)),
                *rl = nir_ishl_imm(b, lo, 2);
        nir_def *negative = nir_ilt_imm(b, rh, 0);
        rh = nir_bcsel(b, negative, nir_iadd(b, nir_inot(b, rh), nir_b2i32(b, nir_ieq_imm(b, rl, 0))), rh);
        rl = nir_bcsel(b, negative, nir_ineg(b, rl), rl);
        nir_def *zeros = nir_isub_imm(b, 31, nir_ufind_msb(b, nir_ior_imm(b, rh, 1)));
        nir_def *top =
            nir_bcsel(b, nir_ieq_imm(b, zeros, 0), rh,
                      nir_ior(b, nir_ishl(b, rh, zeros), nir_ushr(b, rl, nir_isub_imm(b, 32, zeros))));
        nir_def *scale = nir_ishl_imm(b, nir_isub_imm(b, 127 - 32, zeros), 23);
        nir_def *left = nir_fmul_imm(b, nir_fmul(b, nir_u2f32(b, top), scale), M_PI_2);
        left = nir_bcsel(b, nir_ixor(b, negative, nir_ilt_imm(b, x, 0)), nir_fneg(b, left), left);
        turn = nir_bcsel(b, nir_ilt_imm(b, x, 0), nir_ineg(b, turn), turn);
        nir_store_var(b, rv, nir_bcsel(b, large, left, r), nir_component_mask(n));
        nir_store_var(b, qv, nir_bcsel(b, large, turn, *quadrant), nir_component_mask(n));
    }
    mf_if_end(b, join);
    *quadrant = nir_load_var(b, qv);
    return nir_load_var(b, rv);
}

/* The coefficients below are Chebyshev interpolations; the relative errors are at most 1.2e-9. */

/* sin ('s'), cos ('c') or tan ('t') of quadrant * pi / 2 + r */
static nir_def *quadrant_function(nir_builder *b, char which, nir_def *r, nir_def *quadrant) {
    static const float sc[] = {-0.166666667f, 0.00833333183f, -0.00019840063f, 2.72468691e-06f};
    static const float cc[] = {0.0416666667f, -0.00138888876f, 2.48005782e-05f, -2.72982115e-07f};
    nir_def *z = nir_fmul(b, r, r);
    nir_def *s = nir_fadd(b, r, nir_fmul(b, nir_fmul(b, r, z), polynomial(b, z, sc, 4)));
    nir_def *h = nir_fmul_imm(b, z, 0.5), *w = nir_fsub_imm(b, 1.0, h);
    nir_def *c = nir_fadd(b, w,
                          nir_fadd(b, nir_fsub(b, nir_fsub_imm(b, 1.0, w), h),
                                   nir_fmul(b, nir_fmul(b, z, z), polynomial(b, z, cc, 4))));
    nir_def *odd = nir_ine_imm(b, nir_iand_imm(b, quadrant, 1), 0);
    if (which == 't') return nir_bcsel(b, odd, nir_fneg(b, nir_fdiv(b, c, s)), nir_fdiv(b, s, c));
    nir_def *v = which == 's' ? nir_bcsel(b, odd, c, s) : nir_bcsel(b, odd, s, c);
    nir_def *turned = nir_iand_imm(b, which == 's' ? quadrant : nir_iadd_imm(b, quadrant, 1), 2);
    return nir_bcsel(b, nir_ine_imm(b, turned, 0), nir_fneg(b, v), v);
}

/* sin, cos or tan of pi x */
static nir_def *quadrant_function_pi(nir_builder *b, char which, nir_def *x) {
    x = nir_fsub(b, x, nir_fmul_imm(b, nir_fround_even(b, nir_fmul_imm(b, x, 0.5)), 2.0));
    nir_def *q = nir_fround_even(b, nir_fmul_imm(b, x, 2.0));
    nir_def *r = nir_fmul_imm(b, nir_fsub(b, x, nir_fmul_imm(b, q, 0.5)), M_PI), *quadrant = nir_f2i32(b, q);
    nir_def *v = quadrant_function(b, which, r, quadrant);
    if (which != 't') return v;
    /* the poles: tanpi(n + 1/2) is +inf for an even n and -inf for an odd one */
    nir_def *odd = nir_ine_imm(b, nir_iand_imm(b, quadrant, 1), 0);
    nir_def *pole = nir_bcsel(b, nir_ine_imm(b, nir_iand_imm(b, quadrant, 2), 0), F(-INFINITY), F(INFINITY));
    return nir_bcsel(b, nir_iand(b, odd, nir_feq_imm(b, r, 0.0)), pole, v);
}

/* pi - x and pi / 2 - x: the float nearest to pi is this much too large */
#define PI_EXCESS 8.74227766e-08
static nir_def *from_pi(nir_builder *b, nir_def *x) {
    return nir_fsub(b, F(M_PI), nir_fadd_imm(b, x, PI_EXCESS));
}

static nir_def *from_half_pi(nir_builder *b, nir_def *x) {
    return nir_fsub(b, F(M_PI_2), nir_fadd_imm(b, x, PI_EXCESS / 2));
}

/* atan(t) for t in [0, 1] */
static nir_def *atan_core(nir_builder *b, nir_def *t) {
    static const float c[] = {-0.333333333f,  0.199999903f,   -0.14285318f,    0.111047068f,
                              -0.0903674234f, 0.0741749695f,  -0.0576071605f,  0.0383274454f,
                              -0.0192610808f, 0.00620725429f, -0.000936299422f};
    nir_def *z = nir_fmul(b, t, t);
    return nir_fadd(b, t, nir_fmul(b, nir_fmul(b, t, z), polynomial(b, z, c, ARRAY_SIZE(c))));
}

static nir_def *atan2_(nir_builder *b, nir_def *y, nir_def *x) {
    nir_def *ax = nir_fabs(b, x), *ay = nir_fabs(b, y);
    nir_def *big = nir_fmax(b, ax, ay), *small = nir_fmin(b, ax, ay);
    /* so that neither the reciprocal nor the quotient is a denormal */
    nir_def *scale = nir_bcsel(b, nir_fge(b, big, F(0x1p100)), F(0x1p-60),
                               nir_bcsel(b, nir_flt_imm(b, big, 0x1p-60), F(0x1p60), F(1.0)));
    nir_def *t = nir_fdiv(b, nir_fmul(b, small, scale), nir_fmul(b, big, scale));
    t = nir_bcsel(b, nir_feq_imm(b, big, 0.0), F(0.0), t);
    t = nir_bcsel(b, nir_feq_imm(b, big, INFINITY),
                  nir_bcsel(b, nir_feq_imm(b, small, INFINITY), F(1.0), F(0.0)), t);
    nir_def *r = atan_core(b, t);
    r = nir_bcsel(b, nir_flt(b, ax, ay), from_half_pi(b, r), r);
    r = nir_bcsel(b, nir_ilt_imm(b, x, 0), from_pi(b, r), r);
    r = fsign_of(b, r, y);
    return nir_bcsel(b, nir_ior(b, nir_fneu(b, x, x), nir_fneu(b, y, y)), F(NAN), r);
}

static nir_def *atan_(nir_builder *b, nir_def *x) {
    nir_def *a = nir_fabs(b, x), *steep = nir_flt(b, F(1.0), a);
    nir_def *r = atan_core(b, nir_bcsel(b, steep, nir_frcp(b, a), a));
    r = fsign_of(b, nir_bcsel(b, steep, from_half_pi(b, r), r), x);
    return nir_bcsel(b, nir_fneu(b, x, x), x, r);
}

/* above 1/2, asin(a) = pi / 2 - 2 asin(sqrt((1 - a) / 2)) */
static nir_def *asin_(nir_builder *b, nir_def *x, bool cosine) {
    static const float c[] = {0.166666667f,  0.074999924f,  0.0446476638f, 0.0302691392f,
                              0.0236118139f, 0.0105744251f, 0.0309745289f};
    nir_def *a = nir_fabs(b, x), *upper = nir_flt(b, F(0.5), a);
    nir_def *z = nir_bcsel(b, upper, nir_fmul_imm(b, nir_fsub_imm(b, 1.0, a), 0.5), nir_fmul(b, a, a));
    nir_def *s = nir_bcsel(b, upper, nir_fsqrt(b, z), a);
    nir_def *p = nir_fadd(b, s, nir_fmul(b, nir_fmul(b, s, z), polynomial(b, z, c, ARRAY_SIZE(c))));
    nir_def *twice = nir_fmul_imm(b, p, 2.0), *r;
    if (cosine)
        r = nir_bcsel(b, upper, nir_bcsel(b, nir_flt_imm(b, x, 0.0), from_pi(b, twice), twice),
                      from_half_pi(b, fsign_of(b, p, x)));
    else
        r = fsign_of(b, nir_bcsel(b, upper, from_half_pi(b, twice), p), x);
    return nir_bcsel(b, nir_fge(b, F(1.0), a), r, F(NAN));
}

/* |x| = quotient * |y| + the result for one component, by long division of the significands, eight bits at a time.
 * 'quotient' gets the low 32 bits. */
static nir_def *modulo(nir_builder *b, nir_def *x, nir_def *y, nir_def **quotient) {
    nir_function_impl *impl = nir_shader_get_entrypoint(b->shader);
    nir_variable *rv = nir_local_variable_create(impl, glsl_uint_type(), "rest");
    nir_variable *qv = nir_local_variable_create(impl, glsl_uint_type(), "quotient");
    nir_variable *nv = nir_local_variable_create(impl, glsl_int_type(), "bits");
    nir_def *ax = nir_iand_imm(b, x, 0x7fffffff), *ay = nir_iand_imm(b, y, 0x7fffffff);
    nir_def *ey = nir_ushr_imm(b, ay, 23);
    nir_def *mx = nir_ior_imm(b, nir_iand_imm(b, x, 0x7fffff), 0x800000);
    nir_def *my = nir_ior_imm(b, nir_iand_imm(b, y, 0x7fffff), 0x800000);
    nir_def *less = nir_ult(b, mx, my);
    nir_def *defined =
        nir_iand(b, nir_ult_imm(b, ax, 0x7f800000),
                 nir_iand(b, nir_uge_imm(b, ay, 0x00800000), nir_uge(b, nir_imm_int(b, 0x7f800000), ay)));
    nir_def *n = nir_isub(b, nir_ushr_imm(b, ax, 23), ey);
    nir_def *smaller = nir_ilt_imm(b, n, 0);
    nir_store_var(b, rv, nir_bcsel(b, less, mx, nir_isub(b, mx, my)), 1);
    nir_store_var(b, qv, nir_b2i32(b, nir_inot(b, nir_ior(b, less, smaller))), 1);
    nir_store_var(b, nv, nir_bcsel(b, defined, n, nir_imm_int(b, 0)), 1);
    struct mf_loop loop = mf_loop_begin(b);
    n = nir_load_var(b, nv);
    mf_loop_break_if(b, &loop, nir_ige(b, nir_imm_int(b, 0), n));
    nir_def *k = nir_imin(b, n, nir_imm_int(b, 8));
    nir_def *t = nir_ishl(b, nir_load_var(b, rv), k);
    nir_def *digit = nir_udiv(b, t, my);
    nir_store_var(b, rv, nir_isub(b, t, nir_imul(b, digit, my)), 1);
    nir_store_var(b, qv, nir_ior(b, nir_ishl(b, nir_load_var(b, qv), k), digit), 1);
    nir_store_var(b, nv, nir_isub(b, n, k), 1);
    mf_loop_end(b, &loop);
    *quotient = nir_load_var(b, qv);
    nir_def *r =
        nir_fmul(b, nir_fmul_imm(b, nir_u2f32(b, nir_load_var(b, rv)), 0x1p-23), nir_ishl_imm(b, ey, 23));
    return nir_bcsel(b, defined, nir_bcsel(b, smaller, ax, r), F(NAN));
}

static nir_def *fmod_(nir_builder *b, nir_def *x, nir_def *y) {
    nir_def *out[NIR_MAX_VEC_COMPONENTS], *quotient;
    for (unsigned i = 0; i < x->num_components; i++)
        out[i] = modulo(b, nir_channel(b, x, i), nir_channel(b, y, i), &quotient);
    nir_def *r = nir_vec(b, out, x->num_components);
    return nir_bcsel(b, nir_fneu(b, r, r), r, fsign_of(b, r, x));
}

nir_def *mf_air_remainder(nir_builder *b, nir_def *x, nir_def *y, nir_def **quotient) {
    const uint32_t relaxed = b->fp_math_ctrl;
    b->fp_math_ctrl |= PRECISE;
    nir_def *out[NIR_MAX_VEC_COMPONENTS], *q[NIR_MAX_VEC_COMPONENTS];
    for (unsigned i = 0; i < x->num_components; i++) {
        nir_def *xi = nir_channel(b, x, i), *yi = nir_channel(b, y, i), *ay = nir_fabs(b, yi);
        nir_def *r = modulo(b, xi, yi, &q[i]);
        /* to the nearer multiple, of two as near to the even one */
        nir_def *rest = nir_fsub(b, ay, r);
        nir_def *up = nir_ior(b, nir_flt(b, rest, r),
                              nir_iand(b, nir_feq(b, rest, r), nir_ine_imm(b, nir_iand_imm(b, q[i], 1), 0)));
        r = nir_bcsel(b, up, nir_fneg(b, rest), r);
        out[i] = nir_bcsel(b, nir_ilt_imm(b, xi, 0), nir_fneg(b, r), r);
        q[i] = nir_iadd(b, q[i], nir_b2i32(b, up));
        q[i] = nir_iand_imm(b, q[i], 0x7fffffff);
        q[i] = nir_bcsel(b, nir_ilt_imm(b, nir_ixor(b, xi, yi), 0), nir_ineg(b, q[i]), q[i]);
    }
    *quotient = nir_vec(b, q, x->num_components);
    b->fp_math_ctrl = relaxed;
    return nir_vec(b, out, x->num_components);
}

static nir_def *precise_math(nir_builder *b, const char *op, nir_def *const *a, unsigned count) {
    nir_def *x = a[0], *q;
    if (count == 2) {
        if (!strcmp(op, "atan2")) return atan2_(b, x, a[1]);
        if (!strcmp(op, "atan2pi")) return nir_fmul_imm(b, atan2_(b, x, a[1]), M_1_PI);
        if (!strcmp(op, "fmod")) return fmod_(b, x, a[1]);
        if (!strcmp(op, "remainder")) return mf_air_remainder(b, x, a[1], &q);
        return NULL;
    }
    if (!strcmp(op, "sin") || !strcmp(op, "cos") || !strcmp(op, "tan")) {
        nir_def *r = reduce_quadrant(b, x, &q);
        return quadrant_function(b, op[0], r, q);
    }
    if (!strcmp(op, "sinpi") || !strcmp(op, "cospi") || !strcmp(op, "tanpi"))
        return quadrant_function_pi(b, op[0], x);
    if (!strcmp(op, "asin") || !strcmp(op, "acos")) return asin_(b, x, op[1] == 'c');
    if (!strcmp(op, "asinpi") || !strcmp(op, "acospi"))
        return nir_fmul_imm(b, asin_(b, x, op[1] == 'c'), M_1_PI);
    if (!strcmp(op, "atan")) return atan_(b, x);
    if (!strcmp(op, "atanpi")) return nir_fmul_imm(b, atan_(b, x), M_1_PI);
    if (!strcmp(op, "atanh"))
        return nir_fmul_imm(b, log1p_(b, nir_fdiv(b, nir_fmul_imm(b, x, 2.0), nir_fsub_imm(b, 1.0, x))), 0.5);
    if (!strcmp(op, "acosh")) return nir_bcsel(b, nir_fge(b, x, F(1.0)), float_math(b, op, a, count), F(NAN));
    if (!strcmp(op, "sign")) return nir_bcsel(b, nir_fneu(b, x, x), F(0.0), nir_fsign(b, x));
    if (!strcmp(op, "fract")) {
        nir_def *r = nir_fmin(b, nir_fsub(b, x, nir_ffloor(b, x)), F(0x1.fffffep-1f));
        r = nir_bcsel(b, nir_feq_imm(b, nir_fabs(b, x), INFINITY), F(0.0), r);
        return nir_bcsel(b, nir_fneu(b, x, x), x, r);
    }
    return NULL;
}

nir_def *mf_air_precise_math(nir_builder *b, const char *op, nir_def *const *a, unsigned count) {
    if (!count || count > 2 || a[0]->bit_size > 32 || a[0]->bit_size < 16) return NULL;
    const uint32_t relaxed = b->fp_math_ctrl;
    b->fp_math_ctrl |= PRECISE;
    nir_def *r;
    if (a[0]->bit_size == 16) {
        nir_def *w[2];
        for (unsigned i = 0; i < count; i++)
            w[i] = a[i]->bit_size == 16 ? nir_f2f32(b, a[i]) : a[i];
        r = precise_math(b, op, w, count);
        r = r ? nir_f2f16(b, r) : NULL;
    } else {
        r = precise_math(b, op, a, count);
    }
    b->fp_math_ctrl = relaxed;
    return r;
}
