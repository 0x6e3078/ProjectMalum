#pragma once
#include "blit.h"
#include "renderer/geometry.h"
#include "renderer/pass.h"

// A fixed compositor pass can accumulate quads until its target changes
// or the pre-sync list needs room for another group of buffer handles.
typedef struct {
    int pipeline;
    uint32_t alpha_offset;
    MalumQuadUniforms constants;
} MalumDesktopInput;

static inline bool malum_desktop_input(MalumDesktopInput *input, MalumBitmap src, MalumCoverage alpha,
                                       MalumBitmap dst, MalumLayer area) {
    if (dst.format != 80 || dst.pitch % 4 || area.width < 4 || area.height < 4) return false;
    unsigned unit = 4;
    int pipe;
    uint32_t plane = 0;
    switch (src.format) {
    case 80:
    case 81:
        pipe = MALUM_QUAD_BGRA;
        break;
    case 115:
        pipe = MALUM_QUAD_HALF;
        unit = 8;
        break;
    case 1:
    case 10:
    case 11:
        pipe = MALUM_QUAD_MASK;
        unit = 1;
        break;
    case 550:
    case 551: {
        const uintptr_t start = (uintptr_t)src.base, mask = (uintptr_t)alpha.base;
        if (mask <= start) return false;
        // Keep the existing single-plane dispatch above the offset limit.
        if (mask - start < 64 * 1024 * 1024) plane = (uint32_t)(mask - start);
        pipe = MALUM_QUAD_XR;
        break;
    }
    case 554:
    case 555:
        pipe = MALUM_QUAD_XR;
        break;
    default:
        return false;
    }
    if (src.pitch % unit) return false;
    *input = (MalumDesktopInput){.pipeline = pipe,
                                 .alpha_offset = plane,
                                 .constants = {.w = (uint32_t)src.width,
                                               .h = (uint32_t)src.height,
                                               .pitchU32 = (uint32_t)(src.pitch / unit),
                                               .flags = plane != 0,
                                               .pitch1Bytes = (uint32_t)alpha.pitch}};
    return true;
}

typedef struct {
    MalumRenderer *engine;
    bool active;
    uint64_t elapsed;
} MalumDesktopPass;

static inline void malum_desktop_flush(MalumDesktopPass *pass) {
    if (!pass->active || !pass->engine->pass.active) return;
    uint64_t time = 0;
    if (malum_end_pass(pass->engine, &time)) pass->elapsed += time;
    pass->active = false;
}

static inline bool malum_desktop_draw(MalumDesktopPass *pass, MalumBitmap target, uint32_t dst,
                                      uint32_t target_handle, const MalumDesktopInput *input, uint32_t src,
                                      uint32_t source_handle, MalumLayer area, MalumClip clip) {
    if (clip.right > target.width) clip.right = target.width;
    if (clip.bottom > target.height) clip.bottom = target.height;
    if (clip.left >= clip.right || clip.top >= clip.bottom) return true;
    if (!dst || !src) return false;

    const bool full = !area.x && !area.y && area.width == target.width && area.height == target.height &&
                      !clip.left && !clip.top && clip.right == target.width && clip.bottom == target.height;
    const MalumRenderTarget output = {
        .address = dst,
        .handle = target_handle,
        .width = target.width,
        .height = target.height,
        .pitch = target.pitch,
        .clear = 0xff000000,
        .load = !full,
    };
    MalumRenderer *ctx = pass->engine;
    if (!malum_same_storage(ctx->pass.target, output) || ctx->pass.dependency_count >= 24)
        malum_desktop_flush(pass);
    if (!pass->active || !ctx->pass.active) {
        if (!malum_begin_pass(ctx, output)) return false;
        pass->active = true;
    }
    malum_clip(ctx, clip.left, clip.top, clip.right - clip.left, clip.bottom - clip.top);

    const MalumQuad quad = {area.x, area.y, area.width, area.height, 0, 0, 1, 1, 1, 1, 1, 1};
    const MalumBindings bindings = {(const uint32_t *)&input->constants,
                                    {src, input->alpha_offset ? src + input->alpha_offset : 0}};
    return malum_draw_quad(ctx, input->pipeline, quad, bindings, source_handle, !full || ctx->pass.draws);
}
