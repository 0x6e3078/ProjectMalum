/* A pass's jobs: uploads, waits, load and store, submission.
 * Part of mfcs.c, which is compiled as a whole. */
/* 'size' bytes of upload memory: BO + offset + CPU pointer */
static void *rp_alloc(struct mfrp_pass *ps, uint32_t size, struct mf_bo **bo, uint32_t *off) {
    size = (size + 255u) & ~255u;
    if (!ps->narena || ps->arena_used + size > ps->arena[ps->narena - 1]->size) {
        if (ps->narena >= 64) return NULL;
        const uint32_t sz = size > RP_ARENA_SIZE ? size : RP_ARENA_SIZE;
        struct mf_bo *b = rp_bo_take_locked(sz, true, "mfrp_upload");
        if (!b || !b->map) return NULL;
        ps->arena[ps->narena++] = b;
        ps->arena_used = 0;
    }
    *bo = ps->arena[ps->narena - 1];
    *off = ps->arena_used;
    ps->arena_used += size;
    void *p = (uint8_t *)(*bo)->map + *off;
    memset(p, 0, size);
    return p;
}

static void rp_release_shadows_locked(struct mfrp_pass *ps) {
    for (uint32_t i = 0; i < ps->nshadow; i++) {
        if (ps->shadow[i].cache_ent) {
            shadow_cache_unpin_locked(ps->shadow[i].cache_ent);
            ps->shadow[i].cache_ent = NULL;
        } else {
            rp_bo_give_locked(ps->shadow[i].dst.bo);
        }
    }
    ps->nshadow = ps->nshadow_copied = ps->old_shadows = 0;
}

static void rp_pass_free_locked(struct mfrp_pass *ps) {
    /* A pass that fails or is dropped after queueing a copy: the shadow goes
     * back to the pool, or is sampled by an unqueued compute job, only once
     * the copy is done. */
    if (ps->copy_receipt && g_kio_used) (void)mf_iokit_wait_seqno(g_kio_used, ps->copy_receipt);
    ps->copy_receipt = 0;
    mf_job_destroy(&ps->job);
    for (unsigned i = 0; i < 2; ++i)
        if (ps->zs_scratch[i]) rp_bo_give_locked(ps->zs_scratch[i]);
    rp_release_shadows_locked(ps);
    if (ps->pool) rp_pool_put(ps->pool);
    for (uint32_t i = 0; i < ps->narena; i++)
        rp_bo_give_locked(ps->arena[i]);
    for (struct rp_chunk *c = ps->wraps, *n; c; c = n) {
        n = c->next;
        free(c);
    }
    free(ps->counters);
    free(ps->counts);
    free(ps);
}

/* Damage brackets the actual GPU write, including a queued job's lifetime.
 * A failed store invalidates the region even if a different thread has
 * already consumed the first mark. */
static void rp_mark_store(const struct mfrp_pass *ps, bool ok) {
    const struct mfrp_output *out = &ps->output;
    if (!out->mark) return;
    /* the job's own target may be a window of the pass's (airwin) */
    const struct mf_rt_target *rt = &ps->rts[0];
    const struct mf_surface *s = &rt->surf;
    struct mf_rect r = {0};
    if (ok && !ps->failed && ps->njobs == 1 && ps->nrt == 1 && ps->samples == 1 && ps->layers == 1 &&
        !ps->zs_on && rt->store && rt->load == MF_LOAD_LOAD && !rt->resolve.bo && s->bo &&
        s->bo->handle == out->handle && !s->offset && s->tiling == MF_TILING_RASTER &&
        s->stride == out->pitch && s->width == out->width && s->height == out->height &&
        ps->width == out->width && ps->height == out->height)
        r = ps->job.store_bounds;
    out->mark(out->sid, out->width, out->height, r.x0, r.y0, r.x1, r.y1);
}

static void rp_retire_locked(void) {
    struct mfrp_pass *ps = in_flight[0];
    bool ok = mf_iokit_finish_cl(g_kio_used, &ps->submitted, ps->receipt, ps->post_sync);
    /* Ordered, what converted the picture since then was queued behind the pass and has its result. */
    if (!ok || !rp_fold_ordered()) rp_mark_store(ps, ok);
    if (!ok) {
        if (ps->compute) {
            g_cs_async_failed = true;
            logf_("mfcs: queued dispatch %llu failed (kr 0x%x)", (unsigned long long)ps->receipt,
                  rp_last_kr());
            for (const struct rp_chunk *c = ps->wraps; c; c = c->next)
                for (uint32_t b = 0; b < c->used; ++b)
                    if (c->bo[b].gpu_writes)
                        shadow_cache_invalidate_locked(c->bo[b].handle, rp_bo_surface(&c->bo[b]));
        }
        for (uint32_t i = 0; i < ps->nrt; i++) {
            if (ps->rts[i].surf.bo)
                shadow_cache_invalidate_locked(ps->rts[i].surf.bo->handle,
                                               rp_target_sid(ps, ps->rts[i].surf.bo));
            if (ps->rts[i].resolve.bo)
                shadow_cache_invalidate_locked(ps->rts[i].resolve.bo->handle,
                                               rp_target_sid(ps, ps->rts[i].resolve.bo));
        }
        for (unsigned i = 0; i < 2; ++i)
            if (ps->zs[i].surf.bo)
                shadow_cache_invalidate_locked(ps->zs[i].surf.bo->handle,
                                               rp_target_sid(ps, ps->zs[i].surf.bo));
        __atomic_store_n(&ps->ticket->failed, 1, __ATOMIC_RELEASE);
    }
    --in_flight_count;
    memmove(in_flight, in_flight + 1, in_flight_count * sizeof(in_flight[0]));
    --g_kio_used->render_pending;
    __atomic_sub_fetch(&ps->ticket->outstanding, 1u, __ATOMIC_RELEASE);
    rp_pass_free_locked(ps);
}

/* Makes room for one more queued pass, and takes one in (its receipt is set). */
static void rp_room_locked(void) {
    while (in_flight_count >= __atomic_load_n(&g_rp_depth, __ATOMIC_RELAXED)) {
        MF_WAIT_SCOPE(MF_WAIT_RP_POOL);
        rp_retire_locked();
    }
}
static void rp_queued_locked(struct mfrp_pass *ps) {
    __atomic_add_fetch(&ps->ticket->outstanding, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&ps->ticket->queued, 1u, __ATOMIC_RELAXED);
    in_flight[in_flight_count] = ps;
    ++in_flight_count;
    ++g_kio_used->render_pending;
}

/* The oldest n folded passes: their jobs run, then their memory goes back. The compositor's jobs finish
 * in order, so a pass is only looked at after the ones folded before it. */
static void rp_finish_held_locked(unsigned n) {
    for (; n && held_count; n--) {
        struct mfrp_pass *ps = held[0];
        if (!g_fold.finish(ps->fold)) {
            rp_mark_store(ps, false);
            shadow_cache_invalidate_locked(ps->rts[0].surf.bo->handle, rp_target_sid(ps, ps->rts[0].surf.bo));
            __atomic_store_n(&ps->ticket->failed, 1, __ATOMIC_RELEASE);
        }
        --held_count;
        memmove(held, held + 1, held_count * sizeof(held[0]));
        ps->copy_receipt = 0; /* the job ran after the copies */
        __atomic_sub_fetch(&ps->ticket->held, 1u, __ATOMIC_RELEASE);
        rp_pass_free_locked(ps);
    }
}

static void rp_drain_queued_locked(void) {
    rp_run_all_kept_locked(MFRP_RUN_BARRIER);
    while (in_flight_count)
        rp_retire_locked();
}

static void rp_drain_locked(void) {
    rp_drain_queued_locked();
    rp_finish_held_locked(held_count);
}

void mfrp_desktop_barrier(void) {
    if (!in_flight_count && !held_count && !kept_count) return;
    MF_WAIT_SCOPE(MF_WAIT_RP_BARRIER);
    pthread_mutex_lock(&g_lock);
    rp_drain_locked();
    pthread_mutex_unlock(&g_lock);
}

void mfrp_draw_barrier(void) {
    if (!in_flight_count && !kept_count) return;
    MF_WAIT_SCOPE(MF_WAIT_RP_BARRIER);
    pthread_mutex_lock(&g_lock);
    rp_drain_queued_locked();
    pthread_mutex_unlock(&g_lock);
}

