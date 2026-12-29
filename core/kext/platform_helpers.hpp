#pragma once
/* What drivers need on any board: names for the kinds of addresses, memory barriers, bounded waits, a lock that is let go
 * at the end of a block, memory for DMA, and arithmetic that notices an overflow. The registers and addresses of a chip are
 * in its malum_platform.hpp, which includes this. */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi.hpp"

namespace malum::platform {

using phys_addr_t = uint64_t;
using dma_addr_t = uint64_t;

inline void dsb_sy() noexcept {
    __asm__ volatile("dsb sy" ::: "memory");
}
inline void dsb_st() noexcept {
    __asm__ volatile("dsb st" ::: "memory");
}
inline void dsb_ld() noexcept {
    __asm__ volatile("dsb ld" ::: "memory");
}
inline void dsb_oshst() noexcept {
    __asm__ volatile("dsb oshst" ::: "memory");
}
inline void dmb_ld() noexcept {
    __asm__ volatile("dmb ld" ::: "memory");
}
inline void dmb_ish() noexcept {
    __asm__ volatile("dmb ish" ::: "memory");
}
inline void isb() noexcept {
    __asm__ volatile("isb" ::: "memory");
}

/* Overflow-safe integer arithmetic for trust-boundary checks (AGENTS.md §3). */
inline constexpr bool checked_add_u64(uint64_t a, uint64_t b, uint64_t &out) noexcept {
    if (a > (~0ULL - b)) return false;
    out = a + b;
    return true;
}

inline constexpr bool checked_mul_u64(uint64_t a, uint64_t b, uint64_t &out) noexcept {
    if (a != 0ULL && b > (~0ULL / a)) return false;
    out = a * b;
    return true;
}

/* Bounded deadline polling helper (AGENTS.md §3: bound every hardware wait). */
template <typename Pred>
inline bool wait_us_until(uint64_t timeout_us, uint32_t step_us, Pred &&pred) noexcept {
    const uint64_t start = now_usec();
    while (true) {
        if (pred()) return true;
        if ((now_usec() - start) >= timeout_us) return false;
        if (step_us > 0u) {
            kpi_IODelay(step_us);
        } else {
            __asm__ volatile("yield" ::: "memory");
        }
    }
}

/* Freestanding RAII IOLock guard so early error returns never leak locks. */
class ScopedIoLock {
  public:
    explicit ScopedIoLock(IOLock *lock) noexcept : lock_(lock) {
        if (lock_) kpi_IOLockLock(lock_);
    }
    ~ScopedIoLock() noexcept {
        if (lock_) kpi_IOLockUnlock(lock_);
    }
    ScopedIoLock(const ScopedIoLock &) = delete;
    ScopedIoLock &operator=(const ScopedIoLock &) = delete;

  private:
    IOLock *lock_;
};

/* Physically contiguous, cache-inhibited DMA buffer backed by XNU ml_io_map().
 * Eliminates ARM64 64-byte cache-line false sharing on shared CPU/device rings
 * (xHCI TRB rings, GEM TX/RX descriptor rings, NVMe SQ/CQ rings).
 */
struct UncachedDmaRegion {
    IOBufferMemoryDescriptor *desc = nullptr;
    phys_addr_t phys = 0ULL;
    uintptr_t uncached_va = 0u;
    size_t size_bytes = 0u;

    bool alloc(size_t bytes, size_t alignment = 4096u) noexcept {
        return allocate(bytes, alignment, 16u * 1024u * 1024u);
    }

    /* The same with one write-combined CPU mapping, the buffer's own, instead of a cached one and a device
     * mapping of the same RAM (from Pectin 4174ba3b by Cosmo). This is normal memory: the CPU may reorder and
     * merge accesses, so put a barrier between what the device writes last and the rest, and before a doorbell.
     * If the kernel maps it any other way, this is alloc(). */
    bool alloc_combined(size_t bytes, size_t alignment = 4096u) noexcept {
        return allocate(bytes, alignment, 16u * 1024u * 1024u, true) || alloc(bytes, alignment);
    }

    // One 4096 x 2160 BGRA plane. Keep other DMA clients at 16 MiB.
    bool alloc_scanout(size_t bytes, size_t alignment) noexcept {
        return allocate(bytes, alignment, 4096u * 2160u * 4u);
    }

