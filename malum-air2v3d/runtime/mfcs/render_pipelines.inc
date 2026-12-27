/* Render pipelines: what the stages use, translation from AIR, creation.
 * Part of mfcs.c, which is compiled as a whole. */
/* A variant is compiled once, by whichever thread gets to it first: a
 * background compile thread (variants predicted at pipeline creation) or a
 * draw that needs it. Others wait for it (mfrp_pipeline.cond). */
enum rp_variant_state {
    RP_V_QUEUED, /* waiting for a compile thread; a draw may take it over */
    RP_V_COMPILING,
    RP_V_DONE, /* ok says whether it compiled */
};

struct rp_variant {
    struct rp_key key;
    struct mf_render_pipeline rp;
    struct rp_unit units[MF_MAX_DRAW_TEXTURES]; /* fragment TMU units */
    uint32_t nunits, tex32;
    uint32_t mip_used; /* mip table slots the stages read (RP_MIP_TABLE): fragment t, vertex 16 + t */
    uint32_t serial;
    enum rp_variant_state state;
    bool ok;
    char err[256]; /* why it failed */
    struct rp_variant *next;
};

struct mfrp_pipeline {
    char name[160];
    bool qc_fixed_position;
    struct rp_stage vs, fs;
    uint32_t fs_instrs; /* the fragment shader's NIR instructions */
    struct mfrp_color_desc color[MFRP_MAX_RTS];
    enum mf_format rt_fmt[MFRP_MAX_RTS];
    uint32_t nrt;
    /* rasterSampleCount (1 or 4) and its alpha to coverage / alpha to one (struct mf_fs_ms) */
    uint32_t samples;
    struct mf_fs_ms ms;
    bool discard;           /* rasterizationEnabled NO */
    uint8_t topology_class; /* mfrp_pipeline_desc.topology_class */
    /* vertex attribute records, in attribute-location order */
    uint32_t nattrs;
    uint8_t attr_loc[MFRP_MAX_ATTRS], attr_type[MFRP_MAX_ATTRS], attr_comps[MFRP_MAX_ATTRS];
    uint8_t attr_buf[MFRP_MAX_ATTRS];
    uint32_t attr_off[MFRP_MAX_ATTRS];
    struct mfrp_vertex_layout layout[MFCS_MAX_BUFFERS];
    /* variants, their states and refs: under lock */
    pthread_mutex_t lock;
    pthread_cond_t cond; /* a variant's compile finished */
    struct rp_variant *variants;
    uint32_t nvariants;
    /* mfrp_draw_state.fs_values: the places a large fragment function reads (written before
     * RP_X_DONE). Under lock: how many versions were made for their values, and how often draws had
     * values without a version */
    struct rp_field field[RP_MAX_FIELDS];
    uint32_t nfields, nvalue_variants;
    /* the bytes of its configuration that the fragment function reads (set with the translation), and
     * under lock how many versions were made for configurations */
    bool config_read[RP_MAX_CONFIG];
    uint32_t nconfigs;
    struct {
        uint8_t values[RP_MAX_FIELDS / 4];
        uint32_t draws;
    } wanted[8];
    uint32_t refs;  /* the application's + one per queued compile */
    bool destroyed; /* the application released it */
    /* 2z5, defer_translation: the AIR is translated on a compile thread (xlate under lock; the
    * stages, attributes and texture masks are read only once it is RP_X_DONE). ddesc is the
    * description kept for it, with its own copies of the names and constants. Such pipelines
    * with the same description are shared (share_key, app_refs: the creators still holding it). */
    int xlate; /* enum rp_xlate */
    struct mfrp_pipeline_desc *ddesc;
    struct mfcs_constants dconst[2];
    char dname[2][128];
    char xlate_err[256];
    void *share_key;
    size_t share_key_size;
    uint32_t app_refs;
    struct mfrp_pipeline *share_next;
};

enum rp_xlate {
    RP_X_DONE = 0, /* translated (every pipeline made without defer_translation) */
    RP_X_PENDING,  /* not translated, not queued (made, or its queued job was cancelled) */
    RP_X_QUEUED,   /* waiting for a compile thread; mfrp_draw may take it over */
    RP_X_RUNNING,
    RP_X_FAILED, /* xlate_err says why */
};

static void rp_scan_textures(nir_shader *s, uint32_t *tex_mask, uint32_t *smp_mask) {
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_tex) continue;
                nir_tex_instr *t = nir_instr_as_tex(instr);
                *tex_mask |= 1u << (t->texture_index & 31);
                if (t->op != nir_texop_txf && t->op != nir_texop_txf_ms && t->op != nir_texop_txs &&
                    t->op != nir_texop_query_levels)
                    *smp_mask |= 1u << (t->sampler_index & 31);
            }
        }
    }
}

/* The fragment position channel 's' reads, or -1. */
static int rp_position_chan(nir_scalar s) {
    if (!nir_scalar_is_intrinsic(s)) return -1;
    nir_intrinsic_instr *in = nir_def_as_intrinsic(s.def);
    switch (in->intrinsic) {
    case nir_intrinsic_load_frag_coord:
    case nir_intrinsic_load_pixel_coord:
        return (int)s.comp;
    case nir_intrinsic_load_deref: {
        nir_deref_instr *d = nir_src_as_deref(in->src[0]);
        nir_variable *v = d ? nir_deref_instr_get_variable(d) : NULL;
        return v && d->deref_type == nir_deref_type_var && v->data.mode == nir_var_shader_in &&
                       v->data.location == VARYING_SLOT_POS
                   ? (int)s.comp
                   : -1;
    }
    case nir_intrinsic_load_input:
    case nir_intrinsic_load_interpolated_input:
        return nir_intrinsic_io_semantics(in).location == VARYING_SLOT_POS
                   ? (int)(nir_intrinsic_component(in) + s.comp)
                   : -1;
    default:
        return -1;
    }
}

static bool rp_is_float_const(nir_scalar s, double *v) {
    s = nir_scalar_chase_movs(s);
    if (!nir_scalar_is_const(s)) return false;
    *v = nir_scalar_as_float(s);
    return true;
}

/* Whether integer coordinate 's' is channel 'chan' of the fragment's own
 * pixel: a float-to-integer conversion (f2u / f2i, 16 or 32 bits) of
 * position.x or .y, which is at the pixel centre n + 0.5. Between them:
 * integer widening or narrowing to 16 bits or more and masks of at least
 * 16 bits (pixel coordinates are below 65536), and floor, truncation and
 * added constants in [-0.5, 0.5), which all keep n. Not a conversion to
 * half first: n + 0.5 is not a half beyond 1024. */
