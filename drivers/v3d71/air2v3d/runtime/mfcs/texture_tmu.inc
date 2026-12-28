/* Texture reads handed to the TMU, and which ones may be.
 * Part of mfcs.c, which is compiled as a whole. */
/* TMU texture type for a format: mf_format, channel swizzle (V3D values),
 * 32-bit return (no filtering of 32-bit floats on V3D). 0 = memory path. */
static int tmu_format(const struct fmt_desc *f, enum mf_format *mf, uint8_t sw[4], bool *is32) {
    enum { Z = 0, O = 1, R = 2, G = 3, B = 4, A = 5 };
    const uint8_t rgba[4] = {R, G, B, A}, rgb[4] = {R, G, B, O}, rg[4] = {R, G, Z, O}, r[4] = {R, Z, Z, O},
                  a8[4] = {Z, Z, Z, R};
    const uint8_t *s = rgba;
    *is32 = false;
    switch (f->id) {
    case F_ASTC_8X8:
        *mf = f->srgb ? MF_FORMAT_ASTC_8X8_SRGB : MF_FORMAT_ASTC_8X8;
        break;
    case F_RGBA8:
        *mf = f->srgb ? MF_FORMAT_RGBA8_SRGB : MF_FORMAT_RGBA8_UNORM;
        break;
    case F_BGRA8:
        *mf = f->srgb ? MF_FORMAT_BGRA8_SRGB : MF_FORMAT_BGRA8_UNORM;
        break;
    case F_R8:
        if (f->srgb) return 0;
        *mf = MF_FORMAT_R8_UNORM;
        s = r;
        break;
    case F_A8:
        *mf = MF_FORMAT_R8_UNORM;
        s = a8;
        break;
    case F_RG8:
        if (f->srgb) return 0;
        *mf = MF_FORMAT_RG8_UNORM;
        s = rg;
        break;
    case F_RGBA16F:
        *mf = MF_FORMAT_RGBA16F;
        break;
    case F_RG16F:
        *mf = MF_FORMAT_RG16F;
        s = rg;
        break;
    case F_R16F:
        *mf = MF_FORMAT_R16F;
        s = r;
        break;
    case F_RGB10A2:
        *mf = f->mtl == 94 ? MF_FORMAT_BGR10A2_UNORM : MF_FORMAT_RGB10A2_UNORM;
        break;
    case F_RG11B10F:
        *mf = MF_FORMAT_R11G11B10F;
        s = rgb;
        break;
    case F_RGB9E5:
        *mf = MF_FORMAT_RGB9E5;
        s = rgb;
        break;
    case F_SNORM:
        if (f->bits != 8) return 0;
        *mf = f->nc == 1 ? MF_FORMAT_R8_SNORM : f->nc == 2 ? MF_FORMAT_RG8_SNORM : MF_FORMAT_RGBA8_SNORM;
        s = f->nc == 1 ? r : f->nc == 2 ? rg : rgba;
        break;
    case F_RGBA32F:
        *mf = MF_FORMAT_RGBA32F;
        *is32 = true;
        break;
    case F_RG32F:
        *mf = MF_FORMAT_RG32F;
        *is32 = true;
        s = rg;
        break;
    case F_R32F:
        *mf = MF_FORMAT_R32F;
        *is32 = true;
        s = r;
        break;
    default:
        return 0;
    }
    memcpy(sw, s, 4);
    return 1;
}

/* A texture's MTLTextureSwizzleChannels (mfcs_texture.swizzle) as the variant keys hold it:
 * 0 for none (0 or the identity), 0xffffffff for an invalid one (a channel value above 5). */
/* Is a texture of type 'kind' (MFCS_TEX_*) what a function argument of type 'dim' (MF_AIR_TEX_*)
 * takes? Metal requires the types to match; anything else is refused, not read as something else. */
