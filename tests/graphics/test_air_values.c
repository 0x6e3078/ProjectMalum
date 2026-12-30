/* test_air_values.c - the values air2nir's NIR gives, for intrinsics whose edge cases a translation
 * that merely compiles can get wrong.
 *
 * Usage: test_air_values AIRDIR
 *   AIRDIR holds values.bc, odd_vectors.bc, varyings.bc, fc_float.bc, safe_math.bc,
 *   short_layout.bc and draw_ids.bc, assembled from the .ll of the same name in tests/graphics/air-unit.
 *
 * Each kernel is translated and optimised with the V3D options while its input is still unknown, as
 * in the driver. The input loads are then replaced by constants and NIR's constant folding evaluates
 * what is left. tests/air.sh runs this on macOS, tests/test_air_values.py on Linux. */
#include "util/half_float.h"
#include "air2nir.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "util/half_float.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef __APPLE__
/* Linux does not build the V3D winsys that provides this, and its pinned Mesa has no room for
 * all of v3d/nir_options.h: these are the fields that touch the operations below. */
static const nir_shader_compiler_options options = {
    .lower_fdiv = true, /* as drivers/v3d71/metal/v3d/nir_options.h */
    .lower_fpow = true,
    .lower_bit_count = true,
    .lower_find_lsb = true,
    .lower_ufind_msb = true,
    .has_uclz = true,
    .lower_to_scalar = true,
    .lower_int64_options = (nir_lower_int64_options)~0u,
};
const struct nir_shader_compiler_options *mf_nir_options(struct mf_device *dev) {
    (void)dev;
    return &options;
}
#endif

static int failures;

static void optimise(nir_shader *s) {
    bool progress;
    do {
        progress = false;
        NIR_PASS(progress, s, nir_lower_vars_to_ssa);
        NIR_PASS(progress, s, nir_lower_alu_to_scalar, NULL, NULL);
        NIR_PASS(progress, s, nir_opt_copy_prop);
        NIR_PASS(progress, s, nir_opt_algebraic);
        NIR_PASS(progress, s, nir_opt_constant_folding);
        NIR_PASS(progress, s, nir_opt_dead_cf);
        NIR_PASS(progress, s, nir_opt_remove_phis);
        NIR_PASS(progress, s, nir_opt_cse);
        NIR_PASS(progress, s, nir_opt_dce);
    } while (progress);
}

/* Compute with the constants as the GPU would with values it reads: nir_opt_algebraic would turn pow(x, 2)
 * into x * x now. */
static void fold(nir_shader *s) {
    bool progress;
    do {
        progress = false;
        NIR_PASS(progress, s, nir_opt_copy_prop);
        NIR_PASS(progress, s, nir_opt_constant_folding);
        NIR_PASS(progress, s, nir_opt_dead_cf);
        NIR_PASS(progress, s, nir_opt_remove_phis);
        NIR_PASS(progress, s, nir_opt_dce);
    } while (progress);
}

/* Replace every load from buffer 0 by the bytes of 'in'. */
static void set_input(nir_shader *s, const uint8_t *in, size_t size) {
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
        if (instr->type != nir_instr_type_intrinsic) continue;
        nir_intrinsic_instr *load = nir_instr_as_intrinsic(instr);
        if (load->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(load->src[1])) continue;
        const uint64_t off = nir_src_as_uint(load->src[1]);
        const unsigned bytes = load->def.bit_size / 8;
        if (off + (uint64_t)bytes * load->def.num_components > size) continue;
        nir_const_value v[NIR_MAX_VEC_COMPONENTS] = {0};
        for (unsigned i = 0; i < load->def.num_components; i++)
            memcpy(&v[i], in + off + i * bytes, bytes);
        nir_builder b = nir_builder_at(nir_before_instr(instr));
        nir_def_replace(&load->def, nir_build_imm(&b, load->def.num_components, load->def.bit_size, v));
    }
}

/* Copy what the shader stores into 'out'. Returns the number of bytes stored; 0 if one of the
 * stores is not a constant. */
static size_t get_output(nir_shader *s, uint8_t *out, size_t size) {
    size_t stored = 0;
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
        if (instr->type != nir_instr_type_intrinsic) continue;
        nir_intrinsic_instr *st = nir_instr_as_intrinsic(instr);
        if (st->intrinsic != nir_intrinsic_store_ssbo) continue;
        if (!nir_src_is_const(st->src[0]) || !nir_src_is_const(st->src[2])) return 0;
        const unsigned bytes = nir_src_bit_size(st->src[0]) / 8;
        const uint64_t off = nir_src_as_uint(st->src[2]);
        u_foreach_bit(i, nir_intrinsic_write_mask(st)) {
            const uint64_t v = nir_src_comp_as_uint(st->src[0], i);
            if (off + (i + 1) * bytes > size) return 0;
            memcpy(out + off + i * bytes, &v, bytes);
            stored += bytes;
        }
    }
    return stored;
}

/* 'stored': how many of the out_size bytes the kernel stores. 'lower_bools': true becomes ~0 before the
 * values are known, as in the V3D compiler. */
static bool evaluate_stores(const void *bc, size_t bc_size, const char *name, const uint8_t *in,
                            size_t in_size, uint8_t *out, size_t out_size, size_t stored, bool lower_bools) {
    struct mf_air_varyings v = {0};
    struct mf_air_info info;
    char err[256];
    nir_shader *s = mf_air_to_nir(NULL, bc, bc_size, name, NULL, &v, &info, err, sizeof(err));
    if (!s) {
        fprintf(stderr, "FAIL %s: %s\n", name, err);
        return false;
    }
    optimise(s);
    if (lower_bools) NIR_PASS(_, s, nir_lower_bool_to_int32);
    set_input(s, in, in_size);
    fold(s);
    optimise(s);
    const bool ok = get_output(s, out, out_size) == stored;
    if (!ok) {
        fprintf(stderr, "FAIL %s: the results do not fold to constants\n", name);
        nir_print_shader(s, stderr);
    }
    ralloc_free(s);
    return ok;
}

static bool evaluate(const void *bc, size_t bc_size, const char *name, const uint8_t *in, size_t in_size,
                     uint8_t *out, size_t out_size) {
    return evaluate_stores(bc, bc_size, name, in, in_size, out, out_size, out_size, false);
}

