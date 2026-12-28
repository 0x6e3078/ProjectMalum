/* Texture reads, samples, gathers and writes done as plain memory accesses in the shader.
 * Part of mfcs.c, which is compiled as a whole. */
/* ---- texture lowering (raw memory) -------------------------------------- */

struct lower_ctx {
    const uint8_t *tex_fmt; /* per texture slot: index into k_formats + 1 */
    /* per texture slot: channel swizzle of what memory-path reads and samples return (swz_norm;
    * 0 = none). TMU reads get it in the texture state (swz_compose) instead. */
    const uint32_t *tex_swz;
    /* the sample_compare / gather_compare being lowered: reference value and MTLCompareFunction
    * applied to every texel before filtering (Apple GPUs filter the comparison results) */
    nir_def *cmp_ref;
    uint8_t cmp_func;
    const struct sampler_key *smp; /* MFCS_MAX_SAMPLERS + inline samplers */
    /* render stages read texture memory as UBOs (TMU loads) at tex_mem_base + t
    * and find their sizes at parameter slot tex_param_base + t; compute
    * kernels use SSBOs MFCS_TEX_SSBO_BASE + t (they may also write) */
    bool ubo;
    /* a texture slot without a texture reads as zero (Metal leaves reads of
    * unbound textures undefined; uber shaders declare textures they only use on some paths) */
    bool unbound_zero;
    /* fragment / compute functions: read-only sampling goes to the TMU where the format allows;
    * each (texture, sampler) pair becomes one combined V3D texture unit */
    struct rp_unit *units;
    struct compute_fetches *fetches;
    uint32_t *nunits, *tex32;
    uint32_t tmu_forbidden_mask; /* bit t = slot t must stay on raw memory (e.g. written in CS) */
    uint32_t max_units;          /* 0 = MF_MAX_DRAW_TEXTURES */
    unsigned tex_mem_base, tex_param_base;
    /* render stages: levels past 0 of texture slot t come from mip table slot
    * mip_slot_base + t of the parameter block (RP_MIP_TABLE); *mip_used gets its bit */
    uint32_t *mip_used;
    unsigned mip_slot_base;
    uint32_t ib_w, ib_h; /* compute explicit imageblock size (0 = none) */
    uint32_t local[3];   /* compute logical workgroup size (0 = unspecified) */
    bool has_ib_flush;   /* shader contains deferred imageblock slice flush(es) */
    char *err;
    size_t err_size;
    bool failed;
};

static nir_def *tex_mem_load(nir_builder *b, const struct lower_ctx *lc, unsigned ncomp, unsigned t,
                             nir_def *addr, unsigned align) {
    if (lc->ubo)
        return nir_load_ubo(b, ncomp, 32, nir_imm_int(b, (int)(lc->tex_mem_base + t)), addr,
                            .align_mul = align, .align_offset = 0, .range_base = 0, .range = ~0u);
    return nir_load_ssbo(b, ncomp, 32, nir_imm_int(b, MFCS_TEX_SSBO_BASE + (int)t), addr, .align_mul = align,
                         .align_offset = 0);
}

static nir_def *param(nir_builder *b, unsigned byte_off, unsigned ncomp) {
    return nir_load_ubo(b, ncomp, 32, nir_imm_int(b, MFCS_PARAM_UBO), nir_imm_int(b, (int)byte_off),
                        .align_mul = 16, .align_offset = byte_off % 16, .range_base = 0, .range = ~0u);
}

static const struct fmt_desc *slot_fmt(const struct lower_ctx *lc, unsigned t) {
    if (t >= MFCS_MAX_TEXTURES || !lc->tex_fmt[t]) return NULL;
    return &k_formats[lc->tex_fmt[t] - 1];
}

static nir_def *unorm8(nir_builder *b, nir_def *w, unsigned byte) {
    return nir_fmul_imm(b, nir_u2f32(b, nir_ubitfield_extract_imm(b, w, byte * 8, 8)), 1.0 / 255.0);
}

static bool def_is_const_zero(const nir_def *d) {
    if (!d || nir_def_instr(d)->type != nir_instr_type_load_const) return false;
    return nir_instr_as_load_const(nir_def_instr(d))->value[0].u32 == 0;
}

/* Per-mip-level parameters (width, height, pitch, rel_byte_off) for texture slot 't'.
 * Level 0 (or render-stage UBO path) reads the fixed PARAM_TEX slot with offset 0. */
/* Render stages' mip table: after the parameter slots, per table slot (rp_mip_slot) 16
 * entries of 16 bytes - levels 0..14 as kernels have them (width, height, pitch, offset from
 * level 0; levels past the texture's last repeat it) and in entry 15 the last level. Filled by
 * mfrp_draw for the slots a variant uses. */
#define RP_MIP_TABLE 768
#define RP_MIP_SLOT_BYTES 256
static unsigned rp_mip_slot(const struct lower_ctx *lc, unsigned t) {
    const unsigned slot = lc->mip_slot_base + t;
    *lc->mip_used |= 1u << slot;
    return RP_MIP_TABLE + slot * RP_MIP_SLOT_BYTES;
}

static nir_def *mip_param(nir_builder *b, const struct lower_ctx *lc, unsigned t, nir_def *lod) {
    if (lc->ubo && lc->mip_used && lod && !def_is_const_zero(lod) && t < MFCS_MAX_TEXTURES) {
        nir_def *cl = nir_umin(b, lod, nir_imm_int(b, MFCS_MAX_LEVELS - 1));
        nir_def *off = nir_iadd_imm(b, nir_ishl_imm(b, cl, 4), (int)rp_mip_slot(lc, t));
        return nir_load_ubo(b, 4, 32, nir_imm_int(b, MFCS_PARAM_UBO), off, .align_mul = 16, .align_offset = 0,
                            .range_base = 0, .range = ~0u);
    }
    if (lc->ubo || !lod || def_is_const_zero(lod)) {
        nir_def *p3 = param(b, PARAM_TEX + 16 * (lc->tex_param_base + t), 3);
        return nir_vec4(b, nir_channel(b, p3, 0), nir_channel(b, p3, 1), nir_channel(b, p3, 2),
                        nir_imm_int(b, 0));
    }
    nir_def *cl = nir_umin(b, lod, nir_imm_int(b, MFCS_MAX_LEVELS - 1));
    nir_def *off =
        nir_iadd_imm(b, nir_ishl_imm(b, cl, 4), (int)(CS_PARAM_TEX_MIP + t * MFCS_MAX_LEVELS * 16));
    return nir_load_ubo(b, 4, 32, nir_imm_int(b, MFCS_PARAM_UBO), off, .align_mul = 16, .align_offset = 0,
                        .range_base = 0, .range = ~0u);
}

/* One texel (integer coordinates already inside the texture) as vec4 float. */
static nir_def *fetch_at(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                         nir_def *x, nir_def *y, nir_def *w, nir_def *pitch, nir_def *base_off);

/* GBGR422 / BGRG422 texel (x, y) as Metal returns it (measured on Apple GPUs, r2/host/g422_probe):
 * (Cr, Y', Cb, 1), Y' of the pixel, chroma reconstructed linearly at chroma coordinate
 * (x + 0.5) / 2 - 0.5 clamped to the edge pairs: 3/4 of the pixel's pair + 1/4 of the left
 * (even x) or right (odd x) pair. No colour conversion (the shader does it). */
static nir_def *fetch_422(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                          nir_def *x, nir_def *y, nir_def *w, nir_def *pitch, nir_def *base_off) {
    nir_def *row = nir_imul(b, y, pitch);
    if (base_off && !def_is_const_zero(base_off)) row = nir_iadd(b, base_off, row);
    nir_def *pair = nir_ushr_imm(b, x, 1);
    nir_def *odd = nir_ieq_imm(b, nir_iand_imm(b, x, 1), 1);
    nir_def *last = nir_ushr_imm(b, nir_iadd_imm(b, w, -1), 1); /* last pair (w >= 1) */
    nir_def *npair = nir_bcsel(b, odd, nir_umin(b, nir_iadd_imm(b, pair, 1), last),
                               nir_bcsel(b, nir_ieq_imm(b, pair, 0), pair, nir_iadd_imm(b, pair, -1)));
    nir_def *w0 = tex_mem_load(b, lc, 1, t, nir_iadd(b, row, nir_ishl_imm(b, pair, 2)), 4);
    nir_def *w1 = tex_mem_load(b, lc, 1, t, nir_iadd(b, row, nir_ishl_imm(b, npair, 2)), 4);
    const bool g = f->id == F_GBGR422;
    const unsigned ycb = g ? 1 : 0, ycr = g ? 3 : 2, y0 = g ? 0 : 1, y1 = g ? 2 : 3;
    nir_def *yv = nir_bcsel(b, odd, unorm8(b, w0, y1), unorm8(b, w0, y0));
    nir_def *cb = nir_flrp(b, unorm8(b, w0, ycb), unorm8(b, w1, ycb), nir_imm_float(b, 0.25f));
    nir_def *cr = nir_flrp(b, unorm8(b, w0, ycr), unorm8(b, w1, ycr), nir_imm_float(b, 0.25f));
    return nir_vec4(b, cr, yv, cb, nir_imm_float(b, 1.0f));
}

