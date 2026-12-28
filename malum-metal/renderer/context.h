#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "../../drivers/v3d71/v3d_jobs.h"

typedef struct {
    uint32_t handle, gpuVa;
    uint64_t size;
    uint8_t *cpu;
} MalumGpuBuffer;

typedef struct {
    uint8_t *base, *cur;
    uint32_t gpuBase, cap;
} MalumCommandStream;

typedef struct {
    uint32_t address, handle;
    size_t width, height, pitch; // validate host dimensions before packet encoding
    uint32_t clear;
    bool load, depth;
} MalumRenderTarget;

// This is the entire lifetime of one render pass. Starting a new target
// resets its streams, cursors and referenced buffers together.
typedef struct {
    MalumRenderTarget target;
    MalumCommandStream binning, rendering;
    uint32_t indirect_bytes, vertex_bytes;
    uint32_t dependencies[28], dependency_count;
    uint32_t draws;
    bool active;
} MalumRenderPass;

typedef struct {
    mach_port_t conn;
    bool initialized, draw_index_record;
    MalumGpuBuffer programs, tiles, tile_state;
    MalumGpuBuffer binning, rendering, indirect, vertices;
    MalumRenderPass pass;
    struct {
        uint64_t passes, draws, dispatches, microseconds;
    } stats;
} MalumRenderer;

static inline float malum_half_width(const MalumRenderer *ctx) {
    return ctx->pass.target.width * .5f;
}

static inline float malum_half_height(const MalumRenderer *ctx) {
    return ctx->pass.target.height * .5f;
}
