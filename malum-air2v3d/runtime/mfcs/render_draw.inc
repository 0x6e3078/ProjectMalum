/* Draws: bindings, clipping, and the end of a pass.
 * Part of mfcs.c, which is compiled as a whole. */
/* Buffers and textures of one stage into the draw's UBO table. 'copied': the textures its shader
 * only samples through their copies. */
static int rp_bind_stage(struct mfrp_pass *ps, const struct mfrp_pipeline *p, const struct rp_stage *st,
                         const struct mfrp_stage_bindings *b, unsigned stage_idx, unsigned buf_base,
                         unsigned tex_base, uint32_t copied, struct mf_bo **ubos, uint32_t *offs,
                         const char *what, char *err, size_t err_size) {
    for (unsigned i = 0; i < MFCS_MAX_BUFFERS; i++) {
        if (!(st->info.buffer_mask & (1u << i))) continue;
        const struct mfcs_buffer *bb = &b->buffers[i];
        if (bb->bytes && bb->bytes_len) {
            if (bb->bytes_gen && stage_idx < 2 && ps->setbytes_cache[stage_idx][i].bo &&
                ps->setbytes_cache[stage_idx][i].gen == bb->bytes_gen &&
                ps->setbytes_cache[stage_idx][i].bytes == bb->bytes &&
                ps->setbytes_cache[stage_idx][i].len == bb->bytes_len) {
                ubos[buf_base + i] = ps->setbytes_cache[stage_idx][i].bo;
                offs[buf_base + i] = ps->setbytes_cache[stage_idx][i].off;
            } else {
                struct mf_bo *bo;
                uint32_t off;
                void *dst = rp_alloc(ps, bb->bytes_len, &bo, &off);
                if (!dst) {
                    snprintf(err, err_size, "%s: out of upload memory", p->name);
                    return 0;
                }
                memcpy(dst, bb->bytes, bb->bytes_len);
                ubos[buf_base + i] = bo;
                offs[buf_base + i] = off;
                if (bb->bytes_gen && stage_idx < 2) {
                    ps->setbytes_cache[stage_idx][i].bo = bo;
                    ps->setbytes_cache[stage_idx][i].off = off;
                    ps->setbytes_cache[stage_idx][i].gen = bb->bytes_gen;
                    ps->setbytes_cache[stage_idx][i].bytes = bb->bytes;
                    ps->setbytes_cache[stage_idx][i].len = bb->bytes_len;
                }
            }
        } else if (bb->handle) {
            ubos[buf_base + i] = rp_wrap_buffer(ps, bb, st->read_only);
            offs[buf_base + i] = bb->offset;
            if (!ubos[buf_base + i]) {
                snprintf(err, err_size, "out of memory");
                return 0;
            }
        } else if (st->info.vs_output_mask & (1u << i)) {
            snprintf(err, err_size, "%s: buffer %u is written by the vertex function but not bound", p->name,
                     i);
            return 0;
        } else {
            /* declared but not bound: the function does not read it on this draw's paths
          * (unused arguments are declared too); point it at zeroed memory */
            if (!ps->zero_bo) {
                void *z = rp_alloc(ps, RP_ZERO_BYTES, &ps->zero_bo, &ps->zero_off);
                if (!z) {
                    snprintf(err, err_size, "%s: out of upload memory", p->name);
                    return 0;
                }
                memset(z, 0, RP_ZERO_BYTES);
            }
            ubos[buf_base + i] = ps->zero_bo;
            offs[buf_base + i] = ps->zero_off;
        }
    }
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++) {
        if (!(st->tex_mask & (1u << t)) || !b->textures[t].handle) continue;
        const struct mfcs_texture *bt = &b->textures[t];
        /* Sampled textures are read-only. Keep the known producer state
       * when the same BO becomes a TFU source later in the pass.
       * Any CPU-dirty alias still overrides no_sync in rp_wrap_ex. */
        ubos[tex_base + t] = rp_wrap_use(ps, bt->handle, bt->va, tex_byte_span(bt), bt->gpu_clean != 0, true,
                                         bt->owned_bo && st->read_only, copied & (1u << t));
        if (ubos[tex_base + t] && bt->alias) ubos[tex_base + t]->alias = bt->alias;
        if (ubos[tex_base + t] && tex_base == RP_UBO_VS_TEX) ubos[tex_base + t]->binning = true;
        if (ubos[tex_base + t] && bt->surface_id) ubos[tex_base + t]->surface_id = bt->surface_id;
        offs[tex_base + t] = bt->offset;
        if (!ubos[tex_base + t]) {
            snprintf(err, err_size, "out of memory");
            return 0;
        }
    }
    return 1;
}

static const struct mf_surface *rp_shadow(struct mfrp_pass *ps, const struct mfcs_texture *bt,
                                          enum mf_format mf, char *err, size_t err_size) {
    const uint32_t lvls = bt->levels > 1 ? bt->levels : 1;
    /* Ordered, the copy (rp_copy_shadows) and the job that samples a cached
     * one both run after the queued jobs that write the texture. */
    if (!rp_ordered()) rp_wait_storage_locked(bt->handle, bt->va, bt->owned_bo, bt->surface_id, bt->alias);
    for (uint32_t i = 0; i < ps->nshadow; i++) {
        const struct rp_shadow *sh = &ps->shadow[i];
        if (sh->handle == bt->handle && sh->offset == bt->offset && sh->pitch == bt->pitch &&
            sh->width == bt->width && sh->height == bt->height && sh->dst.format == mf &&
            sh->levels == lvls && rp_shadow_current(ps, i, bt))
            return &sh->dst;
    }
    if (ps->nshadow >= RP_MAX_SHADOWS) {
        snprintf(err, err_size, "more than %u sampled textures in one render pass", RP_MAX_SHADOWS);
        return NULL;
    }
    /* A complete hit is read-only. Only refresh a tiled copy with no other readers. */
    if (bt->gen != 0) {
        for (uint32_t i = 0; i < g_shadow_cache_n; i++) {
            struct shadow_cache_ent *ent = g_shadow_cache[i];
            if (ent->valid && shadow_cache_matches(ent, bt, mf, lvls)) {
                const uint32_t dirty = shadow_dirty_for_view(ent, lvls);
                if (dirty && ent->pins) continue;
                struct mf_bo *src = NULL;
                if (dirty) {
                    src = rp_wrap_use(ps, bt->handle, bt->va, tex_byte_span(bt), bt->gpu_clean != 0, true,
                                      bt->owned_bo, true);
                    if (src && bt->surface_id) src->surface_id = bt->surface_id;
                    if (src && bt->alias) src->alias = bt->alias;
                    if (!src) {
                        snprintf(err, err_size, "could not bind raster mip chain");
                        return NULL;
                    }
                }
                ent->lru_tick = ++g_shadow_lru;
                ent->pins++;
                struct rp_shadow *sh = &ps->shadow[ps->nshadow++];
                memset(sh, 0, sizeof(*sh));
                sh->handle = bt->handle;
                sh->offset = bt->offset;
                sh->pitch = bt->pitch;
                sh->width = bt->width;
                sh->height = bt->height;
                sh->mtl = bt->pixel_format;
                sh->surface = rp_surface(bt);
                sh->levels = lvls;
                sh->gen = bt->gen;
                sh->dst = ent->dst;
                sh->dst.levels = lvls;
                sh->cache_ent = ent;
                if (src) {
                    mf_perf_record_shadow_miss();
                    mf_surface_init_raster(&sh->src, src, bt->offset, bt->width, bt->height, bt->pitch, mf);
                    sh->mt = ent->mt;
                    memcpy(sh->level_offset, ent->level_offset, sizeof(sh->level_offset));
                    memcpy(sh->level_pitch, ent->level_pitch, sizeof(sh->level_pitch));
                    sh->needs_copy = true;
                    ent->valid = false; /* stays invalid on abort or a failed transfer */
                } else {
                    mf_perf_record_shadow_hit();
                }
                return &sh->dst;
            }
        }
    }
    mf_perf_record_shadow_miss();

    struct mf_miptree mt;
    const bool mipped = lvls > 1;
    if (mipped && (lvls > MFCS_MAX_LEVELS || !mf_miptree_layout(&mt, bt->width, bt->height, mf, lvls))) {
        snprintf(err, err_size, "%ux%u texture with %u mip levels", bt->width, bt->height, lvls);
        return NULL;
    }
    struct mf_bo *src =
        rp_wrap_use(ps, bt->handle, bt->va, tex_byte_span(bt), bt->gpu_clean != 0, true, bt->owned_bo, true);
    if (src && bt->surface_id) src->surface_id = bt->surface_id;
    if (src && bt->alias) src->alias = bt->alias;
    const uint32_t need = mipped ? mt.size : mf_surface_uif_size_fmt(bt->width, bt->height, mf);
    const bool cacheable = bt->gen != 0 && need <= RP_SHADOW_CACHE_MAX_BYTES / 2u;
    if (cacheable) shadow_cache_evict_for_locked(need, bt->handle, bt->offset);
    struct mf_bo *dst = src ? rp_bo_take_locked(need, false, "mfrp_tex") : NULL;
    if (!dst) {
        snprintf(err, err_size, "out of GPU memory for a %ux%u texture copy", bt->width, bt->height);
        return NULL;
    }
    struct rp_shadow *sh = &ps->shadow[ps->nshadow++];
    memset(sh, 0, sizeof(*sh));
    sh->handle = bt->handle;
    sh->offset = bt->offset;
    sh->pitch = bt->pitch;
    sh->width = bt->width;
    sh->height = bt->height;
    sh->mtl = bt->pixel_format;
    sh->surface = rp_surface(bt);
    sh->gen = bt->gen;
    mf_surface_init_raster(&sh->src, src, bt->offset, bt->width, bt->height, bt->pitch, mf);
    sh->levels = lvls;
    sh->level_offset[0] = bt->offset;
    sh->level_pitch[0] = bt->pitch;
    if (mipped) {
        sh->mt = mt;
        for (uint32_t l = 1; l < lvls; l++) {
            sh->level_offset[l] = bt->level_offset[l];
            sh->level_pitch[l] = bt->level_pitch[l];
        }
        mf_surface_init_miptree_level(&sh->dst, dst, 0, &mt, 0, mf);
    } else {
        mf_surface_init_uif(&sh->dst, dst, 0, bt->width, bt->height, mf);
    }
    sh->needs_copy = true;
    if (cacheable && g_shadow_cache_n < RP_SHADOW_CACHE_MAX &&
        g_shadow_cache_bytes + dst->size <= RP_SHADOW_CACHE_MAX_BYTES) {
        struct shadow_cache_ent *ent = calloc(1, sizeof(*ent));
        if (ent) {
            ent->handle = bt->handle;
            ent->surface_id = rp_surface(bt);
            ent->offset = bt->offset;
            ent->width = bt->width;
            ent->height = bt->height;
            ent->pitch = bt->pitch;
            ent->format = mf;
            ent->levels = lvls;
            ent->gen = bt->gen;
            for (uint32_t l = 0; l < lvls; l++) {
                ent->level_offset[l] = sh->level_offset[l];
                ent->level_pitch[l] = sh->level_pitch[l];
            }
            if (mipped) ent->mt = mt;
            ent->dst = sh->dst;
            ent->valid = false; /* becomes true once rp_copy_shadows completes TFU */
            ent->pins = 1;
            ent->lru_tick = ++g_shadow_lru;
            g_shadow_cache[g_shadow_cache_n++] = ent;
            g_shadow_cache_bytes += dst->size;
            sh->cache_ent = ent;
        }
    }
    return &sh->dst;
}