/* What a shader gets as a texture's row pitch: for a stencil plane, how its UIF image is laid out
 * (height in UIF blocks, bit 31: XOR addressing). */
static uint32_t tex_row(const struct mfcs_texture *t, uint32_t level) {
    if (t->pixel_format != 261) return level ? t->level_pitch[level] : t->pitch;
    const uint32_t f = t->kind == MFCS_TEX_2D_MS ? 2 : 1;
    const uint32_t w = t->width >> level ? t->width >> level : 1,
                   h = t->height >> level ? t->height >> level : 1;
    struct mf_surface s;
    mf_surface_init_uif(&s, NULL, 0, w * f, h * f, MF_FORMAT_S8);
    return s.padded_height_ub | (s.tiling == MF_TILING_UIF_XOR ? 1u << 31 : 0);
}

/* Where byte (x, y) of a UIF image of bytes is (v3d_tiling.c v3d_get_uif_pixel_offset): columns four
 * 256-byte blocks wide, a block 16 x 16 pixels in four 8 x 8 tiles, every other column's rows swapped
 * in groups of 16 when the image uses XOR addressing. */
static nir_def *stencil_address(nir_builder *b, nir_def *x, nir_def *y, nir_def *layout) {
    nir_def *bx = nir_ushr_imm(b, x, 4), *by = nir_ushr_imm(b, y, 4), *column = nir_ushr_imm(b, bx, 2);
    nir_def *flip = nir_iand(b, nir_ushr_imm(b, layout, 31), column); /* bit 0 */
    by = nir_ixor(b, by, nir_ishl_imm(b, nir_iand_imm(b, flip, 1), 4));
    nir_def *rows = nir_iand_imm(b, layout, 0x7fffffff);
    nir_def *block =
        nir_iadd(b, nir_ishl_imm(b, nir_iadd(b, nir_imul(b, column, rows), by), 2), nir_iand_imm(b, bx, 3));
    nir_def *tile =
        nir_ior(b, nir_ishl_imm(b, nir_iand_imm(b, y, 8), 4), nir_ishl_imm(b, nir_iand_imm(b, x, 8), 3));
    nir_def *pixel = nir_ior(b, nir_ishl_imm(b, nir_iand_imm(b, y, 7), 3), nir_iand_imm(b, x, 7));
    return nir_ior(b, nir_ishl_imm(b, block, 8), nir_ior(b, tile, pixel));
}

/* RGB10_420_2P texel (x, y) as Metal returns it (adopted from Pectin MIT commit e4f069e2):
 * (Cr, Y', Cb, 1), upper 10 bits of each 16, chroma linear at ((x, y) + 0.5) / 2 - 0.5 clamped. */
static nir_def *fetch_x420(nir_builder *b, const struct lower_ctx *lc, unsigned t, nir_def *x, nir_def *y,
                           nir_def *pitch) {
    nir_def *addr = nir_iadd(b, nir_imul(b, y, pitch), nir_ishl_imm(b, x, 1));
    nir_def *luma = nir_ushr(b, tex_mem_load(b, lc, 1, t, nir_iand_imm(b, addr, ~3), 4),
                             nir_ishl_imm(b, nir_iand_imm(b, addr, 2), 3));
    nir_def *plane = mip_param(b, lc, t, nir_imm_int(b, 1));
    nir_def *at[2][2]; /* column, row: sample over the pixel and its neighbour on the pixel's side */
    for (int i = 0; i < 2; i++) {
        nir_def *p = i ? y : x, *c = nir_ushr_imm(b, p, 1);
        nir_def *next = nir_iadd(b, c, nir_iadd_imm(b, nir_ishl_imm(b, nir_iand_imm(b, p, 1), 1), -1));
        nir_def *last = nir_iadd_imm(b, nir_channel(b, plane, i), -1);
        at[i][0] = nir_imin(b, c, last);
        at[i][1] = nir_imax(b, nir_imin(b, next, last), nir_imm_int(b, 0));
    }
    nir_def *sum[2] = {nir_imm_int(b, 0), nir_imm_int(b, 0)};
    for (int j = 0; j < 2; j++) {
        nir_def *row = nir_iadd(b, nir_channel(b, plane, 3), nir_imul(b, at[1][j], nir_channel(b, plane, 2)));
        for (int i = 0; i < 2; i++) {
            nir_def *w = tex_mem_load(b, lc, 1, t, nir_iadd(b, row, nir_ishl_imm(b, at[0][i], 2)), 4);
            for (int k = 0; k < 2; k++)
                sum[k] = nir_iadd(b, sum[k],
                                  nir_imul_imm(b, nir_ubitfield_extract_imm(b, w, 16 * k + 6, 10),
                                               (i ? 1 : 3) * (j ? 1 : 3)));
        }
    }
    return nir_vec4(b, nir_fmul_imm(b, nir_u2f32(b, sum[1]), 1.0 / (16 * 1023)),
                    nir_fmul_imm(b, nir_u2f32(b, nir_ubitfield_extract_imm(b, luma, 6, 10)), 1.0 / 1023),
                    nir_fmul_imm(b, nir_u2f32(b, sum[0]), 1.0 / (16 * 1023)), nir_imm_float(b, 1.0f));
}

