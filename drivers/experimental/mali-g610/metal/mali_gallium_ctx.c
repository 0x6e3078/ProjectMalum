/* SPDX-License-Identifier: MIT */
/* Shared Gallium Panfrost (Mali-G610 / Valhall v10) context lifecycle, zero-copy BO/texture
 * import cache, fallback upload/readback and stage resource binding. Submission and cache sync live in
 * mali_gallium_submit.c, format tables in mali_gallium_formats.c.
 */
#include <limits.h>
#include <CoreFoundation/CoreFoundation.h>
#include "mali_gallium_queue.h"
#include "mali_shader_cache.h"
#include <errno.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "compiler/glsl_types.h"
#include "drm-uapi/drm_fourcc.h"
#include "frontend/winsys_handle.h"
#include "panfrost/drm/panfrost_drm_public.h"
#include "rk3588_mali_uapi.h"
#include "util/box.h"
#include "util/driconf.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/u_sampler.h"
#include "util/u_upload_mgr.h"
#include "util/xmlconfig.h"
#include "xf86drm.h"

static struct mali_ctx g_mali = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .cache_lock = PTHREAD_MUTEX_INITIALIZER,
    .drm_fd = -1,
    .max_wg_threads = 256u, /* pan_screen.c Valhall limit before device initialization */
};

struct mali_ctx *mali_ctx_get(void) {
    return &g_mali;
}
void mali_ctx_lock(struct mali_ctx *ctx) {
    pthread_mutex_lock(&ctx->lock);
}
void mali_ctx_unlock(struct mali_ctx *ctx) {
    pthread_mutex_unlock(&ctx->lock);
}

uint64_t mali_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static int init_gallium_locked(struct mali_ctx *ctx, int drm_fd, uint32_t conn) {
    if (ctx->initialized) return !ctx->failed;
    if (ctx->failed) return 0;

    static const driOptionDescription pan_driconf[] = {
#include "panfrost/driinfo_panfrost.h"
    };
    struct driOptionCache opts_info = {0}, opts_cache = {0};
    driParseOptionInfo(&opts_info, pan_driconf, (unsigned)(sizeof(pan_driconf) / sizeof(pan_driconf[0])));
    struct pipe_screen_config cfg = {
        .driver_name_is_inferred = false,
        .options = &opts_cache,
        .options_info = &opts_info,
    };

    /* The AIR translator makes array types, and only this creates the table they live in. Kept for the
     * life of the process, as this context is. */
    glsl_type_singleton_init_or_ref();
    struct pipe_screen *screen = panfrost_drm_screen_create(drm_fd, &cfg);
    driDestroyOptionCache(&opts_cache);
    driDestroyOptionInfo(&opts_info);
    if (!screen) {
        ctx->failed = true;
        return 0;
    }

    struct pipe_context *pipe = screen->context_create(screen, NULL, 0);
    if (!pipe) {
        screen->destroy(screen);
        ctx->failed = true;
        return 0;
    }

    struct cso_context *cso = cso_create_context(pipe, CSO_NO_USER_VERTEX_BUFFERS);
    if (!cso) {
        pipe->destroy(pipe);
        screen->destroy(screen);
        ctx->failed = true;
        return 0;
    }

    if (!mali_queue_start(ctx)) {
        cso_destroy_context(cso);
        pipe->destroy(pipe);
        screen->destroy(screen);
        ctx->failed = true;
        return 0;
    }

    ctx->drm_fd = drm_fd;
    ctx->conn = conn;
    ctx->screen = screen;
    ctx->pipe = pipe;
    ctx->cso = cso;
    ctx->max_wg_threads = screen->compute_caps.max_threads_per_block;
    if (screen->get_disk_shader_cache) mali_shader_cache_use(screen->get_disk_shader_cache(screen));
    ctx->initialized = true;
    return 1;
}

static bool shader_cache_folder(char *path, size_t size) {
    if (getenv("MESA_SHADER_CACHE_DIR") || getenv("MESA_SHADER_CACHE_DISABLE")) return false;
    char base[PATH_MAX], id[256];
    CFBundleRef bundle = CFBundleGetMainBundle();
    CFStringRef name = bundle ? CFBundleGetIdentifier(bundle) : NULL;
    const char *key =
        name && CFStringGetCString(name, id, sizeof(id), kCFStringEncodingUTF8) ? id : getprogname();
    // A sandbox may deny the cache root while permitting Darwin's per-user temporary directory.
    const int roots[] = {_CS_DARWIN_USER_CACHE_DIR, _CS_DARWIN_USER_TEMP_DIR};
    for (unsigned i = 0; i < 2; ++i) {
        size_t n = confstr(roots[i], base, sizeof(base));
        if (n && n <= sizeof(base) && mali_cache_directory(path, size, base, key)) return true;
    }
    return false;
}

static int open_context(void *arg) {
    uint32_t conn = *(uint32_t *)arg;
    mali_ctx_lock(&g_mali);
    if (g_mali.initialized && !g_mali.failed) {
        mali_ctx_unlock(&g_mali);
        return 1;
    }
    if (g_mali.failed) {
        mali_ctx_unlock(&g_mali);
        return 0;
    }
    int fd = conn ? malum_drm_open_conn(conn) : malum_drm_open();
    if (fd < 0) {
        g_mali.failed = true;
        mali_ctx_unlock(&g_mali);
        return 0;
    }
    char folder[PATH_MAX];
    const bool own_folder =
        shader_cache_folder(folder, sizeof(folder)) && !setenv("MESA_SHADER_CACHE_DIR", folder, 0);
    int ok = init_gallium_locked(&g_mali, fd, conn);
    if (own_folder)
        unsetenv("MESA_SHADER_CACHE_DIR"); /* read once; a child of this program has a folder of its own */
    if (!ok) close(fd);
    mali_ctx_unlock(&g_mali);
    return ok;
}

int mali_ctx_init(uint32_t conn) {
    if (mali_gpu_child()) return 0;
    if (g_mali.initialized) return !g_mali.failed;
    return mali_gpu_call(open_context, &conn);
}

/* ---- Zero-Copy BO / Texture Import & Cache ---- */

/* ctx->cache_lock held. */
static struct mali_res_entry *cache_alloc_slot(struct mali_ctx *ctx) {
    struct mali_res_entry *victim = &ctx->cache[0];
    for (unsigned i = 0u; i < MALI_RES_CACHE_SIZE; ++i) {
        if (!ctx->cache[i].kernel_handle) return &ctx->cache[i];
        if (ctx->cache[i].last_use < victim->last_use) victim = &ctx->cache[i];
    }
    pipe_resource_reference(&victim->res, NULL);
    memset(victim, 0, sizeof(*victim));
    return victim;
}