/* V3D 7.1 SAMPLER_STATE values (v3d_packet.xml: Wrap Mode, Border Color Mode) */
enum {
    RP_WRAP_REPEAT = 0,
    RP_WRAP_CLAMP = 1,
    RP_WRAP_MIRROR = 2,
    RP_WRAP_BORDER = 3,
    RP_WRAP_MIRROR_ONCE = 4
};
enum { RP_BORDER_0000 = 0, RP_BORDER_0001 = 1, RP_BORDER_1111 = 2 };

static uint32_t g_last_vb_stride;
uint32_t mfrp_debug_last_vb_stride(void) {
    return g_last_vb_stride;
}

/* Metal sampler -> V3D sampler state of a texture binding */
static void rp_sampler_state(struct mf_texture_binding *tb, const struct sampler_key *k) {
    static const uint8_t wrap[6] = {RP_WRAP_CLAMP,  RP_WRAP_MIRROR_ONCE, RP_WRAP_REPEAT,
                                    RP_WRAP_MIRROR, RP_WRAP_BORDER,      RP_WRAP_BORDER};
    static const uint8_t border[3] = {RP_BORDER_0000, RP_BORDER_0001, RP_BORDER_1111};
    tb->sampler_explicit = true;
    tb->min_linear = k ? k->min_linear : 0;
    tb->mag_linear = k ? k->mag_linear : 0;
    tb->wrap_s = k && k->addr_s < 6 ? wrap[k->addr_s] : RP_WRAP_CLAMP;
    tb->wrap_t = k && k->addr_t < 6 ? wrap[k->addr_t] : RP_WRAP_CLAMP;
    tb->border =
        k && (k->addr_s == MFCS_ADDR_CLAMP_BORDER || k->addr_t == MFCS_ADDR_CLAMP_BORDER) && k->border < 3
            ? border[k->border]
            : RP_BORDER_0000;
    tb->mip_filter = k ? (k->mip < 3 ? k->mip : 0) : 1;
    /* the LOD clamps and anisotropy (before: 0 .. 15 and none whatever the sampler said) */
    tb->min_lod = k ? k->lod_min : 0;
    tb->max_lod = (uint16_t)(k ? SMP_LOD_TOP - k->lod_max_c : SMP_LOD_TOP);
    tb->max_aniso = k ? k->aniso : 0;
}

/* Fragment textures the TMU samples only need their return size in the shader:
 * the format, swizzle and filtering are texture/sampler state. Key them by
 * class so one compiled variant serves every such format and sampler. */
static void rp_canonical_key(const struct mfrp_pipeline *p, struct rp_key *key) {
    const struct fmt_desc *rgba16f = fmt_lookup(115);
    /* The draw's bindings decide whether a slot the shader would let the TMU take really goes
    * there (rp_tmu_try): a format the TMU cannot sample (RGBA16Unorm …) or a 32-bit float
    * texture with a linear filter stays on the memory path, which compiles the format, the
    * swizzle and the whole sampler in - those slots, and the samplers used with them, keep their
    * full keys. (Before, they were keyed by class: fragment samples of RGBA16Unorm lost their
    * address modes and filter and RGBA32Float linear samples their swizzle and borders - 2z3
    * hardware run, swz frag_rgba16_* and frag_rgba32f_*_s1/s2, up to 248x the tolerance.) */
    uint32_t mem_tex = 0, mem_smp = 0;
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++) {
        if (!(p->fs.tmu_tex_mask & (1u << t)) || !key->fs_tex[t]) continue;
        enum mf_format mf;
        uint8_t sw[4];
        bool is32, linear = false;
        for (unsigned s = 0; s < MFCS_MAX_SAMPLERS; s++)
            if ((p->fs.tmu_tex_smp[t] & (1u << s)) &&
                (key->fs_smp[s].min_linear || key->fs_smp[s].mag_linear))
                linear = true;
        /* Retain exact format, swizzle and any shared sampler for raster reads. */
        if ((key->raster_fragment_mask & (1u << t)) ||
            !tmu_format(&k_formats[key->fs_tex[t] - 1], &mf, sw, &is32) || (is32 && linear)) {
            mem_tex |= 1u << t;
            mem_smp |= p->fs.tmu_tex_smp[t];
        }
    }
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++) {
        if (!(p->fs.tmu_tex_mask & (1u << t)) || !key->fs_tex[t] || (mem_tex & (1u << t))) continue;
        const struct fmt_desc *f = &k_formats[key->fs_tex[t] - 1];
        enum mf_format mf;
        uint8_t sw[4];
        bool is32;
        if (tmu_format(f, &mf, sw, &is32))
            key->fs_swz[t] = 0; /* every access goes to the TMU: the swizzle is texture state (swz_compose) */
        if (tmu_format(f, &mf, sw, &is32) && !is32) key->fs_tex[t] = (uint8_t)(rgba16f - k_formats + 1);
    }
    for (unsigned s = 0; s < MFCS_MAX_SAMPLERS; s++) {
        if (!(p->fs.tmu_smp_mask & (1u << s)) || (mem_smp & (1u << s))) continue;
        /* 32-bit float textures are refused linear filtering at compile time */
        bool used_32 = false;
        for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++)
            if (key->fs_tex[t] && k_formats[key->fs_tex[t] - 1].bpp >= 4 &&
                (p->fs.tmu_tex_mask & (1u << t))) {
                enum mf_format mf;
                uint8_t sw[4];
                bool is32;
                if (tmu_format(&k_formats[key->fs_tex[t] - 1], &mf, sw, &is32) && is32) used_32 = true;
            }
        struct sampler_key *k = &key->fs_smp[s];
        /* the filter stays in the key: a linear one gets the sub-texel rounding in the shader
       * (tmu_round_subtexel; 2z3 hardware run: fragment samples of 8-bit and 16-bit float
       * textures were still truncated, swz frag_* up to 1.43x the tolerance, because the class
       * key had dropped it), and 32-bit float textures are refused linear filtering at
       * compile time; for an explicit LOD the mip filter and LOD clamps pick the level whose
       * texel size it rounds to */
        (void)used_32;
        const struct sampler_key c = {.used = k->used,
                                      .normalized = k->normalized,
                                      .min_linear = k->min_linear,
                                      .mag_linear = k->mag_linear,
                                      .mip = k->mip,
                                      .lod_min = k->lod_min,
                                      .lod_max_c = k->lod_max_c};
        *k = c;
    }
}

static uint8_t rp_prim(uint8_t mtl, bool *ok) {
    *ok = true;
    switch (mtl) {
    case 0:
        return MF_PRIM_POINTS;
    case 1:
        return MF_PRIM_LINES;
    case 2:
        return MF_PRIM_LINE_STRIP;
    case 3:
        return MF_PRIM_TRIANGLES;
    case 4:
        return MF_PRIM_TRIANGLE_STRIP;
    default:
        *ok = false;
        return 0;
    }
}

/* The hardware clip window intersects this scissor with the viewport.
 * A draw whose vertex transform we don't know can cover at most this area. */
static void rp_record_clip(const struct mfrp_pass *ps, struct rp_qc_bounds *q, const struct mf_draw *d) {
    if (d->has_scissor && d->sc_x0 < d->sc_x1 && d->sc_y0 < d->sc_y1 && d->sc_x1 <= ps->width &&
        d->sc_y1 <= ps->height && (d->sc_x0 || d->sc_y0 || d->sc_x1 < ps->width || d->sc_y1 < ps->height))
        q->clip = (struct mf_rect){d->sc_x0, d->sc_y0, d->sc_x1, d->sc_y1};
}

