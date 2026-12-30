/* Render stages: parameter layout, vertex formats, blending, and bounds of what a shader reads.
 * Part of mfcs.c, which is compiled as a whole. */
/* ======================================================================== *
 * Render pipelines (mfrp). See mfcs.h.
 *
 * NIR UBO index layout of a render variant (both stages share the table the
 * draw binds; QUNIFORM_UBO_ADDR unit = index + 1):
 *    0..30  vertex function [[buffer(n)]]
 *    31     parameter block: texture sizes (vertex slot t, fragment 16 + t)
 *    32..47 vertex function texture memory
 *    48..78 fragment function [[buffer(n)]]
 *    80..95 fragment function texture memory
 * ======================================================================== */

#define RP_UBO_VS_TEX 32
#define RP_UBO_FS_BUF 48
#define RP_UBO_FS_TEX 80
#define RP_NUM_UBOS 96
#define RP_PARAM_BYTES (PARAM_TEX + 16 * 2 * MFCS_MAX_TEXTURES)
_Static_assert(RP_PARAM_BYTES <= RP_MIP_TABLE, "render mip table overlaps the parameter slots");
#define RP_PARAM_BASE_VERTEX PARAM_GRID       /* render stages have no grid: int baseVertex of the draw */
#define RP_PARAM_STENCIL_BIT (PARAM_GRID + 4) /* the stencil bit this draw writes (rp_lower_stencil) */

/* V3D has no base-vertex system value: read the draw's baseVertex from the parameter block. Under both names: air2nir
 * gives [[base_vertex]] as first_vertex. */
static bool rp_lower_base_vertex(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    (void)data;
    if (in->intrinsic != nir_intrinsic_load_base_vertex && in->intrinsic != nir_intrinsic_load_first_vertex)
        return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def_replace(&in->def, param(b, RP_PARAM_BASE_VERTEX, 1));
    return true;
}

/* [[point_size]] in a point draw, as Apple's GPUs draw it (tests/mfcs/pt_capture.m): sizes
 * from 511 up, +inf and NaN make 511-pixel points; sizes below 1/16 (0 and negative ones) make
 * none. V3D takes the size from the VPM as it is, after the compiler's clamp to at least 1
 * (vir.c: nir_lower_point_size(1, 0)), so the clamp at the top is made here and a point too
 * small to cover anything is moved out of the clip volume: at x = -4w a 1-pixel point lies
 * 1.5 viewport widths left of the viewport, which bounds the clip window (mf_job_draw). Sizes
 * from 1/16 to 1 draw 1-pixel points on V3D; Apple's cover the pixel centres they enclose
 * (none, or one). Negative sizes: Apple draws a malformed square below and right of the
 * vertex; not reproduced. */
static void rp_lower_point_size(nir_shader *vs) {
    nir_variable *ps = nir_find_variable_with_location(vs, nir_var_shader_out, VARYING_SLOT_PSIZ);
    nir_variable *pos = nir_find_variable_with_location(vs, nir_var_shader_out, VARYING_SLOT_POS);
    if (!ps || !pos || !glsl_type_is_scalar(ps->type) || glsl_get_vector_elements(pos->type) != 4 ||
        glsl_get_bit_size(pos->type) != 32)
        return;
    nir_function_impl *impl = nir_shader_get_entrypoint(vs);
    nir_builder b = nir_builder_at(nir_after_impl(impl));
    nir_def *sz = nir_load_var(&b, ps);
    const unsigned bits = sz->bit_size;
    if (bits != 32) sz = nir_f2f32(&b, sz);
    sz = nir_bcsel(&b, nir_fneu(&b, sz, sz), nir_imm_float(&b, 511.0f),
                   nir_fmin(&b, sz, nir_imm_float(&b, 511.0f)));
    nir_def *none = nir_flt_imm(&b, sz, 1.0f / 16.0f);
    nir_store_var(&b, ps, bits != 32 ? nir_f2fN(&b, sz, bits) : sz, 0x1);
    nir_def *p = nir_load_var(&b, pos);
    nir_store_var(&b, pos, nir_bcsel(&b, none, nir_imm_vec4(&b, -4.0f, -4.0f, 0.5f, 1.0f), p), 0xf);
    nir_progress(true, impl, nir_metadata_control_flow);
}

