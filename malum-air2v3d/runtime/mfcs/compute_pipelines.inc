/* Compute pipelines: variant keys, what a kernel uses, creation.
 * Part of mfcs.c, which is compiled as a whole. */
/* ---- pipelines and variants ------------------------------------------------ */

struct sampler_key {
    uint8_t used, min_linear, mag_linear, addr_s, addr_t, normalized, border, mip;
    uint8_t addr_r, compare; /* r address mode (3D); MTLCompareFunction (sample_compare) */
    uint8_t aniso;           /* maxAnisotropy (0, 1: none) */
    uint8_t pad_;
    /* LOD clamps in u4.8 (V3D's SAMPLER_STATE precision): lod_min, and lod_max as 0xfff minus it
    * so that a zeroed key is Metal's default 0 .. no limit; lod_min <= max */
    uint16_t lod_min, lod_max_c;
};

#define SMP_LOD_ONE 256u
#define SMP_LOD_TOP 0xfffu /* 15.996: V3D's largest; textures have at most 15 levels */
static uint16_t smp_lod_q(float l) {
    if (!(l > 0.0f)) return 0; /* negative and NaN: 0 (LODs below 0 select level 0 like 0 does) */
    const float q = l * SMP_LOD_ONE + 0.5f;
    return q >= (float)SMP_LOD_TOP ? SMP_LOD_TOP : (uint16_t)q;
}
/* clamps [lo, hi] into a key; Apple applies the minimum then the maximum, so hi wins over a
 * larger lo (r2u/lod.m: lodMinClamp 3, lodMaxClamp 1 samples level 1) */
static void smp_key_lod(struct sampler_key *k, float lo, float hi, unsigned aniso) {
    const uint16_t qh = smp_lod_q(hi), ql = smp_lod_q(lo);
    k->lod_min = ql < qh ? ql : qh;
    k->lod_max_c = (uint16_t)(SMP_LOD_TOP - qh);
    k->aniso = (uint8_t)(aniso > 16 ? 16 : aniso > 1 ? aniso : 0);
}
static void smp_key_from(struct sampler_key *k, const struct mfcs_sampler *bs) {
    if (bs->lod_clamp)
        smp_key_lod(k, bs->lod_min, bs->lod_max, bs->max_aniso);
    else
        smp_key_lod(k, 0.0f, 1e9f, bs->max_aniso);
}
static float smp_lod_min_f(const struct sampler_key *k) {
    return k->lod_min / (float)SMP_LOD_ONE;
}
static float smp_lod_max_f(const struct sampler_key *k) {
    return (SMP_LOD_TOP - k->lod_max_c) / (float)SMP_LOD_ONE;
}

struct rp_unit {
    uint8_t tex; /* texture slot */
    uint8_t smp; /* sampler key index (argument samplers, then inline), 0xff = none (read) */
};

struct variant_key {
    uint32_t raster_reads;
    /* whole: the size of a whole group; local is smaller for a partial one (cs_boxes) */
    uint32_t local[3], whole[3];
    uint8_t bounded;                      /* dispatchThreads: guard against the thread count */
    uint8_t coarsened;                    /* virtual threadgroup > 256 coarsened onto 256x1x1 HW WG */
    uint16_t ib_w, ib_h;                  /* explicit compute imageblock dimensions (0 = none) */
    uint16_t tg_len[MFCS_MAX_TG_BUFFERS]; /* [[threadgroup(n)]] buffer bytes (16-aligned, 0 = unused) */
    uint8_t tex_fmt[MFCS_MAX_TEXTURES];   /* index into k_formats + 1, 0 = unused */
    uint32_t tex_swz[MFCS_MAX_TEXTURES];  /* channel swizzle of reads (swz_norm), 0 = none */
    struct sampler_key smp[MFCS_MAX_SAMPLERS + MF_AIR_MAX_INLINE_SAMPLERS]; /* + inline samplers */
};