static bool rp_is_own_coord(nir_scalar s, unsigned chan) {
    s = nir_scalar_chase_movs(s);
    for (unsigned depth = 0; depth < 8 && nir_scalar_is_alu(s); depth++) {
        const nir_op op = nir_scalar_alu_op(s);
        if ((op == nir_op_u2u32 || op == nir_op_i2i32 || op == nir_op_u2u16 || op == nir_op_i2i16) &&
            s.def->bit_size >= 16) {
            s = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 0));
            continue;
        }
        if (op == nir_op_iand) {
            const nir_scalar a = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 0));
            const nir_scalar b = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 1));
            const nir_scalar k = nir_scalar_is_const(a) ? a : b;
            if (!nir_scalar_is_const(k) || (nir_scalar_as_uint(k) & 0xffffu) != 0xffffu) return false;
            s = nir_scalar_is_const(a) ? b : a;
            continue;
        }
        break;
    }
    if (!nir_scalar_is_alu(s)) return false;
    const nir_op cv = nir_scalar_alu_op(s);
    if (cv != nir_op_f2u32 && cv != nir_op_f2i32 && cv != nir_op_f2u16 && cv != nir_op_f2i16) return false;
    s = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 0));
    double off = 0;
    for (unsigned depth = 0; depth < 8 && nir_scalar_is_alu(s); depth++) {
        const nir_op op = nir_scalar_alu_op(s);
        if (op == nir_op_ffloor || op == nir_op_ftrunc) {
            s = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 0));
            continue;
        }
        double k;
        if (op == nir_op_fadd && s.def->bit_size == 32) {
            const nir_scalar a = nir_scalar_chase_alu_src(s, 0), b = nir_scalar_chase_alu_src(s, 1);
            if (rp_is_float_const(b, &k)) {
                s = nir_scalar_chase_movs(a);
            } else if (rp_is_float_const(a, &k)) {
                s = nir_scalar_chase_movs(b);
            } else {
                return false;
            }
            off += k;
            if (!(off >= -0.5 && off < 0.5)) return false;
            continue;
        }
        break;
    }
    return s.def->bit_size == 32 && rp_position_chan(s) == (int)chan;
}

/* Whether 's' is a constant zero, maybe converted (the templates are not
 * constant-folded yet). */
static bool rp_is_zero(nir_scalar s) {
    for (unsigned depth = 0; depth < 4; depth++) {
        s = nir_scalar_chase_movs(s);
        if (nir_scalar_is_const(s)) return nir_scalar_as_uint(s) == 0;
        if (!nir_scalar_is_alu(s)) return false;
        const nir_op op = nir_scalar_alu_op(s);
        if (op != nir_op_u2u32 && op != nir_op_i2i32 && op != nir_op_u2u16 && op != nir_op_i2i16 &&
            op != nir_op_f2u32 && op != nir_op_f2i32)
            return false;
        s = nir_scalar_chase_alu_src(s, 0);
    }
    return false;
}

/* A short text for what 's' computes, for the log (rp_scan_own_pixel's refusals). */
static void rp_describe(nir_scalar s, char *buf, size_t size, unsigned depth) {
    if (!size) return;
    buf[0] = 0;
    s = nir_scalar_chase_movs(s);
    if (depth > 5) {
        snprintf(buf, size, "...");
    } else if (nir_scalar_is_const(s)) {
        snprintf(buf, size, "0x%llx", (unsigned long long)nir_scalar_as_uint(s));
    } else if (nir_scalar_is_intrinsic(s)) {
        const int pc = rp_position_chan(s);
        if (pc >= 0)
            snprintf(buf, size, "position.%c", "xyzw"[pc & 3]);
        else
            snprintf(buf, size, "%s.%u", nir_intrinsic_infos[nir_scalar_intrinsic_op(s)].name, s.comp);
    } else if (nir_scalar_is_alu(s)) {
        const nir_op op = nir_scalar_alu_op(s);
        size_t n = (size_t)snprintf(buf, size, "%s(", nir_op_infos[op].name);
        for (unsigned i = 0; i < nir_op_infos[op].num_inputs && n + 1 < size; i++) {
            if (i) n += (size_t)snprintf(buf + n, size - n, ", ");
            if (n + 1 >= size) break;
            rp_describe(nir_scalar_chase_alu_src(s, i), buf + n, size - n, depth + 1);
            n += strlen(buf + n);
        }
        if (n + 1 < size) snprintf(buf + n, size - n, ")");
    } else {
        snprintf(buf, size, "%s", nir_def_instr(s.def)->type == nir_instr_type_phi ? "phi" : "?");
    }
}

/* Fragment texture slots that are only read (read(), no sampler) at the
 * fragment's own pixel, level 0: a destination read in place of
 * framebuffer fetch. Size queries do not count as reads. 'why' gets the
 * first refused read(), or else the first sample(), and its coordinates. */
static uint32_t rp_scan_own_pixel(nir_shader *s, char *why, size_t why_size) {
    uint32_t seen = 0, bad = 0, described = 0;
    char sampled_why[1024] = "";
    if (why_size) why[0] = 0;
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_tex) continue;
                nir_tex_instr *t = nir_instr_as_tex(instr);
                if (t->op == nir_texop_txs || t->op == nir_texop_query_levels) continue;
                const uint32_t tb = 1u << (t->texture_index & 31);
                seen |= tb;
                const int ci = nir_tex_instr_src_index(t, nir_tex_src_coord);
                if (t->op != nir_texop_txf) {
                    bad |= tb;
                    /* the first sample() of each slot, said when no read() is refused */
                    const size_t used = strlen(sampled_why);
                    if (why_size && !(described & tb) && ci >= 0 && used + 1 < sizeof(sampled_why)) {
                        char x[160], y[160];
                        described |= tb;
                        rp_describe(nir_get_scalar(t->src[ci].src.ssa, 0), x, sizeof(x), 0);
                        y[0] = 0;
                        if (t->src[ci].src.ssa->num_components > 1)
                            rp_describe(nir_get_scalar(t->src[ci].src.ssa, 1), y, sizeof(y), 0);
                        snprintf(sampled_why + used, sizeof(sampled_why) - used,
                                 "%stex %u sampled (texop %d) at (%s%s%s)", used ? "; " : "",
                                 t->texture_index, (int)t->op, x, y[0] ? ", " : "", y);
                    }
                    continue;
                }
                const int li = nir_tex_instr_src_index(t, nir_tex_src_lod);
                const bool shape = t->sampler_dim == GLSL_SAMPLER_DIM_2D && !t->is_array &&
                                   nir_tex_instr_src_index(t, nir_tex_src_offset) < 0 && ci >= 0 &&
                                   t->src[ci].src.ssa->num_components == 2 &&
                                   (li < 0 || rp_is_zero(nir_get_scalar(t->src[li].src.ssa, 0)));
                const bool ok = shape && rp_is_own_coord(nir_get_scalar(t->src[ci].src.ssa, 0), 0) &&
                                rp_is_own_coord(nir_get_scalar(t->src[ci].src.ssa, 1), 1);
                if (ok) continue;
                bad |= tb;
                if (why_size && !why[0]) {
                    if (!shape) {
                        snprintf(why, why_size,
                                 "tex %u: read() of an array, offset, level or %u-D coordinate",
                                 t->texture_index, ci >= 0 ? t->src[ci].src.ssa->num_components : 0);
                    } else {
                        char x[160], y[160];
                        rp_describe(nir_get_scalar(t->src[ci].src.ssa, 0), x, sizeof(x), 0);
                        rp_describe(nir_get_scalar(t->src[ci].src.ssa, 1), y, sizeof(y), 0);
                        snprintf(why, why_size, "tex %u read at (%s, %s)", t->texture_index, x, y);
                    }
                }
            }
        }
    }
    if (why_size && !why[0]) snprintf(why, why_size, "%s", sampled_why);
    return seen & ~bad;
}

