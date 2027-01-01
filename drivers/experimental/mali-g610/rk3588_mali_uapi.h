// SPDX-License-Identifier: MIT
#pragma once
/* What programs use to talk to the Mali-G610 driver. Change the version with every incompatible change:
 * it is part of the type that a program passes to IOServiceOpen(). Versions 1 and 2 were never in main.
 * The selectors 0x105 to 0x108 are retired. 0x10D and 0x111 to 0x11A are taken by desktop code that
 * is not in main yet. */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MALUM_MALI_ABI_VERSION = 3u,
    MALUM_MALI_MAX_BO_BYTES = 256u * 1024u * 1024u,
    MALUM_MALI_MAX_CALL_BYTES = 4u * 1024u * 1024u,
    MALUM_MALI_MAX_TIMEOUT_US = 5000000u,
    MALUM_MALI_BO_HANDLE_BASE = 0x1000u,
    MALUM_MALI_HEAP_MIN_CHUNK = 128u * 1024u,
    MALUM_MALI_HEAP_MAX_CHUNK = 8u * 1024u * 1024u,
    MALUM_MALI_HEAP_MAX_CHUNKS = 128u,
    MALUM_MALI_MAX_WAIT_SURFACES = 32u,
    MALUM_MALI_CLIENT_TYPE_BASE = 0x4D414C00u, /* 'MAL\0' | ABI version in low 8 bits */
    MALUM_MALI_CLIENT_TYPE = MALUM_MALI_CLIENT_TYPE_BASE | MALUM_MALI_ABI_VERSION,
};

static inline int malum_mali_client_type_matches(uint32_t type) {
    return type == MALUM_MALI_CLIENT_TYPE;
}

/* Mali-G610 IOKit externalMethod selectors on MalumRk3588Accelerator.
 *
 * Any thread of the program can call at any time. One call at a time per connection; the others wait for their turn.
 * Streams, SURFACE_WAIT and WAIT_SWAP run beside them, one stream at a time. What takes memory away from the GPU (an
 * unmap, FINISH_SCANOUT, a tiler heap that is made or destroyed) waits for the stream that runs and goes before the next.
 *
 * A connection can have 1 GiB mapped with VM_BIND, or less if the addresses are far apart: kIOReturnNoMemory. All
 * connections of a program together get half of memory_bytes in MalumMaliPanthorInfo. The last 1/64 of memory_bytes is
 * kept for heaps that grow. */
enum MalumMaliMethod {
    MALUM_MALI_GET_INFO = 0x100u,
    /* scalarIn = { size_bytes, flags } -> scalarOut = { handle, gpu_va, aligned_size } */
    MALUM_MALI_BO_ALLOC = 0x101u,
    /* scalarIn = { iosurface_id, flags } -> scalarOut = { handle, gpu_va, aligned_size } */
    MALUM_MALI_BO_IMPORT_IOSURFACE = 0x102u,
    /* scalarIn = { handle } */
    MALUM_MALI_BO_FREE = 0x103u,
    /* scalarIn = { handle, offset, length, sync_op } */
    MALUM_MALI_BO_SYNC = 0x104u,
    /* scalarIn = { chunk_size, initial_chunks, max_chunks, target_in_flight }
     * -> scalarOut = { heap_handle, heap_ctx_gpu_va, first_chunk_gpu_va } */
    MALUM_MALI_HEAP_CREATE = 0x109u,
    /* scalarIn = { heap_handle } */
    MALUM_MALI_HEAP_DESTROY = 0x10Au,
    /* structOut = MalumMaliPanthorInfo */
    MALUM_MALI_GET_PANTHOR_INFO = 0x10Bu,
    /* structIn = MalumMaliVmBind */
    MALUM_MALI_VM_BIND = 0x10Cu,
    /* structIn = MalumMaliStreamSubmit -> scalarOut = { seqno, elapsed_us }
     * The time limit also runs while other programs keep the GPU busy, so a short one can end a stream that did nothing
     * wrong.
     * The registers stay from one stream to the next. They are lost if a stream fails or times out, or if the GPU was
     * reset in between. The latter is reported once, with kIOReturnAborted, and the stream didn't run. In each case
     * set the registers again and create the heaps again. */
    MALUM_MALI_SUBMIT_STREAM = 0x10Eu,
    /* structIn = MalumMaliSurfaceWriting */
    MALUM_MALI_SURFACE_WRITING = 0x10Fu,
    /* structIn = MalumMaliSurfaceWait */
    MALUM_MALI_SURFACE_WAIT = 0x110u,