static nir_def *fetch_at(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                         nir_def *x, nir_def *y, nir_def *w_tex, nir_def *pitch, nir_def *base_off) {
    if (f->id == F_X420) return fetch_x420(b, lc, t, x, y, pitch);
    if (fmt_is_subsampled(f)) return fetch_422(b, lc, f, t, x, y, w_tex, pitch, base_off);
    nir_def *addr = f->id == F_STENCIL ? stencil_address(b, x, y, pitch)
                                       : nir_iadd(b, nir_imul(b, y, pitch), nir_imul_imm(b, x, f->bpp));
    if (base_off && !def_is_const_zero(base_off)) addr = nir_iadd(b, base_off, addr);
    nir_def *zero = nir_imm_float(b, 0.0f), *one = nir_imm_float(b, 1.0f);
    nir_def *w = NULL, *v2 = NULL, *v4 = NULL;
    if (f->bpp <= 4) {
        nir_def *aligned = f->bpp == 4 ? addr : nir_iand_imm(b, addr, ~3);
        w = tex_mem_load(b, lc, 1, t, aligned, 4);
        if (f->bpp < 4) w = nir_ushr(b, w, nir_imul_imm(b, nir_iand_imm(b, addr, 3), 8));
    } else if (f->bpp == 8) {
        v2 = tex_mem_load(b, lc, 2, t, addr, 8);
    } else {
        v4 = tex_mem_load(b, lc, 4, t, addr, 16);
    }
    nir_def *r;
    switch (f->id) {
    case F_RGBA8:
        r = nir_unpack_unorm_4x8(b, w);
        break;
    case F_BGRA8: {
        nir_def *c = nir_unpack_unorm_4x8(b, w);
        r = nir_vec4(b, nir_channel(b, c, 2), nir_channel(b, c, 1), nir_channel(b, c, 0),
                     nir_channel(b, c, 3));
        break;
    }
    case F_R8:
        r = nir_vec4(b, unorm8(b, w, 0), zero, zero, one);
        break;
    case F_A8:
        r = nir_vec4(b, zero, zero, zero, unorm8(b, w, 0));
        break;
    case F_RG8:
        r = nir_vec4(b, unorm8(b, w, 0), unorm8(b, w, 1), zero, one);
        break;
    case F_RGBA16F: {
        nir_def *lo = nir_unpack_half_2x16(b, nir_channel(b, v2, 0));
        nir_def *hi = nir_unpack_half_2x16(b, nir_channel(b, v2, 1));
        r = nir_vec4(b, nir_channel(b, lo, 0), nir_channel(b, lo, 1), nir_channel(b, hi, 0),
                     nir_channel(b, hi, 1));
        break;
    }
    case F_RG16UI:
        r = nir_vec4(b, nir_iand_imm(b, w, 65535), nir_ushr_imm(b, w, 16), nir_imm_int(b, 0),
                     nir_imm_int(b, 1));
        break;
    case F_R32UI:
        r = nir_vec4(b, w, nir_imm_int(b, 0), nir_imm_int(b, 0), nir_imm_int(b, 1));
        break;
    case F_INT: {
        nir_def *c[4] = {nir_imm_int(b, 0), nir_imm_int(b, 0), nir_imm_int(b, 0), nir_imm_int(b, 1)};
        for (unsigned i = 0; i < f->nc; i++) {
            nir_def *word = v4   ? nir_channel(b, v4, i * f->bits / 32)
                            : v2 ? nir_channel(b, v2, i * f->bits / 32)
                                 : w;
            const unsigned at = i * f->bits % 32;
            c[i] = f->bits == 32 ? word
                   : f->sgn      ? nir_ibitfield_extract(b, word, nir_imm_int(b, at), nir_imm_int(b, f->bits))
                                 : nir_ubitfield_extract_imm(b, word, at, f->bits);
        }
        r = nir_vec(b, c, 4);
        break;
    }
    case F_RG16F: {
        nir_def *c = nir_unpack_half_2x16(b, w);
        r = nir_vec4(b, nir_channel(b, c, 0), nir_channel(b, c, 1), zero, one);
        break;
    }
    case F_R16F:
        r = nir_vec4(b, nir_channel(b, nir_unpack_half_2x16(b, w), 0), zero, zero, one);
        break;
    case F_RGBA32F:
        r = v4;
        break;
    case F_RG32F:
        r = nir_vec4(b, nir_channel(b, v2, 0), nir_channel(b, v2, 1), zero, one);
        break;
    case F_R32F:
        r = nir_vec4(b, w, zero, zero, one);
        break;
    case F_RGBA16UN: {
        nir_def *lo = nir_unpack_unorm_2x16(b, nir_channel(b, v2, 0));
        nir_def *hi = nir_unpack_unorm_2x16(b, nir_channel(b, v2, 1));
        r = nir_vec4(b, nir_channel(b, lo, 0), nir_channel(b, lo, 1), nir_channel(b, hi, 0),
                     nir_channel(b, hi, 1));
        break;
    }
    case F_RG16UN: {
        nir_def *c = nir_unpack_unorm_2x16(b, w);
        r = nir_vec4(b, nir_channel(b, c, 0), nir_channel(b, c, 1), zero, one);
        break;
    }
    case F_R16UN:
        r = nir_vec4(b, nir_channel(b, nir_unpack_unorm_2x16(b, w), 0), zero, zero, one);
        break;
    case F_D32F: /* depth textures read as (d, d, d, 1) (Apple GPUs; depth2d takes d) */
        r = nir_vec4(b, w, w, w, one);
        break;
    case F_D16: {
        nir_def *d = nir_channel(b, nir_unpack_unorm_2x16(b, w), 0);
        r = nir_vec4(b, d, d, d, one);
        break;
    }
    case F_RGB10A2: {
        nir_def *c[4];
        for (unsigned i = 0; i < 3; i++)
            c[f->mtl == 94 ? 2 - i : i] =
                nir_fmul_imm(b, nir_u2f32(b, nir_ubitfield_extract_imm(b, w, i * 10, 10)), 1.0 / 1023.0);
        c[3] = nir_fmul_imm(b, nir_u2f32(b, nir_ubitfield_extract_imm(b, w, 30, 2)), 1.0 / 3.0);
        r = nir_vec(b, c, 4);
        break;
    }
    case F_RG11B10F: {
        /* halves without a sign and with fewer mantissa bits */
        nir_def *half[3] = {nir_ishl_imm(b, nir_iand_imm(b, w, 0x7ff), 4),
                            nir_iand_imm(b, nir_ushr_imm(b, w, 7), 0x7ff0),
                            nir_iand_imm(b, nir_ushr_imm(b, w, 17), 0x7fe0)};
        nir_def *c[4] = {NULL, NULL, NULL, one};
        for (unsigned i = 0; i < 3; i++)
            c[i] = nir_channel(b, nir_unpack_half_2x16(b, half[i]), 0);
        r = nir_vec(b, c, 4);
        break;
    }
    case F_RGB9E5: { /* mantissa / 2^9 * 2^(exponent - 15) */
        nir_def *scale = nir_ishl_imm(b, nir_iadd_imm(b, nir_ushr_imm(b, w, 27), 127 - 15 - 9), 23);
        nir_def *c[4] = {NULL, NULL, NULL, one};
        for (unsigned i = 0; i < 3; i++)
            c[i] = nir_fmul(b, nir_u2f32(b, nir_ubitfield_extract_imm(b, w, i * 9, 9)), scale);
        r = nir_vec(b, c, 4);
        break;
    }
    case F_SNORM: { /* the least value is -1 too */
        nir_def *c[4] = {zero, zero, zero, one};
        for (unsigned i = 0; i < f->nc; i++) {
            nir_def *word = v2 ? nir_channel(b, v2, i * f->bits / 32) : w;
            nir_def *v =
                nir_ibitfield_extract(b, word, nir_imm_int(b, i * f->bits % 32), nir_imm_int(b, f->bits));
            c[i] = nir_fmax(b, nir_fmul_imm(b, nir_i2f32(b, v), 1.0 / ((1 << (f->bits - 1)) - 1)),
                            nir_imm_float(b, -1.0f));
        }
        r = nir_vec(b, c, 4);
        break;
    }
    case F_STENCIL:
        r = nir_vec4(b, nir_iand_imm(b, w, 0xff), zero, zero, nir_imm_int(b, 1));
        break;
    case F_RGB10A2UI: {
        nir_def *c[4];
        for (unsigned i = 0; i < 4; i++)
            c[i] = nir_ubitfield_extract_imm(b, w, i * 10, i < 3 ? 10 : 2);
        r = nir_vec(b, c, 4);
        break;
    }
    default:
        r = nir_imm_vec4(b, 0, 0, 0, 0);
        break;
    }
    if (f->srgb) {
        nir_def *rgb = nir_format_srgb_to_linear(b, nir_trim_vector(b, r, 3));
        r = nir_vec4(b, nir_channel(b, rgb, 0), nir_channel(b, rgb, 1), nir_channel(b, rgb, 2),
                     nir_channel(b, r, 3));
    }
    return r;
}

/* Integer texel coordinate under an address mode: the coordinate to read
 * (always inside 0..n-1) and whether the texel is inside (else border). */
static nir_def *address(nir_builder *b, nir_def *i, nir_def *n, unsigned mode, nir_def **inside) {
    nir_def *nm1 = nir_iadd_imm(b, n, -1);
    *inside = nir_imm_true(b);
    switch (mode) {
    case MFCS_ADDR_REPEAT: {
        nir_def *r = nir_irem(b, i, n);
        return nir_bcsel(b, nir_ilt_imm(b, r, 0), nir_iadd(b, r, n), r);
    }
    case MFCS_ADDR_MIRROR_REPEAT: {
        nir_def *n2 = nir_ishl_imm(b, n, 1);
        nir_def *r = nir_irem(b, i, n2);
        r = nir_bcsel(b, nir_ilt_imm(b, r, 0), nir_iadd(b, r, n2), r);
        return nir_bcsel(b, nir_ige(b, r, n), nir_isub(b, nir_iadd_imm(b, n2, -1), r), r);
    }
    case MFCS_ADDR_MIRROR_CLAMP_EDGE:
        i = nir_bcsel(b, nir_ilt_imm(b, i, 0), nir_isub(b, nir_imm_int(b, -1), i), i);
        return nir_imin(b, nir_imax(b, i, nir_imm_int(b, 0)), nm1);
    case MFCS_ADDR_CLAMP_ZERO:
    case MFCS_ADDR_CLAMP_BORDER:
        *inside = nir_iand(b, nir_ige_imm(b, i, 0), nir_ilt(b, i, n));
        return nir_imin(b, nir_imax(b, i, nir_imm_int(b, 0)), nm1);
    default: /* clamp to edge */
        return nir_imin(b, nir_imax(b, i, nir_imm_int(b, 0)), nm1);
    }
}

static nir_def *border_color(nir_builder *b, const struct fmt_desc *f, const struct sampler_key *s) {
    if (fmt_is_int(f)) {
        const bool bc = s->addr_s == MFCS_ADDR_CLAMP_BORDER || s->addr_t == MFCS_ADDR_CLAMP_BORDER;
        const int rgb = bc && s->border == MFCS_BORDER_OPAQUE_WHITE;
        return nir_imm_ivec4(b, rgb, rgb, rgb,
                             rgb || (bc && s->border == MFCS_BORDER_OPAQUE_BLACK) || !f->has_alpha);
    }
    if (s->addr_s == MFCS_ADDR_CLAMP_BORDER || s->addr_t == MFCS_ADDR_CLAMP_BORDER) {
        if (s->border == MFCS_BORDER_OPAQUE_WHITE) return nir_imm_vec4(b, 1, 1, 1, 1);
        if (s->border == MFCS_BORDER_OPAQUE_BLACK) return nir_imm_vec4(b, 0, 0, 0, 1);
    }
    /* transparent black; formats without alpha read alpha 1 (Metal) */
    return nir_imm_vec4(b, 0, 0, 0, f->has_alpha ? 0.0f : 1.0f);
}

/* sample_compare: 1.0 where "reference <func> texel" holds, else 0.0 (in every channel's place;
 * the instruction returns the first) */
static nir_def *tex_compare(nir_builder *b, const struct lower_ctx *lc, nir_def *v) {
    if (!lc->cmp_ref) return v;
    nir_def *r = lc->cmp_ref, *d = nir_channel(b, v, 0), *c;
    switch (lc->cmp_func) {
    case 1:
        c = nir_flt(b, r, d);
        break;
    case 2:
        c = nir_feq(b, r, d);
        break;
    case 3:
        c = nir_fge(b, d, r);
        break;
    case 4:
        c = nir_flt(b, d, r);
        break;
    case 5:
        c = nir_fneu(b, r, d);
        break;
    case 6:
        c = nir_fge(b, r, d);
        break;
    case 7:
        c = nir_imm_true(b);
        break;
    default:
        c = nir_imm_false(b);
        break;
    }
    nir_def *one = nir_b2f32(b, c);
    return nir_vec4(b, one, one, one, nir_imm_float(b, 1.0f));
}