struct pipe_resource *mali_wrap_buffer(struct mali_ctx *ctx, uint32_t kernel_handle, uint64_t min_size,
                                       bool cached) {
    if (!ctx || !ctx->initialized || !kernel_handle || !min_size || min_size > MALUM_MALI_MAX_BO_BYTES)
        return NULL;
    const uint64_t aligned_sz = (min_size < 4096u) ? 4096u : ((min_size + 4095u) & ~4095ULL);

    pthread_mutex_lock(&ctx->cache_lock);
    for (unsigned i = 0u; i < MALI_RES_CACHE_SIZE; ++i) {
        struct mali_res_entry *e = &ctx->cache[i];
        if (e->kernel_handle == kernel_handle && e->kind == 0xFFu && e->res && e->res->width0 >= min_size) {
            e->last_use = ++ctx->use_tick;
            struct pipe_resource *out = NULL;
            pipe_resource_reference(&out, e->res);
            pthread_mutex_unlock(&ctx->cache_lock);
            return out;
        }
    }
    pthread_mutex_unlock(&ctx->cache_lock);

    int prime_tok = malum_drm_wrap_kernel_bo(kernel_handle, aligned_sz, cached ? 1 : 0);
    if (prime_tok < 0) return NULL;

    struct pipe_resource tmpl;
    memset(&tmpl, 0, sizeof(tmpl));
    tmpl.target = PIPE_BUFFER;
    tmpl.format = PIPE_FORMAT_R8_UNORM;
    tmpl.width0 = (uint32_t)aligned_sz;
    tmpl.height0 = 1u;
    tmpl.depth0 = 1u;
    tmpl.array_size = 1u;
    tmpl.bind = PIPE_BIND_VERTEX_BUFFER | PIPE_BIND_INDEX_BUFFER | PIPE_BIND_CONSTANT_BUFFER |
                PIPE_BIND_SHADER_BUFFER;

    /* PIPE_BUFFER MUST pass stride=0, offset=0 so Panfrost pan_layout.c uses linear 1D layout. */
    struct winsys_handle wh;
    memset(&wh, 0, sizeof(wh));
    wh.type = WINSYS_HANDLE_TYPE_FD;
    wh.handle = (unsigned)prime_tok;
    wh.modifier = DRM_FORMAT_MOD_LINEAR;

    struct pipe_resource *res = ctx->screen->resource_from_handle(ctx->screen, &tmpl, &wh, 0);
    if (!res) {
        malum_drm_drop_unimported_token(prime_tok);
        return NULL;
    }

    pthread_mutex_lock(&ctx->cache_lock);
    struct mali_res_entry *slot = cache_alloc_slot(ctx);
    slot->kernel_handle = kernel_handle;
    slot->width = (uint32_t)aligned_sz;
    slot->kind = 0xFFu;
    slot->zero_copy = 1u;
    slot->last_use = ++ctx->use_tick;
    pipe_resource_reference(&slot->res, res);
    pthread_mutex_unlock(&ctx->cache_lock);
    return res;
}

/* What resource_from_handle() takes: rows and the first byte on 64 bytes (pan_mod_linear_init_slice_layout). */
static bool fits_in_place(uint8_t kind, uint32_t layers, uint32_t pitch, uint32_t offset) {
    return kind == MFCS_TEX_2D && layers <= 1u && pitch && !((pitch | offset) & 63u);
}

/* The same for a texture with its mipmap levels. An import only says where level 0 is. Mesa puts the others
 * right behind it, with rows on 64 bytes, and so does the plug-in for the textures it allocates. */
static bool texture_fits_in_place(const struct mfcs_texture *mt) {
    if (!fits_in_place(mt->kind, mt->layers, mt->pitch, mt->offset)) return false;
    if (mt->levels <= 1u) return true;
    const enum pipe_format pf = mali_mtl_to_pipe_format(mt->pixel_format);
    if (pf == PIPE_FORMAT_NONE || mt->levels > MFCS_MAX_LEVELS) return false;
    uint64_t at = mt->offset + (uint64_t)mt->pitch * util_format_get_nblocksy(pf, mt->height);
    for (uint32_t l = 1u; l < mt->levels; ++l) {
        const uint32_t pitch = (util_format_get_stride(pf, u_minify(mt->width, l)) + 63u) & ~63u;
        if (mt->level_offset[l] != at || mt->level_pitch[l] != pitch) return false;
        at += (uint64_t)pitch * util_format_get_nblocksy(pf, u_minify(mt->height, l));
    }
    return true;
}