struct variant {
    float us_per_wg; /* measured GPU time of one workgroup, the highest of late; 0 = not run yet */
    float peak_us;   /* the highest ever */
    bool uneven;     /* has a loop that runs a different number of times per thread */
    struct variant_key key;
    struct mf_compute_pipeline cp;
    struct rp_unit units[MF_CS_MAX_TEXTURES];
    struct compute_fetches fetches;
    uint32_t nunits;
    bool ok;
    struct variant *next;
};

struct mfcs_pipeline {
    nir_shader *tmpl;
    struct mf_air_info info;
    char name[128];
    bool retile_ok;
    bool coarsen_ok;
    bool has_subgroup, has_barrier, bar_in_loop, bar_if_phi;
    uint32_t buf_used_mask,
        buf_write_mask;  /* buffers the code touches / writes (declared ones may be neither) */
    bool writes_unknown; /* it stores in a way the masks do not describe */
    uint32_t tex_read_mask, tex_write_mask, tex_query_mask, smp_mask;
    uint32_t exact_tex_mask; /* mfcs_pipeline_set_exact_sampling */
    /* held while a variant is looked up or compiled, never together with g_lock */
    pthread_mutex_t compile_lock;
    struct variant *variants; /* stay until the pipeline goes */
    uint32_t nvariants;
};

static bool is_ib_flush(const nir_instr *instr) {
    if (instr->type != nir_instr_type_intrinsic) return false;
    const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
    return in->intrinsic == nir_intrinsic_image_store &&
           nir_intrinsic_image_dim(in) == GLSL_SAMPLER_DIM_SUBPASS;
}

static bool is_parallel_ib_flush(const nir_instr *instr) {
    if (!is_ib_flush(instr)) return false;
    return (nir_intrinsic_access(nir_instr_as_intrinsic(instr)) & ACCESS_COHERENT) != 0;
}

static bool cf_list_has_wg_barrier(struct exec_list *list, bool *in_loop, bool inside_loop,
                                   bool *if_bad_jump) {
    bool found = false;
    foreach_list_typed(nir_cf_node, node, node, list) {
        switch (node->type) {
        case nir_cf_node_block: {
            nir_block *b = nir_cf_node_as_block(node);
            nir_foreach_instr(instr, b) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                const bool is_bar =
                    in->intrinsic == nir_intrinsic_barrier && nir_intrinsic_execution_scope(in) != SCOPE_NONE;
                if (is_bar || is_parallel_ib_flush(instr)) {
                    found = true;
                    if (inside_loop && in_loop) *in_loop = true;
                }
            }
            break;
        }
        case nir_cf_node_if: {
            nir_if *nif = nir_cf_node_as_if(node);
            bool tb = cf_list_has_wg_barrier(&nif->then_list, in_loop, inside_loop, if_bad_jump);
            bool eb = cf_list_has_wg_barrier(&nif->else_list, in_loop, inside_loop, if_bad_jump);
            if (tb || eb) {
                found = true;
                if (if_bad_jump) {
                    nir_block *tl = nir_if_last_then_block(nif);
                    nir_block *el = nir_if_last_else_block(nif);
                    if (nir_block_ends_in_jump(tl) || nir_block_ends_in_jump(el)) *if_bad_jump = true;
                }
            }
            break;
        }
        case nir_cf_node_loop: {
            nir_loop *loop = nir_cf_node_as_loop(node);
            if (cf_list_has_wg_barrier(&loop->body, in_loop, true, if_bad_jump)) found = true;
            break;
        }
        default:
            break;
        }
    }
    return found;
}

static bool is_group_size_load(const nir_intrinsic_instr *in) {
    return in->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(in->src[0]) &&
           nir_src_as_uint(in->src[0]) == MFCS_PARAM_UBO && nir_src_is_const(in->src[1]) &&
           nir_src_as_uint(in->src[1]) == MF_AIR_GROUP_PARAM_OFF;
}

/* What the kernel uses: textures read / written / queried, samplers, and
 * whether it depends on the threadgroup shape (re-tileable vs coarsenable). */
