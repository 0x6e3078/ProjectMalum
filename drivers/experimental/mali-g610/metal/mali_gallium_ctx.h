/* SPDX-License-Identifier: MIT */
/* Shared Gallium Panfrost (Mali-G610 / Valhall v10) context, resource import cache,
 * Metal -> Gallium state/format translators, and non-coherent cache synchronization
 * for Project Malum's unified RK3588 Metal backend.
 */
#pragma once

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "air2nir.h"
#include "cso_cache/cso_context.h"
#include "mali_air_nir.h"
#include "mfcs.h"
#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MALI_RES_CACHE_SIZE 256u
/* Two for each of the 256 draws WindowServer puts in a pass. A job that needs more is refused. */
#define MALI_MAX_TRACKED_BOS 512u
#define MALI_MAX_TRACKED_SURFS 512u
#define MALI_SURFACE_WAIT_US 100000u

struct mali_res_entry {
    uint32_t kernel_handle; /* 0 = unused */
    uint32_t offset;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t layers;
    uint32_t levels;
    uint32_t pixel_format;
    uint8_t kind;      /* 0xFF = PIPE_BUFFER, else MFCS_TEX_* */
    uint8_t zero_copy; /* 1 = imported directly via resource_from_handle */
    uint64_t last_use;
    struct pipe_resource *res;
};

/* What a job does with a buffer object. */
enum mali_use {
    MALI_USE_WRITES = 1u,   /* the GPU writes it */
    MALI_USE_CLEANS = 2u,   /* the CPU writes its dirty lines back before the job */
    MALI_USE_CPU = 4u,      /* the CPU reads it for the job: a staged texture, or a buffer Mesa may read */
    MALI_USE_OWES_INV = 8u, /* the CPU can only read it after the invalidate that follows the job */
};
struct mali_bo_use {
    uint32_t handle, sid;
    uint32_t flags;
    bool noted; /* only [lo, hi) is read, if the GPU doesn't write it */
    uint64_t lo, hi;
};

/* About 25 KB, of which most jobs use little: mali_sync_copy() instead of an assignment. */
struct mali_sync_set {
    bool overflow;
    bool cpu_result; /* the caller has to copy, or may read, what the job writes when it returns */
    bool uses_all;   /* more buffer objects than `uses` holds */
    uint64_t staged_bytes;
    unsigned use_count;
    unsigned pre_clean_count;
    unsigned pre_clean_done;
    unsigned post_inv_count;
    unsigned wait_sid_count;
    unsigned wait_sid_done;
    unsigned write_sid_count;
    unsigned write_sid_done;
    /* mali_sync_copy() takes everything above as it is, and of each table what is used. */
    struct mali_bo_use uses[MALI_MAX_TRACKED_BOS];
    uint32_t pre_clean_bo[MALI_MAX_TRACKED_BOS];
    uint32_t post_inv_bo[MALI_MAX_TRACKED_BOS];
    uint32_t wait_sids[MALI_MAX_TRACKED_SURFS];
    uint32_t write_sids[MALI_MAX_TRACKED_SURFS];
};

#define MALI_STAGE_MAX_TMP_RES (MALI_AIR_MAX_UBOS + MALI_AIR_MAX_SSBOS + MFCS_MAX_TEXTURES * 2u)

struct mali_stage_bound {
    struct pipe_resource *tmp_res[MALI_STAGE_MAX_TMP_RES];
    unsigned tmp_res_count;
    unsigned ubo_count;
    unsigned ssbo_count;
    struct pipe_sampler_view *views[MFCS_MAX_TEXTURES];
    unsigned view_count;
    unsigned sampler_count;
    unsigned image_count;
    struct pipe_resource *fallback_images[MFCS_MAX_TEXTURES];
    uint32_t fallback_image_mask;
};

struct mali_ctx {
    pthread_mutex_t lock;
    _Atomic bool initialized;
    _Atomic bool failed;
    _Atomic bool undrained; /* set by the queue's thread */
    uint32_t conn;
    int drm_fd;
    struct pipe_screen *screen;
    struct pipe_context *pipe;
    struct cso_context *cso;
    _Atomic uint32_t max_wg_threads;

    /* Guards the two below. Taken after `lock`, and only for a look or a change: the release of a buffer takes it
     * without `lock`, which is held as long as a job is encoded. */
    pthread_mutex_t cache_lock;
    uint64_t use_tick;
    struct mali_res_entry cache[MALI_RES_CACHE_SIZE];

    /* Perf accumulators (mfcs_perf_take). */
    _Atomic uint64_t csd_us;
    _Atomic uint32_t csd_count;
    _Atomic uint64_t mfrp_us;
    _Atomic uint32_t mfrp_passes;
    _Atomic uint64_t sync_us;
    _Atomic uint32_t sync_calls;
};

struct mali_ctx *mali_ctx_get(void);
int mali_ctx_init(uint32_t conn);
void mali_ctx_lock(struct mali_ctx *ctx);
void mali_ctx_unlock(struct mali_ctx *ctx);
uint64_t mali_now_us(void);