#define RP_ARENA_SIZE (256u << 10)
#define RP_NUM_SMP (MFCS_MAX_SAMPLERS + MF_AIR_MAX_INLINE_SAMPLERS)
#define RP_ZERO_BYTES (16u << 10)
#define RP_MAX_SHADOWS 32

static enum mf_format rp_rt_format(uint32_t mtl, bool *ok) {
    *ok = true;
    switch (mtl) {
    case 70:
        return MF_FORMAT_RGBA8_UNORM;
    case 71:
        return MF_FORMAT_RGBA8_SRGB;
    case 80:
        return MF_FORMAT_BGRA8_UNORM;
    case 81:
        return MF_FORMAT_BGRA8_SRGB;
    case 115:
        return MF_FORMAT_RGBA16F;
    case 554:
        return MF_FORMAT_BGR10_XR;
    case 63:
        return MF_FORMAT_RG16_UINT;
    case 65:
        return MF_FORMAT_RG16F;
    case 25:
        return MF_FORMAT_R16F;
    case 125:
        return MF_FORMAT_RGBA32F;
    case 105:
        return MF_FORMAT_RG32F;
    case 55:
        return MF_FORMAT_R32F;
    case 10:
        return MF_FORMAT_R8_UNORM;
    case 30:
        return MF_FORMAT_RG8_UNORM;
    case 90:
        return MF_FORMAT_RGB10A2_UNORM;
    case 94:
        return MF_FORMAT_BGR10A2_UNORM;
    case 53:
        return MF_FORMAT_R32_UINT;
    case 13:
        return MF_FORMAT_R8_UINT;
    case 92:
        return MF_FORMAT_R11G11B10F;
    case 20:
        return MF_FORMAT_R16_UNORM;
    case 60:
        return MF_FORMAT_RG16_UNORM;
    case 110:
        return MF_FORMAT_RGBA16_UNORM;
    case 22:
        return MF_FORMAT_R16_SNORM;
    case 62:
        return MF_FORMAT_RG16_SNORM;
    case 112:
        return MF_FORMAT_RGBA16_SNORM;
    case 12:
        return MF_FORMAT_R8_SNORM;
    case 32:
        return MF_FORMAT_RG8_SNORM;
    case 72:
        return MF_FORMAT_RGBA8_SNORM;
    case 14:
        return MF_FORMAT_R8_SINT;
    case 23:
        return MF_FORMAT_R16_UINT;
    case 24:
        return MF_FORMAT_R16_SINT;
    case 33:
        return MF_FORMAT_RG8_UINT;
    case 34:
        return MF_FORMAT_RG8_SINT;
    case 54:
        return MF_FORMAT_R32_SINT;
    case 64:
        return MF_FORMAT_RG16_SINT;
    case 73:
        return MF_FORMAT_RGBA8_UINT;
    case 74:
        return MF_FORMAT_RGBA8_SINT;
    case 91:
        return MF_FORMAT_RGB10A2_UINT;
    case 103:
        return MF_FORMAT_RG32_UINT;
    case 104:
        return MF_FORMAT_RG32_SINT;
    case 113:
        return MF_FORMAT_RGBA16_UINT;
    case 114:
        return MF_FORMAT_RGBA16_SINT;
    case 123:
        return MF_FORMAT_RGBA32_UINT;
    case 124:
        return MF_FORMAT_RGBA32_SINT;
    default:
        *ok = false;
        return MF_FORMAT_RGBA8_UNORM;
    }
}