/* Which fragment texture slots are only ever sampled/read in ways the TMU path
 * takes (rp_tmu_try), and which argument samplers are only used with them. */
static void rp_scan_tmu(nir_shader *s, uint32_t *tex_ok, uint32_t *smp_ok,
                        uint32_t tex_smp[MFCS_MAX_TEXTURES]) {
    uint32_t tex_bad = 0, smp_bad = 0, tex_seen = 0, smp_seen = 0;
    memset(tex_smp, 0, MFCS_MAX_TEXTURES * sizeof(tex_smp[0]));
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_tex) continue;
                nir_tex_instr *t = nir_instr_as_tex(instr);
                const uint32_t tb = 1u << (t->texture_index & 31);
                tex_seen |= tb;
                const bool sampled = t->op == nir_texop_tex || t->op == nir_texop_txb ||
                                     t->op == nir_texop_txl || t->op == nir_texop_txd;
                if (sampled) {
                    smp_seen |= 1u << (t->sampler_index & 31);
                    if ((t->texture_index & 31) < MFCS_MAX_TEXTURES)
                        tex_smp[t->texture_index & 31] |= 1u << (t->sampler_index & 31);
                }
                if (t->op == nir_texop_txs) continue; /* size queries read the parameter block */
                const bool ok = (sampled || t->op == nir_texop_txf) && !t->is_array && !t->is_shadow &&
                                t->sampler_dim == GLSL_SAMPLER_DIM_2D && t->dest_type == nir_type_float32 &&
                                nir_tex_instr_src_index(t, nir_tex_src_offset) < 0 &&
                                nir_tex_instr_src_index(t, nir_tex_src_min_lod) < 0;
                if (!ok) {
                    tex_bad |= tb;
                    if (sampled) smp_bad |= 1u << (t->sampler_index & 31);
                }
            }
        }
    }
    /* a sampler shared with a memory-path slot keeps its full key */
    nir_foreach_function_impl(impl, s){nir_foreach_block(block, impl){
        nir_foreach_instr(instr, block){if (instr->type != nir_instr_type_tex) continue;
    nir_tex_instr *t = nir_instr_as_tex(instr);
    if (tex_bad & (1u << (t->texture_index & 31))) smp_bad |= 1u << (t->sampler_index & 31);
}
}
}
*tex_ok = tex_seen & ~tex_bad;
*smp_ok = smp_seen & ~smp_bad;
/* if the units could run out, some reads would fall back to the memory
    * path, which needs the exact format: keep full keys then */
uint32_t pairs[MF_MAX_DRAW_TEXTURES + 1], npairs = 0;
nir_foreach_function_impl(impl, s) {
    nir_foreach_block(block, impl) {
        nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex || npairs > MF_MAX_DRAW_TEXTURES) continue;
            nir_tex_instr *t = nir_instr_as_tex(instr);
            if (!(*tex_ok & (1u << (t->texture_index & 31))) || t->op == nir_texop_txs) continue;
            const uint32_t pr = (t->texture_index << 8) | (t->op == nir_texop_txf ? 0xff : t->sampler_index);
            uint32_t i;
            for (i = 0; i < npairs && pairs[i] != pr; i++)
                ;
            if (i == npairs) pairs[npairs++] = pr;
        }
    }
}
if (npairs > MF_MAX_DRAW_TEXTURES) *tex_ok = *smp_ok = 0;
}

/* Applications and WindowServer keep many specialized PSOs. Retain their
 * immutable translation in Mesa's compact form between variant builds.
 * Pack before publishing RP_X_DONE. Each compiler gets a private reader. */
static bool rp_pack_template(struct rp_stage *stage) {
    stage->options = stage->tmpl->options;
    blob_init(&stage->packed);
    nir_serialize(&stage->packed, stage->tmpl, false);
    if (stage->packed.out_of_memory) return false;
    ralloc_free(stage->tmpl);
    stage->tmpl = NULL;
    return true;
}

static nir_shader *rp_clone_template(const struct rp_stage *stage) {
    struct blob_reader reader;
    blob_reader_init(&reader, stage->packed.data, stage->packed.size);
    return nir_deserialize(NULL, stage->options, &reader);
}

static void rp_destroy_locked(struct mfrp_pipeline *p) {
    if (p->variants) rp_drain_locked();
    for (struct rp_variant *v = p->variants, *n; v; v = n) {
        n = v->next;
        if (v->ok) mf_pipeline_destroy(&g_dev, &v->rp);
        free(v);
    }
    ralloc_free(p->vs.tmpl);
    ralloc_free(p->fs.tmpl);
    blob_finish(&p->vs.packed);
    blob_finish(&p->fs.packed);
    free(p->ddesc);
    free(p->share_key);
    pthread_cond_destroy(&p->cond);
    pthread_mutex_destroy(&p->lock);
    free(p);
}

static uint64_t rp_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* drops a reference; the last one frees the pipeline */
static void rp_unref(struct mfrp_pipeline *p) {
    pthread_mutex_lock(&p->lock);
    const bool last = --p->refs == 0;
    pthread_mutex_unlock(&p->lock);
    if (!last) return;
    pthread_mutex_lock(&g_lock);
    rp_destroy_locked(p);
    pthread_mutex_unlock(&g_lock);
}

static bool rp_predict_key(const struct mfrp_pipeline *p, struct rp_key *key);
static struct rp_variant *rp_get_variant(struct mfrp_pipeline *p, const struct rp_key *key, char *err,
                                         size_t err_size);
static int rp_stage_key(const struct mfrp_pipeline *p, const struct rp_stage *st,
                        const struct mfrp_stage_bindings *b, uint8_t *tex_key, uint32_t *swz_key,
                        struct sampler_key *smp_key, const char *what, char *err, size_t err_size);
static void rp_canonical_key(const struct mfrp_pipeline *p, struct rp_key *key);
static void rp_queue_compile(struct mfrp_pipeline *p, const struct rp_key *key);

_Static_assert(sizeof(struct mfrp_linked_function) == sizeof(struct mf_air_linked_function) &&
                   offsetof(struct mfrp_linked_function, bitcode) ==
                       offsetof(struct mf_air_linked_function, bitcode) &&
                   offsetof(struct mfrp_linked_function, size) ==
                       offsetof(struct mf_air_linked_function, size),
               "mfrp_linked_function mirrors mf_air_linked_function");

static const struct mf_air_constants *rp_constants(const struct mfcs_constants *in,
                                                   struct mf_air_constants *out) {
    _Static_assert(MF_AIR_MAX_FUNCTION_CONSTANTS == 128 && MF_AIR_FC_BYTES == 16, "fc layout");
    if (!in || !(in->set[0] | in->set[1])) return NULL;
    memset(out, 0, sizeof(*out));
    for (unsigned i = 0; i < 128; i++)
        if ((in->set[i >> 6] >> (i & 63)) & 1ull) mf_air_constant_set(out, i, in->bytes[i], 16);
    return out;
}