static void check_bits(const void *bc, size_t bc_size, const char *name, unsigned bits, unsigned ncomp) {
    static const char *const ops[] = {"ctz", "clz", "popcount"};
    const uint64_t mask = ~0ull >> (64 - bits);
    const uint64_t values[] = {0,
                               1,
                               1ull << (bits - 1),
                               mask,
                               6,
                               0x5a5a5a5a5a5a5a5aull & mask,
                               (1ull << (bits / 2)) & mask,
                               0x0000000100000000ull & mask};
    const unsigned n = sizeof(values) / sizeof(values[0]), bytes = bits / 8, vec = bytes * ncomp;
    unsigned bad[3] = {0};
    for (unsigned k = 0; k < n; k++) {
        uint8_t in[32] = {0}, out[96] = {0};
        for (unsigned c = 0; c < ncomp; c++)
            memcpy(in + c * bytes, &values[(k + c) % n], bytes);
        if (!evaluate(bc, bc_size, name, in, vec, out, 3 * vec)) {
            failures++;
            return;
        }
        for (unsigned c = 0; c < ncomp; c++) {
            const uint64_t x = values[(k + c) % n];
            const uint64_t want[3] = {
                x ? (uint64_t)__builtin_ctzll(x) : bits,
                x ? (uint64_t)__builtin_clzll(x) - (64 - bits) : bits,
                (uint64_t)__builtin_popcountll(x),
            };
            for (unsigned op = 0; op < 3; op++) {
                uint64_t got = 0;
                memcpy(&got, out + op * vec + c * bytes, bytes);
                if (got != want[op] && !bad[op]++)
                    fprintf(stderr, "FAIL %s: %s(0x%llx) = %llu, want %llu\n", name, ops[op],
                            (unsigned long long)x, (unsigned long long)got, (unsigned long long)want[op]);
            }
        }
    }
    failures += !!bad[0] + !!bad[1] + !!bad[2];
}

/* Bit 'at' of the number that has 'high' above 'low'. */
static uint64_t wide_bit(uint64_t high, uint64_t low, unsigned bits, unsigned at) {
    return (at < bits ? low >> at : high >> (at - bits)) & 1;
}

/* Bit by bit, so that no shift has an invalid count here. */
static uint64_t funnel(bool left, uint64_t high, uint64_t low, uint64_t count, unsigned bits) {
    const unsigned n = (unsigned)(count % bits), from = left ? bits - n : n;
    uint64_t r = 0;
    for (unsigned i = 0; i < bits; i++)
        r |= wide_bit(high, low, bits, from + i) << i;
    return r;
}

static void check_funnel(const void *bc, size_t bc_size, const char *name, unsigned bits, unsigned ncomp) {
    const uint64_t mask = ~0ull >> (64 - bits);
    const uint64_t values[] = {0x0123456789abcdefull, 0xfedcba9876543210ull, 0, ~0ull, 1, 1ull << (bits - 1)};
    const uint64_t counts[] = {0, 1, bits / 2, bits - 1, bits, bits + 1, 3 * bits - 1, 0x80, ~0ull};
    const unsigned nv = sizeof(values) / sizeof(values[0]), nc = sizeof(counts) / sizeof(counts[0]);
    const unsigned bytes = bits / 8, vec = bytes * (ncomp == 3 ? 4 : ncomp);
    unsigned bad = 0;
    for (unsigned k = 0; k < nv * nv * nc; k++) {
        uint8_t in[48] = {0}, out[64] = {0};
        uint64_t x[4], y[4], n[4];
        for (unsigned c = 0; c < ncomp; c++) { /* each component has its own count */
            x[c] = values[(k / nc + c) % nv] & mask;
            y[c] = values[(k / nc / nv + 2 * c) % nv] & mask;
            n[c] = counts[(k + c) % nc] & mask;
            memcpy(in + c * bytes, &x[c], bytes);
            memcpy(in + vec + c * bytes, &y[c], bytes);
            memcpy(in + 2 * vec + c * bytes, &n[c], bytes);
        }
        if (!evaluate_stores(bc, bc_size, name, in, 3 * vec, out, 4 * vec, 4 * bytes * ncomp, false)) {
            failures++;
            return;
        }
        for (unsigned op = 0; op < 4; op++)
            for (unsigned c = 0; c < ncomp; c++) {
                uint64_t got = 0;
                const uint64_t want = funnel(!(op & 1), x[c], op < 2 ? y[c] : x[c], n[c], bits);
                memcpy(&got, out + op * vec + c * bytes, bytes);
                if (got != want && !bad++)
                    fprintf(stderr, "FAIL %s: fsh%c(0x%llx, 0x%llx, %llu) = 0x%llx, want 0x%llx\n", name,
                            op & 1 ? 'r' : 'l', (unsigned long long)x[c],
                            (unsigned long long)(op < 2 ? y[c] : x[c]), (unsigned long long)n[c],
                            (unsigned long long)got, (unsigned long long)want);
            }
    }
    failures += !!bad;
}

static void check_funnel_examples(const void *bc, size_t bc_size) {
    /* the examples of the language reference: x, y, n, the result, and which of the two it is */
    static const uint8_t examples[][5] = {{255, 0, 15, 128, 0}, {15, 15, 11, 120, 0}, {0, 255, 8, 0, 0},
                                          {255, 0, 15, 254, 1}, {15, 15, 11, 225, 1}, {0, 255, 8, 255, 1}};
    for (unsigned i = 0; i < sizeof(examples) / sizeof(examples[0]); i++) {
        uint8_t out[4] = {0};
        const uint8_t *e = examples[i];
        if (!evaluate(bc, bc_size, "funnel_i8", e, 3, out, sizeof(out)) || out[e[4]] != e[3]) {
            fprintf(stderr, "FAIL funnel_i8: example %u gives %u, want %u\n", i, out[e[4]], e[3]);
            failures++;
        }
    }
    static const unsigned counts[] = {0, 7, 32, 39};
    const uint32_t in[2] = {0x89abcdef, 0x01234567};
    uint32_t out[8] = {0};
    bool ok = evaluate(bc, bc_size, "funnel_constant", (const uint8_t *)in, sizeof(in), (uint8_t *)out,
                       sizeof(out));
    for (unsigned i = 0; i < 8; i++)
        ok = ok && out[i] == funnel(!(i & 1), in[0], in[1], counts[i / 2], 32);
    if (!ok) {
        fprintf(stderr, "FAIL funnel_constant\n");
        failures++;
    }
}

/* x and round(x) as their IEEE encodings, read back from an Apple M1's GPU (macOS 27.4, the same with fast and
 * safe math). A zero result has no sign, unlike C's round(). */
static const uint32_t round32[][2] = {
    {0x00000000, 0x00000000}, /* +0 */
    {0x80000000, 0x00000000}, /* -0 */
    {0x3e800000, 0x00000000}, /* 0.25 */
    {0xbe800000, 0x00000000}, /* -0.25 */
    {0x3effffff, 0x00000000}, /* just below 0.5 */
    {0xbeffffff, 0x00000000}, /* just above -0.5 */
    {0x3f000000, 0x3f800000}, /* 0.5 */
    {0xbf000000, 0xbf800000}, /* -0.5 */
    {0x40200000, 0x40400000}, /* 2.5 */
    {0xc0200000, 0xc0400000}, /* -2.5 */
    {0xc0100000, 0xc0000000}, /* -2.25 */
    {0x4affffff, 0x4b000000}, /* 8388607.5 */
    {0xcb000001, 0xcb000001}, /* -8388609 */
    {0x7f800000, 0x7f800000}, /* inf */
    {0xff800000, 0xff800000}, /* -inf */
};
static const uint32_t round16[][2] = {
    {0x0000, 0x0000}, {0x8000, 0x0000}, {0x3400, 0x0000}, {0xb400, 0x0000}, {0x37ff, 0x0000},
    {0xb7ff, 0x0000}, {0x3800, 0x3c00}, {0xb800, 0xbc00}, {0x4100, 0x4200}, {0xc100, 0xc200},
    {0xc080, 0xc000}, {0xe401, 0xe401}, {0x7c00, 0x7c00}, {0xfc00, 0xfc00},
};

