/* Compile threads, deferred translation, and guessing the variant that draws will need.
 * Part of mfcs.c, which is compiled as a whole. */
/* ---- background compiles ---------------------------------------------------- */

struct rp_job {
    struct rp_job *next;
    struct mfrp_pipeline *p;
    struct rp_variant *v;
};

static pthread_mutex_t g_rpq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rpq_cond = PTHREAD_COND_INITIALIZER;
static struct rp_job *g_rpq_head, *g_rpq_tail;
static unsigned g_rpq_threads, g_rpq_idle;

static unsigned rp_compile_threads(void) {
    const char *e = getenv("MFRP_COMPILE_THREADS");
    if (e && *e) {
        const int n = atoi(e);
        if (n >= 1 && n <= 16) return (unsigned)n;
    }
    if (g_rp_thread_limit) return g_rp_thread_limit;
    int ncpu = 0;
    size_t len = sizeof(ncpu);
    if (sysctlbyname("hw.activecpu", &ncpu, &len, NULL, 0) != 0 || ncpu < 1) ncpu = 2;
    return ncpu > 4 ? 4u : (unsigned)ncpu;
}

static void rp_run_translate(struct mfrp_pipeline *p);

static void *rp_compile_worker(void *arg) {
    (void)arg;
    t_rp_background = true;
    pthread_mutex_lock(&g_rpq_lock);
    for (;;) {
        while (!g_rpq_head) {
            g_rpq_idle++;
            pthread_cond_wait(&g_rpq_cond, &g_rpq_lock);
            g_rpq_idle--;
        }
        struct rp_job *j = g_rpq_head;
        g_rpq_head = j->next;
        if (!g_rpq_head) g_rpq_tail = NULL;
        pthread_mutex_unlock(&g_rpq_lock);

        struct mfrp_pipeline *p = j->p;
        struct rp_variant *v = j->v;
        free(j);
        if (!v) {
            /* a deferred pipeline's translation */
            pthread_mutex_lock(&p->lock);
            const bool tmine = p->xlate == RP_X_QUEUED && !p->destroyed;
            if (tmine)
                p->xlate = RP_X_RUNNING;
            else if (p->xlate == RP_X_QUEUED)
                p->xlate = RP_X_PENDING;
            pthread_mutex_unlock(&p->lock);
            if (tmine) rp_run_translate(p);
            rp_unref(p);
            pthread_mutex_lock(&g_rpq_lock);
            continue;
        }
        pthread_mutex_lock(&p->lock);
        const bool mine = v->state == RP_V_QUEUED && !p->destroyed;
        if (mine) {
            v->state = RP_V_COMPILING;
        } else if (v->state == RP_V_QUEUED) {
            /* the pipeline was released before its compile started */
            v->state = RP_V_DONE;
            v->ok = false;
            snprintf(v->err, sizeof(v->err), "%s: released before it was compiled", p->name);
        }
        pthread_mutex_unlock(&p->lock);
        if (mine) rp_run_variant(p, v);
        rp_unref(p);
        pthread_mutex_lock(&g_rpq_lock);
    }
    return NULL;
}

/* Queues the compile of p's variant for 'key' on the compile threads. */
static void rp_queue_compile(struct mfrp_pipeline *p, const struct rp_key *key) {
    struct rp_job *j = calloc(1, sizeof(*j));
    if (!j) return;
    pthread_mutex_lock(&p->lock);
    struct rp_variant *v = rp_new_variant_locked(p, key, RP_V_QUEUED);
    if (v) p->refs++;
    pthread_mutex_unlock(&p->lock);
    if (!v) {
        free(j);
        return;
    }
    j->p = p;
    j->v = v;
    pthread_mutex_lock(&g_rpq_lock);
    if (g_rpq_tail)
        g_rpq_tail->next = j;
    else
        g_rpq_head = j;
    g_rpq_tail = j;
    if (!g_rpq_idle && g_rpq_threads < rp_compile_threads()) {
        pthread_t t;
        if (rp_thread_start(&t, rp_compile_worker, NULL, true)) g_rpq_threads++;
    }
    const bool no_thread = g_rpq_threads == 0;
    pthread_cond_signal(&g_rpq_cond);
    pthread_mutex_unlock(&g_rpq_lock);
    if (no_thread) logf_("mfrp: %s: no compile thread, compiled at its first draw", p->name);
}