static bool tex_kind_ok(uint8_t dim, uint8_t kind, const char **want) {
    static const char *names[] = {"2D", "1D",   "1D array",       "2D array",
                                  "3D", "cube", "2D multisample", "cube array"};
    uint8_t k;
    switch (dim) {
    case MF_AIR_TEX_2D_MS:
    case MF_AIR_TEX_2D_MS_DEPTH:
        k = MFCS_TEX_2D_MS;
        break;
    case MF_AIR_TEX_1D:
        k = MFCS_TEX_1D;
        break;
    case MF_AIR_TEX_1D_ARRAY:
        k = MFCS_TEX_1D_ARRAY;
        break;
    case MF_AIR_TEX_2D_ARRAY:
    case MF_AIR_TEX_2D_ARRAY_DEPTH:
        k = MFCS_TEX_2D_ARRAY;
        break;
    case MF_AIR_TEX_3D:
        k = MFCS_TEX_3D;
        break;
    case MF_AIR_TEX_CUBE:
    case MF_AIR_TEX_CUBE_DEPTH:
        k = MFCS_TEX_CUBE;
        break;
    case MF_AIR_TEX_CUBE_ARRAY:
    case MF_AIR_TEX_CUBE_ARRAY_DEPTH:
        k = MFCS_TEX_CUBE_ARRAY;
        break;
    default:
        k = MFCS_TEX_2D;
        break;
    }
    *want = names[k];
    return kind == k;
}

static const char *tex_kind_name(uint8_t kind) {
    static const char *names[] = {"2D", "1D",   "1D array",       "2D array",
                                  "3D", "cube", "2D multisample", "cube array"};
    return kind < 8 ? names[kind] : "unknown";
}

static uint32_t swz_norm(uint32_t s) {
    if (!s || s == MFCS_SWIZZLE_IDENTITY) return 0;
    for (int c = 0; c < 4; c++)
        if (((s >> (8 * c)) & 0xffu) > 5u) return 0xffffffffu;
    return s;
}

/* The TMU texture state's channel selects (V3D values, which are MTLTextureSwizzle's: 0 zero,
 * 1 one, 2..5 the format's red..alpha) with a texture swizzle 'app' (swz_norm) on top: channel c
 * returns the constant or the format channel the texture's swizzle names - what Metal returns. */
static void swz_compose(uint8_t sw[4], uint32_t app) {
    if (!app) return;
    uint8_t f[4];
    memcpy(f, sw, 4);
    for (int c = 0; c < 4; c++) {
        const uint8_t s = (uint8_t)(app >> (8 * c));
        sw[c] = s < 2 ? s : f[s - 2];
    }
}

/* The same on a memory-path result (vec4 float of the format's red..alpha). */
static nir_def *swz_apply(nir_builder *b, nir_def *res, uint32_t app, bool integer) {
    if (!app || res->bit_size != 32) return res;
    nir_def *c[4];
    const unsigned n = res->num_components < 4 ? res->num_components : 4;
    for (unsigned i = 0; i < n; i++) {
        const unsigned s = (app >> (8 * i)) & 0xffu;
        c[i] = s == 0                        ? nir_imm_int(b, 0)
               : s == 1                      ? (integer ? nir_imm_int(b, 1) : nir_imm_float(b, 1.0f))
               : s - 2 < res->num_components ? nir_channel(b, res, s - 2)
                                             : nir_imm_float(b, s == 5 ? 1.0f : 0.0f);
    }
    return nir_vec(b, c, n);
}

static const struct sampler_key *smp_key(struct lower_ctx *lc, unsigned s);

/* Linear filtering's sub-texel position, as Apple's GPUs take it: rounded to 1/256 of a texel
 * (half up). V3D's TMU truncates it to 1/256, so its weights are up to 1/256 short of Apple's
 * (0.5 became 127/256, 2/3 170/256 where Apple has 128 and 171: generateMipmaps of 16-bit float
 * and 10-bit textures and linear samples of every format differed by up to 1/256 of the step
 * between texels on the Pi, 2z2 hardware run). Measured on this Mac (q/subtexel/st.m): the weight
 * steps at (x - 0.5) * 256 = k + 0.5; nearest picks are not rounded (they change exactly at the
 * texel edge). So linear samples get half a 1/256 step added to their coordinate - then V3D's
 * truncation rounds as Apple does: 1/512 of a texel of the level sampled (the base level, or for
 * an explicit LOD its level), 1/512 of a pixel for pixel coordinates. A sampler that filters
 * linearly in one direction only is left alone (the level decides which filter applies). */
