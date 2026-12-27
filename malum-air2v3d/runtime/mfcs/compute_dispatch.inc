/* Compute variants, and running a dispatch, in slices if it is long.
 * Part of mfcs.c, which is compiled as a whole. */
/* Pack 4-byte-aligned 2x16-bit and 4x16-bit shared-memory loads/stores into
 * native 32-bit/64-bit V3D TMU transactions (1 load/store instead of 2 or 4
 * scalar 16-bit TMU round-trips, cutting TMU traffic and address register
 * pressure by 4x on half4 shared caches and imageblocks). */
static bool pack_16bit_shared_io(nir_builder *b, nir_instr *instr, void *data) {
    (void)data;
    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
    if (in->intrinsic == nir_intrinsic_load_shared) {
        if (in->def.bit_size != 16 || (in->def.num_components != 2 && in->def.num_components != 4))
            return false;
        const unsigned align_mul = nir_intrinsic_align_mul(in);
        const unsigned align_off = nir_intrinsic_align_offset(in);
        const unsigned base = nir_intrinsic_base(in);
        if (align_mul < 4u || ((base + align_off) & 3u) != 0u) return false;
        const unsigned n32 = in->def.num_components / 2u;
        b->cursor = nir_before_instr(instr);
        nir_def *w = nir_load_shared(b, n32, 32, in->src[0].ssa, .base = base, .align_mul = align_mul,
                                     .align_offset = align_off);
        nir_def *c[4];
        nir_def *w0 = nir_channel(b, w, 0);
        c[0] = nir_unpack_32_2x16_split_x(b, w0);
        c[1] = nir_unpack_32_2x16_split_y(b, w0);
        if (n32 == 2) {
            nir_def *w1 = nir_channel(b, w, 1);
            c[2] = nir_unpack_32_2x16_split_x(b, w1);
            c[3] = nir_unpack_32_2x16_split_y(b, w1);
        }
        nir_def_replace(&in->def, nir_vec(b, c, in->def.num_components));
        return true;
    }
    if (in->intrinsic == nir_intrinsic_store_shared) {
        nir_def *val = in->src[0].ssa;
        if (val->bit_size != 16 || (val->num_components != 2 && val->num_components != 4)) return false;
        if (nir_intrinsic_write_mask(in) != nir_component_mask(val->num_components)) return false;
        const unsigned align_mul = nir_intrinsic_align_mul(in);
        const unsigned align_off = nir_intrinsic_align_offset(in);
        const unsigned base = nir_intrinsic_base(in);
        if (align_mul < 4u || ((base + align_off) & 3u) != 0u) return false;
        const unsigned n32 = val->num_components / 2u;
        b->cursor = nir_before_instr(instr);
        nir_def *w0 = nir_pack_32_2x16_split(b, nir_channel(b, val, 0), nir_channel(b, val, 1));
        nir_def *packed =
            n32 == 2
                ? nir_vec2(b, w0, nir_pack_32_2x16_split(b, nir_channel(b, val, 2), nir_channel(b, val, 3)))
                : w0;
        nir_store_shared(b, packed, in->src[1].ssa, .base = base, .write_mask = nir_component_mask(n32),
                         .align_mul = align_mul, .align_offset = align_off);
        nir_instr_remove(instr);
        return true;
    }
    return false;
}

/* The shared-memory offsets of the [[threadgroup(n)]] buffer arguments (air2nir reads them from
 * the parameter block at MF_AIR_TG_PARAM_OFF): constants of the variant. */
struct tg_place {
    uint32_t base;
    uint32_t off[MFCS_MAX_TG_BUFFERS];
    unsigned left;
};

static bool place_tg_buffers(nir_builder *b, nir_instr *instr, void *data) {
    struct tg_place *tp = data;
    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
    if (in->intrinsic != nir_intrinsic_load_ubo || in->def.bit_size != 32 || !nir_src_is_const(in->src[0]) ||
        nir_src_as_uint(in->src[0]) != MFCS_PARAM_UBO)
        return false;
    /* (the only other reads of the parameter block are mfcs's own texture parameters) */
    if (!nir_src_is_const(in->src[1])) return false;
    const uint64_t o = nir_src_as_uint(in->src[1]);
    if (o + 4u * in->def.num_components <= CS_PARAM_TG || o >= CS_PARAM_TG + 4u * MFCS_MAX_TG_BUFFERS)
        return false;
    if (o < CS_PARAM_TG || (o - CS_PARAM_TG) % 4u ||
        o + 4u * in->def.num_components > CS_PARAM_TG + 4u * MFCS_MAX_TG_BUFFERS) {
        tp->left++;
        return false;
    }
    b->cursor = nir_before_instr(instr);
    nir_def *c[4];
    for (unsigned i = 0; i < in->def.num_components; i++)
        c[i] = nir_imm_int(b, (int)tp->off[(o - CS_PARAM_TG) / 4u + i]);
    nir_def_replace(&in->def, nir_vec(b, c, in->def.num_components));
    return true;
}

/* does a loop run for a different number of rounds from thread to thread? */
static bool
cf_has_uneven_loop(struct exec_list *list) /* (nir_has_divergent_loop looks at the outermost level only) */
{
    foreach_list_typed(nir_cf_node, node, node, list) {
        if (node->type == nir_cf_node_loop) {
            nir_loop *l = nir_cf_node_as_loop(node);
            if (l->divergent_break || cf_has_uneven_loop(&l->body)) return true;
        } else if (node->type == nir_cf_node_if) {
            nir_if *f = nir_cf_node_as_if(node);
            if (cf_has_uneven_loop(&f->then_list) || cf_has_uneven_loop(&f->else_list)) return true;
        }
    }
    return false;
}

static bool cs_has_uneven_loop(const nir_shader *tmpl) {
    nir_shader *c = nir_shader_clone(NULL, tmpl);
    NIR_PASS(_, c, nir_lower_vars_to_ssa);
    bool progress;
    do {
        progress = false;
        NIR_PASS(progress, c, nir_opt_copy_prop);
        NIR_PASS(progress, c, nir_opt_remove_phis);
        NIR_PASS(progress, c, nir_opt_constant_folding);
        NIR_PASS(progress, c, nir_opt_dead_cf);
        NIR_PASS(progress, c, nir_opt_dce);
    } while (progress);
    nir_convert_to_lcssa(c, true, true);
    nir_divergence_analysis(c);
    bool yes = false;
    nir_foreach_function_impl(impl, c) yes = yes || cf_has_uneven_loop(&impl->body);
    ralloc_free(c);
    return yes;
}