static void check_round(const void *bc, size_t bc_size, const char *name, unsigned bytes, unsigned ncomp,
                        const uint32_t (*cases)[2], unsigned n) {
    unsigned bad = 0;
    for (unsigned k = 0; k < n; k++) {
        uint8_t in[16] = {0}, out[16] = {0};
        for (unsigned c = 0; c < ncomp; c++)
            memcpy(in + c * bytes, &cases[(k + c) % n][0], bytes);
        if (!evaluate(bc, bc_size, name, in, bytes * ncomp, out, bytes * ncomp)) {
            failures++;
            return;
        }
        for (unsigned c = 0; c < ncomp; c++) {
            uint32_t got = 0;
            memcpy(&got, out + c * bytes, bytes);
            if (got != cases[(k + c) % n][1] && !bad++)
                fprintf(stderr, "FAIL %s: round(0x%x) = 0x%x, want 0x%x\n", name, cases[(k + c) % n][0], got,
                        cases[(k + c) % n][1]);
        }
    }
    failures += !!bad;
}

static void check_narrow(const void *bc, size_t bc_size, const char *name, bool half, unsigned ncomp) {
    static const float values[] = {0,      0.9f,  -0.9f,  1.5f,  -1.5f, 127.9f, 128,      -128.9f,   -129,
                                   255.5f, 256,   300,    32767, 32768, -32768, -32769,   65504,     65535,
                                   65536,  70000, -70000, 3e9f,  -3e9f, 1e30f,  INFINITY, -INFINITY, NAN};
    static const struct {
        double lo, hi;
        unsigned bytes;
    } to[4] = {{-32768, 32767, 2}, {0, 65535, 2}, {-128, 127, 1}, {0, 255, 1}};
    const unsigned n = sizeof(values) / sizeof(values[0]);
    unsigned bad = 0;
    for (unsigned k = 0; k < n; k++) {
        uint8_t in[16] = {0}, out[24] = {0};
        double x[4];
        for (unsigned c = 0; c < ncomp; c++) {
            const float f = values[(k + c) % n];
            const uint16_t h = _mesa_float_to_half(f);
            x[c] = half ? _mesa_half_to_float(h) : f;
            memcpy(in + c * (half ? 2 : 4), half ? (const void *)&h : (const void *)&f, half ? 2 : 4);
        }
        if (!evaluate(bc, bc_size, name, in, ncomp * (half ? 2 : 4), out, 6 * ncomp)) {
            failures++;
            return;
        }
        const uint8_t *p = out;
        for (unsigned t = 0; t < 4; t++)
            for (unsigned c = 0; c < ncomp; c++, p += to[t].bytes) {
                const int32_t want = isnan(x[c]) ? 0 : (int32_t)fmin(fmax(x[c], to[t].lo), to[t].hi);
                uint32_t got = 0;
                memcpy(&got, p, to[t].bytes);
                const uint32_t mask = to[t].bytes == 2 ? 0xffff : 0xff;
                if (got != ((uint32_t)want & mask) && bad++ < 4)
                    fprintf(stderr, "FAIL %s: %g to %s%u = 0x%x, want 0x%x\n", name, x[c], t & 1 ? "u" : "s",
                            to[t].bytes * 8, got, (uint32_t)want & mask);
            }
    }
    failures += !!bad;
}

/* The same conversions in the constructor that initialises a shader's constants. Apple leaves values outside the
 * range undefined there; ours are the same as in the shader. */
static void check_narrow_constant(const void *bc, size_t bc_size) {
    static const struct {
        uint8_t u8;
        int8_t s8, v2s8[2];
        uint16_t u16;
        int16_t s16;
        int32_t s32;
        uint32_t u32;
    } want = {255, -128, {127, 0}, 0, 32767, INT32_MAX, UINT32_MAX};
    uint8_t in[4] = {0}, out[16] = {0};
    if (!evaluate(bc, bc_size, "narrow_constant", in, sizeof(in), out, sizeof(out))) {
        failures++;
        return;
    }
    for (unsigned i = 0; i < sizeof(out); i++)
        if (out[i] != ((const uint8_t *)&want)[i]) {
            fprintf(stderr, "FAIL narrow_constant: byte %u = 0x%x, want 0x%x\n", i, out[i],
                    ((const uint8_t *)&want)[i]);
            failures++;
            return;
        }
}

static double to_srgb(double c) {
    c = fmin(fmax(c, 0), 1);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055;
}

