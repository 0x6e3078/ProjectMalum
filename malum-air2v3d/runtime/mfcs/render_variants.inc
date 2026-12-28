/* Compiling one variant of a render pipeline.
 * Part of mfcs.c, which is compiled as a whole. */

static int rp_indirect(const struct mf_air_indirect *all, unsigned count, unsigned i, unsigned *slot,
                       unsigned *buffer, unsigned *id) {
    if (i >= count) return 0;
    *slot = all[i].slot;
    *buffer = all[i].buffer;
    *id = all[i].id;
    return 1;
}

int mfrp_pipeline_indirect(const struct mfrp_pipeline *p, unsigned stage, unsigned i, unsigned *slot,
                           unsigned *buffer, unsigned *id) {
    const struct mf_air_info *info = p ? (stage ? &p->fs.info : &p->vs.info) : NULL;
    return info && rp_indirect(info->indirect, info->indirect_count, i, slot, buffer, id);
}

int mfrp_pipeline_indirect_texture(const struct mfrp_pipeline *p, unsigned stage, unsigned i, unsigned *slot,
                                   unsigned *buffer, unsigned *id) {
    const struct mf_air_info *info = p ? (stage ? &p->fs.info : &p->vs.info) : NULL;
    return info && rp_indirect(info->indirect_texture, info->indirect_texture_count, i, slot, buffer, id);
}

/* fragment [[buffer(n)]] -> UBO RP_UBO_FS_BUF + n */
static void rp_remap_fs_buffers(nir_shader *s) {
    nir_foreach_function_impl(impl, s) {
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0])) continue;
                const unsigned idx = nir_src_as_uint(in->src[0]);
                if (idx >= MFCS_MAX_BUFFERS) continue;
                b.cursor = nir_before_instr(instr);
                nir_src_rewrite(&in->src[0], nir_imm_int(&b, (int)(RP_UBO_FS_BUF + idx)));
            }
        }
        nir_progress(true, impl, nir_metadata_control_flow);
    }
}

/* coordinate shader compiled on a thread of its own, alongside the FS */
struct rp_cs_job {
    nir_shader *vs_bin;
    struct mf_shader cs;
    bool ok;
    uint64_t us;
};

static void *rp_cs_thread(void *data) {
    struct rp_cs_job *j = data;
    const uint64_t t0 = rp_now_us();
    j->ok = mf_pipeline_compile_cs(&g_dev, j->vs_bin, &j->cs, g_log);
    j->us = rp_now_us() - t0;
    return NULL;
}

/* render VS compiled on a thread of its own alongside the FS, against the FS
 * input slots worked out before the FS compile (mf_pipeline_compile_fs_targets_cb) */
struct rp_vs_job {
    struct mfrp_pipeline *p;
    const struct rp_variant *v;
    const nir_shader *vs; /* prepared VS, cloned */
    nir_shader *clone;
    struct mf_fs_inputs in;
    pthread_t t;
    bool started;
    bool ok;
    struct mf_shader out;
    uint64_t us;
};

static void *rp_vs_thread(void *data) {
    struct rp_vs_job *j = data;
    const uint64_t t0 = rp_now_us();
    j->ok = mf_vs_compile_for_inputs(&g_dev, j->clone, &j->in, &j->out, g_log);
    j->clone = NULL;
    j->us = rp_now_us() - t0;
    return NULL;
}

static bool rp_thread_start(pthread_t *t, void *(*fn)(void *), void *arg, bool detached);

/* The borrowable vertex stage of another compiled variant of p whose FS reads
 * the given varyings (in), or NULL. */