/* ---- versions for the values in a draw's buffers --------------------------- */

/* Which of the values that the fragment function reads are 0 or 1 in this draw. */
static bool rp_values_key(const struct mfrp_pipeline *p, const struct mfrp_draw_state *st,
                          struct rp_key *key) {
    bool any = false;
    for (uint32_t i = 0; i < p->nfields; i++) {
        const struct rp_field *f = &p->field[i];
        const struct mfcs_buffer *b = &st->fs.buffers[f->buffer];
        const uint8_t *data = b->bytes ? b->bytes : b->contents;
        if (!data || (uint32_t)f->offset + f->bytes > (b->bytes ? b->bytes_len : b->size)) continue;
        uint32_t v = 0;
        memcpy(&v, data + f->offset, f->bytes);
        enum rp_value x = RP_ANY;
        if (!v)
            x = RP_ZERO;
        else if ((f->bytes == 4 && v == 0x3f800000) || (f->bytes == 2 && v == 0x3c00))
            x = RP_ONE_FLOAT;
        else if (v == 1)
            x = RP_ONE_INT;
        key->fs_values[i / 4] |= (uint8_t)(x << i % 4 * 2);
        any |= x != RP_ANY;
    }
    return any;
}

/* Whether to make a version for these values: not for ones that appear once and are gone. */
static bool rp_want_values_locked(struct mfrp_pipeline *p, const uint8_t values[RP_MAX_FIELDS / 4]) {
    enum { ENOUGH_DRAWS = 8, MAX_VERSIONS = 16 };
    if (p->nvalue_variants >= MAX_VERSIONS) return false;
    unsigned at = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(p->wanted); i++) {
        if (p->wanted[i].draws && !memcmp(p->wanted[i].values, values, sizeof(p->wanted[i].values))) {
            if (++p->wanted[i].draws < ENOUGH_DRAWS) return false;
            p->wanted[i].draws = 0;
            p->nvalue_variants++;
            return true;
        }
        if (p->wanted[i].draws < p->wanted[at].draws) at = i;
    }
    memcpy(p->wanted[at].values, values, sizeof(p->wanted[at].values));
    p->wanted[at].draws = 1;
    return false;
}

/* The version of the fragment function for the values of this draw, if it is compiled. 'key' is the
 * general one's. */
static struct rp_variant *rp_values_variant(struct mfrp_pipeline *p, const struct mfrp_draw_state *st,
                                            const struct rp_key *key) {
    struct rp_key k = *key;
    if (!st->fs_values || !p->nfields || !rp_values_key(p, st, &k)) return NULL;
    pthread_mutex_lock(&p->lock);
    struct rp_variant *v = p->variants;
    while (v && memcmp(&v->key, &k, sizeof(k)))
        v = v->next;
    const bool order = !v && rp_want_values_locked(p, k.fs_values);
    if (v && (v->state != RP_V_DONE || !v->ok)) v = NULL;
    pthread_mutex_unlock(&p->lock);
    if (order) {
        logf_("mfrp: %s: version %u for the values of its draws", p->name, p->nvalue_variants);
        rp_queue_compile(p, &k);
    }
    return v;
}

/* ---- deferred translation ------------------------------------------------ */

