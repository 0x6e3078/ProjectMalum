/* SPDX-License-Identifier: MIT */
/* Render pipeline compilation, AIR -> NIR -> Gallium Panfrost VS/FS CSOs, background
 * WindowServer translation thread pool, and reflection/read-range queries.
 */
#include "mali_gallium_pipeline.h"
#include "mali_shader_cache.h"

#include <stdio.h>
#include <pthread/qos.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/nir/nir.h"
#include "util/format/u_format.h"
#include "util/u_simple_shaders.h"

struct compile_node {
    struct mfrp_pipeline *p;
    struct compile_node *next;
};

static pthread_mutex_t g_bg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_bg_cv = PTHREAD_COND_INITIALIZER;
static struct compile_node *g_bg_head = NULL, *g_bg_tail = NULL;
static uint32_t g_bg_queued = 0u, g_bg_threads = 0u, g_bg_max_threads = 2u;

static void free_bc_copies_locked(struct mfrp_pipeline *p) {
    free(p->vs_bc_copy);
    free(p->fs_bc_copy);
    p->vs_bc_copy = NULL;
    p->fs_bc_copy = NULL;
    for (unsigned i = 0u; i < p->vs_linked_count; ++i) {
        free((void *)p->vs_linked[i].name);
        free((void *)p->vs_linked[i].bitcode);
    }
    for (unsigned i = 0u; i < p->fs_linked_count; ++i) {
        free((void *)p->fs_linked[i].name);
        free((void *)p->fs_linked[i].bitcode);
    }
    free(p->vs_linked);
    free(p->fs_linked);
    p->vs_linked = NULL;
    p->fs_linked = NULL;
    p->vs_linked_count = 0u;
    p->fs_linked_count = 0u;
}

static pthread_mutex_t g_program_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mali_program *g_programs[256];

static struct mali_program *program_find_locked(const unsigned char *key) {
    struct mali_program *g = g_programs[key[0]];
    while (g && memcmp(g->key, key, sizeof(g->key)))
        g = g->next;
    if (g) g->refs++;
    return g;
}

/* p->lock is held. */
static void program_use(struct mfrp_pipeline *p, struct mali_program *g) {
    p->program = g;
    p->vs_cso = g->vs_cso;
    p->fs_cso = g->fs_cso;
}

static void program_release(struct mali_program *g) {
    pthread_mutex_lock(&g_program_lock);
    const bool last = --g->refs == 0u;
    if (last) {
        struct mali_program **at = &g_programs[g->key[0]];
        while (*at != g)
            at = &(*at)->next;
        *at = g->next;
    }
    pthread_mutex_unlock(&g_program_lock);
    if (!last) return;
    struct mali_ctx *ctx = mali_ctx_get();
    mali_ctx_lock(ctx);
    if (ctx->cso) {
        cso_set_vertex_shader_handle(ctx->cso, NULL);
        cso_set_fragment_shader_handle(ctx->cso, NULL);
    }
    ctx->pipe->delete_vs_state(ctx->pipe, g->vs_cso);
    ctx->pipe->delete_fs_state(ctx->pipe, g->fs_cso);
    mali_ctx_unlock(ctx);
    free(g);
}

/* Give p's new CSOs to the table, or drop them if another thread compiled the same program meanwhile. */
static bool program_publish(struct pipe_context *pipe, struct mfrp_pipeline *p) {
    struct mali_program *g = calloc(1, sizeof(*g));
    if (!g) return false;
    memcpy(g->key, p->program_key, sizeof(g->key));
    g->refs = 1u;
    g->vs_info = p->vs_info;
    g->fs_info = p->fs_info;
    g->vs_map = p->vs_map;
    g->fs_map = p->fs_map;
    g->vs_cso = p->vs_cso;
    g->fs_cso = p->fs_cso;
    pthread_mutex_lock(&g_program_lock);
    struct mali_program *other = program_find_locked(g->key);
    if (!other) {
        g->next = g_programs[g->key[0]];
        g_programs[g->key[0]] = g;
    }
    pthread_mutex_unlock(&g_program_lock);
    if (other) {
        pipe->delete_vs_state(pipe, g->vs_cso);
        pipe->delete_fs_state(pipe, g->fs_cso);
        free(g);
    }
    program_use(p, other ? other : g);
    return true;
}