/* The groups of a partial group's variant are as far apart as whole ones. */
static bool lower_partial_position(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    const uint32_t *whole = data;
    if (in->intrinsic != nir_intrinsic_load_global_invocation_id) return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def *size = nir_imm_ivec3(b, (int)whole[0], (int)whole[1], (int)whole[2]);
    nir_def *id = nir_iadd(b, nir_imul(b, nir_load_workgroup_id(b), size), nir_load_local_invocation_id(b));
    nir_def_replace(&in->def, nir_u2uN(b, id, in->def.bit_size));
    return true;
}

#define CS_SLICE_US 20000.0f
/* p->compile_lock held */
static struct variant *get_variant(struct mfcs_pipeline *p, const struct variant_key *key, char *err,
                                   size_t err_size) {
    for (struct variant *v = p->variants; v; v = v->next)
        if (!memcmp(&v->key, key, sizeof(*key))) {
            if (!v->ok)
                snprintf(err, err_size, "%s: this binding/threadgroup combination failed to compile earlier",
                         p->name);
            return v->ok ? v : NULL;
        }
    const uint64_t lower_start = mf_perf_now_ns();
    struct variant *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->key = *key;
    v->next = p->variants;
    p->variants = v;
    p->nvariants++;

    nir_shader *s = nir_shader_clone(NULL, p->tmpl);
    NIR_PASS(_, s, nir_lower_returns);
    uint32_t tex32 = 0, exact_mem = 0;
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES && t < 32; t++)
        if ((p->exact_tex_mask & (1u << t)) && key->tex_fmt[t] &&
            tmu_inexact_format(&k_formats[key->tex_fmt[t] - 1]))
            exact_mem |= 1u << t;
    struct lower_ctx lc = {
        .tex_fmt = key->tex_fmt,
        .tex_swz = key->tex_swz,
        .smp = key->smp,
        .units = v->units,
        .fetches = &v->fetches,
        .nunits = &v->nunits,
        .tex32 = &tex32,
        .tmu_forbidden_mask = p->tex_write_mask | exact_mem | key->raster_reads,
        .max_units = MF_CS_MAX_TEXTURES,
        .ib_w = key->ib_w,
        .ib_h = key->ib_h,
        .local = {key->whole[0], key->whole[1], key->whole[2]},
        .unbound_zero = true,
        .err = err,
        .err_size = err_size,
    };
    NIR_PASS(_, s, nir_shader_instructions_pass, lower_instr, nir_metadata_none, &lc);
    if (lc.failed) {
        ralloc_free(s);
        logf_("mfcs: %s: %s", p->name, err);
        return NULL;
    }
    NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_group_shape, nir_metadata_control_flow, (void *)key);
    if (memcmp(key->local, key->whole, sizeof(key->local)))
        NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_partial_position, nir_metadata_control_flow,
                 (void *)key->whole);
    if (p->info.imageblock_pixel_bytes && key->ib_w && key->ib_h) {
        uint32_t ib_bytes = ((uint32_t)key->ib_w * key->ib_h * p->info.imageblock_pixel_bytes + 15u) & ~15u;
        s->info.shared_size = p->info.imageblock_shared_base + ib_bytes;
    }
    if (lc.has_ib_flush && !key->bounded) {
        /* Clean up trivial path_conditional phis and dead derefs left by
       * nir_lower_goto_ifs so uniform `if (tid == 0)` guards expose cleanly. */
        bool progress;
        do {
            progress = false;
            NIR_PASS(progress, s, nir_opt_remove_phis);
            NIR_PASS(progress, s, nir_opt_constant_folding);
            NIR_PASS(progress, s, nir_opt_dead_cf);
            NIR_PASS(progress, s, nir_opt_dce);
        } while (progress);
        NIR_PASS(_, s, nir_remove_dead_variables, nir_var_function_temp, NULL);
        hoist_imageblock_flushes(s, key->local);
    }
    if (key->bounded && !key->coarsened) guard_grid(s);
    if (key->coarsened) {
        if (!coarsen_workgroup(s, key->local, key->bounded)) {
            snprintf(err, err_size, "%s: workgroup coarsening failed (local %ux%ux%u)", p->name,
                     key->local[0], key->local[1], key->local[2]);
            ralloc_free(s);
            logf_("mfcs: %s", err);
            return NULL;
        }
        s->info.workgroup_size[0] = V3D_MAX_WG;
        s->info.workgroup_size[1] = 1;
        s->info.workgroup_size[2] = 1;
    } else {
        s->info.workgroup_size[0] = key->local[0];
        s->info.workgroup_size[1] = key->local[1];
        s->info.workgroup_size[2] = key->local[2];
    }
    if (lc.has_ib_flush) {
        const uint32_t phys_wg =
            s->info.workgroup_size[0] * s->info.workgroup_size[1] * s->info.workgroup_size[2];
        if (!lower_imageblock_flushes(s, &lc, phys_wg, p->info.imageblock_shared_base,
                                      p->info.imageblock_pixel_bytes)) {
            ralloc_free(s);
            logf_("mfcs: %s: %s", p->name, err);
            return NULL;
        }
    }
    if (p->info.tg_buffer_mask) {
        /* [[threadgroup(n)]] buffers: after all of the kernel's own threadgroup memory (globals,
       * imageblock, flush mailbox), in index order, at the lengths this variant is for */
        struct tg_place tp = {.base = (s->info.shared_size + 15u) & ~15u};
        uint32_t off = tp.base;
        for (unsigned n = 0; n < MFCS_MAX_TG_BUFFERS; n++) {
            tp.off[n] = off;
            off += key->tg_len[n];
        }
        s->info.shared_size = off;
        s->info.shared_memory_explicit_layout = true;
        NIR_PASS(_, s, nir_shader_instructions_pass, place_tg_buffers, nir_metadata_control_flow, &tp);
        if (tp.left) {
            snprintf(err, err_size, "%s: a threadgroup buffer offset was not resolved", p->name);
            ralloc_free(s);
            logf_("mfcs: %s", err);
            return NULL;
        }
    }
    if (s->info.shared_size > 0) {
        /* air2nir claims no more than an element's alignment; the offsets, all known now, may prove more */
        NIR_PASS(_, s, nir_opt_constant_folding);
        NIR_PASS(_, s, nir_opt_load_store_update_alignments);
        NIR_PASS(_, s, nir_shader_instructions_pass, pack_16bit_shared_io, nir_metadata_control_flow, NULL);
    }
    s->info.num_textures = v->nunits;
    s->info.num_images = 0;
    s->info.workgroup_size_variable = false;
    nir_validate_shader(s, "mfcs");
    v->uneven = cs_has_uneven_loop(p->tmpl);
    mf_perf_record_setup(0, mf_perf_now_ns() - lower_start);
    v->ok = mf_compute_compile(&g_dev, s, tex32, &v->cp, g_log);
    if (!v->ok) {
        snprintf(err, err_size, "%s: V3D compile failed (local %ux%ux%u)", p->name, key->local[0],
                 key->local[1], key->local[2]);
        logf_("mfcs: %s", err);
        return NULL;
    }
    logf_("mfcs: %s variant #%u: local %ux%ux%u%s%s (ib %ux%u, shared %u B, tmu %u) -> %u QPU instructions%s",
          p->name, p->nvariants, key->local[0], key->local[1], key->local[2], key->bounded ? " bounded" : "",
          key->coarsened ? " coarsened" : "", key->ib_w, key->ib_h, v->cp.shared_size, v->nunits,
          v->cp.cs.qpu_count, v->uneven ? ", uneven loops" : "");
    return v;
}