/* Queues the translation of deferred pipeline p (RP_X_PENDING) on the compile threads. */
static void rp_queue_translate(struct mfrp_pipeline *p) {
    struct rp_job *j = calloc(1, sizeof(*j));
    if (!j) return;
    pthread_mutex_lock(&p->lock);
    const bool go = p->xlate == RP_X_PENDING && !p->destroyed;
    if (go) {
        p->xlate = RP_X_QUEUED;
        p->refs++;
    }
    pthread_mutex_unlock(&p->lock);
    if (!go) {
        free(j);
        return;
    }
    j->p = p;
    pthread_mutex_lock(&g_rpq_lock);
    if (g_rpq_tail)
        g_rpq_tail->next = j;
    else
        g_rpq_head = j;
    g_rpq_tail = j;
    if (!g_rpq_idle && g_rpq_threads < rp_compile_threads()) {
        pthread_t t;
        if (rp_thread_start(&t, rp_compile_worker, NULL, true)) g_rpq_threads++;
    }
    const bool no_thread = g_rpq_threads == 0;
    pthread_cond_signal(&g_rpq_cond);
    pthread_mutex_unlock(&g_rpq_lock);
    if (no_thread) logf_("mfrp: %s: no compile thread, translated at its first draw", p->name);
}

/* Translates deferred pipeline p (the caller moved it to RP_X_RUNNING), publishes the result and
 * compiles the variant its draws will most likely need right away, on this thread. */
static void rp_run_translate(struct mfrp_pipeline *p) {
    char err[256];
    err[0] = 0;
    bool ok = rp_translate(p, p->ddesc, err, sizeof(err));
    if (!ok) {
        logf_("mfrp: pipeline %s refused: %s", p->name, err);
        ralloc_free(p->vs.tmpl);
        ralloc_free(p->fs.tmpl);
        p->vs.tmpl = p->fs.tmpl = NULL;
    } else {
        rp_find_fields(p);
    }
    pthread_mutex_lock(&p->lock);
    p->xlate = ok ? RP_X_DONE : RP_X_FAILED;
    if (!ok) snprintf(p->xlate_err, sizeof(p->xlate_err), "%s", err[0] ? err : "the AIR does not translate");
    pthread_cond_broadcast(&p->cond);
    pthread_mutex_unlock(&p->lock);
    if (!ok) return;
    /* a configuration is known at the draw only, and without one the whole shader would be compiled:
     * half a minute on a Pi, which the draw then waits for */
    if (mfrp_pipeline_config(p, NULL) >= 0) return;
    struct rp_key pk;
    if (!rp_predict_key(p, &pk)) return;
    pthread_mutex_lock(&p->lock);
    struct rp_variant *v = p->variants;
    while (v && memcmp(&v->key, &pk, sizeof(pk)))
        v = v->next;
    struct rp_variant *mine = NULL;
    if (!v)
        mine = rp_new_variant_locked(p, &pk, RP_V_COMPILING);
    else if (v->state == RP_V_QUEUED) {
        v->state = RP_V_COMPILING;
        mine = v;
    }
    pthread_mutex_unlock(&p->lock);
    if (mine) rp_run_variant(p, mine);
}

/* mfrp_draw on a deferred pipeline: translated first (taken over if it is waiting, waited for if
 * a compile thread is at it). */
static bool rp_ensure_translated(struct mfrp_pipeline *p, char *err, size_t err_size) {
    pthread_mutex_lock(&p->lock);
    for (;;) {
        if (p->xlate == RP_X_DONE) break;
        if (p->xlate == RP_X_FAILED) {
            snprintf(err, err_size, "%s", p->xlate_err);
            pthread_mutex_unlock(&p->lock);
            return false;
        }
        if (p->xlate == RP_X_PENDING || p->xlate == RP_X_QUEUED) {
            p->xlate = RP_X_RUNNING;
            pthread_mutex_unlock(&p->lock);
            rp_run_translate(p);
            pthread_mutex_lock(&p->lock);
            continue;
        }
        pthread_cond_wait(&p->cond, &p->lock);
    }
    pthread_mutex_unlock(&p->lock);
    return true;
}

