// SPDX-License-Identifier: MIT
#pragma once
/* Valhall v10 (Mali-G610) per-client kernel tiler heap pool.
 * Chunk header and next pointer format, Panthor v6.14 (MIT option)
 * https://github.com/torvalds/linux/blob/38fec10eb60d687e30c8c6b5420d86e8149f7557/drivers/gpu/drm/panthor/panthor_heap.c#L24-L33
 * https://github.com/torvalds/linux/blob/38fec10eb60d687e30c8c6b5420d86e8149f7557/drivers/gpu/drm/panthor/panthor_heap.c#L170-L173
 * When a heap may grow, the same version's group_process_tiler_oom()
 * https://github.com/torvalds/linux/blob/38fec10eb60d687e30c8c6b5420d86e8149f7557/drivers/gpu/drm/panthor/panthor_sched.c#L1432-L1473
 * Copyright lines and MIT license text are in panthor.txt.
 *
 * Manages GPU tiler heap contexts (64-byte aligned in kGpuHeapCtxVa) and dynamically growing
 * linked lists of geometry chunks (128 KiB..8 MiB each) in response to CSF CS_TILER_OOM events.
 *
 * Hardware contract (Valhall v10 / Mali CSF):
 *   - Each chunk begins with a 64-byte header whose first qword holds:
 *       next = (prev_chunk_gpu_va & ~0xFFFULL) | (chunk_size >> 12)   (or 0 for tail chunk)
 *   - Initial chunks are pre-linked at creation time; first_chunk_gpu_va is the head chunk VA.
 *   - On CS_TILER_OOM, firmware supplies (heap_address, vt_start, vt_end, frag_end).
 *     The kernel validates frag_end <= vt_end < vt_start; if in-flight render passes
 *     (vt_start - frag_end) <= target_in_flight and chunk_count < max_chunks, it allocates and
 *     maps a new zero-header chunk and returns (va & ~0xFFFULL) | (chunk_size >> 12) via
 *     cs_input->heap_start / heap_end. Otherwise it returns 0 so firmware waits for fragment jobs
 *     or invokes userspace's incremental-rendering TILER_OOM exception handler.
 *   - Chunk backing memory is freed ONLY when DeviceDone confirms the GPU cannot reach it.
 */

#include "device_memory.hpp"
#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_uapi.h"

#include <stdint.h>