/* MTLVertexFormat -> attribute type and component count (0 = unsupported) */
static unsigned rp_vertex_format(uint8_t f, uint8_t *type) {
    switch (f) {
    case 28:
        *type = MF_ATTR_FLOAT;
        return 1;
    case 29:
        *type = MF_ATTR_FLOAT;
        return 2;
    case 30:
        *type = MF_ATTR_FLOAT;
        return 3;
    case 31:
        *type = MF_ATTR_FLOAT;
        return 4;
    case 53:
        *type = MF_ATTR_HALF;
        return 1;
    case 25:
        *type = MF_ATTR_HALF;
        return 2;
    case 26:
        *type = MF_ATTR_HALF;
        return 3;
    case 27:
        *type = MF_ATTR_HALF;
        return 4;
    case 1:
        *type = MF_ATTR_UBYTE;
        return 2;
    case 47:
        *type = MF_ATTR_UBYTE_NORM;
        return 1;
    case 7:
        *type = MF_ATTR_UBYTE_NORM;
        return 2;
    case 8:
        *type = MF_ATTR_UBYTE_NORM;
        return 3;
    case 9:
        *type = MF_ATTR_UBYTE_NORM;
        return 4;
    case 48:
        *type = MF_ATTR_BYTE_NORM;
        return 1;
    case 10:
        *type = MF_ATTR_BYTE_NORM;
        return 2;
    case 11:
        *type = MF_ATTR_BYTE_NORM;
        return 3;
    case 12:
        *type = MF_ATTR_BYTE_NORM;
        return 4;
    case 13:
        *type = MF_ATTR_USHORT;
        return 2;
    case 2:
        *type = MF_ATTR_UBYTE;
        return 3;
    case 3:
        *type = MF_ATTR_UBYTE;
        return 4;
    case 4:
        *type = MF_ATTR_BYTE;
        return 2;
    case 5:
        *type = MF_ATTR_BYTE;
        return 3;
    case 6:
        *type = MF_ATTR_BYTE;
        return 4;
    case 14:
        *type = MF_ATTR_USHORT;
        return 3;
    case 15:
        *type = MF_ATTR_USHORT;
        return 4;
    case 16:
        *type = MF_ATTR_SHORT;
        return 2;
    case 17:
        *type = MF_ATTR_SHORT;
        return 3;
    case 18:
        *type = MF_ATTR_SHORT;
        return 4;
    case 51:
        *type = MF_ATTR_USHORT_NORM;
        return 1;
    case 19:
        *type = MF_ATTR_USHORT_NORM;
        return 2;
    case 20:
        *type = MF_ATTR_USHORT_NORM;
        return 3;
    case 21:
        *type = MF_ATTR_USHORT_NORM;
        return 4;
    case 52:
        *type = MF_ATTR_SHORT_NORM;
        return 1;
    case 22:
        *type = MF_ATTR_SHORT_NORM;
        return 2;
    case 23:
        *type = MF_ATTR_SHORT_NORM;
        return 3;
    case 24:
        *type = MF_ATTR_SHORT_NORM;
        return 4;
    case 36:
        *type = MF_ATTR_UINT;
        return 1;
    case 37:
        *type = MF_ATTR_UINT;
        return 2;
    case 38:
        *type = MF_ATTR_UINT;
        return 3;
    case 39:
        *type = MF_ATTR_UINT;
        return 4;
    case 32:
        *type = MF_ATTR_INT;
        return 1;
    case 33:
        *type = MF_ATTR_INT;
        return 2;
    case 34:
        *type = MF_ATTR_INT;
        return 3;
    case 35:
        *type = MF_ATTR_INT;
        return 4;
    default:
        return 0;
    }
}

/* MTLBlendFactor -> V3D_BLEND_FACTOR_* (0xff = no V3D equivalent) */
static uint8_t rp_blend_factor(uint8_t f) {
    static const uint8_t map[15] = {
        0 /* zero */,
        1 /* one */,
        2 /* src colour */,
        3,
        6 /* src alpha */,
        7,
        4 /* dst colour */,
        5,
        8 /* dst alpha */,
        9,
        14 /* src alpha saturated */,
        10 /* blend colour */,
        11,
        12 /* blend alpha */,
        13,
    };
    return f < 15 ? map[f] : 0xff;
}