static void mali_pipeline_free_now(struct mfrp_pipeline *p) {
    if (p->program) program_release(p->program);
    if (p->vs_nir) ralloc_free(p->vs_nir);
    if (p->fs_nir) ralloc_free(p->fs_nir);
    free_bc_copies_locked(p);
    free(p->vs_name);
    free(p->fs_name);
    pthread_mutex_destroy(&p->lock);
    free(p);
}

void mali_pipeline_retain(struct mfrp_pipeline *p) {
    if (p) atomic_fetch_add_explicit(&p->refs, 1u, memory_order_relaxed);
}

void mali_pipeline_release(struct mfrp_pipeline *p) {
    if (!p) return;
    if (atomic_fetch_sub_explicit(&p->refs, 1u, memory_order_acq_rel) > 1u) return;
    mali_pipeline_free_now(p);
}

static void fill_blend_state(struct pipe_blend_state *bs, const struct mfrp_pipeline_desc *d) {
    memset(bs, 0, sizeof(*bs));
    bs->independent_blend_enable = 1u;
    bs->alpha_to_coverage = d->alpha_to_coverage ? 1u : 0u;
    bs->alpha_to_one = d->alpha_to_one ? 1u : 0u;
    bs->max_rt = MFRP_MAX_RTS - 1u;
    for (unsigned i = 0u; i < MFRP_MAX_RTS; ++i) {
        const struct mfrp_color_desc *c = &d->color[i];
        struct pipe_rt_blend_state *rt = &bs->rt[i];
        rt->blend_enable = c->blend ? 1u : 0u;
        rt->rgb_src_factor = mali_mtl_blend_factor(c->src_rgb);
        rt->rgb_dst_factor = mali_mtl_blend_factor(c->dst_rgb);
        rt->rgb_func = mali_mtl_blend_op(c->op_rgb);
        rt->alpha_src_factor = mali_mtl_blend_factor(c->src_a);
        rt->alpha_dst_factor = mali_mtl_blend_factor(c->dst_a);
        rt->alpha_func = mali_mtl_blend_op(c->op_a);
        uint8_t wm = c->write_mask;
        rt->colormask = ((wm & 8u) ? PIPE_MASK_R : 0u) | ((wm & 4u) ? PIPE_MASK_G : 0u) |
                        ((wm & 2u) ? PIPE_MASK_B : 0u) | ((wm & 1u) ? PIPE_MASK_A : 0u);
    }
}