/* Format & state translation helpers. */
enum pipe_format mali_mtl_to_pipe_format(uint32_t mtl_pf);
enum pipe_format mali_mtl_vertex_format(uint8_t mtl_vf);
unsigned mali_mtl_blend_factor(uint8_t f);
unsigned mali_mtl_blend_op(uint8_t op);
unsigned mali_mtl_compare(uint8_t c);
unsigned mali_mtl_stencil_op(uint8_t op);
unsigned mali_mtl_addr_mode(uint8_t m);
enum mesa_prim mali_mtl_primitive(uint8_t pt);
enum pipe_texture_target mali_mtl_tex_target(uint8_t kind);
void mali_decode_inline_sampler(uint64_t bits, struct mfcs_sampler *out);
void mali_fill_sampler_state(const struct mfcs_sampler *ms, struct pipe_sampler_state *ps);

/* Resource import & cache management (caller holds ctx->lock, except for mali_cache_invalidate_bo). */
struct pipe_resource *mali_wrap_buffer(struct mali_ctx *ctx, uint32_t kernel_handle, uint64_t min_size,
                                       bool cached);
struct pipe_resource *mali_wrap_texture_2d(struct mali_ctx *ctx, const struct mfcs_texture *mt,
                                           bool *out_zero_copy);
struct pipe_resource *mali_wrap_attachment(struct mali_ctx *ctx, const struct mfrp_attachment *att,
                                           uint32_t samples, uint32_t layers, bool *out_zero_copy);
/* Whether the GPU can't use the memory as it is, so that the CPU copies the texture, `bytes` in all. */
bool mali_texture_staged(const struct mfcs_texture *mt, uint64_t *bytes);
bool mali_attachment_staged(const struct mfrp_attachment *att, uint32_t layers, uint64_t *bytes);
void mali_cache_invalidate_bo(struct mali_ctx *ctx, uint32_t kernel_handle);
int mali_cache_reclaim(struct mali_ctx *ctx);

/* Upload/readback helpers for non-zero-copy fallback textures (caller holds ctx->lock). */
bool mali_upload_fallback_tex(struct mali_ctx *ctx, struct pipe_resource *dst, const struct mfcs_texture *mt);
bool mali_readback_fallback_tex(struct mali_ctx *ctx, struct pipe_resource *src,
                                const struct mfcs_texture *mt);
bool mali_upload_fallback_att(struct mali_ctx *ctx, struct pipe_resource *dst,
                              const struct mfrp_attachment *att, uint32_t layers);
bool mali_readback_fallback_att(struct mali_ctx *ctx, struct pipe_resource *src,
                                const struct mfrp_attachment *att, uint32_t layers);

/* Everything a job uses is noted before it is encoded, without ctx->lock. */
void mali_sync_note_range(struct mali_sync_set *s, uint32_t handle, uint64_t lo, uint64_t hi);
void mali_sync_add_buffer(struct mali_sync_set *s, const struct mfcs_buffer *b, bool written);
void mali_sync_add_texture(struct mali_sync_set *s, const struct mfcs_texture *mt, bool written);
void mali_sync_add_attachment(struct mali_sync_set *s, const struct mfrp_attachment *att, uint32_t layers,
                              bool load, bool store, bool no_post_sync);
void mali_sync_add_stage(struct mali_sync_set *s, const struct mali_air_binding_map *map,
                         const struct mfcs_buffer *buffers, const struct mfcs_texture *textures);

/* Cache maintenance & cross-process IOSurface handoff tracking. */
void mali_sync_add_clean(struct mali_sync_set *s, uint32_t handle, uint8_t gpu_clean);
void mali_sync_add_inv(struct mali_sync_set *s, uint32_t handle, uint8_t no_post_sync);
void mali_sync_add_wait_sid(struct mali_sync_set *s, uint32_t sid);
void mali_sync_add_write_sid(struct mali_sync_set *s, uint32_t sid);
bool mali_sync_writes_sid(const struct mali_sync_set *s, uint32_t sid);
void mali_sync_copy(struct mali_sync_set *dst, const struct mali_sync_set *src);
/* Whether nobody draws to the surfaces any more. `timeout_us` is for all of them together, and 1 asks without
 * waiting (0 would mean the kernel's default time). */
bool mali_sync_wait_surfaces(const uint32_t *sids, unsigned count, unsigned timeout_us);
bool mali_sync_pre_submit(struct mali_ctx *ctx, struct mali_sync_set *s);
bool mali_sync_post_finish(struct mali_ctx *ctx, struct mali_sync_set *s);

/* Stage resource binding (UBOs, SSBOs, sampler views, samplers, storage images) & cleanup. */
bool mali_bind_stage_resources(struct mali_ctx *ctx, mesa_shader_stage stage,
                               const struct mali_air_binding_map *map, const struct mf_air_info *info,
                               const struct mfcs_buffer *buffers, const struct mfcs_texture *textures,
                               const struct mfcs_sampler *samplers, const void *param_ubo,
                               size_t param_ubo_size, struct mali_stage_bound *bound, char *err,
                               size_t err_size);
void mali_unbind_stage_resources(struct mali_ctx *ctx, mesa_shader_stage stage,
                                 struct mali_stage_bound *bound);

/* Replaces what was lost with a kernel submission (caller holds ctx->lock, and nothing is in flight).
 * False: the context stays failed. */
bool mali_recover_locked(struct mali_ctx *ctx);

#ifdef __cplusplus
}
#endif