/* deferred pipelines with the same description (mfrp_pipeline_desc.defer_translation) */
static pthread_mutex_t g_rp_share_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mfrp_pipeline *g_rp_share;
/* counters (mfrp_debug_counts) */
static uint64_t g_rp_ntranslations, g_rp_ncompiles;

/* The AIR of both stages translated into the pipeline's NIR templates, and what the draws need
 * from them (attributes, texture masks); false + err if it does not translate or does not fit the
 * pipeline. Runs in mfrp_pipeline_create, or on a compile thread for defer_translation. */
/* One entry per linked pair of QuartzCore stages. Never store pointers,
 * Metal resources or unresolved descriptor addresses. Only the deferred
 * (WS) path uses this cache. All sizes covered by the payload checksum. */
struct rp_disk_pair {
    uint32_t vs_size, fs_size, varying_count;
    struct mf_air_info vs, fs;
};

static bool rp_disk_key(const struct mfrp_pipeline_desc *d, uint8_t digest[32]);

static bool rp_disk_read(struct mfrp_pipeline *p, const uint8_t digest[32], struct mf_air_varyings *vary) {
    size_t n = 0;
    struct rp_disk_pair *pair = mf_air_cache_read(&g_dev, digest, &n);
    if (!pair) return false;
    if (n <= sizeof(*pair) || !pair->vs_size || !pair->fs_size ||
        sizeof(*pair) + (size_t)pair->vs_size + pair->fs_size != n || pair->vs.stage != MESA_SHADER_VERTEX ||
        pair->fs.stage != MESA_SHADER_FRAGMENT || pair->varying_count > MF_AIR_MAX_VARYINGS) {
        free(pair);
        return false;
    }
    const uint8_t *bytes = (const uint8_t *)(pair + 1);
    blob_init(&p->vs.packed);
    blob_init(&p->fs.packed);
    blob_write_bytes(&p->vs.packed, bytes, pair->vs_size);
    blob_write_bytes(&p->fs.packed, bytes + pair->vs_size, pair->fs_size);
    bool ok = !p->vs.packed.out_of_memory && !p->fs.packed.out_of_memory;
    if (ok) {
        p->vs.info = pair->vs;
        p->fs.info = pair->fs;
        vary->count = pair->varying_count;
        p->vs.options = p->fs.options = mf_nir_options(&g_dev);
        p->vs.tmpl = rp_clone_template(&p->vs);
        p->fs.tmpl = rp_clone_template(&p->fs);
        ok = p->vs.tmpl && p->fs.tmpl;
    }
    if (!ok) {
        ralloc_free(p->vs.tmpl);
        ralloc_free(p->fs.tmpl);
        memset(&p->vs.info, 0, sizeof(p->vs.info));
        memset(&p->fs.info, 0, sizeof(p->fs.info));
        p->vs.tmpl = p->fs.tmpl = NULL;
        vary->count = 0;
        blob_finish(&p->vs.packed);
        blob_finish(&p->fs.packed);
        blob_init(&p->vs.packed);
        blob_init(&p->fs.packed);
    }
    free(pair);
    return ok;
}

static void rp_disk_write(const struct mfrp_pipeline *p, const uint8_t digest[32], uint32_t count) {
    if (p->vs.packed.size + p->fs.packed.size > (8u << 20)) return;
    struct rp_disk_pair pair = {.vs_size = p->vs.packed.size,
                                .fs_size = p->fs.packed.size,
                                .varying_count = count,
                                .vs = p->vs.info,
                                .fs = p->fs.info};
    struct blob data;
    blob_init(&data);
    blob_write_bytes(&data, &pair, sizeof(pair));
    blob_write_bytes(&data, p->vs.packed.data, pair.vs_size);
    blob_write_bytes(&data, p->fs.packed.data, pair.fs_size);
    if (!data.out_of_memory) mf_air_cache_write(&g_dev, digest, data.data, data.size);
    blob_finish(&data);
}

/* The fragment function's name in messages and pipeline names: "-" when the pipeline has none */
static const char *rp_fs_name(const struct mfrp_pipeline_desc *d) {
    return d->fs_bitcode && d->fs_name ? d->fs_name : "-";
}

/* The fragment stage of a pipeline without a fragment function (fragmentFunction nil with
 * rasterisation on: depth and stencil are tested and written as usual, no colour is written).
 * An empty fragment shader stands in for it, as v3dv adds one (noop_fs) to a pipeline without
 * a fragment stage. It writes no colour output, so the V3D compiler emits no TLB colour write;
 * the Z it writes instead is the rasterised one (passthrough Z), which also turns early Z off
 * for the pipeline. mfrp_pipeline_create turns its colour writes and blending off. */
static nir_shader *rp_null_fs(struct mf_air_info *info) {
    memset(info, 0, sizeof(*info));
    info->stage = MESA_SHADER_FRAGMENT;
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(&g_dev), "-");
    return b.shader;
}

struct rp_config {
    unsigned slot;
    uint32_t size;
    const uint8_t *bytes;
};

static bool rp_config_instr(nir_builder *b, nir_intrinsic_instr *in, void *arg) {
    const struct rp_config *cfg = arg;
    if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]) ||
        nir_src_as_uint(in->src[0]) != cfg->slot || !nir_src_is_const(in->src[1]))
        return false;
    const uint64_t off = nir_src_as_uint(in->src[1]);
    const unsigned bytes = in->def.bit_size / 8, n = in->def.num_components;
    if (bytes < 1 || off + (uint64_t)bytes * n > cfg->size) return false;
    nir_const_value v[NIR_MAX_VEC_COMPONENTS];
    memset(v, 0, sizeof(v));
    for (unsigned i = 0; i < n; i++) {
        uint64_t x = 0;
        memcpy(&x, cfg->bytes + off + i * bytes, bytes);
        v[i] = nir_const_value_for_raw_uint(x, in->def.bit_size);
    }
    b->cursor = nir_before_instr(&in->instr);
    nir_def_replace(&in->def, nir_build_imm(b, n, in->def.bit_size, v));
    return true;
}

static int rp_find_field(const struct mfrp_pipeline *p, uint64_t buffer, uint64_t offset, unsigned bytes) {
    for (uint32_t i = 0; i < p->nfields; i++)
        if (p->field[i].buffer == buffer && p->field[i].offset == offset && p->field[i].bytes == bytes)
            return (int)i;
    return -1;
}

struct rp_values {
    const struct mfrp_pipeline *p;
    const uint8_t *known; /* rp_key.fs_values */
};

static enum rp_value rp_known_value(const struct rp_values *k, const nir_intrinsic_instr *in, unsigned c) {
    const unsigned bytes = in->def.bit_size / 8;
    const int i =
        rp_find_field(k->p, nir_src_as_uint(in->src[0]), nir_src_as_uint(in->src[1]) + c * bytes, bytes);
    return i < 0 ? RP_ANY : (enum rp_value)(k->known[i / 4] >> i % 4 * 2 & 3);
}

