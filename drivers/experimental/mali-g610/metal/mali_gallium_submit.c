/* SPDX-License-Identifier: MIT */
/* What surrounds a job on the Mali-G610: the memory it uses, cache maintenance and IOSurface tracking,
 * and a new group after lost work.
 */
#include "mali_gallium_queue.h"
#include <os/log.h>

#include <string.h>

#include "rk3588_mali_uapi.h"
#include "xf86drm.h"

/* ---- Non-Coherent Cache Maintenance & Cross-Process IOSurface Tracking ---- */

static void add_unique_u32(struct mali_sync_set *s, uint32_t *arr, unsigned *cnt, unsigned cap,
                           uint32_t val) {
    if (!val) return;
    for (unsigned i = 0; i < *cnt; ++i)
        if (arr[i] == val) return;
    if (*cnt == cap)
        s->overflow = true;
    else
        arr[(*cnt)++] = val;
}

void mali_sync_add_clean(struct mali_sync_set *s, uint32_t handle, uint8_t gpu_clean) {
    if (!gpu_clean && handle >= MALUM_MALI_BO_HANDLE_BASE)
        add_unique_u32(s, s->pre_clean_bo, &s->pre_clean_count, MALI_MAX_TRACKED_BOS, handle);
}

void mali_sync_add_inv(struct mali_sync_set *s, uint32_t handle, uint8_t no_post_sync) {
    if (!no_post_sync && handle >= MALUM_MALI_BO_HANDLE_BASE)
        add_unique_u32(s, s->post_inv_bo, &s->post_inv_count, MALI_MAX_TRACKED_BOS, handle);
}

void mali_sync_add_wait_sid(struct mali_sync_set *s, uint32_t sid) {
    /* The kernel wait includes our own active writes. */
    for (unsigned i = 0; i < s->write_sid_done; ++i)
        if (s->write_sids[i] == sid) return;
    add_unique_u32(s, s->wait_sids, &s->wait_sid_count, MALI_MAX_TRACKED_SURFS, sid);
}

bool mali_sync_writes_sid(const struct mali_sync_set *s, uint32_t sid) {
    if (!sid) return false;
    for (unsigned i = 0; i < s->write_sid_count; ++i)
        if (s->write_sids[i] == sid) return true;
    return false;
}

void mali_sync_add_write_sid(struct mali_sync_set *s, uint32_t sid) {
    mali_sync_add_wait_sid(s, sid);
    add_unique_u32(s, s->write_sids, &s->write_sid_count, MALI_MAX_TRACKED_SURFS, sid);
}

void mali_sync_copy(struct mali_sync_set *dst, const struct mali_sync_set *src) {
    memcpy(dst, src, offsetof(struct mali_sync_set, uses));
    memcpy(dst->uses, src->uses, src->use_count * sizeof(src->uses[0]));
    memcpy(dst->pre_clean_bo, src->pre_clean_bo, src->pre_clean_count * sizeof(src->pre_clean_bo[0]));
    memcpy(dst->post_inv_bo, src->post_inv_bo, src->post_inv_count * sizeof(src->post_inv_bo[0]));
    memcpy(dst->wait_sids, src->wait_sids, src->wait_sid_count * sizeof(src->wait_sids[0]));
    memcpy(dst->write_sids, src->write_sids, src->write_sid_count * sizeof(src->write_sids[0]));
}

static void add_use(struct mali_sync_set *s, uint32_t handle, uint32_t sid, uint32_t flags) {
    if (!handle) return;
    for (unsigned i = 0; i < s->use_count; ++i) {
        if (s->uses[i].handle != handle) continue;
        s->uses[i].flags |= flags;
        if (!s->uses[i].sid) s->uses[i].sid = sid;
        return;
    }
    if (s->use_count == MALI_MAX_TRACKED_BOS)
        s->uses_all = true;
    else
        s->uses[s->use_count++] = (struct mali_bo_use){.handle = handle, .sid = sid, .flags = flags};
}

void mali_sync_note_range(struct mali_sync_set *s, uint32_t handle, uint64_t lo, uint64_t hi) {
    add_use(s, handle, 0u, 0u);
    for (unsigned i = 0; i < s->use_count; ++i) {
        struct mali_bo_use *u = &s->uses[i];
        if (u->handle != handle) continue;
        const bool first = u->lo >= u->hi;
        u->noted = true;
        if (lo < hi) {
            u->lo = first || lo < u->lo ? lo : u->lo;
            u->hi = first || hi > u->hi ? hi : u->hi;
        }
        return;
    }
}

void mali_sync_add_buffer(struct mali_sync_set *s, const struct mfcs_buffer *b, bool written) {
    if (!b->handle || (b->bytes && b->bytes_len)) return;
    const uint32_t sid = b->surface_id ? b->surface_id : b->alias;
    mali_sync_add_clean(s, b->handle, 0u);
    mali_sync_add_wait_sid(s, sid);
    if (written) {
        mali_sync_add_inv(s, b->handle, 0u);
        mali_sync_add_write_sid(s, sid);
        s->cpu_result = true; /* the plug-in copies mirrors back as soon as the call returns */
    }
    add_use(s, b->handle, sid,
            MALI_USE_CLEANS | MALI_USE_CPU | (written ? MALI_USE_WRITES | MALI_USE_OWES_INV : 0u));
}