static void scan_template(struct mfcs_pipeline *p) {
    bool shape = p->tmpl->info.shared_size > 0 || p->info.tg_buffer_mask;
    bool has_subgroup = false;
    bool has_barrier = false, bar_in_loop = false, bar_if_phi = false;
    nir_foreach_function_impl(impl, p->tmpl) {
        has_barrier |= cf_list_has_wg_barrier(&impl->body, &bar_in_loop, false, &bar_if_phi);
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex) {
                    nir_tex_instr *t = nir_instr_as_tex(instr);
                    if (t->op == nir_texop_txs || t->op == nir_texop_query_levels) {
                        p->tex_query_mask |= 1u << (t->texture_index & 31);
                    } else {
                        p->tex_read_mask |= 1u << (t->texture_index & 31);
                        if (t->op != nir_texop_txf && t->op != nir_texop_txf_ms)
                            p->smp_mask |= 1u << (t->sampler_index & 31);
                    }
                    continue;
                }
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                switch (in->intrinsic) {
                case nir_intrinsic_load_ubo:
                    if (is_group_size_load(in)) shape = true;
                    FALLTHROUGH;
                case nir_intrinsic_load_ssbo:
                case nir_intrinsic_get_ssbo_size:
                    p->buf_used_mask |=
                        nir_src_is_const(in->src[0]) ? 1u << (nir_src_as_uint(in->src[0]) & 31) : ~0u;
                    break;
                case nir_intrinsic_store_ssbo:
                case nir_intrinsic_ssbo_atomic:
                case nir_intrinsic_ssbo_atomic_swap: {
                    const nir_src *bi = &in->src[in->intrinsic == nir_intrinsic_store_ssbo ? 1 : 0];
                    p->buf_write_mask |= nir_src_is_const(*bi) ? 1u << (nir_src_as_uint(*bi) & 31) : ~0u;
                    break;
                }
                case nir_intrinsic_image_store:
                    if (nir_src_is_const(in->src[0]))
                        p->tex_write_mask |= 1u << (nir_src_as_uint(in->src[0]) & 31);
                    else
                        p->writes_unknown = true;
                    break;
                case nir_intrinsic_store_deref:
                case nir_intrinsic_deref_atomic:
                case nir_intrinsic_deref_atomic_swap:
                    if (!nir_deref_mode_must_be(nir_src_as_deref(in->src[0]), nir_var_function_temp |
                                                                                  nir_var_shader_temp |
                                                                                  nir_var_mem_shared))
                        p->writes_unknown = true;
                    break;
                case nir_intrinsic_load_local_invocation_id:
                case nir_intrinsic_load_local_invocation_index:
                case nir_intrinsic_load_workgroup_id:
                case nir_intrinsic_load_num_workgroups:
                case nir_intrinsic_load_workgroup_size:
                case nir_intrinsic_barrier:
                case nir_intrinsic_load_shared:
                case nir_intrinsic_store_shared:
                    shape = true;
                    break;
                case nir_intrinsic_load_subgroup_id:
                case nir_intrinsic_load_num_subgroups:
                case nir_intrinsic_load_subgroup_invocation:
                case nir_intrinsic_load_subgroup_size:
                    shape = true;
                    has_subgroup = true;
                    break;
                default:
                    if (nir_intrinsic_infos[in->intrinsic].name) {
                        const char *nm = nir_intrinsic_infos[in->intrinsic].name;
                        if (strstr(nm, "shared"))
                            shape = true;
                        else if ((strstr(nm, "store") || strstr(nm, "atomic")) && !strstr(nm, "scratch"))
                            p->writes_unknown = true;
                        if (strstr(nm, "subgroup") || strstr(nm, "quad") || strstr(nm, "shuffle") ||
                            strstr(nm, "ballot") || strstr(nm, "vote")) {
                            shape = true;
                            has_subgroup = true;
                        }
                    }
                    break;
                }
            }
        }
    }
    p->buf_used_mask |= p->buf_write_mask;
    p->retile_ok = !shape;
    /* SIMD-group operations are fine: a hardware thread keeps its lane for every virtual thread
    * (vidx = k * 256 + hardware index), so one round of the k loop is whole virtual SIMD-groups */
    p->coarsen_ok = !bar_if_phi;
    p->has_subgroup = has_subgroup;
    p->has_barrier = has_barrier;
    p->bar_in_loop = bar_in_loop;
    p->bar_if_phi = bar_if_phi;
}