/* AIR constexpr sampler bits (as the Metal compiler packs them). */
static void decode_inline_sampler(uint64_t bits, struct sampler_key *k) {
    static const uint8_t addr[8] = {
        MFCS_ADDR_CLAMP_ZERO,   MFCS_ADDR_CLAMP_EDGE,        MFCS_ADDR_REPEAT,     MFCS_ADDR_MIRROR_REPEAT,
        MFCS_ADDR_CLAMP_BORDER, MFCS_ADDR_MIRROR_CLAMP_EDGE, MFCS_ADDR_CLAMP_EDGE, MFCS_ADDR_CLAMP_EDGE};
    k->used = 1;
    k->addr_s = addr[bits & 7];
    k->addr_t = addr[(bits >> 3) & 7];
    /* 0 nearest, 1 linear, 2 bicubic, which V3D doesn't have: linear comes closest */
    k->mag_linear = ((bits >> 9) & 3) != 0;
    k->min_linear = ((bits >> 11) & 3) != 0;
    k->normalized = !((bits >> 15) & 1);
    k->border = (bits >> 56) & 3;
    k->addr_r = addr[(bits >> 6) & 7];
    /* The compiler writes clamp_to_border as clamp_to_zero with a colour (measured: 1 opaque black, 2 opaque
    * white), and transparent black is the same as clamp_to_zero. */
    if (k->border) {
        if (k->addr_s == MFCS_ADDR_CLAMP_ZERO) k->addr_s = MFCS_ADDR_CLAMP_BORDER;
        if (k->addr_t == MFCS_ADDR_CLAMP_ZERO) k->addr_t = MFCS_ADDR_CLAMP_BORDER;
        if (k->addr_r == MFCS_ADDR_CLAMP_ZERO) k->addr_r = MFCS_ADDR_CLAMP_BORDER;
    }
    /* compare_func (bits 16-19, measured with this Mac's Metal compiler: 1 less, 2 less_equal,
    * 3 greater, 4 greater_equal, 5 equal, 6 not_equal, 7 always, 8 never = the default) as
    * MTLCompareFunction (0 never, 1 less, 2 equal, 3 less_equal, 4 greater, 5 not_equal,
    * 6 greater_equal, 7 always) */
    static const uint8_t cmp[16] = {0, 1, 3, 4, 6, 2, 5, 7, 0};
    k->compare = cmp[(bits >> 16) & 15];
    /* MTLSamplerMipFilter: QuartzCore's variable_blur_downsample (explicit integer LOD) has 1,
    * glass_background_* (LOD log2 of the blur radius) 2 */
    k->mip = (bits >> 13) & 3;
    /* max_anisotropy(n) is n - 1 in bits 20-23, lod_clamp(min, max) half floats in bits 24-39 and
    * 40-55 (measured with this Mac's Metal compiler: defaults 1, 0 and 65504) */
    smp_key_lod(k, _mesa_half_to_float((uint16_t)(bits >> 24)), _mesa_half_to_float((uint16_t)(bits >> 40)),
                (unsigned)((bits >> 20) & 15) + 1);
}

/* Split or coarsen the Metal threadgroup to fit V3D's 256-thread hardware workgroup limit. */
static bool choose_local(const struct mfcs_pipeline *p, const uint32_t tpg[3], uint32_t local[3],
                         uint8_t *coarsened) {
    const uint32_t total = tpg[0] * tpg[1] * tpg[2];
    *coarsened = 0;
    if (total <= V3D_MAX_WG) {
        for (int i = 0; i < 3; i++)
            local[i] = tpg[i];
        return true;
    }
    if (p->retile_ok) {
        uint32_t budget = V3D_MAX_WG;
        for (int i = 0; i < 3; i++) {
            uint32_t best = 1;
            for (uint32_t d = 1; d <= tpg[i] && d <= budget; d++)
                if (tpg[i] % d == 0) best = d;
            local[i] = best;
            budget /= best;
        }
        return true;
    }
    if (p->coarsen_ok && total <= MFCS_MAX_COARSEN_WG) {
        for (int i = 0; i < 3; i++)
            local[i] = tpg[i];
        *coarsened = 1;
        return true;
    }
    return false;
}

/* Groups of one size: 'groups' of them from 'first' on, run by variant v. */
struct cs_box {
    uint32_t first[3], groups[3];
    struct variant *v;
};

/* The boxes of a dispatch of wg workgroups; 0: a variant failed. It is one box, except where a grid of
 * threads cuts groups that have a barrier. V3D's barrier waits for every hardware thread of the group, and
 * one whose 16 threads are all past the grid would skip it behind guard_grid(): the others wait until the
 * GPU is reset. So these run without the guard: along each axis the whole groups, then the partial one at
 * its own size. All variants are compiled before the first box runs. Groups of more than 256 threads too:
 * a coarsened one with a barrier in a loop or an `if` cannot leave out the threads past the grid. */
static unsigned cs_boxes(struct mfcs_pipeline *p, const struct variant_key *key, const uint32_t wg[3],
                         const uint32_t *grid, struct cs_box box[8], char *err, size_t err_size) {
    const uint32_t *tpg = key->whole;
    if (!grid || !p->has_barrier || !(grid[0] % tpg[0] || grid[1] % tpg[1] || grid[2] % tpg[2])) {
        box[0] = (struct cs_box){.groups = {wg[0], wg[1], wg[2]}, .v = get_variant(p, key, err, err_size)};
        return box[0].v ? 1 : 0;
    }
    unsigned n = 0;
    for (unsigned partial = 0; partial < 8; partial++) { /* bit i: the last group along axis i */
        struct variant_key k = *key;
        struct cs_box *b = &box[n];
        bool empty = false;
        k.bounded = 0;
        for (unsigned i = 0; i < 3; i++) {
            const bool last = partial >> i & 1;
            b->first[i] = last ? grid[i] / tpg[i] : 0;
            b->groups[i] = last ? 1 : grid[i] / tpg[i];
            if (last) k.local[i] = grid[i] % tpg[i];
            empty |= !b->groups[i] || !k.local[i];
        }
        if (empty) continue;
        k.coarsened = k.local[0] * k.local[1] * k.local[2] > V3D_MAX_WG;
        b->v = get_variant(p, &k, err, err_size);
        if (!b->v) return 0;
        n++;
    }
    return n;
}