/* MTLBlendFactor -> Gallium, for blending in the shader (mf_fs_ms.soft_blend) */
static uint8_t rp_pipe_factor(uint8_t f) {
    static const uint8_t map[15] = {
        PIPE_BLENDFACTOR_ZERO,
        PIPE_BLENDFACTOR_ONE,
        PIPE_BLENDFACTOR_SRC_COLOR,
        PIPE_BLENDFACTOR_INV_SRC_COLOR,
        PIPE_BLENDFACTOR_SRC_ALPHA,
        PIPE_BLENDFACTOR_INV_SRC_ALPHA,
        PIPE_BLENDFACTOR_DST_COLOR,
        PIPE_BLENDFACTOR_INV_DST_COLOR,
        PIPE_BLENDFACTOR_DST_ALPHA,
        PIPE_BLENDFACTOR_INV_DST_ALPHA,
        PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE,
        PIPE_BLENDFACTOR_CONST_COLOR,
        PIPE_BLENDFACTOR_INV_CONST_COLOR,
        PIPE_BLENDFACTOR_CONST_ALPHA,
        PIPE_BLENDFACTOR_INV_CONST_ALPHA,
    };
    return map[f < 15 ? f : 0];
}

/* The tile buffer keeps an alpha channel for formats that have none, with whatever the shader wrote.
 * Their destination alpha is 1. */
static uint8_t rp_opaque_factor(uint8_t f) {
    return f == 8 ? 1 : f == 9 || f == 10 ? 0 : f;
}

static bool rp_format_has_alpha(enum mf_format f) {
    return f != MF_FORMAT_R8_UNORM && f != MF_FORMAT_RG8_UNORM && f != MF_FORMAT_R16F &&
           f != MF_FORMAT_RG16F && f != MF_FORMAT_R32F && f != MF_FORMAT_RG32F && f != MF_FORMAT_R11G11B10F &&
           f != MF_FORMAT_R16_UNORM && f != MF_FORMAT_RG16_UNORM && f != MF_FORMAT_R16_SNORM &&
           f != MF_FORMAT_RG16_SNORM;
}

/* MTLStencilOperation -> V3D (Keep and Zero are swapped) */
static uint8_t rp_stencil_op(uint8_t op) {
    return op == 0 ? MF_STENCIL_KEEP : op == 1 ? MF_STENCIL_ZERO : op;
}

/* An upper bound of an unsigned integer value in a shader: (c + v * V + i * I) / 2^sh, V at
 * least every vertex index of the draw, I at least every instance index and the base instance.
 * lim: the value's computation does not wrap while c + v * V + i * I < 2^lim (rp_aff_of keeps
 * every operand's numerator at most its result's, so that one check covers all of them). */
struct rp_aff {
    uint64_t c, v, i;
    uint8_t sh, lim, ok;
};
#define RP_AFF_MAX (1ull << 48)

static struct rp_aff rp_aff_k(uint64_t c) {
    return (struct rp_aff){.c = c, .lim = 64, .ok = c < RP_AFF_MAX};
}

/* a bound that does not depend on the draw, and whose computation cannot have wrapped */
static bool rp_aff_is_const(struct rp_aff a) {
    return a.ok && !a.v && !a.i && (a.lim >= 64 || !(a.c >> a.lim));
}

/* numerators times m */
static struct rp_aff rp_aff_mul(struct rp_aff a, uint64_t m) {
    if (!a.ok) return a;
    if (!m) return rp_aff_k(0);
    if (a.c >= RP_AFF_MAX / m || a.v >= RP_AFF_MAX / m || a.i >= RP_AFF_MAX / m) a.ok = 0;
    a.c *= m;
    a.v *= m;
    a.i *= m;
    return a;
}

