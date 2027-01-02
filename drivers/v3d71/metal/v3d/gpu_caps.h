#pragma once
#include <stddef.h>
#include <stdint.h>

// Mali alone needs extra texture ivars to record cache maintenance.
#define MALUM_GPU_CLEAN_TEXTURE_ONCE 0

// Capabilities of the V3D 7.1 back end and hardware. Each constant lets the compiler drop
// paths that a GPU without that feature cannot reach, leaving the V3D object code unchanged.
enum {
    MALUM_GPU_HAS_V3D_RENDERER = 1,
    MALUM_GPU_BINDS_BY_HANDLE = 0,
    MALUM_GPU_REQUIRE_REGISTRY_ID = 0,
    MALUM_GPU_VM_LIMIT = 0,
    MALUM_GPU_BUFFER_LIMIT = 0,
    MALUM_GPU_HAS_TFU = 1,
    MALUM_GPU_HAS_COMPOSITOR = 1,
    MALUM_GPU_HAS_PASS_MERGE = 1,
    MALUM_GPU_HAS_PASS_SPLIT = 1,
    MALUM_GPU_HAS_TILE_OPT = 1,
    MALUM_GPU_NEEDS_EXACT_SAMPLING = 1,
    MALUM_GPU_HAS_UIF_SHADOWS = 1,
    MALUM_GPU_HAS_IOKIT_DIAG = 1,
    MALUM_GPU_HAS_COMBINED_DS_TEXTURE = 1,
    MALUM_GPU_MAX_SAMPLE_COUNT = 4u,
    // Fixed max threads per threadgroup; 0 queries mfcs_pipeline_max_threads(NULL) at run time.
    MALUM_GPU_MAX_COMPUTE_THREADS = 1024u,
    // WindowServer buffers live in host RAM on V3D so its CPU compositor can read them directly.
    MALUM_GPU_WS_BUFFERS_IN_BO = 0,
    // Whether the back end caches wrapped buffer BOs and needs mfcs_invalidate_bo() on buffer release.
    MALUM_GPU_CACHES_BUFFER_BOS = 0,
    // Whether mirror uploads must always wait on queued reads and note exact ranges on WS passes.
    MALUM_GPU_ORDERED_MIRRORS = 0,
    // Whether client CPU access to a non-IOSurface BO waits only for queued GPU writes.
    MALUM_GPU_CLIENT_WAIT_WRITES_ONLY = 0,
    // WindowServer background shader compile threads (V3D uses 1 on 4-core Pi 5).
    MALUM_GPU_WS_COMPILE_THREADS = 1u,
    // Whether the back end's owner thread orders compute cache sync with preceding render passes.
    MALUM_GPU_BACKEND_ORDERS_CS_SYNC = 0,
    // mfcs_bindings.queue_behind value when all compute buffers are GPU BOs without mirrors (0 = off).
    MALUM_GPU_CS_QUEUE_GPU_BUFFERS = 0,
};

// The binding field that identifies GPU storage for a texture.
static inline uint32_t malum_gpu_storage(uint32_t handle, uint32_t va) {
    return va;
}

// Keep the Pi's placement expression intact, including the lazy usage query for
// RG8, R16 and RG16 recording targets. Only usage may have side effects.
#define MALUM_GPU_WS_TEXTURE_IN_BO(pf, levels, w, h, bytes, usage)                                           \
    (((levels) > 1 && (bytes) <= 40u * 1024u * 1024u) ||                                                     \
     (((pf) == 80u || (pf) == 81u || (pf) == 70u || (pf) == 71u || (pf) == 554u || (pf) == 555u ||           \
       (pf) == 115u) &&                                                                                      \
      (w) >= 64 && (h) >= 64 && (bytes) <= 40u * 1024u * 1024u) ||                                           \
     ((pf) == 63u /* RG16Uint render targets */ && (w) >= 8 && (h) >= 8 &&                                   \
      (bytes) <= 16u * 1024u * 1024u) ||                                                                     \
     (((pf) == 1u || (pf) == 10u || (pf) == 11u) && (w) >= 8 && (h) >= 8 &&                                  \
      (bytes) <= 4u * 1024u * 1024u) ||                                                                      \
     (((pf) == 30u || (pf) == 20u || (pf) == 60u) && ((usage) & 4u) && (w) >= 8 && (h) >= 8 &&               \
      (bytes) <= 40u * 1024u * 1024u))

struct mfrp_pass;
struct mfrp_ticket;
extern void mfrp_enqueue(struct mfrp_pass *pass, struct mfrp_ticket *ticket);

// Multi-pass batching for desktop command buffers. V3D submits each pass on its own.
static inline void malum_gpu_batch_prepare(struct mfrp_pass *pass) {
    (void)pass;
}

static inline void malum_gpu_batch_enqueue(struct mfrp_pass *pass, struct mfrp_ticket *ticket) {
    mfrp_enqueue(pass, ticket);
}

static inline void malum_gpu_batch_commit(struct mfrp_ticket *ticket) {
    (void)ticket;
}