/* Texture slots the draw only reads (no sampler) that are also a colour
 * attachment of the pass. The iOS Simulator's pipelines have no
 * framebuffer fetch, so Core Animation and RenderBox bind the pass's own
 * target as a texture and read it at the pixel's position. These slots
 * read the target's memory directly (raster_fragment_mask). That memory
 * holds what the job loads into the tile buffer, the same content the copy
 * held. Before, each such pass copied its whole target to a UIF shadow
 * with the TFU (21 MB for a 1472x1792 RGBA16F glass shape layer), and the
 * fragment shader read texels with alpha 0 from that copy everywhere.
 * SDF unions lost the shapes before them, so glass tiles lost their
 * outer rims and corners, and the rims Core Animation composites over
 * the drawable came out black.
 * Only slots the function reads at the fragment's own pixel qualify
 * (rp_scan_own_pixel). That pixel's tile is not stored until all its
 * fragments are done, so every read sees what the job loaded. A read at
 * another pixel could see a tile this job has already stored, so such a
 * slot keeps the copy. */
static bool rp_is_attachment(const struct mfrp_pass *ps, const struct mfcs_texture *bt) {
    for (unsigned i = 0; bt->handle && i < ps->nrt; i++) {
        const struct mf_surface *s = &ps->rts[i].surf;
        if (s->bo && s->bo->handle == bt->handle && s->bo->offset == bt->va && s->offset == bt->offset &&
            s->stride == bt->pitch)
            return true;
    }
    return false;
}

uint32_t mfrp_self_read_mask(const struct mfrp_pass *ps, const struct mfrp_draw_state *st) {
    const struct mfrp_pipeline *p = st->pipeline;
    if (!ps || !p || st->copy_self_reads || ps->samples != 1 || ps->layers != 1) return 0;
    uint32_t mask = 0;
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++) {
        const struct mfcs_texture *bt = &st->fs.textures[t];
        if ((p->fs.tex_mask & p->fs.own_pixel_mask & (1u << t)) && bt->kind == MFCS_TEX_2D &&
            bt->layers <= 1 && rp_is_attachment(ps, bt))
            mask |= 1u << t;
    }
    return mask;
}

/* The draw binds memory of the pass's target. */
static bool rp_binds_target(const struct mfrp_pass *ps, const struct mfrp_pipeline *p,
                            const struct mfrp_draw_state *st) {
    const struct mf_bo *bo = ps->rts[0].surf.bo;
    if (!bo) return false;
    for (unsigned s = 0; s < 2; s++) {
        const struct mfrp_stage_bindings *b = s ? &st->fs : &st->vs;
        const uint32_t tex = s ? p->fs.tex_mask : p->vs.tex_mask;
        for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++)
            if ((tex & (1u << t)) && b->textures[t].handle &&
                (b->textures[t].handle == bo->handle || (bo->alias && b->textures[t].alias == bo->alias)))
                return true;
        for (unsigned i = 0; i < MFCS_MAX_BUFFERS; i++)
            if (b->buffers[i].handle && !b->buffers[i].bytes &&
                (b->buffers[i].handle == bo->handle || (bo->alias && b->buffers[i].alias == bo->alias)))
                return true;
    }
    return false;
}