/* The copy and what it is filled from. No buffer is larger than this, so the sum of a few can't wrap around. */
static void add_staged(struct mali_sync_set *s, uint64_t bytes) {
    if (bytes > MALUM_MALI_MAX_BO_BYTES)
        s->overflow = true;
    else
        s->staged_bytes += 2u * bytes;
}

void mali_sync_add_texture(struct mali_sync_set *s, const struct mfcs_texture *mt, bool written) {
    if (!mt->handle) return;
    const uint32_t sid = mt->surface_id ? mt->surface_id : mt->alias;
    uint64_t bytes = 0u;
    const bool staged = mali_texture_staged(mt, &bytes);
    mali_sync_add_clean(s, mt->handle, mt->gpu_clean);
    if (written) {
        mali_sync_add_inv(s, mt->handle, mt->no_post_sync);
        mali_sync_add_write_sid(s, sid);
    } else {
        mali_sync_add_wait_sid(s, sid);
    }
    if (staged) {
        add_staged(s, bytes);
        s->cpu_result |= written;
    }
    add_use(s, mt->handle, sid,
            (mt->gpu_clean ? 0u : MALI_USE_CLEANS) | (staged ? MALI_USE_CPU : 0u) |
                (written ? MALI_USE_WRITES | (mt->no_post_sync ? 0u : MALI_USE_OWES_INV) : 0u));
}

void mali_sync_add_attachment(struct mali_sync_set *s, const struct mfrp_attachment *att, uint32_t layers,
                              bool load, bool store, bool no_post_sync) {
    if (!att->handle) return;
    uint64_t bytes = 0u;
    const bool staged = mali_attachment_staged(att, layers, &bytes);
    mali_sync_add_write_sid(s, att->alias);
    mali_sync_add_clean(s, att->handle, att->gpu_clean);
    if (store) mali_sync_add_inv(s, att->handle, no_post_sync);
    if (staged) {
        add_staged(s, bytes);
        s->cpu_result |= store;
    }
    add_use(s, att->handle, att->alias,
            MALI_USE_WRITES | (att->gpu_clean ? 0u : MALI_USE_CLEANS) | (staged && load ? MALI_USE_CPU : 0u) |
                (store && !no_post_sync ? MALI_USE_OWES_INV : 0u));
}

void mali_sync_add_stage(struct mali_sync_set *s, const struct mali_air_binding_map *map,
                         const struct mfcs_buffer *buffers, const struct mfcs_texture *textures) {
    for (unsigned u = 0u; u < map->ubo_count; ++u)
        if (map->ubo_metal_slot[u] < MFCS_MAX_BUFFERS)
            mali_sync_add_buffer(s, &buffers[map->ubo_metal_slot[u]], false);
    for (unsigned b = 0u; b < map->ssbo_count; ++b)
        if (map->ssbo_metal_slot[b] < MFCS_MAX_BUFFERS)
            mali_sync_add_buffer(s, &buffers[map->ssbo_metal_slot[b]],
                                 (map->ssbo_write_mask & (1u << b)) != 0u);
    for (unsigned t = 0u; t < MFCS_MAX_TEXTURES; ++t) {
        if (map->texture_mask & (1u << t)) mali_sync_add_texture(s, &textures[t], false);
        if (map->image_mask & (1u << t)) mali_sync_add_texture(s, &textures[t], true);
    }
}

/* A job that says which bytes it reads doesn't care about the others. */
static bool clean_read_bytes(struct mali_ctx *ctx, const struct mali_sync_set *s, uint32_t handle) {
    uint64_t lo = 0u, bytes = 0u; /* all of it */
    for (unsigned i = 0u; i < s->use_count; ++i) {
        const struct mali_bo_use *u = &s->uses[i];
        if (u->handle != handle || !u->noted || (u->flags & MALI_USE_WRITES)) continue;
        if (u->lo >= u->hi) return true;
        lo = u->lo;
        bytes = u->hi - u->lo;
    }
    ctx->sync_calls++;
    return malum_drm_bo_sync(handle, lo, bytes, MALUM_MALI_SYNC_CLEAN_FOR_GPU) == 0;
}

bool mali_sync_wait_surfaces(const uint32_t *sids, unsigned count, unsigned timeout_us) {
    const uint64_t deadline = mali_now_us() + timeout_us;
    for (unsigned i = 0u, n; i < count; i += n) {
        n = MIN2(count - i, (unsigned)MALUM_MALI_MAX_WAIT_SURFACES);
        /* Late groups are still asked: they may be free. */
        const uint64_t now = mali_now_us();
        if (malum_drm_surfaces_wait(sids + i, n, now < deadline ? (unsigned)(deadline - now) : 1u))
            return false;
    }
    return true;
}