/* Images of texture slot 't': at level 0 (params) and at level 'lod' (a 3D texture halves its
 * depth per level, arrays and cubes keep their count). Render stages: from the mip table. */
static nir_def *tex_layers(nir_builder *b, const struct lower_ctx *lc, unsigned t, bool is_3d, nir_def *lod) {
    nir_def *n = lc->ubo ? nir_channel(b, param(b, PARAM_TEX + 16 * (lc->tex_param_base + t), 4), 3)
                         : param(b, CS_PARAM_TEX_LAYERS + 16 * t, 1);
    n = nir_umax(b, n, nir_imm_int(b, 1));
    if (is_3d && lod && lc->ubo && lc->mip_used && !def_is_const_zero(lod) && t < MFCS_MAX_TEXTURES) {
        nir_def *maxl = param(b, rp_mip_slot(lc, t) + 15 * 16, 1);
        nir_def *cl = nir_umin(b, nir_umin(b, lod, maxl), nir_imm_int(b, MFCS_MAX_LEVELS - 1));
        n = nir_umax(b, nir_ushr(b, n, cl), nir_imm_int(b, 1));
    } else if (is_3d && lod && !lc->ubo && !def_is_const_zero(lod)) {
        /* the level mip_param reads: lod clamped to the texture's last level */
        nir_def *maxl = nir_channel(b, param(b, PARAM_TEX + 16 * t, 4), 3);
        nir_def *cl = nir_umin(b, nir_umin(b, lod, maxl), nir_imm_int(b, MFCS_MAX_LEVELS - 1));
        n = nir_umax(b, nir_ushr(b, n, cl), nir_imm_int(b, 1));
    }
    return n;
}

/* byte offset of image 'layer' of a level (h rows of 'pitch' bytes each) */
static nir_def *layer_off(nir_builder *b, nir_def *base_off, nir_def *layer, nir_def *h, nir_def *pitch) {
    if (!layer) return base_off;
    return nir_iadd(b, base_off, nir_imul(b, layer, nir_imul(b, h, pitch)));
}

static nir_def *texel_at(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                         const struct sampler_key *s, nir_def *ix, nir_def *iy, nir_def *w, nir_def *h,
                         nir_def *pitch, nir_def *base_off) {
    nir_def *in_x, *in_y;
    /* Apple GPUs clamp the 4:2:2 formats to the edge under clamp_to_zero / clamp_to_border
    * (measured: r2/host/g422_oracle) */
    const unsigned as =
        fmt_is_subsampled(f) && (s->addr_s == MFCS_ADDR_CLAMP_ZERO || s->addr_s == MFCS_ADDR_CLAMP_BORDER)
            ? MFCS_ADDR_CLAMP_EDGE
            : s->addr_s;
    const unsigned at =
        fmt_is_subsampled(f) && (s->addr_t == MFCS_ADDR_CLAMP_ZERO || s->addr_t == MFCS_ADDR_CLAMP_BORDER)
            ? MFCS_ADDR_CLAMP_EDGE
            : s->addr_t;
    nir_def *x = address(b, ix, w, as, &in_x);
    nir_def *y = address(b, iy, h, at, &in_y);
    nir_def *v = fetch_at(b, lc, f, t, x, y, w, pitch, base_off);
    return tex_compare(b, lc, nir_bcsel(b, nir_iand(b, in_x, in_y), v, border_color(b, f, s)));
}

static nir_def *sample_level(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                             const struct sampler_key *s, nir_def *coord, bool is_1d, bool linear,
                             nir_def *lod_i, nir_def *off, nir_def *layer) {
    nir_def *mp = mip_param(b, lc, t, lod_i);
    nir_def *w = nir_channel(b, mp, 0), *h = is_1d ? nir_imm_int(b, 1) : nir_channel(b, mp, 1);
    nir_def *pitch = nir_channel(b, mp, 2), *base_off = nir_channel(b, mp, 3);
    base_off = layer_off(b, base_off, layer, nir_channel(b, mp, 1), pitch);
    nir_def *u = nir_channel(b, coord, 0);
    nir_def *v = is_1d ? nir_imm_float(b, 0.5f) : nir_channel(b, coord, 1);
    if (s->normalized) {
        u = nir_fmul(b, u, nir_u2f32(b, w));
        if (!is_1d) v = nir_fmul(b, v, nir_u2f32(b, h));
    }
    if (off) {
        /* Metal's sample(s, coord, offset): an integer texel offset, applied in texels of the level
       * that is read, before filtering and address modes */
        u = nir_fadd(b, u, nir_i2f32(b, nir_channel(b, off, 0)));
        if (!is_1d && off->num_components > 1) v = nir_fadd(b, v, nir_i2f32(b, nir_channel(b, off, 1)));
    }
    /* keep the float->int conversion defined for huge or NaN coordinates */
    u = nir_fmin(b, nir_fmax(b, u, nir_imm_float(b, -1e7f)), nir_imm_float(b, 1e7f));
    v = nir_fmin(b, nir_fmax(b, v, nir_imm_float(b, -1e7f)), nir_imm_float(b, 1e7f));
    if (!linear)
        return texel_at(b, lc, f, t, s, nir_f2i32(b, nir_ffloor(b, u)), nir_f2i32(b, nir_ffloor(b, v)), w, h,
                        pitch, base_off);
    u = nir_fadd_imm(b, u, -0.5);
    v = nir_fadd_imm(b, v, -0.5);
    nir_def *fu = nir_ffloor(b, u), *fv = nir_ffloor(b, v);
    nir_def *au = nir_fsub(b, u, fu), *av = nir_fsub(b, v, fv);
    nir_def *x0 = nir_f2i32(b, fu), *y0 = nir_f2i32(b, fv);
    nir_def *x1 = nir_iadd_imm(b, x0, 1), *y1 = nir_iadd_imm(b, y0, 1);
    if (is_1d) {
        nir_def *t0 = texel_at(b, lc, f, t, s, x0, nir_imm_int(b, 0), w, h, pitch, base_off);
        nir_def *t1 = texel_at(b, lc, f, t, s, x1, nir_imm_int(b, 0), w, h, pitch, base_off);
        return nir_flrp(b, t0, t1, au);
    }
    nir_def *t00 = texel_at(b, lc, f, t, s, x0, y0, w, h, pitch, base_off);
    nir_def *t10 = texel_at(b, lc, f, t, s, x1, y0, w, h, pitch, base_off);
    nir_def *t01 = texel_at(b, lc, f, t, s, x0, y1, w, h, pitch, base_off);
    nir_def *t11 = texel_at(b, lc, f, t, s, x1, y1, w, h, pitch, base_off);
    return nir_flrp(b, nir_flrp(b, t00, t10, au), nir_flrp(b, t01, t11, au), av);
}

/* 3D: the two images around r = coord.z * depth (nearest: the one it falls in) under the sampler's
 * r address mode, each filtered in x and y like a 2D level; outside under clamp to zero / border:
 * the border colour */
static nir_def *sample_3d(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                          const struct sampler_key *s, nir_def *coord, bool linear, nir_def *lod_i,
                          nir_def *off) {
    nir_def *d = tex_layers(b, lc, t, true, lod_i);
    struct sampler_key sr = *s; /* outside in r: the border colour of r's address mode */
    if (s->addr_r == MFCS_ADDR_CLAMP_BORDER) sr.addr_s = MFCS_ADDR_CLAMP_BORDER;
    nir_def *r = nir_fmul(b, nir_channel(b, coord, 2), nir_u2f32(b, d));
    if (off && off->num_components > 2) r = nir_fadd(b, r, nir_i2f32(b, nir_channel(b, off, 2)));
    r = nir_fmin(b, nir_fmax(b, r, nir_imm_float(b, -1e7f)), nir_imm_float(b, 1e7f));
    nir_def *in0, *in1;
    if (!linear) {
        nir_def *z = address(b, nir_f2i32(b, nir_ffloor(b, r)), d, s->addr_r, &in0);
        return nir_bcsel(b, in0, sample_level(b, lc, f, t, s, coord, false, false, lod_i, off, z),
                         tex_compare(b, lc, border_color(b, f, &sr)));
    }
    r = nir_fadd_imm(b, r, -0.5);
    nir_def *fr = nir_ffloor(b, r), *a = nir_fsub(b, r, fr);
    nir_def *z0i = nir_f2i32(b, fr);
    nir_def *z0 = address(b, z0i, d, s->addr_r, &in0),
            *z1 = address(b, nir_iadd_imm(b, z0i, 1), d, s->addr_r, &in1);
    nir_def *bc = tex_compare(b, lc, border_color(b, f, &sr));
    nir_def *v0 = nir_bcsel(b, in0, sample_level(b, lc, f, t, s, coord, false, true, lod_i, off, z0), bc);
    nir_def *v1 = nir_bcsel(b, in1, sample_level(b, lc, f, t, s, coord, false, true, lod_i, off, z1), bc);
    return nir_flrp(b, v0, v1, a);
}

