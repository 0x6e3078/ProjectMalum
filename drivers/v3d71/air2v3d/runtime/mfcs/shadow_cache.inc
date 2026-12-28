/* UIF copies of raster textures, kept for the TMU.
 * Part of mfcs.c, which is compiled as a whole. */
/* ------------------------------------------------------------------------ *
 * Persistent LRU UIF shadow cache (shared by mfrp and CSD TMU).
 *
 * Keyed by (handle, offset, width, height, pitch, format, levels, gen) where
 * gen != 0 is a monotonic texture-content generation counter maintained by
 * the caller (bumped on every CPU or GPU write, IOSurfaceGetSeed change, or
 * BO free). Unmapped GPU-only BOs (need_map=false, no_sync=true) are reused
 * across passes and frames with 0 TFU copies and 0 dc civac on cache hit.
 * Always called with g_lock held.
 * ------------------------------------------------------------------------ */
/* 64 entries (was 16). A WindowServer frame with its render pipelines from AIR samples
 * about two dozen distinct textures; with 16 entries LRU evicted each shadow before the next
 * frame came back to it, so every frame made a TFU copy of every texture (live 2z4: h=2 m=22 per
 * frame, 130-320 ms of shadow copies). The byte limit below still bounds the memory. */
/* Icon grids (/Applications, Dock, System Settings) touch 80-250 small textures (~10-20 MB total).
 * Raising the entry cap to 512 while keeping the 128 MB byte cap prevents small-icon LRU thrashing. */
#define RP_SHADOW_CACHE_MAX 512u
#define RP_SHADOW_CACHE_MAX_BYTES (128u * 1024u * 1024u)

struct shadow_cache_ent {
    uint32_t handle, offset, width, height, pitch, surface_id;
    enum mf_format format;
    uint32_t levels;
    uint32_t level_offset[MFCS_MAX_LEVELS], level_pitch[MFCS_MAX_LEVELS];
    uint64_t gen;
    struct mf_miptree mt;
    struct mf_surface dst;
    uint32_t dirty_levels; /* valid layout, these images need a TFU refresh before sampling */
    bool valid;
    bool evicted;
    uint32_t pins;
    uint64_t lru_tick;
};

static struct shadow_cache_ent *g_shadow_cache[RP_SHADOW_CACHE_MAX];
static uint32_t g_shadow_cache_n = 0;
static uint64_t g_shadow_cache_bytes = 0;
static uint64_t g_shadow_lru = 0;

static void shadow_cache_remove_at_locked(uint32_t idx) {
    struct shadow_cache_ent *ent = g_shadow_cache[idx];
    g_shadow_cache_bytes -= ent->dst.bo ? ent->dst.bo->size : 0;
    for (uint32_t i = idx + 1u; i < g_shadow_cache_n; i++)
        g_shadow_cache[i - 1u] = g_shadow_cache[i];
    g_shadow_cache[--g_shadow_cache_n] = NULL;
    ent->evicted = true;
    if (ent->pins == 0) {
        rp_bo_give_locked(ent->dst.bo);
        free(ent);
    }
}

static void shadow_cache_clear_locked(void) {
    for (uint32_t i = 0; i < g_shadow_cache_n; i++) {
        struct shadow_cache_ent *ent = g_shadow_cache[i];
        if (!ent) continue;
        ent->evicted = true;
        if (ent->pins == 0) {
            if (ent->dst.bo && g_ok) mf_bo_destroy(&g_dev, ent->dst.bo);
            free(ent);
        }
        g_shadow_cache[i] = NULL;
    }
    g_shadow_cache_n = 0;
    g_shadow_cache_bytes = 0;
    for (uint32_t i = 0; i < g_rp_bo_pool_n; i++) {
        if (g_rp_bo_pool[i] && g_ok) mf_bo_destroy(&g_dev, g_rp_bo_pool[i]);
        g_rp_bo_pool[i] = NULL;
    }
    g_rp_bo_pool_n = 0;
    g_rp_bo_pool_bytes = 0;
}

static void shadow_cache_invalidate_locked(uint32_t handle, uint32_t sid) {
    if (!handle && !sid) return;
    /* a pass that is kept back made copies too: a later part of it makes its own */
    for (unsigned k = 0; k < kept_count; k++)
        for (uint32_t i = 0; i < kept[k]->nshadow; i++)
            if ((handle && kept[k]->shadow[i].handle == handle) || (sid && kept[k]->shadow[i].surface == sid))
                kept[k]->shadow[i].gen = 0;
    for (uint32_t i = 0; i < g_shadow_cache_n;) {
        if ((handle && g_shadow_cache[i]->handle == handle) || (sid && g_shadow_cache[i]->surface_id == sid))
            shadow_cache_remove_at_locked(i);
        else
            i++;
    }
}

