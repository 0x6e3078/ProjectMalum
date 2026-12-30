/* SPDX-License-Identifier: MIT */
/* Unified RK3588 Mali-G610 compute backend implementing malum-air2v3d/runtime/mfcs.h
 * over Mesa 26.3.2 Gallium Panfrost (Panthor CSF).
 */
#include "mali_shader_cache.h"
#include "mali_gallium_queue.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air2nir.h"
#include "compiler/nir/nir.h"
#include "rk3588_mali_uapi.h"
#include "util/u_inlines.h"
#include "xf86drm.h"

#define MALI_CS_MAX_VARIANTS 16u

/* THREAD_MAX_WORKGROUP_SIZE of Mali-G610, and what Metal kernels expect at most */
#define MALI_MOST_GROUP_THREADS 1024u

struct mali_cs_variant {
    uint32_t local[3];
    uint8_t bounded;
    uint32_t tg_len[MFCS_MAX_TG_BUFFERS];
    uint32_t imageblock[2];
    struct mali_air_binding_map map;
    void *cso; /* Gallium compute shader CSO */
};

struct mfcs_pipeline {
    struct mali_disposal disposal;
    _Atomic unsigned refs;
    char name[128];
    struct nir_shader *tmpl;
    struct mf_air_info info;
    uint32_t static_shared;
    uint32_t tex_write_mask;
    struct mali_cs_variant variants[MALI_CS_MAX_VARIANTS];
    unsigned variant_count;
};

int mfcs_init(uint32_t conn) {
    return mali_ctx_init(conn);
}

int mfcs_set_shader_cache_dir(const char *dir) {
    if (!dir || !dir[0]) return 0;
    return setenv("MESA_SHADER_CACHE_DIR", dir, 0) == 0;
}

void mfcs_log_failure(const char *what) {
    if (what && what[0]) fprintf(stderr, "[malum:mali:cs] %s\n", what);
}

struct mfcs_pipeline *mfcs_pipeline_create_linked(const void *bitcode, size_t size, const char *name,
                                                  const struct mf_air_constants *constants,
                                                  const struct mfrp_linked_function *linked,
                                                  unsigned linked_count, char *err, size_t err_size) {
    if (!bitcode || !size || !name || (linked_count && !linked)) {
        if (err && err_size) snprintf(err, err_size, "invalid compute AIR arguments");
        return NULL;
    }
    struct mf_air_linked_function *lf = NULL;
    if (linked_count > 0u) {
        lf = calloc(linked_count, sizeof(*lf));
        if (!lf) {
            if (err && err_size) snprintf(err, err_size, "out of memory");
            return NULL;
        }
        for (unsigned i = 0u; i < linked_count; ++i) {
            if (!linked[i].name || !linked[i].bitcode || !linked[i].size) {
                free(lf);
                if (err && err_size) snprintf(err, err_size, "incomplete linked compute AIR");
                return NULL;
            }
            lf[i].name = linked[i].name;
            lf[i].bitcode = linked[i].bitcode;
            lf[i].size = linked[i].size;
        }
    }

    struct mf_air_info info;
    memset(&info, 0, sizeof(info));
    struct nir_shader *nir =
        mali_air_to_nir_cached(bitcode, size, name, constants, lf, linked_count, NULL, &info, err, err_size);
    free(lf);
    if (!nir) return NULL;
    if (nir->info.stage != MESA_SHADER_COMPUTE) {
        if (err && err_size) snprintf(err, err_size, "%s is not a compute kernel", name);
        ralloc_free(nir);
        return NULL;
    }

    struct mfcs_pipeline *p = calloc(1, sizeof(*p));
    if (!p) {
        ralloc_free(nir);
        if (err && err_size) snprintf(err, err_size, "out of memory");
        return NULL;
    }
    snprintf(p->name, sizeof(p->name), "%s", name);
    atomic_init(&p->refs, 1u);
    p->tmpl = nir;
    p->info = info;
    p->static_shared = nir->info.shared_size;

    /* Scan NIR for storage image writes so callers know which texture slots are written. */
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
                if (intrin->intrinsic == nir_intrinsic_image_store ||
                    intrin->intrinsic == nir_intrinsic_image_atomic ||
                    intrin->intrinsic == nir_intrinsic_image_atomic_swap) {
                    if (nir_src_is_const(intrin->src[0])) {
                        uint32_t slot = nir_src_as_uint(intrin->src[0]);
                        if (slot < MFCS_MAX_TEXTURES) p->tex_write_mask |= 1u << slot;
                    } else {
                        p->tex_write_mask |= 0xFFFFu;
                    }
                }
            }
        }
    }
    return p;
}