/* the bytes that make two deferred pipeline descriptions the same pipeline */
struct rp_keybuf {
    uint8_t *b;
    size_t n, cap;
    bool oom;
};

static void rp_kb_put(struct rp_keybuf *k, const void *p, size_t n) {
    if (k->oom) return;
    if (k->n + n > k->cap) {
        size_t cap = k->cap ? k->cap * 2 : 1024;
        while (cap < k->n + n)
            cap *= 2;
        uint8_t *b = realloc(k->b, cap);
        if (!b) {
            k->oom = true;
            return;
        }
        k->b = b;
        k->cap = cap;
    }
    memcpy(k->b + k->n, p, n);
    k->n += n;
}

#define RP_KB(k, v) rp_kb_put((k), &(v), sizeof(v))

static void rp_share_key(const struct mfrp_pipeline_desc *d, struct rp_keybuf *k) {
    RP_KB(k, d->vs_bitcode);
    RP_KB(k, d->vs_size);
    RP_KB(k, d->fs_bitcode);
    RP_KB(k, d->fs_size);
    /* no fragment function (fs_size 0): its name and constants do not matter */
    const char *fs_name = d->fs_size ? d->fs_name : "-";
    rp_kb_put(k, d->vs_name ? d->vs_name : "", strlen(d->vs_name ? d->vs_name : "") + 1);
    rp_kb_put(k, fs_name ? fs_name : "", strlen(fs_name ? fs_name : "") + 1);
    for (unsigned i = 0; i < MFRP_MAX_RTS; i++) {
        const struct mfrp_color_desc *c = &d->color[i];
        const uint8_t b[8] = {c->blend, c->src_rgb, c->dst_rgb, c->op_rgb,
                              c->src_a, c->dst_a,   c->op_a,    c->write_mask};
        RP_KB(k, c->pixel_format);
        RP_KB(k, b);
    }
    RP_KB(k, d->depth_format);
    RP_KB(k, d->stencil_format);
    RP_KB(k, d->sample_count);
    const uint8_t f[5] = {d->alpha_to_coverage, d->alpha_to_one, d->rasterization_enabled, d->has_vertex_desc,
                          d->topology_class};
    RP_KB(k, f);
    for (unsigned i = 0; i < MFRP_MAX_ATTRS; i++) {
        RP_KB(k, d->attr[i].format);
        RP_KB(k, d->attr[i].buffer);
        RP_KB(k, d->attr[i].offset);
    }
    for (unsigned i = 0; i < MFCS_MAX_BUFFERS; i++) {
        RP_KB(k, d->layout[i].stride);
        RP_KB(k, d->layout[i].step_function);
        RP_KB(k, d->layout[i].step_rate);
    }
    for (unsigned s = 0; s < 2; s++) {
        const struct mfcs_constants *c = s ? (d->fs_size ? d->fs_constants : NULL) : d->vs_constants;
        const uint64_t none[2] = {0, 0};
        rp_kb_put(k, c ? c->set : none, sizeof(none));
        for (unsigned i = 0; c && i < 128; i++)
            if ((c->set[i >> 6] >> (i & 63)) & 1u) rp_kb_put(k, c->bytes[i], 16);
    }
}

/* mfrp_pipeline_create for defer_translation, after the checks that need no AIR: the pipeline
 * with the same description if there is one (p is dropped), else p with its own copy of the
 * description, translation queued. */