static double to_linear(double c) {
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

static void check_srgb(const void *bc, size_t bc_size) {
    unsigned bad = 0;
    for (unsigned k = 0; k < 64; k++) {
        const float x[4] = {k / 63.0f, k / 2048.0f, k * 0.02f - 0.1f, k / 63.0f};
        uint32_t packed[2];
        if (!evaluate(bc, bc_size, "srgb_pack", (const uint8_t *)x, 16, (uint8_t *)packed, 8)) {
            failures++;
            return;
        }
        for (unsigned h = 0; h < 2; h++)
            for (unsigned c = 0; c < 4; c++) {
                const double v = h ? _mesa_half_to_float(_mesa_float_to_half(x[c])) : x[c];
                const double want = (c == 3 ? v : to_srgb(v)) * 255;
                const unsigned got = packed[h] >> (8 * c) & 255;
                if (fabs(got - want) > 0.51 && !bad++)
                    fprintf(stderr, "FAIL srgb_pack: %g in component %u = %u, want %g\n", v, c, got, want);
            }
        const uint32_t in = k * 4 | (255 - k) << 8 | (k + 5) << 16 | (k * 4) << 24;
        float out[4];
        if (!evaluate(bc, bc_size, "srgb_unpack", (const uint8_t *)&in, 4, (uint8_t *)out, 16)) {
            failures++;
            return;
        }
        for (unsigned c = 0; c < 4; c++) {
            const double v = (in >> (8 * c) & 255) / 255.0, want = c == 3 ? v : to_linear(v);
            if (fabs(out[c] - want) > 1e-5 && !bad++)
                fprintf(stderr, "FAIL srgb_unpack: %g in component %u = %g, want %g\n", v, c, out[c], want);
        }
    }
    failures += !!bad;
}

static void check_bool_index(const void *bc, size_t bc_size) {
    for (uint32_t n = 5; n <= 6; n++) {
        struct {
            float v[4];
            uint32_t n;
        } in = {{1, 2, 3, 4}, n};
        float out[4] = {0}; /* out[1] is a gap */
        const float want[4] = {in.v[n > 5], 0, n > 5 ? 1 : 50, n > 5 ? 50 : 2};
        uint8_t bytes[16] = {0};
        if (!evaluate_stores(bc, bc_size, "bool_index", (const uint8_t *)&in, 20, bytes, 16, 12, true)) {
            failures++;
            return;
        }
        memcpy(out, bytes, 16);
        if (!memcmp(out, want, 16)) continue;
        fprintf(stderr, "FAIL bool_index %d: %g, %g %g, want %g, %g %g\n", n > 5, out[0], out[2], out[3],
                want[0], want[2], want[3]);
        failures++;
    }
}

/* Put 'found' in place of the exchange's result. False if there is not exactly one exchange, or if it does not
 * get the operands 'args' (expected, desired). */
static bool set_exchanged(nir_shader *s, uint32_t found, const uint32_t args[2]) {
    unsigned seen = 0;
    bool ok = true;
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
        if (instr->type != nir_instr_type_intrinsic) continue;
        nir_intrinsic_instr *swap = nir_instr_as_intrinsic(instr);
        const bool shared = swap->intrinsic == nir_intrinsic_shared_atomic_swap;
        if (!shared && swap->intrinsic != nir_intrinsic_ssbo_atomic_swap) continue;
        const nir_src *operands = &swap->src[shared ? 1 : 2];
        for (unsigned i = 0; i < 2; i++)
            ok &= nir_src_is_const(operands[i]) && nir_src_as_uint(operands[i]) == args[i];
        nir_builder b = nir_builder_at(nir_before_instr(instr));
        nir_def_replace(&swap->def, nir_imm_int(&b, (int)found));
        seen++;
    }
    return ok && seen == 1;
}

/* What a loop carries from one round to the next gets the value of the first round. */
static void first_round(nir_shader *s) {
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) {
        nir_cf_node *loop = block->cf_node.parent;
        if (loop->type != nir_cf_node_loop || block != nir_loop_first_block(nir_cf_node_as_loop(loop)))
            continue;
        const nir_block *before = nir_cf_node_as_block(nir_cf_node_prev(loop));
        nir_foreach_phi_safe(phi, block) nir_foreach_phi_src_safe(src, phi) {
            if (src->pred != before) continue;
            nir_def_rewrite_uses(&phi->def, src->src.ssa);
            break;
        }
    }
}

/* Run kernel 'name' with the input 'in' and 'found' in memory; 'args' are the operands the exchange must get.
 * It must store 'n' words. A loop that goes on after its first round stores none. */
static bool evaluate_cas(const void *bc, size_t bc_size, const char *name, const uint32_t in[2],
                         const uint32_t args[2], uint32_t found, uint32_t *out, unsigned n) {
    struct mf_air_varyings v = {0};
    struct mf_air_info info;
    char err[256];
    nir_shader *s = mf_air_to_nir(NULL, bc, bc_size, name, NULL, &v, &info, err, sizeof(err));
    if (!s) {
        fprintf(stderr, "FAIL %s: %s\n", name, err);
        return false;
    }
    optimise(s);
    NIR_PASS(_, s, nir_lower_bool_to_int32); /* true becomes ~0, as in the V3D compiler */
    set_input(s, (const uint8_t *)in, 8);
    first_round(s);
    optimise(s);
    const bool swapped = set_exchanged(s, found, args);
    optimise(s);
    const size_t stored = get_output(s, (uint8_t *)out, 8) / 4;
    ralloc_free(s);
    if (!swapped)
        fprintf(stderr, "FAIL %s: not one exchange of 0x%x for 0x%x\n", name, args[0], args[1]);
    else if (stored != n)
        fprintf(stderr, "FAIL %s: expected 0x%x, found 0x%x: %zu results, want %u\n", name, args[0], found,
                stored, n);
    return swapped && stored == n;
}

/* atomic_compare_exchange: the success flag and what becomes of 'expected'. Bits are compared, not floats. */
static void check_cas(const void *bc, size_t bc_size, const char *name) {
    static const uint32_t cases[][3] = {/* expected, desired, found */
                                        {0, 1, 0},
                                        {0, 1, 1},
                                        {1, 0, 1},
                                        {1, 0, 0},
                                        {285, 100095, 285},
                                        {285, 100095, 286},
                                        {7777, 5, 3},
                                        {0xffffffff, 5, 0xffffffff},
                                        {0xffffffff, 5, 0},
                                        {0x40200000, 0x3f800000, 0x40200000}, /* 2.5f */
                                        {0x40200000, 0x3f800000, 0xc0200000},
                                        {0x80000000, 0x3f800000, 0},           /* -0.0f, 0.0f */
                                        {0x7fc00000, 0x3f800000, 0x7fc00000}}; /* NaN */
    unsigned bad = 0;
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        const uint32_t *c = cases[k], want = c[2] == c[0];
        uint32_t got[2] = {0};
        if (!evaluate_cas(bc, bc_size, name, c, c, c[2], got, 2)) {
            failures++;
            return;
        }
        if ((got[0] != want || got[1] != c[2]) && bad++ < 4)
            fprintf(stderr,
                    "FAIL %s: expected 0x%x, found 0x%x: returned %u, want %u; expected became 0x%x\n", name,
                    c[0], c[2], got[0], want, got[1]);
    }
    failures += !!bad;
}

/* Exchanges repeated until one succeeds: a loop that adds 2, and a lock (0 is free, 1 taken). A successful
 * exchange must end them, and a taken lock must not. */
static void check_cas_loops(const void *bc, size_t bc_size) {
    static const uint32_t in[2] = {40, 2}, add[2] = {40, 42}, lock[2] = {0, 1};
    uint32_t out[2] = {7};
    failures += !evaluate_cas(bc, bc_size, "cas_loop", in, add, 40, out, 1) || out[0] != 40;
    failures += !evaluate_cas(bc, bc_size, "cas_loop", in, add, 41, out, 0);
    failures += !evaluate_cas(bc, bc_size, "cas_lock", in, lock, 0, out, 1) || out[0] != 0;
    failures += !evaluate_cas(bc, bc_size, "cas_lock", in, lock, 1, out, 0);
}

/* Kernels that move elements through vectors NIR has no size for: out[i] = in[from[i]] + add[i]; a
 * negative 'from' is 0. The bytes stored must be exactly those of 'n' elements. */