static struct pipe_resource *wrap_linear_2d_or_fallback(struct mali_ctx *ctx, uint32_t kernel_handle,
                                                        uint32_t offset, uint32_t w, uint32_t h,
                                                        uint32_t pitch, uint32_t mtl_pf, uint8_t kind,
                                                        uint32_t layers, uint32_t levels, uint32_t samples,
                                                        uint64_t in_place_bytes, bool *out_zero_copy) {
    if (out_zero_copy) *out_zero_copy = false;
    if (!ctx || !ctx->initialized || !kernel_handle || !w || !h) return NULL;

    enum pipe_format pf = mali_mtl_to_pipe_format(mtl_pf);
    if (pf == PIPE_FORMAT_NONE || mtl_pf == 260u || mtl_pf == 261u) return NULL;
    if (w > 16384u || h > 16384u || layers > UINT16_MAX || levels > MFCS_MAX_LEVELS ||
        kind > MFCS_TEX_CUBE_ARRAY || samples > 1u || !pitch || util_format_get_stride(pf, w) > pitch ||
        (uint64_t)offset + (uint64_t)pitch * util_format_get_nblocksy(pf, h) * (layers ? layers : 1u) >
            MALUM_MALI_MAX_BO_BYTES)
        return NULL;
    const uint32_t eff_layers = layers > 1u ? layers : 1u;
    const uint32_t eff_levels = levels > 1u ? levels : 1u;
    const uint32_t eff_samples = samples > 1u ? samples : 1u;

    if (eff_samples == 1u && in_place_bytes) {
        pthread_mutex_lock(&ctx->cache_lock);
        for (unsigned i = 0u; i < MALI_RES_CACHE_SIZE; ++i) {
            struct mali_res_entry *e = &ctx->cache[i];
            if (e->kernel_handle == kernel_handle && e->kind == MFCS_TEX_2D && e->offset == offset &&
                e->width == w && e->height == h && e->pitch == pitch && e->pixel_format == mtl_pf &&
                e->levels == eff_levels && e->zero_copy && e->res) {
                e->last_use = ++ctx->use_tick;
                if (out_zero_copy) *out_zero_copy = true;
                struct pipe_resource *out = NULL;
                pipe_resource_reference(&out, e->res);
                pthread_mutex_unlock(&ctx->cache_lock);
                return out;
            }
        }
        pthread_mutex_unlock(&ctx->cache_lock);

        const uint64_t bo_bytes = (in_place_bytes + 4095ULL) & ~4095ULL;
        int prime_tok = malum_drm_wrap_kernel_bo(kernel_handle, bo_bytes, 1);
        if (prime_tok >= 0) {
            struct pipe_resource tmpl;
            memset(&tmpl, 0, sizeof(tmpl));
            tmpl.target = PIPE_TEXTURE_2D;
            tmpl.format = pf;
            tmpl.width0 = w;
            tmpl.height0 = h;
            tmpl.depth0 = 1u;
            tmpl.array_size = 1u;
            tmpl.last_level = (uint8_t)(eff_levels - 1u);
            tmpl.bind =
                PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHADER_IMAGE |
                (util_format_is_depth_or_stencil(pf) ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET);

            struct winsys_handle wh;
            memset(&wh, 0, sizeof(wh));
            wh.type = WINSYS_HANDLE_TYPE_FD;
            wh.handle = (unsigned)prime_tok;
            wh.stride = pitch;
            wh.offset = offset;
            wh.modifier = DRM_FORMAT_MOD_LINEAR;

            struct pipe_resource *res = ctx->screen->resource_from_handle(ctx->screen, &tmpl, &wh, 0);
            if (res) {
                pthread_mutex_lock(&ctx->cache_lock);
                struct mali_res_entry *slot = cache_alloc_slot(ctx);
                slot->kernel_handle = kernel_handle;
                slot->offset = offset;
                slot->width = w;
                slot->height = h;
                slot->pitch = pitch;
                slot->layers = 1u;
                slot->levels = eff_levels;
                slot->pixel_format = mtl_pf;
                slot->kind = MFCS_TEX_2D;
                slot->zero_copy = 1u;
                slot->last_use = ++ctx->use_tick;
                pipe_resource_reference(&slot->res, res);
                pthread_mutex_unlock(&ctx->cache_lock);
                if (out_zero_copy) *out_zero_copy = true;
                return res;
            }
            malum_drm_drop_unimported_token(prime_tok);
        }
    }

    /* Native Gallium fallback for 3D, Cube, Array, or a layout that an import can't describe. */
    struct pipe_resource tmpl;
    memset(&tmpl, 0, sizeof(tmpl));
    tmpl.target = mali_mtl_tex_target(kind);
    tmpl.format = pf;
    tmpl.width0 = w;
    tmpl.height0 = (kind == MFCS_TEX_1D || kind == MFCS_TEX_1D_ARRAY) ? 1u : h;
    tmpl.depth0 = (kind == MFCS_TEX_3D) ? (uint16_t)eff_layers : 1u;
    tmpl.array_size = (kind == MFCS_TEX_3D) ? 1u : (uint16_t)eff_layers;
    tmpl.last_level = (uint8_t)(eff_levels - 1u);
    tmpl.nr_samples = (uint8_t)(eff_samples > 1u ? eff_samples : 0u);
    tmpl.nr_storage_samples = tmpl.nr_samples;
    tmpl.bind = PIPE_BIND_SAMPLER_VIEW |
                (util_format_is_depth_or_stencil(pf) ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET);
    if (eff_samples <= 1u && !util_format_is_depth_or_stencil(pf)) tmpl.bind |= PIPE_BIND_SHADER_IMAGE;
    return ctx->screen->resource_create(ctx->screen, &tmpl);
}

static uint64_t calc_tex_bo_extent(const struct mfcs_texture *mt, enum pipe_format pf);

bool mali_texture_staged(const struct mfcs_texture *mt, uint64_t *bytes) {
    if (texture_fits_in_place(mt)) return false;
    *bytes = calc_tex_bo_extent(mt, mali_mtl_to_pipe_format(mt->pixel_format));
    return true;
}

bool mali_attachment_staged(const struct mfrp_attachment *att, uint32_t layers, uint64_t *bytes) {
    if (att->pixel_format != 253u && layers <= 1u && fits_in_place(MFCS_TEX_2D, 1u, att->pitch, att->offset))
        return false;
    *bytes = layers > 1u ? (uint64_t)att->layer_stride * layers : (uint64_t)att->pitch * att->height;
    return true;
}

struct pipe_resource *mali_wrap_texture_2d(struct mali_ctx *ctx, const struct mfcs_texture *mt,
                                           bool *out_zero_copy) {
    if (!ctx || !ctx->initialized || !mt || !mt->handle) return NULL;
    const uint64_t extent = calc_tex_bo_extent(mt, mali_mtl_to_pipe_format(mt->pixel_format));
    if (!extent || extent > MALUM_MALI_MAX_BO_BYTES ||
        !ctx->screen->is_format_supported(ctx->screen, mali_mtl_to_pipe_format(mt->pixel_format),
                                          mali_mtl_tex_target(mt->kind), 1, 1, PIPE_BIND_SAMPLER_VIEW))
        return NULL;
    uint32_t samples = (mt->kind == MFCS_TEX_2D_MS) ? 4u : 1u;
    return wrap_linear_2d_or_fallback(ctx, mt->handle, mt->offset, mt->width, mt->height, mt->pitch,
                                      mt->pixel_format, mt->kind, mt->layers, mt->levels, samples,
                                      texture_fits_in_place(mt) ? extent : 0u, out_zero_copy);
}