/* The LOD fraction of a linear mip blend as Apple's GPUs take it: floored to 1/64.
 * Measured on this Mac (probes-2z7/lodfrac.m: explicit LOD i/4096 between a level of 0 and one of
 * 255): the blend steps exactly at every 64th i. V3D's TMU takes a finer fraction: the same
 * probe on the Pi (test_mfcs run with probes-2z7's AIR, hw-2z6pre3) had 3072 of the 4097 LODs
 * more than 0.5/255 off Apple's without this, 32 with it. So the explicit
 * LOD is clamped to the sampler's range and floored to 1/64 here; V3D's own clamp then leaves it
 * as it is. Implicit LODs are the TMU's own. */
static void tmu_quantise_lod(nir_builder *b, nir_tex_instr *t, const struct sampler_key *s) {
    const int li = t->op == nir_texop_txl ? nir_tex_instr_src_index(t, nir_tex_src_lod) : -1;
    if (li < 0 || s->mip != 2) return;
    b->cursor = nir_before_instr(&t->instr);
    nir_def *lod = t->src[li].src.ssa;
    lod = nir_fmax(b, lod, nir_imm_float(b, smp_lod_min_f(s)));
    lod = nir_fmin(b, lod, nir_imm_float(b, smp_lod_max_f(s)));
    lod = nir_fmul_imm(b, nir_ffloor(b, nir_fmul_imm(b, lod, 64.0)), 1.0 / 64.0);
    nir_src_rewrite(&t->src[li].src, lod);
}