static const struct {
    const char *name;
    unsigned bytes, in, n; /* of an element; elements read and written */
    int from[12];
    unsigned add[12];
} odd_vectors[] = {
    {"odd_ushort3", 2, 6, 3, {0, 2, 4}, {0}},
    {"odd_ushort", 2, 6, 1, {4}, {0}},
    {"odd_trunc", 2, 6, 6, {0, -1, 2, -1, 4, -1}, {1, 0, 2, 0, 3, 0}},
    {"odd_build", 2, 6, 6, {0, 1, 2, 3, 4, 5}, {0}},
    {"odd_constant", 4, 7, 7, {0, 1, 2, 3, 4, 5, 6}, {1, 2, 3, 4, 5, 6, 7}},
    {"odd_zero", 2, 1, 6, {-1, 0, -1, -1, -1, -1}, {0}},
    {"odd_thread", 2, 6, 6, {0, 1, 2, 3, 4, 5}, {0}},
    {"odd_join", 4, 6, 4, {5, 5, 0, 1}, {0}},
    {"odd_long", 4, 12, 6, {1, 3, 5, 7, 9, 11}, {0}},
    {"odd_bytes", 1, 9, 9, {0, 1, 2, 3, 4, 5, 6, 7, 8}, {0}},
    {"odd_phi", 2, 6, 6, {0, 1, 2, 3, 4, 5}, {0}},
    {"odd_index", 2, 6, 6, {0, 1, 2, 3, 4, 1}, {0}}, /* element (first byte & 5) = 1 goes to 5 */
};

/* 0 if kernel k of odd_vectors stores what it should */
static int run_odd_vector(const void *bc, size_t bc_size, unsigned k) {
    const unsigned bytes = odd_vectors[k].bytes, n = odd_vectors[k].n;
    uint8_t in[64], out[64] = {0};
    for (unsigned i = 0; i < sizeof(in); i++)
        in[i] = (uint8_t)(i * 7 + 1);
    if (!evaluate(bc, bc_size, odd_vectors[k].name, in, odd_vectors[k].in * bytes, out, n * bytes)) return 1;
    int bad = 0;
    for (unsigned i = 0; i < n; i++) {
        uint32_t want = 0, got = 0;
        if (odd_vectors[k].from[i] >= 0) memcpy(&want, in + odd_vectors[k].from[i] * bytes, bytes);
        want += odd_vectors[k].add[i];
        memcpy(&got, out + i * bytes, bytes);
        if (got != want && !bad++)
            fprintf(stderr, "FAIL %s: element %u = 0x%x, want 0x%x\n", odd_vectors[k].name, i, got, want);
    }
    return bad != 0;
}

/* Each in its own process: NIR's builders crash on a size it does not have. */
static void check_odd_vectors(const void *bc, size_t bc_size) {
    for (unsigned k = 0; k < sizeof(odd_vectors) / sizeof(odd_vectors[0]); k++) {
        fflush(NULL);
        const pid_t pid = fork();
        if (pid == 0) _exit(run_odd_vector(bc, bc_size, k));
        int status = 0;
        if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
            fprintf(stderr, "FAIL %s: died (signal %d)\n", odd_vectors[k].name, WTERMSIG(status));
            failures++;
        } else {
            failures += WEXITSTATUS(status) != 0;
        }
    }
}

/* A value on its way from a vertex to a fragment function: the vertex stage's constant result goes in
 * where the fragment stage loads it. */
static const struct {
    const char *name;
    unsigned lanes, bits; /* what comes back is the input cut to 'bits' */
    char kind;            /* bool, signed, unsigned, float */
} varyings[] = {{"bool1", 1, 1, 'b'},  {"bool3", 3, 1, 'b'},   {"char1", 1, 8, 's'},    {"uchar1", 1, 8, 'u'},
                {"uchar4", 4, 8, 'u'}, {"short2", 2, 16, 's'}, {"ushort1", 1, 16, 'u'}, {"int1", 1, 32, 's'},
                {"uint3", 3, 32, 'u'}, {"half2", 2, 16, 'f'},  {"float4", 4, 32, 'f'}};

static nir_intrinsic_instr *variable_access(nir_instr *instr, nir_intrinsic_op op, nir_variable_mode mode,
                                            int location) {
    if (instr->type != nir_instr_type_intrinsic) return NULL;
    nir_intrinsic_instr *i = nir_instr_as_intrinsic(instr);
    if (i->intrinsic != op) return NULL;
    const nir_variable *var = nir_intrinsic_get_var(i, 0);
    return var && var->data.mode == mode && var->data.location == location ? i : NULL;
}

/* The constant a shader stores in one of its outputs; false if there is none. */
static bool stored_value(nir_shader *s, int location, nir_const_value *v, unsigned *n) {
    bool found = false;
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
        nir_intrinsic_instr *st =
            variable_access(instr, nir_intrinsic_store_deref, nir_var_shader_out, location);
        if (!st) continue;
        if (found || !nir_src_is_const(st->src[1]) || nir_src_bit_size(st->src[1]) != 32) return false;
        *n = nir_src_num_components(st->src[1]);
        for (unsigned i = 0; i < *n; i++)
            v[i] = nir_src_as_const_value(st->src[1])[i];
        found = true;
    }
    return found;
}

static bool pass_value(const void *bc, size_t bc_size, const char *type, const int32_t in[4],
                       int32_t out[4]) {
    struct mf_air_varyings shared = {0};
    struct mf_air_info info;
    char err[256], name[64];
    nir_const_value v[NIR_MAX_VEC_COMPONENTS] = {0};
    unsigned n = 0;
    bool ok = false;
    snprintf(name, sizeof(name), "%s_vertex", type);
    nir_shader *vs = mf_air_to_nir(NULL, bc, bc_size, name, NULL, &shared, &info, err, sizeof(err));
    snprintf(name, sizeof(name), "%s_fragment", type);
    nir_shader *fs =
        vs ? mf_air_to_nir(NULL, bc, bc_size, name, NULL, &shared, &info, err, sizeof(err)) : NULL;
    if (!fs) {
        fprintf(stderr, "FAIL varying %s: %s\n", type, err);
        goto done;
    }
    optimise(vs);
    set_input(vs, (const uint8_t *)in, 16);
    optimise(vs);
    optimise(fs);
    if (!stored_value(vs, VARYING_SLOT_VAR0, v, &n)) {
        fprintf(stderr, "FAIL varying %s: the vertex stage stores no 32-bit constant\n", type);
        goto done;
    }
    nir_foreach_function_impl(impl, fs) nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
        nir_intrinsic_instr *load =
            variable_access(instr, nir_intrinsic_load_deref, nir_var_shader_in, VARYING_SLOT_VAR0);
        if (!load || load->def.num_components != n) continue;
        nir_builder b = nir_builder_at(nir_before_instr(instr));
        nir_def_replace(&load->def, nir_build_imm(&b, n, 32, v));
    }
    optimise(fs);
    ok = stored_value(fs, FRAG_RESULT_DATA0, v, &n) && n == 4;
    if (!ok) fprintf(stderr, "FAIL varying %s: the fragment stage's result is no constant\n", type);
    for (unsigned i = 0; ok && i < 4; i++)
        out[i] = v[i].i32;