struct pipe_resource *mali_wrap_attachment(struct mali_ctx *ctx, const struct mfrp_attachment *att,
                                           uint32_t samples, uint32_t layers, bool *out_zero_copy) {
    if (!ctx || !ctx->initialized || !att || !att->handle || !att->pixel_format) return NULL;
    enum pipe_format pf = mali_mtl_to_pipe_format(att->pixel_format);
    /* Panfrost refuses a stencil-only attachment. Its bytes move by copy_stencil(). */
    const bool stencil_only = pf == PIPE_FORMAT_S8_UINT;
    if (stencil_only) pf = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    if (pf == PIPE_FORMAT_NONE ||
        !ctx->screen->is_format_supported(
            ctx->screen, pf, layers > 1 ? PIPE_TEXTURE_2D_ARRAY : PIPE_TEXTURE_2D, 1, 1,
            util_format_is_depth_or_stencil(pf) ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET))
        return NULL;
    if (stencil_only) {
        if (!att->width || !att->height || att->width > 16384u || att->height > 16384u ||
            layers > UINT16_MAX || att->pitch < att->width)
            return NULL;
        struct pipe_resource tmpl;
        memset(&tmpl, 0, sizeof(tmpl));
        tmpl.target = layers > 1u ? PIPE_TEXTURE_2D_ARRAY : PIPE_TEXTURE_2D;
        tmpl.format = pf;
        tmpl.width0 = att->width;
        tmpl.height0 = (uint16_t)att->height;
        tmpl.depth0 = 1u;
        tmpl.array_size = (uint16_t)(layers > 1u ? layers : 1u);
        tmpl.nr_samples = tmpl.nr_storage_samples = (uint8_t)(samples > 1u ? samples : 0u);
        tmpl.bind = PIPE_BIND_DEPTH_STENCIL;
        if (out_zero_copy) *out_zero_copy = false;
        return ctx->screen->resource_create(ctx->screen, &tmpl);
    }
    uint8_t kind = (layers > 1u) ? MFCS_TEX_2D_ARRAY : (samples > 1u ? MFCS_TEX_2D_MS : MFCS_TEX_2D);
    const uint64_t extent = att->offset + (uint64_t)att->pitch * util_format_get_nblocksy(pf, att->height);
    return wrap_linear_2d_or_fallback(
        ctx, att->handle, att->offset, att->width, att->height, att->pitch, att->pixel_format, kind,
        layers > 1u ? layers : 1u, 1u, samples > 1u ? samples : 1u,
        fits_in_place(kind, layers, att->pitch, att->offset) ? extent : 0u, out_zero_copy);
}

void mali_cache_invalidate_bo(struct mali_ctx *ctx, uint32_t kernel_handle) {
    if (!ctx || !kernel_handle) return;
    pthread_mutex_lock(&ctx->cache_lock);
    for (unsigned i = 0u; i < MALI_RES_CACHE_SIZE; ++i) {
        if (ctx->cache[i].kernel_handle == kernel_handle) {
            pipe_resource_reference(&ctx->cache[i].res, NULL);
            memset(&ctx->cache[i], 0, sizeof(ctx->cache[i]));
        }
    }
    pthread_mutex_unlock(&ctx->cache_lock);
    malum_drm_forget_kernel_bo(kernel_handle);
}

int mali_cache_reclaim(struct mali_ctx *ctx) {
    if (!ctx) return 0;
    int freed = 0;
    pthread_mutex_lock(&ctx->cache_lock);
    for (unsigned i = 0u; i < MALI_RES_CACHE_SIZE; ++i) {
        if (ctx->cache[i].res) {
            pipe_resource_reference(&ctx->cache[i].res, NULL);
            memset(&ctx->cache[i], 0, sizeof(ctx->cache[i]));
            freed = 1;
        }
    }
    pthread_mutex_unlock(&ctx->cache_lock);
    return freed;
}

/* ---- Fallback Texture Upload & Readback via Mapped Metal BO ---- */

static uint64_t calc_tex_bo_extent(const struct mfcs_texture *mt, enum pipe_format pf) {
    const uint32_t lvls = mt->levels > 1u ? mt->levels : 1u;
    const uint32_t layers = mt->layers > 1u ? mt->layers : 1u;
    if (pf == PIPE_FORMAT_NONE || !mt->width || !mt->height || mt->width > 16384u || mt->height > 16384u ||
        layers > UINT16_MAX || lvls > MFCS_MAX_LEVELS)
        return 0;
    if ((mt->kind == MFCS_TEX_1D || mt->kind == MFCS_TEX_1D_ARRAY) && mt->height != 1u) return 0;
    if ((mt->kind == MFCS_TEX_1D || mt->kind == MFCS_TEX_2D) && layers != 1u) return 0;
    if (mt->kind == MFCS_TEX_CUBE && layers != 6u) return 0;
    if ((mt->kind == MFCS_TEX_CUBE || mt->kind == MFCS_TEX_CUBE_ARRAY) &&
        (mt->width != mt->height || layers % 6u))
        return 0;
    if (!((mt->width | mt->height | (mt->kind == MFCS_TEX_3D ? layers : 0u)) >> (lvls - 1u))) return 0;
    uint64_t max_end = 0;
    for (uint32_t l = 0; l < lvls; ++l) {
        uint32_t w = mt->width >> l, h = mt->height >> l;
        uint32_t depth = mt->kind == MFCS_TEX_3D ? layers >> l : layers;
        const uint32_t pitch = l ? mt->level_pitch[l] : mt->pitch;
        const uint32_t off = l ? mt->level_offset[l] : mt->offset;
        if (pitch < util_format_get_stride(pf, w ? w : 1u)) return 0;
        const uint64_t rows = util_format_get_nblocksy(pf, h ? h : 1u);
        const uint64_t end = off + (uint64_t)pitch * rows * (depth ? depth : 1u);
        if (end > max_end) max_end = end;
    }
    return max_end;
}

/* `stride` is the distance between layers, or 0 if they follow each other. Only an attachment has one, with a
 * single level. */
static uint64_t staged_extent(const struct mfcs_texture *mt, enum pipe_format pf, uint32_t stride) {
    const uint64_t extent = calc_tex_bo_extent(mt, pf);
    if (!extent || !stride || mt->layers < 2u) return extent;
    const uint64_t image = (uint64_t)mt->pitch * util_format_get_nblocksy(pf, mt->height);
    return stride < image ? 0u : mt->offset + image + (uint64_t)(mt->layers - 1u) * stride;
}