static uint32_t rp_surface(const struct mfcs_texture *t) {
    return t->surface_id ? t->surface_id : t->alias;
}
static uint32_t rp_bo_surface(const struct mf_bo *bo) {
    return bo->surface_id ? bo->surface_id : bo->alias;
}
/* The IOSurface a pass draws into. Another texture of it can have its own handle, and a copy of its own:
 * the pixels there are old from now on, not only when the surface's seed moves after the pass. */
static uint32_t rp_target_sid(const struct mfrp_pass *ps, const struct mf_bo *bo) {
    return ps->output.sid ? ps->output.sid : bo->alias;
}

static bool shadow_cache_matches(const struct shadow_cache_ent *ent, const struct mfcs_texture *bt,
                                 enum mf_format mf, uint32_t lvls) {
    if (ent->handle != bt->handle || ent->offset != bt->offset || ent->width != bt->width ||
        ent->height != bt->height || ent->pitch != bt->pitch || ent->format != mf ||
        (lvls != 1 && ent->levels != lvls) || ent->gen != bt->gen)
        return false;
    for (uint32_t l = 1; l < lvls; l++)
        if (ent->level_offset[l] != bt->level_offset[l] || ent->level_pitch[l] != bt->level_pitch[l])
            return false;
    return true;
}

/* A base-only binding can share the level-zero address of a complete
 * tiled chain. Restrict its advertised LOD and refresh only that image.
 * A full-chain reader still needs every layout field to agree. */
static uint32_t shadow_dirty_for_view(const struct shadow_cache_ent *ent, uint32_t levels) {
    return levels == 1 ? ent->dirty_levels & 1u : ent->dirty_levels;
}

/* A private raster mip chain can be sampled and then updated one image at
 * a time. Keep only the exact old layout. Never reuse a view, a different
 * generation, or an entry whose transfer did not complete. */
static void shadow_cache_store_mip_locked(const struct mf_surface *rt, const struct mfcs_texture *root,
                                          uint64_t next_gen) {
    for (uint32_t i = 0; i < g_shadow_cache_n;) {
        struct shadow_cache_ent *e = g_shadow_cache[i];
        if (e->handle != rt->bo->handle) {
            i++;
            continue;
        }
        uint32_t changed = 0;
        if (root && root->gen && next_gen && root->gen != next_gen && e->valid && root->kind == MFCS_TEX_2D &&
            root->layers <= 1 && root->levels > 1 && root->levels <= MFCS_MAX_LEVELS &&
            rt->tiling == MF_TILING_RASTER && shadow_cache_matches(e, root, rt->format, root->levels)) {
            for (uint32_t l = 0; l < e->levels; ++l)
                if (e->level_offset[l] == rt->offset && e->level_pitch[l] == rt->stride &&
                    e->mt.slice[l].width == rt->width && e->mt.slice[l].height == rt->height)
                    changed |= 1u << l;
        }
        if (!changed) {
            shadow_cache_remove_at_locked(i);
            continue;
        }
        e->dirty_levels |= changed;
        e->gen = next_gen;
        i++;
    }
}

static void shadow_cache_evict_for_locked(uint32_t need_bytes, uint32_t handle, uint32_t offset) {
    /* First drop any unpinned stale entry for the exact same (handle, offset). */
    for (uint32_t i = 0; i < g_shadow_cache_n;) {
        struct shadow_cache_ent *e = g_shadow_cache[i];
        if (e->pins == 0 && e->handle == handle && e->offset == offset)
            shadow_cache_remove_at_locked(i);
        else
            i++;
    }
    while (g_shadow_cache_n >= RP_SHADOW_CACHE_MAX ||
           (g_shadow_cache_n > 0 && g_shadow_cache_bytes + need_bytes > RP_SHADOW_CACHE_MAX_BYTES)) {
        uint32_t victim = RP_SHADOW_CACHE_MAX;
        uint64_t best_lru = ~0ull;
        for (uint32_t i = 0; i < g_shadow_cache_n; i++) {
            if (g_shadow_cache[i]->pins == 0 && g_shadow_cache[i]->lru_tick < best_lru) {
                best_lru = g_shadow_cache[i]->lru_tick;
                victim = i;
            }
        }
        if (victim >= g_shadow_cache_n) break;
        shadow_cache_remove_at_locked(victim);
    }
}