done:
    ralloc_free(vs);
    ralloc_free(fs);
    return ok;
}

static void check_varyings(const void *bc, size_t bc_size) {
    static const int32_t values[] = {0, 1, -1, 2, 127, 128, 200, 255, 256, -128, 32767, 1000, -2000, 2048};
    const unsigned count = sizeof(values) / sizeof(values[0]);
    for (unsigned k = 0; k < sizeof(varyings) / sizeof(varyings[0]); k++) {
        unsigned bad = 0;
        for (unsigned j = 0; j < count; j++) {
            int32_t in[4], out[4] = {0};
            for (unsigned i = 0; i < 4; i++)
                in[i] = values[(j + i) % count];
            if (varyings[k].kind == 'f') /* half holds whole numbers up to 2048 */
                for (unsigned i = 0; i < 4; i++)
                    if (in[i] > 2048) in[i] = 5;
            if (!pass_value(bc, bc_size, varyings[k].name, in, out)) {
                bad = 1;
                break;
            }
            for (unsigned i = 0; i < 4; i++) {
                const unsigned cut = 32 - varyings[k].bits;
                const int32_t x = i < varyings[k].lanes ? in[i] : 0;
                const int32_t want = varyings[k].kind == 'b'   ? x != 0
                                     : varyings[k].kind == 'f' ? x
                                     : varyings[k].kind == 's' ? (int32_t)((uint32_t)x << cut) >> cut
                                                               : (int32_t)((uint32_t)x << cut >> cut);
                if (out[i] == want) continue;
                fprintf(stderr, "FAIL varying %s[%u] of %d: %d, expected %d\n", varyings[k].name, i, in[i],
                        out[i], want);
                bad++;
            }
        }
        failures += bad != 0;
    }
}

/* A float or half function constant and whether it switches on an argument [[function_constant(x)]], read back
 * from an Apple M1's GPU (macOS 27.4). Only +0 switches it off: -0, NaN and a denormal are on. */
static const struct {
    uint32_t f;
    uint16_t h;
    bool f_on, h_on;
} predicates[] = {
    {0x00000000, 0x0000, false, false}, {0x80000000, 0x8000, true, true},  {0x3fc00000, 0x3e00, true, true},
    {0x7fc00000, 0x7e00, true, true},   {0x000116c2, 0x0000, true, false}, {0xbf800000, 0xbc00, true, true},
};

static void check_predicates(const void *bc, size_t bc_size) {
    for (unsigned k = 0; k < sizeof(predicates) / sizeof(predicates[0]); k++) {
        static struct mf_air_constants fc;
        mf_air_constant_set(&fc, 0, &predicates[k].f, 4);
        mf_air_constant_set(&fc, 1, &predicates[k].h, 2);
        struct mf_air_varyings v = {0};
        struct mf_air_info info;
        char err[256];
        nir_shader *s = mf_air_to_nir(NULL, bc, bc_size, "fc_float", &fc, &v, &info, err, sizeof(err));
        const uint32_t want = 1u | (uint32_t)predicates[k].f_on << 1 | (uint32_t)predicates[k].h_on << 2;
        if (!s)
            fprintf(stderr, "FAIL fc_float 0x%08x 0x%04x: %s\n", predicates[k].f, predicates[k].h, err);
        else if (info.buffer_mask != want)
            fprintf(stderr, "FAIL fc_float 0x%08x 0x%04x: buffers 0x%x, want 0x%x\n", predicates[k].f,
                    predicates[k].h, info.buffer_mask, want);
        failures += !s || info.buffer_mask != want;
        ralloc_free(s);
    }
}

/* pow(x, y) and powr(x, y), read back from an Apple M1's GPU (macOS 27.4, the same with fast and safe math up to
 * rounding). powr is only defined for x >= 0. */
static const struct {
    float x, y, pow, powr;
} powers[] = {
    {3.0f, 0.75f, 2.2795069f, 2.2795069f},
    {7.0f, 7.0f, 823543.0f, 823543.0f},
    {-2.0f, 2.0f, 4.0f, NAN},
    {-2.0f, 3.0f, -8.0f, NAN},
    {-2.0f, 0.5f, NAN, NAN},
    {-3.0f, 0.75f, NAN, NAN},
    {-65536.0f, 1.0f, -65536.0f, NAN},
    {5.0f, 0.0f, 1.0f, 1.0f},
    {0.0f, 0.0f, 1.0f, NAN},
    {NAN, 0.0f, 1.0f, NAN},
    {0.0f, 2.0f, 0.0f, 0.0f},
    {0.0f, -1.0f, INFINITY, INFINITY},
    {INFINITY, -1.0f, 0.0f, 0.0f},
};

static bool close_to(float got, float want, float error) {
    if (isnan(want) || isnan(got)) return isnan(want) && isnan(got);
    return got == want || fabsf(got - want) <= error * fabsf(want);
}

static void check_pow(const void *bc, size_t bc_size, const char *name, bool half) {
    for (unsigned k = 0; k < sizeof(powers) / sizeof(powers[0]); k++) {
        const float x = powers[k].x, y = powers[k].y;
        if (half && (fabsf(x) > 65504 || powers[k].pow == 823543.0f)) continue;
        uint8_t in[8], out[8];
        float got[2];
        if (half) {
            const uint16_t h[2] = {_mesa_float_to_half(x), _mesa_float_to_half(y)};
            memcpy(in, h, 4);
        } else {
            memcpy(in, &x, 4);
            memcpy(in + 4, &y, 4);
        }
        if (!evaluate(bc, bc_size, name, in, half ? 4 : 8, out, half ? 4 : 8)) {
            failures++;
            return;
        }
        if (half) {
            uint16_t h[2];
            memcpy(h, out, 4);
            got[0] = _mesa_half_to_float(h[0]);
            got[1] = _mesa_half_to_float(h[1]);
        } else {
            memcpy(got, out, 8);
        }
        const float error = half ? 2e-3f : 2e-6f;
        if (!close_to(got[0], powers[k].pow, error) || !close_to(got[1], powers[k].powr, error)) {
            fprintf(stderr, "FAIL %s(%g, %g): pow %g, powr %g, want %g, %g\n", name, x, y, got[0], got[1],
                    powers[k].pow, powers[k].powr);
            failures++;
        }
    }
}

/* Whole multiples whose quotient V3D's reciprocal puts just below the whole number, products that don't fit a float, and
 * the ends of the range. C's fmod is exact, and the M1 agrees with it. */