namespace malum::rk3588_mali {

inline constexpr uint64_t kGpuHeapCtxVa = 0x0000800000200000ULL; /* one 4 KiB page of heap contexts */
inline constexpr uint32_t kHeapCtxStride = 64u;
inline constexpr uint32_t kMaxHeapsPerClient = 8u;
inline constexpr uint32_t kHeapChunkHeaderBytes = 64u;
inline constexpr uint32_t kHeapHandleBase = 1u;
inline constexpr uint64_t kHeapVaBase = 0x0000800100000000ULL;  /* Upper-half 48-bit kernel VA arena */
inline constexpr uint64_t kHeapVaLimit = 0x0000800900000000ULL; /* 32 GiB per-client tiler heap VA space */
inline constexpr uint64_t kHeapVaGuard = 16384ULL;              /* 16 KiB unmapped guard between chunks */

enum class HeapGrowStatus : uint8_t {
    Grew,      /* out_encoded_va holds (chunk_va & ~0xFFF) | (chunk_size >> 12) */
    Exhausted, /* out_encoded_va = 0: target_in_flight / max_chunks / OOM -> FW waits or runs OOM handler */
    Invalid,   /* malformed heap_address or vt/frag counters -> caller faults the stream */
};

enum class HeapCreateStatus : uint8_t {
    Ok,
    BadArg,
    NoMemory,
};

struct HeapCreateOut {
    uint32_t handle;
    uint64_t heap_ctx_gpu_va;
    uint64_t first_chunk_gpu_va;
};

constexpr uint64_t encode_heap_chunk_ptr(uint64_t chunk_gpu_va, uint32_t chunk_size) noexcept {
    return (chunk_gpu_va & ~0xFFFULL) | static_cast<uint64_t>(chunk_size >> 12);
}

/* Alloc concept (implemented by kernel VM or host test mock):
 *   struct ChunkMem { uint64_t gpu_va; void *kvaddr; void *backing; };
 *   bool alloc_chunk(uint32_t chunk_size, uint64_t &io_va_cursor, ChunkMem &out);
 *   void zero_and_link_header(const ChunkMem &chunk, uint64_t next_encoded);
 *   void zero_heap_ctx(uint32_t slot);
 *   void unmap_chunk(const ChunkMem &chunk, uint32_t chunk_size);
 *   void free_chunk(const ChunkMem &chunk, uint32_t chunk_size);
 *   DeviceDone revoke_for_destroy();
 */
template <typename Alloc> class TilerHeapPool {
  public:
    using ChunkMem = typename Alloc::ChunkMem;

    TilerHeapPool() noexcept = default;

    /* Makes a pool out of raw memory. Assigning a new pool would need 24 KiB of stack. */
    void reset() noexcept {
        for (Heap &h : heaps_)
            h.clear();
        next_handle_ = kHeapHandleBase;
        va_cursor_ = kHeapVaBase;
    }

    HeapCreateStatus create(Alloc &alloc, uint32_t chunk_size, uint32_t initial_chunks, uint32_t max_chunks,
                            uint32_t target_in_flight, HeapCreateOut &out) noexcept {
        out = {};
        if (chunk_size < MALUM_MALI_HEAP_MIN_CHUNK || chunk_size > MALUM_MALI_HEAP_MAX_CHUNK ||
            (chunk_size & 0x3FFFu) != 0u) { /* 16 KiB host-page aligned */
            return HeapCreateStatus::BadArg;
        }
        if (initial_chunks == 0u || max_chunks == 0u || initial_chunks > max_chunks ||
            max_chunks > MALUM_MALI_HEAP_MAX_CHUNKS) {
            return HeapCreateStatus::BadArg;
        }

        int free_slot = -1;
        for (uint32_t i = 0u; i < kMaxHeapsPerClient; ++i) {
            if (!heaps_[i].chunk_count) {
                free_slot = static_cast<int>(i);
                break;
            }
        }
        if (free_slot < 0 || !next_handle_) return HeapCreateStatus::NoMemory;

        // Nothing is mapped any more, and the GPU has been flushed since. Otherwise the range would run out.
        if (empty()) va_cursor_ = kHeapVaBase;

        auto &h = heaps_[free_slot];
        h.clear();
        h.chunk_size = chunk_size;
        h.max_chunks = max_chunks;
        h.target_in_flight = target_in_flight;

        uint64_t prev_va = 0ULL;
        for (uint32_t i = 0u; i < initial_chunks; ++i) {
            ChunkMem cm{};
            if (!alloc.alloc_chunk(chunk_size, va_cursor_, cm)) {
                release_chunks(alloc, h);
                return HeapCreateStatus::NoMemory;
            }
            const uint64_t next_enc = (prev_va != 0ULL) ? encode_heap_chunk_ptr(prev_va, chunk_size) : 0ULL;
            alloc.zero_and_link_header(cm, next_enc);
            h.chunks[h.chunk_count++] = cm;
            prev_va = cm.gpu_va;
        }

        alloc.zero_heap_ctx(static_cast<uint32_t>(free_slot));
        h.used = true;
        h.handle = next_handle_++;
        out.handle = h.handle;
        out.heap_ctx_gpu_va = kGpuHeapCtxVa + static_cast<uint64_t>(free_slot) * kHeapCtxStride;
        out.first_chunk_gpu_va = prev_va;
        return HeapCreateStatus::Ok;
    }

    HeapGrowStatus grow(Alloc &alloc, uint64_t heap_ctx_va, uint32_t vt_start, uint32_t vt_end,
                        uint32_t frag_end, uint64_t &out_encoded_va) noexcept {
        out_encoded_va = 0ULL;
        if (heap_ctx_va < kGpuHeapCtxVa) return HeapGrowStatus::Invalid;
        const uint64_t off = heap_ctx_va - kGpuHeapCtxVa;
        if ((off % kHeapCtxStride) != 0ULL) return HeapGrowStatus::Invalid;
        const uint64_t idx = off / kHeapCtxStride;
        if (idx >= kMaxHeapsPerClient || !heaps_[idx].used) return HeapGrowStatus::Invalid;

        /* Validate CSF render-pass counters (panthor_sched.c). */
        if (frag_end > vt_end || vt_end >= vt_start) return HeapGrowStatus::Invalid;
        const uint32_t renderpasses_in_flight = vt_start - frag_end;

        auto &h = heaps_[idx];
        if (renderpasses_in_flight > h.target_in_flight || h.chunk_count >= h.max_chunks) {
            return HeapGrowStatus::Exhausted;
        }

        ChunkMem cm{};
        if (!alloc.alloc_chunk(h.chunk_size, va_cursor_, cm)) {
            return HeapGrowStatus::Exhausted;
        }
        /* Grown chunks are unlinked (next = 0); firmware links heap_start..heap_end into the context. */
        alloc.zero_and_link_header(cm, 0ULL);
        h.chunks[h.chunk_count++] = cm;
        out_encoded_va = encode_heap_chunk_ptr(cm.gpu_va, h.chunk_size);
        return HeapGrowStatus::Grew;
    }

    bool destroy(Alloc &alloc, uint32_t handle) noexcept {
        for (auto &h : heaps_) {
            if (h.used && h.handle == handle) {
                release_chunks(alloc, h);
                return true;
            }
        }
        return false;
    }

    void destroy_all(Alloc &alloc, DeviceDone done) noexcept {
        for (uint32_t s = 0u; s < kMaxHeapsPerClient; ++s) {
            auto &h = heaps_[s];
            if (!h.chunk_count) continue;
            if (done) {
                for (uint32_t i = 0u; i < h.chunk_count; ++i) {
                    alloc.free_chunk(h.chunks[i], h.chunk_size);
                }
            }
            h.clear();
        }
    }

    uint32_t active_heap_count() const noexcept {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxHeapsPerClient; ++i) {
            if (heaps_[i].used) ++n;
        }
        return n;
    }