static void shadow_cache_unpin_locked(struct shadow_cache_ent *ent) {
    if (!ent) return;
    if (ent->pins > 0) ent->pins--;
    if (ent->pins == 0 && (ent->evicted || !ent->valid)) {
        if (!ent->evicted) {
            for (uint32_t i = 0; i < g_shadow_cache_n; i++) {
                if (g_shadow_cache[i] == ent) {
                    shadow_cache_remove_at_locked(i);
                    return;
                }
            }
        }
        rp_bo_give_locked(ent->dst.bo);
        free(ent);
    }
}

/* The kernel refused a buffer: give back what this process only keeps for reuse, so a retry can
 * succeed and the memory is there for the next request. Finished passes are retired (their uploads,
 * shadows and pools come free), unpinned shadows are dropped, then the BO pool and the idle job pools
 * are destroyed. Returns whether anything was given back. Other processes' caches stay theirs. */
static uint64_t g_rp_reclaims, g_rp_reclaimed_bytes;
static bool rp_reclaim_locked(void) {
    uint64_t freed = 0; /* pooled and job-pool bytes (shadows go through the pool) */
    bool any = in_flight_count != 0 || kept_count != 0;
    rp_run_all_kept_locked(MFRP_RUN_MEMORY);
    while (in_flight_count)
        rp_retire_locked();
    for (uint32_t i = 0; i < g_shadow_cache_n;) {
        if (g_shadow_cache[i]->pins == 0) {
            shadow_cache_remove_at_locked(i);
            any = true;
        } else {
            i++;
        }
    }
    while (g_rp_bo_pool_n) {
        struct mf_bo *b = g_rp_bo_pool[--g_rp_bo_pool_n];
        g_rp_bo_pool[g_rp_bo_pool_n] = NULL;
        g_rp_bo_pool_bytes -= b->size;
        freed += b->size;
        mf_bo_destroy(&g_dev, b);
    }
    for (unsigned i = 0; i < RP_POOL_SLOTS; i++) {
        struct mf_job_pool *p = g_rp_pools[i];
        if (!p || g_rp_pool_busy[i]) continue;
        const struct mf_bo *bos[] = {p->bcl, p->rcl, p->indirect, p->tile_alloc, p->tile_state};
        for (unsigned j = 0; j < sizeof(bos) / sizeof(bos[0]); j++)
            freed += bos[j] ? bos[j]->size : 0;
        mf_job_pool_finish(&g_dev, p);
        free(p);
        g_rp_pools[i] = NULL;
    }
    __atomic_add_fetch(&g_rp_reclaims, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_rp_reclaimed_bytes, freed, __ATOMIC_RELAXED);
    return any || freed;
}

int mfrp_reclaim(void) {
    /* never waits for the lock: the caller may hold it already, or another thread is using the caches */
    if (!g_ok || pthread_mutex_trylock(&g_lock) != 0) return 0;
    const bool any = rp_reclaim_locked();
    pthread_mutex_unlock(&g_lock);
    return any;
}

void mfrp_reclaim_stats(uint64_t *reclaims, uint64_t *bytes) {
    if (reclaims) *reclaims = __atomic_load_n(&g_rp_reclaims, __ATOMIC_RELAXED);
    if (bytes) *bytes = __atomic_load_n(&g_rp_reclaimed_bytes, __ATOMIC_RELAXED);
}

/* One shadow copy. With 'queued' (rp_ordered, a GPU-only destination) it joins
 * the kernel queue and its seqno goes there; otherwise it has run on return. */
static bool tfu_submit_locked(const struct mf_submit_tfu *tfu, uint64_t *queued) {
    if (!queued) {
        rp_foreign_wait(NULL); /* a v1 copy does not queue: queued writers of its source go first */
        if (rp_fold_ordered()) rp_drain_queued_locked();
        return g_dev.ops->submit_tfu(g_dev.backend, tfu);
    }
    const uint64_t seq = mf_iokit_submit_tfu_async(g_kio_used, tfu);
    if (seq) *queued = seq;
    return seq != 0;
}