static const struct rp_variant *rp_vs_lender(struct mfrp_pipeline *p, const struct rp_variant *v,
                                             const struct mf_render_pipeline *fs_only,
                                             const struct mf_fs_inputs *in) {
    const struct rp_variant *lender = NULL;
    pthread_mutex_lock(&p->lock);
    for (const struct rp_variant *o = p->variants; o && !lender; o = o->next)
        if (o != v && o->state == RP_V_DONE && o->ok && !o->key.layer_prim && !v->key.layer_prim &&
            o->key.points == v->key.points &&
            !memcmp(&o->key.vertex, &v->key.vertex, sizeof(v->key.vertex)) &&
            (fs_only ? mf_pipeline_vs_compatible(&o->rp, fs_only)
                     : (o->rp.vs.prog_data && !o->rp.vs_borrowed && mf_pipeline_fs_inputs_equal(&o->rp, in))))
            lender = o;
    pthread_mutex_unlock(&p->lock);
    return lender;
}

/* Called on the FS compiling thread once its input slots are known: start the
 * render VS unless another variant's vertex stage will be borrowed. */
static void rp_fs_inputs_known(void *ctx, const struct mf_fs_inputs *in) {
    struct rp_vs_job *j = ctx;
    /* MFRP_VS_ALONGSIDE=0: compile the VS after the FS (for measurements) */
    if (getenv("MFRP_VS_ALONGSIDE") && atoi(getenv("MFRP_VS_ALONGSIDE")) == 0) return;
    if (!in->valid || rp_vs_lender(j->p, j->v, NULL, in)) return;
    j->in = *in;
    j->clone = nir_shader_clone(NULL, j->vs);
    if (!rp_thread_start(&j->t, rp_vs_thread, j, false)) {
        ralloc_free(j->clone);
        j->clone = NULL;
        return;
    }
    j->started = true;
}

/* 8 MiB: the compiler recurses over the shader's control flow (as
 * v3d_compile's own strategy threads) */
static bool rp_thread_start(pthread_t *t, void *(*fn)(void *), void *arg, bool detached) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return false;
    pthread_attr_setstacksize(&attr, 8u << 20);
    /* background compiles of predicted variants use idle CPU only: a draw
    * that needs another variant compiles it on its own thread, at its own
    * QoS, ahead of them */
    if (detached)
        pthread_attr_set_qos_class_np(&attr, QOS_CLASS_UTILITY, 0);
    else
        /* a compile's helper threads (coordinate / vertex shader) at its own QoS: a background
       * compile stays background (they used to start at the default QoS, ahead of
       * WindowServer's own work) */
        pthread_attr_set_qos_class_np(&attr, qos_class_self(), 0);
    if (detached) pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    const bool ok = pthread_create(t, &attr, fn, arg) == 0;
    pthread_attr_destroy(&attr);
    return ok;
}

/* Metal BGR10_XR uses B:G:R in bits 0:10:20 and has no alpha.
 * Use a single uint tile word. The AIR template stays format-independent
 * for disk caching. Specialize its clone before V3D lowers shader I/O. */
struct rp_xr_lower {
    nir_variable *packed;
    unsigned mask;
    bool invalid;
};

static nir_def *rp_xr_half(nir_builder *b, nir_def *v) {
    return nir_channel(b, nir_unpack_half_2x16(b, nir_pack_half_2x16_split(b, v, nir_imm_float(b, 0))), 0);
}