static bool upload(struct mali_ctx *ctx, struct pipe_resource *dst, const struct mfcs_texture *mt,
                   uint32_t stride) {
    if (!ctx || !dst || !mt || !mt->handle) return false;
    /* mali_queue_admit() waited for the writers of what is staged. This can only be a texture that should
     * have fitted in place, and nobody waits with the lock held. */
    if (mali_queue_writes(mt->handle)) return false;
    /* A GPU-only producer may have skipped the post-invalidate. Staging is a CPU read. */
    if (malum_drm_bo_sync(mt->handle, 0, 0, MALUM_MALI_SYNC_INV_FOR_CPU)) return false;
    const uint64_t extent = staged_extent(mt, dst->format, stride);
    if (extent == 0u || extent > MALUM_MALI_MAX_BO_BYTES) return false;
    struct pipe_resource *bo = mali_wrap_buffer(ctx, mt->handle, extent, true);
    if (!bo) return false;

    struct pipe_transfer *xfer = NULL;
    struct pipe_box bbox = {.x = 0, .y = 0, .z = 0, .width = (int)extent, .height = 1, .depth = 1};
    const uint8_t *base = ctx->pipe->buffer_map(ctx->pipe, bo, 0, PIPE_MAP_READ, &bbox, &xfer);
    if (!base) {
        pipe_resource_reference(&bo, NULL);
        return false;
    }

    const uint32_t lvls = mt->levels > 1u ? mt->levels : 1u;
    const uint32_t layers = mt->layers > 1u ? mt->layers : 1u;
    for (uint32_t l = 0u; l < lvls && l < MFCS_MAX_LEVELS; ++l) {
        uint32_t lw = mt->width >> l;
        uint32_t lh = (mt->kind == MFCS_TEX_1D || mt->kind == MFCS_TEX_1D_ARRAY) ? 1u : (mt->height >> l);
        if (!lw) lw = 1u;
        if (!lh) lh = 1u;
        uint32_t ld = (mt->kind == MFCS_TEX_3D) ? ((layers >> l) ? (layers >> l) : 1u) : layers;
        uint32_t off = (l == 0u) ? mt->offset : mt->level_offset[l];
        uint32_t pitch = (l == 0u) ? mt->pitch : mt->level_pitch[l];
        uint64_t ny = (uint64_t)util_format_get_nblocksy(dst->format, lh);
        struct pipe_box tbox = {
            .x = 0, .y = 0, .z = 0, .width = (int)lw, .height = (int)lh, .depth = (int)ld};
        ctx->pipe->texture_subdata(ctx->pipe, dst, l, PIPE_MAP_WRITE, &tbox, base + off, pitch,
                                   stride ? stride : (uintptr_t)((uint64_t)pitch * ny));
    }

    ctx->pipe->buffer_unmap(ctx->pipe, xfer);
    pipe_resource_reference(&bo, NULL);
    return true;
}

bool mali_upload_fallback_tex(struct mali_ctx *ctx, struct pipe_resource *dst,
                              const struct mfcs_texture *mt) {
    return upload(ctx, dst, mt, 0u);
}

static bool readback(struct mali_ctx *ctx, struct pipe_resource *src, const struct mfcs_texture *mt,
                     uint32_t stride) {
    if (!ctx || !src || !mt || !mt->handle) return false;
    const uint64_t extent = staged_extent(mt, src->format, stride);
    if (extent == 0u || extent > MALUM_MALI_MAX_BO_BYTES) return false;
    struct pipe_resource *bo = mali_wrap_buffer(ctx, mt->handle, extent, true);
    if (!bo) return false;

    struct pipe_transfer *bxfer = NULL;
    struct pipe_box bbox = {.x = 0, .y = 0, .z = 0, .width = (int)extent, .height = 1, .depth = 1};
    uint8_t *base = ctx->pipe->buffer_map(ctx->pipe, bo, 0, PIPE_MAP_WRITE, &bbox, &bxfer);
    if (!base) {
        pipe_resource_reference(&bo, NULL);
        return false;
    }

    const uint32_t lvls = mt->levels > 1u ? mt->levels : 1u;
    const uint32_t layers = mt->layers > 1u ? mt->layers : 1u;
    const uint32_t blocksize = (uint32_t)util_format_get_blocksize(src->format);
    for (uint32_t l = 0u; l < lvls && l < MFCS_MAX_LEVELS; ++l) {
        uint32_t lw = mt->width >> l;
        uint32_t lh = (mt->kind == MFCS_TEX_1D || mt->kind == MFCS_TEX_1D_ARRAY) ? 1u : (mt->height >> l);
        if (!lw) lw = 1u;
        if (!lh) lh = 1u;
        uint32_t ld = (mt->kind == MFCS_TEX_3D) ? ((layers >> l) ? (layers >> l) : 1u) : layers;
        uint32_t off = (l == 0u) ? mt->offset : mt->level_offset[l];
        uint32_t pitch = (l == 0u) ? mt->pitch : mt->level_pitch[l];
        const size_t nx = (size_t)util_format_get_nblocksx(src->format, lw);
        const size_t ny = (size_t)util_format_get_nblocksy(src->format, lh);
        const size_t row_bytes = nx * blocksize;
        const size_t image = stride ? stride : pitch * ny;
        struct pipe_box tbox = {
            .x = 0, .y = 0, .z = 0, .width = (int)lw, .height = (int)lh, .depth = (int)ld};
        struct pipe_transfer *txfer = NULL;
        const uint8_t *map = ctx->pipe->texture_map(ctx->pipe, src, l, PIPE_MAP_READ, &tbox, &txfer);
        if (!map) {
            ctx->pipe->buffer_unmap(ctx->pipe, bxfer);
            pipe_resource_reference(&bo, NULL);
            return false;
        }
        {
            for (uint32_t z = 0u; z < ld; ++z) {
                for (size_t y = 0u; y < ny; ++y) {
                    memcpy(base + off + (size_t)z * image + y * pitch,
                           map + (size_t)z * txfer->layer_stride + y * txfer->stride, row_bytes);
                }
            }
            ctx->pipe->texture_unmap(ctx->pipe, txfer);
        }
    }

    ctx->pipe->buffer_unmap(ctx->pipe, bxfer);
    pipe_resource_reference(&bo, NULL);
    /* Even a no_post_sync image was just written by the CPU, not the GPU. */
    return !malum_drm_bo_sync(mt->handle, 0, 0, MALUM_MALI_SYNC_CLEAN_FOR_GPU);
}

bool mali_readback_fallback_tex(struct mali_ctx *ctx, struct pipe_resource *src,
                                const struct mfcs_texture *mt) {
    return readback(ctx, src, mt, 0u);
}