    /* WindowServer only. WAIT_SWAP may run beside a submission.
     * {previous sequence, timeout_us (0 polls, <= MAX_TIMEOUT_US)} -> {sequence, IOSurface ID}.
     * Timeout if unchanged, also in standby. One presenter waits for whole-surface offers. Asking for
     * the next sequence declines an unclaimed offer. After 100 ms without a claim, or on decline,
     * SwapSubmit tries the BGRA8 copy. A held offer times out 1 s from the start without a copy.
     * The owner must still finish or close to release the bank. */
    MALUM_MALI_WAIT_SWAP = 0x11Bu,
    /* {expected swap sequence (0 for direct)} -> {plane, ticket, gpu_va, width, height, stride, bytes}.
     * Linear BGRA8, writable NC, valid until finish on this connection. No VM_BIND or CPU map.
     * Busy if reserved or direct during an offer, Aborted on stale swap, NotReady in standby, Offline without HDMI. */
    MALUM_MALI_ACQUIRE_SCANOUT = 0x11Cu,
    /* {ticket, last SUBMIT_STREAM seqno since acquire (0 cancels)} -> no output.
     * A matching ticket is consumed even on failed presentation. Any lost job invalidates
     * the frame. Success for a nonzero seqno means that the flip is loaded. It shows at the
     * next frame start, and the next ACQUIRE_SCANOUT waits for that. */
    MALUM_MALI_FINISH_SCANOUT = 0x11Du,
};

enum MalumMaliInfoFlags {
    MALUM_MALI_FLAG_ONLINE = 1u << 0,
    MALUM_MALI_FLAG_L2_READY = 1u << 1,
    MALUM_MALI_FLAG_FW_BOOTED = 1u << 2,
    MALUM_MALI_FLAG_FW_PING_OK = 1u << 3,
    MALUM_MALI_FLAG_MULTI_AS = 1u << 5,
    MALUM_MALI_FLAG_TILER_HEAP = 1u << 6,
    MALUM_MALI_FLAG_CS_CALL = 1u << 7,
    MALUM_MALI_FLAG_IRQ_ACTIVE = 1u << 8,
    MALUM_MALI_FLAG_GPU_RESET = 1u << 9,
    MALUM_MALI_FLAG_PANTHOR_VM = 1u << 10,
};

enum MalumMaliSubmitFlags {
    /* Request high-priority CSG slot (restricted to privileged scanout/WindowServer callers). */
    MALUM_MALI_SUBMIT_HIGH_PRIO = 1u << 0,
    MALUM_MALI_SUBMIT_VALID_FLAGS = MALUM_MALI_SUBMIT_HIGH_PRIO,
};

enum MalumMaliBoFlags {
    /* GPU executable (mapped GPU RX; CPU writes require MALUM_MALI_BO_SYNC clean before submit). */
    MALUM_MALI_BO_EXEC = 1u << 0,
    /* GPU/CPU non-cacheable mapping (Write-Through / Non-Cacheable). */
    MALUM_MALI_BO_UNCACHED = 1u << 1,
    /* Do not auto-assign or map a GPU VA; client manages mappings via MALUM_MALI_VM_BIND. */
    MALUM_MALI_BO_UNMAPPED = 1u << 2,
    /* Allocate/map CPU pages as Write-Combined (kIOMapWriteCombineCache, default for Panthor non-WB BOs). */
    MALUM_MALI_BO_WC = 1u << 3,
    MALUM_MALI_BO_VALID_FLAGS =
        MALUM_MALI_BO_EXEC | MALUM_MALI_BO_UNCACHED | MALUM_MALI_BO_UNMAPPED | MALUM_MALI_BO_WC,
};

enum MalumMaliVmBindFlags {
    MALUM_MALI_BIND_READONLY = 1u << 0,
    MALUM_MALI_BIND_NOEXEC = 1u << 1,
    MALUM_MALI_BIND_UNCACHED = 1u << 2,
    MALUM_MALI_BIND_VALID_FLAGS =
        MALUM_MALI_BIND_READONLY | MALUM_MALI_BIND_NOEXEC | MALUM_MALI_BIND_UNCACHED,
};

enum MalumMaliSurfaceWriteStep {
    MALUM_MALI_SURFACE_WRITE_END = 0u,
    MALUM_MALI_SURFACE_WRITE_BEGIN = 1u,
};