/* stencil_bit: -1, or the bit of the fragment function's [[stencil]] this draw writes */
static int rp_draw(struct mfrp_pass *ps, const struct mfrp_draw_state *st, const struct mfrp_draw *dr,
                   int stencil_bit, char *err, size_t err_size) {
    err[0] = 0;
    struct mfrp_pipeline *p = st->pipeline;
    if (!ps || !p) {
        snprintf(err, err_size, "draw without a pass or pipeline");
        return 0;
    }
    if (ps->nrt && ps->rts[0].surf.bo && p->nrt &&
        ((p->rt_fmt[0] == MF_FORMAT_BGR10_XR) != (ps->rts[0].surf.format == MF_FORMAT_BGR10_XR))) {
        snprintf(err, err_size, "BGR10_XR pipeline and render pass formats must match");
        return 0;
    }
    if (p->samples != ps->samples) {
        /* Metal requires rasterSampleCount to match the attachments' sampleCount */
        snprintf(err, err_size,
                 "%s: pipeline rasterises %u sample%s per pixel, the pass's attachments have %u", p->name,
                 p->samples, p->samples == 1 ? "" : "s", ps->samples);
        return 0;
    }
    if (!dr->vertex_count || (dr->instance_count == 0)) return 1;
    if (!rp_ensure_translated(p, err, err_size)) return 0;
    if ((p->vs.info.indirect_count || p->fs.info.indirect_count || p->vs.info.indirect_texture_count ||
         p->fs.info.indirect_texture_count) &&
        !st->indirect_bound) {
        snprintf(err, err_size, "%s: the entries of its argument buffers are not bound", p->name);
        return 0;
    }
    bool ok;
    const uint8_t prim = rp_prim(dr->primitive, &ok);
    if (!ok) {
        snprintf(err, err_size, "primitive type %u is not supported", dr->primitive);
        return 0;
    }
    struct rp_key key;
    memset(&key, 0, sizeof(key));
    const uint32_t self_reads = mfrp_self_read_mask(ps, st);
    key.raster_fragment_mask = (st->raster_fragment_mask | self_reads) & p->fs.tex_mask;
    if (!rp_stage_key(p, &p->vs, &st->vs, key.vertex.format, key.vertex.swizzle, key.vertex.sampler, "vertex",
                      err, err_size) ||
        !rp_stage_key(p, &p->fs, &st->fs, key.fs_tex, key.fs_swz, key.fs_smp, "fragment", err, err_size))
        return 0;
    if (p->vs.info.writes_layer)
        key.layer_prim = 1 + (prim == MF_PRIM_POINTS                                ? MF_GS_PRIM_POINTS
                              : prim == MF_PRIM_LINES || prim == MF_PRIM_LINE_STRIP ? MF_GS_PRIM_LINES
                              : prim == MF_PRIM_TRIANGLE_STRIP ? MF_GS_PRIM_TRIANGLE_STRIP
                                                               : MF_GS_PRIM_TRIANGLES);
    key.stencil_bit = stencil_bit >= 0;
    key.points = prim == MF_PRIM_POINTS && (p->vs.info.writes_point_size || p->fs.info.reads_point_coord);
    /* the draw's own sampler state (TMU units take it from here) */
    struct sampler_key fs_smp_full[RP_NUM_SMP];
    memcpy(fs_smp_full, key.fs_smp, sizeof(fs_smp_full));
    rp_canonical_key(p, &key);
    rp_config_key(p, st, &key);
    pthread_mutex_lock(&p->lock);
    rp_limit_configs_locked(p, &key);
    pthread_mutex_unlock(&p->lock);

    int ret = 0;
    struct rp_variant *v = rp_values_variant(p, st, &key);
    if (!v) v = rp_get_variant(p, &key, err, err_size);
    pthread_mutex_lock(&g_lock);
    if (!v) goto out;

    if (mf_perf_tracing()) {
        if (ps->width >= 1280 && ps->height >= 720) {
            const unsigned b = p->nattrs ? p->attr_buf[0] : 0;
            mf_perf_trace("V%u/i%u/p%u/f%u/a%u,%u,%u,%u/%s", dr->vertex_count, dr->indexed, dr->primitive,
                          (unsigned)p->qc_fixed_position, b, p->attr_off[0], p->layout[b].stride,
                          p->attr_comps[0], p->name);
        }
        for (unsigned t = 0; t < MFCS_MAX_TEXTURES; ++t) {
            const struct mfcs_texture *bt = &st->fs.textures[t];
            if (!(p->fs.tex_mask & (1u << t)) || !bt->handle || bt->width < 1280 || bt->height < 720)
                continue;
            mf_perf_trace("B%u.%u/g%llu/f%u/%ux%u/s%u/%c/h%u/%s", bt->handle, bt->offset,
                          (unsigned long long)bt->gen, bt->pixel_format, bt->width, bt->height, t,
                          (key.raster_fragment_mask & (1u << t)) ? 'R' : 'A',
                          ps->rts[0].surf.bo ? ps->rts[0].surf.bo->handle : 0u, p->name);
        }
    }

    /* A draw that reads the target sees what the earlier passes left there. */
    if (ps->part && ps->njobs == 1 && ps->job.draw_count && rp_binds_target(ps, p, st) &&
        !rp_split(ps, MF_RP_BARRIER, err, err_size))
        goto out;

    /* the job keeps pointers to the table only until the draw is encoded (now): on the stack,
     * not two allocations per draw */
    struct mf_bo *ubos[RP_NUM_UBOS];
    uint32_t offs[RP_NUM_UBOS];
    memset(ubos, 0, sizeof(ubos));
    memset(offs, 0, sizeof(offs));
    {
        /* the mip table up to the last slot the variant reads */
        const uint32_t nslots = v->mip_used ? 32u - (uint32_t)__builtin_clz(v->mip_used) : 0;
        const uint32_t pbytes = nslots ? RP_MIP_TABLE + nslots * RP_MIP_SLOT_BYTES : RP_PARAM_BYTES;
        const uint32_t cur_bv = (uint32_t)dr->base_vertex;
        const uint32_t cur_sb = stencil_bit > 0 ? (uint32_t)stencil_bit : 0u;
        const bool can_reuse_param =
            !ps->param_ubo_dirty && ps->last_param_ubo_bo && ps->last_param_bytes == pbytes &&
            ps->last_param_base_vertex == cur_bv && ps->last_param_stencil_bit == cur_sb &&
            ps->last_param_mip_used == v->mip_used && st->vs.tex_gen != 0 && st->fs.tex_gen != 0 &&
            ps->last_param_vs_tex_gen == st->vs.tex_gen && ps->last_param_fs_tex_gen == st->fs.tex_gen;
        if (can_reuse_param) {
            ubos[MFCS_PARAM_UBO] = ps->last_param_ubo_bo;
            offs[MFCS_PARAM_UBO] = ps->last_param_ubo_off;
        } else {
            struct mf_bo *tb;
            uint32_t toff;
            uint8_t *pb = rp_alloc(ps, pbytes, &tb, &toff); /* zeroed */
            if (!pb) {
                snprintf(err, err_size, "%s: out of memory", p->name);
                goto out_free;
            }
            uint32_t *pw = (uint32_t *)pb;
            pw[RP_PARAM_BASE_VERTEX / 4] = cur_bv;
            pw[RP_PARAM_STENCIL_BIT / 4] = cur_sb;
            for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++) {
                const struct mfcs_texture *vt = &st->vs.textures[t], *ft = &st->fs.textures[t];
                pw[(PARAM_TEX + 16 * t) / 4 + 0] = vt->width;
                pw[(PARAM_TEX + 16 * t) / 4 + 1] = vt->height;
                pw[(PARAM_TEX + 16 * t) / 4 + 2] = tex_row(vt, 0);
                pw[(PARAM_TEX + 16 * t) / 4 + 3] = vt->layers > 1 ? vt->layers : 1;
                pw[(PARAM_TEX + 16 * (MFCS_MAX_TEXTURES + t)) / 4 + 0] = ft->width;
                pw[(PARAM_TEX + 16 * (MFCS_MAX_TEXTURES + t)) / 4 + 1] = ft->height;
                pw[(PARAM_TEX + 16 * (MFCS_MAX_TEXTURES + t)) / 4 + 2] = tex_row(ft, 0);
                pw[(PARAM_TEX + 16 * (MFCS_MAX_TEXTURES + t)) / 4 + 3] = ft->layers > 1 ? ft->layers : 1;
            }
            for (uint32_t sl = 0; sl < nslots; sl++) {
                if (!(v->mip_used & (1u << sl))) continue;
                const struct mfcs_texture *bt =
                    sl < MFCS_MAX_TEXTURES ? &st->fs.textures[sl] : &st->vs.textures[sl - MFCS_MAX_TEXTURES];
                if (!bt->handle) continue; /* unbound: zeros (reads of it are zero) */
                const uint32_t lvls =
                    bt->levels > 1 ? (bt->levels < MFCS_MAX_LEVELS ? bt->levels : MFCS_MAX_LEVELS) : 1;
                uint32_t *mt = &pw[(RP_MIP_TABLE + sl * RP_MIP_SLOT_BYTES) / 4];
                for (uint32_t l = 0; l < MFCS_MAX_LEVELS; l++) {
                    const uint32_t cl = l < lvls ? l : lvls - 1u;
                    mt[l * 4 + 0] = bt->width >> cl ? bt->width >> cl : 1;
                    mt[l * 4 + 1] = bt->height >> cl ? bt->height >> cl : 1;
                    mt[l * 4 + 2] = tex_row(bt, cl);
                    mt[l * 4 + 3] =
                        cl == 0
                            ? 0
                            : (bt->level_offset[cl] >= bt->offset ? bt->level_offset[cl] - bt->offset : 0);
                }
                mt[15 * 4] = lvls - 1u;
            }
            ubos[MFCS_PARAM_UBO] = tb;
            offs[MFCS_PARAM_UBO] = toff;
            ps->param_ubo_dirty = false;
            ps->last_param_ubo_bo = tb;
            ps->last_param_ubo_off = toff;
            ps->last_param_bytes = pbytes;
            ps->last_param_base_vertex = cur_bv;
            ps->last_param_stencil_bit = cur_sb;
            ps->last_param_mip_used = v->mip_used;
            ps->last_param_vs_tex_gen = st->vs.tex_gen;
            ps->last_param_fs_tex_gen = st->fs.tex_gen;
        }
    }
    uint32_t copied = 0;
    for (uint32_t u = 0; u < v->nunits; u++) {
        const uint32_t t = v->units[u].tex;
        const struct fmt_desc *f = fmt_lookup(st->fs.textures[t].pixel_format);
        enum mf_format mf;
        uint8_t sw[4];
        bool is32 = true;
        if (f && tmu_format(f, &mf, sw, &is32) && !is32) copied |= 1u << t;
    }
    copied &= p->fs.tmu_tex_mask & ~key.raster_fragment_mask;
    if (!rp_bind_stage(ps, p, &p->vs, &st->vs, 0, 0, RP_UBO_VS_TEX, 0, ubos, offs, "vertex", err, err_size) ||
        !rp_bind_stage(ps, p, &p->fs, &st->fs, 1, RP_UBO_FS_BUF, RP_UBO_FS_TEX, copied, ubos, offs,
                       "fragment", err, err_size))
        goto out_free;

    struct mf_draw d;
    memset(&d, 0, sizeof(d));
    d.pipeline = &v->rp;
    d.ubos = ubos;
    d.ubo_offsets = offs;
    d.ubo_count = RP_NUM_UBOS;
    if (g_log) {
        char tl[256];
        size_t n = 0;
        tl[0] = 0;
        for (unsigned t = 0; t < MFCS_MAX_TEXTURES && n < sizeof(tl) - 48; t++)
            if (p->fs.tex_mask & (1u << t))
                n += (size_t)snprintf(tl + n, sizeof(tl) - n, " t%u:%u/%ux%u", t,
                                      st->fs.textures[t].pixel_format, st->fs.textures[t].width,
                                      st->fs.textures[t].height);
        logf_("mfrp:  draw %s v%u (%u vertices, %u instances) fs textures%s", p->name, v->serial,
              dr->vertex_count, dr->instance_count, tl);
        logf_("mfrp:   viewport %.1f,%.1f %.1fx%.1f, scissor %s%u,%u %ux%u", st->viewport[0], st->viewport[1],
              st->viewport[2], st->viewport[3], st->has_scissor ? "" : "off ", st->scissor[0], st->scissor[1],
              st->scissor[2], st->scissor[3]);
        for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++)
            if (key.raster_fragment_mask & (1u << t))
                logf_("mfrp:   tex %u (handle %u) is read from memory%s", t, st->fs.textures[t].handle,
                      (self_reads & (1u << t)) ? ": it is a colour attachment of this pass" : "");
            else if ((p->fs.tex_mask & (1u << t)) && rp_is_attachment(ps, &st->fs.textures[t]))
                logf_("mfrp:   tex %u (handle %u) is a colour attachment of this pass, %s: copied", t,
                      st->fs.textures[t].handle,
                      st->copy_self_reads                  ? "selfcopy"
                      : (p->fs.own_pixel_mask & (1u << t)) ? "multisampled or layered"
                                                           : "not only read at the pixel");
    }
    struct mf_draw_rt rts[MF_MAX_RTS];
    memset(rts, 0, sizeof(rts));
    for (unsigned i = 0; i < p->nrt; i++) {
        const struct mfrp_color_desc *c = &p->color[i];
        if (!c->pixel_format) continue;
        rts[i].write_mask = (uint8_t)(((c->write_mask >> 3) & 1) | ((c->write_mask >> 1) & 2) |
                                      ((c->write_mask << 1) & 4) | ((c->write_mask << 3) & 8));
        if (p->rt_fmt[i] == MF_FORMAT_BGR10_XR) rts[i].write_mask = (c->write_mask & 14u) ? 1 : 0;
        if (stencil_bit >= 0) {
            rts[i].write_mask = 0;
            continue;
        }
        rts[i].blend = c->blend != 0;
        rts[i].src_rgb = rp_blend_factor(c->src_rgb);
        rts[i].dst_rgb = rp_blend_factor(c->dst_rgb);
        rts[i].mode_rgb = c->op_rgb;
        rts[i].src_a = rp_blend_factor(c->src_a);
        rts[i].dst_a = rp_blend_factor(c->dst_a);
        rts[i].mode_a = c->op_a;
    }
    if (ps->job.nrt < p->nrt) {
        snprintf(err, err_size, "%s: pipeline has %u colour attachments, the pass %u", p->name, p->nrt,
                 ps->job.nrt);
        goto out_free;
    }
    d.rt = rts;
    d.has_blend_color = st->has_blend_color;
    memcpy(d.blend_color, st->blend_color, sizeof(d.blend_color));
    d.vp_x = (float)st->viewport[0];
    d.vp_y = (float)st->viewport[1];
    d.vp_w = (float)st->viewport[2];
    d.vp_h = (float)st->viewport[3];
    d.vp_zmin = (float)st->viewport[4];
    d.vp_zmax = (float)st->viewport[5];
    if (st->has_scissor && (!st->scissor[2] || !st->scissor[3])) {
        ret = 1; /* empty scissor rectangle: the draw covers no pixels */
        goto out_free;
    }
    if (st->has_scissor) {
        d.has_scissor = true;
        d.sc_x0 = st->scissor[0];
        d.sc_y0 = st->scissor[1];
        d.sc_x1 = st->scissor[0] + st->scissor[2];
        d.sc_y1 = st->scissor[1] + st->scissor[3];
    }
    d.cull_mode = st->cull_mode == 1 ? MF_CULL_FRONT : st->cull_mode == 2 ? MF_CULL_BACK : MF_CULL_NONE;
    d.front_ccw = st->winding == 1;
    if (ps->job.has_zs) {
        /* without a depth (stencil) attachment Metal does no depth (stencil) test */
        d.depth_enable = ps->has_depth && (st->depth_compare != 7 || st->depth_write);
        d.depth_write = d.depth_enable && st->depth_write;
        d.depth_func = st->depth_compare;
        d.depth_clamp = st->depth_clamp;
        d.depth_bias_enable = st->depth_bias != 0.0f || st->depth_slope != 0.0f;
        d.depth_bias_units = st->depth_bias;
        d.depth_bias_factor = st->depth_slope;
        d.depth_bias_limit = st->depth_bias_clamp;
        /* the bounds apply to the depth attachment's contents: none without one (as the depth test) */
        d.depth_bounds_enable = ps->has_depth && st->depth_bounds;
        d.depth_bounds_min = st->depth_bounds_min;
        d.depth_bounds_max = st->depth_bounds_max;
        d.stencil_enable = ps->has_stencil && st->stencil_enabled;
        if (d.stencil_enable) {
            const struct mfrp_stencil_face *sf[2] = {&st->stencil_front, &st->stencil_back};
            struct mf_stencil_face *df[2] = {&d.stencil_front, &d.stencil_back};
            const uint32_t ref[2] = {st->stencil_ref_front, st->stencil_ref_back};
            for (int i = 0; i < 2; i++) {
                df[i]->func = sf[i]->compare;
                df[i]->fail_op = rp_stencil_op(sf[i]->fail);
                df[i]->depth_fail_op = rp_stencil_op(sf[i]->depth_fail);
                df[i]->pass_op = rp_stencil_op(sf[i]->pass);
                df[i]->compare_mask = sf[i]->read_mask;
                df[i]->write_mask = sf[i]->write_mask;
                df[i]->ref = (uint8_t)ref[i];
            }
            d.stencil_two_sided = memcmp(df[0], df[1], sizeof(*df[0])) != 0;
        }
    }
    d.prim_type = prim;
    d.wireframe = st->fill_lines;
    d.discard = p->discard;
    d.first_vertex = dr->vertex_start;
    d.vertex_count = dr->vertex_count;
    d.instance_count = dr->instance_count;
    d.first_instance = dr->base_instance;
    d.base_vertex = dr->base_vertex;
    d.provoking_first = true; /* Metal: the first vertex of a primitive provides [[flat]] values */
    if (dr->indexed) {
        if (!dr->index.handle) {
            snprintf(err, err_size, "%s: index buffer has no GPU memory", p->name);
            goto out_free;
        }
        d.index_bo = rp_wrap_buffer(ps, &dr->index, true);
        d.index_offset = dr->index.offset;
        d.index_buffer_size = dr->index.size;
        d.index_type = dr->index_type == 1 ? MF_INDEX_U32 : MF_INDEX_U16;
        /* Metal restarts line and triangle strips at index 0xFFFF / 0xFFFFFFFF */
        d.primitive_restart = dr->primitive == 2 || dr->primitive == 4;
    }
    /* vertex attributes: Metal buffer slot -> vertex buffer slot (main + extra) */
    {
        int slot_buf[MF_MAX_VBS];
        for (int k = 0; k < MF_MAX_VBS; k++)
            slot_buf[k] = -1;
        for (unsigned i = 0; i < p->nattrs; i++) {
            const unsigned bi = p->attr_buf[i];
            int s = -1;
            for (int k = 0; k < MF_MAX_VBS; k++)
                if (slot_buf[k] == (int)bi || slot_buf[k] < 0) {
                    s = k;
                    break;
                }
            if (s < 0) {
                snprintf(err, err_size, "%s: attributes from more than %d vertex buffers", p->name,
                         MF_MAX_VBS);
                goto out_free;
            }
            const struct mfcs_buffer *bb = &st->vs.buffers[bi];
            struct mf_vertex_buffer *vb = s == 0 ? &d.vb : &d.extra_vbs[s - 1];
            if (slot_buf[s] < 0) {
                slot_buf[s] = (int)bi;
                if (bb->bytes && bb->bytes_len) {
                    struct mf_bo *bo;
                    uint32_t off;
                    void *dst = rp_alloc(ps, bb->bytes_len, &bo, &off);
                    if (!dst) {
                        snprintf(err, err_size, "%s: out of upload memory", p->name);
                        goto out_free;
                    }
                    memcpy(dst, bb->bytes, bb->bytes_len);
                    vb->bo = bo;
                    vb->offset = off;
                } else if (bb->handle) {
                    vb->bo = rp_wrap_buffer(ps, bb, true);
                    vb->offset = bb->offset;
                } else {
                    snprintf(err, err_size, "%s: vertex buffer %u is not bound", p->name, bi);
                    goto out_free;
                }
                /* a dynamic layout: the binding's attributeStride (before, 0xffffffff from
             * MTLBufferLayoutStrideDynamic went to the attribute record) */
                vb->stride =
                    p->layout[bi].stride == MFRP_STRIDE_DYNAMIC ? bb->attr_stride : p->layout[bi].stride;
                if (s == 0) g_last_vb_stride = vb->stride;
            }
            d.attr_vb[i] = (uint8_t)s;
            d.attr_offsets[i] = p->attr_off[i];
            d.attr_type[i] = p->attr_type[i];
            d.attr_divisor[i] = p->layout[bi].step_function == 2
                                    ? (p->layout[bi].step_rate ? p->layout[bi].step_rate : 1)
                                    : 0;
        }
    }
    /* A draw that would not fit the current job (buffer list, control list
    * space, sampled-texture copies) goes to the next job. Reserve one BO
    * per transient aspect for storage across a split. The draw's
    * texture copies are counted before they are made: a split frees the
    * finished job's copies. */
    uint32_t pre_split_new_bos = 0;
    bool pre_split_new_bos_valid = false;
    {
        const uint32_t budget = MF_MAX_JOB_BOS - (ps->has_depth && !ps->zs[0].surf.bo) -
                                (ps->has_stencil && !ps->zs[1].surf.bo) - (ps->count_entry != 0);
        if (ps->job.draw_count) {
            pre_split_new_bos = mf_job_draw_new_bos(&ps->job, &d);
            pre_split_new_bos_valid = true;
            const bool resources =
                ps->job.bo_count + pre_split_new_bos + rp_new_shadow_bos(ps, st, v) > budget ||
                ps->nshadow + v->nunits > RP_MAX_SHADOWS;
            if (resources || !mf_job_has_room(&ps->job, 8192, rp_indirect_room(ps))) {
                if (!rp_split(ps, resources ? MF_RP_RESOURCE : MF_RP_LIST, err, err_size)) goto out_free;
                pre_split_new_bos_valid = false;
            }
        }
    }
    for (uint32_t u = 0; u < v->nunits; u++) {
        const struct rp_unit *un = &v->units[u];
        const struct mfcs_texture *bt = &st->fs.textures[un->tex];
        const struct fmt_desc *f = fmt_lookup(bt->pixel_format);
        enum mf_format mf;
        uint8_t sw[4];
        bool is32;
        if (!bt->handle || !f || !tmu_format(f, &mf, sw, &is32)) {
            snprintf(err, err_size, "%s: texture %u changed format", p->name, un->tex);
            goto out_free;
        }
        struct mf_texture_binding *tb = &d.textures[u];
        const struct sampler_key *sk = un->smp == 0xff ? NULL : &fs_smp_full[un->smp];
        if (g_log) {
            logf_("mfrp:   unit %u: tex %u fmt %u %ux%u pitch %u off %u handle %u, smp %d min %d mag %d addr "
                  "%d/%d norm %d",
                  u, un->tex, bt->pixel_format, bt->width, bt->height, bt->pitch, bt->offset, bt->handle,
                  un->smp == 0xff ? -1 : un->smp, sk ? sk->min_linear : -1, sk ? sk->mag_linear : -1,
                  sk ? sk->addr_s : -1, sk ? sk->addr_t : -1, sk ? sk->normalized : -1);
        }
        struct mfcs_texture bt_eff = *bt;
        if (!p->fs.read_only) bt_eff.owned_bo = 0;
        if (un->smp != 0xff && (!sk || sk->mip == 0) && bt_eff.levels > 1) bt_eff.levels = 1;
        const uint32_t copies = ps->nshadow;
        tb->surface = rp_shadow(ps, &bt_eff, mf, err, err_size);
        if (!tb->surface) goto out_free;
        if (g_log)
            logf_("mfrp:   unit %u reads va 0x%x+%u, %u level(s), gen %llu, mip %d: %s", u, bt->va,
                  bt->offset, bt_eff.levels, (unsigned long long)bt->gen, sk ? sk->mip : -1,
                  ps->nshadow == copies           ? "the copy this pass already has"
                  : ps->shadow[copies].needs_copy ? "copied before the job runs"
                                                  : "a cached copy of this generation");
        rp_sampler_state(tb, sk);
        tb->swizzle_explicit = true;
        swz_compose(sw, swz_norm(bt->swizzle));
        memcpy(tb->swizzle, sw, 4);
    }
    d.num_textures = v->nunits;
    if (!mf_job_has_room(&ps->job, 8192, rp_indirect_room(ps))) {
        snprintf(err, err_size, "%s: draw too large for one GPU job", p->name);
        goto out_free;
    }
    /* Skip the second O(N) BO scan when rp_split() did not fire and even the upper bound
     * (pre_split_new_bos + v->nunits texture BOs) fits comfortably within MF_MAX_JOB_BOS. */
    if (!pre_split_new_bos_valid || ps->job.bo_count + pre_split_new_bos + v->nunits > MF_MAX_JOB_BOS) {
        const uint32_t nb = mf_job_draw_new_bos(&ps->job, &d);
        if (ps->job.bo_count + nb > MF_MAX_JOB_BOS) {
            snprintf(err, err_size, "%s: one draw references %u buffers; a V3D job takes at most %u", p->name,
                     ps->job.bo_count + nb, MF_MAX_JOB_BOS);
            goto out_free;
        }
    }
    if (!rp_emit_count(ps)) {
        snprintf(err, err_size, "%s: out of memory for occlusion counters", p->name);
        goto out_free;
    }
    if (!mf_job_draw(&ps->job, &d)) {
        snprintf(err, err_size, "%s: draw encoding failed", p->name);
        goto out_free;
    }
    mf_job_cover(&ps->job, &ps->job.last_clip, 1, NULL, 0); /* (only with tile_cover) */
    if (!p->vs.read_only || !p->fs.read_only) ps->writes_memory = true;
    if (p->qc_fixed_position && ps->job.draw_count <= ARRAY_SIZE(ps->qc) && ps->njobs == 1 &&
        (dr->primitive == 3 || dr->primitive == 4) && !dr->vertex_start && !dr->base_vertex &&
        !dr->base_instance && dr->instance_count == 1 && dr->vertex_count >= 3 && dr->vertex_count <= 192 &&
        (!dr->indexed || dr->index_type <= 1) && d.vb.stride == 48 && d.vp_x == 0 && d.vp_y == 0 &&
        d.vp_w == ps->width && d.vp_h == ps->height && ubos[2] && ubos[2] != ps->zero_bo &&
        (!st->vs.buffers[2].bytes || st->vs.buffers[2].bytes_len >= 64)) {
        ps->qc[ps->job.draw_count - 1] = (struct rp_qc_bounds){
            .strip = dr->primitive == 4,
            .vertex = d.vb.bo,
            .matrix = ubos[2],
            .index = d.index_bo,
            .voff = d.vb.offset,
            .moff = offs[2],
            .ioff = d.index_offset,
            .n = dr->vertex_count,
            .index_bytes = dr->indexed ? (dr->index_type ? 4u : 2u) : 0,
            .vertex_bytes = st->vs.buffers[1].bytes ? st->vs.buffers[1].bytes_len : st->vs.buffers[1].size};
    } else if (ps->njobs == 1 && ps->job.draw_count && ps->job.draw_count <= ARRAY_SIZE(ps->qc) &&
               p->vs.read_only && p->fs.read_only) {
        rp_record_clip(ps, &ps->qc[ps->job.draw_count - 1], &d);
    }
    ret = 1;