static void translate_nir_internal(struct mfrp_pipeline *p) {
    pthread_mutex_lock(&p->lock);
    if (p->state == 0) {

        struct mf_air_varyings vary;
        memset(&vary, 0, sizeof(vary));
        if (p->desc.has_vertex_desc) {
            for (unsigned a = 0u; a < MFRP_MAX_ATTRS; ++a) {
                if (p->desc.attr[a].format && p->desc.attr[a].buffer < MFCS_MAX_BUFFERS)
                    vary.vertex_buffers |= 1u << p->desc.attr[a].buffer;
            }
        }

        struct mf_air_constants vc, fc;
        const struct mf_air_constants *pvc = NULL, *pfc = NULL;
        if (p->has_vs_consts) {
            memset(&vc, 0, sizeof(vc));
            vc.set[0] = p->vs_consts.set[0];
            vc.set[1] = p->vs_consts.set[1];
            memcpy(vc.value, p->vs_consts.bytes, sizeof(vc.value));
            pvc = &vc;
        }
        if (p->has_fs_consts) {
            memset(&fc, 0, sizeof(fc));
            fc.set[0] = p->fs_consts.set[0];
            fc.set[1] = p->fs_consts.set[1];
            memcpy(fc.value, p->fs_consts.bytes, sizeof(fc.value));
            pfc = &fc;
        }

        const struct mfrp_linked_function *vs_src_lf = p->vs_linked ? p->vs_linked : p->desc.vs_linked;
        const unsigned vs_lf_cnt = p->vs_linked ? p->vs_linked_count : p->desc.vs_linked_count;
        const struct mfrp_linked_function *fs_src_lf = p->fs_linked ? p->fs_linked : p->desc.fs_linked;
        const unsigned fs_lf_cnt = p->fs_linked ? p->fs_linked_count : p->desc.fs_linked_count;

        struct mf_air_linked_function *vlf = NULL, *flf = NULL;
        bool alloc_ok = true;
        if (vs_lf_cnt && vs_src_lf) {
            vlf = calloc(vs_lf_cnt, sizeof(*vlf));
            if (!vlf) {
                alloc_ok = false;
            } else {
                for (unsigned i = 0u; i < vs_lf_cnt; ++i)
                    vlf[i] = (struct mf_air_linked_function){vs_src_lf[i].name, vs_src_lf[i].bitcode,
                                                             vs_src_lf[i].size};
            }
        }
        if (alloc_ok && fs_lf_cnt && fs_src_lf) {
            flf = calloc(fs_lf_cnt, sizeof(*flf));
            if (!flf) {
                alloc_ok = false;
            } else {
                for (unsigned i = 0u; i < fs_lf_cnt; ++i)
                    flf[i] = (struct mf_air_linked_function){fs_src_lf[i].name, fs_src_lf[i].bitcode,
                                                             fs_src_lf[i].size};
            }
        }

        const void *vs_bc = p->vs_bc_copy ? (const void *)p->vs_bc_copy : p->desc.vs_bitcode;
        const void *fs_bc = p->fs_bc_copy ? (const void *)p->fs_bc_copy : p->desc.fs_bitcode;

        if (alloc_ok) {
            mali_air_key(p->program_key, vs_bc, p->desc.vs_size, p->vs_name, pvc, vlf, vs_lf_cnt, &vary);
            mali_air_key(p->program_key + 32, fs_bc, p->desc.fs_size, p->fs_name, pfc, flf, fs_lf_cnt, NULL);
            pthread_mutex_lock(&g_program_lock);
            struct mali_program *g = program_find_locked(p->program_key);
            pthread_mutex_unlock(&g_program_lock);
            if (g) {
                free(vlf);
                free(flf);
                free_bc_copies_locked(p);
                p->vs_info = g->vs_info;
                p->fs_info = g->fs_info;
                p->vs_map = g->vs_map;
                p->fs_map = g->fs_map;
                program_use(p, g);
                p->state = 2;
                pthread_mutex_unlock(&p->lock);
                return;
            }
        }

        char err[256] = {0};
        struct nir_shader *vs = alloc_ok
                                    ? mali_air_to_nir_cached(vs_bc, p->desc.vs_size, p->vs_name, pvc, vlf,
                                                             vs_lf_cnt, &vary, &p->vs_info, err, sizeof(err))
                                    : NULL;
        free(vlf);
        struct nir_shader *fs = NULL;
        int next_state = 1;
        if (!alloc_ok) {
            snprintf(p->err, sizeof(p->err), "out of memory copying linked function table");
            next_state = -1;
        } else if (!vs) {
            snprintf(p->err, sizeof(p->err), "VS %s: %s", p->vs_name, err);
            next_state = -1;
        } else if (!mali_air_prepare_nir(vs, NULL, &p->vs_map, err, sizeof(err))) {
            ralloc_free(vs);
            vs = NULL;
            snprintf(p->err, sizeof(p->err), "VS %s prepare: %s", p->vs_name, err);
            next_state = -1;
        } else if (fs_bc && p->desc.fs_size > 0u && p->fs_name[0]) {
            fs = mali_air_to_nir_cached(fs_bc, p->desc.fs_size, p->fs_name, pfc, flf, fs_lf_cnt, &vary,
                                        &p->fs_info, err, sizeof(err));
            if (!fs) {
                ralloc_free(vs);
                vs = NULL;
                snprintf(p->err, sizeof(p->err), "FS %s: %s", p->fs_name, err);
                next_state = -1;
            } else if (!mali_air_prepare_nir(fs, NULL, &p->fs_map, err, sizeof(err))) {
                ralloc_free(vs);
                ralloc_free(fs);
                vs = NULL;
                fs = NULL;
                snprintf(p->err, sizeof(p->err), "FS %s prepare: %s", p->fs_name, err);
                next_state = -1;
            }
        }
        free(flf);
        free_bc_copies_locked(p);
        if (!fs) p->fs_map.param_ubo_idx = -1;
        p->vs_nir = vs;
        p->fs_nir = fs;
        p->state = next_state;
    }
    pthread_mutex_unlock(&p->lock);
}