enum MalumMaliSyncOp {
    MALUM_MALI_SYNC_CLEAN_FOR_GPU = 0u,
    MALUM_MALI_SYNC_INV_FOR_CPU = 1u,
    MALUM_MALI_SYNC_CLEAN_INV = 2u,
};

typedef struct {
    uint32_t abi_version;
    uint32_t flags;
    uint32_t gpu_id;
    uint32_t csf_id;
    uint32_t fw_version;
    uint32_t l2_bytes; /* Zero if the L2 capacity is unknown. */
    uint32_t va_bits;
    uint32_t pa_bits;
    uint32_t shader_cores;
    uint32_t reserved0;
    uint64_t shader_present;
    uint64_t submit_count;
    uint64_t fault_count;
} MalumMaliInfo;

typedef struct {
    uint32_t gpu_id;
    uint32_t gpu_rev;
    uint32_t csf_id;
    uint32_t l2_features;
    uint32_t tiler_features;
    uint32_t mem_features;
    uint32_t mmu_features;
    uint32_t thread_features;
    uint32_t max_threads;
    uint32_t thread_max_workgroup_size;
    uint32_t thread_max_barrier_size;
    uint32_t coherency_features;
    uint32_t texture_features[4];
    uint32_t as_present;
    uint32_t core_features;
    uint32_t csg_slot_count;
    uint32_t cs_slot_count;
    uint32_t cs_reg_count;
    uint32_t scoreboard_slot_count;
    uint32_t unpreserved_cs_reg_count;
    uint32_t fw_version;
    uint64_t shader_present;
    uint64_t l2_present;
    uint64_t tiler_present;
    uint64_t user_va_range;
    uint64_t memory_bytes;
} MalumMaliPanthorInfo;

typedef struct {
    uint32_t bo_handle; /* 0 = UNMAP [gpu_va, gpu_va + size_bytes), nonzero = MAP bo_handle */
    uint32_t flags;     /* MalumMaliVmBindFlags */
    uint64_t bo_offset; /* 4 KiB aligned */
    uint64_t gpu_va;    /* 4 KiB aligned, in [0x1000, user_va_range) */
    uint64_t size_bytes;
} MalumMaliVmBind;

typedef struct {
    uint32_t flags;
    uint32_t timeout_us;
    uint64_t cs_gpu_va;
    uint32_t cs_size;
    uint32_t latest_flush;
} MalumMaliStreamSubmit;

typedef struct {
    uint32_t surface_id;
    uint32_t step; /* MalumMaliSurfaceWriteStep */
} MalumMaliSurfaceWriting;

typedef struct {
    uint32_t count;
    uint32_t timeout_us;
    uint32_t surface_ids[MALUM_MALI_MAX_WAIT_SURFACES];
} MalumMaliSurfaceWait;

static inline uint32_t malum_mali_pack_csif(uint32_t cs_regs, uint32_t sbs, uint32_t csg_slots,
                                            uint32_t kernel_regs) {
    return (cs_regs & 0xFFu) | ((sbs & 0xFFu) << 8) | ((csg_slots & 0xFFu) << 16) |
           ((kernel_regs & 0xFFu) << 24);
}
#ifdef __cplusplus
#define MALUM_MALI_CHECK static_assert
#else
#define MALUM_MALI_CHECK _Static_assert
#endif
MALUM_MALI_CHECK(sizeof(MalumMaliInfo) == 64u, "MalumMaliInfo ABI size");
MALUM_MALI_CHECK(__builtin_offsetof(MalumMaliInfo, shader_present) == 40u,
                 "MalumMaliInfo shader_present offset");
MALUM_MALI_CHECK(sizeof(MalumMaliPanthorInfo) == 136u, "MalumMaliPanthorInfo ABI size");
MALUM_MALI_CHECK(__builtin_offsetof(MalumMaliPanthorInfo, shader_present) == 96u,
                 "MalumMaliPanthorInfo shader_present offset");
MALUM_MALI_CHECK(sizeof(MalumMaliVmBind) == 32u, "MalumMaliVmBind ABI size");
MALUM_MALI_CHECK(sizeof(MalumMaliStreamSubmit) == 24u, "MalumMaliStreamSubmit ABI size");
MALUM_MALI_CHECK(sizeof(MalumMaliSurfaceWriting) == 8u, "MalumMaliSurfaceWriting ABI size");
MALUM_MALI_CHECK(sizeof(MalumMaliSurfaceWait) == 136u, "MalumMaliSurfaceWait ABI size");
#undef MALUM_MALI_CHECK

#ifdef __cplusplus
}
#endif