/* the same bound with denominator 2^sh (sh >= a.sh) */
static struct rp_aff rp_aff_align(struct rp_aff a, unsigned sh) {
    if (!a.ok || sh == a.sh) return a;
    if (sh - a.sh >= 48) return (struct rp_aff){0};
    a = rp_aff_mul(a, 1ull << (sh - a.sh));
    a.sh = (uint8_t)sh;
    return a;
}

static struct rp_aff rp_aff_add(struct rp_aff a, struct rp_aff b, bool max) {
    if (!a.ok || !b.ok) return (struct rp_aff){0};
    const unsigned sh = a.sh > b.sh ? a.sh : b.sh;
    a = rp_aff_align(a, sh);
    b = rp_aff_align(b, sh);
    if (!a.ok || !b.ok) return (struct rp_aff){0};
    struct rp_aff r = {.sh = (uint8_t)sh, .lim = a.lim < b.lim ? a.lim : b.lim, .ok = 1};
    r.c = max ? (a.c > b.c ? a.c : b.c) : a.c + b.c;
    r.v = max ? (a.v > b.v ? a.v : b.v) : a.v + b.v;
    r.i = max ? (a.i > b.i ? a.i : b.i) : a.i + b.i;
    if (r.c >= RP_AFF_MAX || r.v >= RP_AFF_MAX || r.i >= RP_AFF_MAX) r.ok = 0;
    return r;
}

/* The bound of s. Only operations that cannot make an unsigned value larger than the bound of
 * their operands are followed; anything else (a load from memory, a subtraction, a phi, ...)
 * has no bound. */
static struct rp_aff rp_aff_of(nir_scalar s, unsigned depth) {
    const struct rp_aff none = {0};
    if (depth > 48) return none;
    if (nir_scalar_is_const(s)) return rp_aff_k(nir_scalar_as_uint(s));
    if (nir_scalar_is_intrinsic(s)) {
        switch (nir_scalar_intrinsic_op(s)) {
        case nir_intrinsic_load_vertex_id:
            return (struct rp_aff){.v = 1, .lim = 64, .ok = 1};
        case nir_intrinsic_load_instance_id:
        case nir_intrinsic_load_base_instance:
            return (struct rp_aff){.i = 1, .lim = 64, .ok = 1};
        default:
            return none;
        }
    }
    if (!nir_scalar_is_alu(s)) return none;
    const nir_op op = nir_scalar_alu_op(s);
    const unsigned bits = s.def->bit_size;
    struct rp_aff r;
    switch (op) {
    case nir_op_iadd:
    case nir_op_ior: /* a | b <= a + b, a ^ b <= a + b */
    case nir_op_ixor:
        r = rp_aff_add(rp_aff_of(nir_scalar_chase_alu_src(s, 0), depth + 1),
                       rp_aff_of(nir_scalar_chase_alu_src(s, 1), depth + 1), false);
        break;
    case nir_op_bcsel:
        r = rp_aff_add(rp_aff_of(nir_scalar_chase_alu_src(s, 1), depth + 1),
                       rp_aff_of(nir_scalar_chase_alu_src(s, 2), depth + 1), true);
        break;
    case nir_op_imul: {
        struct rp_aff a = rp_aff_of(nir_scalar_chase_alu_src(s, 0), depth + 1);
        struct rp_aff b = rp_aff_of(nir_scalar_chase_alu_src(s, 1), depth + 1);
        if (rp_aff_is_const(a)) {
            const struct rp_aff t = a;
            a = b;
            b = t;
        }
        if (!a.ok || !rp_aff_is_const(b)) return none;
        /* times at most ceil(b) */
        r = rp_aff_mul(a, (b.c + (1ull << b.sh) - 1) >> b.sh);
        break;
    }
    case nir_op_ishl: {
        const nir_scalar k = nir_scalar_chase_alu_src(s, 1);
        if (!nir_scalar_is_const(k)) return none;
        r = rp_aff_mul(rp_aff_of(nir_scalar_chase_alu_src(s, 0), depth + 1),
                       1ull << (nir_scalar_as_uint(k) & (bits - 1)));
        break;
    }
    case nir_op_ushr:
    case nir_op_ishr: {
        const nir_scalar k = nir_scalar_chase_alu_src(s, 1);
        if (!nir_scalar_is_const(k)) return none;
        r = rp_aff_of(nir_scalar_chase_alu_src(s, 0), depth + 1);
        const unsigned n = (unsigned)(nir_scalar_as_uint(k) & (bits - 1));
        if (!r.ok || r.sh + n > 48) return none;
        r.sh = (uint8_t)(r.sh + n);
        /* an arithmetic shift of a value below 2^(bits-1) is the logical one */
        if (op == nir_op_ishr && r.lim > bits - 1) r.lim = (uint8_t)(bits - 1);
        break;
    }
    case nir_op_iand:
    case nir_op_umin: {
        /* at most either operand: a constant one if there is one */
        struct rp_aff a = rp_aff_of(nir_scalar_chase_alu_src(s, 0), depth + 1);
        struct rp_aff b = rp_aff_of(nir_scalar_chase_alu_src(s, 1), depth + 1);
        if (rp_aff_is_const(b)) return b;
        if (rp_aff_is_const(a)) return a;
        r = a.ok ? a : b;
        break;
    }
    case nir_op_u2u16:
        /* at most its source, wrapped or not */
        return rp_aff_of(nir_scalar_chase_alu_src(s, 0), depth + 1);
    case nir_op_u2u32:
    case nir_op_u2u64:
    case nir_op_i2i32:
    case nir_op_i2i64: {
        /* zero extension keeps the value, sign extension one below 2^(source bits - 1) */
        const nir_scalar src = nir_scalar_chase_alu_src(s, 0);
        const unsigned sbits = src.def->bit_size;
        r = rp_aff_of(src, depth + 1);
        if ((op == nir_op_i2i32 || op == nir_op_i2i64) && sbits < bits && r.ok && r.lim > sbits - 1)
            r.lim = (uint8_t)(sbits - 1);
        break;
    }
    default:
        return none;
    }
    if (r.ok && bits < r.lim) r.lim = (uint8_t)bits;
    return r;
}