static void tmu_round_subtexel(nir_builder *b, nir_tex_instr *t, const struct sampler_key *s) {
    const int ci = nir_tex_instr_src_index(t, nir_tex_src_coord);
    if (ci < 0) return;
    nir_def *coord = t->src[ci].src.ssa;
    if (coord->num_components < 2 || coord->bit_size != 32) return;
    nir_def *bias;
    if (t->sampler_dim == GLSL_SAMPLER_DIM_RECT) {
        bias = nir_imm_float(b, 1.0f / 512.0f);
    } else {
        nir_def *size = nir_get_texture_size(b, t); /* ivec2, the base level */
        b->cursor = nir_before_instr(&t->instr);
        const int li = t->op == nir_texop_txl ? nir_tex_instr_src_index(t, nir_tex_src_lod) : -1;
        if (li < 0 && s->mip) {
            /* an implicit LOD whose level the sampler's clamps decide: lodMinClamp >=
          * lodMaxClamp pins the LOD to lodMaxClamp, and a range inside one level does too. The
          * rounding is then for that level's texels, not the base level's (Pi: tt_fs_imp
          * miplinear_min3_max1, which samples level 1 only, went from 5 values off and 1.36x
          * the tolerance (cand-2z4) to 1 value at 1.11x (hw-2z6pre3)). Other implicit
          * LODs keep the base level's (the level is known only to the TMU). */
            const float lmin = fmaxf(smp_lod_min_f(s), 0.0f), lmax = fmaxf(smp_lod_max_f(s), 0.0f);
            int lv0, lv1;
            if (s->mip == 1) {
                lv0 = (int)fmaxf(ceilf(fminf(lmin, lmax) - 0.5f), 0.0f);
                lv1 = (int)fmaxf(ceilf(lmax - 0.5f), 0.0f);
            } else {
                /* one level only for an LOD pinned to a whole number: any fraction blends in the next */
                lv0 = (int)floorf(fminf(lmin, lmax));
                lv1 = fminf(lmin, lmax) == lmax && lmax == floorf(lmax) ? lv0 : -1;
            }
            if (lv0 == lv1 && lv0 > 0)
                size = nir_imax(b, nir_ishr_imm(b, size, lv0 < 15 ? lv0 : 15), nir_imm_int(b, 1));
        }
        if (li >= 0 && s->mip) {
            /* the level an explicit LOD samples (the finer one of a linear mip blend): the LOD in
          * the sampler's clamps (lodMinClamp, then lodMaxClamp: hi wins, smp_key_lod), rounded
          * to the nearest level for a nearest mip filter, else its floor (2z3 hardware run: the
          * unclamped floor took level 3 for tt_lod_*_min3_max1, which samples level 1, and level
          * 1 for mipnearest_1_5to2_5 - a bias for the wrong texel size, up to 2.8x the
          * tolerance). V3D clamps the level to the texture's levels; so does the size here. */
            nir_def *lod = t->src[li].src.ssa;
            lod = nir_fmax(b, lod, nir_imm_float(b, smp_lod_min_f(s)));
            lod = nir_fmin(b, lod, nir_imm_float(b, smp_lod_max_f(s)));
            lod = nir_fmax(b, lod, nir_imm_float(b, 0.0f));
            if (s->mip == 1) lod = nir_fadd_imm(b, lod, 0.5);
            nir_def *lv = nir_imin(b, nir_f2i32(b, nir_ffloor(b, lod)), nir_imm_int(b, 15));
            size = nir_imax(b, nir_ishr(b, size, lv), nir_imm_int(b, 1));
        }
        bias = nir_frcp(b, nir_fmul_imm(b, nir_i2f32(b, nir_trim_vector(b, size, 2)), 512.0));
    }
    nir_def *xy = nir_fadd(b, nir_trim_vector(b, coord, 2), bias);
    nir_def *c[4];
    for (unsigned i = 0; i < coord->num_components; i++)
        c[i] = i < 2 ? nir_channel(b, xy, i) : nir_channel(b, coord, i);
    nir_src_rewrite(&t->src[ci].src, nir_vec(b, c, coord->num_components));
}

/* Hand a texture read to the TMU: assign the combined unit, scale pixel
 * coordinates of unnormalised samplers. false = use the memory path. */
