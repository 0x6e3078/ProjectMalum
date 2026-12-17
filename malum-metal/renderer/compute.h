#pragma once
#include "draw.h"
#include "resources.h"

#include <broadcom/common/v3d_csd.h>

// The built-in fill and SAXPY shaders use 64 invocations per group,
// in four SIMD16 batches. V3D 7.1.7 expects the actual batch count.
static inline MalumCsdJob malum_compute_request(uint32_t address, const MalumProgram *shader,
                                                uint32_t uniforms, uint32_t groups) {
    const unsigned workgroup = 64, batches = workgroup / 16;
    const unsigned one = 1u << V3D_CSD_CFG012_WG_COUNT_SHIFT;
    const unsigned schedule = V3D_CSD_CFG3_OVERLAP_WITH_PREV | (15u << V3D_CSD_CFG3_MAX_SG_ID_SHIFT) |
                              ((batches - 1) << V3D_CSD_CFG3_BATCHES_PER_SG_M1_SHIFT) |
                              (1u << V3D_CSD_CFG3_WGS_PER_SG_SHIFT) |
                              (workgroup << V3D_CSD_CFG3_WG_SIZE_SHIFT);
    if (shader->threads == 4) address |= V3D_CSD_CFG5_THREADING;
    if (shader->single_seg) address |= V3D_CSD_CFG5_SINGLE_SEG;
    return (MalumCsdJob){.cfg = {groups * one, one, one, schedule, groups * batches, address, uniforms}};
}

static inline bool malum_compute(MalumRenderer *ctx, bool saxpy, MalumBindings bindings, uint32_t groups,
                                 const uint32_t handles[3], uint64_t *duration) {
    if (!ctx || !ctx->initialized || !groups) return false;
    const MalumProgram *shader = saxpy ? &malum_cs_saxpy_f32 : &malum_cs_fill_u32;
    const uint32_t address = ctx->programs.gpuVa + shader->byte_offset;
    if (!address) return false;

    // Dispatch is synchronous. Borrow unused indirect space without
    // advancing the render encoder's allocation cursor.
    const uint32_t saved = ctx->pass.indirect_bytes;
    if ((uint64_t)saved + 256 > ctx->indirect.size) ctx->pass.indirect_bytes = 0;
    const uint32_t uniforms = malum_uniforms(ctx, shader, &bindings);
    ctx->pass.indirect_bytes = saved;
    if (!uniforms) return false;

    malum_buffer_action(ctx->conn, MALUM_SYNC_BUFFER, ctx->indirect.handle);
    for (unsigned i = 0; i < (saxpy ? 3u : 1u); ++i)
        if (handles[i]) malum_buffer_action(ctx->conn, MALUM_SYNC_BUFFER, handles[i]);
    const MalumCsdJob request = malum_compute_request(address, shader, uniforms, groups);
    uint64_t elapsed = 0;
    uint32_t count = 1;
    if (IOConnectCallMethod(ctx->conn, MALUM_SUBMIT_CSD, NULL, 0, &request, sizeof request, &elapsed, &count,
                            NULL, NULL) != KERN_SUCCESS)
        return false;
    if (handles[0]) malum_buffer_action(ctx->conn, MALUM_SYNC_BUFFER, handles[0]);
    ++ctx->stats.dispatches;
    ctx->stats.microseconds += elapsed;
    if (duration) *duration = elapsed;
    return true;
}