/* Loads of known values become these values. */
static bool rp_values_instr(nir_builder *b, nir_intrinsic_instr *in, void *arg) {
    const struct rp_values *k = arg;
    if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]) ||
        !nir_src_is_const(in->src[1]))
        return false;
    const unsigned n = in->def.num_components, bits = in->def.bit_size;
    unsigned known = 0;
    for (unsigned c = 0; c < n; c++)
        known += rp_known_value(k, in, c) != RP_ANY;
    if (!known) return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def *v[NIR_MAX_VEC_COMPONENTS];
    for (unsigned c = 0; c < n; c++) {
        const enum rp_value x = rp_known_value(k, in, c);
        if (x == RP_ANY)
            v[c] = nir_load_ubo(b, 1, bits, in->src[0].ssa, nir_iadd_imm(b, in->src[1].ssa, c * (bits / 8)),
                                .access = nir_intrinsic_access(in), .align_mul = bits / 8, .align_offset = 0,
                                .range_base = nir_intrinsic_range_base(in), .range = nir_intrinsic_range(in));
        else
            v[c] =
                x == RP_ONE_FLOAT ? nir_imm_floatN_t(b, 1.0, bits) : nir_imm_intN_t(b, x == RP_ONE_INT, bits);
    }
    nir_def_replace(&in->def, nir_vec(b, v, n));
    return true;
}

/* Folds constants and drops what they do not select. With cfg, the loads of the configuration are
 * constants too: done to a pipeline's template once without it (the translated offsets are sums until
 * they are folded), then to each variant's copy with it, before the passes that would otherwise walk
 * everything the shader can do. */
static void rp_fold(nir_shader *s, const struct rp_config *cfg, const struct rp_values *values) {
    bool progress = true;
    while (progress) {
        progress = false;
        if (cfg)
            NIR_PASS(progress, s, nir_shader_intrinsics_pass, rp_config_instr, nir_metadata_control_flow,
                     (void *)cfg);
        if (values)
            NIR_PASS(progress, s, nir_shader_intrinsics_pass, rp_values_instr, nir_metadata_control_flow,
                     (void *)values);
        NIR_PASS(progress, s, nir_opt_constant_folding);
        NIR_PASS(progress, s, nir_opt_dead_cf);
        NIR_PASS(progress, s, nir_lower_vars_to_ssa);
        NIR_PASS(progress, s, nir_opt_copy_prop);
        NIR_PASS(progress, s, nir_opt_remove_phis);
        NIR_PASS(progress, s, nir_opt_dce);
    }
    NIR_PASS(_, s, nir_remove_dead_variables, nir_var_function_temp, NULL);
    nir_shader_gather_info(s, nir_shader_get_entrypoint(s));
}

/* Notes the places in its buffers that a large fragment function reads at fixed addresses. */
static void rp_find_fields(struct mfrp_pipeline *p) {
    if (p->fs.info.instructions < RP_LARGE_VALUES || p->fs.info.config_buffer) return;
    nir_shader *s = rp_clone_template(&p->fs);
    NIR_PASS(_, s, nir_lower_returns);
    rp_fold(s, NULL, NULL);
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]) ||
                    !nir_src_is_const(in->src[1]))
                    continue;
                const uint64_t buffer = nir_src_as_uint(in->src[0]), at = nir_src_as_uint(in->src[1]);
                const unsigned bytes = in->def.bit_size / 8;
                for (unsigned c = 0; c < in->def.num_components; c++) {
                    const uint64_t offset = at + c * bytes;
                    if (buffer < MFCS_MAX_BUFFERS && offset < 4096 && bytes && bytes <= 4 &&
                        p->nfields < RP_MAX_FIELDS && rp_find_field(p, buffer, offset, bytes) < 0)
                        p->field[p->nfields++] =
                            (struct rp_field){(uint16_t)offset, (uint8_t)buffer, (uint8_t)bytes};
                }
            }
        }
    }
    ralloc_free(s);
}

/* Notes which bytes of its configuration the fragment function reads: the others, padding for one, hold
 * anything and must not make another version. */
static void rp_find_config_reads(struct mfrp_pipeline *p) {
    if (!p->fs.info.config_buffer) return;
    const unsigned slot = p->fs.info.config_buffer - 1u;
    nir_foreach_function_impl(impl, p->fs.tmpl) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_load_ubo) continue;
                const bool known = nir_src_is_const(in->src[0]);
                if (known && nir_src_as_uint(in->src[0]) != slot) continue;
                uint64_t at = 0, end = RP_MAX_CONFIG;
                if (known && nir_src_is_const(in->src[1])) {
                    at = nir_src_as_uint(in->src[1]);
                    end = at + (uint64_t)in->def.num_components * (in->def.bit_size / 8);
                }
                for (; at < end && at < RP_MAX_CONFIG; at++)
                    p->config_read[at] = true;
            }
        }
    }
}

static unsigned rp_count_instrs(nir_shader *s) {
    unsigned n = 0;
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(b, impl) {
            nir_foreach_instr(i, b) n++;
        }
    }
    return n;
}

/* get_num_samples(): the pipeline's */
static bool rp_samples_instr(nir_builder *b, nir_intrinsic_instr *in, void *arg) {
    if (in->intrinsic != nir_intrinsic_load_rasterization_samples_amd) return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def_replace(&in->def, nir_imm_int(b, *(const int *)arg));
    return true;
}

#define MFRP_MAX_VALUES 64u /* V3D_MAX_FS_INPUTS and V3D_MAX_GS_INPUTS */

/* The 32-bit values a fragment shader takes in, as the V3D compiler counts them. */
static unsigned rp_count_inputs(nir_shader *fs) {
    unsigned n = 0;
    nir_foreach_shader_in_variable(v, fs) {
        const struct glsl_type *type = glsl_without_array(v->type);
        if (v->data.location == VARYING_SLOT_POS || v->data.location == VARYING_SLOT_PNTC ||
            v->data.location == VARYING_SLOT_PRIMITIVE_ID)
            continue; /* not from the vertex function */
        n += glsl_count_vec4_slots(v->type, false, false) *
             (glsl_type_is_struct(type) ? 4 : glsl_get_vector_elements(type));
    }
    return n;
}