struct mfcs_pipeline *mfcs_pipeline_create(const void *bitcode, size_t size, const char *name,
                                           const struct mf_air_constants *constants, char *err,
                                           size_t err_size) {
    return mfcs_pipeline_create_linked(bitcode, size, name, constants, NULL, 0, err, err_size);
}

#define CS_DISK_MAGIC 0x43534e31u /* 'CSN1' */

struct cs_disk_entry {
    uint32_t magic;
    uint32_t nir_size;
    struct mf_air_info info;
};

/* Deterministic disk-cache digest for a compute AIR->NIR translation, mirroring rp_disk_key().
 * Linked functions are excluded; mf_air_cache_read/write fold in the binary LC_UUID and devinfo. */
static bool cs_disk_key(const void *bitcode, size_t size, const char *name,
                        const struct mf_air_constants *constants, unsigned linked_count,
                        uint8_t digest[32]) {
    if (!bitcode || !size || !name || !name[0] || linked_count) return false;
    struct mesa_blake3 b;
    _mesa_blake3_init(&b);
    _mesa_blake3_update(&b, "CS-NIR-1", 8);
    const uint32_t name_len = (uint32_t)strlen(name);
    _mesa_blake3_update(&b, &name_len, sizeof(name_len));
    _mesa_blake3_update(&b, name, name_len);
    const uint64_t bc_size = (uint64_t)size;
    _mesa_blake3_update(&b, &bc_size, sizeof(bc_size));
    _mesa_blake3_update(&b, bitcode, size);
    const uint64_t none[2] = {0, 0};
    _mesa_blake3_update(&b, constants ? constants->set : none, sizeof(none));
    for (unsigned i = 0; constants && i < MF_AIR_MAX_FUNCTION_CONSTANTS; i++)
        if ((constants->set[i >> 6] >> (i & 63)) & 1ull)
            _mesa_blake3_update(&b, constants->value[i], MF_AIR_FC_BYTES);
    _mesa_blake3_final(&b, digest);
    return true;
}

static bool cs_disk_read(struct mfcs_pipeline *p, const uint8_t digest[32]) {
    size_t n = 0;
    struct cs_disk_entry *ent = mf_air_cache_read(&g_dev, digest, &n);
    if (!ent) return false;
    if (n <= sizeof(*ent) || ent->magic != CS_DISK_MAGIC || !ent->nir_size ||
        sizeof(*ent) + (size_t)ent->nir_size != n || ent->info.stage != MESA_SHADER_COMPUTE) {
        free(ent);
        return false;
    }
    struct blob_reader reader;
    blob_reader_init(&reader, (const uint8_t *)(ent + 1), ent->nir_size);
    nir_shader *nir = nir_deserialize(NULL, mf_nir_options(&g_dev), &reader);
    if (!nir || reader.overrun) {
        ralloc_free(nir);
        free(ent);
        return false;
    }
    p->tmpl = nir;
    p->info = ent->info;
    free(ent);
    return true;
}

static void cs_disk_write(const struct mfcs_pipeline *p, const uint8_t digest[32]) {
    struct blob packed;
    blob_init(&packed);
    nir_serialize(&packed, p->tmpl, false);
    if (!packed.out_of_memory && packed.size > 0 && packed.size <= (8u << 20)) {
        struct cs_disk_entry ent = {
            .magic = CS_DISK_MAGIC,
            .nir_size = (uint32_t)packed.size,
            .info = p->info,
        };
        struct blob data;
        blob_init(&data);
        blob_write_bytes(&data, &ent, sizeof(ent));
        blob_write_bytes(&data, packed.data, packed.size);
        if (!data.out_of_memory) mf_air_cache_write(&g_dev, digest, data.data, data.size);
        blob_finish(&data);
    }
    blob_finish(&packed);
}