void mali_pipeline_translate_nir(struct mfrp_pipeline *p) {
    if (atomic_load_explicit(&p->state, memory_order_acquire) != 0) return;
    translate_nir_internal(p);
}

/* On any thread, with or without the lock of the context: see Mesa patch 0009. */
static bool compile_csos(struct pipe_context *pipe, struct mfrp_pipeline *p, char *err, size_t err_size) {
    pthread_mutex_lock(&p->lock);
    if (p->state != 1) {
        const bool ok = p->state == 2;
        if (!ok && err && err_size) snprintf(err, err_size, "%s", p->err);
        pthread_mutex_unlock(&p->lock);
        return ok;
    }

    struct pipe_shader_state state;
    memset(&state, 0, sizeof(state));
    state.type = PIPE_SHADER_IR_NIR;
    state.ir.nir = p->vs_nir;
    p->vs_nir = NULL;
    p->vs_cso = pipe->create_vs_state(pipe, &state);
    if (p->fs_nir) {
        state.ir.nir = p->fs_nir;
        p->fs_nir = NULL;
        p->fs_cso = pipe->create_fs_state(pipe, &state);
    } else {
        /* Panfrost reads the bound fragment shader at every draw, so a pipeline without a fragment
         * function needs an empty one. It writes no color: only depth and stencil change. */
        p->fs_cso = util_make_empty_fragment_shader(pipe);
    }

    const char *failed = !p->vs_cso ? "vertex shader" : !p->fs_cso ? "fragment shader" : NULL;
    if (!failed) {
        void *handles[MESA_SHADER_STAGES] = {0};
        handles[MESA_SHADER_VERTEX] = p->vs_cso;
        handles[MESA_SHADER_FRAGMENT] = p->fs_cso;
        pipe->link_shader(pipe, handles);
        if (!program_publish(pipe, p)) failed = "table of programs";
    }
    if (failed) {
        if (p->vs_cso) pipe->delete_vs_state(pipe, p->vs_cso);
        if (p->fs_cso) pipe->delete_fs_state(pipe, p->fs_cso);
        p->vs_cso = p->fs_cso = NULL;
        snprintf(p->err, sizeof(p->err), "%s + %s: Panfrost compile failed (%s)", p->vs_name, p->fs_name,
                 failed);
        if (err && err_size) snprintf(err, err_size, "%s", p->err);
    }
    p->state = failed ? -1 : 2;
    pthread_mutex_unlock(&p->lock);
    return !failed;
}

bool mali_pipeline_ensure_csos_locked(struct mali_ctx *ctx, struct mfrp_pipeline *p, char *err,
                                      size_t err_size) {
    mali_pipeline_translate_nir(p);
    if (atomic_load_explicit(&p->state, memory_order_acquire) == 2) return true;
    const bool ok = compile_csos(ctx->pipe, p, err, err_size);
    return ok;
}

/* All the work of a pipeline, on the thread that calls. Before the context exists, compiling waits for a draw. */
static void compile_now(struct mfrp_pipeline *p) {
    struct mali_ctx *ctx = mali_ctx_get();
    translate_nir_internal(p);
    mali_ctx_lock(ctx);
    struct pipe_context *pipe = ctx->initialized && !ctx->failed ? ctx->pipe : NULL;
    mali_ctx_unlock(ctx);
    if (pipe) compile_csos(pipe, p, NULL, 0u);
}

static void *bg_compile_worker(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    for (;;) {
        pthread_mutex_lock(&g_bg_lock);
        while (!g_bg_head)
            pthread_cond_wait(&g_bg_cv, &g_bg_lock);
        struct compile_node *n = g_bg_head;
        g_bg_head = n->next;
        if (!g_bg_head) g_bg_tail = NULL;
        if (g_bg_queued) g_bg_queued--;
        pthread_mutex_unlock(&g_bg_lock);

        compile_now(n->p);
        pthread_mutex_lock(&n->p->lock);
        n->p->bg_queued = false;
        pthread_mutex_unlock(&n->p->lock);
        mali_pipeline_release(n->p);
        free(n);
    }
    return NULL;
}