void mfrp_set_fold(const struct mfrp_fold_ops *ops) {
    pthread_mutex_lock(&g_lock);
    rp_drain_locked();
    g_fold = ops ? *ops : (struct mfrp_fold_ops){0};
    pthread_mutex_unlock(&g_lock);
}

static bool g_rp_bin_window;
void mfrp_set_bin_window(int on) {
    __atomic_store_n(&g_rp_bin_window, on != 0, __ATOMIC_RELAXED);
}

void mfcs_set_cleaning(int ranges, int reads) {
    mf_iokit_set_cleaning(ranges != 0, reads != 0);
}
void mfcs_clean(uint32_t conn, uint32_t handle, uint32_t va, uint32_t bytes, int app) {
    (void)mf_iokit_clean(conn, handle, va, bytes, app ? MF_CLEAN_APP : MF_CLEAN_BLIT);
}

/* Search newest first, including earlier aliases after a matching read.
 * Only two reads of one owned allocation may pass each other. CPU access,
 * destruction and unknown bindings require exclusive access. */
static void rp_wait_storage_locked(uint32_t handle, uint32_t va, bool shared_read, uint32_t sid,
                                   uint32_t alias) {
    if (!handle && !sid && !alias) return;
    for (unsigned i = in_flight_count; i; --i) {
        const struct mfrp_pass *ps = in_flight[i - 1];
        for (const struct rp_chunk *c = ps->wraps; c; c = c->next) {
            for (uint32_t b = 0; b < c->used; ++b) {
                const struct mf_bo *prior = &c->bo[b];
                if (prior->handle != handle && !(sid && sid == prior->surface_id) &&
                    !(alias && alias == prior->alias))
                    continue;
                if (!sid && shared_read && prior->shared_read && va && prior->offset == va) continue;
                MF_WAIT_SCOPE(MF_WAIT_RP_RESOURCE);
                while (i--)
                    rp_retire_locked();
                return;
            }
        }
    }
}

static void rp_wait_access_locked(uint32_t handle, uint32_t va, bool shared_read, uint32_t alias) {
    rp_wait_storage_locked(handle, va, shared_read, 0, alias);
}

static void rp_wait_handle_locked(uint32_t handle) {
    rp_wait_access_locked(handle, 0, false, 0);
}

static bool rp_pass_uses(const struct mfrp_pass *ps, uint32_t handle) {
    for (const struct rp_chunk *c = ps->wraps; c; c = c->next)
        for (uint32_t b = 0; b < c->used; ++b)
            if (c->bo[b].handle == handle) return true;
    return false;
}

/* Whether the pass's draws can read bytes [lo, hi) of the allocation, or it uses them otherwise. */
static bool rp_pass_reads(const struct mfrp_pass *ps, uint32_t handle, uint64_t lo, uint64_t hi) {
    for (const struct rp_chunk *c = ps->wraps; c; c = c->next)
        for (uint32_t b = 0; b < c->used; ++b) {
            const struct mf_bo *bo = &c->bo[b];
            if (bo->handle == handle &&
                (!bo->noted || bo->read_whole || (lo < bo->read_hi && bo->read_lo < hi)))
                return true;
        }
    return false;
}

void mfrp_pass_note_range(struct mfrp_pass *ps, uint32_t handle, uint64_t lo, uint64_t hi) {
    for (struct rp_chunk *c = ps ? ps->wraps : NULL; c; c = c->next)
        for (uint32_t b = 0; b < c->used; ++b) {
            struct mf_bo *bo = &c->bo[b];
            /* one that this part did not bind keeps what the parts before said */
            if (bo->handle != handle || bo->part != ps->part) continue;
            bo->noted = true;
            if (lo >= hi) continue;
            if (bo->read_lo >= bo->read_hi) {
                bo->read_lo = lo;
                bo->read_hi = hi;
            } else {
                if (lo < bo->read_lo) bo->read_lo = lo;
                if (hi > bo->read_hi) bo->read_hi = hi;
            }
        }
}

static bool rp_run_kept_locked(unsigned i, enum mfrp_run_reason why, uint64_t *receipt);
static void rp_run_users_locked(uint32_t handle, uint64_t lo, uint64_t hi, enum mfrp_run_reason why) {
    for (unsigned i = 0; i < kept_count;)
        if (rp_pass_reads(kept[i], handle, lo, hi))
            (void)rp_run_kept_locked(i, why, NULL);
        else
            i++;
}

int mfrp_range_busy(uint32_t handle, uint64_t lo, uint64_t hi) {
    if (!handle || (!in_flight_count && !held_count && !kept_count)) return 0;
    pthread_mutex_lock(&g_lock);
    int busy = 0;
    for (unsigned i = 0; i < kept_count && !busy; ++i)
        busy = rp_pass_reads(kept[i], handle, lo, hi);
    for (unsigned i = 0; i < in_flight_count && !busy; ++i)
        busy = rp_pass_reads(in_flight[i], handle, lo, hi);
    for (unsigned i = 0; i < held_count && !busy; ++i)
        busy = rp_pass_uses(held[i], handle);
    pthread_mutex_unlock(&g_lock);
    return busy;
}

void mfrp_wait_range(uint32_t handle, uint64_t lo, uint64_t hi) {
    if (!handle || (!in_flight_count && !held_count && !kept_count)) return;
    MF_WAIT_SCOPE(MF_WAIT_RP_RESOURCE);
    pthread_mutex_lock(&g_lock);
    rp_run_users_locked(handle, lo, hi, MFRP_RUN_CPU);
    for (unsigned i = in_flight_count; i; --i)
        if (rp_pass_reads(in_flight[i - 1], handle, lo, hi)) {
            while (i--)
                rp_retire_locked();
            break;
        }
    for (unsigned i = held_count; i; --i)
        if (rp_pass_uses(held[i - 1], handle)) {
            rp_finish_held_locked(i);
            break;
        }
    pthread_mutex_unlock(&g_lock);
}

static void rp_wait_submitted_locked(uint32_t handle) {
    rp_wait_handle_locked(handle);
    for (unsigned i = held_count; i; --i)
        if (rp_pass_uses(held[i - 1], handle)) {
            /* It and every older one go; the newer ones were looked at. The list is shorter now, so this
             * index and the ones below it may be past its end: passes that are freed. */
            rp_finish_held_locked(i);
            break;
        }
}

void mfrp_wait_resource(uint32_t handle) {
    if (!handle || (!in_flight_count && !held_count && !kept_count)) return;
    pthread_mutex_lock(&g_lock);
    rp_run_users_locked(handle, 0, UINT64_MAX, MFRP_RUN_CPU);
    rp_wait_submitted_locked(handle);
    pthread_mutex_unlock(&g_lock);
}

void mfrp_wait_cpu(uint32_t handle, int reads_stay) {
    if (!handle || (!in_flight_count && !held_count && !kept_count)) return;
    pthread_mutex_lock(&g_lock);
    for (unsigned i = 0; i < kept_count;) {
        struct mfrp_pass *ps = kept[i];
        const bool target = ps->rts[0].surf.bo->handle == handle; /* all it writes */
        bool copied = false, read = false;
        for (const struct rp_chunk *c = ps->wraps; c; c = c->next)
            for (uint32_t b = 0; b < c->used; ++b)
                if (c->bo[b].handle == handle) *(c->bo[b].copied ? &copied : &read) = true;
        if (target || (read && !reads_stay)) {
            (void)rp_run_kept_locked(i, MFRP_RUN_CPU, NULL);
            continue;
        }
        if (copied && ps->copy_receipt && g_kio_used) (void)mf_iokit_wait_seqno(g_kio_used, ps->copy_receipt);
        i++;
    }
    rp_wait_submitted_locked(handle);
    pthread_mutex_unlock(&g_lock);
}

void mfrp_wait_draw(uint32_t handle) {
    if (!handle || (!in_flight_count && !kept_count)) return;
    MF_WAIT_SCOPE(MF_WAIT_RP_RESOURCE);
    pthread_mutex_lock(&g_lock);
    rp_run_users_locked(handle, 0, UINT64_MAX, MFRP_RUN_CPU);
    rp_wait_handle_locked(handle);
    pthread_mutex_unlock(&g_lock);
}

int mfrp_resource_busy(uint32_t handle) {
    if (!handle || (!in_flight_count && !held_count && !kept_count)) return 0;
    pthread_mutex_lock(&g_lock);
    int busy = 0;
    for (unsigned i = 0; i < kept_count && !busy; ++i)
        busy = rp_pass_uses(kept[i], handle);
    for (unsigned i = 0; i < in_flight_count && !busy; ++i)
        busy = rp_pass_uses(in_flight[i], handle);
    for (unsigned i = 0; i < held_count && !busy; ++i)
        busy = rp_pass_uses(held[i], handle);
    pthread_mutex_unlock(&g_lock);
    return busy;
}