/* For each [[buffer(n)]] slot of a stage, a bound of the bytes its loads read from the binding's
 * offset (load_ubo: the translation's buffer arguments in graphics stages, rp_bind_stage), set in
 * ok_mask when every load of it has one. A load from a slot picked at run time, or a memory access
 * of another kind, leaves every slot unbounded. A slot nothing loads from reads nothing. */
static void rp_scan_buffer_bounds(nir_shader *s, uint32_t *ok_mask, struct rp_aff *bound) {
    uint32_t seen = 0, bad = 0;
    bool all_bad = false;
    nir_foreach_function_impl(impl, s){nir_foreach_block(block, impl){
        nir_foreach_instr(instr, block){if (instr->type != nir_instr_type_intrinsic) continue;
    nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
    const char *nm = nir_intrinsic_infos[in->intrinsic].name;
    if (in->intrinsic != nir_intrinsic_load_ubo) {
        if (nm && (strstr(nm, "ubo") || strstr(nm, "ssbo") || strstr(nm, "global"))) all_bad = true;
        continue;
    }
    if (!nir_src_is_const(in->src[0])) {
        all_bad = true;
        continue;
    }
    const uint64_t idx = nir_src_as_uint(in->src[0]);
    if (idx >= MFCS_MAX_BUFFERS) continue;
    const uint32_t bit = 1u << idx;
    struct rp_aff f = rp_aff_of(nir_scalar_chase_movs(nir_get_scalar(in->src[1].ssa, 0)), 0);
    const uint64_t bytes = (uint64_t)in->def.num_components * (in->def.bit_size / 8u);
    f = rp_aff_add(f, rp_aff_k(bytes), false);
    if (!f.ok) {
        bad |= bit;
        continue;
    }
    bound[idx] = (seen & bit) ? rp_aff_add(bound[idx], f, true) : f;
    seen |= bit;
    if (!bound[idx].ok) bad |= bit;
}
}
}
*ok_mask = 0;
if (all_bad) return;
for (unsigned i = 0; i < MFCS_MAX_BUFFERS; i++) {
    if (bad & (1u << i)) continue;
    if (!(seen & (1u << i))) bound[i] = rp_aff_k(0);
    *ok_mask |= 1u << i;
}
}

