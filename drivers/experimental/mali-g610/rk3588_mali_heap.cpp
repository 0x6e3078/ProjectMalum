// SPDX-License-Identifier: MIT
/* RK3588 ARM Mali-G610 per-client kernel tiler heap manager.
 *
 * Wraps TilerHeapPool<KernelHeapAlloc> with macOS High-DRAM IOBufferMemoryDescriptor chunks,
 * upper-half GPU VAs and accounting shared with g610_vm.cpp under the VM lock.
 */

#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_heap.hpp"
#include "rk3588_mali_uapi.h"
#include "rk3588_graphics_kpi.hpp"

namespace malum::rk3588_mali {

bool csf_ready() noexcept;
void begin_exclusive_locked(uintptr_t owner) noexcept;
void end_exclusive_locked(uintptr_t owner) noexcept;
bool vm_ensure_ready() noexcept;
IOLock *vm_lock() noexcept;
bool vm_try_reserve_bytes_locked(uintptr_t, uint64_t bytes, bool allow_spare) noexcept;
void vm_release_bytes_locked(uintptr_t, uint64_t bytes) noexcept;
bool vm_map_md_range_locked(uintptr_t owner, IOMemoryDescriptor *md, uint64_t bo_offset, uint64_t va,
                            uint64_t bytes, bool wr, bool ex, bool nc, bool running) noexcept;
void as1_client_unmap_range(uintptr_t owner, uint64_t va, uint64_t bytes) noexcept;
void *client_heap_ctx_kmap(uintptr_t owner, uint32_t slot) noexcept;
bool client_is_closing(uintptr_t owner) noexcept;
void quarantine_chunk_locked(uintptr_t, IOBufferMemoryDescriptor *) noexcept;
DeviceDone revoke_client(uintptr_t owner) noexcept;

namespace {

/* Kernel allocator backing TilerHeapPool (runs under vm_lock()). */
struct KernelHeapAlloc {
    struct ChunkMem {
        uint64_t gpu_va;
        void *kvaddr;
        IOBufferMemoryDescriptor *bmd;
    };

    uintptr_t owner = 0u;

    static IOBufferMemoryDescriptor *prepare_chunk(uint32_t chunk_size, void *&kv) noexcept {
        auto *bmd = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, chunk_size, kHostPageSize);
        if (!bmd) return nullptr;
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(bmd);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
            return nullptr;
        }
        kv = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd);
        if (!kv) {
            kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
            return nullptr;
        }

        mem_zero(kv, chunk_size);
        cpu_cache_clean_inv(kv, chunk_size);
        return bmd;
    }

    bool alloc_chunk(uint32_t chunk_size, uint64_t &io_va_cursor, ChunkMem &out) noexcept {
        out = {};
        const uint64_t span = static_cast<uint64_t>(chunk_size) + kHeapVaGuard;
        if (io_va_cursor < kHeapVaBase || io_va_cursor + span > kHeapVaLimit) return false;
        if (!vm_try_reserve_bytes_locked(owner, chunk_size, /*allow_spare=*/true)) return false;

        // Access serializes client methods. Creation keeps streams out (begin_exclusive_locked),
        // and only that one stream can grow a heap on OOM.
        // The caller pins the pool and cursor across this unlocked interval.
        void *kv = nullptr;
        kpi_IOLockUnlock(vm_lock());
        auto *bmd = prepare_chunk(chunk_size, kv);
        kpi_IOLockLock(vm_lock());
        if (!bmd) {
            vm_release_bytes_locked(owner, chunk_size);
            return false;
        }
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(bmd);
        const uint64_t gpu_va = io_va_cursor;
        if (!vm_map_md_range_locked(owner, md, 0ULL, gpu_va, chunk_size, true, false, false, true)) {
            // Without a flush the GPU may still reach the chunk. Release it only after eviction then.
            if (client_is_closing(owner))
                quarantine_chunk_locked(owner, bmd);
            else
                free_chunk({gpu_va, kv, bmd}, chunk_size);
            return false;
        }

        io_va_cursor += span;
        out = {gpu_va, kv, bmd};
        return true;
    }

    void zero_and_link_header(const ChunkMem &chunk, uint64_t next_encoded) noexcept {
        if (!chunk.kvaddr) return;
        mem_zero(chunk.kvaddr, kHeapChunkHeaderBytes);
        *reinterpret_cast<uint64_t *>(chunk.kvaddr) = next_encoded;
        cpu_cache_clean_inv(chunk.kvaddr, kHeapChunkHeaderBytes);
    }

    void zero_heap_ctx(uint32_t slot) noexcept {
        void *ctx = client_heap_ctx_kmap(owner, slot);
        if (ctx) {
            mem_zero(ctx, kHeapCtxStride);
            cpu_cache_clean_inv(ctx, kHeapCtxStride);
        }
    }

    void unmap_chunk(const ChunkMem &chunk, uint32_t chunk_size) noexcept {
        as1_client_unmap_range(owner, chunk.gpu_va, chunk_size);
    }

    void free_chunk(const ChunkMem &chunk, uint32_t chunk_size) noexcept {
        vm_release_bytes_locked(owner, chunk_size);
        if (chunk.bmd) {
            auto *md = reinterpret_cast<IOMemoryDescriptor *>(chunk.bmd);
            kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(chunk.bmd));
        }
    }

    DeviceDone revoke_for_destroy() noexcept {
        return client_is_closing(owner) ? DeviceDone::when(false) : revoke_client(owner);
    }
};