struct mfcs_pipeline *mfcs_pipeline_create_linked(const void *bitcode, size_t size, const char *name,
                                                  const struct mf_air_constants *constants,
                                                  const struct mfrp_linked_function *linked,
                                                  unsigned linked_count, char *err, size_t err_size) {
    err[0] = 0;
    if (!g_ok) {
        snprintf(err, err_size, "mfcs: GPU back end not initialised");
        return NULL;
    }
    /* diagnosis: MFCS_DUMP=<folder> keeps each kernel's bitcode for a translation off the board */
    const char *dump = getenv("MFCS_DUMP");
    if (dump && !strchr(name, '/')) {
        static int serial;
        char path[512];
        snprintf(path, sizeof(path), "%s/%03d-%s.bc", dump, __atomic_fetch_add(&serial, 1, __ATOMIC_RELAXED),
                 name);
        FILE *f = fopen(path, "wx");
        if (f) {
            fwrite(bitcode, 1, size, f);
            fclose(f);
        }
    }
    struct mfcs_pipeline *p = calloc(1, sizeof(*p));
    if (!p) {
        snprintf(err, err_size, "out of memory");
        return NULL;
    }
    uint8_t digest[32];
    const bool cacheable = cs_disk_key(bitcode, size, name, constants, linked_count, digest);
    const bool hit = cacheable && cs_disk_read(p, digest);
    if (!hit) {
        struct mf_air_varyings vary;
        memset(&vary, 0, sizeof(vary));
        const bool serial = mf_serial_llvm();
        if (serial) pthread_mutex_lock(&g_front_lock);
        const uint64_t translate_start = mf_perf_now_ns();
        p->tmpl = mf_air_to_nir_linked(&g_dev, bitcode, size, name, constants,
                                       (const struct mf_air_linked_function *)linked, linked_count, &vary,
                                       &p->info, err, err_size);
        mf_perf_record_setup(mf_perf_now_ns() - translate_start, 0);
        if (serial) pthread_mutex_unlock(&g_front_lock);
    } else {
        logf_("mfcs: AIR disk hit %s", name);
    }
    if (!p->tmpl) {
        free(p);
        return NULL;
    }
    if (p->info.stage != MESA_SHADER_COMPUTE) {
        snprintf(err, err_size, "%s is not a kernel function", name);
        ralloc_free(p->tmpl);
        free(p);
        return NULL;
    }
    if (!hit && cacheable) cs_disk_write(p, digest);
    snprintf(p->name, sizeof(p->name), "%s", name);
    pthread_mutex_init(&p->compile_lock, NULL);
    scan_template(p);
    if (p->bar_in_loop && g_log && getenv("MFCS_LOG_NIR")) nir_print_shader(p->tmpl, g_log);
    logf_("mfcs: pipeline %s: %u LLVM instructions, buffers 0x%x textures r 0x%x w 0x%x q 0x%x, "
          "samplers 0x%x (+%u inline), %s",
          name, p->info.instructions, p->info.buffer_mask, p->tex_read_mask, p->tex_write_mask,
          p->tex_query_mask, p->smp_mask, p->info.inline_sampler_count,
          p->retile_ok ? "re-tileable" : "fixed threadgroup shape");
    return p;
}

struct mfcs_pipeline *mfcs_pipeline_create_fc(const void *bitcode, size_t size, const char *name,
                                              const uint64_t fc_set[2], const uint32_t fc_val[128], char *err,
                                              size_t err_size) {
    if (!fc_set || !(fc_set[0] | fc_set[1]))
        return mfcs_pipeline_create(bitcode, size, name, NULL, err, err_size);
    struct mf_air_constants c;
    memset(&c, 0, sizeof(c));
    for (unsigned i = 0; i < 128; i++)
        if ((fc_set[i >> 6] >> (i & 63)) & 1ull) mf_air_constant_set(&c, i, &fc_val[i], sizeof(uint32_t));
    return mfcs_pipeline_create(bitcode, size, name, &c, err, err_size);
}