/* Cube face of direction r (Apple GPUs, measured: tests/mfcs/tex_capture.m): the major axis,
 * X before Y before Z on ties, and the face's (s, t) in [0, 1] - the OpenGL / D3D face table
 * with t down. */
static void cube_face(nir_builder *b, nir_def *x, nir_def *y, nir_def *z, nir_def **face, nir_def **s,
                      nir_def **t) {
    nir_def *ax = nir_fabs(b, x), *ay = nir_fabs(b, y), *az = nir_fabs(b, z);
    nir_def *xm = nir_iand(b, nir_fge(b, ax, ay), nir_fge(b, ax, az));
    nir_def *ym = nir_iand(b, nir_inot(b, xm), nir_fge(b, ay, az));
    nir_def *px = nir_fge_imm(b, x, 0.0), *py = nir_fge_imm(b, y, 0.0), *pz = nir_fge_imm(b, z, 0.0);
    *face = nir_bcsel(b, xm, nir_bcsel(b, px, nir_imm_int(b, 0), nir_imm_int(b, 1)),
                      nir_bcsel(b, ym, nir_bcsel(b, py, nir_imm_int(b, 2), nir_imm_int(b, 3)),
                                nir_bcsel(b, pz, nir_imm_int(b, 4), nir_imm_int(b, 5))));
    nir_def *sc = nir_bcsel(b, xm, nir_bcsel(b, px, nir_fneg(b, z), z),
                            nir_bcsel(b, ym, x, nir_bcsel(b, pz, x, nir_fneg(b, x))));
    nir_def *tc = nir_bcsel(b, xm, nir_fneg(b, y),
                            nir_bcsel(b, ym, nir_bcsel(b, py, z, nir_fneg(b, z)), nir_fneg(b, y)));
    nir_def *ma = nir_bcsel(b, xm, ax, nir_bcsel(b, ym, ay, az));
    ma = nir_fmax(b, ma, nir_imm_float(b, 1e-30f));
    *s = nir_fmul_imm(b, nir_fadd_imm(b, nir_fdiv(b, sc, ma), 1.0), 0.5);
    *t = nir_fmul_imm(b, nir_fadd_imm(b, nir_fdiv(b, tc, ma), 1.0), 0.5);
}

/* texel (x, y), both inside, of face 'face' at a level */
static nir_def *cube_fetch(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                           nir_def *face, nir_def *x, nir_def *y, nir_def *n, nir_def *pitch,
                           nir_def *base_off) {
    return tex_compare(b, lc, fetch_at(b, lc, f, t, x, y, n, pitch, layer_off(b, base_off, face, n, pitch)));
}

/* Texel (x, y) of face 'face' where x or y may be one texel off the face (bilinear taps): Apple
 * GPUs filter across cube edges (seamless). A tap off one edge reads the texel of the adjacent
 * face its centre's direction falls in; a tap off a corner reads the corner texel of the X face
 * among the three faces there (measured, tests/mfcs/tex_capture.m; 2r: so for 16-bit float and
 * depth formats - 8-bit formats average the three corner texels, cube_tap) */
static nir_def *cube_tap_x(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                           nir_def *face, nir_def *x, nir_def *y, nir_def *n, nir_def *pitch,
                           nir_def *base_off) {
    nir_def *nm1 = nir_iadd_imm(b, n, -1), *zero = nir_imm_int(b, 0);
    nir_def *inx = nir_iand(b, nir_ige_imm(b, x, 0), nir_ilt(b, x, n));
    nir_def *iny = nir_iand(b, nir_ige_imm(b, y, 0), nir_ilt(b, y, n));
    nir_def *cx = nir_imin(b, nir_imax(b, x, zero), nm1), *cy = nir_imin(b, nir_imax(b, y, zero), nm1);
    nir_def *corner = nir_iand(b, nir_inot(b, inx), nir_inot(b, iny));
    nir_def *own = nir_ior(b, nir_iand(b, inx, iny), nir_iand(b, corner, nir_ult_imm(b, face, 2)));
    /* off an edge (a corner of a Y or Z face: across its x edge, onto the X face) */
    nir_def *ry = nir_bcsel(b, corner, cy, y);
    nir_def *fn = nir_u2f32(b, n);
    nir_def *sc =
        nir_fadd_imm(b, nir_fdiv(b, nir_fmul_imm(b, nir_fadd_imm(b, nir_i2f32(b, x), 0.5), 2.0), fn), -1.0);
    nir_def *tc =
        nir_fadd_imm(b, nir_fdiv(b, nir_fmul_imm(b, nir_fadd_imm(b, nir_i2f32(b, ry), 0.5), 2.0), fn), -1.0);
    nir_def *one = nir_imm_float(b, 1.0f), *mone = nir_imm_float(b, -1.0f);
    nir_def *nsc = nir_fneg(b, sc), *ntc = nir_fneg(b, tc);
    /* the face table inverted: direction of face coordinates (sc, tc) */
    nir_def *dx = nir_bcsel(
        b, nir_ieq_imm(b, face, 0), one,
        nir_bcsel(b, nir_ieq_imm(b, face, 1), mone, nir_bcsel(b, nir_ieq_imm(b, face, 5), nsc, sc)));
    nir_def *dy =
        nir_bcsel(b, nir_ieq_imm(b, face, 2), one, nir_bcsel(b, nir_ieq_imm(b, face, 3), mone, ntc));
    nir_def *dz =
        nir_bcsel(b, nir_ieq_imm(b, face, 0), nsc,
                  nir_bcsel(b, nir_ieq_imm(b, face, 1), sc,
                            nir_bcsel(b, nir_ieq_imm(b, face, 2), tc,
                                      nir_bcsel(b, nir_ieq_imm(b, face, 3), ntc,
                                                nir_bcsel(b, nir_ieq_imm(b, face, 4), one, mone)))));
    nir_def *f2, *s2, *t2;
    cube_face(b, dx, dy, dz, &f2, &s2, &t2);
    nir_def *x2 = nir_imin(b, nir_imax(b, nir_f2i32(b, nir_ffloor(b, nir_fmul(b, s2, fn))), zero), nm1);
    nir_def *y2 = nir_imin(b, nir_imax(b, nir_f2i32(b, nir_ffloor(b, nir_fmul(b, t2, fn))), zero), nm1);
    return nir_bcsel(b, own, cube_fetch(b, lc, f, t, face, cx, cy, n, pitch, base_off),
                     cube_fetch(b, lc, f, t, f2, x2, y2, n, pitch, base_off));
}

/* 8-bit unorm formats: Apple GPUs make a tap off a cube corner the mean of the three texels at
 * that corner (the face's corner texel and its neighbours across the two edges); 16-bit float
 * and depth formats read the X face's (measured with tt_capture: RGBA8 samples 0 of 1280
 * pixels off by more than 2.5/255 this way, 30 the other way; RGBA16F 0 the X-face way) */
static bool cube_corner_mean(const struct fmt_desc *f) {
    return f->id == F_RGBA8 || f->id == F_BGRA8 || f->id == F_R8 || f->id == F_RG8 || f->id == F_A8;
}

static nir_def *cube_tap(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                         nir_def *face, nir_def *x, nir_def *y, nir_def *n, nir_def *pitch,
                         nir_def *base_off) {
    if (!cube_corner_mean(f)) return cube_tap_x(b, lc, f, t, face, x, y, n, pitch, base_off);
    nir_def *nm1 = nir_iadd_imm(b, n, -1), *zero = nir_imm_int(b, 0);
    nir_def *inx = nir_iand(b, nir_ige_imm(b, x, 0), nir_ilt(b, x, n));
    nir_def *iny = nir_iand(b, nir_ige_imm(b, y, 0), nir_ilt(b, y, n));
    nir_def *corner = nir_iand(b, nir_inot(b, inx), nir_inot(b, iny));
    nir_def *cx = nir_imin(b, nir_imax(b, x, zero), nm1), *cy = nir_imin(b, nir_imax(b, y, zero), nm1);
    nir_def *v = cube_tap_x(b, lc, f, t, face, x, y, n, pitch, base_off);
    nir_def *m = nir_fadd(b, cube_fetch(b, lc, f, t, face, cx, cy, n, pitch, base_off),
                          nir_fadd(b, cube_tap_x(b, lc, f, t, face, x, cy, n, pitch, base_off),
                                   cube_tap_x(b, lc, f, t, face, cx, y, n, pitch, base_off)));
    return nir_bcsel(b, corner, nir_fmul_imm(b, m, 1.0 / 3.0), v);
}

/* Linear cube filtering and gathers place the taps at texel coordinates with 8 fractional bits
 * (Apple GPUs, measured with tt_capture: RGBA16F cube samples move from 2.4e-3 to 2e-4 of Apple's,
 * gathers near a texel centre pick Apple's four texels) */