struct rp_stage {
    /* pointer buffer arguments with a bound (rp_scan_buffer_bounds) */
    uint32_t ptr_ok_mask;
    struct rp_aff ptr[MFCS_MAX_BUFFERS];
    bool read_only;
    nir_shader *tmpl;
    struct blob packed;
    const struct nir_shader_compiler_options *options;
    struct mf_air_info info;
    uint32_t tex_mask, smp_mask;
    /* fragment: texture slots every access of which can go to the TMU, and the
    * argument samplers used only with such slots (their state is not compiled in) */
    uint32_t tmu_tex_mask, tmu_smp_mask;
    /* fragment: the argument samplers each such slot is sampled with (rp_canonical_key) */
    uint32_t tmu_tex_smp[MFCS_MAX_TEXTURES];
    /* fragment: texture slots read only at the fragment's own pixel (rp_scan_own_pixel) */
    uint32_t own_pixel_mask;
};

// Full set of resource bindings baked into the vertex shader. Both the
// speculative and final reuse decisions compare this single key.
struct vertex_bindings {
    uint8_t format[MFCS_MAX_TEXTURES];
    uint32_t swizzle[MFCS_MAX_TEXTURES];
    struct sampler_key sampler[RP_NUM_SMP];
};

#define RP_MAX_CONFIG 64
/* NIR instructions from which an application's fragment shader is compiled at pipeline creation */
#define RP_LARGE_FS 8000
/* a pipeline's versions for configurations are kept as long as it is: with this many, further
 * configurations share the whole shader */
#ifndef RP_MAX_CONFIGS
#define RP_MAX_CONFIGS 512
#endif
/* LLVM instructions from which a fragment function gets versions for its buffers' values */
#ifndef RP_LARGE_VALUES
#define RP_LARGE_VALUES 250
#endif
/* what is known of a value that a fragment function reads from a buffer */
enum rp_value { RP_ANY, RP_ZERO, RP_ONE_FLOAT, RP_ONE_INT };
#define RP_MAX_FIELDS 128
struct rp_field {
    uint16_t offset;
    uint8_t buffer, bytes;
};
struct rp_key {
    /* a vertex function writing [[render_target_array_index]]: 1 + the MF_GS_PRIM_* class of
    * the draw's primitives, which the layer geometry shader takes in; 0: no geometry shader */
    uint8_t layer_prim;
    /* a point draw whose vertex function writes [[point_size]] or whose fragment function reads
    * [[point_coord]]: rp_lower_point_size, FS compiled with is_points */
    uint8_t points;
    uint8_t stencil_bit; /* the draws that write a [[stencil]] output's bits (rp_lower_stencil) */
    uint32_t raster_fragment_mask;
    struct vertex_bindings vertex;
    uint8_t fs_tex[MFCS_MAX_TEXTURES];
    uint32_t fs_swz[MFCS_MAX_TEXTURES]; /* swz_norm; 0 = none */
    struct sampler_key fs_smp[RP_NUM_SMP];
    /* the draw's configuration, compiled in (mfrp_pipeline_config); 0 bytes: read from the buffer */
    uint32_t config_size;
    uint8_t config[RP_MAX_CONFIG];
    uint8_t fs_values[RP_MAX_FIELDS / 4]; /* two bits for each mfrp_pipeline.field: enum rp_value */
};