static bool rp_xr_instr(nir_builder *b, nir_intrinsic_instr *in, void *arg) {
    struct rp_xr_lower *x = arg;
    if (in->intrinsic == nir_intrinsic_load_tlb_color_brcm) {
        if (!nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0]) != 0) return false;
        b->cursor = nir_before_instr(&in->instr);
        unsigned i = nir_intrinsic_component(in);
        nir_def *v = nir_imm_float(b, 1);
        if (i < 3) {
            nir_def *word = nir_load_tlb_color_brcm(b, 1, 32, nir_imm_int(b, 0), .base = 0, .component = 0);
            nir_def *n = nir_iand_imm(b, nir_ushr_imm(b, word, 20 - i * 10), 1023);
            /* Exhaustive M5 Max tile reads map codes 1022 and 1023
          * to the same maximum, +1.2509765625 after fp16 conversion. */
            n = nir_umin(b, n, nir_imm_int(b, 1022));
            v = rp_xr_half(b, nir_fmul_imm(b, nir_i2f32(b, nir_iadd_imm(b, n, -384)), 1.0f / 510.0f));
        }
        nir_def_rewrite_uses(&in->def, v);
        nir_instr_remove(&in->instr);
        return true;
    }
    if (in->intrinsic != nir_intrinsic_store_deref) return false;
    nir_variable *var = nir_intrinsic_get_var(in, 0);
    if (!var || var->data.mode != nir_var_shader_out || var->data.location != FRAG_RESULT_DATA0) return false;
    nir_def *rgba = in->src[1].ssa;
    if (glsl_get_base_type(var->type) != GLSL_TYPE_FLOAT || rgba->num_components < 3 ||
        rgba->bit_size != 32 || (nir_intrinsic_write_mask(in) & 7) != 7) {
        x->invalid = true;
        return false;
    }
    b->cursor = nir_before_instr(&in->instr);
    if (!x->packed) {
        x->packed = nir_variable_create(b->shader, nir_var_shader_out, glsl_uint_type(), "xr_word");
        x->packed->data.location = FRAG_RESULT_DATA0;
    }
    nir_def *word = nir_imm_int(b, 0);
    unsigned keep = 0;
    for (unsigned i = 0; i < 3; i++) {
        const unsigned sh = 20 - 10 * i;
        if (!(x->mask & (8u >> i))) {
            keep |= 1023u << sh;
            continue;
        }
        nir_def *c = rp_xr_half(b, nir_channel(b, rgba, i));
        nir_def *code = nir_fadd_imm(b, nir_fmul_imm(b, c, 510.0f), 384.0f);
        code = nir_fmin(b, nir_fmax(b, code, nir_imm_float(b, 0)), nir_imm_float(b, 1023));
        word = nir_ior(b, word, nir_ishl_imm(b, nir_f2u32(b, nir_fround_even(b, code)), sh));
    }
    if (keep) {
        nir_def *dst = nir_load_tlb_color_brcm(b, 1, 32, nir_imm_int(b, 0), .base = 0, .component = 0);
        word = nir_ior(b, word, nir_iand_imm(b, dst, keep));
    }
    nir_store_var(b, x->packed, word, 1);
    nir_instr_remove(&in->instr);
    return true;
}

/* Compiles variant v (state RP_V_COMPILING, owned by the caller) without any
 * global lock: the fragment shader on this thread, the coordinate shader on
 * another and the render vertex shader, which needs the FS's inputs, on a
 * third as soon as those are known (before the FS compile proper), unless
 * an earlier variant whose FS reads the same varyings lends its vertex
 * stage. */
/* V3D has no stencil output. A pipeline with one draws without it first, setting the stencil to 0, and
 * then once for every bit: fragments without the bit are discarded, the others set it. Those draws
 * write nothing else. */
static bool rp_lower_stencil(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    const bool bits = *(const bool *)data;
    if (in->intrinsic != nir_intrinsic_store_deref) return false;
    const nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));
    if (!var || var->data.mode != nir_var_shader_out) return false;
    const bool stencil = var->data.location == FRAG_RESULT_STENCIL;
    if (!stencil && (!bits || var->data.location == FRAG_RESULT_SAMPLE_MASK)) return false;
    if (stencil && bits) {
        b->cursor = nir_before_instr(&in->instr);
        nir_def *v = nir_ushr(b, nir_channel(b, in->src[1].ssa, 0), param(b, RP_PARAM_STENCIL_BIT, 1));
        nir_demote_if(b, nir_ieq_imm(b, nir_iand_imm(b, v, 1), 0));
        b->shader->info.fs.uses_discard = true;
    }
    nir_instr_remove(&in->instr);
    return true;
}