static bool rp_disk_key(const struct mfrp_pipeline_desc *d, uint8_t digest[32]) {
    /* a pipeline without a fragment function (fs_size 0) is keyed by its vertex function; the
     * empty fragment shader it stores (rp_null_fs) is the same for all of them */
    if (!d->vs_bitcode || !d->fs_bitcode != !d->fs_size || d->vs_linked_count || d->fs_linked_count)
        return false;
    /* The process-local key includes two bitcode addresses. Replace them
    * with nulls, retain the lengths and hash the actual modules instead. */
    struct mfrp_pipeline_desc stable = *d;
    stable.vs_bitcode = stable.fs_bitcode = NULL;
    struct rp_keybuf k = {0};
    rp_share_key(&stable, &k);
    if (k.oom) {
        free(k.b);
        return false;
    }
    struct mesa_blake3 b;
    _mesa_blake3_init(&b);
    _mesa_blake3_update(&b, k.b, k.n);
    _mesa_blake3_update(&b, d->vs_bitcode, d->vs_size);
    if (d->fs_bitcode) _mesa_blake3_update(&b, d->fs_bitcode, d->fs_size);
    _mesa_blake3_final(&b, digest);
    free(k.b);
    return true;
}

static struct mfrp_pipeline *rp_deferred_create(struct mfrp_pipeline *p, const struct mfrp_pipeline_desc *d,
                                                char *err, size_t err_size) {
    struct rp_keybuf k = {0};
    rp_share_key(d, &k);
    const char *fs_name = rp_fs_name(d);
    if (k.oom || strlen(d->vs_name) >= sizeof(p->dname[0]) || strlen(fs_name) >= sizeof(p->dname[1]) ||
        !(p->ddesc = malloc(sizeof(*p->ddesc)))) {
        snprintf(err, err_size, k.oom || p->ddesc == NULL ? "out of memory" : "function name too long");
        free(k.b);
        pthread_mutex_lock(&g_lock);
        rp_destroy_locked(p);
        pthread_mutex_unlock(&g_lock);
        return NULL;
    }
    pthread_mutex_lock(&g_rp_share_lock);
    struct mfrp_pipeline *q = g_rp_share;
    while (q && (q->share_key_size != k.n || memcmp(q->share_key, k.b, k.n)))
        q = q->share_next;
    if (q) {
        pthread_mutex_lock(&q->lock);
        q->app_refs++;
        q->refs++;
        pthread_mutex_unlock(&q->lock);
        pthread_mutex_unlock(&g_rp_share_lock);
        free(k.b);
        pthread_mutex_lock(&g_lock);
        rp_destroy_locked(p);
        pthread_mutex_unlock(&g_lock);
        return q;
    }
    *p->ddesc = *d;
    snprintf(p->dname[0], sizeof(p->dname[0]), "%s", d->vs_name);
    snprintf(p->dname[1], sizeof(p->dname[1]), "%s", fs_name);
    p->ddesc->vs_name = p->dname[0];
    p->ddesc->fs_name = p->dname[1];
    p->ddesc->vs_linked = p->ddesc->fs_linked = NULL;
    p->ddesc->vs_linked_count = p->ddesc->fs_linked_count = 0;
    if (d->vs_constants) {
        p->dconst[0] = *d->vs_constants;
        p->ddesc->vs_constants = &p->dconst[0];
    }
    if (d->fs_constants) {
        p->dconst[1] = *d->fs_constants;
        p->ddesc->fs_constants = &p->dconst[1];
    }
    p->share_key = k.b;
    p->share_key_size = k.n;
    p->app_refs = 1;
    p->xlate = RP_X_PENDING;
    p->share_next = g_rp_share;
    g_rp_share = p;
    pthread_mutex_unlock(&g_rp_share_lock);
    rp_queue_translate(p);
    return p;
}

void mfrp_set_compile_threads(unsigned n) {
    g_rp_thread_limit = n > 16 ? 16 : n;
}