static bool rp_tmu_try(nir_builder *b, struct lower_ctx *lc, nir_tex_instr *t, const struct fmt_desc *f,
                       unsigned slot) {
    if (lc->tmu_forbidden_mask & (1u << slot)) return false;
    enum mf_format mf;
    uint8_t sw[4];
    bool is32;
    if (!tmu_format(f, &mf, sw, &is32)) return false;
    if (t->is_array || t->is_shadow || t->sampler_dim != GLSL_SAMPLER_DIM_2D ||
        t->dest_type != nir_type_float32)
        return false;
    const bool sampled =
        t->op == nir_texop_tex || t->op == nir_texop_txb || t->op == nir_texop_txl || t->op == nir_texop_txd;
    if (!sampled && t->op != nir_texop_txf) return false;
    if (nir_tex_instr_src_index(t, nir_tex_src_offset) >= 0) return false;
    /* min_lod_clamp: the TMU's minimum LOD is sampler state, this one is per sample - the memory
    * path applies it */
    if (nir_tex_instr_src_index(t, nir_tex_src_min_lod) >= 0) return false;
    unsigned skey = 0xff;
    const struct sampler_key *s = NULL;
    if (sampled) {
        s = smp_key(lc, t->sampler_index);
        if (!s) return false;
        if (is32 && (s->min_linear || s->mag_linear)) return false;
        skey = (unsigned)(s - lc->smp);
    }
    unsigned u;
    for (u = 0; u < *lc->nunits; u++)
        if (lc->units[u].tex == slot && lc->units[u].smp == skey) break;
    const unsigned max_u = lc->max_units ? lc->max_units : MF_MAX_DRAW_TEXTURES;
    if (u == *lc->nunits) {
        if (u >= max_u) return false;
        lc->units[u].tex = (uint8_t)slot;
        lc->units[u].smp = (uint8_t)skey;
        (*lc->nunits)++;
    }
    if (lc->fetches) record_fetch(lc->fetches, slot, fetches_base_level(t));
    if (is32) *lc->tex32 |= 1u << u;
    if (sampled && !s->normalized) {
        /* Pixel coordinates go to the TMU as they are: a RECT lookup, for which Mesa's V3D
       * compiler sets "unnormalized coordinates" in TMU config parameter 1. Dividing them by
       * the size instead (as before) made coordinate / size * size land just below integer
       * coordinates: nearest picked the texel before a texel boundary and linear lost the exact
       * 0.5 weights there, where Apple GPUs (M5 Max, r2/host/mps_integral_oracle) are exact -
       * MPS samples its integral images at integer pixel coordinates. */
        const int ci = nir_tex_instr_src_index(t, nir_tex_src_coord);
        nir_def *coord = t->src[ci].src.ssa;
        if (coord->num_components > 2) nir_src_rewrite(&t->src[ci].src, nir_trim_vector(b, coord, 2));
        t->sampler_dim = GLSL_SAMPLER_DIM_RECT;
        t->coord_components = 2;
    }
    if (b->shader->info.stage == MESA_SHADER_COMPUTE && t->op == nir_texop_tex) {
        nir_tex_instr_add_src(t, nir_tex_src_lod, nir_imm_float(b, 0.0f));
        t->op = nir_texop_txl;
    }
    t->texture_index = u;
    t->sampler_index = u;
    if (t->op == nir_texop_txf) t->backend_flags = u;
    if (sampled) tmu_quantise_lod(b, t, s);
    if (sampled && s->min_linear && s->mag_linear) tmu_round_subtexel(b, t, s);
    return true;
}