static bool rp_compile_variant(struct mfrp_pipeline *p, struct rp_variant *v) {
    __atomic_fetch_add(&g_rp_ncompiles, 1, __ATOMIC_RELAXED);
    char *err = v->err;
    const size_t err_size = sizeof(v->err);
    const struct rp_key *key = &v->key;
    const uint64_t t0 = rp_now_us();

    nir_shader *fs = rp_clone_template(&p->fs);
    if (key->config_size) {
        const struct rp_config cfg = {
            .slot = p->fs.info.config_buffer - 1u, .size = key->config_size, .bytes = key->config};
        rp_fold(fs, &cfg, NULL);
        logf_("mfrp: %s variant #%u: configuration of %u bytes compiled in, %llu us", p->name, v->serial,
              key->config_size, (unsigned long long)(rp_now_us() - t0));
    }
    NIR_PASS(_, fs, nir_lower_returns);
    bool valued = false;
    for (unsigned i = 0; i < sizeof(key->fs_values); i++)
        valued |= key->fs_values[i] != 0;
    if (valued) rp_fold(fs, NULL, &(struct rp_values){p, key->fs_values});
    if (p->fs.info.writes_stencil) {
        bool bits = key->stencil_bit;
        NIR_PASS(_, fs, nir_shader_intrinsics_pass, rp_lower_stencil, nir_metadata_control_flow, &bits);
        NIR_PASS(_, fs, nir_opt_dce);
        NIR_PASS(_, fs, nir_remove_dead_variables, nir_var_shader_out, NULL);
        nir_shader_gather_info(fs, nir_shader_get_entrypoint(fs));
    }
    rp_remap_fs_buffers(fs);
    if (p->nrt && p->rt_fmt[0] == MF_FORMAT_BGR10_XR) {
        struct rp_xr_lower x = {.mask = p->color[0].write_mask};
        NIR_PASS(_, fs, nir_shader_intrinsics_pass, rp_xr_instr, nir_metadata_control_flow, &x);
        if (x.invalid || (!x.packed && (p->fs.info.render_target_mask & 1))) {
            snprintf(err, err_size, "BGR10_XR requires a floating RGB or RGBA colour");
            ralloc_free(fs);
            return false;
        }
        NIR_PASS(_, fs, nir_opt_dce);
        NIR_PASS(_, fs, nir_remove_dead_variables, nir_var_shader_out, NULL);
    }
    struct lower_ctx lf = {.tex_fmt = key->fs_tex,
                           .tex_swz = key->fs_swz,
                           .smp = key->fs_smp,
                           .ubo = true,
                           .unbound_zero = true,
                           .units = v->units,
                           .nunits = &v->nunits,
                           .tex32 = &v->tex32,
                           .mip_used = &v->mip_used,
                           .mip_slot_base = 0,
#ifdef MALUM_MALI_COMPUTE
                           .tmu_forbidden_mask = ~0u,
#else
                           .tmu_forbidden_mask = key->raster_fragment_mask,
#endif
                           .tex_mem_base = RP_UBO_FS_TEX,
                           .tex_param_base = MFCS_MAX_TEXTURES,
                           .err = err,
                           .err_size = err_size};
    NIR_PASS(_, fs, nir_shader_instructions_pass, lower_instr, nir_metadata_none, &lf);
    if (lf.failed) {
        ralloc_free(fs);
        logf_("mfrp: %s: %s", p->name, err);
        return false;
    }
    fs->info.num_textures = 0;
    fs->info.num_images = 0;
    nir_validate_shader(fs, "mfrp fs");

    nir_shader *vs = rp_clone_template(&p->vs);
    NIR_PASS(_, vs, nir_lower_returns);
    NIR_PASS(_, vs, nir_shader_intrinsics_pass, rp_lower_base_vertex, nir_metadata_control_flow, NULL);
    if (key->points) rp_lower_point_size(vs);
    struct lower_ctx lv = {.tex_fmt = key->vertex.format,
                           .tex_swz = key->vertex.swizzle,
                           .smp = key->vertex.sampler,
                           .ubo = true,
                           .unbound_zero = true,
                           .mip_used = &v->mip_used,
                           .mip_slot_base = MFCS_MAX_TEXTURES,
                           .tex_mem_base = RP_UBO_VS_TEX,
                           .tex_param_base = 0,
                           .err = err,
                           .err_size = err_size};
    NIR_PASS(_, vs, nir_shader_instructions_pass, lower_instr, nir_metadata_none, &lv);
    if (lv.failed) {
        ralloc_free(vs);
        ralloc_free(fs);
        logf_("mfrp: %s: %s", p->name, err);
        return false;
    }
    vs->info.num_textures = 0;
    vs->info.num_images = 0;
    nir_validate_shader(vs, "mfrp vs");
#ifdef MALUM_MALI_COMPUTE
    if (key->layer_prim) {
        ralloc_free(vs);
        ralloc_free(fs);
        snprintf(err, err_size, "%s: layered rendering is not yet supported on Mali-G610", p->name);
        logf_("mfrp: %s", err);
        return false;
    }
    struct mf_fs_ms mali_ms = p->ms;
    mali_ms.points = key->points;
    mali_ms.clip_distances = vs->info.clip_distance_array_size;
    if (!mf_mali_render_compile(&g_dev, vs, fs, p->nattrs, p->attr_loc, p->attr_type, p->attr_comps, p->rt_fmt,
                                p->nrt, &mali_ms, &v->rp, g_log)) {
        snprintf(err, err_size, "%s: Mali-G610 Valhall 3D compile failed", p->name);
        logf_("mfrp: %s", err);
        return false;
    }
    logf_("mfrp: %s variant #%u (Mali-G610): VS %u, FS %u Valhall insns (%llu ms)", p->name, v->serial,
          v->rp.vs.qpu_count, v->rp.fs.qpu_count, (unsigned long long)((rp_now_us() - t0) / 1000));
    return true;
#endif
    mf_vs_prepare(vs);
    struct mf_fs_ms ms = p->ms;
    ms.points = key->points;
    ms.clip_distances = vs->info.clip_distance_array_size;

    if (key->layer_prim) {
        /* layered: the coordinate and vertex shaders are compiled for the layer geometry
       * shader that is made from the vertex outputs and the FS's inputs, after the FS */
        const uint64_t tf = rp_now_us();
        if (!mf_pipeline_compile_fs_targets_cb(&g_dev, fs, p->nattrs, p->attr_comps, p->rt_fmt, p->nrt,
                                               v->tex32, &ms, NULL, NULL, &v->rp, g_log)) {
            ralloc_free(vs);
            snprintf(err, err_size, "%s: V3D compile failed", p->name);
            logf_("mfrp: %s", err);
            return false;
        }
        const uint64_t fs_us = rp_now_us() - tf;
        if (!mf_pipeline_compile_layered_vertex(&g_dev, vs, key->layer_prim - 1, &v->rp, g_log)) {
            snprintf(err, err_size, "%s: V3D compile of the layered vertex stage failed", p->name);
            logf_("mfrp: %s", err);
            return false;
        }
        logf_("mfrp: %s variant #%u%s: VS %u, layer GS %u (%s), FS %u QPU instructions (%llu ms: FS %llu)",
              p->name, v->serial, key->points ? " (points)" : "", v->rp.vs.qpu_count, v->rp.gs.qpu_count,
              key->layer_prim == 1   ? "points"
              : key->layer_prim == 2 ? "lines"
                                     : "triangles",
              v->rp.fs.qpu_count, (unsigned long long)((rp_now_us() - t0) / 1000),
              (unsigned long long)(fs_us / 1000));
        return true;
    }

    struct rp_cs_job cj = {.vs_bin = nir_shader_clone(NULL, vs)};
    pthread_t cst;
    const bool cs_threaded = rp_thread_start(&cst, rp_cs_thread, &cj, false);

    uint8_t comps[MFRP_MAX_ATTRS];
    for (unsigned i = 0; i < p->nattrs; i++)
        comps[i] = p->attr_comps[i];
    struct rp_vs_job vj = {.p = p, .v = v, .vs = vs};
    const uint64_t tf = rp_now_us();
    const bool fs_ok =
        mf_pipeline_compile_fs_targets_cb(&g_dev, fs, p->nattrs, comps, p->rt_fmt, p->nrt, v->tex32, &ms,
                                          rp_fs_inputs_known, &vj, &v->rp, g_log);
    const uint64_t fs_us = rp_now_us() - tf;
    if (cs_threaded)
        pthread_join(cst, NULL);
    else
        rp_cs_thread(&cj);
    if (vj.started) pthread_join(vj.t, NULL);
    /* the VS compiled alongside is used only if the compiled FS has the inputs
    * it was compiled for */
    const bool vs_alongside = vj.started && vj.ok && fs_ok && mf_pipeline_fs_inputs_equal(&v->rp, &vj.in);
    if (vj.started && !vs_alongside) {
        mf_shader_destroy(&g_dev, &vj.out);
        if (fs_ok && vj.ok)
            logf_("mfrp: %s variant #%u: FS inputs differ from the predicted ones, VS compiled again",
                  p->name, v->serial);
    }
    if (!fs_ok || !cj.ok) {
        if (vs_alongside) mf_shader_destroy(&g_dev, &vj.out);
        mf_shader_destroy(&g_dev, &cj.cs);
        ralloc_free(vs);
        if (fs_ok) mf_pipeline_destroy(&g_dev, &v->rp);
        snprintf(err, err_size, "%s: V3D compile failed", p->name);
        logf_("mfrp: %s", err);
        return false;
    }

    const struct rp_variant *lender = rp_vs_lender(p, v, &v->rp, NULL);
    bool ok;
    const uint64_t tv = rp_now_us();
    if (lender) {
        if (vs_alongside) mf_shader_destroy(&g_dev, &vj.out);
        mf_shader_destroy(&g_dev, &cj.cs);
        ralloc_free(vs);
        ok = mf_pipeline_borrow_vs(&g_dev, &v->rp, &lender->rp, g_log);
    } else if (vs_alongside) {
        ralloc_free(vs);
        ok = mf_pipeline_finish_vertex(&g_dev, &cj.cs, &vj.out, &v->rp, g_log);
    } else {
        ok = mf_pipeline_compile_vs_with_cs(&g_dev, vs, &cj.cs, &v->rp, g_log);
    }
    const uint64_t vs_us = rp_now_us() - tv;
    if (!ok) {
        snprintf(err, err_size, "%s: V3D compile failed", p->name);
        logf_("mfrp: %s", err);
        return false;
    }
    logf_("mfrp: %s variant #%u%s: VS %u%s, FS %u QPU instructions, spill %u bytes/thread, %u TMU units "
          "(%llu ms: FS %llu, CS %llu alongside, VS %llu%s)",
          p->name, v->serial, key->points ? " (points)" : "", v->rp.vs.qpu_count, lender ? " (shared)" : "",
          v->rp.fs.qpu_count, v->rp.spill_size_per_thread, v->nunits,
          (unsigned long long)((rp_now_us() - t0) / 1000), (unsigned long long)(fs_us / 1000),
          (unsigned long long)(cj.us / 1000),
          (unsigned long long)((vs_alongside && !lender ? vj.us : vs_us) / 1000),
          vs_alongside && !lender ? " alongside" : "");
    return true;
}