struct mfcs_pipeline *mfcs_pipeline_create_raw(const void *bitcode, size_t size, const char *name,
                                               const uint64_t fc_set[2], const uint8_t fc_bytes[128][16],
                                               char *err, size_t err_size) {
    _Static_assert(MF_AIR_MAX_FUNCTION_CONSTANTS == 128 && MF_AIR_FC_BYTES == 16, "fc layout");
    if (!fc_set || !fc_bytes || !(fc_set[0] | fc_set[1]))
        return mfcs_pipeline_create(bitcode, size, name, NULL, err, err_size);
    struct mf_air_constants c;
    memset(&c, 0, sizeof(c));
    for (unsigned i = 0; i < 128; i++)
        if ((fc_set[i >> 6] >> (i & 63)) & 1ull) mf_air_constant_set(&c, i, fc_bytes[i], 16);
    return mfcs_pipeline_create(bitcode, size, name, &c, err, err_size);
}

void mfcs_pipeline_destroy(struct mfcs_pipeline *p) {
    if (!p) return;
    pthread_mutex_lock(&g_lock);
    rp_drain_queued_locked(); /* a queued dispatch runs its code */
    for (struct variant *v = p->variants, *n; v; v = n) {
        n = v->next;
        if (v->ok) mf_compute_destroy(&g_dev, &v->cp);
        free(v);
    }
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_destroy(&p->compile_lock);
    ralloc_free(p->tmpl);
    free(p);
}

uint32_t mfcs_pipeline_max_threads(const struct mfcs_pipeline *p) {
    /* with SIMD-group operations larger groups work (MetalPerformanceShaders dispatches 2 x 256 without
    * asking), but an app that asks gets the size the hardware runs in one go */
    return p && (p->retile_ok || (p->coarsen_ok && !p->has_subgroup)) ? MFCS_MAX_COARSEN_WG : V3D_MAX_WG;
}

uint32_t mfcs_pipeline_most_threads(const struct mfcs_pipeline *p) {
    return p && (p->retile_ok || p->coarsen_ok) ? MFCS_MAX_COARSEN_WG : V3D_MAX_WG;
}

uint32_t mfcs_pipeline_static_shared(const struct mfcs_pipeline *p) {
    return p ? p->tmpl->info.shared_size : 0;
}

uint32_t mfcs_pipeline_tg_buffer_mask(const struct mfcs_pipeline *p) {
    return p ? p->info.tg_buffer_mask : 0;
}

uint32_t mfcs_pipeline_tg_buffer_size(const struct mfcs_pipeline *p, unsigned n) {
    return p && n < MFCS_MAX_TG_BUFFERS ? p->info.tg_buffer_size[n] : 0;
}

uint32_t mfcs_pipeline_imageblock_pixel_bytes(const struct mfcs_pipeline *p) {
    return p ? p->info.imageblock_pixel_bytes : 0;
}

uint32_t mfcs_pipeline_tile_rt_mask(const struct mfcs_pipeline *p) {
    return p ? p->info.tile_rt_mask : 0;
}

uint32_t mfcs_pipeline_tex_write_mask(const struct mfcs_pipeline *p) {
    return p ? p->tex_write_mask : 0;
}

void mfcs_pipeline_set_exact_sampling(struct mfcs_pipeline *p, uint32_t tex_mask) {
    if (p) p->exact_tex_mask = tex_mask;
}

/* Formats whose TMU result is not the exact value: RGB10A2 and the 16-bit floats return
 * as fp16 and filter in fp16. On the Pi (cand-2z4, hw-2z6pre2) the TMU gave RGB10A2's 2-bit
 * alpha 1/3 and 2/3 as fp16 0.33325 and 0.66650, so the mean of two texels of alpha 1 and 2 came
 * out 0.49988 and a mip level stored alpha 1 where Apple's GPU stores 2 (2.0x the tolerance two
 * levels down: a level is made from the one above); a 32-bit return did not change it (the
 * filtering is the format's). 8-bit formats are exact in fp16; 32-bit floats already take the
 * memory path when filtered. */
static bool tmu_inexact_format(const struct fmt_desc *f) {
    return f && (f->id == F_RGB10A2 || f->id == F_RGBA16F || f->id == F_RG16F || f->id == F_R16F ||
                 f->id == F_RG11B10F || f->id == F_RGB9E5);
}