    uint32_t chunk_count_for(uint32_t handle) const noexcept {
        for (const auto &h : heaps_)
            if (h.used && h.handle == handle) return h.chunk_count;
        return 0;
    }

  private:
    struct Heap {
        bool used = false;
        uint32_t handle = 0u;
        uint32_t chunk_size = 0u;
        uint32_t max_chunks = 0u;
        uint32_t target_in_flight = 0u;
        uint32_t chunk_count = 0u;
        ChunkMem chunks[MALUM_MALI_HEAP_MAX_CHUNKS]{};

        /* `= {}` would build a 6 KiB temporary on the kernel's 16 KiB stack. Chunks past chunk_count are never read. */
        void clear() noexcept {
            used = false;
            handle = chunk_size = max_chunks = target_in_flight = chunk_count = 0u;
        }
    };

    bool empty() const noexcept {
        for (const Heap &h : heaps_)
            if (h.chunk_count) return false;
        return true;
    }

    void release_chunks(Alloc &alloc, Heap &h) noexcept {
        for (uint32_t i = 0u; i < h.chunk_count; ++i) {
            alloc.unmap_chunk(h.chunks[i], h.chunk_size);
        }
        const DeviceDone done = alloc.revoke_for_destroy();
        h.used = false;
        // Keep the records for destroy_all after a confirmed eviction.
        if (done) {
            for (uint32_t i = 0u; i < h.chunk_count; ++i)
                alloc.free_chunk(h.chunks[i], h.chunk_size);
            h.clear();
        }
    }

    Heap heaps_[kMaxHeapsPerClient]{};
    uint32_t next_handle_ = kHeapHandleBase;
    uint64_t va_cursor_ = kHeapVaBase;
};

} // namespace malum::rk3588_mali