struct mfcs_pipeline *mfcs_pipeline_create(const void *bitcode, size_t size, const char *name,
                                           const struct mf_air_constants *constants, char *err,
                                           size_t err_size) {
    return mfcs_pipeline_create_linked(bitcode, size, name, constants, NULL, 0u, err, err_size);
}

struct mfcs_pipeline *mfcs_pipeline_create_raw(const void *bitcode, size_t size, const char *name,
                                               const uint64_t fc_set[2], const uint8_t fc_bytes[128][16],
                                               char *err, size_t err_size) {
    struct mf_air_constants c;
    memset(&c, 0, sizeof(c));
    if (fc_set && fc_bytes) {
        c.set[0] = fc_set[0];
        c.set[1] = fc_set[1];
        memcpy(c.value, fc_bytes, sizeof(c.value));
    }
    return mfcs_pipeline_create(bitcode, size, name, (c.set[0] | c.set[1]) ? &c : NULL, err, err_size);
}

struct mfcs_pipeline *mfcs_pipeline_create_fc(const void *bitcode, size_t size, const char *name,
                                              const uint64_t fc_set[2], const uint32_t fc_val[128], char *err,
                                              size_t err_size) {
    struct mf_air_constants c;
    memset(&c, 0, sizeof(c));
    if (fc_set && fc_val) {
        c.set[0] = fc_set[0];
        c.set[1] = fc_set[1];
        for (unsigned i = 0u; i < 128u; ++i)
            memcpy(c.value[i], &fc_val[i], sizeof(uint32_t));
    }
    return mfcs_pipeline_create(bitcode, size, name, (c.set[0] | c.set[1]) ? &c : NULL, err, err_size);
}

static void destroy_compute(void *arg) {
    struct mfcs_pipeline *p = arg;
    struct mali_ctx *ctx = mali_ctx_get();
    if (p->variant_count) mali_ctx_lock(ctx);
    if (p->variant_count && ctx->initialized && ctx->pipe) {
        for (unsigned i = 0u; i < p->variant_count; ++i) {
            if (p->variants[i].cso) ctx->pipe->delete_compute_state(ctx->pipe, p->variants[i].cso);
        }
    }
    if (p->variant_count) mali_ctx_unlock(ctx);
    if (p->tmpl) ralloc_free(p->tmpl);
    free(p);
}

void mfcs_pipeline_destroy(struct mfcs_pipeline *p) {
    if (!p || atomic_fetch_sub(&p->refs, 1u) != 1u) return;
    if (p->variant_count)
        mali_gpu_dispose(&p->disposal, destroy_compute, p);
    else
        destroy_compute(p);
}

uint32_t mfcs_pipeline_most_threads(const struct mfcs_pipeline *p) {
    (void)p;
    return mali_ctx_get()->max_wg_threads;
}
uint32_t mfcs_pipeline_max_threads(const struct mfcs_pipeline *p) {
    (void)p;
    return mali_ctx_get()->max_wg_threads;
}
uint32_t mfcs_pipeline_static_shared(const struct mfcs_pipeline *p) {
    return p ? p->static_shared : 0u;
}
uint32_t mfcs_pipeline_tg_buffer_mask(const struct mfcs_pipeline *p) {
    return p ? p->info.tg_buffer_mask : 0u;
}
uint32_t mfcs_pipeline_tg_buffer_size(const struct mfcs_pipeline *p, unsigned n) {
    return (p && n < MFCS_MAX_TG_BUFFERS) ? p->info.tg_buffer_size[n] : 0u;
}
uint32_t mfcs_pipeline_imageblock_pixel_bytes(const struct mfcs_pipeline *p) {
    return p ? p->info.imageblock_pixel_bytes : 0u;
}
uint32_t mfcs_pipeline_tile_rt_mask(const struct mfcs_pipeline *p) {
    return p ? p->info.tile_rt_mask : 0u;
}
uint32_t mfcs_pipeline_tex_write_mask(const struct mfcs_pipeline *p) {
    return p ? p->tex_write_mask : 0u;
}
uint64_t mfcs_pipeline_buffer_reads(const struct mfcs_pipeline *p, unsigned slot) {
    if (!p || slot >= MFCS_MAX_BUFFERS) return UINT64_MAX;
    if (!(p->info.buffer_mask & (1u << slot))) return 0u;
    const bool sized = (p->info.constant_mask & (1u << slot)) && p->info.buffer_size[slot];
    return sized ? p->info.buffer_size[slot] : UINT64_MAX;
}