static int tfu_fill_shadow_locked(const struct mf_surface *src_l0, const struct mf_surface *dst_l0,
                                  uint32_t levels, uint32_t copy_mask,
                                  const uint32_t level_offset[MFCS_MAX_LEVELS],
                                  const uint32_t level_pitch[MFCS_MAX_LEVELS], const struct mf_miptree *mt,
                                  uint32_t width, uint32_t height, uint32_t mtl, uint64_t *queued, char *err,
                                  size_t err_size) {
    if (mf_perf_tracing() && width >= 1280 && height >= 720)
        mf_perf_trace("S%u.%u/f%u/%ux%u/l%u/c%u", src_l0->bo->handle, src_l0->offset, mtl, width, height,
                      levels, (unsigned)src_l0->bo->no_sync);
    const uint64_t t0 = mf_perf_now_ns();
    struct mf_submit_tfu tfu;
    if (levels > 1) {
        /* Sync the source raster BO once before the mip loop instead of
       * re-syncing on every level (dst is an unmapped UIF shadow with no_sync=true). */
        if (!src_l0->bo->no_sync && g_dev.ops->bo_sync && !g_dev.ops->bo_sync(g_dev.backend, src_l0->bo)) {
            snprintf(err, err_size, "mip chain source cache sync failed (%ux%u, format %u)", width, height,
                     mtl);
            mf_perf_record_shadow_tfu(mf_perf_now_ns() - t0);
            return 0;
        }
        for (uint32_t l = 0; l < levels; l++) {
            if (!(copy_mask & (1u << l))) continue;
            struct mf_surface src, dst;
            mf_surface_init_miptree_level(&dst, dst_l0->bo, 0, mt, l, dst_l0->format);
            mf_surface_init_raster(&src, src_l0->bo, level_offset[l], dst.width, dst.height, level_pitch[l],
                                   src_l0->format);
            if (!mf_tfu_raster_to_uif(&g_dev, &src, &dst, &tfu)) {
                snprintf(err, err_size, "mip level %u copy for sampling failed (%ux%u, format %u)", l,
                         dst.width, dst.height, mtl);
                mf_perf_record_shadow_tfu(mf_perf_now_ns() - t0);
                return 0;
            }
            if (tfu.bo_handles[1]) tfu.bo_pre_nosync_mask |= (1u << 1);
            if (!tfu_submit_locked(&tfu, queued)) {
                snprintf(err, err_size, "mip level %u copy for sampling failed (%ux%u, format %u)", l,
                         dst.width, dst.height, mtl);
                mf_perf_record_shadow_tfu(mf_perf_now_ns() - t0);
                return 0;
            }
            mf_jobstat_add(queued ? MF_JOB_COPY_QUEUED : MF_JOB_COPY_SYNC, (uint64_t)dst.width * dst.height,
                           0);
        }
        mf_perf_record_shadow_tfu(mf_perf_now_ns() - t0);
        return 1;
    }
    if (!mf_tfu_raster_to_uif(&g_dev, src_l0, dst_l0, &tfu) || !tfu_submit_locked(&tfu, queued)) {
        snprintf(err, err_size, "texture copy for sampling failed (%ux%u, format %u)", width, height, mtl);
        mf_perf_record_shadow_tfu(mf_perf_now_ns() - t0);
        return 0;
    }
    mf_jobstat_add(queued ? MF_JOB_COPY_QUEUED : MF_JOB_COPY_SYNC, (uint64_t)width * height, 0);
    mf_perf_record_shadow_tfu(mf_perf_now_ns() - t0);
    return 1;
}

/* 'queued' (mfcs_bindings.queue_behind): a copy into GPU-only memory joins the kernel queue and its
 * seqno goes there; the caller's job must run behind it. NULL: copies have run on return. */