static void check_fmod(const void *bc, size_t bc_size, const char *name, bool half) {
    static const float in[][2] = {
        {41, 41}, {82, 41},      {47, 47},      {94, 47},      {55, 55},      {61, 61},
        {63, 63}, {126, 63},     {5.3f, 0.7f},  {-5.3f, 0.7f}, {3, 0.75f},    {7.5f, -2},
        {-4, 2},  {2.9f, 3.1f},  {409.5f, .1f}, {1e9f, 1536},  {-1e9f, 1536}, {1, INFINITY},
        {0, 3},   {INFINITY, 2}, {1, 0},        {NAN, 1},
    };
    for (unsigned k = 0; k < sizeof(in) / sizeof(in[0]); k++) {
        float v[2] = {in[k][0], in[k][1]}, got;
        uint16_t h[2] = {_mesa_float_to_half(v[0]), _mesa_float_to_half(v[1])}, r;
        if (half && fabsf(v[0]) > 65504 && isfinite(v[0])) continue;
        if (half) v[0] = _mesa_half_to_float(h[0]), v[1] = _mesa_half_to_float(h[1]);
        if (!evaluate(bc, bc_size, name, half ? (const uint8_t *)h : (const uint8_t *)v, half ? 4 : 8,
                      half ? (uint8_t *)&r : (uint8_t *)&got, half ? 2 : 4)) {
            failures++;
            return;
        }
        if (half) got = _mesa_half_to_float(r);
        const float want = fmodf(v[0], v[1]);
        if (isnan(want) ? isnan(got) : got == want) continue;
        fprintf(stderr, "FAIL %s(%.9g, %.9g) = %.9g, want %.9g\n", name, v[0], v[1], got, want);
        failures++;
    }
}

static void check_frexp(const void *bc, size_t bc_size, const char *name, bool half) {
    static const float in[] = {
        0,       -0.0f,     1,          3,         -3,        0.5f,        0x1.fffffep-1f,
        65504,   0x1p-14f,  0x1.8p-15f, -0x1p-24f, 0x1p-126f, 0x1.8p-127f, 1e-40f,
        -1e-40f, 0x1p-149f, FLT_MAX,    INFINITY,  -INFINITY, NAN,
    };
    for (unsigned k = 0; k < sizeof(in) / sizeof(in[0]); k++) {
        const uint16_t h = _mesa_float_to_half(in[k]);
        const float x = half ? _mesa_half_to_float(h) : in[k];
        uint8_t out[8] = {0};
        if (!evaluate_stores(bc, bc_size, name, half ? (const uint8_t *)&h : (const uint8_t *)&x,
                             half ? 2 : 4, out, 8, half ? 6 : 8, false)) {
            failures++;
            return;
        }
        float got;
        uint16_t r;
        int32_t e;
        memcpy(&got, out, 4);
        memcpy(&r, out, 2);
        memcpy(&e, out + 4, 4);
        if (half) got = _mesa_half_to_float(r);
        int want_e = 0;
        const float want = frexpf(x, &want_e);
        if (!isfinite(x)) want_e = 0; /* C and Metal leave it open, the M1 gives 0 */
        if ((isnan(want) ? isnan(got) : got == want && signbit(got) == signbit(want)) && e == want_e)
            continue;
        fprintf(stderr, "FAIL %s(%.9g) = %.9g, %d, want %.9g, %d\n", name, x, got, e, want, want_e);
        failures++;
    }
}

/* The indices of a draw, for functions that declare them ushort and uint (draw_ids.ll). */
static const struct draw_ids {
    uint32_t vertex, instance, base_vertex, base_instance;
} draws[] = {{0, 0, 0, 0},
             {1, 1, 1, 0},
             {2, 0, 3, 4},
             {4, 2, 0, 5},
             {65535, 65535, 65535, 0},
             {65537, 65535, 65537, 2}};

static void set_draw_ids(nir_shader *s, const struct draw_ids *d) {
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
        if (instr->type != nir_instr_type_intrinsic) continue;
        nir_intrinsic_instr *load = nir_instr_as_intrinsic(instr);
        uint32_t value;
        switch (load->intrinsic) {
        case nir_intrinsic_load_vertex_id:
            value = d->vertex;
            break;
        case nir_intrinsic_load_instance_id:
            value = d->instance;
            break;
        case nir_intrinsic_load_base_vertex:
        case nir_intrinsic_load_first_vertex:
            value = d->base_vertex;
            break;
        case nir_intrinsic_load_base_instance:
            value = d->base_instance;
            break;
        default:
            continue;
        }
        nir_builder b = nir_builder_at(nir_before_instr(instr));
        nir_def_replace(&load->def, nir_imm_int(&b, (int)value));
    }
}

static void check_draw_ids(const void *bc, size_t bc_size, const char *name, uint32_t mask) {
    static const char *const ids[] = {"vertex_id", "instance_id", "base_vertex", "base_instance"};
    unsigned bad = 0;
    for (unsigned k = 0; k < sizeof(draws) / sizeof(draws[0]); k++) {
        const struct draw_ids *d = &draws[k];
        /* Metal's instance_id includes the base instance */
        const uint32_t in[4] = {d->vertex, d->instance + d->base_instance, d->base_vertex, d->base_instance};
        struct mf_air_varyings shared = {0};
        struct mf_air_info info;
        nir_const_value v[NIR_MAX_VEC_COMPONENTS] = {0};
        unsigned n = 0;
        char err[256] = "the results do not fold to constants";
        nir_shader *s = mf_air_to_nir(NULL, bc, bc_size, name, NULL, &shared, &info, err, sizeof(err));
        if (s) {
            /* folded before anything rewrites the operations on the indices */
            set_draw_ids(s, d);
            NIR_PASS(_, s, nir_opt_constant_folding);
            optimise(s);
        }
        const bool ok = s && stored_value(s, VARYING_SLOT_VAR0, v, &n) && n == 4;
        ralloc_free(s);
        if (!ok) {
            fprintf(stderr, "FAIL %s: %s\n", name, err);
            failures++;
            return;
        }
        for (unsigned i = 0; i < 4; i++) {
            const uint32_t want = (in[i] * 40000) & mask;
            if (v[i].u32 == want) continue;
            fprintf(stderr, "FAIL %s: %s %u * 40000 = %u, want %u\n", name, ids[i], in[i], v[i].u32, want);
            bad++;
        }
    }
    failures += bad != 0;
}

static size_t read_module(const char *dir, const char *name, uint8_t *bc, size_t max) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.bc", dir, name);
    FILE *f = fopen(path, "rb");
    const size_t size = f ? fread(bc, 1, max, f) : 0;
    if (f) fclose(f);
    if (!size) {
        fprintf(stderr, "cannot read %s\n", path);
        exit(2);
    }
    return size;
}