/* Compile v, which the caller has just moved to RP_V_COMPILING, and publish
 * the result. */
static _Thread_local bool t_rp_background; /* a thread of rp_compile_worker */
static void (*g_rp_note)(const char *line);

void mfrp_set_compile_note(void (*note)(const char *line)) {
    __atomic_store_n(&g_rp_note, note, __ATOMIC_RELEASE);
}

static void rp_run_variant(struct mfrp_pipeline *p, struct rp_variant *v) {
    const uint64_t t0 = rp_now_us();
    const bool ok = rp_compile_variant(p, v);
    void (*const note)(const char *) = __atomic_load_n(&g_rp_note, __ATOMIC_ACQUIRE);
    if (note) {
        const time_t now = time(NULL);
        struct tm t;
        char at[16] = "", line[sizeof(p->name) + 2 * RP_MAX_CONFIG + 140];
        if (localtime_r(&now, &t)) strftime(at, sizeof(at), "%H:%M:%S", &t);
        int n =
            snprintf(line, sizeof(line), "%s %s v%u: %u instructions in %llu ms %s", at, p->name, v->serial,
                     ok ? v->rp.fs.qpu_count : 0, (unsigned long long)((rp_now_us() - t0) / 1000),
                     t_rp_background ? "in the background" : "while a draw waited");
        if (v->key.config_size) n += snprintf(line + n, sizeof(line) - (size_t)n, ", configuration ");
        for (uint32_t i = 0; i < v->key.config_size; i++)
            n += snprintf(line + n, sizeof(line) - (size_t)n, "%02x", v->key.config[i]);
        note(line);
    }
    pthread_mutex_lock(&p->lock);
    v->ok = ok;
    v->state = RP_V_DONE;
    pthread_cond_broadcast(&p->cond);
    pthread_mutex_unlock(&p->lock);
}