unsigned mfrp_cancel_background(void) {
    pthread_mutex_lock(&g_rpq_lock);
    struct rp_job *j = g_rpq_head;
    g_rpq_head = g_rpq_tail = NULL;
    pthread_mutex_unlock(&g_rpq_lock);
    unsigned n = 0;
    while (j) {
        struct rp_job *next = j->next;
        struct mfrp_pipeline *p = j->p;
        pthread_mutex_lock(&p->lock);
        if (!j->v) {
            if (p->xlate == RP_X_QUEUED) {
                p->xlate = RP_X_PENDING;
                n++;
            }
        } else if (j->v->state == RP_V_QUEUED) {
            /* not started: forgotten (a later draw asks for it again) */
            for (struct rp_variant **pv = &p->variants; *pv; pv = &(*pv)->next)
                if (*pv == j->v) {
                    *pv = j->v->next;
                    break;
                }
            free(j->v);
            n++;
        }
        pthread_mutex_unlock(&p->lock);
        rp_unref(p);
        free(j);
        j = next;
    }
    if (n) logf_("mfrp: %u background translations / compiles cancelled", n);
    return n;
}

uint32_t mfrp_debug_pipeline_state(struct mfrp_pipeline *p, int *translated) {
    uint32_t n = 0;
    pthread_mutex_lock(&p->lock);
    for (const struct rp_variant *v = p->variants; v; v = v->next)
        n += v->state == RP_V_DONE;
    if (translated) *translated = p->xlate == RP_X_DONE ? 1 : p->xlate == RP_X_FAILED ? -1 : 0;
    pthread_mutex_unlock(&p->lock);
    return n;
}

void mfrp_debug_counts(uint64_t *translations, uint64_t *compiles, uint32_t *queued, uint32_t *threads) {
    if (translations) *translations = __atomic_load_n(&g_rp_ntranslations, __ATOMIC_RELAXED);
    if (compiles) *compiles = __atomic_load_n(&g_rp_ncompiles, __ATOMIC_RELAXED);
    if (queued) {
        uint32_t n = 0;
        pthread_mutex_lock(&g_rpq_lock);
        for (const struct rp_job *j = g_rpq_head; j; j = j->next)
            n++;
        pthread_mutex_unlock(&g_rpq_lock);
        *queued = n;
    }
    if (threads) {
        pthread_mutex_lock(&g_rpq_lock);
        *threads = g_rpq_threads;
        pthread_mutex_unlock(&g_rpq_lock);
    }
}

/* The primitive class of a pipeline's draws where it matters to the variant (layer geometry
 * shader, points: rp_key), as far as the pipeline tells: points when its functions use
 * [[point_size]] or [[point_coord]] (AGX refuses a vertex function writing [[point_size]] in a
 * pipeline whose inputPrimitiveTopology is the triangle class), triangles otherwise. */
static void rp_predict_prim(const struct mfrp_pipeline *p, struct rp_key *key) {
    /* points only when the pipeline says so (inputPrimitiveTopology): QuartzCore's generic
    * functions write [[point_size]] and read [[point_coord]] and are drawn as triangles. A wrong
    * guess compiles a variant no draw uses (20 s for the larger QuartzCore fragment functions on
    * this Mac) and makes mfrp_draw_ready answer "not ready" until it is done (2t predicted points
    * from the functions alone) */
    const bool points = p->topology_class == 1;
    /* as mfrp_draw keys a draw of that primitive */
    key->points = points && (p->vs.info.writes_point_size || p->fs.info.reads_point_coord);
    key->layer_prim = p->vs.info.writes_layer ? 1 + (points                   ? MF_GS_PRIM_POINTS
                                                     : p->topology_class == 2 ? MF_GS_PRIM_LINES
                                                                              : MF_GS_PRIM_TRIANGLES)
                                              : 0;
}

int mfrp_can_join(struct mfrp_pipeline *p) {
    pthread_mutex_lock(&p->lock);
    const bool ok = p->xlate == RP_X_DONE && p->qc_fixed_position && p->vs.read_only && p->fs.read_only &&
                    !p->vs.tex_mask && !p->fs.tex_mask;
    pthread_mutex_unlock(&p->lock);
    return ok;
}