struct ClientHeapEntry {
    uintptr_t owner;
    TilerHeapPool<KernelHeapAlloc> *pool;
};

ClientHeapEntry *g_client_heaps = nullptr;

bool ensure_heaps_table_locked() noexcept {
    if (g_client_heaps) return true;
    auto *arr = static_cast<ClientHeapEntry *>(kpi_IOMallocData(sizeof(ClientHeapEntry) * kMaxClientAs));
    if (!arr) return false;
    mem_zero(arr, sizeof(ClientHeapEntry) * kMaxClientAs);
    g_client_heaps = arr;
    return true;
}

ClientHeapEntry *find_client_heaps_locked(uintptr_t owner) noexcept {
    if (!g_client_heaps || !owner) return nullptr;
    for (uint32_t i = 0u; i < kMaxClientAs; ++i) {
        if (g_client_heaps[i].owner == owner && g_client_heaps[i].pool) return &g_client_heaps[i];
    }
    return nullptr;
}

ClientHeapEntry *ensure_client_heaps_locked(uintptr_t owner) noexcept {
    if (!ensure_heaps_table_locked()) return nullptr;
    if (auto *e = find_client_heaps_locked(owner)) return e;
    for (uint32_t i = 0u; i < kMaxClientAs; ++i) {
        if (g_client_heaps[i].owner != 0u) continue;
        auto *pool = static_cast<TilerHeapPool<KernelHeapAlloc> *>(
            kpi_IOMallocData(sizeof(TilerHeapPool<KernelHeapAlloc>)));
        if (!pool) return nullptr;
        mem_zero(pool, sizeof(*pool));
        pool->reset();
        g_client_heaps[i] = {owner, pool};
        return &g_client_heaps[i];
    }
    return nullptr;
}

} // namespace

IOReturn create_tiler_heap(uintptr_t owner, uint32_t chunk_size, uint32_t initial_chunks, uint32_t max_chunks,
                           uint32_t target_in_flight, HeapCreateOut &out) noexcept {
    if (!csf_ready()) return kIOReturnNotReady;
    if (!owner) return kIOReturnBadArgument;
    if (!vm_ensure_ready()) return kIOReturnNoMemory;

    IOLock *lock = vm_lock();
    kpi_IOLockLock(lock);
    if (client_is_closing(owner)) {
        kpi_IOLockUnlock(lock);
        return kIOReturnAborted;
    }
    begin_exclusive_locked(owner);
    auto *entry = ensure_client_heaps_locked(owner);
    if (!entry) {
        end_exclusive_locked(owner);
        kpi_IOLockUnlock(lock);
        return kIOReturnNoMemory;
    }
    KernelHeapAlloc alloc{owner};
    const HeapCreateStatus st =
        entry->pool->create(alloc, chunk_size, initial_chunks, max_chunks, target_in_flight, out);
    end_exclusive_locked(owner);
    kpi_IOLockUnlock(lock);
    return (st == HeapCreateStatus::Ok)       ? kIOReturnSuccess
           : (st == HeapCreateStatus::BadArg) ? kIOReturnBadArgument
                                              : kIOReturnNoMemory;
}

IOReturn destroy_tiler_heap(uintptr_t owner, uint32_t handle) noexcept {
    IOLock *lock = vm_lock();
    if (!lock || !owner) return kIOReturnNotFound;
    kpi_IOLockLock(lock);
    begin_exclusive_locked(owner);
    auto *entry = find_client_heaps_locked(owner);
    if (!entry) {
        end_exclusive_locked(owner);
        kpi_IOLockUnlock(lock);
        return kIOReturnNotFound;
    }
    KernelHeapAlloc alloc{owner};
    const bool ok = entry->pool->destroy(alloc, handle);
    const bool failed = client_is_closing(owner);
    end_exclusive_locked(owner);
    kpi_IOLockUnlock(lock);
    if (failed) return kIOReturnIOError;
    return ok ? kIOReturnSuccess : kIOReturnNotFound;
}

HeapGrowStatus vm_grow_tiler_heap(uintptr_t owner, uint64_t heap_ctx_va, uint32_t vt_start, uint32_t vt_end,
                                  uint32_t frag_end, uint64_t &out_encoded_va) noexcept {
    out_encoded_va = 0ULL;
    IOLock *lock = vm_lock();
    if (!lock || !owner) return HeapGrowStatus::Invalid;
    kpi_IOLockLock(lock);
    auto *entry = find_client_heaps_locked(owner);
    if (!entry || client_is_closing(owner)) {
        kpi_IOLockUnlock(lock);
        return HeapGrowStatus::Invalid;
    }
    KernelHeapAlloc alloc{owner};
    HeapGrowStatus st = entry->pool->grow(alloc, heap_ctx_va, vt_start, vt_end, frag_end, out_encoded_va);
    if (client_is_closing(owner)) st = HeapGrowStatus::Invalid;
    kpi_IOLockUnlock(lock);
    return st;
}

void vm_destroy_owner_heaps_locked(uintptr_t owner, DeviceDone done) noexcept {
    if (auto *he = find_client_heaps_locked(owner)) {
        KernelHeapAlloc alloc{owner};
        he->pool->destroy_all(alloc, done);
        if (done) {
            kpi_IOFreeData(he->pool, sizeof(TilerHeapPool<KernelHeapAlloc>));
            he->owner = 0u;
            he->pool = nullptr;
        } else {
            he->owner = 0u; /* quarantine pool & chunks when GPU didn't release AS */
        }
    }
}

} // namespace malum::rk3588_mali