static struct mali_cs_variant *get_or_compile_variant_locked(struct mali_ctx *ctx, struct mfcs_pipeline *p,
                                                             const uint32_t tpg[3], bool bounded,
                                                             const uint32_t tg_len[MFCS_MAX_TG_BUFFERS],
                                                             const uint32_t imageblock[2], char *err,
                                                             size_t err_size) {
    for (unsigned i = 0u; i < p->variant_count; ++i) {
        struct mali_cs_variant *v = &p->variants[i];
        if (v->local[0] == tpg[0] && v->local[1] == tpg[1] && v->local[2] == tpg[2] &&
            v->bounded == (bounded ? 1u : 0u) && memcmp(v->tg_len, tg_len, sizeof(v->tg_len)) == 0 &&
            v->imageblock[0] == imageblock[0] && v->imageblock[1] == imageblock[1]) {
            return v;
        }
    }

    struct mali_cs_variant *slot = NULL;
    if (p->variant_count < MALI_CS_MAX_VARIANTS) {
        slot = &p->variants[p->variant_count];
    } else {
        slot = &p->variants[0];
        if (slot->cso) ctx->pipe->delete_compute_state(ctx->pipe, slot->cso);
        memset(slot, 0, sizeof(*slot));
    }

    nir_shader *clone = nir_shader_clone(NULL, p->tmpl);
    if (!clone) {
        if (err && err_size) snprintf(err, err_size, "out of memory cloning compute NIR");
        return NULL;
    }

    struct mali_air_cs_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.local_size[0] = tpg[0];
    cfg.local_size[1] = tpg[1];
    cfg.local_size[2] = tpg[2];
    cfg.variable_local_size = false;
    cfg.bounded_grid = bounded;
    memcpy(cfg.tg_len, tg_len, sizeof(cfg.tg_len));
    memcpy(cfg.imageblock, imageblock, sizeof(cfg.imageblock));
    cfg.imageblock_base = p->info.imageblock_shared_base;
    cfg.imageblock_pixel_bytes = p->info.imageblock_pixel_bytes;

    struct mali_air_binding_map map;
    if (!mali_air_prepare_nir(clone, &cfg, &map, err, err_size)) {
        ralloc_free(clone);
        return NULL;
    }

    struct pipe_compute_state cs;
    memset(&cs, 0, sizeof(cs));
    cs.ir_type = PIPE_SHADER_IR_NIR;
    cs.prog = clone;
    cs.static_shared_mem = map.total_shared_bytes;

    void *cso = ctx->pipe->create_compute_state(ctx->pipe, &cs);
    if (!cso) {
        if (err && err_size) snprintf(err, err_size, "%s: Panfrost compute compile failed", p->name);
        return NULL;
    }

    slot->local[0] = tpg[0];
    slot->local[1] = tpg[1];
    slot->local[2] = tpg[2];
    slot->bounded = bounded ? 1u : 0u;
    memcpy(slot->tg_len, tg_len, sizeof(slot->tg_len));
    memcpy(slot->imageblock, imageblock, sizeof(slot->imageblock));
    slot->map = map;
    slot->cso = cso;
    if (p->variant_count < MALI_CS_MAX_VARIANTS) p->variant_count++;
    return slot;
}

/* Where every binding of a buffer says how much of it the kernel uses, the rest needs no cache maintenance. */
static void note_touched(struct mali_sync_set *s, const struct mfcs_bindings *bind) {
    for (unsigned i = 0u; i < MFCS_MAX_BUFFERS; ++i) {
        const struct mfcs_buffer *b = &bind->buffers[i];
        bool all = b->handle && b->touch_bytes;
        for (unsigned k = 0u; k < MFCS_MAX_BUFFERS && all; ++k)
            all = bind->buffers[k].handle != b->handle || bind->buffers[k].touch_bytes;
        for (unsigned k = 0u; k < MFCS_MAX_TEXTURES && all; ++k)
            all = bind->textures[k].handle != b->handle;
        const uint32_t bytes = b->size && b->size < b->touch_bytes ? b->size : b->touch_bytes;
        if (all) mali_sync_note_range(s, b->handle, b->offset, (uint64_t)b->offset + bytes);
    }
}