  private:
    bool allocate(size_t bytes, size_t alignment, size_t limit, bool combined = false) noexcept {
        release();
        if (bytes == 0u || bytes > limit) return false;
        const size_t aligned_sz = (bytes + 4095u) & ~static_cast<size_t>(4095u);
        auto *buf = kpi_IOBufferMemoryDescriptor_withOptions(
            kIODirectionInOut | 0x00000010u /* kIOMemoryPhysicallyContiguous */ |
                (combined ? kIOMapWriteCombineCache : 0u),
            aligned_sz, alignment);
        if (!buf) return false;

        auto *md = reinterpret_cast<IOMemoryDescriptor *>(buf);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(buf));
            return false;
        }
        uint64_t seg_len = 0ULL;
        const phys_addr_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0ULL, &seg_len, 0u);
        if (pa == 0ULL || seg_len < aligned_sz) {
            kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(buf));
            return false;
        }
        void *own_va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buf);
        uintptr_t mapped = 0u;
        if (combined) {
            constexpr uint32_t kNormalUncached = 0x44u;
            if (own_va && memory_attribute(own_va) == kNormalUncached) {
                mem_zero(own_va, aligned_sz);
                mapped = reinterpret_cast<uintptr_t>(own_va);
            }
        } else {
            if (own_va) {
                ram_zero(own_va, aligned_sz);
                cpu_cache_clean_inv(own_va, aligned_sz);
            }
            mapped = kpi_ml_io_map(pa, aligned_sz);
        }
        if (mapped == 0u) {
            kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(buf));
            return false;
        }
        desc = buf;
        phys = pa;
        uncached_va = mapped;
        size_bytes = aligned_sz;
        dsb_sy();
        return true;
    }

  public:
    void release() noexcept {
        if (desc) {
            auto *md = reinterpret_cast<IOMemoryDescriptor *>(desc);
            kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(desc));
            desc = nullptr;
        }
        phys = 0ULL;
        uncached_va = 0u;
        size_bytes = 0u;
    }

    bool valid() const noexcept { return desc != nullptr && phys != 0ULL && uncached_va != 0u; }

    template <typename T> T *as() const noexcept { return reinterpret_cast<T *>(uncached_va); }
};

/* Contiguous memory that only a device reads and writes, such as an NVMe host memory buffer
 * (from Pectin PR #9 by Jeff Geerling). The CPU never touches it after allocation, so it needs
 * no uncached alias; the cached copy is zeroed and cleaned once so no dirty line can later be
 * written back over device data. */
struct DeviceDmaRegion {
    IOBufferMemoryDescriptor *desc = nullptr;
    phys_addr_t phys = 0ULL;
    size_t size_bytes = 0u;

    void release() noexcept {
        if (desc) {
            kpi_IOGeneralMemoryDescriptor_complete(reinterpret_cast<IOMemoryDescriptor *>(desc),
                                                   kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(desc));
        }
        desc = nullptr;
        phys = 0ULL;
        size_bytes = 0u;
    }

    bool alloc(size_t bytes, size_t alignment = 4096u) noexcept {
        release();
        if (bytes == 0u || (bytes & 4095u) != 0u) return false;
        auto *buf = kpi_IOBufferMemoryDescriptor_withOptions(
            kIODirectionInOut | 0x00000010u /* kIOMemoryPhysicallyContiguous */, bytes, alignment);
        if (!buf) return false;
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(buf);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(buf));
            return false;
        }
        desc = buf;
        uint64_t seg_len = 0ULL;
        const phys_addr_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0ULL, &seg_len, 0u);
        void *cached_va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buf);
        if (pa == 0ULL || seg_len < bytes || !cached_va) {
            release();
            return false;
        }
        ram_zero(cached_va, bytes);
        cpu_cache_clean_inv(cached_va, bytes);
        phys = pa;
        size_bytes = bytes;
        return true;
    }

    void zero_and_clean() noexcept {
        if (!desc || size_bytes == 0u) return;
        void *cached_va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(desc);
        if (!cached_va) return;
        ram_zero(cached_va, size_bytes);
        cpu_cache_clean_inv(cached_va, size_bytes);
    }
};

} // namespace malum::platform