static void enqueue_bg_translate(struct mfrp_pipeline *p) {
    if (pthread_mutex_trylock(&p->lock)) return;
    if (p->state != 0 || p->bg_queued) {
        pthread_mutex_unlock(&p->lock);
        return;
    }
    struct compile_node *n = calloc(1, sizeof(*n));
    if (!n) {
        pthread_mutex_unlock(&p->lock);
        return;
    }
    p->bg_queued = true;
    mali_pipeline_retain(p);
    pthread_mutex_unlock(&p->lock);
    n->p = p;

    pthread_mutex_lock(&g_bg_lock);
    if (g_bg_threads < g_bg_max_threads) {
        pthread_t th;
        if (pthread_create(&th, NULL, bg_compile_worker, NULL) == 0) {
            pthread_detach(th);
            g_bg_threads++;
        }
    }
    if (!g_bg_threads) {
        pthread_mutex_unlock(&g_bg_lock);
        pthread_mutex_lock(&p->lock);
        p->bg_queued = false;
        pthread_mutex_unlock(&p->lock);
        free(n);
        mali_pipeline_release(p);
        return;
    }
    if (g_bg_tail)
        g_bg_tail->next = n;
    else
        g_bg_head = n;
    g_bg_tail = n;
    g_bg_queued++;
    pthread_cond_signal(&g_bg_cv);
    pthread_mutex_unlock(&g_bg_lock);
}

struct mfrp_pipeline *mfrp_pipeline_create(const struct mfrp_pipeline_desc *d, char *err, size_t err_size) {
    if (!d || !d->vs_bitcode || !d->vs_size || !d->vs_name) {
        if (err && err_size) snprintf(err, err_size, "missing vertex shader AIR");
        return NULL;
    }
    if (d->sample_count > 1u || !!d->fs_size != !!d->fs_bitcode || (d->fs_size && !d->fs_name)) {
        if (err && err_size) snprintf(err, err_size, "unsupported sample count or incomplete fragment AIR");
        return NULL;
    }
    for (unsigned i = 0; i < MFRP_MAX_RTS; ++i) {
        const struct mfrp_color_desc *c = &d->color[i];
        if (!c->pixel_format) continue;
        enum pipe_format pf = mali_mtl_to_pipe_format(c->pixel_format);
        if (pf == PIPE_FORMAT_NONE || util_format_is_depth_or_stencil(pf) || c->write_mask > 15u ||
            (c->blend && (c->op_rgb > 4u || c->op_a > 4u || c->src_rgb > 18u || c->dst_rgb > 18u ||
                          c->src_a > 18u || c->dst_a > 18u))) {
            if (err && err_size) snprintf(err, err_size, "unsupported color state for attachment %u", i);
            return NULL;
        }
    }
    for (unsigned stage = 0; stage < 2; ++stage) {
        const struct mfrp_linked_function *lf = stage ? d->fs_linked : d->vs_linked;
        unsigned count = stage ? d->fs_linked_count : d->vs_linked_count;
        for (unsigned i = 0; i < count; ++i) {
            if (!lf || !lf[i].name || !lf[i].bitcode || !lf[i].size) {
                if (err && err_size) snprintf(err, err_size, "incomplete linked AIR");
                return NULL;
            }
        }
    }
    struct mfrp_pipeline *p = calloc(1, sizeof(*p));
    if (!p) {
        if (err && err_size) snprintf(err, err_size, "out of memory");
        return NULL;
    }
    atomic_init(&p->refs, 1u);
    atomic_init(&p->state, 0);
    pthread_mutex_init(&p->lock, NULL);
    p->desc = *d;
    p->vs_name = strdup(d->vs_name);
    p->fs_name = strdup(d->fs_name ? d->fs_name : "");
    if (!p->vs_name || !p->fs_name) goto oom;
    if (d->vs_constants) {
        p->vs_consts = *d->vs_constants;
        p->has_vs_consts = true;
    }
    if (d->fs_constants) {
        p->fs_consts = *d->fs_constants;
        p->has_fs_consts = true;
    }
    fill_blend_state(&p->blend, d);

