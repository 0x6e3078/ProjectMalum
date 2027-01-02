// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include "mali_batch.h"
#include "../../../rk3588_mali_uapi.h"

#define MALUM_GPU_CLEAN_TEXTURE_ONCE 1

enum {
    MALUM_GPU_HAS_V3D_RENDERER = 0,
    MALUM_GPU_BINDS_BY_HANDLE = 1,
    MALUM_GPU_REQUIRE_REGISTRY_ID = 1,
    MALUM_GPU_VM_LIMIT = 1u << 30,
    MALUM_GPU_BUFFER_LIMIT = MALUM_MALI_MAX_BO_BYTES,
    MALUM_GPU_HAS_TFU = 0,
    MALUM_GPU_HAS_COMPOSITOR = 0,
    MALUM_GPU_HAS_PASS_MERGE = 0,
    MALUM_GPU_HAS_PASS_SPLIT = 0,
    MALUM_GPU_HAS_TILE_OPT = 0,
    MALUM_GPU_NEEDS_EXACT_SAMPLING = 0,
    MALUM_GPU_HAS_UIF_SHADOWS = 0,
    MALUM_GPU_HAS_IOKIT_DIAG = 0,
    MALUM_GPU_HAS_COMBINED_DS_TEXTURE = 0,
    MALUM_GPU_MAX_SAMPLE_COUNT = 1,
    MALUM_GPU_MAX_COMPUTE_THREADS = 0, // Query mfcs_pipeline_max_threads.
    MALUM_GPU_WS_BUFFERS_IN_BO = 1,
    MALUM_GPU_CACHES_BUFFER_BOS = 1,
    MALUM_GPU_ORDERED_MIRRORS = 1,
    MALUM_GPU_CLIENT_WAIT_WRITES_ONLY = 1,
    MALUM_GPU_WS_COMPILE_THREADS = 2u,
    MALUM_GPU_BACKEND_ORDERS_CS_SYNC = 1,
    MALUM_GPU_CS_QUEUE_GPU_BUFFERS = MALI_QUEUE_GPU_BUFFERS,
};

// The binding field that identifies GPU storage for a texture.
static inline uint32_t malum_gpu_storage(uint32_t handle, uint32_t va) {
    return handle;
}

// Placement policy, not a hardware limit. Small render targets also need a BO.
#define MALUM_GPU_WS_TEXTURE_IN_BO(pf, levels, w, h, bytes, usage)                                           \
    ((((w) >= 4 && (h) >= 4) || ((usage) & 4u)) && (bytes) <= 40u * 1024u * 1024u)

static inline void malum_gpu_batch_prepare(struct mfrp_pass *pass) {
    mali_batch_prepare(pass);
}

static inline void malum_gpu_batch_enqueue(struct mfrp_pass *pass, struct mfrp_ticket *ticket) {
    mali_batch_enqueue(pass, ticket);
}

static inline void malum_gpu_batch_commit(struct mfrp_ticket *ticket) {
    mali_batch_commit(ticket);
}