/* Between a Stencil8 buffer and the stencil byte (the top one) of its Z24S8 stand-in. */
static bool copy_stencil(struct mali_ctx *ctx, struct pipe_resource *res, const struct mfrp_attachment *att,
                         uint32_t layers, bool to_gpu) {
    if (!layers) layers = 1u;
    const uint64_t image = (uint64_t)att->pitch * att->height;
    const uint64_t stride = layers > 1u ? att->layer_stride : image;
    if (res->nr_samples > 1u || att->pitch < att->width || stride < image) return false;
    const uint64_t extent = att->offset + image + (layers - 1u) * stride;
    if (extent > MALUM_MALI_MAX_BO_BYTES || (to_gpu && mali_queue_writes(att->handle))) return false;
    if (to_gpu && malum_drm_bo_sync(att->handle, 0, 0, MALUM_MALI_SYNC_INV_FOR_CPU)) return false;
    struct pipe_resource *bo = mali_wrap_buffer(ctx, att->handle, extent, true);
    if (!bo) return false;
    struct pipe_transfer *bx = NULL, *tx = NULL;
    const struct pipe_box bbox = {.width = (int)extent, .height = 1, .depth = 1};
    const struct pipe_box tbox = {.width = (int)att->width, .height = (int)att->height, .depth = (int)layers};
    uint8_t *bytes =
        ctx->pipe->buffer_map(ctx->pipe, bo, 0, to_gpu ? PIPE_MAP_READ : PIPE_MAP_WRITE, &bbox, &bx);
    uint8_t *zs =
        bytes ? ctx->pipe->texture_map(ctx->pipe, res, 0, to_gpu ? PIPE_MAP_WRITE : PIPE_MAP_READ, &tbox, &tx)
              : NULL;
    for (uint32_t z = 0u; zs && z < layers; ++z) {
        for (uint32_t y = 0u; y < att->height; ++y) {
            uint8_t *s = bytes + att->offset + z * stride + (uint64_t)y * att->pitch;
            uint8_t *t = zs + (uint64_t)z * tx->layer_stride + (uint64_t)y * tx->stride;
            for (uint32_t x = 0u; x < att->width; ++x) {
                if (to_gpu)
                    memcpy(t + 4u * x, &(uint32_t){(uint32_t)s[x] << 24}, 4u);
                else
                    s[x] = t[4u * x + 3u];
            }
        }
    }
    if (zs) ctx->pipe->texture_unmap(ctx->pipe, tx);
    if (bytes) ctx->pipe->buffer_unmap(ctx->pipe, bx);
    pipe_resource_reference(&bo, NULL);
    if (!zs) return false;
    return to_gpu || !malum_drm_bo_sync(att->handle, 0, 0, MALUM_MALI_SYNC_CLEAN_FOR_GPU);
}

static struct mfcs_texture attachment_texture(const struct mfrp_attachment *att, uint32_t layers) {
    return (struct mfcs_texture){
        .handle = att->handle,
        .offset = att->offset,
        .width = att->width,
        .height = att->height,
        .pitch = att->pitch,
        .pixel_format = att->pixel_format,
        .kind = layers > 1u ? MFCS_TEX_2D_ARRAY : MFCS_TEX_2D,
        .layers = layers > 1u ? layers : 1u,
    };
}

bool mali_upload_fallback_att(struct mali_ctx *ctx, struct pipe_resource *dst,
                              const struct mfrp_attachment *att, uint32_t layers) {
    if (att->pixel_format == 253u) return copy_stencil(ctx, dst, att, layers, true);
    const struct mfcs_texture mt = attachment_texture(att, layers);
    return upload(ctx, dst, &mt, layers > 1u ? att->layer_stride : 0u);
}

bool mali_readback_fallback_att(struct mali_ctx *ctx, struct pipe_resource *src,
                                const struct mfrp_attachment *att, uint32_t layers) {
    if (att->pixel_format == 253u) return copy_stencil(ctx, src, att, layers, false);
    const struct mfcs_texture mt = attachment_texture(att, layers);
    return readback(ctx, src, &mt, layers > 1u ? att->layer_stride : 0u);
}

/* ---- Stage Resource Binding (UBOs, SSBOs, Sampler Views, Samplers, Storage Images) ---- */

static unsigned map_mtl_swizzle(uint8_t sw, unsigned base_sw) {
    switch (sw) {
    case 0u:
        return PIPE_SWIZZLE_0;
    case 1u:
        return PIPE_SWIZZLE_1;
    case 2u:
        return PIPE_SWIZZLE_X;
    case 3u:
        return PIPE_SWIZZLE_Y;
    case 4u:
        return PIPE_SWIZZLE_Z;
    case 5u:
        return PIPE_SWIZZLE_W;
    default:
        return base_sw;
    }
}

static bool stage_push_tmp_res(struct mali_stage_bound *bound, struct pipe_resource *res, char *err,
                               size_t err_size) {
    if (bound->tmp_res_count >= MALI_STAGE_MAX_TMP_RES) {
        pipe_resource_reference(&res, NULL);
        if (err && err_size) snprintf(err, err_size, "stage resource binding limit exceeded");
        return false;
    }
    bound->tmp_res[bound->tmp_res_count++] = res;
    return true;
}