struct shadow_cache_ent;
struct cs_shadow_ref {
    struct shadow_cache_ent *cache_ent;
    struct mf_bo *uncached_bo;
    struct mf_surface dst;
    uint32_t handle, offset, pitch, width, height, levels;
    enum mf_format format;
};

static uint32_t tex_byte_span(const struct mfcs_texture *bt) {
    const struct fmt_desc *fmt = fmt_lookup(bt->pixel_format);
    const uint32_t side = fmt && fmt->id == F_ASTC_8X8 ? 8 : 1;
    const uint32_t ly0 = bt->layers > 1 ? bt->layers : 1;
    /* a 4x multisample texture has twice as many rows as pixels (V3D's sample layout) */
    uint32_t span = bt->pitch * ((bt->height + side - 1) / side) * ly0 * (bt->kind == MFCS_TEX_2D_MS ? 2 : 1);
    const uint32_t lvls = bt->levels > 1 ? (bt->levels < MFCS_MAX_LEVELS ? bt->levels : MFCS_MAX_LEVELS) : 1;
    for (uint32_t l = 1; l < lvls; l++) {
        const uint32_t lh = bt->height >> l ? bt->height >> l : 1;
        const uint32_t ly = bt->kind == MFCS_TEX_3D ? (ly0 >> l ? ly0 >> l : 1) : ly0;
        if (bt->level_offset[l] >= bt->offset) {
            uint32_t end =
                (bt->level_offset[l] - bt->offset) + bt->level_pitch[l] * ((lh + side - 1) / side) * ly;
            if (end > span) span = end;
        }
    }
    return span;
}

static int shadow_acquire_and_copy_locked(const struct mfcs_texture *bt, enum mf_format mf,
                                          struct cs_shadow_ref *out, uint64_t *queued, char *err,
                                          size_t err_size);
static void shadow_ref_release_locked(struct cs_shadow_ref *ref);
static void shadow_cache_invalidate_locked(uint32_t handle, uint32_t sid);
static uint32_t rp_surface(const struct mfcs_texture *t);
static void rp_sampler_state(struct mf_texture_binding *tb, const struct sampler_key *k);

static struct mf_bo *wrap_bo_ex(struct mf_bo *bo, uint32_t handle, uint32_t va, uint32_t size, bool no_sync,
                                bool no_post_sync) {
    memset(bo, 0, sizeof(*bo));
    bo->handle = handle;
    bo->offset = va;
    bo->size = size ? size : ~0u;
    bo->no_sync = no_sync;
    bo->no_post_sync = no_post_sync;
    bo->client_mapped = handle != 0;
    return bo;
}

static struct mf_bo *wrap_bo(struct mf_bo *bo, uint32_t handle, uint32_t va) {
    return wrap_bo_ex(bo, handle, va, ~0u, false, false);
}

/* run a dispatch in slices of about CS_SLICE_US. The kernel driver stops a compute job after 500 ms (and
 * resets the GPU), and one job at a time uses the compute queue, so a long one also holds up the desktop. Apple's
 * GPUs have no such limit that applications know of: Geekbench's Super Resolution runs convolutions of over 0.5 s.
 * The time of a workgroup is measured per variant; before it is known, and whenever slices take longer than
 * expected, the next one is small. A slice never grows more than 8 times over the one before it.
 * where every thread loops for as long as its data says, earlier jobs tell nothing about the next one
 * (Path Tracer's shadow rays: 1.8 ms for an empty scene, then 1.6 s for the same number of groups). Large jobs of
 * such a shader always start with a small slice, go on in eighths at most, and no slice is longer than
 * CS_SAFE_US at the highest cost ever seen. */
#define CS_SAFE_US 200000.0f
#define CS_UNEVEN_THREADS (256u * 1024u)
static bool cs_run_sliced(const struct cs_box *box, struct mf_compute_dispatch *d, uint64_t *us,
                          unsigned *slices) {
    struct variant *v = box->v;
    const uint32_t nx = box->groups[0], ny = box->groups[1], nz = box->groups[2];
    const uint64_t all = (uint64_t)nx * ny * nz;
    d->pipeline = &v->cp;
    uint64_t done = 0, last = 0;
    float top = 0; /* the dearest group of this job */
    while (done < all) {
        uint64_t want = v->us_per_wg > 0 ? (uint64_t)(CS_SLICE_US / v->us_per_wg)
                        : all <= 4       ? all
                                         : (all + 63) / 64;
        if (last && want > last * 8) want = last * 8;
        if (v->uneven &&
            all * d->pipeline->local_size[0] * d->pipeline->local_size[1] * d->pipeline->local_size[2] >=
                CS_UNEVEN_THREADS) {
            const uint64_t most = last ? (all + 7) / 8 : (all + 63) / 64;
            if (want > most) want = most;
        }
        if (v->uneven && v->peak_us > 0 && want > (uint64_t)(CS_SAFE_US / v->peak_us))
            want = (uint64_t)(CS_SAFE_US / v->peak_us);
        if (want < 1) want = 1;
        if (want > 1u << 22) want = 1u << 22;
        /* a box from 'done' on: part of a row, whole rows of a layer, or whole layers; the
       * hardware takes at most 65,535 in each direction (Geekbench's Photo Filter asks for 1,048,576) */
        const uint32_t x = (uint32_t)(done % nx), y = (uint32_t)(done / nx % ny),
                       z = (uint32_t)(done / nx / ny);
        d->base_x = box->first[0] + x;
        d->base_y = box->first[1] + y;
        d->base_z = box->first[2] + z;
        d->wg_x = nx - x;
        d->wg_y = d->wg_z = 1;
        if (x || want < nx || nx > 65535) {
            if (want < d->wg_x) d->wg_x = (uint32_t)want;
            if (d->wg_x > 65535) d->wg_x = 65535;
        } else if (y || want < (uint64_t)nx * ny || ny > 65535) {
            d->wg_y = want / nx < ny - y ? (uint32_t)(want / nx) : ny - y;
            if (d->wg_y > 65535) d->wg_y = 65535;
        } else {
            const uint64_t layers = want / nx / ny;
            d->wg_y = ny;
            d->wg_z = layers < nz - z ? (uint32_t)layers : nz - z;
            if (d->wg_z > 65535) d->wg_z = 65535;
        }
        const uint64_t n = (uint64_t)d->wg_x * d->wg_y * d->wg_z;
        d->not_first = done != 0;
        d->not_last = done + n < all;
        ++*slices;
        if (!mf_compute_run(&g_dev, d)) {
            v->us_per_wg = v->us_per_wg > 0 ? v->us_per_wg * 8 : CS_SLICE_US;
            return false;
        }
        const uint64_t t = rp_last_job_us();
        const float per = (float)(t > 81 ? t - 80 : 1) / (float)n; /* (submitting takes about 80 us) */
        /* Groups of one job can cost very different times (Geekbench's Path Tracer: rays that hit nothing, then
       * ones that cross the whole scene), so a cheap stretch must not make the next slice long. */
        if (per > v->us_per_wg) v->us_per_wg = per;
        if (per > top) top = per;
        if (per > v->peak_us) v->peak_us = per;
        *us += t;
        done += n;
        last = n;
    }
    if (top < v->us_per_wg) v->us_per_wg += (top - v->us_per_wg) * 0.1f;
    return true;
}