out_free:
out:
    if (!ret) {
        ps->failed = true;
        logf_("mfrp: draw failed: %s", err);
    }
    pthread_mutex_unlock(&g_lock);
    return ret;
}

/* A fragment function with a [[stencil]] output (WebGL's blit of depth and stencil). What is drawn is
 * exact when the stencil value replaces what is there and no two triangles of the draw overlap. */
static int rp_draw_stencil(struct mfrp_pass *ps, const struct mfrp_draw_state *st, const struct mfrp_draw *dr,
                           char *err, size_t err_size) {
    struct mfrp_draw_state s = *st;
    const bool on = ps->has_stencil && st->stencil_enabled;
    const struct mfrp_stencil_face *f[2] = {&st->stencil_front, &st->stencil_back};
    for (unsigned i = 0; on && i < 2; i++)
        if (f[i]->compare != 7 || f[i]->pass != 2 || (ps->has_depth && st->depth_compare != 7) ||
            st->depth_bounds || dr->primitive < 3 || dr->vertex_count > 6 || dr->instance_count != 1) {
            snprintf(
                err, err_size,
                "%s: a [[stencil]] output is only supported where it replaces the stencil of at most two "
                "triangles, without depth or stencil tests",
                st->pipeline->name);
            return 0;
        }
    s.stencil_ref_front = s.stencil_ref_back = 0;
    if (!rp_draw(ps, &s, dr, -1, err, err_size) || !on) return !err[0];
    s.stencil_ref_front = s.stencil_ref_back = 0xff;
    s.depth_write = 0;
    /* the first draw has counted the samples */
    const uint32_t count_entry = ps->count_entry;
    ps->count_entry = 0;
    int ok = 1;
    for (int bit = 0; bit < 8 && ok; bit++) {
        s.stencil_front.write_mask = st->stencil_front.write_mask & (1u << bit);
        s.stencil_back.write_mask = st->stencil_back.write_mask & (1u << bit);
        if (!s.stencil_front.write_mask && !s.stencil_back.write_mask) continue;
        ok = rp_draw(ps, &s, dr, bit, err, err_size);
    }
    ps->count_entry = count_entry;
    return ok;
}