bool mali_bind_stage_resources(struct mali_ctx *ctx, mesa_shader_stage stage,
                               const struct mali_air_binding_map *map, const struct mf_air_info *info,
                               const struct mfcs_buffer *buffers, const struct mfcs_texture *textures,
                               const struct mfcs_sampler *samplers, const void *param_ubo,
                               size_t param_ubo_size, struct mali_stage_bound *bound, char *err,
                               size_t err_size) {
    memset(bound, 0, sizeof(*bound));
    struct pipe_context *pipe = ctx->pipe;

    if (map->param_ubo_idx >= 0 && !param_ubo) {
        if (err && err_size)
            snprintf(err, err_size, "shader needs a parameter block this stage does not have");
        return false;
    }

    /* 1. UBOs (dense 0..map->ubo_count-1) */
    for (unsigned u = 0u; u < map->ubo_count; ++u) {
        struct pipe_constant_buffer cb;
        memset(&cb, 0, sizeof(cb));
        const uint8_t mslot = map->ubo_metal_slot[u];
        if (mslot == MALI_AIR_PARAM_SLOT) {
            cb.user_buffer = param_ubo;
            cb.buffer_size = (unsigned)param_ubo_size;
        } else if (mslot < MFCS_MAX_BUFFERS && buffers) {
            const struct mfcs_buffer *b = &buffers[mslot];
            if (b->bytes && b->bytes_len) {
                cb.user_buffer = b->bytes;
                cb.buffer_size = b->bytes_len;
            } else if (b->handle) {
                uint64_t need = (uint64_t)b->offset + (b->size ? b->size : 4096u);
                struct pipe_resource *res = mali_wrap_buffer(ctx, b->handle, need, true);
                if (!res) {
                    if (err && err_size) snprintf(err, err_size, "UBO buffer(%u) import failed", mslot);
                    return false;
                }
                if (b->offset >= res->width0 || !stage_push_tmp_res(bound, res, err, err_size)) {
                    if (b->offset >= res->width0) {
                        pipe_resource_reference(&res, NULL);
                        if (err && err_size)
                            snprintf(err, err_size, "UBO buffer(%u) offset out of bounds", mslot);
                    }
                    return false;
                }
                cb.buffer = res;
                cb.buffer_offset = b->offset;
                cb.buffer_size = b->size ? b->size : (res->width0 - b->offset);
            }
        }
        pipe->set_constant_buffer(pipe, stage, u, &cb);
        bound->ubo_count = u + 1u;
    }

    /* 2. SSBOs (dense 0..map->ssbo_count-1) */
    if (map->ssbo_count > 0u) {
        struct pipe_shader_buffer ssbos[MALI_AIR_MAX_SSBOS];
        memset(ssbos, 0, sizeof(ssbos));
        for (unsigned s = 0u; s < map->ssbo_count; ++s) {
            const uint8_t mslot = map->ssbo_metal_slot[s];
            if (mslot >= MFCS_MAX_BUFFERS || !buffers) continue;
            const struct mfcs_buffer *b = &buffers[mslot];
            if (b->bytes && b->bytes_len) {
                struct pipe_resource *up = NULL;
                unsigned off = 0u;
                u_upload_data_ref(pipe->stream_uploader, 0, b->bytes_len, 16, b->bytes, &off, &up);
                if (!up) {
                    if (err && err_size) snprintf(err, err_size, "SSBO setBytes upload failed");
                    return false;
                }
                if (!stage_push_tmp_res(bound, up, err, err_size)) return false;
                ssbos[s].buffer = up;
                ssbos[s].buffer_offset = off;
                ssbos[s].buffer_size = b->bytes_len;
            } else if (b->handle) {
                uint64_t need = (uint64_t)b->offset + (b->size ? b->size : 4096u);
                struct pipe_resource *res = mali_wrap_buffer(ctx, b->handle, need, true);
                if (!res) {
                    if (err && err_size) snprintf(err, err_size, "SSBO buffer(%u) import failed", mslot);
                    return false;
                }
                if (b->offset >= res->width0 || !stage_push_tmp_res(bound, res, err, err_size)) {
                    if (b->offset >= res->width0) {
                        pipe_resource_reference(&res, NULL);
                        if (err && err_size)
                            snprintf(err, err_size, "SSBO buffer(%u) offset out of bounds", mslot);
                    }
                    return false;
                }
                ssbos[s].buffer = res;
                ssbos[s].buffer_offset = b->offset;
                ssbos[s].buffer_size = b->size ? b->size : (res->width0 - b->offset);
            }
        }
        pipe->set_shader_buffers(pipe, stage, 0, map->ssbo_count, ssbos, map->ssbo_write_mask);
        bound->ssbo_count = map->ssbo_count;
    }

    /* 3. Sampled textures (sampler views, slots 0..15) */
    uint32_t tex_mask = map->texture_mask;
    unsigned max_tex = 0u;
    for (unsigned t = 0u; t < MFCS_MAX_TEXTURES; ++t) {
        if (!(tex_mask & (1u << t))) continue;
        max_tex = t + 1u;
        if (!textures || !textures[t].handle) continue;
        const struct mfcs_texture *mt = &textures[t];
        bool zc = false;
        struct pipe_resource *res = mali_wrap_texture_2d(ctx, mt, &zc);
        if (!res) {
            if (err && err_size)
                snprintf(err, err_size, "texture(%u) pf=%u %ux%u unsupported", t, mt->pixel_format, mt->width,
                         mt->height);
            return false;
        }
        if (!stage_push_tmp_res(bound, res, err, err_size)) return false;
        if (!zc && !mali_upload_fallback_tex(ctx, res, mt)) {
            if (err && err_size) snprintf(err, err_size, "texture(%u) staging failed", t);
            return false;
        }

        struct pipe_sampler_view tmpl;
        u_sampler_view_default_template(&tmpl, res, res->format);
        tmpl.target = res->target;
        tmpl.u.tex.first_level = 0u;
        tmpl.u.tex.last_level = res->last_level;
        tmpl.u.tex.first_layer = 0u;
        tmpl.u.tex.last_layer = (res->target == PIPE_TEXTURE_3D) ? 0u : (res->array_size - 1u);
        if (mt->swizzle && mt->swizzle != MFCS_SWIZZLE_IDENTITY) {
            tmpl.swizzle_r = map_mtl_swizzle((uint8_t)(mt->swizzle & 0xFFu), tmpl.swizzle_r);
            tmpl.swizzle_g = map_mtl_swizzle((uint8_t)((mt->swizzle >> 8) & 0xFFu), tmpl.swizzle_g);
            tmpl.swizzle_b = map_mtl_swizzle((uint8_t)((mt->swizzle >> 16) & 0xFFu), tmpl.swizzle_b);
            tmpl.swizzle_a = map_mtl_swizzle((uint8_t)((mt->swizzle >> 24) & 0xFFu), tmpl.swizzle_a);
        }
        bound->views[t] = pipe->create_sampler_view(pipe, res, &tmpl);
        if (!bound->views[t]) {
            if (err && err_size) snprintf(err, err_size, "texture(%u) view failed", t);
            return false;
        }
        bound->view_count = t + 1u;
    }
    if (max_tex > 0u) {
        pipe->set_sampler_views(pipe, stage, 0, max_tex, 0, bound->views);
        bound->view_count = max_tex;
    }

    /* 4. Samplers: 0..15 argument slots + 16..23 AIR inline constexpr samplers. */
    struct pipe_sampler_state samp_vals[MFCS_MAX_SAMPLERS + MF_AIR_MAX_INLINE_SAMPLERS];
    const struct pipe_sampler_state *samp_ptrs[MFCS_MAX_SAMPLERS + MF_AIR_MAX_INLINE_SAMPLERS];
    unsigned max_samp = 0u;
    for (unsigned s = 0u; s < MFCS_MAX_SAMPLERS; ++s) {
        const struct mfcs_sampler *ms = samplers ? &samplers[s] : NULL;
        if ((map->sampler_mask & (1u << s)) && ms && ms->valid) {
            bool zero = ms->addr_s == MFCS_ADDR_CLAMP_ZERO || ms->addr_t == MFCS_ADDR_CLAMP_ZERO ||
                        ms->addr_r == MFCS_ADDR_CLAMP_ZERO;
            bool border = ms->addr_s == MFCS_ADDR_CLAMP_BORDER || ms->addr_t == MFCS_ADDR_CLAMP_BORDER ||
                          ms->addr_r == MFCS_ADDR_CLAMP_BORDER;
            if (ms->mip > 2u || ms->compare > 7u || ms->border > MFCS_BORDER_OPAQUE_WHITE ||
                ms->addr_s > MFCS_ADDR_CLAMP_BORDER || ms->addr_t > MFCS_ADDR_CLAMP_BORDER ||
                ms->addr_r > MFCS_ADDR_CLAMP_BORDER || (zero && border && ms->border)) {
                if (err && err_size) snprintf(err, err_size, "unsupported sampler %u", s);
                return false;
            }
        }
        mali_fill_sampler_state(ms, &samp_vals[s]);
        samp_ptrs[s] = &samp_vals[s];
        if (map->sampler_mask & (1u << s)) max_samp = s + 1u;
    }
    if (info && info->inline_sampler_count > 0u) {
        for (unsigned k = 0u; k < info->inline_sampler_count && k < MF_AIR_MAX_INLINE_SAMPLERS; ++k) {
            struct mfcs_sampler dec;
            mali_decode_inline_sampler(info->inline_sampler_bits[k], &dec);
            unsigned idx = MF_AIR_INLINE_SAMPLER_BASE + k;
            mali_fill_sampler_state(&dec, &samp_vals[idx]);
            samp_ptrs[idx] = &samp_vals[idx];
            if (idx + 1u > max_samp) max_samp = idx + 1u;
        }
    }
    if (max_samp > 0u) {
        cso_set_samplers(ctx->cso, stage, max_samp, samp_ptrs);
        bound->sampler_count = max_samp;
    }

    /* 5. Storage images (texture.write), one for each mip level that the shader names */
    if (map->image_count != 0u) {
        struct pipe_resource *used[MFCS_MAX_TEXTURES] = {0};
        for (unsigned i = 0u; i < MFCS_MAX_TEXTURES; ++i) {
            if (!(map->image_mask & (1u << i))) continue;
            if (!textures || !textures[i].handle) {
                if (err && err_size) snprintf(err, err_size, "missing storage image %u", i);
                return false;
            }
            const struct mfcs_texture *mt = &textures[i];
            bool zc = false;
            struct pipe_resource *res = mali_wrap_texture_2d(ctx, mt, &zc);
            if (!res) {
                if (err && err_size)
                    snprintf(err, err_size, "storage image(%u) pf=%u unsupported", i, mt->pixel_format);
                return false;
            }
            if (!stage_push_tmp_res(bound, res, err, err_size)) return false;
            if (!zc) {
                if (stage != MESA_SHADER_COMPUTE || !mali_upload_fallback_tex(ctx, res, mt)) {
                    if (err && err_size) snprintf(err, err_size, "storage image(%u) staging failed", i);
                    return false;
                }
                bound->fallback_images[i] = res;
                bound->fallback_image_mask |= 1u << i;
            }
            used[i] = res;
        }

        struct pipe_image_view imgs[MALI_AIR_MAX_IMAGES];
        memset(imgs, 0, sizeof(imgs));
        for (unsigned i = 0u; i < map->image_count; ++i) {
            struct pipe_resource *res = used[map->image[i].texture];
            const unsigned level = map->image[i].level;
            /* The GPU drops writes through an empty descriptor, as Metal does for a level that isn't there. */
            if (level > res->last_level) continue;
            imgs[i].resource = res;
            imgs[i].format = res->format;
            imgs[i].access = PIPE_IMAGE_ACCESS_READ | PIPE_IMAGE_ACCESS_WRITE;
            imgs[i].shader_access = PIPE_IMAGE_ACCESS_READ | PIPE_IMAGE_ACCESS_WRITE;
            imgs[i].u.tex.level = (uint8_t)level;
            imgs[i].u.tex.first_layer = 0u;
            imgs[i].u.tex.last_layer = (res->target == PIPE_TEXTURE_3D) ? (u_minify(res->depth0, level) - 1u)
                                                                        : (res->array_size - 1u);
        }
        pipe->set_shader_images(pipe, stage, 0, map->image_count, 0, imgs);
        bound->image_count = map->image_count;
    }
    return true;
}