static bool rp_translate(struct mfrp_pipeline *p, const struct mfrp_pipeline_desc *d, char *err,
                         size_t err_size) {
    __atomic_fetch_add(&g_rp_ntranslations, 1, __ATOMIC_RELAXED);
    struct mf_air_varyings vary;
    memset(&vary, 0, sizeof(vary));
    for (unsigned loc = 0; d->has_vertex_desc && loc < MFRP_MAX_ATTRS; loc++)
        if (d->attr[loc].format && d->attr[loc].buffer < MFCS_MAX_BUFFERS)
            vary.vertex_buffers |= 1u << d->attr[loc].buffer;
    /* the stages' function constants (struct mfcs_constants -> mf_air_constants) */
    struct mf_air_constants fcs[2];
    const struct mf_air_constants *vs_fc = rp_constants(d->vs_constants, &fcs[0]);
    const struct mf_air_constants *fs_fc = rp_constants(d->fs_constants, &fcs[1]);
    const uint64_t t0 = rp_now_us();
    uint8_t digest[32];
    /* Both application and deferred pipelines translate the same AIR.
    * Linked functions remain excluded by rp_disk_key. */
    const bool cacheable = rp_disk_key(d, digest);
    const bool hit = cacheable && rp_disk_read(p, digest, &vary);
    if (!hit) {
        const bool serial = mf_serial_llvm();
        if (serial) pthread_mutex_lock(&g_front_lock);
        p->vs.tmpl = mf_air_to_nir_linked(&g_dev, d->vs_bitcode, d->vs_size, d->vs_name, vs_fc,
                                          (const struct mf_air_linked_function *)d->vs_linked,
                                          d->vs_linked_count, &vary, &p->vs.info, err, err_size);
        if (p->vs.tmpl && d->fs_bitcode)
            p->fs.tmpl = mf_air_to_nir_linked(&g_dev, d->fs_bitcode, d->fs_size, d->fs_name, fs_fc,
                                              (const struct mf_air_linked_function *)d->fs_linked,
                                              d->fs_linked_count, &vary, &p->fs.info, err, err_size);
        else if (p->vs.tmpl)
            p->fs.tmpl = rp_null_fs(&p->fs.info);
        if (serial) pthread_mutex_unlock(&g_front_lock);
    } else {
        logf_("mfrp: AIR disk hit %s", p->name);
    }
    /* without a fragment function nothing reads the vertex function's varyings */
    if (!d->fs_bitcode) vary.count = 0;
    const uint64_t t_air = rp_now_us() - t0;
    if (!p->vs.tmpl || !p->fs.tmpl) return false;
    if (!hit) {
        int samples = p->samples;
        NIR_PASS(_, p->fs.tmpl, nir_shader_intrinsics_pass, rp_samples_instr, nir_metadata_control_flow,
                 &samples);
    }
    for (unsigned i = 0; d->has_vertex_desc && i < p->vs.info.indirect_count; i++) {
        /* the number is the pointed-to buffer's: a vertex buffer there would be hidden by it */
        for (unsigned loc = 0; loc < MFRP_MAX_ATTRS; loc++) {
            if (!(p->vs.info.vertex_input_mask & (1u << loc)) ||
                d->attr[loc].buffer != p->vs.info.indirect[i].slot)
                continue;
            snprintf(err, err_size, "%s: no buffer number left for its argument buffer's buffers",
                     d->vs_name);
            return false;
        }
    }
    if (p->vs.info.stage != MESA_SHADER_VERTEX || p->fs.info.stage != MESA_SHADER_FRAGMENT) {
        snprintf(err, err_size, "%s / %s are not a vertex and a fragment function", d->vs_name,
                 rp_fs_name(d));
        return false;
    }
    /* The fragment shader takes the clip distances in as well. With layers all of them go through the geometry
    * shader, which also needs the position, the layer and the point size. A layer that the fragment function reads
    * is the same one. */
    unsigned values = rp_count_inputs(p->fs.tmpl) + p->vs.tmpl->info.clip_distance_array_size;
    if (p->vs.info.writes_layer) {
        values += 5;
        if (nir_find_variable_with_location(p->vs.tmpl, nir_var_shader_out, VARYING_SLOT_PSIZ)) values++;
        if (nir_find_variable_with_location(p->fs.tmpl, nir_var_shader_in, VARYING_SLOT_LAYER)) values--;
    }
    if (values > MFRP_MAX_VALUES) {
        snprintf(err, err_size, "%s hands %u values on to %s, the GPU has room for %u", d->vs_name, values,
                 rp_fs_name(d), MFRP_MAX_VALUES);
        return false;
    }
    for (unsigned i = 0; i < 8; i++) {
        if ((p->fs.info.fb_fetch_mask & (1u << i)) && (i >= MFRP_MAX_RTS || !d->color[i].pixel_format)) {
            snprintf(err, err_size, "%s reads colour attachment %u, which the pipeline does not have",
                     d->fs_name, i);
            return false;
        }
    }
    if (p->ms.alpha_to_coverage && p->ms.alpha_to_one && (p->fs.info.render_target_mask & ~1u)) {
        /* Metal: coverage from output 0's alpha, then that alpha written as 1, the other outputs'
       * alpha kept; V3D's alpha to one is every output's or (lowered in the shader) before the
       * coverage is taken */
        snprintf(err, err_size,
                 "%s: alpha to coverage with alpha to one and more than one colour output is not "
                 "supported",
                 d->fs_name);
        return false;
    }
    if (p->samples == 4 && p->fs.info.fb_fetch_mask) {
        /* the TLB read of a 4x tile buffer returns the four samples; which one a fragment should
       * see (and whether it runs per sample) is not worked out for Metal's programmable blending */
        snprintf(err, err_size,
                 "%s reads colour attachments (framebuffer fetch) in a 4x multisampled pipeline, "
                 "which is not supported",
                 d->fs_name);
        return false;
    }
    if (p->vs.info.vertex_input_mask) {
        if (!d->has_vertex_desc) {
            snprintf(err, err_size,
                     "%s has [[stage_in]] attributes but the pipeline has no vertex descriptor", d->vs_name);
            return false;
        }
        for (unsigned loc = 0; loc < MFRP_MAX_ATTRS; loc++) {
            if (!(p->vs.info.vertex_input_mask & (1u << loc))) continue;
            const struct mfrp_vertex_attr *a = &d->attr[loc];
            uint8_t type = 0;
            const unsigned comps = rp_vertex_format(a->format, &type);
            if (!comps || a->buffer >= MFCS_MAX_BUFFERS) {
                snprintf(err, err_size, "vertex attribute %u: format %u is not supported", loc, a->format);
                return false;
            }
            if (d->layout[a->buffer].step_function == 0) {
                snprintf(err, err_size, "vertex attribute %u: constant step function is not supported", loc);
                return false;
            }
            const unsigned n = p->nattrs++;
            p->attr_loc[n] = (uint8_t)loc;
            /* UChar2 can feed either integer or floating-point shader inputs.
          * The latter need numeric conversion without normalization. */
            if (type == MF_ATTR_UBYTE) {
                nir_variable *input = nir_find_variable_with_location(p->vs.tmpl, nir_var_shader_in,
                                                                      VERT_ATTRIB_GENERIC0 + loc);
                if (input && glsl_get_base_type(input->type) == GLSL_TYPE_FLOAT) type = MF_ATTR_UBYTE_SCALED;
            }
            p->attr_type[n] = type;
            p->attr_comps[n] = (uint8_t)comps;
            p->attr_buf[n] = a->buffer;
            p->attr_off[n] = a->offset;
        }
    }
    /* 26B131 fixed_vert_lph_spc: the AIR always returns buffer(2)'s
    * float4x4 times attribute(0) as position. Only trust the inspected AIR,
    * never a shader name or a guessed layout. */
    if (d->vs_bitcode && d->vs_size == 11536 && !d->vs_linked_count && d->vs_name &&
        !strcmp(d->vs_name, "fixed_vert_lph_spc") && p->nattrs && p->attr_loc[0] == 0 &&
        d->attr[0].format == 31 && d->attr[0].buffer == 1 && d->attr[0].offset == 0 &&
        d->layout[1].stride == 48 && d->layout[1].step_function == 1 && d->layout[1].step_rate == 1 &&
        (p->vs.info.buffer_mask & 4)) {
        static const uint8_t expected[32] = {0x2f, 0x96, 0xbd, 0xab, 0x73, 0xe9, 0x05, 0x34, 0x35, 0x7d, 0x2b,
                                             0xdd, 0x96, 0x98, 0x9d, 0xd4, 0x06, 0xd5, 0x0d, 0x1d, 0xe3, 0x59,
                                             0xe9, 0x54, 0x48, 0x33, 0xbd, 0x01, 0xc7, 0x0e, 0xcc, 0xb6};
        struct mesa_blake3 hash;
        uint8_t digest[32];
        _mesa_blake3_init(&hash);
        _mesa_blake3_update(&hash, d->vs_bitcode, d->vs_size);
        _mesa_blake3_final(&hash, digest);
        p->qc_fixed_position = !memcmp(digest, expected, sizeof(digest));
    }
    // Capture before the translated templates are released on either
    // a cache hit or a fresh translation. Stores and atomics set this flag.
    p->vs.read_only = !p->vs.tmpl->info.writes_memory;
    p->fs.read_only = !p->fs.tmpl->info.writes_memory;
    for (unsigned i = 0; i < p->nrt; i++)
        if ((p->fs.info.fb_fetch_mask & (1u << i)) && mf_format_norm(p->rt_fmt[i]) == 127) {
            snprintf(err, err_size,
                     "colour attachment %u: 8-bit signed normalised targets cannot be read back", i);
            return false;
        }
    if (!p->vs.read_only && !p->discard) {
        snprintf(err, err_size,
                 "a vertex function without a position can only be used with rasterization off");
        return false;
    }
    rp_scan_textures(p->vs.tmpl, &p->vs.tex_mask, &p->vs.smp_mask);
    rp_scan_textures(p->fs.tmpl, &p->fs.tex_mask, &p->fs.smp_mask);
    rp_scan_buffer_bounds(p->vs.tmpl, &p->vs.ptr_ok_mask, p->vs.ptr);
    rp_scan_buffer_bounds(p->fs.tmpl, &p->fs.ptr_ok_mask, p->fs.ptr);
    rp_scan_tmu(p->fs.tmpl, &p->fs.tmu_tex_mask, &p->fs.tmu_smp_mask, p->fs.tmu_tex_smp);
    char own_why[1024];
    p->fs_instrs = rp_count_instrs(p->fs.tmpl);
    p->fs.own_pixel_mask = rp_scan_own_pixel(p->fs.tmpl, own_why, sizeof(own_why));
    logf_("mfrp: pipeline %s: VS %u / FS %u LLVM instructions, %u varyings, RTs %u, buffers vs 0x%x fs 0x%x, "
          "textures vs 0x%x fs 0x%x (read at the pixel 0x%x%s%s), fb fetch 0x%x, attributes %u (AIR "
          "translated in "
          "%llu ms)",
          p->name, p->vs.info.instructions, p->fs.info.instructions, vary.count, p->nrt,
          p->vs.info.buffer_mask, p->fs.info.buffer_mask, p->vs.tex_mask, p->fs.tex_mask,
          p->fs.own_pixel_mask, own_why[0] ? "; not: " : "", own_why, p->fs.info.fb_fetch_mask, p->nattrs,
          (unsigned long long)(t_air / 1000));
    /* The whole fragment shader of a refused read(), for working out new
     * own-pixel forms: MFCS_LOG_NIR, or a file /private/tmp/mfcs_log_nir. */
    if (own_why[0] && !strstr(own_why, " sampled ") && g_log &&
        (getenv("MFCS_LOG_NIR") || access("/private/tmp/mfcs_log_nir", F_OK) == 0))
        nir_print_shader(p->fs.tmpl, g_log);
    if (hit) {
        rp_find_config_reads(p);
        ralloc_free(p->vs.tmpl);
        ralloc_free(p->fs.tmpl);
        p->vs.tmpl = p->fs.tmpl = NULL;
        return true;
    }
    if (p->fs.info.config_buffer) rp_fold(p->fs.tmpl, NULL, NULL);
    rp_find_config_reads(p);
    if (!rp_pack_template(&p->vs) || !rp_pack_template(&p->fs)) {
        snprintf(err, err_size, "out of memory storing translated shader");
        return false;
    }
    if (cacheable) rp_disk_write(p, digest, vary.count);
    return true;
}