struct dispatch {
    struct mfcs_pipeline *pipeline;
    struct mfcs_bindings bindings;
    uint32_t groups[3], threads[3], grid[3];
    bool bounded;
    char *err;
    size_t err_size;
    uint64_t bytes;
    unsigned char data[];
};

static int dispatch_locked(struct dispatch *d) {
    struct mfcs_pipeline *p = d->pipeline;
    struct mfcs_bindings *bind = &d->bindings;
    const uint32_t *threadgroups = d->groups, *threads_per_group = d->threads;
    const uint32_t *grid = d->bounded ? d->grid : NULL;
    char *err = d->err;
    size_t err_size = d->err_size;
    struct mali_ctx *ctx = mali_ctx_get();
    mali_ctx_lock(ctx);
    if (!ctx->initialized || ctx->failed) {
        mali_ctx_unlock(ctx);
        if (err && err_size) snprintf(err, err_size, "Mali Gallium compute context not initialized");
        return 0;
    }

    for (unsigned i = 0; i < 3; ++i) {
        if (threadgroups[i] > ctx->screen->compute_caps.max_grid_size[i] ||
            threads_per_group[i] > ctx->screen->compute_caps.max_block_size[i]) {
            mali_ctx_unlock(ctx);
            if (err && err_size) snprintf(err, err_size, "compute dimension %u exceeds Panfrost caps", i);
            return 0;
        }
    }
    const uint64_t total_threads =
        (uint64_t)threads_per_group[0] * threads_per_group[1] * threads_per_group[2];
    if (total_threads > MALI_MOST_GROUP_THREADS) {
        mali_ctx_unlock(ctx);
        if (err && err_size)
            snprintf(err, err_size, "threadgroup %ux%ux%u exceeds Mali max %u", threads_per_group[0],
                     threads_per_group[1], threads_per_group[2], MALI_MOST_GROUP_THREADS);
        return 0;
    }

    /* The size the kernel works with: what the encoder set, or the group, but no slice may be larger. */
    uint32_t imageblock[2];
    uint64_t own = p->static_shared;
    for (unsigned i = 0u; i < 2u; ++i) {
        const uint32_t set = i ? bind->imageblock_height : bind->imageblock_width;
        const uint32_t least = i ? p->info.imageblock_min_h : p->info.imageblock_min_w;
        imageblock[i] = set ? set : threads_per_group[i];
        if (imageblock[i] < least) imageblock[i] = least;
        if (p->info.imageblock_pixel_bytes && imageblock[i] > 1024u) {
            mali_ctx_unlock(ctx);
            if (err && err_size) snprintf(err, err_size, "invalid imageblock size %u", imageblock[i]);
            return 0;
        }
    }
    if (p->info.imageblock_pixel_bytes)
        own = p->info.imageblock_shared_base +
              (uint64_t)imageblock[0] * imageblock[1] * p->info.imageblock_pixel_bytes;

    uint32_t tg_len[MFCS_MAX_TG_BUFFERS];
    uint32_t total_tg =
        own > MFCS_MAX_THREADGROUP_MEMORY ? MFCS_MAX_THREADGROUP_MEMORY + 1u : ((uint32_t)own + 15u) & ~15u;
    for (unsigned i = 0u; i < MFCS_MAX_TG_BUFFERS; ++i) {
        uint32_t need = p->info.tg_buffer_size[i];
        uint32_t got = bind->threadgroup_length[i];
        tg_len[i] = got > need ? got : ((p->info.tg_buffer_mask & (1u << i)) ? need : 0u);
        if (tg_len[i] > MFCS_MAX_THREADGROUP_MEMORY) {
            mali_ctx_unlock(ctx);
            if (err && err_size)
                snprintf(err, err_size, "threadgroup(%u) length %u exceeds %u bytes", i, tg_len[i],
                         MFCS_MAX_THREADGROUP_MEMORY);
            return 0;
        }
        uint32_t aligned = (tg_len[i] + 15u) & ~15u;
        if (total_tg > MFCS_MAX_THREADGROUP_MEMORY || aligned > MFCS_MAX_THREADGROUP_MEMORY - total_tg) {
            total_tg = MFCS_MAX_THREADGROUP_MEMORY + 1u;
            break;
        }
        total_tg += aligned;
    }
    if (total_tg > MFCS_MAX_THREADGROUP_MEMORY) {
        mali_ctx_unlock(ctx);
        if (err && err_size)
            snprintf(err, err_size, "threadgroup memory %u exceeds %u bytes", total_tg,
                     MFCS_MAX_THREADGROUP_MEMORY);
        return 0;
    }

    const bool bounded = (grid != NULL);
    struct mali_cs_variant *v =
        get_or_compile_variant_locked(ctx, p, threads_per_group, bounded, tg_len, imageblock, err, err_size);
    if (!v) {
        mali_ctx_unlock(ctx);
        return 0;
    }

    /* Every kernel can have max_wg_threads; one that needs few registers can have more. */
    if (total_threads > ctx->max_wg_threads) {
        struct pipe_compute_state_object_info info = {0};
        ctx->pipe->get_compute_state_info(ctx->pipe, v->cso, &info);
        if (total_threads > info.max_threads) {
            mali_ctx_unlock(ctx);
            if (err && err_size)
                snprintf(err, err_size, "threadgroup %ux%ux%u exceeds this kernel's max %u",
                         threads_per_group[0], threads_per_group[1], threads_per_group[2], info.max_threads);
            return 0;
        }
    }

    /* Populate MF_AIR_IB_PARAM_UBO: uvec3 grid @0, uvec2 imageblock_size @272. */
    uint32_t param_ubo[128];
    memset(param_ubo, 0, sizeof(param_ubo));
    if (grid) {
        param_ubo[0] = grid[0];
        param_ubo[1] = grid[1];
        param_ubo[2] = grid[2];
    } else {
        param_ubo[0] = threadgroups[0] * threads_per_group[0];
        param_ubo[1] = threadgroups[1] * threads_per_group[1];
        param_ubo[2] = threadgroups[2] * threads_per_group[2];
    }
    param_ubo[MF_AIR_IB_PARAM_OFF / 4u] = imageblock[0];
    param_ubo[MF_AIR_IB_PARAM_OFF / 4u + 1u] = imageblock[1];

    // No other dispatch can evict this variant while admission waits.
    mali_ctx_unlock(ctx);

    struct mali_job *job = calloc(1, sizeof(*job));
    if (!job) {
        if (err && err_size) snprintf(err, err_size, "out of memory");
        return 0;
    }
    job->owner = job;
    job->release = free;
    job->arena_bytes = d->bytes;
    mali_sync_add_stage(&job->sync, &v->map, bind->buffers, bind->textures);
    note_touched(&job->sync, bind);
    if (!mali_queue_admit(ctx, job)) {
        if (err && err_size) snprintf(err, err_size, "compute synchronization failed");
        free(job);
        return 0;
    }

    const uint64_t t0 = mali_now_us();
    struct mali_stage_bound bound;
    memset(&bound, 0, sizeof(bound));
    if (!mali_bind_stage_resources(ctx, MESA_SHADER_COMPUTE, &v->map, &p->info, bind->buffers, bind->textures,
                                   bind->samplers, param_ubo, sizeof(param_ubo), &bound, err, err_size)) {
        mali_queue_cancel(ctx, job);
        mali_unbind_stage_resources(ctx, MESA_SHADER_COMPUTE, &bound);
        mali_ctx_unlock(ctx);
        free(job);
        return 0;
    }

    struct pipe_grid_info gi;
    memset(&gi, 0, sizeof(gi));
    gi.work_dim = 3u;
    gi.block[0] = threads_per_group[0];
    gi.block[1] = threads_per_group[1];
    gi.block[2] = threads_per_group[2];
    gi.grid[0] = threadgroups[0];
    gi.grid[1] = threadgroups[1];
    gi.grid[2] = threadgroups[2];

    ctx->pipe->bind_compute_state(ctx->pipe, v->cso);
    ctx->pipe->launch_grid(ctx->pipe, &gi);

    /* A copy back needs the result, and so may whoever reads a buffer the kernel wrote. */
    const uint32_t staged = bound.fallback_image_mask;
    const bool writeback = job->sync.cpu_result && bind->queue_behind != MALI_QUEUE_GPU_BUFFERS;
    struct mfrp_ticket *ticket = !staged && !writeback ? bind->ticket : NULL;
    mali_queue_submit(ctx, job, ticket);
    struct pipe_resource *images[MFCS_MAX_TEXTURES] = {0};
    for (unsigned i = 0u; i < MFCS_MAX_TEXTURES; ++i)
        if (staged & (1u << i)) pipe_resource_reference(&images[i], bound.fallback_images[i]);
    mali_unbind_stage_resources(ctx, MESA_SHADER_COMPUTE, &bound);
    ctx->pipe->bind_compute_state(ctx->pipe, NULL);
    ctx->csd_us += mali_now_us() - t0;
    ctx->csd_count++;
    mali_ctx_unlock(ctx);
    if (ticket) return 1;

    const uint64_t t1 = mali_now_us();
    bool ok = mali_queue_wait(ctx, job);
    mali_ctx_lock(ctx);
    for (unsigned i = 0u; i < MFCS_MAX_TEXTURES; ++i) {
        if (!images[i]) continue;
        if (ok) ok = mali_readback_fallback_tex(ctx, images[i], &bind->textures[i]);
        pipe_resource_reference(&images[i], NULL);
    }
    ctx->csd_us += mali_now_us() - t1;
    mali_ctx_unlock(ctx);
    ok &= mali_queue_finish(ctx, job);
    free(job);

    if (ok && bind->ticket) mali_queue_resolved(bind->ticket, true);
    if (!ok && err && err_size) snprintf(err, err_size, "%s: Mali compute GPU execution failed", p->name);
    return ok ? 1 : 0;
}