void mfcs_log_failure(const char *what) {
    logf_("mfcs: FAILED: %s", what);
}

/* csasync: can the dispatch return before its job is done? One slice, and nothing for the CPU to do after it. */
static bool cs_queues(const struct mfcs_pipeline *p, const struct variant *v,
                      const struct mfcs_bindings *bind, const uint32_t wg[3]) {
    const uint64_t all = (uint64_t)wg[0] * wg[1] * wg[2];
    if (!bind->ticket || g_cs_async_failed || p->buf_write_mask || v->uneven || mf_perf_tracing() ||
        wg[0] > 65535 || wg[1] > 65535 || wg[2] > 65535 || !(v->us_per_wg > 0) ||
        (float)all * v->us_per_wg > (float)CS_SLICE_US)
        return false;
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++)
        if ((p->tex_write_mask & (1u << t)) && !bind->textures[t].gpu_clean &&
            !bind->textures[t].no_post_sync)
            return false;
    const uint32_t shared = mf_compute_shared_bytes(&v->cp, (uint32_t)all);
    return !shared || (g_dev.csd_shared_bo && g_dev.csd_shared_bo->size >= shared);
}

int mfcs_dispatch(struct mfcs_pipeline *p, struct mfcs_bindings *bind, const uint32_t tgs[3],
                  const uint32_t tpg[3], const uint32_t *grid, char *err, size_t err_size) {
    err[0] = 0;
    if (!p || !g_ok) {
        snprintf(err, err_size, "mfcs: not initialised");
        return 0;
    }
    if (!tgs[0] || !tgs[1] || !tgs[2]) return 1;
    struct variant_key key;
    memset(&key, 0, sizeof(key));
    if (!choose_local(p, tpg, key.local, &key.coarsened)) {
        snprintf(err, err_size,
                 "%s: threadgroup %ux%ux%u exceeds 256 threads and the kernel cannot be "
                 "re-tiled or coarsened%s%s",
                 p->name, tpg[0], tpg[1], tpg[2], p->bar_in_loop ? ", barrier in a loop" : "",
                 p->bar_if_phi ? ", barrier in an unsupported if" : "");
        return 0;
    }
    memcpy(key.whole, key.local, sizeof(key.whole));
    key.bounded = grid != NULL;
    if (p->info.tile_rt_mask && (!bind->imageblock_width || !bind->imageblock_height)) {
        snprintf(err, err_size, "%s: a tile function needs the tile size (imageblock_width/height)", p->name);
        return 0;
    }
    if (p->info.imageblock_pixel_bytes || p->info.tile_rt_mask) {
        uint32_t ibw = bind->imageblock_width ? bind->imageblock_width : tpg[0];
        uint32_t ibh = bind->imageblock_height ? bind->imageblock_height : tpg[1];
        if (p->info.imageblock_min_w > ibw) ibw = p->info.imageblock_min_w;
        if (p->info.imageblock_min_h > ibh) ibh = p->info.imageblock_min_h;
        if (!ibw || !ibh || ibw > 1024 || ibh > 1024) {
            snprintf(err, err_size, "%s: invalid imageblock dimensions %ux%u", p->name, ibw, ibh);
            return 0;
        }
        key.ib_w = (uint16_t)ibw;
        key.ib_h = (uint16_t)ibh;
    }
    if (p->info.tg_buffer_mask) {
        /* threadgroup buffers: the lengths bound (setThreadgroupMemoryLength:atIndex:, rounded up to
       * 16 bytes as Metal requires), at least what the argument's type needs; all of the
       * dispatch's threadgroup memory within maxThreadgroupMemoryLength */
        uint32_t own = p->tmpl->info.shared_size;
        if (p->info.imageblock_pixel_bytes && key.ib_w && key.ib_h)
            own = p->info.imageblock_shared_base +
                  (((uint32_t)key.ib_w * key.ib_h * p->info.imageblock_pixel_bytes + 15u) & ~15u);
        uint32_t total = (own + 15u) & ~15u;
        for (unsigned n = 0; n < MFCS_MAX_TG_BUFFERS; n++) {
            if (!(p->info.tg_buffer_mask & (1u << n))) continue;
            uint32_t len = bind->threadgroup_length[n];
            if (len < p->info.tg_buffer_size[n]) len = p->info.tg_buffer_size[n];
            if (!len) {
                snprintf(err, err_size,
                         "%s: threadgroup buffer %u has no length (setThreadgroupMemoryLength:atIndex:%u)",
                         p->name, n, n);
                return 0;
            }
            len = (len + 15u) & ~15u;
            total += len;
            if (len > MFCS_MAX_THREADGROUP_MEMORY || total > MFCS_MAX_THREADGROUP_MEMORY) {
                snprintf(err, err_size,
                         "%s: %u bytes of threadgroup memory (threadgroup buffer %u: %u) exceed the "
                         "device's %u (maxThreadgroupMemoryLength)",
                         p->name, total, n, len, MFCS_MAX_THREADGROUP_MEMORY);
                return 0;
            }
            key.tg_len[n] = (uint16_t)len;
        }
    }
    const uint32_t used_tex = p->tex_read_mask | p->tex_write_mask | p->tex_query_mask;
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++) {
        if (!(used_tex & (1u << t))) continue;
        const struct mfcs_texture *bt = &bind->textures[t];
        if (!bt->handle && bt->width) {
            snprintf(err, err_size, "%s: texture %u has no GPU memory", p->name, t);
            return 0;
        }
        /* nothing bound: reads are zero, writes are dropped, sizes are zero, as on Apple GPUs. ANGLE's mipmap
         * kernels declare four levels and bind those the texture has. */
        if (!bt->handle) continue;
        const struct fmt_desc *f = fmt_lookup(bt->pixel_format);
        if (!f && ((p->tex_read_mask | p->tex_write_mask) & (1u << t))) {
            snprintf(err, err_size, "%s: texture %u pixel format %u is not supported", p->name, t,
                     bt->pixel_format);
            return 0;
        }
        if (f && f->id == F_ASTC_8X8 && (p->tex_write_mask & (1u << t))) {
            snprintf(err, err_size, "%s: texture %u (ASTC) cannot be written", p->name, t);
            return 0;
        }
        if (fmt_is_subsampled(f) && (p->tex_write_mask & (1u << t))) {
            /* as on Metal: these formats can only be read and sampled */
            snprintf(err, err_size, "%s: texture %u pixel format %u (4:2:x) cannot be written", p->name, t,
                     bt->pixel_format);
            return 0;
        }
        const uint32_t align = f ? (f->bpp > 4 ? 8 : fmt_is_subsampled(f) ? 4 : f->bpp) : 1;
        if (f && (bt->offset % align || bt->pitch % align)) {
            snprintf(err, err_size, "%s: texture %u is misaligned (offset %u, pitch %u)", p->name, t,
                     bt->offset, bt->pitch);
            return 0;
        }
        if (f && bt->levels > 1) {
            const uint32_t lvls = bt->levels < MFCS_MAX_LEVELS ? bt->levels : MFCS_MAX_LEVELS;
            for (uint32_t l = 1; l < lvls; l++) {
                if (bt->level_offset[l] < bt->offset || bt->level_offset[l] % align ||
                    bt->level_pitch[l] % align) {
                    snprintf(err, err_size, "%s: texture %u mip %u is misaligned (offset %u, pitch %u)",
                             p->name, t, l, bt->level_offset[l], bt->level_pitch[l]);
                    return 0;
                }
            }
        }
        const char *want = NULL;
        if (!tex_kind_ok(p->info.texture_dim[t], bt->kind, &want)) {
            snprintf(err, err_size, "%s: texture %u is a %s texture, the kernel takes a %s texture", p->name,
                     t, tex_kind_name(bt->kind), want);
            return 0;
        }
        if (f && f->id == F_RGBA16F && ((p->tex_read_mask & ~p->tex_write_mask) & (1u << t)) &&
            prefer_raster_reads(bt, tgs, tpg, grid))
            key.raster_reads |= 1u << t;
        key.tex_fmt[t] = f ? (uint8_t)(f - k_formats + 1) : 0;
        key.tex_swz[t] = (p->tex_read_mask & (1u << t)) ? swz_norm(bt->swizzle) : 0;
        if (key.tex_swz[t] == 0xffffffffu) {
            snprintf(err, err_size, "%s: texture %u swizzle %08x is not a MTLTextureSwizzleChannels", p->name,
                     t, bt->swizzle);
            return 0;
        }
    }
    for (unsigned s = 0; s < MFCS_MAX_SAMPLERS; s++) {
        if (!(p->smp_mask & (1u << s))) continue;
        const struct mfcs_sampler *bs = &bind->samplers[s];
        if (!bs->valid) {
            snprintf(err, err_size, "%s: sampler %u is not bound", p->name, s);
            return 0;
        }
        struct sampler_key *k = &key.smp[s];
        k->used = 1;
        k->min_linear = bs->min_linear;
        k->mag_linear = bs->mag_linear;
        k->addr_s = bs->addr_s;
        k->addr_t = bs->addr_t;
        k->normalized = bs->normalized;
        k->border = bs->border;
        k->mip = bs->mip;
        k->addr_r = bs->addr_r;
        k->compare = bs->compare;
        smp_key_from(k, bs);
    }
    for (unsigned i = 0; i < p->info.inline_sampler_count && i < MF_AIR_MAX_INLINE_SAMPLERS; i++)
        decode_inline_sampler(p->info.inline_sampler_bits[i], &key.smp[MFCS_MAX_SAMPLERS + i]);

    bind->queued = 0;
    uint32_t wg[3];
    for (unsigned i = 0; i < 3; i++)
        wg[i] = tgs[i] * (key.coarsened ? 1 : tpg[i] / key.local[i]);
    struct cs_box box[8];
    /* Compiling can take seconds: other threads draw meanwhile, and what was drawn before is on its way. */
    pthread_mutex_lock(&g_lock);
    rp_run_all_kept_locked(MFRP_RUN_COMPUTE);
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_lock(&p->compile_lock);
    const unsigned nboxes = cs_boxes(p, &key, wg, grid, box, err, err_size);
    pthread_mutex_unlock(&p->compile_lock);
    if (!nboxes) {
        if (!err[0]) snprintf(err, err_size, "%s: out of memory", p->name);
        return 0;
    }

    pthread_mutex_lock(&g_lock);
    rp_run_all_kept_locked(MFRP_RUN_COMPUTE);
    /* queued copies (bind->queue_behind): the job runs after them; until it has, the copies'
     * memory stays where it is (the last one's seqno) */
    const bool cs_queued = bind->queue_behind && rp_ordered();
    // Check before pre-syncing inputs, copying textures or updating scratch.
    // Shared reads can queue without a CPU wait. The kernel still restricts
    // joint render/compute dispatch to disjoint sets of pinned allocations.
    if (cs_queued && bind->ticket) {
        cs_wait_uses_locked(p, bind);
    } else if (g_kio_used && g_kio_used->render_pending) {
        if (!g_kio_used->queued_compute) rp_drain_locked();
        for (unsigned i = 0; i < MFCS_MAX_BUFFERS; ++i) {
            const struct mfcs_buffer *b = &bind->buffers[i];
            rp_wait_access_locked(b->handle, b->va,
                                  b->owned_bo && (p->buf_used_mask & ~p->buf_write_mask & (1u << i)),
                                  b->alias);
        }
        for (unsigned i = 0; i < MFCS_MAX_TEXTURES; ++i) {
            const struct mfcs_texture *t = &bind->textures[i];
            rp_wait_access_locked(t->handle, t->va,
                                  t->owned_bo && (p->tex_read_mask & ~p->tex_write_mask & (1u << i)),
                                  t->alias);
        }
    }
    struct variant *v = box[0].v; /* (every box has the same texture units) */

    /* a job that is not waited for has its own scratch and uniform memory */
    struct mf_bo *scratch = g_scratch, *unif = NULL;
    struct mfrp_pass *later = cs_queued && nboxes == 1 && cs_queues(p, v, bind, wg)
                                  ? cs_pass_new_locked(mf_compute_uniform_bytes(&v->cp), &scratch, &unif)
                                  : NULL;

    /* parameter block + setBytes data in the scratch BO */
    uint8_t *sc = scratch->map;
    memset(sc, 0, CS_PARAM_BYTES);
    uint32_t *pw = (uint32_t *)sc;
    for (unsigned i = 0; i < 3; i++)
        pw[PARAM_GRID / 4 + i] = grid ? grid[i] : tgs[i] * tpg[i];
    pw[CS_PARAM_IB / 4 + 0] = key.ib_w;
    pw[CS_PARAM_IB / 4 + 1] = key.ib_h;
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++) {
        if (!(used_tex & (1u << t))) continue;
        const struct mfcs_texture *bt = &bind->textures[t];
        const uint32_t lvls =
            bt->levels > 1 ? (bt->levels < MFCS_MAX_LEVELS ? bt->levels : MFCS_MAX_LEVELS) : 1;
        pw[(PARAM_TEX + 16 * t) / 4 + 0] = bt->width;
        pw[(PARAM_TEX + 16 * t) / 4 + 1] = bt->height;
        pw[(PARAM_TEX + 16 * t) / 4 + 2] = tex_row(bt, 0);
        pw[(PARAM_TEX + 16 * t) / 4 + 3] = bt->pixel_format == 543 ? 0 : lvls - 1u;
        pw[(CS_PARAM_TEX_LAYERS + 16 * t) / 4] = bt->layers > 1 ? bt->layers : 1;
        for (uint32_t l = 0; l < MFCS_MAX_LEVELS; l++) {
            const uint32_t cl = l < lvls ? l : lvls - 1u;
            const uint32_t lw = bt->width >> cl ? bt->width >> cl : 1;
            const uint32_t lh = bt->height >> cl ? bt->height >> cl : 1;
            const uint32_t lp = tex_row(bt, cl);
            const uint32_t lo =
                cl == 0 ? 0 : (bt->level_offset[cl] >= bt->offset ? bt->level_offset[cl] - bt->offset : 0);
            uint32_t *mp = &pw[(CS_PARAM_TEX_MIP + (t * MFCS_MAX_LEVELS + l) * 16) / 4];
            mp[0] = lw;
            mp[1] = lh;
            mp[2] = lp;
            mp[3] = lo;
        }
    }
    uint32_t sc_off = (CS_PARAM_BYTES + 255u) & ~255u;

    static struct mf_bo bos[MFCS_MAX_BUFFERS + MFCS_MAX_TEXTURES];
    struct mf_compute_dispatch d;
    memset(&d, 0, sizeof(d));
    d.pipeline = &v->cp;
    d.unif_bo = unif;
    d.ubo_bo[MFCS_PARAM_UBO] = scratch;
    d.ubo_offset[MFCS_PARAM_UBO] = 0;
    d.ubo_size[MFCS_PARAM_UBO] = CS_PARAM_BYTES;
    uint32_t zero_off = 0; /* (0 is the parameter block) */
    int ok = 1;
    for (unsigned i = 0; i < MFCS_MAX_BUFFERS && ok; i++) {
        if (!(p->info.buffer_mask & (1u << i))) continue;
        const struct mfcs_buffer *bb = &bind->buffers[i];
        struct mf_bo *bo;
        uint32_t off, sz;
        if (bb->bytes && bb->bytes_len) {
            if (sc_off + bb->bytes_len > SCRATCH_SIZE) {
                snprintf(err, err_size, "%s: setBytes data too large (%u bytes)", p->name, bb->bytes_len);
                ok = 0;
                break;
            }
            memcpy(sc + sc_off, bb->bytes, bb->bytes_len);
            bo = scratch;
            off = sc_off;
            sz = bb->bytes_len;
            sc_off = (sc_off + bb->bytes_len + 255u) & ~255u;
        } else if (bb->handle) {
            bo = wrap_bo_ex(&bos[i], bb->handle, bb->va, bb->size, false, false);
            bo->touch_va = bb->va + bb->offset;
            bo->touch_bytes = bb->touch_bytes;
            off = bb->offset;
            sz = bb->size;
        } else if (!(p->buf_write_mask & (1u << i)) &&
                   (!(p->buf_used_mask & (1u << i)) || zero_off || sc_off + CS_ZERO_BYTES <= SCRATCH_SIZE)) {
            /* declared but not bound (MetalPerformanceShaders does not bind what a variant leaves
          * unused): zeroes if the code has a path that reads it, as for draws */
            if ((p->buf_used_mask & (1u << i)) && !zero_off) {
                memset(sc + sc_off, 0, CS_ZERO_BYTES);
                zero_off = sc_off;
                sc_off += CS_ZERO_BYTES;
            }
            bo = scratch;
            off = zero_off;
            sz = CS_ZERO_BYTES;
        } else {
            snprintf(err, err_size, "%s: buffer %u is not bound", p->name, i);
            ok = 0;
            break;
        }
        /* constant buffers are UBOs, device buffers SSBOs: bind both */
        d.ubo_bo[i] = bo;
        d.ubo_offset[i] = off;
        d.ubo_size[i] = sz;
        d.ssbo_bo[i] = bo;
        d.ssbo_offset[i] = off;
        d.ssbo_size[i] = sz;
        /* what the kernel does not write needs no cache maintenance after it (one BO with a written and a read
         * binding counts as written, see csd_add_bo) */
        const bool reads = mf_iokit_cleans_reads() && !p->writes_unknown && !(p->buf_write_mask & (1u << i));
        if ((bo == scratch || later || reads) && i < 64) d.ssbo_readonly_mask |= 1ull << i;
    }
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES && ok; t++) {
        if (!((p->tex_read_mask | p->tex_write_mask) & (1u << t))) continue;
        const struct mfcs_texture *bt = &bind->textures[t];
        if (!bt->handle) continue; /* the variant has no access to it */
        uint32_t span = tex_byte_span(bt);
        d.ssbo_bo[MFCS_TEX_SSBO_BASE + t] = wrap_bo_ex(&bos[MFCS_MAX_BUFFERS + t], bt->handle, bt->va, span,
                                                       bt->gpu_clean != 0, bt->no_post_sync != 0);
        d.ssbo_offset[MFCS_TEX_SSBO_BASE + t] = bt->offset;
        d.ssbo_size[MFCS_TEX_SSBO_BASE + t] = span;
        if (!(p->tex_write_mask & (1u << t)) && !p->writes_unknown && (MFCS_TEX_SSBO_BASE + t) < 64)
            d.ssbo_readonly_mask |= 1ull << (MFCS_TEX_SSBO_BASE + t);
    }
    struct cs_shadow_ref cs_sh[MF_CS_MAX_TEXTURES];
    uint32_t ncs_sh = 0;
    memset(cs_sh, 0, sizeof(cs_sh));
    uint64_t copy_receipt = 0;
    for (uint32_t u = 0; u < v->nunits && ok; u++) {
        const struct rp_unit *un = &v->units[u];
        const struct mfcs_texture *bt = &bind->textures[un->tex];
        const struct fmt_desc *f = fmt_lookup(bt->pixel_format);
        enum mf_format mf;
        uint8_t sw[4];
        bool is32;
        if (!bt->handle || !f || !tmu_format(f, &mf, sw, &is32)) {
            snprintf(err, err_size, "%s: texture %u format unsupported for TMU", p->name, un->tex);
            ok = 0;
            break;
        }
        const struct sampler_key *sk = un->smp == 0xff ? NULL : &key.smp[un->smp];
        const bool need_mips =
            sk ? sk->mip != 0 : !base_copy_only(v->fetches, un->tex, bind, used_tex, p->buf_write_mask);
        struct mfcs_texture bt_eff = *bt;
        if (!need_mips && bt_eff.levels > 1) bt_eff.levels = 1;
        const uint32_t lvls = bt_eff.levels > 1 ? bt_eff.levels : 1;
        const struct mf_surface *surf = NULL;
        for (uint32_t k = 0; k < ncs_sh; k++) {
            if (cs_sh[k].handle == bt_eff.handle && cs_sh[k].offset == bt_eff.offset &&
                cs_sh[k].pitch == bt_eff.pitch && cs_sh[k].width == bt_eff.width &&
                cs_sh[k].height == bt_eff.height && cs_sh[k].format == mf && cs_sh[k].levels == lvls) {
                surf = &cs_sh[k].dst;
                break;
            }
        }
        if (!surf) {
            if (!shadow_acquire_and_copy_locked(&bt_eff, mf, &cs_sh[ncs_sh], cs_queued ? &copy_receipt : NULL,
                                                err, err_size)) {
                ok = 0;
                break;
            }
            surf = &cs_sh[ncs_sh++].dst;
        }
        struct mf_texture_binding *tb = &d.textures[u];
        tb->surface = surf;
        rp_sampler_state(tb, sk);
        tb->swizzle_explicit = true;
        swz_compose(sw, key.tex_swz[un->tex]);
        memcpy(tb->swizzle, sw, 4);
    }
    d.num_textures = ok ? v->nunits : 0;
    if (ok) {
        d.wg_x = d.all_x = wg[0];
        d.wg_y = d.all_y = wg[1];
        d.wg_z = d.all_z = wg[2];
    }
    uint64_t job_us = 0;
    unsigned slices = 0;
    if (ok) {
        const uint64_t t0 = mf_perf_now_ns();
        /* CSD2 even without retained passes: a queued copy or job ahead of it is in the queue */
        if (cs_queued) g_kio_used->csd_queue = true;
        bool ran;
        if (later) {
            g_kio_used->csd_async = true;
            slices = 1;
            ran = mf_compute_run(&g_dev, &d);
            g_kio_used->csd_async = false;
            if (ran && g_kio_used->csd_seqno &&
                cs_pass_queued_locked(later, p, bind, cs_sh, ncs_sh, g_kio_used->csd_seqno)) {
                bind->queued = 1;
                later = NULL;
                ncs_sh = 0;
            } else if (g_cs_async_failed) {
                ran = false; /* it could not be kept, so it was waited for */
            }
        } else {
            ran = true;
            for (unsigned i = 0; i < nboxes && ran; i++) {
                const uint32_t *groups = box[i].groups;
                const uint64_t all = (uint64_t)groups[0] * groups[1] * groups[2];
                v = box[i].v;
                cs_shared_grows_locked(mf_compute_shared_bytes(&v->cp, all < 65536 ? (uint32_t)all : 65536));
                ran = cs_run_sliced(&box[i], &d, &job_us, &slices);
            }
        }
        if (cs_queued) g_kio_used->csd_queue = false;
        if (!ran) {
            char why[300];
            snprintf(
                err, err_size,
                "%s: CSD submit failed (kr 0x%x) in slice %u, %ux%ux%u x local %ux%ux%u, %.0f us per group%s",
                p->name, rp_last_kr(), slices, d.all_x, d.all_y, d.all_z, key.local[0], key.local[1],
                key.local[2], v->us_per_wg, rp_wait_why(why, sizeof(why)));
            ok = 0;
        }
        mf_perf_record_csd(mf_perf_now_ns() - t0, p->name);
        if (ok)
            mf_jobstat_add(MF_JOB_COMPUTE,
                           (uint64_t)d.all_x * d.all_y * d.all_z * key.local[0] * key.local[1] * key.local[2],
                           0);
    }
    /* A job that ran waited for the copies ahead of it; without one, wait for them here. */
    if (copy_receipt && !ok) (void)mf_iokit_wait_seqno(g_kio_used, copy_receipt);
    for (uint32_t k = 0; k < ncs_sh; k++)
        shadow_ref_release_locked(&cs_sh[k]);
    if (later) rp_pass_free_locked(later); /* not queued: it has run or failed */
    if (ok && p->tex_write_mask) {
        for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++)
            if ((p->tex_write_mask & (1u << t)) && bind->textures[t].handle)
                shadow_cache_invalidate_locked(bind->textures[t].handle, rp_surface(&bind->textures[t]));
    }
    if (ok && g_log) {
        logf_("mfcs: %s dispatched %ux%ux%u x local %ux%ux%u (%llu us)%s", p->name, d.all_x, d.all_y, d.all_z,
              key.local[0], key.local[1], key.local[2], (unsigned long long)job_us,
              slices > nboxes ? " sliced" : "");
        for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++)
            if (used_tex & (1u << t))
                logf_("mfcs:   texture %u: BO %u va 0x%x+%u %ux%u pitch %u format %u", t,
                      bind->textures[t].handle, bind->textures[t].va, bind->textures[t].offset,
                      bind->textures[t].width, bind->textures[t].height, bind->textures[t].pitch,
                      bind->textures[t].pixel_format);
    } else
        logf_("mfcs: %s", err);
    pthread_mutex_unlock(&g_lock);
    return ok;
}