static nir_def *cube_snap(nir_builder *b, nir_def *u) {
    return nir_fmul_imm(b, nir_fround_even(b, nir_fmul_imm(b, u, 256.0)), 1.0 / 256.0);
}

/* Cube texture sample at a level: nearest reads the texel the direction falls in, linear filters
 * the four around it across face edges. Address modes do not apply (as on Apple GPUs). */
static nir_def *sample_cube(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                            nir_def *coord, bool linear, nir_def *lod_i, nir_def *first) {
    nir_def *mp = mip_param(b, lc, t, lod_i);
    nir_def *n = nir_channel(b, mp, 0), *pitch = nir_channel(b, mp, 2);
    /* a cube array's cube: its six faces from image 'first' (6 * index) on */
    nir_def *base_off = layer_off(b, nir_channel(b, mp, 3), first, n, pitch);
    nir_def *face, *s, *tt;
    cube_face(b, nir_channel(b, coord, 0), nir_channel(b, coord, 1), nir_channel(b, coord, 2), &face, &s,
              &tt);
    nir_def *fn = nir_u2f32(b, n), *zero = nir_imm_int(b, 0), *nm1 = nir_iadd_imm(b, n, -1);
    nir_def *u = nir_fmul(b, s, fn), *v = nir_fmul(b, tt, fn);
    if (!linear) {
        nir_def *x = nir_imin(b, nir_imax(b, nir_f2i32(b, nir_ffloor(b, u)), zero), nm1);
        nir_def *y = nir_imin(b, nir_imax(b, nir_f2i32(b, nir_ffloor(b, v)), zero), nm1);
        return cube_fetch(b, lc, f, t, face, x, y, n, pitch, base_off);
    }
    u = cube_snap(b, nir_fadd_imm(b, u, -0.5));
    v = cube_snap(b, nir_fadd_imm(b, v, -0.5));
    nir_def *fu = nir_ffloor(b, u), *fv = nir_ffloor(b, v);
    nir_def *au = nir_fsub(b, u, fu), *av = nir_fsub(b, v, fv);
    nir_def *x0 = nir_f2i32(b, fu), *y0 = nir_f2i32(b, fv), *x1 = nir_iadd_imm(b, x0, 1),
            *y1 = nir_iadd_imm(b, y0, 1);
    nir_def *t00 = cube_tap(b, lc, f, t, face, x0, y0, n, pitch, base_off);
    nir_def *t10 = cube_tap(b, lc, f, t, face, x1, y0, n, pitch, base_off);
    nir_def *t01 = cube_tap(b, lc, f, t, face, x0, y1, n, pitch, base_off);
    nir_def *t11 = cube_tap(b, lc, f, t, face, x1, y1, n, pitch, base_off);
    return nir_flrp(b, nir_flrp(b, t00, t10, au), nir_flrp(b, t01, t11, au), av);
}

/* Array index of a sample: the coordinate's last component, clamped to the images there are
 * (Apple GPUs clamp; measured) */
static nir_def *sample_layer(nir_builder *b, const struct lower_ctx *lc, const nir_tex_instr *tex, unsigned t,
                             nir_def *coord) {
    if (!tex->is_array) return NULL;
    nir_def *l = nir_channel(b, coord, tex->coord_components - 1);
    l = nir_f2i32(b, nir_fround_even(b, nir_fmax(b, l, nir_imm_float(b, 0.0f))));
    return nir_umin(b, l, nir_iadd_imm(b, tex_layers(b, lc, t, false, NULL), -1));
}

/* First image of the cube a cube-array sample reads: 6 x the array index (the coordinate's fourth
 * component, rounded and clamped to the cubes there are, as for 2D arrays); NULL for a cube */
static nir_def *cube_first(nir_builder *b, const struct lower_ctx *lc, const nir_tex_instr *tex, unsigned t,
                           nir_def *coord) {
    if (!tex->is_array) return NULL;
    nir_def *l = nir_channel(b, coord, 3);
    l = nir_f2i32(b, nir_fround_even(b, nir_fmax(b, l, nir_imm_float(b, 0.0f))));
    nir_def *cubes = nir_umax(b, nir_udiv_imm(b, tex_layers(b, lc, t, false, NULL), 6), nir_imm_int(b, 1));
    return nir_imul_imm(b, nir_umin(b, l, nir_iadd_imm(b, cubes, -1)), 6);
}

/* gather from a cube (array): component 'comp' (or the comparison) of the four texels linear
 * filtering reads - across face edges as sample does (cube_tap) - in Apple's gather order
 * (x0, y1), (x1, y1), (x1, y0), (x0, y0) of the face the direction selects; level 0 */
static nir_def *gather_cube(nir_builder *b, const struct lower_ctx *lc, const nir_tex_instr *tex,
                            const struct fmt_desc *f, unsigned t, nir_def *coord) {
    nir_def *mp = mip_param(b, lc, t, NULL);
    nir_def *n = nir_channel(b, mp, 0), *pitch = nir_channel(b, mp, 2);
    nir_def *base_off = layer_off(b, nir_channel(b, mp, 3), cube_first(b, lc, tex, t, coord), n, pitch);
    nir_def *face, *s, *tt;
    cube_face(b, nir_channel(b, coord, 0), nir_channel(b, coord, 1), nir_channel(b, coord, 2), &face, &s,
              &tt);
    nir_def *fn = nir_u2f32(b, n);
    nir_def *u = cube_snap(b, nir_fadd_imm(b, nir_fmul(b, s, fn), -0.5));
    nir_def *v = cube_snap(b, nir_fadd_imm(b, nir_fmul(b, tt, fn), -0.5));
    nir_def *x0 = nir_f2i32(b, nir_ffloor(b, u)), *y0 = nir_f2i32(b, nir_ffloor(b, v));
    nir_def *x1 = nir_iadd_imm(b, x0, 1), *y1 = nir_iadd_imm(b, y0, 1);
    const unsigned c = lc->cmp_ref ? 0 : tex->component;
    nir_def *g[4] = {
        nir_channel(b, cube_tap(b, lc, f, t, face, x0, y1, n, pitch, base_off), c),
        nir_channel(b, cube_tap(b, lc, f, t, face, x1, y1, n, pitch, base_off), c),
        nir_channel(b, cube_tap(b, lc, f, t, face, x1, y0, n, pitch, base_off), c),
        nir_channel(b, cube_tap(b, lc, f, t, face, x0, y0, n, pitch, base_off), c),
    };
    return nir_vec(b, g, 4);
}

/* One level of any texture type: 1D / 2D (arrays: the image of the array index), 3D, cube (array) */
static nir_def *sample_any(nir_builder *b, const struct lower_ctx *lc, const nir_tex_instr *tex,
                           const struct fmt_desc *f, unsigned t, const struct sampler_key *s, nir_def *coord,
                           bool linear, nir_def *lod_i, nir_def *off) {
    if (tex->sampler_dim == GLSL_SAMPLER_DIM_3D) return sample_3d(b, lc, f, t, s, coord, linear, lod_i, off);
    if (tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE)
        return sample_cube(b, lc, f, t, coord, linear, lod_i, cube_first(b, lc, tex, t, coord));
    return sample_level(b, lc, f, t, s, coord, tex->sampler_dim == GLSL_SAMPLER_DIM_1D, linear, lod_i, off,
                        sample_layer(b, lc, tex, t, coord));
}

/* gather (2D and 2D arrays, level 0): component 'comp' (or the comparison) of the four texels
 * bilinear filtering would use, in the order (x0, y1), (x1, y1), (x1, y0), (x0, y0) (Apple GPUs,
 * measured) */
static nir_def *gather_2d(nir_builder *b, const struct lower_ctx *lc, const nir_tex_instr *tex,
                          const struct fmt_desc *f, unsigned t, const struct sampler_key *s, nir_def *coord,
                          nir_def *off) {
    nir_def *mp = mip_param(b, lc, t, NULL);
    nir_def *w = nir_channel(b, mp, 0), *h = nir_channel(b, mp, 1), *pitch = nir_channel(b, mp, 2);
    nir_def *base_off = layer_off(b, nir_channel(b, mp, 3), sample_layer(b, lc, tex, t, coord), h, pitch);
    nir_def *u = nir_channel(b, coord, 0), *v = nir_channel(b, coord, 1);
    if (s->normalized) {
        u = nir_fmul(b, u, nir_u2f32(b, w));
        v = nir_fmul(b, v, nir_u2f32(b, h));
    }
    if (off) {
        u = nir_fadd(b, u, nir_i2f32(b, nir_channel(b, off, 0)));
        v = nir_fadd(b, v, nir_i2f32(b, nir_channel(b, off, 1)));
    }
    u = nir_fmin(b, nir_fmax(b, nir_fadd_imm(b, u, -0.5), nir_imm_float(b, -1e7f)), nir_imm_float(b, 1e7f));
    v = nir_fmin(b, nir_fmax(b, nir_fadd_imm(b, v, -0.5), nir_imm_float(b, -1e7f)), nir_imm_float(b, 1e7f));
    nir_def *x0 = nir_f2i32(b, nir_ffloor(b, u)), *y0 = nir_f2i32(b, nir_ffloor(b, v));
    nir_def *x1 = nir_iadd_imm(b, x0, 1), *y1 = nir_iadd_imm(b, y0, 1);
    const unsigned c = lc->cmp_ref ? 0 : tex->component;
    nir_def *g[4] = {
        nir_channel(b, texel_at(b, lc, f, t, s, x0, y1, w, h, pitch, base_off), c),
        nir_channel(b, texel_at(b, lc, f, t, s, x1, y1, w, h, pitch, base_off), c),
        nir_channel(b, texel_at(b, lc, f, t, s, x1, y0, w, h, pitch, base_off), c),
        nir_channel(b, texel_at(b, lc, f, t, s, x0, y0, w, h, pitch, base_off), c),
    };
    return nir_vec(b, g, 4);
}