static int replay_dispatch(void *arg) {
    struct dispatch *d = arg;
    char error[256] = {0};
    if (d->bindings.ticket) {
        d->err = error;
        d->err_size = sizeof(error);
    }
    int ok = dispatch_locked(d);
    if (!d->bindings.ticket) return ok;
    if (!ok) mfcs_log_failure(error);
    mfcs_pipeline_destroy(d->pipeline);
    free(d);
    return ok;
}

int mfcs_dispatch(struct mfcs_pipeline *p, struct mfcs_bindings *bind, const uint32_t groups[3],
                  const uint32_t threads[3], const uint32_t *grid, char *err, size_t err_size) {
    if (!p || !bind || !groups || !threads || mali_gpu_child()) {
        if (err && err_size)
            snprintf(err, err_size, "invalid compute dispatch arguments or inherited context");
        return 0;
    }
    bind->queued = 0;
    for (unsigned i = 0; i < 3; ++i)
        if (!groups[i] || !threads[i]) return 1;

    // The exact binding map is variant-specific. Until replay, expose a
    // conservative footprint and keep possible CPU writebacks synchronous.
    struct mali_job uses = {0};
    size_t size = sizeof(struct dispatch);
    for (unsigned i = 0; i < MFCS_MAX_BUFFERS; ++i) {
        const struct mfcs_buffer *b = &bind->buffers[i];
        if (b->bytes && b->bytes_len) {
            size_t len = ((size_t)b->bytes_len + 15u) & ~(size_t)15u;
            if (len > MALI_QUEUE_BYTES - size) {
                if (err && err_size) snprintf(err, err_size, "compute inline data exceeds queue capacity");
                return 0;
            }
            size += len;
        } else if (b->handle) {
            mali_sync_add_buffer(&uses.sync, b, !(p->info.constant_mask & (1u << i)));
        }
    }
    if (bind->queue_behind == MALI_QUEUE_GPU_BUFFERS) uses.sync.cpu_result = false;
    for (unsigned i = 0; i < MFCS_MAX_TEXTURES; ++i)
        mali_sync_add_texture(&uses.sync, &bind->textures[i], (p->tex_write_mask & (1u << i)) != 0u);
    note_touched(&uses.sync, bind);
    uses.arena_bytes = size;
    struct dispatch *d = calloc(1, size);
    if (!d) {
        if (err && err_size) snprintf(err, err_size, "out of memory recording compute");
        return 0;
    }
    d->pipeline = p;
    d->bytes = size;
    d->bindings = *bind;
    d->bounded = grid != NULL;
    if (grid) memcpy(d->grid, grid, sizeof(d->grid));
    memcpy(d->groups, groups, sizeof(d->groups));
    memcpy(d->threads, threads, sizeof(d->threads));
    unsigned char *dst = d->data;
    for (unsigned i = 0; i < MFCS_MAX_BUFFERS; ++i) {
        struct mfcs_buffer *b = &d->bindings.buffers[i];
        b->contents = NULL;
        if (!b->bytes || !b->bytes_len) continue;
        memcpy(dst, b->bytes, b->bytes_len);
        b->bytes = dst;
        dst += ((size_t)b->bytes_len + 15u) & ~(size_t)15u;
    }
    atomic_fetch_add(&p->refs, 1u);
    mali_batch_drain();
    if (bind->queue_behind && bind->ticket && mali_queue_async() && !uses.sync.cpu_result &&
        !uses.sync.overflow) {
        if (mali_gpu_record(replay_dispatch, d, &uses, bind->ticket)) {
            bind->queued = 1;
            return 1;
        }
        mfcs_pipeline_destroy(p);
        free(d);
        if (err && err_size) snprintf(err, err_size, "Mali replay queue unavailable");
        return 0;
    }
    d->bindings.ticket = NULL;
    d->err = err;
    d->err_size = err_size;
    int result = mali_gpu_call(replay_dispatch, d);
    mfcs_pipeline_destroy(p);
    free(d);
    return result;
}