int mfrp_draw(struct mfrp_pass *ps, const struct mfrp_draw_state *st, const struct mfrp_draw *dr, char *err,
              size_t err_size) {
    err[0] = 0;
    if (ps && st->pipeline && dr->vertex_count && dr->instance_count) {
        if (!rp_ensure_translated(st->pipeline, err, err_size)) return 0;
        if (st->pipeline->fs.info.writes_stencil) return rp_draw_stencil(ps, st, dr, err, err_size);
    }
    return rp_draw(ps, st, dr, -1, err, err_size);
}

/* Consult exactly the bytes the GPU reads: arena uploads for setBytes,
 * otherwise a retained, uploaded WS mirror. Never inspect a live host binding. */
static const uint8_t *rp_qc_input(const struct mf_bo *bo, uint32_t off, uint32_t need, mfrp_ws_lookup lookup,
                                  void *ctx) {
    if (!bo) return NULL;
    size_t n = bo->size;
    const uint8_t *map = bo->map ? bo->map : lookup(ctx, bo->handle, bo->offset, &n);
    return map && off <= n && need <= n - off ? map + off : NULL;
}

/* Keep a separate extent for each triangle in a list. A strip uses one
 * conservative extent. Coordinates refer to uploaded data, including indices. */
static bool rp_cover_draw(struct mfrp_pass *ps, const struct rp_qc_bounds *q, mfrp_ws_lookup lookup,
                          void *ctx) {
    if (q->clip.x1) {
        mf_job_cover(&ps->job, &q->clip, 1, NULL, 0);
        return true;
    }
    if (!q->n) return false;
    const uint8_t *vp = rp_qc_input(q->vertex, q->voff, q->vertex_bytes, lookup, ctx);
    const uint8_t *mp = rp_qc_input(q->matrix, q->moff, 64, lookup, ctx);
    const uint8_t *ip = rp_qc_input(q->index, q->ioff, q->index_bytes * q->n, lookup, ctx);
    if (!vp || !mp || (q->index_bytes && !ip)) return false;
    float m[16];
    memcpy(m, mp, sizeof(m));
    /* Require an affine 2D transform with exactly unit w. No perspective
    * division or positional displacement by z. */
    if (m[3] != 0 || m[7] != 0 || m[11] != 0 || m[15] != 1 || m[8] != 0 || m[9] != 0) return false;
    for (unsigned j = 0; j < 16; ++j)
        if (!(m[j] >= -8 && m[j] <= 8)) return false;
    struct mf_rect rects[64];
    unsigned count = 0;
    double lo[2] = {0}, hi[2] = {0};
    for (unsigned i = 0; i < q->n; ++i) {
        uint32_t ix = i;
        if (ip) {
            ix = 0;
            memcpy(&ix, ip + i * q->index_bytes, q->index_bytes);
            if (ix == (q->index_bytes == 2 ? 0xffffu : 0xffffffffu)) return false;
        }
        const uint64_t off = 48ull * ix;
        if (off + 16 > q->vertex_bytes) return false;
        float v[4];
        memcpy(v, vp + off, sizeof(v));
        /* Bound source magnitudes as well as products. Flush-to-zero of
       * tiny scales cannot move a vertex by a pixel in this domain. */
        if (v[3] != 1 || !(v[0] >= -65536 && v[0] <= 65536 && v[1] >= -65536 && v[1] <= 65536 &&
                           v[2] >= -8192 && v[2] <= 8192))
            return false;
        for (unsigned j = 0; j < 2; ++j) {
            const double a = (double)m[j] * v[0], b = (double)m[j + 4] * v[1];
            if (!(a >= -8 && a <= 8 && b >= -8 && b <= 8)) return false;
            const double clip = a + b + m[j + 12];
            if (!(clip >= -2 && clip <= 2)) return false;
            const double pos = j ? (1 - clip) * 0.5 * ps->height : (1 + clip) * 0.5 * ps->width;
            if (i == 0 || (!q->strip && i % 3 == 0)) {
                lo[j] = hi[j] = pos;
            } else {
                if (pos < lo[j]) lo[j] = pos;
                if (pos > hi[j]) hi[j] = pos;
            }
        }
        if (q->strip ? i + 1 == q->n : i % 3 == 2) {
            /* Absolute terms sum to at most 24, hence float rounding is
          * below 24*4*2^-23*4096 < 0.05 pixels. Round outward and pad
          * for viewport conversion and subpixel rasterization. */
            rects[count++] =
                (struct mf_rect){(int)(lo[0] - 2), (int)(lo[1] - 2), (int)(hi[0] + 3), (int)(hi[1] + 3)};
        }
    }
    mf_job_cover(&ps->job, rects, count, NULL, 0);
    return true;
}

void mfrp_ws_bound_draws(struct mfrp_pass *ps, mfrp_ws_lookup lookup, void *ctx) {
    if (!ps || !lookup || ps->failed || ps->njobs != 1 || !ps->job.draw_count ||
        ps->job.draw_count > ARRAY_SIZE(ps->qc) || ps->nrt != 1 || ps->samples != 1 || ps->layers != 1 ||
        ps->zs_on || !ps->job.render_bbox_only || ps->width > 8192 || ps->height > 8192)
        return;
    struct mf_job *job = &ps->job;
    job->tile_cover = true;
    for (unsigned i = 0; i < job->draw_count; ++i) {
        if (!rp_cover_draw(ps, &ps->qc[i], lookup, ctx)) {
            job->tile_cover = false;
            return;
        }
    }
    if (mf_perf_tracing())
        mf_perf_trace("Q%u/b%u,%u,%u,%u", job->draw_count, job->bb_x0, job->bb_y0, job->bb_x1, job->bb_y1);
}

uint32_t mfrp_debug_pass_barriers(const struct mfrp_pass *ps) {
    return ps ? ps->barriers : 0;
}