bool mali_sync_pre_submit(struct mali_ctx *ctx, struct mali_sync_set *s) {
    if (s->overflow) return false;
    const uint64_t t0 = mali_now_us();
    if (s->wait_sid_count > s->wait_sid_done) {
        if (!mali_sync_wait_surfaces(s->wait_sids + s->wait_sid_done, s->wait_sid_count - s->wait_sid_done,
                                     MALI_SURFACE_WAIT_US))
            return false;
        s->wait_sid_done = s->wait_sid_count;
    }
    while (s->write_sid_done < s->write_sid_count) {
        if (malum_drm_surface_writing(s->write_sids[s->write_sid_done], 1)) return false;
        ++s->write_sid_done;
    }
    while (s->pre_clean_done < s->pre_clean_count) {
        if (!clean_read_bytes(ctx, s, s->pre_clean_bo[s->pre_clean_done])) return false;
        ++s->pre_clean_done;
    }
    ctx->sync_us += mali_now_us() - t0;
    return true;
}

bool mali_sync_post_finish(struct mali_ctx *ctx, struct mali_sync_set *s) {
    /* Leave writers pinned until client teardown if the kernel itself never answered. */
    if (ctx->undrained) return false;
    const uint64_t t0 = mali_now_us();
    bool ok = true;
    for (unsigned i = 0; i < s->post_inv_count; ++i) {
        if (malum_drm_bo_sync(s->post_inv_bo[i], 0u, 0u, MALUM_MALI_SYNC_INV_FOR_CPU)) ok = false;
        ctx->sync_calls++;
    }
    /* Do not wake a reader before the CPU mapping is coherent. Balance partial BEGINs too. */
    while (s->write_sid_done)
        if (malum_drm_surface_writing(s->write_sids[--s->write_sid_done], 0)) ok = false;
    ctx->sync_us += mali_now_us() - t0;
    return ok;
}

/* pan_context.h. Replaces the CSF group and the tiler heap, and keeps every other object. */
struct panfrost_context;
void panfrost_context_reinit(struct panfrost_context *ctx);

/* The lost work stays lost. Only later work gets a group again. */
bool mali_recover_locked(struct mali_ctx *ctx) {
    /* A stream the kernel still runs may use the old group's memory, so that context stays failed. */
    if (ctx->undrained) {
        ctx->failed = true;
        return false;
    }
    panfrost_context_reinit((struct panfrost_context *)ctx->pipe); /* its first member is the pipe_context */
    const bool ok = malum_drm_clear_loss() == 0;
    os_log(OS_LOG_DEFAULT, "[malum:mali] GPU work lost, new group %{public}s", ok ? "ready" : "failed");
    if (!ok) ctx->failed = true;
    return ok;
}

/* Merge into a scratch copy. Different views of the same storage can have distinct Gallium
 * resources, so dependencies must be ordered even when Mesa cannot see the alias. */
bool mali_sync_merge(struct mali_sync_set *dst, const struct mali_sync_set *src, bool *barrier) {
    // Read-only uploads run during replay. MALI_USE_CPU below splits on a prior writer.
    dst->staged_bytes += src->staged_bytes;
    for (unsigned i = 0; i < src->use_count; ++i) {
        const struct mali_bo_use *u = &src->uses[i];
        // An output can be registered independently of its imported BO.
        if (mali_sync_writes_sid(dst, u->sid)) {
            if (u->flags & MALI_USE_CPU) return false;
            *barrier = true;
        }
        for (unsigned j = 0; j < dst->use_count; ++j) {
            struct mali_bo_use *p = &dst->uses[j];
            if (p->handle != u->handle && !(u->sid && u->sid == p->sid)) continue;
            if (p->handle == u->handle && p->sid && u->sid && p->sid != u->sid) return false;
            if ((p->flags & MALI_USE_WRITES) && (u->flags & MALI_USE_CPU)) return false;
            if ((p->flags | u->flags) & MALI_USE_WRITES) *barrier = true;
            if (p->handle != u->handle) continue;
            if (!p->noted || !u->noted)
                p->noted = false;
            else
                mali_sync_note_range(dst, u->handle, u->lo, u->hi);
        }
        unsigned before = dst->use_count;
        add_use(dst, u->handle, u->sid, u->flags);
        if (dst->uses_all) return false;
        if (dst->use_count != before) dst->uses[before] = *u;
    }
    for (unsigned i = 0; i < src->pre_clean_count; ++i)
        mali_sync_add_clean(dst, src->pre_clean_bo[i], 0);
    for (unsigned i = 0; i < src->post_inv_count; ++i)
        mali_sync_add_inv(dst, src->post_inv_bo[i], 0);
    for (unsigned i = 0; i < src->wait_sid_count; ++i)
        mali_sync_add_wait_sid(dst, src->wait_sids[i]);
    for (unsigned i = 0; i < src->write_sid_count; ++i)
        mali_sync_add_write_sid(dst, src->write_sids[i]);
    return !dst->overflow;
}