static int shadow_acquire_and_copy_locked(const struct mfcs_texture *bt, enum mf_format mf,
                                          struct cs_shadow_ref *out, uint64_t *queued, char *err,
                                          size_t err_size) {
    memset(out, 0, sizeof(*out));
    const uint32_t lvls = bt->levels > 1 ? bt->levels : 1;
    out->handle = bt->handle;
    out->offset = bt->offset;
    out->pitch = bt->pitch;
    out->width = bt->width;
    out->height = bt->height;
    out->levels = lvls;
    out->format = mf;

    if (bt->gen != 0) {
        for (uint32_t i = 0; i < g_shadow_cache_n; i++) {
            struct shadow_cache_ent *ent = g_shadow_cache[i];
            if (ent->valid && shadow_cache_matches(ent, bt, mf, lvls)) {
                const uint32_t dirty = shadow_dirty_for_view(ent, lvls);
                if (dirty) {
                    if (ent->pins) continue;
                    struct mf_bo raster;
                    struct mf_surface src;
                    wrap_bo_ex(&raster, bt->handle, bt->va, tex_byte_span(bt), bt->gpu_clean != 0, true);
                    mf_surface_init_raster(&src, &raster, bt->offset, bt->width, bt->height, bt->pitch, mf);
                    if (!tfu_fill_shadow_locked(&src, &ent->dst, lvls, dirty, ent->level_offset,
                                                ent->level_pitch, &ent->mt, bt->width, bt->height,
                                                bt->pixel_format, ent->dst.bo->no_sync ? queued : NULL, err,
                                                err_size)) {
                        ent->valid = false;
                        return 0;
                    }
                    ent->dirty_levels &= ~dirty;
                }
                ent->lru_tick = ++g_shadow_lru;
                ent->pins++;
                mf_perf_record_shadow_hit();
                out->cache_ent = ent;
                out->dst = ent->dst;
                out->dst.levels = lvls;
                return 1;
            }
        }
    }
    mf_perf_record_shadow_miss();

    struct mf_miptree mt;
    const bool mipped = lvls > 1;
    if (mipped && (lvls > MFCS_MAX_LEVELS || !mf_miptree_layout(&mt, bt->width, bt->height, mf, lvls))) {
        snprintf(err, err_size, "%ux%u texture with %u mip levels", bt->width, bt->height, lvls);
        return 0;
    }
    const uint32_t need = mipped ? mt.size : mf_surface_uif_size_fmt(bt->width, bt->height, mf);
    const bool cacheable = bt->gen != 0 && need <= RP_SHADOW_CACHE_MAX_BYTES / 2u;
    if (cacheable) shadow_cache_evict_for_locked(need, bt->handle, bt->offset);

    struct mf_bo *dst_bo = rp_bo_take_locked(need, false, "mfrp_tex");
    if (!dst_bo) {
        snprintf(err, err_size, "out of GPU memory for a %ux%u texture copy", bt->width, bt->height);
        return 0;
    }
    struct mf_surface dst_surf;
    if (mipped)
        mf_surface_init_miptree_level(&dst_surf, dst_bo, 0, &mt, 0, mf);
    else
        mf_surface_init_uif(&dst_surf, dst_bo, 0, bt->width, bt->height, mf);

    struct mf_bo src_bo;
    wrap_bo_ex(&src_bo, bt->handle, bt->va, tex_byte_span(bt), bt->gpu_clean != 0, true);
    struct mf_surface src_surf;
    mf_surface_init_raster(&src_surf, &src_bo, bt->offset, bt->width, bt->height, bt->pitch, mf);
    uint32_t loff[MFCS_MAX_LEVELS], lpit[MFCS_MAX_LEVELS];
    loff[0] = bt->offset;
    lpit[0] = bt->pitch;
    for (uint32_t l = 1; l < lvls; l++) {
        loff[l] = bt->level_offset[l];
        lpit[l] = bt->level_pitch[l];
    }
    if (!tfu_fill_shadow_locked(&src_surf, &dst_surf, lvls, UINT32_MAX, loff, lpit, &mt, bt->width,
                                bt->height, bt->pixel_format, dst_bo->no_sync ? queued : NULL, err,
                                err_size)) {
        rp_bo_give_locked(dst_bo);
        return 0;
    }

    if (cacheable && g_shadow_cache_n < RP_SHADOW_CACHE_MAX &&
        g_shadow_cache_bytes + dst_bo->size <= RP_SHADOW_CACHE_MAX_BYTES) {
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
                ent->level_offset[l] = loff[l];
                ent->level_pitch[l] = lpit[l];
            }
            if (mipped) ent->mt = mt;
            ent->dst = dst_surf;
            ent->valid = true;
            ent->pins = 1;
            ent->lru_tick = ++g_shadow_lru;
            g_shadow_cache[g_shadow_cache_n++] = ent;
            g_shadow_cache_bytes += dst_bo->size;
            out->cache_ent = ent;
            out->dst = ent->dst;
            return 1;
        }
    }
    out->uncached_bo = dst_bo;
    out->dst = dst_surf;
    return 1;
}

static void shadow_ref_release_locked(struct cs_shadow_ref *ref) {
    if (ref->cache_ent) {
        shadow_cache_unpin_locked(ref->cache_ent);
        ref->cache_ent = NULL;
    } else if (ref->uncached_bo) {
        rp_bo_give_locked(ref->uncached_bo);
        ref->uncached_bo = NULL;
    }
}

void mfcs_surface_written(uint32_t surface) {
    if (!surface) return;
    pthread_mutex_lock(&g_lock);
    shadow_cache_invalidate_locked(0, surface);
    pthread_mutex_unlock(&g_lock);
}

void mfcs_invalidate_bo(uint32_t handle) {
    if (!handle) return;
    pthread_mutex_lock(&g_lock);
    rp_wait_handle_locked(handle);
    shadow_cache_invalidate_locked(handle, 0);
    pthread_mutex_unlock(&g_lock);
}