static struct mfrp_pipeline *rp_deferred_create(struct mfrp_pipeline *p, const struct mfrp_pipeline_desc *d,
                                                char *err, size_t err_size);

struct mfrp_pipeline *mfrp_pipeline_create(const struct mfrp_pipeline_desc *d, char *err, size_t err_size) {
    err[0] = 0;
    if (!g_ok) {
        snprintf(err, err_size, "GPU back end not initialised");
        return NULL;
    }
    /* rasterizationEnabled NO: the vertex function is run for its buffer stores. Both faces are
     * culled (struct mf_draw's discard), so no tile's list gets a primitive, the render-time vertex
     * shader never runs and each store is made once a vertex, by the coordinate shader. */
    struct mfrp_pipeline_desc vertex_only;
    if (!d->rasterization_enabled) {
        vertex_only = *d;
        vertex_only.fs_bitcode = NULL;
        vertex_only.fs_name = NULL;
        vertex_only.fs_linked = NULL;
        vertex_only.fs_constants = NULL;
        vertex_only.fs_size = 0;
        vertex_only.fs_linked_count = 0;
        vertex_only.alpha_to_coverage = vertex_only.alpha_to_one = 0;
        d = &vertex_only;
    }
    /* no fragment function: depth/stencil only (rp_null_fs) */
    if (!d->fs_bitcode && (d->fs_size || d->fs_linked_count)) {
        snprintf(err, err_size, "fragment stage state without a fragment function");
        return NULL;
    }
    if (d->sample_count > 1 && d->sample_count != 4) {
        snprintf(err, err_size, "%u samples per pixel: V3D rasterises 1 or 4 (rasterSampleCount)",
                 d->sample_count);
        return NULL;
    }
    struct mfrp_pipeline *p = calloc(1, sizeof(*p));
    if (!p) {
        snprintf(err, err_size, "out of memory");
        return NULL;
    }
    snprintf(p->name, sizeof(p->name), "%s+%s", d->vs_name, rp_fs_name(d));
    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->cond, NULL);
    p->refs = 1;
    p->samples = d->sample_count == 4 ? 4 : 1;
    p->ms.msaa = p->samples == 4;
    p->topology_class = d->topology_class;
    p->discard = !d->rasterization_enabled;
    p->ms.alpha_to_coverage = p->ms.msaa && d->alpha_to_coverage;
    p->ms.alpha_to_one = d->alpha_to_one != 0;
    for (unsigned i = 0; i < MFRP_MAX_RTS; i++) {
        p->color[i] = d->color[i];
        if (!d->fs_bitcode) {
            /* nothing to write: the attachments keep their contents (Metal draws no colour) */
            p->color[i].write_mask = 0;
            p->color[i].blend = 0;
        }
        if (!d->color[i].pixel_format) continue;
        bool ok;
        p->rt_fmt[i] = rp_rt_format(d->color[i].pixel_format, &ok);
        if (!ok) {
            snprintf(err, err_size,
                     "colour attachment %u: pixel format %u is not supported as a render target", i,
                     d->color[i].pixel_format);
            free(p);
            return NULL;
        }
        if (p->rt_fmt[i] == MF_FORMAT_BGR10_XR &&
            (i || p->samples != 1 || p->color[i].blend || p->ms.alpha_to_one)) {
            snprintf(err, err_size,
                     "BGR10_XR requires single-sample colour 0 without fixed blending or alpha-to-one");
            free(p);
            return NULL;
        }
        if (p->color[i].blend &&
            (rp_blend_factor(d->color[i].src_rgb) == 0xff || rp_blend_factor(d->color[i].dst_rgb) == 0xff ||
             rp_blend_factor(d->color[i].src_a) == 0xff || rp_blend_factor(d->color[i].dst_a) == 0xff ||
             d->color[i].op_rgb > 4 || d->color[i].op_a > 4)) {
            snprintf(err, err_size, "colour attachment %u: dual-source blending is not supported", i);
            free(p);
            return NULL;
        }
        p->nrt = i + 1;
        if (mf_format_is_int(p->rt_fmt[i])) p->color[i].blend = 0; /* integers are never blended */
        if (!p->color[i].blend) continue;
        if (mf_format_norm(p->rt_fmt[i]) == 127) {
            snprintf(err, err_size, "colour attachment %u: 8-bit signed normalised targets cannot be blended",
                     i);
            free(p);
            return NULL;
        }
        if (!rp_format_has_alpha(p->rt_fmt[i])) {
            p->color[i].src_rgb = rp_opaque_factor(p->color[i].src_rgb);
            p->color[i].dst_rgb = rp_opaque_factor(p->color[i].dst_rgb);
            p->color[i].dst_a = rp_opaque_factor(p->color[i].dst_a);
            if (p->color[i].src_a != 10) p->color[i].src_a = rp_opaque_factor(p->color[i].src_a);
        }
        p->ms.soft_blend |= !mf_format_tlb_resolvable(p->rt_fmt[i]);
    }
    for (unsigned i = 0; p->ms.soft_blend && i < p->nrt; i++) {
        struct mfrp_color_desc *t = &p->color[i];
        p->ms.blend[i].func_rgb = t->blend ? t->op_rgb : PIPE_BLEND_ADD; /* the same numbers in Metal */
        p->ms.blend[i].func_a = t->blend ? t->op_a : PIPE_BLEND_ADD;
        p->ms.blend[i].src_rgb = t->blend ? rp_pipe_factor(t->src_rgb) : PIPE_BLENDFACTOR_ONE;
        p->ms.blend[i].dst_rgb = t->blend ? rp_pipe_factor(t->dst_rgb) : PIPE_BLENDFACTOR_ZERO;
        p->ms.blend[i].src_a = t->blend ? rp_pipe_factor(t->src_a) : PIPE_BLENDFACTOR_ONE;
        p->ms.blend[i].dst_a = t->blend ? rp_pipe_factor(t->dst_a) : PIPE_BLENDFACTOR_ZERO;
        t->blend = 0;
    }
    memcpy(p->layout, d->layout, sizeof(p->layout));

    if (d->defer_translation) {
        /* translated on a compile thread (mfrp_draw_ready queues it again if it is cancelled) */
        if (d->vs_linked_count || d->fs_linked_count) {
            snprintf(err, err_size, "linked functions are not taken with deferred translation");
            free(p);
            return NULL;
        }
        return rp_deferred_create(p, d, err, err_size);
    }
    if (!rp_translate(p, d, err, err_size)) goto fail;
    /* Applications can create entire libraries of unused PSOs at login.
    * Validate AIR now, but build only variants requested by draw_ready
    * or rp_get_variant. WindowServer retains its deferred worker.
    * A fragment shader that takes long to compile is the exception: to the
    * application a pipeline is compiled when its creation returns, and it may
    * have given a draw no time for it. */
    struct rp_key pk;
    if (p->fs_instrs >= RP_LARGE_FS && mfrp_pipeline_config(p, NULL) < 0 && rp_predict_key(p, &pk)) {
        char why[256] = "";
        const uint64_t t0 = rp_now_us();
        const bool ok = rp_get_variant(p, &pk, why, sizeof(why)) != NULL;
        logf_("mfrp: %s: %u NIR instructions, compiled at creation in %llu ms%s%s", p->name, p->fs_instrs,
              (unsigned long long)((rp_now_us() - t0) / 1000), ok ? "" : ": ", why);
    }
    return p;