void mali_unbind_stage_resources(struct mali_ctx *ctx, mesa_shader_stage stage,
                                 struct mali_stage_bound *bound) {
    struct pipe_context *pipe = ctx->pipe;
    for (unsigned u = 0u; u < bound->ubo_count; ++u)
        pipe->set_constant_buffer(pipe, stage, u, NULL);
    if (bound->ssbo_count) pipe->set_shader_buffers(pipe, stage, 0, bound->ssbo_count, NULL, 0u);
    if (bound->view_count) {
        pipe->set_sampler_views(pipe, stage, 0, 0, bound->view_count, NULL);
        for (unsigned i = 0u; i < bound->view_count; ++i)
            pipe_sampler_view_reference(&bound->views[i], NULL);
    }
    if (bound->image_count) pipe->set_shader_images(pipe, stage, 0, 0, bound->image_count, NULL);
    for (unsigned i = 0u; i < bound->tmp_res_count; ++i)
        pipe_resource_reference(&bound->tmp_res[i], NULL);
    memset(bound, 0, sizeof(*bound));
}

static int reclaim(void *arg) {
    struct mali_ctx *ctx = arg;
    if (pthread_mutex_trylock(&ctx->lock) != 0) return 0;
    int freed = mali_cache_reclaim(ctx);
    pthread_mutex_unlock(&ctx->lock);
    return freed;
}

int mfrp_reclaim(void) {
    if (mali_gpu_child() || mali_gpu_owner() || !g_mali.initialized) return 0;
    mali_batch_drain();
    int freed = mali_gpu_call(reclaim, &g_mali);
    mfrp_desktop_barrier();
    if (malum_drm_idle()) freed = 0;
    return freed;
}