int mfrp_pass_barrier(struct mfrp_pass *ps, char *err, size_t err_size) {
    err[0] = 0;
    if (!ps) {
        snprintf(err, err_size, "barrier outside a render pass");
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    int ok = !ps->failed;
    if (!ok) snprintf(err, err_size, "barrier in a render pass that has failed");
    /* nothing drawn in this job since the last one: nothing to make visible */
    else if (ps->job.draw_count) {
        ok = rp_split(ps, MF_RP_BARRIER, err, err_size);
        if (ok)
            ps->barriers++;
        else
            ps->failed = true;
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int mfrp_pass_set_zs_store(struct mfrp_pass *ps, uint8_t stencil, uint8_t store) {
    if (!ps || stencil > 1 || (store && (!ps->zs[stencil].surf.bo || ps->zs_scratch[stencil]))) return 0;
    ps->zs[stencil].store = ps->job.zs[stencil].store = store != 0;
    return 1;
}

int mfrp_pass_set_color_store(struct mfrp_pass *ps, unsigned index, uint8_t store, uint8_t resolve, char *err,
                              size_t err_size) {
    err[0] = 0;
    if (!ps || index >= ps->nrt || !ps->rts[index].surf.bo) {
        snprintf(err, err_size, "store action for colour attachment %u, which the pass does not have", index);
        return 0;
    }
    if (resolve && !ps->resolve_surf[index].bo) {
        snprintf(err, err_size, "colour attachment %u: multisample resolve without a resolve texture", index);
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    /* the pass's targets (later jobs) and its current job (stores are emitted at mf_job_end) */
    ps->rts[index].store = store != 0;
    if (resolve)
        ps->rts[index].resolve = ps->resolve_surf[index];
    else
        memset(&ps->rts[index].resolve, 0, sizeof(ps->rts[index].resolve));
    if (index < ps->job.nrt) {
        ps->job.rt[index].store = store != 0;
        /* (its BO joins the job's list when the store packet is emitted, mfv3d_cl.h) */
        ps->job.rt[index].resolve = ps->rts[index].resolve;
    }
    pthread_mutex_unlock(&g_lock);
    return 1;
}

/* ---- passmerge: passes kept back for a later part (mfrp_pass_resume) ---- */

/* Limits for another part: a job that outgrows its lists or its buffer table ends in the middle
 * of a pass, which costs more than a job of its own. */
#define RP_KEEP_DRAWS 512u
#define RP_KEEP_BOS (MF_MAX_JOB_BOS * 5u / 8u)
#define RP_KEEP_SHADOWS (RP_MAX_SHADOWS / 2u)
#define RP_KEEP_ARENAS 16u
#define RP_KEEP_SHADOW_BYTES (32u << 20)

void mfrp_set_merge(int flags) {
    __atomic_store_n(&g_rp_merge, flags, __ATOMIC_RELAXED);
}

void mfrp_merge_stats(struct mfrp_merge_stats *out) {
    pthread_mutex_lock(&g_lock);
    *out = g_merge;
    pthread_mutex_unlock(&g_lock);
    struct mf_waitstat w;
    mf_waitstat_get(&w);
    out->jobs = w.jobs[MF_JOB_PASS];
    out->px = w.px[MF_JOB_PASS];
    out->px_loaded = w.px2[MF_JOB_PASS];
    out->compute = w.jobs[MF_JOB_COMPUTE];
}

const char *mfrp_run_reason_name(unsigned r) {
    static const char *const n[MFRP_RUN_REASONS] = {"finish",  "read",  "write", "cpu",   "compute",
                                                    "barrier", "split", "full",  "memory"};
    return r < MFRP_RUN_REASONS ? n[r] : "?";
}

const char *mfrp_alone_reason_name(unsigned r) {
    static const char *const n[MFRP_ALONE_REASONS] = {"off",     "sync",  "targets", "writes", "self-read",
                                                      "counted", "split", "mips",    "format"};
    return r < MFRP_ALONE_REASONS ? n[r] : "?";
}

static struct mfrp_pass *rp_unkeep_locked(unsigned i) {
    struct mfrp_pass *ps = kept[i];
    --kept_count;
    memmove(kept + i, kept + i + 1, (kept_count - i) * sizeof(kept[0]));
    return ps;
}

/* Submits a kept pass. Its copies are queued and its uploads done, and the shadows of its target
 * were dropped when it ended: newer ones belong to passes that come after it. */
static bool rp_run_kept_locked(unsigned i, enum mfrp_run_reason why, uint64_t *receipt) {
    struct mfrp_pass *ps = rp_unkeep_locked(i);
    struct mfrp_ticket *ticket = ps->ticket;
    struct mf_submit_cl sub;
    const uint64_t t0 = mf_perf_now_ns();
    g_merge.run[why]++;
    if (!ps->part) ps->job.tile_cover = false;
    const bool ok = mf_job_end(&ps->job, &sub) && rp_submit_render(ps, &sub, true);
    mf_perf_record_mfrp(mf_perf_now_ns() - t0, ok ? &ps->job : NULL, MF_RP_FINAL,
                        ps->receipt ? in_flight_count : 0);
    if (!ok) {
        logf_("mfrp: a kept pass failed (kr 0x%x)", rp_last_kr());
        shadow_cache_invalidate_locked(ps->rts[0].surf.bo->handle, rp_target_sid(ps, ps->rts[0].surf.bo));
        __atomic_store_n(&ticket->failed, 1, __ATOMIC_RELEASE);
    }
    __atomic_sub_fetch(&ticket->kept, 1u, __ATOMIC_RELEASE);
    if (receipt) *receipt = ps->receipt;
    if (!ps->receipt) rp_pass_free_locked(ps);
    return ok;
}

static void rp_run_all_kept_locked(enum mfrp_run_reason why) {
    while (kept_count)
        (void)rp_run_kept_locked(0, why, NULL);
}

static bool rp_same_memory(const struct mf_bo *a, const struct mf_bo *b) {
    return a->handle == b->handle || (a->alias && a->alias == b->alias) ||
           (a->surface_id && a->surface_id == b->surface_id);
}

/* What the current part of 'ps' needs 'on' to run first for, or MFRP_RUN_REASONS. The parts of
 * 'ps' before were looked at when they ended, against the passes kept then, and as passes that were
 * kept themselves against the later ones. */
static enum mfrp_run_reason rp_depends(const struct mfrp_pass *ps, const struct mfrp_pass *on) {
    const struct mf_bo *target = on->rts[0].surf.bo;
    enum mfrp_run_reason why = MFRP_RUN_REASONS;
    for (const struct rp_chunk *c = ps->wraps; c; c = c->next)
        for (uint32_t b = 0; b < c->used; ++b) {
            const struct mf_bo *bo = &c->bo[b];
            if (bo->part != ps->part) continue;
            const bool writes = rp_writes(ps, bo);
            if (rp_same_memory(bo, target)) {
                if (!writes || ps->reads_target) return MFRP_RUN_READ;
                why = MFRP_RUN_WRITE;
            }
            for (const struct rp_chunk *k = writes ? on->wraps : NULL; k; k = k->next)
                for (uint32_t j = 0; j < k->used; ++j)
                    if (!k->bo[j].copied && rp_same_memory(bo, &k->bo[j])) why = MFRP_RUN_WRITE;
        }
    return why;
}

/* ps samples the target of kept pass 'on' through a tiled copy that has not been made yet: the job makes
 * it, instead of a copy job that reads the picture back. Only the last pass to write there can be kept,
 * so the copy job would have read exactly what this one stores. */
static struct rp_shadow *rp_store_shadow_locked(struct mfrp_pass *ps, struct mfrp_pass *on) {
    const struct mf_surface *t = &on->rts[0].surf;
    if (!(__atomic_load_n(&g_rp_merge, __ATOMIC_RELAXED) & MFRP_MERGE_STORES) || !rp_ordered()) return NULL;
    /* its own format conversion: what the TLB packs is not proven to be what it was given */
    if (t->format == MF_FORMAT_BGR10_XR) return NULL;
    for (uint32_t i = ps->nshadow_copied; i < ps->nshadow; i++) {
        struct rp_shadow *sh = &ps->shadow[i];
        const struct mf_bo *src = sh->src.bo;
        if (sh->needs_copy && sh->levels == 1 && sh->dst.bo->no_sync && src && src->handle == t->bo->handle &&
            src->offset + sh->src.offset == t->bo->offset + t->offset && sh->src.stride == t->stride &&
            sh->src.format == t->format && mf_job_copy_rt0(&on->job, &sh->dst))
            return sh;
    }
    return NULL;
}

/* The kept passes that have to run before 'ps' copies its textures and runs or is kept itself. */
static void rp_run_needed_locked(struct mfrp_pass *ps) {
    for (unsigned i = 0; i < kept_count;) {
        const enum mfrp_run_reason why = rp_depends(ps, kept[i]);
        if (why == MFRP_RUN_REASONS)
            i++;
        else {
            struct rp_shadow *sh = why == MFRP_RUN_READ ? rp_store_shadow_locked(ps, kept[i]) : NULL;
            uint64_t receipt = 0;
            if (!rp_run_kept_locked(i, why, &receipt) || !sh) continue;
            sh->needs_copy = false;
            if (sh->cache_ent) {
                sh->cache_ent->dirty_levels &= ~1u;
                sh->cache_ent->valid = true;
            }
            /* the job writes the copy: should ps be given up, its memory is free after this */
            if (receipt) ps->copy_receipt = receipt;
            g_merge.copies_saved++;
        }
    }
}

/* The tile buffer holds exactly what memory does, so that a pass that goes on there sees the pixels one
 * that loads them does. Not where it has more precision, or channels that memory does not keep. */
static bool rp_tile_exact(enum mf_format f) {
    return f == MF_FORMAT_RGBA8_UNORM || f == MF_FORMAT_BGRA8_UNORM || f == MF_FORMAT_RGBA16F ||
           f == MF_FORMAT_BGR10_XR;
}

/* MFRP_ALONE_REASONS: the pass can be kept back. */
static enum mfrp_alone_reason rp_alone(const struct mfrp_pass *ps, bool mips) {
    const struct mf_rt_target *rt = &ps->rts[0];
    if (!rp_merges() || g_fold.fold || ps->output.mark) return MFRP_ALONE_OFF;
    if (ps->failed || ps->job.failed || ps->njobs != 1) return MFRP_ALONE_SPLIT;
    if (ps->nrt != 1 || ps->samples != 1 || ps->layers != 1 || ps->zs_on || !rt->surf.bo || !rt->store ||
        rt->resolve.bo || ps->resolve_surf[0].bo)
        return MFRP_ALONE_TARGETS;
    if (!rp_tile_exact(rt->surf.format)) return MFRP_ALONE_FORMAT;
    if (ps->writes_memory) return MFRP_ALONE_WRITES;
    if (ps->reads_target) return MFRP_ALONE_SELF;
    if (ps->ncounters || ps->ncounts_out) return MFRP_ALONE_COUNTED;
    if (!ps->ticket) return MFRP_ALONE_SYNC;
    return mips ? MFRP_ALONE_MIPS : MFRP_ALONE_REASONS;
}

static void rp_keep_locked(struct mfrp_pass *ps) {
    if (kept_count == RP_MAX_KEPT) (void)rp_run_kept_locked(0, MFRP_RUN_FULL, NULL);
    ps->prepare_split = NULL; /* its encoder goes */
    ps->prepare_ctx = NULL;
    __atomic_add_fetch(&ps->ticket->kept, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&ps->ticket->queued, 1u, __ATOMIC_RELAXED);
    kept[kept_count++] = ps;
    g_merge.kept++;
}

static bool rp_full(const struct mfrp_pass *ps) {
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < ps->nshadow; i++)
        bytes += ps->shadow[i].dst.bo->size;
    return ps->job.draw_count >= RP_KEEP_DRAWS || ps->job.bo_count > RP_KEEP_BOS ||
           ps->nshadow > RP_KEEP_SHADOWS || ps->narena > RP_KEEP_ARENAS || bytes > RP_KEEP_SHADOW_BYTES ||
           ps->part == UINT16_MAX ||
           !mf_job_has_room(&ps->job, ps->job.bcl.size / 2, ps->job.indirect.size / 2);
}

struct mfrp_pass *mfrp_pass_resume(const struct mfrp_pass_desc *d, const struct mfrp_ticket *ticket) {
    const struct mfrp_attachment *a = &d->color[0];
    pthread_mutex_lock(&g_lock);
    struct mfrp_pass *ps = NULL;
    bool known = false;
    const enum mf_format f = a->pixel_format ? rp_rt_format(a->pixel_format, &known) : 0;
    bool plain = known && a->handle && d->samples <= 1 && d->layers <= 1 && !d->depth.pixel_format &&
                 !d->stencil.pixel_format && !a->resolve_handle && a->store;
    for (unsigned i = 1; i < MFRP_MAX_RTS; i++)
        plain &= !d->color[i].pixel_format;
    if (a->pixel_format && a->load != 1) {
        g_merge.fresh++;
        plain = false;
    }
    for (unsigned i = 0; plain && rp_merges() && i < kept_count; i++) {
        const struct mf_surface *s = &kept[i]->rts[0].surf;
        if (kept[i]->ticket != ticket || s->bo->handle != a->handle || s->bo->offset != a->va ||
            s->offset != a->offset || s->width != a->width || s->height != a->height ||
            s->stride != a->pitch || s->format != f || kept[i]->width != d->width ||
            kept[i]->height != d->height)
            continue;
        if (rp_full(kept[i])) {
            (void)rp_run_kept_locked(i, MFRP_RUN_FULL, NULL);
            break;
        }
        ps = rp_unkeep_locked(i);
        __atomic_sub_fetch(&ps->ticket->kept, 1u, __ATOMIC_RELEASE);
        ps->part++;
        ps->old_shadows = ps->nshadow;
        ps->param_ubo_dirty = true;
        ps->last_param_ubo_bo = NULL;
        memset(ps->setbytes_cache, 0, sizeof(ps->setbytes_cache));
        struct mf_bo *bo = ps->rts[0].surf.bo;
        rp_wrap_used(ps, bo, false);
        mf_job_new_part(&ps->job);
        if (!a->gpu_clean) bo->no_sync = false;
        if (!a->no_post_sync) bo->no_post_sync = false;
        g_merge.joined++;
        break;
    }
    if (plain && !ps) g_merge.missed++;
    pthread_mutex_unlock(&g_lock);
    return ps;
}

int mfrp_pass_end(struct mfrp_pass *ps, uint64_t *gpu_us, char *err, size_t err_size) {
    return mfrp_pass_end_mip(ps, NULL, 0, gpu_us, err, err_size);
}

int mfrp_pass_end_mip(struct mfrp_pass *ps, const struct mfcs_texture *root, uint64_t next_gen,
                      uint64_t *gpu_us, char *err, size_t err_size) {
    err[0] = 0;
    if (gpu_us) *gpu_us = 0;
    if (!ps) return 0;
    pthread_mutex_lock(&g_lock);
    int ok = 1;
    struct mf_submit_cl sub;
    const bool folds = rp_can_fold(ps);
    rp_before_compositor(ps, folds);
    rp_run_needed_locked(ps);
    if (!rp_copy_shadows(ps, err, err_size)) ok = 0;
    const enum mfrp_alone_reason alone = rp_alone(ps, root != NULL);
    g_merge.passes++;
    if (ok && alone == MFRP_ALONE_REASONS) {
        shadow_cache_invalidate_locked(ps->rts[0].surf.bo->handle, rp_target_sid(ps, ps->rts[0].surf.bo));
        logf_("mfrp: pass %ux%u part %u, %u draws, %u BOs: kept", ps->width, ps->height, ps->part,
              ps->job.draw_count, ps->job.bo_count);
        rp_keep_locked(ps);
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    if (alone != MFRP_ALONE_REASONS) g_merge.alone[alone]++;
    if (!ps->part && rp_merges()) ps->job.tile_cover = false; /* as without passmerge */
    if (ok) {
        const uint64_t t0 = mf_perf_now_ns();
        if (folds && rp_fold_locked(ps)) {
            const struct mf_rt_target *rt = &ps->rts[0];
            if (gpu_us) *gpu_us = ps->gpu_us;
            if (root)
                shadow_cache_store_mip_locked(&rt->surf, root, next_gen);
            else
                shadow_cache_invalidate_locked(rt->surf.bo->handle, rp_target_sid(ps, rt->surf.bo));
        } else if (!mf_job_end(&ps->job, &sub)) {
            snprintf(err, err_size, "render job encoding failed (%u BOs)", ps->job.bo_count);
            ok = 0;
        } else if (!rp_submit_render(ps, &sub, true)) {
            char why[300];
            snprintf(err, err_size, "render job submit failed (kr 0x%x%s)", rp_last_kr(),
                     rp_wait_why(why, sizeof(why)));
            ok = 0;
        } else {
            rp_zs_invalidate(ps);
            if (!ps->receipt) ps->gpu_us += rp_last_job_us();
            if (gpu_us) *gpu_us = ps->gpu_us;
            for (uint32_t i = 0; i < ps->ncounts_out; i++)
                ps->counts_out[i] = i < ps->cap_counts ? ps->counts[i] : 0;
            for (uint32_t i = 0; i < ps->nrt; i++) {
                const struct mf_rt_target *rt = &ps->rts[i];
                if (!rt->surf.bo || !rt->store) continue;
                if (root && !ps->failed && ps->njobs == 1 && ps->nrt == 1 && ps->samples == 1 &&
                    ps->layers == 1 && !ps->zs_on && !rt->resolve.bo)
                    shadow_cache_store_mip_locked(&rt->surf, root, next_gen);
                else
                    shadow_cache_invalidate_locked(rt->surf.bo->handle, rp_target_sid(ps, rt->surf.bo));
            }
        }
        const uint64_t ns = mf_perf_now_ns() - t0;
        if (ps->fold)
            mf_perf_trace("A%ux%u/h%u/d%u", ps->width, ps->height, ps->rts[0].surf.bo->handle,
                          ps->job.draw_count);
        else
            mf_perf_record_mfrp(ns, ok ? &ps->job : NULL, MF_RP_FINAL, ps->receipt ? in_flight_count : 0);
        if (!ps->fold && mf_perf_tracing() && ps->rts[0].surf.bo) {
            mf_perf_trace("P%ux%u/h%u/d%u:%llu", ps->width, ps->height, ps->rts[0].surf.bo->handle,
                          ps->draws_done + ps->job.draw_count, (unsigned long long)(ns / 1000));
            /* The final job of this pass: RT0 load action, clip union, emitted/grid supertiles. */
            if (ok)
                mf_perf_trace("R%u/b%u,%u,%u,%u/s%u,%u", ps->job.rt[0].load, ps->job.bb_x0, ps->job.bb_y0,
                              ps->job.bb_x1, ps->job.bb_y1, ps->job.perf_st_emit, ps->job.perf_st_grid);
            if (ok && g_kio_used)
                mf_perf_trace("G%u/%u/f%u/T%ux%u/n%u/c%d/%s:%u/%u", ps->job.color.format, ps->nrt,
                              (unsigned)ps->rts[0].surf.format, ps->job.tile_w, ps->job.tile_h,
                              (unsigned)ps->njobs, (int)ps->job.tile_cover, ps->receipt ? "q" : "s",
                              g_kio_used->census_us, g_kio_used->census_bin_us);
        }
    }
    logf_("mfrp: pass %ux%u, %u draws in %u job(s), %u BOs in the last: %s (%llu us)", ps->width, ps->height,
          ps->draws_done + ps->job.draw_count, ps->njobs, ps->job.bo_count, ok ? "done" : err,
          (unsigned long long)ps->gpu_us);
    if (!ps->receipt && !ps->fold) rp_pass_free_locked(ps);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int mfrp_pipeline_writes_memory(const struct mfrp_pipeline *p) {
    return p && (!p->vs.read_only || !p->fs.read_only);
}