static struct rp_variant *rp_new_variant_locked(struct mfrp_pipeline *p, const struct rp_key *key,
                                                enum rp_variant_state state) {
    struct rp_variant *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->key = *key;
    v->state = state;
    v->next = p->variants;
    p->variants = v;
    v->serial = ++p->nvariants;
    p->nconfigs += key->config_size != 0;
    return v;
}

/* A new configuration when there are too many: the whole shader draws it. */
static void rp_limit_configs_locked(const struct mfrp_pipeline *p, struct rp_key *key) {
    if (!key->config_size || p->nconfigs < RP_MAX_CONFIGS) return;
    for (const struct rp_variant *v = p->variants; v; v = v->next)
        if (!memcmp(&v->key, key, sizeof(*key))) return;
    key->config_size = 0;
    memset(key->config, 0, sizeof(key->config));
}

/* The variant for 'key': compiled now on this thread if nobody has started
 * it (a queued background compile is taken over), else waited for. Holds no
 * global lock: other passes and compiles go on meanwhile. */
static struct rp_variant *rp_get_variant(struct mfrp_pipeline *p, const struct rp_key *key, char *err,
                                         size_t err_size) {
    pthread_mutex_lock(&p->lock);
    struct rp_variant *v = p->variants;
    while (v && memcmp(&v->key, key, sizeof(*key)))
        v = v->next;
    if (!v) {
        v = rp_new_variant_locked(p, key, RP_V_COMPILING);
        if (!v) {
            pthread_mutex_unlock(&p->lock);
            snprintf(err, err_size, "out of memory");
            return NULL;
        }
        pthread_mutex_unlock(&p->lock);
        rp_run_variant(p, v);
        pthread_mutex_lock(&p->lock);
    } else if (v->state == RP_V_QUEUED) {
        v->state = RP_V_COMPILING;
        pthread_mutex_unlock(&p->lock);
        rp_run_variant(p, v);
        pthread_mutex_lock(&p->lock);
    } else if (v->state == RP_V_COMPILING) {
        const uint64_t t0 = rp_now_us();
        while (v->state != RP_V_DONE)
            pthread_cond_wait(&p->cond, &p->lock);
        logf_("mfrp: %s: waited %llu ms for its compile", p->name,
              (unsigned long long)((rp_now_us() - t0) / 1000));
    }
    const bool ok = v->ok;
    if (!ok) snprintf(err, err_size, "%s", v->err[0] ? v->err : "variant failed to compile");
    pthread_mutex_unlock(&p->lock);
    return ok ? v : NULL;
}