void mfrp_wait_queued_access(uint32_t handle, uint32_t sid, int presync) {
    if ((!handle && !sid) || (!in_flight_count && !kept_count)) return;
    MF_WAIT_SCOPE(MF_WAIT_RP_RESOURCE);
    pthread_mutex_lock(&g_lock);
    rp_run_all_kept_locked(MFRP_RUN_COMPUTE); /* the job this is for goes behind all of them */
    for (unsigned i = in_flight_count; i; --i) {
        const struct mfrp_pass *ps = in_flight[i - 1];
        bool need = false;
        for (const struct rp_chunk *c = ps->wraps; c && !need; c = c->next)
            for (uint32_t b = 0; b < c->used && !need; ++b) {
                const struct mf_bo *prior = &c->bo[b];
                if (!((handle && prior->handle == handle) || (sid && prior->surface_id == sid))) continue;
                /* the pass's post-job sync (mf_iokit_finish_cl) skips only no_sync BOs */
                need = presync || (ps->post_sync && !prior->no_sync);
            }
        if (need) {
            while (i--)
                rp_retire_locked();
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void mfrp_enqueue(struct mfrp_pass *pass, struct mfrp_ticket *ticket) {
    pass->ticket = ticket;
}

/* Submits any passmerge-kept passes belonging to ticket asynchronously without waiting for
 * completion, so Stage-2 async -commit can kick off GPU work before returning to the caller. */
void mfrp_flush_kept(struct mfrp_ticket *ticket) {
    if (!ticket || !__atomic_load_n(&ticket->kept, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g_lock);
    for (unsigned i = 0; i < kept_count;)
        if (kept[i]->ticket == ticket)
            (void)rp_run_kept_locked(i, MFRP_RUN_FINISH, NULL);
        else
            i++;
    pthread_mutex_unlock(&g_lock);
}

int mfrp_finish(struct mfrp_ticket *ticket) {
    /* 'kept' first: a pass that is submitted meanwhile counts as outstanding before it leaves it */
    if (__atomic_load_n(&ticket->kept, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&ticket->outstanding, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&ticket->held, __ATOMIC_ACQUIRE)) {
        MF_WAIT_SCOPE(MF_WAIT_RP_FINISH);
        pthread_mutex_lock(&g_lock);
        for (unsigned i = 0; i < kept_count;)
            if (kept[i]->ticket == ticket)
                (void)rp_run_kept_locked(i, MFRP_RUN_FINISH, NULL);
            else
                i++;
        while (in_flight_count && __atomic_load_n(&ticket->outstanding, __ATOMIC_RELAXED))
            rp_retire_locked();
        while (held_count && __atomic_load_n(&ticket->held, __ATOMIC_RELAXED))
            rp_finish_held_locked(1);
        pthread_mutex_unlock(&g_lock);
    }
    return !__atomic_load_n(&ticket->failed, __ATOMIC_ACQUIRE);
}

static enum mf_format rp_zs_format(uint32_t depth_fmt, uint32_t stencil_fmt) {
    if (depth_fmt == 250) return MF_FORMAT_D16;
    if (depth_fmt == 252 || depth_fmt == 260) return MF_FORMAT_D32F;
    (void)stencil_fmt;
    return MF_FORMAT_D24S8; /* Depth24Unorm_Stencil8, Stencil8 */
}

/* Depth32Float_Stencil8 has no packed V3D load/store format. Within
 * each driver-owned image the first half holds D32F rows and the second
 * holds UIF S8. Raster S8 loads can stall on a narrow final tile. Keep
 * both halves 64-byte aligned and fit a full UIF block row even at 1x1. */
uint32_t mfrp_zs_pitch(uint32_t width, uint32_t height) {
    if (!width || !height) return 0;
    const uint32_t size = mf_surface_uif_size_fmt(width, height, MF_FORMAT_S8);
    const uint32_t row = (size + height - 1) / height;
    return 2 * (((row > width * 4 ? row : width * 4) + 63) & ~63u);
}

/* Stencil8 is UIF S8 as well. Raster S8 stores stopped the render list
 * on the Pi (RCL timeouts in small passes), and Mesa never asks the TLB
 * for raster depth or stencil. The pitch is wide enough that 'height'
 * rows hold the padded UIF image. */
uint32_t mfrp_s8_pitch(uint32_t width, uint32_t height) {
    if (!width || !height) return 0;
    const uint32_t size = mf_surface_uif_size_fmt(width, height, MF_FORMAT_S8);
    const uint32_t row = (size + height - 1) / height;
    return ((row > width ? row : width) + 63) & ~63u;
}

void mfrp_s8_move(void *image, uint32_t width, uint32_t height, uint32_t x, uint32_t y, uint32_t w,
                  uint32_t h, void *rows, uint32_t pitch, int load) {
    struct mf_surface s;
    mf_surface_init_uif(&s, NULL, 0, width, height, MF_FORMAT_S8);
    const enum v3d_tiling_mode tiling =
        s.tiling == MF_TILING_UIF_XOR ? V3D_TILING_UIF_XOR : V3D_TILING_UIF_NO_XOR;
    const uint32_t padded = s.padded_height_ub * 2 * v3d_utile_height(1);
    const struct pipe_box box = {.x = x, .y = y, .width = w, .height = h, .depth = 1};
    if (load)
        v3d_load_tiled_image(rows, pitch, image, s.stride, tiling, 1, padded, &box);
    else
        v3d_store_tiled_image(image, s.stride, rows, pitch, tiling, 1, padded, &box);
}

void mfcs_bind_depth_plane(struct mfcs_texture *tex) {
    /* Each mip starts with D32F. Preserve its offset past all preceding
    * planes. Array slices need a separate image stride to skip stencil. A 4x
    * image is one plane of depth samples, then one of stencil, too (rp_zs_attachment). */
    if (tex->pixel_format != 260 || !tex->owned_bo ||
        (tex->kind != MFCS_TEX_2D && tex->kind != MFCS_TEX_2D_MS) || tex->layers > 1 ||
        tex->levels > MFCS_MAX_LEVELS)
        return;
    tex->pixel_format = 252;
    tex->pitch /= 2;
    for (unsigned l = 0; l < tex->levels; ++l)
        tex->level_pitch[l] /= 2;
}

int mfcs_bind_stencil_plane(struct mfcs_texture *tex) {
    const bool combined = tex->pixel_format == 260 || tex->pixel_format == 261;
    if ((!combined && tex->pixel_format != 253) || !tex->owned_bo ||
        (tex->kind != MFCS_TEX_2D && tex->kind != MFCS_TEX_2D_MS) || tex->layers > 1 ||
        tex->levels > MFCS_MAX_LEVELS)
        return 0;
    tex->pixel_format = 261;
    if (!combined) return 1;
    /* the second half of every level (rp_zs_attachment) */
    const uint32_t f = tex->kind == MFCS_TEX_2D_MS ? 2 : 1;
    tex->pitch /= 2;
    tex->offset += tex->pitch * tex->height * f;
    for (unsigned l = 0; l < tex->levels; ++l) {
        tex->level_pitch[l] /= 2;
        tex->level_offset[l] += tex->level_pitch[l] * (tex->height >> l ? tex->height >> l : 1);
    }
    return 1;
}

static bool rp_zs_attachment(struct mfrp_pass *ps, const struct mfrp_attachment *a, bool stencil, char *err,
                             size_t err_size) {
    if (!a->pixel_format || (a->load != 1 && !a->store)) return true;
    const char *name = stencil ? "stencil" : "depth";
    const bool combined = a->pixel_format == 260;
    const bool d16 = !stencil && a->pixel_format == 250;
    if (!combined && !d16 && a->pixel_format != (stencil ? 253 : 252)) {
        snprintf(err, err_size, "%s attachment format %u does not support load/store", name, a->pixel_format);
        return false;
    }
    const unsigned f = ps->samples == 4 ? 2 : 1;
    const uint32_t pitch = combined ? a->pitch / 2 : a->pitch;
    const uint64_t image = (uint64_t)a->pitch * a->height * f;
    const uint64_t end = a->offset + image + (uint64_t)(ps->layers - 1) * a->layer_stride;
    if (!a->handle || !a->va || a->width < ps->width || a->height < ps->height || a->offset % 16 ||
        pitch % 16 ||
        (combined && (a->pitch % 128 || a->offset % 64 || a->layer_stride % 64 ||
                      a->pitch < mfrp_zs_pitch(a->width * f, a->height * f))) ||
        (stencil && !combined &&
         (a->offset % 64 || a->layer_stride % 64 || a->pitch < mfrp_s8_pitch(a->width * f, a->height * f))) ||
        pitch < (uint64_t)f * a->width *
                    (d16                    ? 2
                     : combined || !stencil ? 4
                                            : 1) ||
        end > UINT32_MAX || end > (uint64_t)UINT32_MAX + 1 - a->va ||
        (ps->layers > 1 && (a->layer_stride % 16 || a->layer_stride < image))) {
        snprintf(err, err_size, "%s attachment has invalid GPU memory or layout", name);
        return false;
    }
    struct mf_bo *bo = rp_wrap_ex(ps, a->handle, a->va, (uint32_t)end, a->gpu_clean, a->no_post_sync, false);
    if (!bo) {
        snprintf(err, err_size, "out of memory");
        return false;
    }
    struct mf_zs_target *t = &ps->zs[stencil];
    if (stencil)
        mf_surface_init_uif(&t->surf, bo, a->offset + (combined ? image / 2 : 0), a->width * f, a->height * f,
                            MF_FORMAT_S8);
    else
        mf_surface_init_raster(&t->surf, bo, a->offset, a->width, a->height, pitch,
                               d16 ? MF_FORMAT_D16 : MF_FORMAT_D32F);
    t->load = a->load == 1;
    t->store = a->store != 0;
    t->layer_stride = a->layer_stride;
    return true;
}

static void rp_zs_invalidate(const struct mfrp_pass *ps) {
    for (unsigned i = 0; i < 2; ++i)
        if (ps->job.zs[i].store && !ps->zs_scratch[i] &&
            (!i || !ps->job.zs[0].store || ps->job.zs[0].surf.bo != ps->job.zs[i].surf.bo))
            shadow_cache_invalidate_locked(ps->job.zs[i].surf.bo->handle, 0);
}

/* indirect-list space a draw needs left over: its records, and at the job's end the generic
 * tile list of every layer (a layered pass: one per layer, under 256 bytes each) */
static uint32_t rp_indirect_room(const struct mfrp_pass *ps) {
    return 64 * 1024 + (ps->layers > 1 ? ps->layers * 256u : 0u);
}

static bool rp_merges(void) {
    return (__atomic_load_n(&g_rp_merge, __ATOMIC_RELAXED) & MFRP_MERGE_PASSES) && rp_ordered();
}

/* Start the pass's next V3D job. The first job applies the pass's load
 * actions; later ones continue from what the previous job stored. */
static bool rp_job_begin(struct mfrp_pass *ps) {
    struct mf_rt_target rts[MFRP_MAX_RTS];
    memcpy(rts, ps->rts, sizeof(rts));
    if (ps->njobs)
        for (uint32_t i = 0; i < ps->nrt; i++)
            if (rts[i].surf.bo) rts[i].load = MF_LOAD_LOAD;
    if (!mf_job_begin_targets_layers(&g_dev, &ps->job, ps->pool, rts, ps->nrt, ps->width, ps->height,
                                     ps->samples, ps->layers))
        return false;
    bool all_load = true;
    for (uint32_t i = 0; i < ps->nrt; i++)
        if (rts[i].surf.bo && rts[i].load != MF_LOAD_LOAD) all_load = false;
    ps->job.render_bbox_only = all_load;
    /* what each draw can touch, should the pass be resumed: two parts far apart must not make the
     * job load and store all that is between them */
    ps->job.tile_cover = rp_merges() && all_load;
    ps->job.bin_window = all_load && !ps->zs_on && ps->width >= 1280 && ps->height >= 720 &&
                         __atomic_load_n(&g_rp_bin_window, __ATOMIC_RELAXED);
    if (ps->zs_on)
        mf_job_set_zs_targets(&ps->job, ps->zs, ps->zs_fmt, ps->zs_clear_depth, ps->zs_clear_stencil);
    ps->count_emitted = ps->ncounters = 0;
    ps->njobs++;
    return !ps->job.failed;
}

/* Fill the shadow copies the job about to run samples (TFU, raster -> UIF). */
static int rp_copy_shadows(struct mfrp_pass *ps, char *err, size_t err_size) {
    for (; ps->nshadow_copied < ps->nshadow; ps->nshadow_copied++) {
        struct rp_shadow *sh = &ps->shadow[ps->nshadow_copied];
        if (!sh->needs_copy) continue;
        /* A queued copy runs after the queued jobs that write its source. The
         * job that samples it is submitted after it, and it keeps the shadow. */
        uint64_t *queued = rp_ordered() && sh->dst.bo->no_sync ? &ps->copy_receipt : NULL;
        if (!queued)
            rp_wait_storage_locked(sh->handle, sh->src.bo->offset, sh->src.bo->shared_read,
                                   sh->src.bo->surface_id, sh->src.bo->alias);
        const uint32_t dirty = sh->cache_ent ? shadow_dirty_for_view(sh->cache_ent, sh->levels) : 0;
        if (!tfu_fill_shadow_locked(&sh->src, &sh->dst, sh->levels, dirty ? dirty : UINT32_MAX,
                                    sh->level_offset, sh->level_pitch, &sh->mt, sh->width, sh->height,
                                    sh->mtl, queued, err, err_size))
            return 0;
        g_merge.copies++;
        sh->needs_copy = false;
        if (sh->cache_ent) {
            sh->cache_ent->dirty_levels &= ~dirty;
            sh->cache_ent->valid = true;
        }
    }
    return 1;
}

/* BOs the draw's texture copies would add to the current job: one per unit
 * whose texture has no copy in the job yet. */
static bool rp_shadow_current(const struct mfrp_pass *ps, uint32_t i, const struct mfcs_texture *bt) {
    return i >= ps->old_shadows || (bt->gen && ps->shadow[i].gen == bt->gen);
}

static uint32_t rp_new_shadow_bos(const struct mfrp_pass *ps, const struct mfrp_draw_state *st,
                                  const struct rp_variant *v) {
    uint32_t n = 0;
    for (uint32_t u = 0; u < v->nunits; u++) {
        const struct mfcs_texture *bt = &st->fs.textures[v->units[u].tex];
        bool have = false;
        for (uint32_t i = 0; i < ps->nshadow && !have; i++) {
            const struct rp_shadow *sh = &ps->shadow[i];
            have = sh->handle == bt->handle && sh->offset == bt->offset && sh->pitch == bt->pitch &&
                   sh->width == bt->width && sh->height == bt->height &&
                   sh->levels == (bt->levels > 1 ? bt->levels : 1) && rp_shadow_current(ps, i, bt);
        }
        n += !have;
    }
    return n;
}

int mfrp_pass_count(struct mfrp_pass *ps, uint32_t entry) {
    if (!ps) return 0;
    if (entry == MFRP_NOT_COUNTED) {
        ps->count_entry = 0;
        return 1;
    }
    if (entry >= ps->cap_counts) {
        const uint32_t cap = entry < 32 ? 64 : entry < (1u << 24) ? 2 * entry : 0;
        uint64_t *n = cap ? realloc(ps->counts, cap * sizeof(*n)) : NULL;
        if (!n) return 0;
        memset(n + ps->cap_counts, 0, (cap - ps->cap_counts) * sizeof(*n));
        ps->counts = n;
        ps->cap_counts = cap;
    }
    ps->count_entry = entry + 1;
    return 1;
}

void mfrp_pass_counts(struct mfrp_pass *ps, uint64_t *counts, uint32_t n) {
    if (!ps) return;
    ps->counts_out = counts;
    ps->ncounts_out = n;
}

/* Point the job's counting at the entry the next draw counts for. */
static bool rp_emit_count(struct mfrp_pass *ps) {
    if (ps->count_entry == ps->count_emitted) return true;
    const struct rp_count *c = NULL;
    for (uint32_t i = ps->ncounters; ps->count_entry && i && !c; --i)
        if (ps->counters[i - 1].entry == ps->count_entry - 1) c = &ps->counters[i - 1];
    if (ps->count_entry && !c) {
        const uint32_t groups = 4;
        if (ps->ncounters == ps->cap_counters) {
            const uint32_t cap = ps->cap_counters ? 2 * ps->cap_counters : 16;
            struct rp_count *n = realloc(ps->counters, cap * sizeof(*n));
            if (!n) return false;
            ps->counters = n;
            ps->cap_counters = cap;
        }
        if (!ps->count_bo || ps->count_used == groups * MF_COUNTERS_PER_GROUP) {
            uint32_t off;
            if (!rp_alloc(ps, (groups + 1) * MF_COUNTER_GROUP, &ps->count_bo, &off)) {
                ps->count_bo = NULL;
                return false;
            }
            ps->count_offset = (off + MF_COUNTER_GROUP - 1) & ~(MF_COUNTER_GROUP - 1);
            ps->count_used = 0;
        }
        const uint32_t k = ps->count_used++;
        ps->counters[ps->ncounters] =
            (struct rp_count){.entry = ps->count_entry - 1,
                              .bo = ps->count_bo,
                              .offset = ps->count_offset + k / MF_COUNTERS_PER_GROUP * MF_COUNTER_GROUP +
                                        k % MF_COUNTERS_PER_GROUP * 4};
        c = &ps->counters[ps->ncounters++];
    }
    mf_job_count_samples(&ps->job, c ? c->bo : NULL, c ? c->offset : 0);
    ps->count_emitted = ps->count_entry;
    return true;
}

/* The job is done and its memory synchronised for the CPU. */
static void rp_add_counts(struct mfrp_pass *ps) {
    for (uint32_t i = 0; i < ps->ncounters; i++) {
        const struct rp_count *c = &ps->counters[i];
        ps->counts[c->entry] += *(const volatile uint32_t *)((const uint8_t *)c->bo->map + c->offset);
    }
    ps->ncounters = 0;
}

void mfrp_track_output(struct mfrp_pass *ps, struct mfrp_output output) {
    ps->output = output;
    if (ps->nrt && ps->rts[0].surf.bo && ps->rts[0].surf.bo->handle == output.handle)
        ps->rts[0].surf.bo->surface_id = output.sid;
}

/* Can the compositor draw this pass in its own job? One job that loads and stores a single
 * half-float target, whose draws only read memory, with its completion tracked by a ticket. */
static bool rp_can_fold(const struct mfrp_pass *ps) {
    const struct mf_rt_target *rt = &ps->rts[0];
    const struct mf_bo *bo = rt->surf.bo;
    return g_fold.fold && ps->ticket && !ps->failed && !ps->writes_memory && !ps->ncounters &&
           ps->njobs == 1 && ps->nrt == 1 && ps->samples == 1 && ps->layers == 1 && !ps->zs_on && bo &&
           rt->store && !rt->resolve.bo && rt->load == MF_LOAD_LOAD && rt->surf.format == MF_FORMAT_RGBA16F &&
           ps->width >= 1280 && ps->height >= 720 && !ps->job.failed && ps->job.draw_count &&
           (!ps->output.mark ||
            (ps->output.sid && ps->output.sid == bo->surface_id && ps->output.handle == bo->handle));
}

#define RP_FOLD_USES 96
/* The client memory a pass uses, with the target only if a draw binds it too; RP_FOLD_USES + 1: too much. */
static unsigned rp_uses(const struct mfrp_pass *ps, struct mfws_use uses[RP_FOLD_USES]) {
    unsigned n = 0;
    for (const struct rp_chunk *c = ps->wraps; c; c = c->next)
        for (uint32_t b = 0; b < c->used; ++b) {
            if (&c->bo[b] == ps->rts[0].surf.bo && !ps->reads_target) continue;
            if (n == RP_FOLD_USES) return n + 1;
            uses[n++] = (struct mfws_use){c->bo[b].handle, c->bo[b].surface_id,
                                          !c->bo[b].no_sync || c->bo[b].binning};
        }
    return n;
}

/* Before the pass's texture copies: the compositor's queued draws the pass depends on run. */
static void rp_before_compositor(const struct mfrp_pass *ps, bool folds) {
    if (!g_fold.fold) return;
    struct mfws_use uses[RP_FOLD_USES], target = {0};
    const unsigned n = rp_uses(ps, uses);
    const struct mf_bo *bo = ps->rts[0].surf.bo;
    if (n > RP_FOLD_USES || !bo || ps->nrt != 1 || ps->zs_on || ps->writes_memory || ps->rts[0].resolve.bo) {
        g_fold.flush();
        return;
    }
    target = (struct mfws_use){bo->handle, bo->surface_id};
    g_fold.before(&target, uses, n, (folds ? MFWS_AIR_FOLDS : 0) | (rp_fold_ordered() ? MFWS_AIR_QUEUED : 0));
}

static bool rp_writes(const struct mfrp_pass *ps, const struct mf_bo *bo) {
    if (ps->compute) return bo->gpu_writes;
    if (ps->writes_memory || ps->zs_on) return true;
    for (uint32_t i = 0; i < ps->nrt; i++)
        if (bo == ps->rts[i].surf.bo || bo == ps->rts[i].resolve.bo) return true;
    return false;
}

/* A job that will be queued uses 'bo' ('written': it stores to it). The kernel keeps the order. The queued passes that
 * write the memory have to be done only if the CPU cleans it before the job, a vertex stage reads it, or
 * the CPU cleans it after them. */
static void rp_wait_queued_use_locked(const struct mf_bo *bo, bool written) {
    const bool done = !bo->no_sync || bo->binning;
    for (unsigned i = in_flight_count; i; --i) {
        const struct mfrp_pass *ps = in_flight[i - 1];
        for (const struct rp_chunk *c = ps->wraps; c; c = c->next)
            for (uint32_t b = 0; b < c->used; ++b) {
                const struct mf_bo *prior = &c->bo[b];
                if (!rp_same_memory(prior, bo)) continue;
                const bool cleaned = ps->post_sync && !prior->no_sync;
                if (!(rp_writes(ps, prior) ? done || cleaned : written && cleaned)) continue;
                MF_WAIT_SCOPE(MF_WAIT_RP_RESOURCE);
                while (i--)
                    rp_retire_locked();
                return;
            }
    }
}

/* ---- csasync: a compute job that is not waited for is kept like a queued pass ---- */
static void cs_wait_uses_locked(const struct mfcs_pipeline *p, const struct mfcs_bindings *b) {
    for (unsigned i = 0; i < MFCS_MAX_BUFFERS && in_flight_count; ++i) {
        const struct mfcs_buffer *u = &b->buffers[i];
        const struct mf_bo bo = {
            .handle = u->handle, .offset = u->va, .surface_id = u->surface_id, .alias = u->alias};
        if (u->handle && !u->bytes) rp_wait_queued_use_locked(&bo, p->buf_write_mask & (1u << i));
    }
    for (unsigned i = 0; i < MFCS_MAX_TEXTURES && in_flight_count; ++i) {
        const struct mfcs_texture *u = &b->textures[i];
        const struct mf_bo bo = {.handle = u->handle,
                                 .offset = u->va,
                                 .no_sync = u->gpu_clean != 0,
                                 .surface_id = u->surface_id,
                                 .alias = u->alias};
        if (u->handle) rp_wait_queued_use_locked(&bo, p->tex_write_mask & (1u << i));
    }
}

static struct mfrp_pass *cs_pass_new_locked(uint32_t unif_bytes, struct mf_bo **scratch,
                                            struct mf_bo **unif) {
    struct mfrp_pass *ps = calloc(1, sizeof(*ps));
    if (!ps) return NULL;
    ps->compute = true;
    struct mf_bo *mem[2];
    for (unsigned i = 0; i < 2; i++) {
        mem[i] = rp_bo_take_locked(i ? unif_bytes : SCRATCH_SIZE, true, i ? "csd_unif" : "mfcs_scratch");
        if (mem[i]) ps->arena[ps->narena++] = mem[i];
        if (!mem[i] || !mem[i]->map) {
            rp_pass_free_locked(ps);
            return NULL;
        }
    }
    *scratch = mem[0];
    *unif = mem[1];
    return ps;
}

/* The job is queued: 'ps' owns the memory it uses until it is retired, the texture copies included.
 * false: out of memory, and the job has run instead. */
static bool cs_pass_queued_locked(struct mfrp_pass *ps, const struct mfcs_pipeline *p,
                                  const struct mfcs_bindings *b, struct cs_shadow_ref *refs, uint32_t nrefs,
                                  uint64_t seq) {
    bool ok = nrefs <= RP_MAX_SHADOWS;
    const uint32_t used_tex = p->tex_read_mask | p->tex_write_mask;
    for (unsigned i = 0; i < MFCS_MAX_BUFFERS && ok; ++i) {
        const struct mfcs_buffer *u = &b->buffers[i];
        if (!(p->info.buffer_mask & (1u << i)) || !u->handle || (u->bytes && u->bytes_len)) continue;
        struct mf_bo *bo = rp_wrap_ex(ps, u->handle, u->va, ~0u, false, true, u->owned_bo);
        ok = bo != NULL;
        if (ok && u->surface_id) bo->surface_id = u->surface_id;
        if (ok) bo->alias = u->alias;
    }
    for (unsigned i = 0; i < MFCS_MAX_TEXTURES && ok; ++i) {
        const struct mfcs_texture *u = &b->textures[i];
        if (!(used_tex & (1u << i)) || !u->handle) continue; /* used by the job, and bound */
        const bool writes = p->tex_write_mask & (1u << i);
        struct mf_bo *bo = rp_wrap_ex(ps, u->handle, u->va, tex_byte_span(u), u->gpu_clean != 0, true,
                                      u->owned_bo && !writes);
        ok = bo != NULL;
        if (ok && u->surface_id) bo->surface_id = u->surface_id;
        if (ok) bo->alias = u->alias;
        if (ok && writes) bo->gpu_writes = true;
    }
    if (!ok) {
        if (!mf_iokit_wait_seqno(g_kio_used, seq)) g_cs_async_failed = true;
        return false;
    }
    for (uint32_t i = 0; i < nrefs; ++i) {
        struct rp_shadow *sh = &ps->shadow[ps->nshadow++];
        sh->cache_ent = refs[i].cache_ent;
        sh->dst = refs[i].dst;
        if (!sh->cache_ent) sh->dst.bo = refs[i].uncached_bo;
    }
    rp_room_locked();
    ps->receipt = seq;
    ps->ticket = b->ticket;
    rp_queued_locked(ps);
    return true;
}

/* The threadgroup memory of all dispatches is one allocation. The jobs run one after the other, but it must
 * not be replaced by a larger one under a queued job. */
static void cs_shared_grows_locked(uint32_t bytes) {
    if (g_dev.csd_shared_bo && bytes > g_dev.csd_shared_bo->size) rp_drain_queued_locked();
}

/* The pass's draws go into the compositor's open job, which runs later. */
static bool rp_fold_locked(struct mfrp_pass *ps) {
    struct mfws_use uses[RP_FOLD_USES];
    const unsigned n = rp_uses(ps, uses);
    if (n > RP_FOLD_USES) return false;
    /* passes that run as their own jobs and write or read the same memory */
    for (const struct rp_chunk *c = ps->wraps; c && in_flight_count; c = c->next)
        for (uint32_t b = 0; b < c->used; ++b)
            if (rp_fold_ordered())
                rp_wait_queued_use_locked(&c->bo[b], rp_writes(ps, &c->bo[b]));
            else
                rp_wait_storage_locked(c->bo[b].handle, c->bo[b].offset, c->bo[b].shared_read,
                                       c->bo[b].surface_id, c->bo[b].alias);
    if (held_count == RP_MAX_HELD) rp_finish_held_locked(1);
    ps->fold = g_fold.fold(&ps->job, uses, n);
    if (!ps->fold) {
        if (!rp_fold_ordered()) g_fold.flush();
        return false;
    }
    ps->job.store_bounds = mf_job_touched(&ps->job);
    rp_mark_store(ps, true);
    __atomic_add_fetch(&ps->ticket->held, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&ps->ticket->queued, 1u, __ATOMIC_RELAXED);
    held[held_count++] = ps;
    return true;
}

/* The buffers of the job that it cannot write: the CPU's cached lines of them are still right when it is done. A shader
 * that stores anywhere, by whatever way it got the address, may have reached all of them. Otherwise only targets are
 * written, and they are wrapped like every other use of client memory: one handle stands for all buffers of a heap
 * and all textures in a buffer, and each use of it must be a proven read of an allocation with no other handle. What
 * is not client memory stays as it is. */
static void rp_mark_reads(const struct mfrp_pass *ps, struct mf_submit_cl *sub) {
    sub->bo_reads_mask = 0;
    if (ps->writes_memory || !mf_iokit_cleans_reads()) return;
    for (uint32_t i = 0; i < sub->bo_handle_count && i < 64; i++) {
        bool found = false, reads = true;
        for (const struct rp_chunk *c = ps->wraps; c && reads; c = c->next)
            for (uint32_t b = 0; b < c->used; ++b)
                if (c->bo[b].handle == sub->bo_handles[i]) found = true, reads &= c->bo[b].shared_read;
        if (found && reads) sub->bo_reads_mask |= 1ull << i;
    }
}

/* The pass can submit intermediate jobs while recording a draw. Every store
 * needs to participate, even if the encoder is discarded before pass_end.
 * 'last': the pass ends with this job. Only that one can be queued: a queued pass is freed when its job is
 * done, and after a job between two draws the encoder goes on with it. */
static bool rp_submit_render(struct mfrp_pass *ps, struct mf_submit_cl *sub, bool last) {
    rp_mark_reads(ps, sub);
    // All client allocations are in wraps. Recheck here because another
    // encoder can submit between two draws. Job-private allocations remain
    // in the pool and are never handed out until the receipt is complete.
    // Ordered (rp_ordered), the kernel runs this job after the earlier ones and
    // does its cache maintenance in between (MALUM_JOB_CACHE_SYNC, which also
    // keeps its binning from overlapping the previous render). Only a job that
    // syncs from user space here, before it is queued, still waits.
    const bool ordered =
        rp_ordered() && !sub->prefer_userspace_sync && sub->bo_handle_count <= MALUM_JOB_BUFFERS;
    {
        MF_WAIT_SCOPE(MF_WAIT_RP_RESOURCE);
        for (const struct rp_chunk *c = ps->wraps; c && in_flight_count && !ordered; c = c->next)
            for (uint32_t b = 0; b < c->used; ++b)
                rp_wait_storage_locked(c->bo[b].handle, c->bo[b].offset, c->bo[b].shared_read,
                                       c->bo[b].surface_id, c->bo[b].alias);
    }
    /* The same two cases for jobs the compositor queued (rp_foreign_wait). */
    if (sub->bo_handle_count > MALUM_JOB_BUFFERS)
        rp_foreign_wait(NULL); /* runs as a v1 job */
    else if (sub->prefer_userspace_sync)
        rp_foreign_wait(sub);
    const struct mf_bo *target =
        ps->job.rt[0].resolve.bo ? ps->job.rt[0].resolve.bo : ps->job.rt[0].surf.bo;
    const bool tracked =
        !ps->output.mark || (target && ps->output.sid && ps->output.sid == target->surface_id &&
                             ps->output.handle == target->handle);
    const char *sync_3d_env = getenv("MALUM_SYNC_3D");
    const bool sync_3d = sync_3d_env && sync_3d_env[0] && sync_3d_env[0] != '0';
    const bool is_3d_or_msaa = ps->zs_on || ps->samples > 1 || ps->rts[0].resolve.bo != NULL;
    /* Stage 1 async 3D/MSAA: zs[0..1].surf.bo and rts[0].resolve.bo are already tracked
     * in ps->wraps (with exclusive write synchronization in rp_wait_storage_locked) and
     * retained until rp_retire_locked -> rp_pass_free_locked completes. */
    rp_mark_store(ps, true);
    if (last && ps->ticket && g_kio_used && g_kio_used->queued_compute && tracked && ps->nrt == 1 &&
        (!is_3d_or_msaa || !sync_3d) && ps->layers == 1 && ps->njobs == 1 && !ps->ncounters) {
        rp_room_locked();
        ps->receipt = mf_iokit_submit_cl_async(g_kio_used, sub, &ps->post_sync);
        if (!ps->receipt) {
            rp_mark_store(ps, false);
            return false;
        }
        ps->submitted = *sub;
        ps->copy_receipt = 0; /* the receipt retires after the copies */
        rp_queued_locked(ps);
#if MALUM_GRAPHICS_DIAGNOSTICS
        if (g_log) logf_("mfrp: submitted with %u pending renders", (unsigned)in_flight_count);
#endif
        return true;
    }
    bool ok = g_dev.ops->submit_cl(g_dev.backend, sub);
    if (ok) ps->copy_receipt = 0; /* the job ran after the copies */
    if (ok) rp_add_counts(ps);
    rp_mark_store(ps, ok);
    return ok;
}

void mfrp_pass_set_prepare_split(struct mfrp_pass *ps, void (*prepare)(void *), void *ctx) {
    ps->prepare_split = prepare;
    ps->prepare_ctx = ctx;
}

/* Preserve colour, depth and stencil across jobs in the same pass.
 * Called with g_lock held, before the next draw makes its texture copies. */
static int rp_split(struct mfrp_pass *ps, enum mf_rp_end reason, char *err, size_t err_size) {
    if (ps->zs_on) {
        struct mf_zs_target intermediate[2] = {0};
        for (unsigned i = 0; i < 2; ++i) {
            if (!(i ? ps->has_stencil : ps->has_depth)) continue;
            /* Packed D24S8 scratch already carries both aspects. */
            if (i && ps->has_depth && ps->zs_fmt == MF_FORMAT_D24S8) continue;
            struct mf_zs_target *t = &ps->zs[i];
            if (!t->surf.bo) {
                const unsigned f = ps->samples == 4 ? 2 : 1;
                const enum mf_format fmt = i ? MF_FORMAT_S8 : ps->zs_fmt;
                const uint32_t size =
                    (mf_surface_uif_size_fmt(f * ps->width, f * ps->height, fmt) + 4095u) & ~4095u;
                if (!size || ps->layers > UINT32_MAX / size ||
                    !(ps->zs_scratch[i] = rp_bo_take_locked(size * ps->layers, false, "mfrp_zs"))) {
                    snprintf(err, err_size, "out of GPU memory for depth/stencil between jobs (%ux%u)",
                             ps->width, ps->height);
                    return 0;
                }
                t->layer_stride = ps->layers > 1 ? size : 0;
                mf_surface_init_uif(&t->surf, ps->zs_scratch[i], 0, f * ps->width, f * ps->height, fmt);
            }
            intermediate[i] = *t;
            intermediate[i].store = true;
            t->load = true;
        }
        mf_job_set_zs_targets(&ps->job, intermediate, ps->zs_fmt, ps->zs_clear_depth, ps->zs_clear_stencil);
    }
    /* the samples go on to the next job; the resolve is the last job's */
    for (uint32_t i = 0; i < ps->job.nrt; i++) {
        if (ps->job.rt[i].surf.bo) ps->job.rt[i].store = true;
        memset(&ps->job.rt[i].resolve, 0, sizeof(ps->job.rt[i].resolve));
    }
    struct mf_submit_cl sub;
    const uint32_t draws = ps->job.draw_count, bos = ps->job.bo_count;
    /* A capacity split can execute inside mfrp_draw, before endEncoding.
    * A texture's source may itself be a mirror, so prepare before TFU. */
    if (ps->prepare_split) {
        /* A split can upload host mirrors before the usual end-of-pass
       * dependency check. This callback runs with the backend locked. */
        rp_drain_locked();
        ps->prepare_split(ps->prepare_ctx);
    }
    if (g_fold.fold) g_fold.flush();
    rp_run_all_kept_locked(MFRP_RUN_SPLIT);
    if (!rp_copy_shadows(ps, err, err_size)) return 0;
    if (!ps->part && rp_merges()) ps->job.tile_cover = false;
    const uint64_t t0 = mf_perf_now_ns();
    if (ps->job.failed || !mf_job_end(&ps->job, &sub)) {
        snprintf(err, err_size, "render job encoding failed (%u BOs)", bos);
        return 0;
    }
    if (!rp_submit_render(ps, &sub, false)) {
        char why[300];
        snprintf(err, err_size, "render job submit failed (kr 0x%x%s)", rp_last_kr(),
                 rp_wait_why(why, sizeof(why)));
        return 0;
    }
    mf_perf_record_mfrp(mf_perf_now_ns() - t0, &ps->job, reason, 0);
    if (mf_perf_tracing() && g_kio_used)
        mf_perf_trace("X%u/d%u/s%u,%u:%u/%u", (unsigned)reason, draws, ps->job.perf_st_emit,
                      ps->job.perf_st_grid, g_kio_used->census_us, g_kio_used->census_bin_us);
    ps->gpu_us += rp_last_job_us();
    ps->draws_done += draws;
    /* Invalidate cached shadows of any colour target this job wrote: a split job stores every
    * target, whatever the pass's own store action (before, only targets the pass stores at
    * its end, so a texture copy of a DontCare target made before a barrier stayed in use) */
    for (uint32_t i = 0; i < ps->nrt; i++)
        if (ps->rts[i].surf.bo)
            shadow_cache_invalidate_locked(ps->rts[i].surf.bo->handle, rp_target_sid(ps, ps->rts[i].surf.bo));
    rp_zs_invalidate(ps);
    /* the job has finished (submissions are synchronous): release shadow pins / uncached BOs */
    rp_release_shadows_locked(ps);
    logf_("mfrp: pass %ux%u split: job %u ran %u draws, %u BOs", ps->width, ps->height, ps->njobs, draws,
          bos);
    ps->param_ubo_dirty = true;
    ps->last_param_ubo_bo = NULL;
    memset(ps->setbytes_cache, 0, sizeof(ps->setbytes_cache));
    mf_job_destroy(&ps->job);
    if (!rp_job_begin(ps)) {
        snprintf(err, err_size, "render job set-up failed (%ux%u, %u targets)", ps->width, ps->height,
                 ps->nrt);
        return 0;
    }
    return 1;
}

struct mfrp_pass *mfrp_pass_begin(const struct mfrp_pass_desc *d, char *err, size_t err_size) {
    err[0] = 0;
    if (!g_ok) {
        snprintf(err, err_size, "GPU back end not initialised");
        return NULL;
    }
    if (d->samples > 1 && d->samples != 4) {
        snprintf(err, err_size, "attachments with %u samples: V3D's tile buffer holds 1 or 4", d->samples);
        return NULL;
    }
    const uint32_t samples = d->samples == 4 ? 4 : 1, sf = samples == 4 ? 2 : 1;
    const uint32_t layers = d->layers > 1 ? d->layers : 1;
    if (layers > MF_MAX_LAYERS || (layers > 1 && samples != 1)) {
        snprintf(err, err_size,
                 layers > MF_MAX_LAYERS ? "%u layers: V3D's binner takes at most %u"
                                        : "%u layers of multisampled attachments (no 2D multisample "
                                          "array textures)",
                 layers, MF_MAX_LAYERS);
        return NULL;
    }
    struct mfrp_pass *ps = calloc(1, sizeof(*ps));
    if (!ps) {
        snprintf(err, err_size, "out of memory");
        return NULL;
    }
    ps->samples = samples;
    ps->layers = layers;
    struct mf_rt_target rts[MFRP_MAX_RTS];
    memset(rts, 0, sizeof(rts));
    uint32_t nrt = 0;
    pthread_mutex_lock(&g_lock);
    if (in_flight_count == RP_MAX_POOLS - 1) {
        MF_WAIT_SCOPE(MF_WAIT_RP_POOL);
        rp_retire_locked();
    }
    for (unsigned i = 0; i < MFRP_MAX_RTS; i++) {
        const struct mfrp_attachment *a = &d->color[i];
        if (!a->pixel_format) continue;
        bool ok;
        const enum mf_format f = rp_rt_format(a->pixel_format, &ok);
        if (f == MF_FORMAT_BGR10_XR && (i || samples != 1)) {
            snprintf(err, err_size, "BGR10_XR requires single-sample colour 0");
            goto fail;
        }
        if (!ok || !a->handle || !a->va) {
            snprintf(err, err_size,
                     ok ? "colour attachment %u has no GPU memory"
                        : "colour attachment %u: pixel format %u is not supported",
                     i, a->pixel_format);
            goto fail;
        }
        const uint32_t cpp = mf_format_cpp(f);
        if (a->pitch % 16 || a->offset % 16 || a->pitch < sf * a->width * cpp) {
            snprintf(err, err_size,
                     "colour attachment %u is misaligned for the tile buffer (offset %u, pitch %u)", i,
                     a->offset, a->pitch);
            goto fail;
        }
        if (layers > 1 && (a->layer_stride % 16 || a->layer_stride < a->pitch * a->height)) {
            snprintf(err, err_size,
                     "colour attachment %u: slices %u bytes apart, misaligned for the tile buffer", i,
                     a->layer_stride);
            goto fail;
        }
        /* 4x: the samples, twice as many rows of twice the pixels (struct mf_rt_target) */
        struct mf_bo *bo =
            rp_wrap_ex(ps, a->handle, a->va,
                       a->pitch * a->height * sf + (layers - 1) * (layers > 1 ? a->layer_stride : 0),
                       a->gpu_clean != 0, a->no_post_sync != 0, false);
        if (!bo) {
            snprintf(err, err_size, "out of memory");
            goto fail;
        }
        bo->alias = a->alias;
        mf_surface_init_raster(&rts[i].surf, bo, a->offset, a->width, a->height, a->pitch, f);
        rts[i].layer_stride = layers > 1 ? a->layer_stride : 0;
        if (a->resolve_handle) {
            if (samples != 4) {
                snprintf(err, err_size,
                         "colour attachment %u: a resolve texture for a single-sampled attachment", i);
                goto fail;
            }
            if (!mf_format_tlb_resolvable(f)) {
                snprintf(err, err_size,
                         "colour attachment %u: pixel format %u cannot be resolved (V3D's tile buffer "
                         "averages 8-bit and 16-bit float formats only)",
                         i, a->pixel_format);
                goto fail;
            }
            if (!a->resolve_va || a->resolve_pitch % 16 || a->resolve_offset % 16 ||
                a->resolve_pitch < a->width * cpp) {
                snprintf(err, err_size,
                         "colour attachment %u: resolve texture misaligned for the tile buffer (offset %u, "
                         "pitch %u)",
                         i, a->resolve_offset, a->resolve_pitch);
                goto fail;
            }
            struct mf_bo *rbo = rp_wrap_ex(ps, a->resolve_handle, a->resolve_va, a->resolve_pitch * a->height,
                                           a->resolve_gpu_clean != 0, a->resolve_no_post_sync != 0, false);
            if (!rbo) {
                snprintf(err, err_size, "out of memory");
                goto fail;
            }
            rbo->alias = a->resolve_alias;
            mf_surface_init_raster(&ps->resolve_surf[i], rbo, a->resolve_offset, a->width, a->height,
                                   a->resolve_pitch, f);
            if (a->resolve) rts[i].resolve = ps->resolve_surf[i];
        } else if (a->resolve) {
            snprintf(err, err_size, "colour attachment %u: multisample resolve without a resolve texture", i);
            goto fail;
        }
        rts[i].load = a->load == 1 ? MF_LOAD_LOAD : a->load == 2 ? MF_LOAD_CLEAR : MF_LOAD_DONT_CARE;
        rts[i].store = a->store != 0;
        for (int c = 0; c < 4; c++)
            rts[i].clear[c] = a->clear[c];
        nrt = i + 1;
    }
    ps->width = d->width;
    ps->height = d->height;
    ps->pool = rp_pool_get(rp_compact(d, nrt));
    while (!ps->pool && (in_flight_count || held_count || kept_count)) {
        if (in_flight_count)
            rp_retire_locked();
        else if (kept_count)
            (void)rp_run_kept_locked(0, MFRP_RUN_FULL, NULL);
        else
            rp_finish_held_locked(1);
        ps->pool = rp_pool_get(rp_compact(d, nrt));
    }
    if (!ps->pool) {
        snprintf(err, err_size, "too many render passes in flight");
        goto fail;
    }
    memcpy(ps->rts, rts, sizeof(rts));
    ps->nrt = nrt;
    ps->has_depth = d->depth.pixel_format && d->depth.pixel_format != 253;
    ps->has_stencil = d->stencil.pixel_format != 0;
    if (d->depth.pixel_format || d->stencil.pixel_format) {
        ps->zs_on = true;
        ps->zs_fmt = rp_zs_format(d->depth.pixel_format, d->stencil.pixel_format);
        ps->zs_clear_depth = d->depth.pixel_format ? (float)d->depth.clear[0] : 1.0f;
        ps->zs_clear_stencil = d->stencil.pixel_format ? (uint8_t)d->stencil.clear[1] : 0;
        if (!rp_zs_attachment(ps, &d->depth, false, err, err_size) ||
            !rp_zs_attachment(ps, &d->stencil, true, err, err_size))
            goto fail;
    }
    if (!rp_job_begin(ps)) {
        snprintf(err, err_size, "render job set-up failed (%ux%u, %u targets)", d->width, d->height, nrt);
        goto fail;
    }
    /* which memory each pass renders to: the draws' "unit" lines name the textures they read */
    for (unsigned i = 0; g_log && i < nrt; i++) {
        const struct mfrp_attachment *a = &d->color[i];
        if (a->pixel_format)
            logf_(
                "mfrp: pass begins %ux%u: colour %u fmt %u %ux%u pitch %u off %u handle %u va 0x%x, load %u "
                "store %u",
                d->width, d->height, i, a->pixel_format, a->width, a->height, a->pitch, a->offset, a->handle,
                a->va, a->load, a->store);
    }
    pthread_mutex_unlock(&g_lock);
    return ps;

fail:
    rp_pass_free_locked(ps);
    pthread_mutex_unlock(&g_lock);
    logf_("mfrp: pass refused: %s", err);
    return NULL;
}

void mfrp_pass_abort(struct mfrp_pass *ps) {
    if (!ps) return;
    pthread_mutex_lock(&g_lock);
    if (ps->part && ps->njobs == 1) {
        /* The parts before were complete. The draws since are part of the job by now: they run
         * as well, from the buffers they were recorded with. */
        char err[200];
        struct mf_submit_cl sub;
        rp_drain_locked();
        if (ps->prepare_split) ps->prepare_split(ps->prepare_ctx);
        shadow_cache_invalidate_locked(ps->rts[0].surf.bo->handle, rp_target_sid(ps, ps->rts[0].surf.bo));
        if (!rp_copy_shadows(ps, err, sizeof(err)) || ps->job.failed || !mf_job_end(&ps->job, &sub) ||
            !rp_submit_render(ps, &sub, true)) {
            if (ps->ticket) __atomic_store_n(&ps->ticket->failed, 1, __ATOMIC_RELEASE);
        } else if (ps->receipt) {
            ps = NULL; /* queued */
        }
    }
    if (ps) rp_pass_free_locked(ps);
    pthread_mutex_unlock(&g_lock);
}

static int rp_stage_key(const struct mfrp_pipeline *p, const struct rp_stage *st,
                        const struct mfrp_stage_bindings *b, uint8_t *tex_key, uint32_t *swz_key,
                        struct sampler_key *smp_key, const char *what, char *err, size_t err_size) {
    for (unsigned t = 0; t < MFCS_MAX_TEXTURES; t++) {
        if (!(st->tex_mask & (1u << t))) continue;
        const struct mfcs_texture *bt = &b->textures[t];
        if (!bt->handle) continue; /* reads as zero (see unbound_zero) */
        const struct fmt_desc *f = fmt_lookup(bt->pixel_format);
        if (!f) {
            snprintf(err, err_size, "%s: %s texture %u pixel format %u is not supported", p->name, what, t,
                     bt->pixel_format);
            return 0;
        }
        const uint32_t align = f->bpp > 4 ? 8 : fmt_is_subsampled(f) ? 4 : f->bpp;
        if (bt->offset % align || bt->pitch % align) {
            snprintf(err, err_size, "%s: %s texture %u is misaligned", p->name, what, t);
            return 0;
        }
        const char *want = NULL;
        if (!tex_kind_ok(st->info.texture_dim[t], bt->kind, &want)) {
            snprintf(err, err_size, "%s: %s texture %u is a %s texture, the function takes a %s texture",
                     p->name, what, t, tex_kind_name(bt->kind), want);
            return 0;
        }
        tex_key[t] = (uint8_t)(f - k_formats + 1);
        swz_key[t] = swz_norm(bt->swizzle);
        if (swz_key[t] == 0xffffffffu) {
            snprintf(err, err_size, "%s: %s texture %u swizzle %08x is not a MTLTextureSwizzleChannels",
                     p->name, what, t, bt->swizzle);
            return 0;
        }
    }
    for (unsigned s = 0; s < MFCS_MAX_SAMPLERS; s++) {
        if (!(st->smp_mask & (1u << s))) continue;
        const struct mfcs_sampler *bs = &b->samplers[s];
        struct sampler_key *k = &smp_key[s];
        k->used = 1;
        k->normalized = 1;
        if (!bs->valid) continue; /* undefined in Metal: nearest, clamp to edge, normalised */
        k->normalized = 1;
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
    for (unsigned i = 0; i < st->info.inline_sampler_count && i < MF_AIR_MAX_INLINE_SAMPLERS; i++)
        decode_inline_sampler(st->info.inline_sampler_bits[i], &smp_key[MFCS_MAX_SAMPLERS + i]);
    return 1;
}