static void store_texel_at(nir_builder *b, const struct fmt_desc *f, nir_def *idx, nir_def *addr,
                           nir_def *val) {
    if (f->srgb) {
        nir_def *rgb = nir_format_linear_to_srgb(b, nir_fsat(b, nir_trim_vector(b, val, 3)));
        val = nir_vec4(b, nir_channel(b, rgb, 0), nir_channel(b, rgb, 1), nir_channel(b, rgb, 2),
                       nir_channel(b, val, 3));
    }
    nir_def *c[4] = {nir_channel(b, val, 0), nir_channel(b, val, 1), nir_channel(b, val, 2),
                     nir_channel(b, val, 3)};
    switch (f->id) {
    case F_RGBA8:
        nir_store_ssbo(b, nir_pack_unorm_4x8(b, val), idx, addr, .align_mul = 4, .write_mask = 1);
        break;
    case F_BGRA8:
        nir_store_ssbo(b, nir_pack_unorm_4x8(b, nir_vec4(b, c[2], c[1], c[0], c[3])), idx, addr,
                       .align_mul = 4, .write_mask = 1);
        break;
    case F_RGBA16F:
        nir_store_ssbo(
            b, nir_vec2(b, nir_pack_half_2x16_split(b, c[0], c[1]), nir_pack_half_2x16_split(b, c[2], c[3])),
            idx, addr, .align_mul = 8, .write_mask = 3);
        break;
    case F_RG16F:
        nir_store_ssbo(b, nir_pack_half_2x16_split(b, c[0], c[1]), idx, addr, .align_mul = 4,
                       .write_mask = 1);
        break;
    case F_R16F:
        nir_store_ssbo(b, nir_u2u16(b, nir_pack_half_2x16_split(b, c[0], nir_imm_float(b, 0))), idx, addr,
                       .align_mul = 2, .write_mask = 1);
        break;
    case F_RGBA32F:
        nir_store_ssbo(b, val, idx, addr, .align_mul = 16, .write_mask = 0xf);
        break;
    case F_RG32F:
        nir_store_ssbo(b, nir_vec2(b, c[0], c[1]), idx, addr, .align_mul = 8, .write_mask = 3);
        break;
    case F_RG16UI: {
        nir_def *rg = nir_ior(b, nir_umin(b, c[0], nir_imm_int(b, 65535)),
                              nir_ishl_imm(b, nir_umin(b, c[1], nir_imm_int(b, 65535)), 16));
        nir_store_ssbo(b, rg, idx, addr, .align_mul = 4, .write_mask = 1);
        break;
    }
    case F_R32F:
    case F_R32UI: /* the value's bits as they are (write(uint4) to an integer texture) */
        nir_store_ssbo(b, c[0], idx, addr, .align_mul = 4, .write_mask = 1);
        break;
    case F_INT: { /* values outside the format's range take its nearest value */
        nir_def *wd[4] = {NULL, NULL, NULL, NULL};
        for (unsigned i = 0; i < f->nc; i++) {
            nir_def *q = c[i];
            if (f->bits < 32) {
                const int hi = f->sgn ? (1 << (f->bits - 1)) - 1 : (1 << f->bits) - 1;
                q = f->sgn ? nir_iand_imm(
                                 b, nir_imin(b, nir_imax(b, q, nir_imm_int(b, -hi - 1)), nir_imm_int(b, hi)),
                                 (1u << f->bits) - 1)
                           : nir_umin(b, q, nir_imm_int(b, hi));
                q = nir_ishl_imm(b, q, i * f->bits % 32);
            }
            nir_def **d = &wd[i * f->bits / 32];
            *d = *d ? nir_ior(b, *d, q) : q;
        }
        const unsigned n = f->bpp <= 4 ? 1 : f->bpp / 4;
        nir_def *v = nir_vec(b, wd, n);
        nir_store_ssbo(b,
                       f->bpp == 1   ? nir_u2u8(b, v)
                       : f->bpp == 2 ? nir_u2u16(b, v)
                                     : v,
                       idx, addr, .align_mul = f->bpp, .write_mask = (1u << n) - 1);
        break;
    }
    case F_R8:
    case F_A8:
        nir_store_ssbo(
            b, nir_u2u8(b, nir_pack_unorm_4x8(b, nir_vec4(b, f->id == F_A8 ? c[3] : c[0], c[1], c[2], c[3]))),
            idx, addr, .align_mul = 1, .write_mask = 1);
        break;
    case F_RG8:
        nir_store_ssbo(b, nir_u2u16(b, nir_pack_unorm_4x8(b, val)), idx, addr, .align_mul = 2,
                       .write_mask = 1);
        break;
    case F_RGBA16UN:
        nir_store_ssbo(b,
                       nir_vec2(b, nir_pack_unorm_2x16(b, nir_vec2(b, c[0], c[1])),
                                nir_pack_unorm_2x16(b, nir_vec2(b, c[2], c[3]))),
                       idx, addr, .align_mul = 8, .write_mask = 3);
        break;
    case F_RG16UN:
        nir_store_ssbo(b, nir_pack_unorm_2x16(b, nir_vec2(b, c[0], c[1])), idx, addr, .align_mul = 4,
                       .write_mask = 1);
        break;
    case F_R16UN:
        nir_store_ssbo(b, nir_u2u16(b, nir_pack_unorm_2x16(b, nir_vec2(b, c[0], c[0]))), idx, addr,
                       .align_mul = 2, .write_mask = 1);
        break;
    case F_RGB10A2: {
        if (f->mtl == 94) val = nir_vec4(b, c[2], c[1], c[0], c[3]);
        nir_def *s = nir_fsat(b, val);
        nir_def *q[4];
        for (unsigned i = 0; i < 4; i++)
            q[i] =
                nir_f2u32(b, nir_fround_even(b, nir_fmul_imm(b, nir_channel(b, s, i), i < 3 ? 1023.0 : 3.0)));
        nir_def *wv = nir_ior(b, nir_ior(b, q[0], nir_ishl_imm(b, q[1], 10)),
                              nir_ior(b, nir_ishl_imm(b, q[2], 20), nir_ishl_imm(b, q[3], 30)));
        nir_store_ssbo(b, wv, idx, addr, .align_mul = 4, .write_mask = 1);
        break;
    }
    case F_RG11B10F:
        nir_store_ssbo(b, nir_format_pack_11f11f10f(b, nir_trim_vector(b, val, 3)), idx, addr, .align_mul = 4,
                       .write_mask = 1);
        break;
    case F_SNORM: {
        nir_def *wd[2] = {NULL, NULL};
        const int hi = (1 << (f->bits - 1)) - 1;
        for (unsigned i = 0; i < f->nc; i++) {
            nir_def *v = nir_fmax(b, nir_fmin(b, c[i], nir_imm_float(b, 1.0f)), nir_imm_float(b, -1.0f));
            nir_def *q = nir_f2i32(b, nir_fround_even(b, nir_fmul_imm(b, v, hi)));
            q = nir_ishl_imm(b, nir_iand_imm(b, q, (1u << f->bits) - 1), i * f->bits % 32);
            nir_def **d = &wd[i * f->bits / 32];
            *d = *d ? nir_ior(b, *d, q) : q;
        }
        nir_def *v = nir_vec(b, wd, f->bpp == 8 ? 2 : 1);
        nir_store_ssbo(b,
                       f->bpp == 1   ? nir_u2u8(b, v)
                       : f->bpp == 2 ? nir_u2u16(b, v)
                                     : v,
                       idx, addr, .align_mul = f->bpp, .write_mask = f->bpp == 8 ? 3 : 1);
        break;
    }
    case F_RGB10A2UI: {
        nir_def *v = nir_umin(b, c[0], nir_imm_int(b, 1023));
        for (unsigned i = 1; i < 4; i++)
            v = nir_ior(b, v, nir_ishl_imm(b, nir_umin(b, c[i], nir_imm_int(b, i < 3 ? 1023 : 3)), i * 10));
        nir_store_ssbo(b, v, idx, addr, .align_mul = 4, .write_mask = 1);
        break;
    }
    default:
        break;
    }
}