static bool lower_instr(nir_builder *b, nir_instr *instr, void *data) {
    struct lower_ctx *lc = data;
    if (instr->type == nir_instr_type_tex) {
        nir_tex_instr *t = nir_instr_as_tex(instr);
        const unsigned slot = t->texture_index;
        const struct fmt_desc *f = slot_fmt(lc, slot);
        b->cursor = nir_before_instr(instr);
        if (lc->units && f && rp_tmu_try(b, lc, t, f, slot)) return true;
        nir_def *res = NULL;
        const bool is_1d = t->sampler_dim == GLSL_SAMPLER_DIM_1D;
        const bool is_3d = t->sampler_dim == GLSL_SAMPLER_DIM_3D,
                   is_cube = t->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
        const bool sampled = t->op == nir_texop_tex || t->op == nir_texop_txb || t->op == nir_texop_txl ||
                             t->op == nir_texop_txd;
        if (t->op == nir_texop_txs) {
            const int li = nir_tex_instr_src_index(t, nir_tex_src_lod);
            nir_def *lod = li >= 0 ? t->src[li].src.ssa : NULL;
            nir_def *size = mip_param(b, lc, slot, lod);
            /* width, height (not 1D), then the depth of a 3D texture at that level or the array
          * length (cubes: 6 images per cube) */
            nir_def *c[3];
            unsigned n = 0;
            c[n++] = nir_channel(b, size, 0);
            if (!is_1d) c[n++] = nir_channel(b, size, 1);
            if (is_3d || t->is_array) {
                nir_def *ly = tex_layers(b, lc, slot, is_3d, lod);
                c[n++] = is_cube ? nir_udiv_imm(b, ly, 6) : ly;
            }
            while (n < t->def.num_components && n < 3)
                c[n++] = nir_imm_int(b, 0);
            res = t->def.num_components == 1
                      ? c[0]
                      : nir_vec(b, c, t->def.num_components < 3 ? t->def.num_components : 3);
        } else if (t->op == nir_texop_query_levels) {
            res =
                lc->ubo && lc->mip_used && slot < MFCS_MAX_TEXTURES
                    ? nir_iadd_imm(b, param(b, rp_mip_slot(lc, slot) + 15 * 16, 1), 1)
                : lc->ubo
                    ? nir_imm_int(b, 1)
                    : nir_iadd_imm(
                          b, nir_channel(b, param(b, PARAM_TEX + 16 * (lc->tex_param_base + slot), 4), 3), 1);
        } else if (!f && lc->unbound_zero && t->texture_index < MFCS_MAX_TEXTURES) {
            res = nir_imm_zero(b, t->def.num_components, t->def.bit_size);
        } else if (!f) {
            snprintf(lc->err, lc->err_size, "texture %u: no texture bound or unsupported pixel format", slot);
            lc->failed = true;
            return false;
        } else if (f->id == F_ASTC_8X8) {
            snprintf(lc->err, lc->err_size, "texture %u: ASTC requires a native 2D TMU read or sample", slot);
            lc->failed = true;
            return false;
        } else if (fmt_is_int(f)
                       ? (t->dest_type != nir_type_uint32 && t->dest_type != nir_type_int32) || t->is_shadow
                       : t->dest_type != nir_type_float32) {
            snprintf(lc->err, lc->err_size, "texture %u: unsupported read type or operation for format %u",
                     slot, f->mtl);
            lc->failed = true;
            return false;
        } else if (t->op == nir_texop_tg4 && (is_3d || is_1d)) {
            /* Metal has no gather for 1D or 3D textures (AIR never asks) */
            snprintf(lc->err, lc->err_size, "texture %u: gather from a %s texture is not supported", slot,
                     is_3d ? "3D" : "1D");
            lc->failed = true;
            return false;
        } else if (t->op != nir_texop_txf && t->op != nir_texop_txf_ms && t->op != nir_texop_tg4 &&
                   !sampled) {
            snprintf(lc->err, lc->err_size, "texture %u: texture operation %u is not supported", slot,
                     (unsigned)t->op);
            lc->failed = true;
            return false;
        } else {
            int ci = nir_tex_instr_src_index(t, nir_tex_src_coord);
            nir_def *coord = t->src[ci].src.ssa;
            const int ri = nir_tex_instr_src_index(t, nir_tex_src_comparator);
            lc->cmp_ref = t->is_shadow && ri >= 0 ? t->src[ri].src.ssa : NULL;
            if (t->op == nir_texop_txf_ms) {
                /* sample s of pixel (x, y): texel (2x + (s & 1), 2y + (s >> 1)) of the 2x-wide, 2x-tall
             * rows (V3D's sample layout, v3d_nir_lower_txf_ms.c); outside the texture or a sample
             * above 3: zero, as Metal's out-of-bounds reads */
                lc->cmp_ref = NULL;
                nir_def *mp = mip_param(b, lc, slot, NULL);
                nir_def *w = nir_channel(b, mp, 0), *h = nir_channel(b, mp, 1);
                nir_def *pitch = nir_channel(b, mp, 2), *base_off = nir_channel(b, mp, 3);
                const int si = nir_tex_instr_src_index(t, nir_tex_src_ms_index);
                nir_def *smp = si >= 0 ? t->src[si].src.ssa : nir_imm_int(b, 0);
                nir_def *x = nir_channel(b, coord, 0), *y = nir_channel(b, coord, 1);
                nir_def *in =
                    nir_iand(b, nir_iand(b, nir_ult(b, x, w), nir_ult(b, y, h)), nir_ult_imm(b, smp, 4));
                x = nir_umin(b, x, nir_iadd_imm(b, w, -1));
                y = nir_umin(b, y, nir_iadd_imm(b, h, -1));
                smp = nir_iand_imm(b, smp, 3);
                nir_def *sx = nir_iadd(b, nir_ishl_imm(b, x, 1), nir_iand_imm(b, smp, 1));
                nir_def *sy = nir_iadd(b, nir_ishl_imm(b, y, 1), nir_ushr_imm(b, smp, 1));
                res =
                    nir_bcsel(b, in, fetch_at(b, lc, f, slot, sx, sy, nir_ishl_imm(b, w, 1), pitch, base_off),
                              nir_imm_vec4(b, 0, 0, 0, 0));
            } else if (t->op == nir_texop_txf) {
                lc->cmp_ref = NULL;
                const int li = nir_tex_instr_src_index(t, nir_tex_src_lod);
                nir_def *lod = li >= 0 ? t->src[li].src.ssa : NULL;
                nir_def *mp = mip_param(b, lc, slot, lod);
                nir_def *w = nir_channel(b, mp, 0), *h = nir_channel(b, mp, 1);
                nir_def *pitch = nir_channel(b, mp, 2), *base_off = nir_channel(b, mp, 3);
                /* read(): 1D x | 1D array x, index | 2D x, y | 2D array (and a cube face) x, y, index | 3D x, y, z */
                nir_def *x = nir_channel(b, coord, 0);
                nir_def *y = is_1d ? nir_imm_int(b, 0) : nir_channel(b, coord, 1);
                nir_def *layer = (is_3d || t->is_array) ? nir_channel(b, coord, is_1d ? 1 : 2) : NULL;
                nir_def *in = nir_iand(b, nir_ult(b, x, w), is_1d ? nir_imm_true(b) : nir_ult(b, y, h));
                if (layer) in = nir_iand(b, in, nir_ult(b, layer, tex_layers(b, lc, slot, is_3d, lod)));
                x = nir_imin(b, nir_imax(b, x, nir_imm_int(b, 0)), nir_iadd_imm(b, w, -1));
                y = is_1d ? y : nir_imin(b, nir_imax(b, y, nir_imm_int(b, 0)), nir_iadd_imm(b, h, -1));
                if (layer)
                    base_off = layer_off(
                        b, base_off,
                        nir_umin(b, layer, nir_iadd_imm(b, tex_layers(b, lc, slot, is_3d, lod), -1)), h,
                        pitch);
                res = nir_bcsel(b, in, fetch_at(b, lc, f, slot, x, y, w, pitch, base_off),
                                nir_imm_vec4(b, 0, 0, 0, 0));
            } else {
                const struct sampler_key *s = smp_key(lc, t->sampler_index);
                if (!s) {
                    snprintf(lc->err, lc->err_size, "sampler %u: no sampler bound", t->sampler_index);
                    lc->failed = true;
                    return false;
                }
                lc->cmp_func = s->compare;
                struct sampler_key near;
                if (fmt_is_int(f)) { /* integers are never blended: the nearest texel of the nearest level */
                    near = *s;
                    near.min_linear = near.mag_linear = 0;
                    if (near.mip == 2) near.mip = 1;
                    s = &near;
                }
                if (t->op == nir_texop_tg4 && is_cube) {
                    res = gather_cube(b, lc, t, f, slot, coord);
                } else if (t->op == nir_texop_tg4) {
                    const int oi = nir_tex_instr_src_index(t, nir_tex_src_offset);
                    res = gather_2d(b, lc, t, f, slot, s, coord, oi >= 0 ? t->src[oi].src.ssa : NULL);
                } else {
                    res = sample_filtered(b, lc, t, f, slot, s, coord, is_1d);
                }
            }
            lc->cmp_ref = NULL;
            if (t->is_shadow && t->op != nir_texop_tg4)
                res = nir_channel(b, res, 0);
            else if (lc->tex_swz && slot < MFCS_MAX_TEXTURES)
                res = swz_apply(b, res, lc->tex_swz[slot], fmt_is_int(f));
            if (res->num_components != t->def.num_components)
                res = res->num_components > t->def.num_components
                          ? nir_trim_vector(b, res, t->def.num_components)
                          : nir_pad_vector(b, res, t->def.num_components);
        }
        if (res->bit_size != t->def.bit_size) res = nir_u2uN(b, res, t->def.bit_size);
        nir_def_rewrite_uses(&t->def, res);
        nir_instr_remove(instr);
        return true;
    }
    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
    if (!lc->ubo && lc->ib_w && in->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(in->src[0]) &&
        nir_src_as_uint(in->src[0]) == MFCS_PARAM_UBO && nir_src_is_const(in->src[1]) &&
        nir_src_as_uint(in->src[1]) == CS_PARAM_IB && in->def.num_components == 2 && in->def.bit_size == 32) {
        b->cursor = nir_before_instr(instr);
        nir_def_replace(&in->def, nir_imm_ivec2(b, (int)lc->ib_w, (int)lc->ib_h));
        return true;
    }
    if (!lc->ubo && lc->local[0] && in->intrinsic == nir_intrinsic_load_workgroup_size &&
        in->def.num_components == 3 && in->def.bit_size == 32) {
        b->cursor = nir_before_instr(instr);
        nir_def_replace(&in->def, nir_imm_ivec3(b, (int)lc->local[0], (int)lc->local[1], (int)lc->local[2]));
        return true;
    }
    if (in->intrinsic != nir_intrinsic_image_store) return false;
    if (lc->ubo) {
        snprintf(lc->err, lc->err_size, "texture writes from vertex/fragment functions are not supported");
        lc->failed = true;
        return false;
    }
    if (nir_intrinsic_image_dim(in) == GLSL_SAMPLER_DIM_SUBPASS) {
        /* Deferred imageblock-slice flush: lowered after workgroup coarsening. */
        lc->has_ib_flush = true;
        return false;
    }
    const unsigned slot = nir_src_as_uint(in->src[0]);
    const struct fmt_desc *f = slot_fmt(lc, slot);
    if (!f) { /* no texture bound (the dispatch refuses unsupported formats) */
        nir_instr_remove(instr);
        return true;
    }
    b->cursor = nir_before_instr(instr);
    nir_def *coord = in->src[1].ssa, *val = in->src[3].ssa, *lod = in->src[4].ssa;
    const nir_alu_type st = nir_intrinsic_src_type(in);
    const bool int_val =
        nir_alu_type_get_base_type(st) == nir_type_uint || nir_alu_type_get_base_type(st) == nir_type_int;
    const bool int_fmt = fmt_is_int(f);
    if (int_fmt != int_val) {
        /* Metal pairs integer textures with integer writes; anything else has no defined result */
        snprintf(lc->err, lc->err_size, "texture %u (write): %s value for a %s texture", slot,
                 int_val ? "integer" : "float", int_fmt ? "integer" : "float");
        lc->failed = true;
        return false;
    }
    if (f->id == F_D32F || f->id == F_D16) {
        snprintf(lc->err, lc->err_size, "texture %u (write): depth textures cannot be written by a kernel",
                 slot);
        lc->failed = true;
        return false;
    }
    if (val->bit_size != 32) val = int_val ? nir_u2u32(b, val) : nir_f2f32(b, val);
    const enum glsl_sampler_dim idim = nir_intrinsic_image_dim(in);
    const bool iarr = nir_intrinsic_image_array(in), i1d = idim == GLSL_SAMPLER_DIM_1D;
    const bool i3d = idim == GLSL_SAMPLER_DIM_3D, icube = idim == GLSL_SAMPLER_DIM_CUBE;
    /* write(): 1D x | 1D array x, index | 2D x, y | 2D array / cube x, y, index (face) | cube array
    * x, y, 6 * index + face (air2nir) | 3D x, y, z */
    nir_def *wy = i1d ? nir_imm_int(b, 0) : nir_channel(b, coord, 1);
    nir_def *wl = (i3d || iarr || icube) ? nir_channel(b, coord, i1d ? 1 : 2) : NULL;
    store_texel(b, lc, f, slot, nir_channel(b, coord, 0), wy, lod, val, wl, i3d);
    nir_instr_remove(instr);
    return true;
}
