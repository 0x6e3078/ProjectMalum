// SPDX-License-Identifier: MIT
#include "mali_scanout_internal.h"
#include "drm/malum_drm_internal.h"
#include "mali_gallium_queue.h"
#include "drm-uapi/drm_fourcc.h"
#include "panfrost/pan_resource.h"
#include "util/u_inlines.h"

struct presentation {
    const struct mali_picture *p;
    uint64_t swap;
};

static bool supported(const struct mali_picture *p) {
    const uint32_t f = p->format;
    return p->conn && p->sid && (f == 70 || f == 71 || f == 80 || f == 81 || f == 115) &&
           p->handle >= MALUM_MALI_BO_HANDLE_BASE && p->width && p->width <= 16384 && p->height &&
           p->height <= 16384 && p->pitch >= p->width * (f == 115 ? 8 : 4) &&
           (uint64_t)p->pitch * p->height <= MALUM_MALI_MAX_BO_BYTES;
}

static bool valid_plane(const uint64_t out[7], const struct mali_picture *p) {
    const uint64_t va = out[2], w = out[3], h = out[4], stride = out[5], bytes = out[6];
    return out[0] <= 1 && out[1] && va && !(va & 63) && w && w <= 16384 && h && h <= 16384 &&
           stride >= w * 4 && stride <= UINT32_MAX && stride * h <= bytes &&
           bytes <= MALUM_MALI_MAX_BO_BYTES && va <= UINT64_MAX - bytes && w * p->height == h * p->width;
}

// Panfrost keeps the BO for hazard tracking. Only the linear render attachment
// address is borrowed. No export, CPU access, checksum writes or cached plane.
static struct pipe_resource *target(struct mali_ctx *ctx, const uint64_t out[7]) {
    const struct pipe_resource tmpl = {
        .target = PIPE_TEXTURE_2D,
        .format = PIPE_FORMAT_B8G8R8A8_UNORM,
        .width0 = out[3],
        .height0 = out[4],
        .depth0 = 1,
        .array_size = 1,
        .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SHARED | PIPE_BIND_LINEAR,
    };
    struct pipe_resource *dst = ctx->screen->resource_create(ctx->screen, &tmpl);
    if (!dst) return NULL;
    struct panfrost_resource *r = pan_resource(dst);
    const struct pan_image_slice_layout *slice = &r->plane.layout.slices[0];
    if (r->modifier != DRM_FORMAT_MOD_LINEAR || !r->modifier_constant || slice->offset_B ||
        slice->tiled_or_linear.row_stride_B != out[5]) {
        pipe_resource_reference(&dst, NULL);
        return NULL;
    }
    r->image.props.crc = false;
    return dst;
}

static uint64_t draw(struct mali_ctx *ctx, const struct mali_picture *p, const uint64_t out[7]) {
    const struct mfcs_texture mt = {
        .handle = p->handle,
        .width = p->width,
        .height = p->height,
        .pitch = p->pitch,
        .pixel_format = p->format,
        .kind = MFCS_TEX_2D,
        .layers = 1,
        .levels = 1,
        .surface_id = p->sid,
        .gpu_clean = p->clean,
    };
    struct mali_job job = {0};
    mali_sync_add_texture(&job.sync, &mt, false);
    if (!mali_queue_admit(ctx, &job)) {
        mali_scanout_fallback(LOST_JOB, 0);
        return 0;
    }
    bool direct = false;
    struct pipe_resource *src = mali_wrap_texture_2d(ctx, &mt, &direct);
    struct pipe_resource *dst = direct && src ? target(ctx, out) : NULL;
    if (!dst) {
        mali_queue_cancel(ctx, &job);
        pipe_resource_reference(&src, NULL);
        mali_ctx_unlock(ctx);
        mali_scanout_fallback(IMPORT_FAILED, 0);
        return 0;
    }
    // The desktop's extended sRGB values are already encoded.
    struct pipe_blit_info blit = {0};
    blit.src.resource = src;
    blit.src.format = p->format == 81   ? PIPE_FORMAT_B8G8R8A8_UNORM
                      : p->format == 71 ? PIPE_FORMAT_R8G8B8A8_UNORM
                                        : src->format;
    blit.src.box = (struct pipe_box){.width = p->width, .height = p->height, .depth = 1};
    blit.dst.resource = dst;
    blit.dst.format = dst->format;
    blit.dst.box = (struct pipe_box){.width = dst->width0, .height = dst->height0, .depth = 1};
    blit.mask = PIPE_MASK_RGBA;
    blit.filter = p->width == dst->width0 ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
    const uint64_t before = malum_drm_stream_sequence();
    struct panfrost_resource *r = pan_resource(dst);
    const uint64_t saved = r->plane.base;
    r->plane.base = out[2];
    ctx->pipe->blit(ctx->pipe, &blit);
    mali_queue_submit(ctx, &job, NULL);
    r->plane.base = saved; // Flush has encoded the address. Do not expose it during recovery.
    mali_ctx_unlock(ctx);
    const bool ok = mali_queue_wait(ctx, &job);
    const bool finished = mali_queue_finish(ctx, &job);
    const uint64_t seq = malum_drm_stream_sequence();
    pipe_resource_reference(&src, NULL);
    pipe_resource_reference(&dst, NULL);
    if (!ok || !finished || job.lost || !seq || seq == before) {
        mali_scanout_fallback(LOST_JOB, 0);
        return 0;
    }
    return seq;
}

static kern_return_t finish(uint32_t conn, uint64_t ticket, uint64_t seq) {
    const uint64_t in[] = {ticket, seq};
    return malum_drm_call_scalar(conn, MALUM_MALI_FINISH_SCANOUT, in, 2, NULL, NULL);
}

// One replay turn spans acquisition through revoke. Older streams must be
// finished before acquiring, even when they do not touch this IOSurface.
static int present(void *arg) {
    const struct presentation *d = arg;
    const struct mali_picture *p = d->p;
    struct mali_ctx *ctx = mali_ctx_get();
    if (ctx->conn != p->conn || g_malum_drm_conn != p->conn) return 0;
    mali_queue_wait_submitted();
    uint64_t out[7] = {0};
    uint32_t n = 7;
    kern_return_t kr = malum_drm_call_scalar(p->conn, MALUM_MALI_ACQUIRE_SCANOUT, &d->swap, 1, out, &n);
    if (kr) {
        mali_scanout_fallback(ACQUIRE_FAILED, kr);
        return -1;
    }
    uint64_t seq = 0;
    if (n != 7 || !valid_plane(out, p))
        mali_scanout_fallback(BAD_PLANE, 0);
    else
        seq = draw(ctx, p, out);
    if (seq) {
        kr = finish(p->conn, out[1], seq);
        if (!kr) return 1;
        mali_scanout_fallback(FINISH_FAILED, kr);
        // Busy rejects entry before consuming the ticket. Never replay a flip.
        if (kr != kIOReturnBusy) return -1;
    }
    if (out[1]) {
        kr = finish(p->conn, out[1], 0);
        if (kr) mali_scanout_fallback(CANCEL_FAILED, kr);
    }
    return -1;
}

void mali_picture_show(const struct mali_picture *p, uint64_t swap) {
    if (!supported(p) || !swap) {
        mali_scanout_fallback(UNSUPPORTED, 0);
        return;
    }
    struct presentation d = {p, swap};
    if (!mali_ctx_init(p->conn) || !mali_gpu_call(present, &d)) mali_scanout_fallback(WRONG_CONTEXT, 0);
}