void mfcs_bind_depth_plane(struct mfcs_texture *tex) {
    if (!tex) return;
    /* A single Gallium import cannot describe the plugin's split depth/stencil planes. */
    if (tex->pixel_format == 260u) tex->pixel_format = 0u;
}

int mfcs_bind_stencil_plane(struct mfcs_texture *tex) {
    if (!tex || tex->layers > 1u) return 0;
    /* Standalone S8 rows are byte-wide, not X32_S8X24. */
    return tex->pixel_format == 253u;
}

/* The caller owns the handle and gives it back next, so nobody records new work with it. Once the work that names it
 * is encoded, nothing imports it again, and the entries can go from this thread. */
void mfcs_invalidate_bo(uint32_t handle) {
    struct mali_ctx *ctx = mali_ctx_get();
    if (!handle || !ctx->initialized || mali_gpu_child()) return;
    mali_queue_wait_encoded(handle);
    mali_cache_invalidate_bo(ctx, handle);
}

void mfcs_clean(uint32_t conn, uint32_t handle, uint32_t va, uint32_t bytes, int app) {
    (void)va;
    (void)app;
    (void)bytes;
    if (!handle) return;
    /* A program may write its buffers before its first GPU work, when nothing is open yet. */
    if (!mali_ctx_init(conn)) return;
    /* didModifyRange supplies a VA, not a BO-relative offset. Zero length covers the entire BO. */
    if (malum_drm_bo_sync(handle, 0u, 0u, MALUM_MALI_SYNC_CLEAN_FOR_GPU)) {
        struct mali_ctx *ctx = mali_ctx_get();
        mali_ctx_lock(ctx);
        ctx->failed = true;
        mali_ctx_unlock(ctx);
    }
}

void mfcs_perf_take(struct mfcs_perf_frame *out) {
    struct mali_ctx *ctx = mali_ctx_get();
    struct mfcs_perf_frame frame = {0};
    frame.csd_us = atomic_exchange(&ctx->csd_us, 0);
    frame.csd_count = atomic_exchange(&ctx->csd_count, 0);
    frame.mfrp_us = atomic_exchange(&ctx->mfrp_us, 0);
    frame.mfrp_passes = atomic_exchange(&ctx->mfrp_passes, 0);
    frame.sync_us = atomic_exchange(&ctx->sync_us, 0);
    frame.sync_calls = atomic_exchange(&ctx->sync_calls, 0);
    if (out) *out = frame;
}

void mfcs_perf_add_sync(uint64_t ns, uint64_t synced_bytes, uint64_t skipped_bytes, uint32_t calls,
                        uint32_t skipped) {
    (void)synced_bytes, (void)skipped_bytes, (void)skipped;
    struct mali_ctx *ctx = mali_ctx_get();
    ctx->sync_us += ns / 1000u;
    ctx->sync_calls += calls;
}