static void store_texel(nir_builder *b, const struct lower_ctx *lc, const struct fmt_desc *f, unsigned t,
                        nir_def *x, nir_def *y, nir_def *lod, nir_def *val, nir_def *layer, bool is_3d) {
    nir_def *pr = mip_param(b, lc, t, lod);
    nir_def *in = nir_iand(b, nir_ult(b, x, nir_channel(b, pr, 0)), nir_ult(b, y, nir_channel(b, pr, 1)));
    if (layer) in = nir_iand(b, in, nir_ult(b, layer, tex_layers(b, lc, t, is_3d, lod)));
    nir_push_if(b, in);
    nir_def *addr = nir_iadd(b, nir_imul(b, y, nir_channel(b, pr, 2)), nir_imul_imm(b, x, f->bpp));
    nir_def *base_off =
        layer_off(b, nir_channel(b, pr, 3), layer, nir_channel(b, pr, 1), nir_channel(b, pr, 2));
    if (!def_is_const_zero(base_off)) addr = nir_iadd(b, base_off, addr);
    nir_def *idx = nir_imm_int(b, MFCS_TEX_SSBO_BASE + (int)t);
    store_texel_at(b, f, idx, addr, val);
    nir_pop_if(b, NULL);
}

static const struct sampler_key *smp_key(struct lower_ctx *lc, unsigned s) {
    unsigned k =
        s < MFCS_MAX_SAMPLERS ? s
        : (s >= MF_AIR_INLINE_SAMPLER_BASE && s < MF_AIR_INLINE_SAMPLER_BASE + MF_AIR_MAX_INLINE_SAMPLERS)
            ? MFCS_MAX_SAMPLERS + (s - MF_AIR_INLINE_SAMPLER_BASE)
            : ~0u;
    if (k == ~0u || !lc->smp[k].used) return NULL;
    return &lc->smp[k];
}

/* The implicit LOD of a fragment function's sample: log2 of the larger footprint (texels per
 * pixel along x or y; cubes: on the face the direction selects) */
static nir_def *implicit_lod(nir_builder *b, const struct lower_ctx *lc, const nir_tex_instr *tex, unsigned t,
                             const struct sampler_key *s, nir_def *coord, bool is_1d) {
    nir_def *size = nir_u2f32(b, param(b, PARAM_TEX + 16 * (lc->tex_param_base + t), 2));
    nir_def *uv, *scale;
    if (tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE) {
        nir_def *face, *fs, *ft;
        cube_face(b, nir_channel(b, coord, 0), nir_channel(b, coord, 1), nir_channel(b, coord, 2), &face, &fs,
                  &ft);
        uv = nir_vec2(b, fs, ft);
        scale = size;
    } else if (tex->sampler_dim == GLSL_SAMPLER_DIM_3D) {
        uv = nir_trim_vector(b, coord, 3);
        nir_def *dd = nir_u2f32(b, tex_layers(b, lc, t, true, NULL));
        scale = s->normalized ? nir_vec3(b, nir_channel(b, size, 0), nir_channel(b, size, 1), dd)
                              : nir_imm_vec3(b, 1.0f, 1.0f, 1.0f);
    } else {
        uv = is_1d ? nir_channel(b, coord, 0) : nir_trim_vector(b, coord, 2);
        scale = s->normalized ? (is_1d ? nir_channel(b, size, 0) : size) : nir_imm_floatN_t(b, 1.0, 32);
    }
    nir_def *dx = nir_fmul(b, nir_ddx(b, uv), scale), *dy = nir_fmul(b, nir_ddy(b, uv), scale);
    nir_def *rho2 = nir_fmax(b, nir_fdot(b, dx, dx), nir_fdot(b, dy, dy));
    return nir_fmul_imm(b, nir_flog2(b, rho2), 0.5);
}

/* level l0 (NULL: 0), or l0 and l1 mixed by frac (linear mip filter) */
static nir_def *sample_levels(nir_builder *b, const struct lower_ctx *lc, const nir_tex_instr *tex,
                              const struct fmt_desc *f, unsigned t, const struct sampler_key *s,
                              nir_def *coord, bool linear, nir_def *l0, nir_def *l1, nir_def *frac,
                              nir_def *off) {
    nir_def *c0 = sample_any(b, lc, tex, f, t, s, coord, linear, l0, off);
    return l1 ? nir_flrp(b, c0, sample_any(b, lc, tex, f, t, s, coord, linear, l1, off), frac) : c0;
}

/* Sampling with Metal's LOD rules (measured on Apple's GPU, r2u/lod.m, lod2.m, lod3.m):
 *  - lod: the level asked for (level()), else the implicit LOD (fragment functions; kernels have
 *    no derivatives: 0) plus bias();
 *  - then max(lod, min_lod_clamp), then the sampler's lodMinClamp and lodMaxClamp, in that order
 *    (a maximum below the minimum wins);
 *  - the minification filter where that LOD is above 0, magnification else - samplers that are
 *    not mipmapped too, which sample level 0 at any LOD;
 *  - mip filter nearest: level ceil(lod - 0.5) (1.5 -> 1); linear: between floor(lod) and the next
 *    level; levels past the texture's last sample the last one.
 * Before 2v this path sampled level 0 for implicit LODs and bias, dropped min_lod_clamp and the
 * sampler's clamps, and filtered explicit levels with the magnification filter.
 * Anisotropic filtering is not done here: this path samples isotropically. */
static nir_def *sample_filtered(nir_builder *b, const struct lower_ctx *lc, const nir_tex_instr *tex,
                                const struct fmt_desc *f, unsigned t, const struct sampler_key *s,
                                nir_def *coord, bool is_1d) {
    const int oi = nir_tex_instr_src_index(tex, nir_tex_src_offset);
    nir_def *off = oi >= 0 ? tex->src[oi].src.ssa : NULL;
    const int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
    const int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);
    const int mi = nir_tex_instr_src_index(tex, nir_tex_src_min_lod);
    nir_def *lod = NULL; /* NULL: LOD 0 */
    if (tex->op == nir_texop_txl && li >= 0)
        lod = tex->src[li].src.ssa;
    else if (b->shader->info.stage == MESA_SHADER_FRAGMENT &&
             (tex->op == nir_texop_tex || tex->op == nir_texop_txb))
        lod = implicit_lod(b, lc, tex, t, s, coord, is_1d);
    if (tex->op == nir_texop_txb && bi >= 0)
        lod = lod ? nir_fadd(b, lod, tex->src[bi].src.ssa) : tex->src[bi].src.ssa;
    if (mi >= 0) lod = nir_fmax(b, lod ? lod : nir_imm_float(b, 0.0f), tex->src[mi].src.ssa);
    const float lmin = smp_lod_min_f(s), lmax = smp_lod_max_f(s);
    nir_def *lc_ = lod ? nir_fmin(b, nir_fmax(b, lod, nir_imm_float(b, lmin)), nir_imm_float(b, lmax))
                       : nir_imm_float(b, lmin);
    const bool const_lod = !lod;
    nir_def *l0 = NULL, *l1 = NULL, *frac = NULL;
    if (s->mip == 1) {
        if (!const_lod || lmin >= 0.5f)
            l0 = nir_f2u32(b, nir_fmax(b, nir_fceil(b, nir_fadd_imm(b, lc_, -0.5)), nir_imm_float(b, 0.0f)));
    } else if (s->mip == 2) {
        if (!const_lod || lmin > 0.0f) {
            nir_def *fl = nir_ffloor(b, lc_);
            l0 = nir_f2u32(b, fl);
            l1 = nir_iadd_imm(b, l0, 1);
            frac = nir_fsub(b, lc_, fl);
            /* an explicit LOD's fraction floored to 1/64, as Apple's GPUs blend two levels (2z8;
          * measured: probes-2z7/lodfrac.m, LOD i/4096 between a level of 0 and one of 255 steps
          * at every 64th i). The exact fraction was up to 1/64 of the step between levels off
          * (Pi, cand-2z4: tt_samp_2da linear_miplinear 1.63x the tolerance; matches with this).
          * Not for implicit LODs: Apple's derivative LOD is not floored that way (flooring it
          * made tt_fs_imp_2da 1.68x on the Pi) */
            if (tex->op == nir_texop_txl)
                frac = nir_fmul_imm(b, nir_ffloor(b, nir_fmul_imm(b, frac, 64.0)), 1.0 / 64.0);
        }
    }
    if (s->min_linear == s->mag_linear)
        return sample_levels(b, lc, tex, f, t, s, coord, s->mag_linear, l0, l1, frac, off);
    if (const_lod)
        return sample_levels(b, lc, tex, f, t, s, coord, lmin > 0.0f ? s->min_linear : s->mag_linear, l0, l1,
                             frac, off);
    return nir_bcsel(b, nir_flt(b, nir_imm_float(b, 0.0f), lc_),
                     sample_levels(b, lc, tex, f, t, s, coord, s->min_linear, l0, l1, frac, off),
                     sample_levels(b, lc, tex, f, t, s, coord, s->mag_linear, l0, l1, frac, off));
}