    if (d->defer_translation) {
        /* Deferred compilation runs on a background thread after mfrp_pipeline_create() returns,
         * so own copies of the caller's AIR bitcode and linked functions until translation finishes. */
        p->vs_bc_copy = malloc(d->vs_size);
        if (!p->vs_bc_copy) goto oom;
        memcpy(p->vs_bc_copy, d->vs_bitcode, d->vs_size);
        if (d->fs_bitcode && d->fs_size) {
            p->fs_bc_copy = malloc(d->fs_size);
            if (!p->fs_bc_copy) goto oom;
            memcpy(p->fs_bc_copy, d->fs_bitcode, d->fs_size);
        }
        if (d->vs_linked_count && d->vs_linked) {
            p->vs_linked = calloc(d->vs_linked_count, sizeof(*p->vs_linked));
            if (!p->vs_linked) goto oom;
            p->vs_linked_count = d->vs_linked_count;
            for (unsigned i = 0u; i < d->vs_linked_count; ++i) {
                char *nm = strdup(d->vs_linked[i].name ? d->vs_linked[i].name : "");
                void *bc = malloc(d->vs_linked[i].size);
                p->vs_linked[i].name = nm;
                p->vs_linked[i].bitcode = bc;
                if (!nm || !bc) goto oom;
                memcpy(bc, d->vs_linked[i].bitcode, d->vs_linked[i].size);
                p->vs_linked[i].size = d->vs_linked[i].size;
            }
        }
        if (d->fs_linked_count && d->fs_linked) {
            p->fs_linked = calloc(d->fs_linked_count, sizeof(*p->fs_linked));
            if (!p->fs_linked) goto oom;
            p->fs_linked_count = d->fs_linked_count;
            for (unsigned i = 0u; i < d->fs_linked_count; ++i) {
                char *nm = strdup(d->fs_linked[i].name ? d->fs_linked[i].name : "");
                void *bc = malloc(d->fs_linked[i].size);
                p->fs_linked[i].name = nm;
                p->fs_linked[i].bitcode = bc;
                if (!nm || !bc) goto oom;
                memcpy(bc, d->fs_linked[i].bitcode, d->fs_linked[i].size);
                p->fs_linked[i].size = d->fs_linked[i].size;
            }
        }
        enqueue_bg_translate(p);
    } else {
        compile_now(p);
        if (p->state < 0) {
            if (err && err_size) snprintf(err, err_size, "%s", p->err);
            mali_pipeline_release(p);
            return NULL;
        }
    }
    return p;

oom:
    if (err && err_size) snprintf(err, err_size, "out of memory");
    mali_pipeline_release(p);
    return NULL;
}

void mfrp_pipeline_destroy(struct mfrp_pipeline *p) {
    mali_pipeline_release(p);
}

void mfrp_set_compile_threads(unsigned n) {
    pthread_mutex_lock(&g_bg_lock);
    g_bg_max_threads = (n == 0u) ? 2u : (n > 4u ? 4u : n);
    pthread_mutex_unlock(&g_bg_lock);
}

unsigned mfrp_cancel_background(void) {
    pthread_mutex_lock(&g_bg_lock);
    struct compile_node *n = g_bg_head;
    g_bg_head = g_bg_tail = NULL;
    unsigned dropped = g_bg_queued;
    g_bg_queued = 0u;
    pthread_mutex_unlock(&g_bg_lock);
    while (n) {
        struct compile_node *next = n->next;
        pthread_mutex_lock(&n->p->lock);
        n->p->bg_queued = false;
        pthread_mutex_unlock(&n->p->lock);
        mali_pipeline_release(n->p);
        free(n);
        n = next;
    }
    return dropped;
}