/* safe_math.ll: what IEEE 754 says, and Apple's GPU in its safe math mode (measured on an M1 with macOS 27) */
static void check_safe_math(const void *bc, size_t bc_size) {
    static const char *const ops[12] = {"x * 0", "x - x",    "x / x",        "(x + y) - y",
                                        "x + 0", "0 - x",    "fma(x, 0, y)", "mix(x, y, 0)",
                                        "x < y", "!(x < y)", "x != x",       "x * 2 - x"};
    static const uint32_t inputs[][2] = {
        {0x7fc00000, 0x3f800000}, {0x3f800000, 0x7fc00000}, {0x7fc00000, 0x7fc00000}, /* NaN and 1 */
        {0x7f800000, 0x3f800000}, {0xff800000, 0x3f800000}, {0x7f800000, 0x7f800000}, /* infinities */
        {0x80000000, 0x3f800000}, {0x00000000, 0x80000000}, {0x80000000, 0x00000000}, /* zeros */
        {0xc0000000, 0x40400000}, {0x3dcccccd, 0x4cbebc20}}; /* -2 and 3, 0.1 and 1e8 */
    for (unsigned k = 0; k < sizeof(inputs) / sizeof(inputs[0]); k++) {
        volatile float in[2], zero = 0, two = 2, t;
        float out[12] = {0}, fast[2] = {1, 1};
        memcpy((void *)in, inputs[k], sizeof(in));
        if (!evaluate(bc, bc_size, "safe_math", (const uint8_t *)inputs[k], 8, (uint8_t *)out, sizeof(out)) ||
            !evaluate(bc, bc_size, "fast_math", (const uint8_t *)inputs[k], 8, (uint8_t *)fast,
                      sizeof(fast))) {
            failures++;
            return;
        }
        float want[12];
        const float x = in[0], y = in[1];
        want[0] = x * zero;
        want[1] = x - in[0];
        want[2] = x / in[0];
        t = x + y;
        want[3] = t - y;
        want[4] = x + zero;
        want[5] = zero - x;
        t = x * zero; /* exact, so this is the fused result too */
        want[6] = t + y;
        t = y - x;
        t = t * zero;
        want[7] = x + t;
        want[8] = x < y;
        want[9] = !(x < y);
        want[10] = (inputs[k][0] & 0x7fffffff) > 0x7f800000;
        t = x * two;
        want[11] = t - x;
        for (unsigned i = 0; i < 12; i++) {
            uint32_t g, w;
            memcpy(&g, &out[i], 4);
            memcpy(&w, &want[i], 4);
            const bool nans = (g & 0x7fffffff) > 0x7f800000 && (w & 0x7fffffff) > 0x7f800000;
            if (g == w || nans) continue;
            fprintf(stderr, "FAIL safe math, x %g, y %g: %s = %g, want %g\n", x, y, ops[i], out[i], want[i]);
            failures++;
        }
        if (fast[0] != 0 || fast[1] != 0) {
            fprintf(stderr, "FAIL fast math, x %g: x * 0 = %g and x - x = %g are not taken for 0\n", x,
                    fast[0], fast[1]);
            failures++;
        }
    }
}

/* short_layout.ll: the offsets a C compiler gives */
static void check_short_layout(const void *bc, size_t bc_size) {
    uint32_t in[13], out[3] = {0};
    const uint32_t want[3] = {104, 106, 111}; /* a[3], b and tail[1][1] are words 4, 6 and 11 */
    for (unsigned i = 0; i < 13; i++)
        in[i] = 100 + i;
    if (!evaluate(bc, bc_size, "short_layout", (const uint8_t *)in, sizeof(in), (uint8_t *)out,
                  sizeof(out)) ||
        memcmp(out, want, sizeof(want))) {
        fprintf(stderr, "FAIL short layout: words %u %u %u, want 104 106 111\n", out[0], out[1], out[2]);
        failures++;
    }
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s AIRDIR\n", argv[0]);
        return 2;
    }
    static uint8_t bc[1 << 20];
    size_t size = read_module(argv[1], "values", bc, sizeof(bc));
    glsl_type_singleton_init_or_ref();

    check_bits(bc, size, "bits_i8", 8, 1);
    check_bits(bc, size, "bits_i16", 16, 1);
    check_bits(bc, size, "bits_i32", 32, 1);
    check_bits(bc, size, "bits_i64", 64, 1);
    check_bits(bc, size, "bits_v4i8", 8, 4);
    check_bits(bc, size, "bits_v4i16", 16, 4);
    check_bits(bc, size, "bits_v2i32", 32, 2);
    check_bits(bc, size, "bits_v2i64", 64, 2);
    check_funnel(bc, size, "funnel_i8", 8, 1);
    check_funnel(bc, size, "funnel_i16", 16, 1);
    check_funnel(bc, size, "funnel_i32", 32, 1);
    check_funnel(bc, size, "funnel_i64", 64, 1);
    check_funnel(bc, size, "funnel_v4i8", 8, 4);
    check_funnel(bc, size, "funnel_v4i16", 16, 4);
    check_funnel(bc, size, "funnel_v2i32", 32, 2);
    check_funnel(bc, size, "funnel_v3i32", 32, 3);
    check_funnel(bc, size, "funnel_v2i64", 64, 2);
    check_funnel_examples(bc, size);
    const unsigned n32 = sizeof(round32) / sizeof(round32[0]), n16 = sizeof(round16) / sizeof(round16[0]);
    check_round(bc, size, "round_f32", 4, 1, round32, n32);
    check_round(bc, size, "round_f16", 2, 1, round16, n16);
    check_round(bc, size, "round_v4f16", 2, 4, round16, n16);
    check_pow(bc, size, "pow_f32", false);
    check_pow(bc, size, "pow_fast_f32", false);
    check_pow(bc, size, "pow_f16", true);
    check_fmod(bc, size, "fmod_f32", false);
    check_fmod(bc, size, "fmod_fast_f32", false);
    check_fmod(bc, size, "fmod_f16", true);
    check_frexp(bc, size, "frexp_f32", false);
    check_frexp(bc, size, "frexp_fast_f32", false);
    check_frexp(bc, size, "frexp_f16", true);
    check_narrow(bc, size, "narrow_f32", false, 1);
    check_narrow(bc, size, "narrow_v4f16", true, 4);
    check_narrow_constant(bc, size);
    check_srgb(bc, size);
    check_bool_index(bc, size);
    check_cas(bc, size, "cas_u32");
    check_cas(bc, size, "cas_f32");
    check_cas(bc, size, "cas_local");
    check_cas_loops(bc, size);
    size = read_module(argv[1], "odd_vectors", bc, sizeof(bc));
    check_odd_vectors(bc, size);
    size = read_module(argv[1], "varyings", bc, sizeof(bc));
    check_varyings(bc, size);
    size = read_module(argv[1], "fc_float", bc, sizeof(bc));
    check_predicates(bc, size);
    size = read_module(argv[1], "safe_math", bc, sizeof(bc));
    check_safe_math(bc, size);
    size = read_module(argv[1], "short_layout", bc, sizeof(bc));
    check_short_layout(bc, size);
    size = read_module(argv[1], "draw_ids", bc, sizeof(bc));
    check_draw_ids(bc, size, "ids_ushort", 0xffff);
    check_draw_ids(bc, size, "ids_uint", 0xffffffff);

    glsl_type_singleton_decref();
    if (failures)
        fprintf(stderr, "air values: %d failures\n", failures);
    else
        printf("air values: PASS\n");
    return failures != 0;
}