fail:
    logf_("mfrp: pipeline %s+%s refused: %s", d->vs_name, rp_fs_name(d), err);
    pthread_mutex_lock(&g_lock);
    rp_destroy_locked(p);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

void mfrp_pipeline_destroy(struct mfrp_pipeline *p) {
    if (!p) return;
    if (p->share_key) {
        /* a shared deferred pipeline: released when its last creator releases it */
        pthread_mutex_lock(&g_rp_share_lock);
        pthread_mutex_lock(&p->lock);
        const bool last = --p->app_refs == 0;
        if (last) p->destroyed = true; /* queued compiles of it are dropped */
        pthread_mutex_unlock(&p->lock);
        if (last) {
            for (struct mfrp_pipeline **pp = &g_rp_share; *pp; pp = &(*pp)->share_next)
                if (*pp == p) {
                    *pp = p->share_next;
                    break;
                }
        }
        pthread_mutex_unlock(&g_rp_share_lock);
        rp_unref(p);
        return;
    }
    pthread_mutex_lock(&p->lock);
    p->destroyed = true; /* queued compiles of it are dropped */
    pthread_mutex_unlock(&p->lock);
    rp_unref(p);
}

int mfrp_pipeline_config(const struct mfrp_pipeline *p, uint32_t *size) {
    const unsigned slot = p ? p->fs.info.config_buffer : 0;
    const uint32_t n = slot ? p->fs.info.buffer_size[slot - 1] : 0;
    if (!n || n > RP_MAX_CONFIG) return -1;
    if (size) *size = n;
    return (int)slot - 1;
}

/* The draw's configuration goes into its key: the bytes the caller gives, or with fs_values the ones it
 * lets the CPU read at the configuration's binding. Neither: the shader reads the buffer itself, with
 * everything it can do compiled in. */
static void rp_config_key(const struct mfrp_pipeline *p, const struct mfrp_draw_state *st,
                          struct rp_key *key) {
    uint32_t size = 0;
    const int slot = mfrp_pipeline_config(p, &size);
    if (slot < 0) return;
    const struct mfcs_buffer *b = &st->fs.buffers[slot];
    const void *config = NULL;
    if (st->config)
        config = st->config_size >= size ? st->config : NULL;
    else if (st->fs_values && b->bytes)
        config = b->bytes_len >= size ? b->bytes : NULL;
    else if (st->fs_values && b->contents)
        config = b->size >= size ? b->contents : NULL;
    if (!config) return;
    key->config_size = size;
    for (uint32_t i = 0; i < size; i++)
        key->config[i] = p->config_read[i] ? ((const uint8_t *)config)[i] : 0;
}