int mfrp_draw_ready(const struct mfrp_draw_state *st, char *err, size_t err_size) {
    if (!st || !st->pipeline) {
        if (err && err_size) snprintf(err, err_size, "missing pipeline");
        return -1;
    }
    struct mfrp_pipeline *p = st->pipeline;
    if (pthread_mutex_trylock(&p->lock)) return 0;
    int state = p->state;
    if (state < 0 && err && err_size) snprintf(err, err_size, "%s", p->err);
    pthread_mutex_unlock(&p->lock);
    if (state < 0) return -1;
    if (state == 0) {
        enqueue_bg_translate(p);
        return 0;
    }
    return 1;
}

int mfrp_pipeline_writes_memory(const struct mfrp_pipeline *p) {
    if (!p || p->state <= 0) return 0;
    return (p->vs_map.ssbo_write_mask || p->vs_map.image_mask || p->fs_map.ssbo_write_mask ||
            p->fs_map.image_mask)
               ? 1
               : 0;
}

int mfrp_pipeline_config(const struct mfrp_pipeline *p, uint32_t *size) {
    (void)p;
    if (size) *size = 0u;
    return -1;
}

int mfrp_pipeline_indirect(const struct mfrp_pipeline *p, unsigned stage, unsigned i, unsigned *slot,
                           unsigned *buffer, unsigned *id) {
    if (!p || p->state <= 0) return 0;
    const struct mf_air_info *inf = stage ? &p->fs_info : &p->vs_info;
    if (i >= inf->indirect_count) return 0;
    if (slot) *slot = inf->indirect[i].slot;
    if (buffer) *buffer = inf->indirect[i].buffer;
    if (id) *id = inf->indirect[i].id;
    return 1;
}

int mfrp_pipeline_indirect_texture(const struct mfrp_pipeline *p, unsigned stage, unsigned i, unsigned *slot,
                                   unsigned *buffer, unsigned *id) {
    if (!p || p->state <= 0) return 0;
    const struct mf_air_info *inf = stage ? &p->fs_info : &p->vs_info;
    if (i >= inf->indirect_texture_count) return 0;
    if (slot) *slot = inf->indirect_texture[i].slot;
    if (buffer) *buffer = inf->indirect_texture[i].buffer;
    if (id) *id = inf->indirect_texture[i].id;
    return 1;
}

int mfrp_buffer_reads(const struct mfrp_draw_state *st, unsigned stage, unsigned slot,
                      struct mfrp_buffer_reads *r) {
    if (!st || !st->pipeline || !r || slot >= MFCS_MAX_BUFFERS) return 0;
    memset(r, 0, sizeof(*r));
    struct mfrp_pipeline *p = st->pipeline;
    if (p->state <= 0) return 0;
    const struct mf_air_info *inf = stage ? &p->fs_info : &p->vs_info;
    if (inf->buffer_mask & (1u << slot))
        r->arg_end = inf->buffer_size[slot] ? (uint64_t)inf->buffer_size[slot] : UINT64_MAX;
    if (stage == 0u && p->desc.has_vertex_desc) {
        uint32_t lo = UINT32_MAX, hi = 0u;
        for (unsigned a = 0u; a < MFRP_MAX_ATTRS; ++a) {
            if (!p->desc.attr[a].format || p->desc.attr[a].buffer != slot) continue;
            enum pipe_format vf = mali_mtl_vertex_format(p->desc.attr[a].format);
            uint32_t sz = vf != PIPE_FORMAT_NONE ? (uint32_t)util_format_get_blocksize(vf) : 16u;
            if (p->desc.attr[a].offset < lo) lo = p->desc.attr[a].offset;
            if (p->desc.attr[a].offset + sz > hi) hi = p->desc.attr[a].offset + sz;
        }
        if (hi > lo) {
            uint32_t stride = p->desc.layout[slot].stride;
            if (stride == MFRP_STRIDE_DYNAMIC) stride = st->vs.buffers[slot].attr_stride;
            r->stride = p->desc.layout[slot].step_function == 0u ? 0u : stride;
            r->fetch_lo = lo;
            r->fetch_hi = hi;
            r->per_instance = (p->desc.layout[slot].step_function == 2u) ? 1u : 0u;
        }
    }
    return 1;
}

int mfrp_can_join(struct mfrp_pipeline *p) {
    return p && p->state > 0 && !p->vs_map.texture_mask && !p->fs_map.texture_mask &&
           !mfrp_pipeline_writes_memory(p);
}