/* Whether the variant a draw with 'st' needs is compiled (1), still being or
 * waiting to be compiled (0: its compile is queued now if nobody started it),
 * or failed to compile (-1, the reason in err). A caller that must not wait
 * (WindowServer's frame) asks before mfrp_draw, which would compile it on the
 * spot or wait for it. With no compile thread a queued variant is compiled
 * at its draw: 1. */
int mfrp_draw_ready(const struct mfrp_draw_state *st, char *err, size_t err_size) {
    err[0] = 0;
    struct mfrp_pipeline *p = st->pipeline;
    if (!p) {
        snprintf(err, err_size, "draw without a pipeline");
        return -1;
    }
    /* a deferred pipeline: translated on a compile thread first */
    pthread_mutex_lock(&p->lock);
    const int xs = p->xlate;
    if (xs == RP_X_FAILED) snprintf(err, err_size, "%s", p->xlate_err);
    pthread_mutex_unlock(&p->lock);
    if (xs == RP_X_FAILED) return -1;
    if (xs != RP_X_DONE) {
        if (xs == RP_X_PENDING) rp_queue_translate(p);
        pthread_mutex_lock(&g_rpq_lock);
        const bool none = g_rpq_threads == 0;
        pthread_mutex_unlock(&g_rpq_lock);
        return none ? 1 : 0;
    }
    struct rp_key key;
    memset(&key, 0, sizeof(key));
    key.raster_fragment_mask = st->raster_fragment_mask & p->fs.tex_mask;
    if (!rp_stage_key(p, &p->vs, &st->vs, key.vertex.format, key.vertex.swizzle, key.vertex.sampler, "vertex",
                      err, err_size) ||
        !rp_stage_key(p, &p->fs, &st->fs, key.fs_tex, key.fs_swz, key.fs_smp, "fragment", err, err_size))
        return -1;
    rp_predict_prim(p, &key);
    rp_canonical_key(p, &key);
    rp_config_key(p, st, &key);
    pthread_mutex_lock(&p->lock);
    rp_limit_configs_locked(p, &key);
    struct rp_variant *v = p->variants;
    while (v && memcmp(&v->key, &key, sizeof(key)))
        v = v->next;
    int r;
    if (!v)
        r = 2;
    else if (v->state != RP_V_DONE)
        r = 0;
    else if (v->ok)
        r = 1;
    else {
        snprintf(err, err_size, "%s", v->err[0] ? v->err : "variant failed to compile");
        r = -1;
    }
    pthread_mutex_unlock(&p->lock);
    if (r != 2) return r;
    /* not asked for yet: queue it, unless another caller just did */
    pthread_mutex_lock(&p->lock);
    v = p->variants;
    while (v && memcmp(&v->key, &key, sizeof(key)))
        v = v->next;
    pthread_mutex_unlock(&p->lock);
    if (!v) rp_queue_compile(p, &key);
    pthread_mutex_lock(&g_rpq_lock);
    const bool no_thread = g_rpq_threads == 0;
    pthread_mutex_unlock(&g_rpq_lock);
    return no_thread ? 1 : 0;
}

/* The bounds follow how mfrp_draw binds the slot. A buffer argument
 * becomes a UBO at the binding's offset (rp_bind_stage): a reference
 * argument reads its type's size (air.buffer_size), a pointer one anything
 * after the offset. An attribute buffer is fetched at offset + attr_off +
 * k * stride, and no Metal vertex format is wider than 16 bytes. */
int mfrp_buffer_reads(const struct mfrp_draw_state *st, unsigned stage, unsigned slot,
                      struct mfrp_buffer_reads *r) {
    memset(r, 0, sizeof(*r));
    struct mfrp_pipeline *p = st ? st->pipeline : NULL;
    if (!p || stage > 1 || slot >= MFCS_MAX_BUFFERS) return 0;
    pthread_mutex_lock(&p->lock);
    const int xs = p->xlate;
    pthread_mutex_unlock(&p->lock);
    if (xs != RP_X_DONE) return 0;
    const struct rp_stage *rs = stage ? &p->fs : &p->vs;
    if (rs->info.buffer_mask & (1u << slot)) {
        const uint32_t size = rs->info.buffer_size[slot];
        r->arg_end = size ? size : UINT64_MAX;
        /* rp_cover_draw reads this float4x4 for the draw's bounds */
        if (!stage && slot == 2 && p->qc_fixed_position && r->arg_end < 64) r->arg_end = 64;
        if (!size && (rs->ptr_ok_mask & (1u << slot))) {
            struct rp_aff a0 = rs->ptr[slot];
            if (!stage && slot == 2 && p->qc_fixed_position) a0 = rp_aff_add(a0, rp_aff_k(64), true);
            const struct rp_aff *a = &a0;
            r->ptr_bounded = a0.ok;
            r->ptr_c = a->c;
            r->ptr_v = a->v;
            r->ptr_i = a->i;
            r->ptr_shift = a->sh;
            r->ptr_limit = a->lim;
        }
    }
    if (stage) return 1;
    bool fetched = false;
    uint32_t lo = UINT32_MAX, hi = 0;
    for (unsigned i = 0; i < p->nattrs; i++) {
        if (p->attr_buf[i] != slot) continue;
        fetched = true;
        if (p->attr_off[i] < lo) lo = p->attr_off[i];
        if (p->attr_off[i] > UINT32_MAX - 16u) return 0;
        if (p->attr_off[i] + 16u > hi) hi = p->attr_off[i] + 16u;
    }
    if (!fetched) return 1;
    const struct mfrp_vertex_layout *l = &p->layout[slot];
    /* per vertex (1) or per instance (2); others were refused at creation */
    if (l->step_function != 1 && l->step_function != 2) return 0;
    r->stride = l->stride == MFRP_STRIDE_DYNAMIC ? st->vs.buffers[slot].attr_stride : l->stride;
    r->fetch_lo = lo;
    r->fetch_hi = hi;
    r->per_instance = l->step_function == 2;
    return 1;
}

/* The key of the variant a pipeline's draws will most likely use, if it can
 * be told without the draw's bindings: fragment textures all sampled through
 * the TMU (keyed by class only: rp_canonical_key), with their argument
 * samplers in the default (normalised) coordinate mode, and no vertex-stage
 * textures (keyed by their exact formats). A draw with other bindings simply
 * compiles its own variant. */
static bool rp_predict_key(const struct mfrp_pipeline *p, struct rp_key *key) {
    if (p->vs.tex_mask || p->vs.smp_mask || (p->fs.tex_mask & ~p->fs.tmu_tex_mask) ||
        (p->fs.smp_mask & ~p->fs.tmu_smp_mask))
        return false;
    struct mfrp_stage_bindings *vb = calloc(2, sizeof(*vb));
    if (!vb) return false;
    struct mfrp_stage_bindings *fb = vb + 1;
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++) {
        if (!(p->fs.tex_mask & (1u << t))) continue;
        fb->textures[t].handle = 1;
        fb->textures[t].pixel_format =
            115; /* MTLPixelFormatRGBA16Float: the class of every non-32-bit format */
        fb->textures[t].width = fb->textures[t].height = 1;
        fb->textures[t].pitch = 8;
    }
    char err[64];
    memset(key, 0, sizeof(*key));
    const bool ok =
        rp_stage_key(p, &p->vs, vb, key->vertex.format, key->vertex.swizzle, key->vertex.sampler, "vertex",
                     err, sizeof(err)) &&
        rp_stage_key(p, &p->fs, fb, key->fs_tex, key->fs_swz, key->fs_smp, "fragment", err, sizeof(err));
    free(vb);
    rp_predict_prim(p, key);
    if (ok) rp_canonical_key(p, key);
    return ok;
}
