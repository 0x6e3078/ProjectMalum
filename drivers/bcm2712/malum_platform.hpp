#pragma once
/* Shared BCM2712 + RP1 freestanding C++20 platform primitives for malum-kext.
 *
 * Consolidates cross-driver infrastructure used by SDHCI, RP1 Ethernet,
 * RP1 USB 3.0 xHCI, VideoCore VII V3D, Display, and BCM2712 PCIe/NVMe:
 *   - Typed physical/DMA/GPU address aliases and BCM2712 64 GiB inbound DMA setup
 *   - Explicit ARM64 memory barriers and bounded register polling
 *   - RAII ScopedIoLock and coherent uncached DMA ring allocator
 *   - Overflow-safe 64-bit integer arithmetic for trust-boundary validation
 *   - BCM2712 PCIe1 (x1 FFC NVMe) & PCIe2 (RP1) root-complex register map
 */

#include <stddef.h>
#include <stdint.h>

#include "board_info.hpp"
#include "vma2_kpi.hpp"

namespace malum::platform {

using board::is_bcm2712_d0;

using phys_addr_t = uint64_t;
using dma_addr_t = uint64_t;
using gpu_va_t = uint32_t;

/* BCM2712 hole-free 64 GiB inbound DMA window (RC_BAR4 @ 0x10_0000_0000 -> Host 0x0). */
inline constexpr dma_addr_t kRp1DmaWindowBase = 0x1000000000ULL;
inline constexpr uint64_t kRp1DmaWindowLimit = 0x1000000000ULL;

/* BCM2712 PCIe Root Complex MMIO bases (Pi 5 DTB):
 *   - PCIe1 (x1 FFC NVMe connector): 0x1000110000
 *   - PCIe2 (RP1 southbridge):       0x1000120000
 */
inline constexpr phys_addr_t kPcie1RcBase = 0x1000110000ULL;
inline constexpr phys_addr_t kPcie2RcBase = 0x1000120000ULL;
inline constexpr phys_addr_t kPcie1MemBase = 0x1B00000000ULL;
inline constexpr phys_addr_t kRp1Bar1Base = 0x1C00000000ULL;

/* Broadcom STB / BCM2712 PCIe RC register offsets */
inline constexpr uint32_t kPcieMiscCtrl = 0x4008u;
inline constexpr uint32_t kPcieMiscRcBar2CfgLo = 0x4034u;
inline constexpr uint32_t kPcieMiscRcBar2CfgHi = 0x4038u;
inline constexpr uint32_t kPcieMiscPcieStatus = 0x4068u;
inline constexpr uint32_t kPcieMiscUbusBar2Remap = 0x40B4u;
inline constexpr uint32_t kPcieMiscUbusBar2RemapHi = 0x40B8u;
inline constexpr uint32_t kPcieMiscRcBar4CfgLo = 0x40D4u;
inline constexpr uint32_t kPcieMiscRcBar4CfgHi = 0x40D8u;
inline constexpr uint32_t kPcieMiscRcBar5CfgLo = 0x40DCu;
inline constexpr uint32_t kPcieMiscRcBar5CfgHi = 0x40E0u;
inline constexpr uint32_t kPcieMiscRcBar6CfgLo = 0x40E4u;
inline constexpr uint32_t kPcieMiscRcBar6CfgHi = 0x40E8u;
inline constexpr uint32_t kPcieMiscUbusBar4RemapLo = 0x410Cu;
inline constexpr uint32_t kPcieMiscUbusBar4RemapHi = 0x4110u;
inline constexpr uint32_t kPcieMiscUbusBar5RemapLo = 0x4114u;
inline constexpr uint32_t kPcieMiscUbusBar5RemapHi = 0x4118u;
inline constexpr uint32_t kPcieMiscUbusBar6RemapLo = 0x411Cu;
inline constexpr uint32_t kPcieMiscUbusBar6RemapHi = 0x4120u;
inline constexpr uint32_t kPcieExtCfgIndex = 0x9000u;
inline constexpr uint32_t kPcieExtCfgData = 0x8000u;

inline constexpr dma_addr_t phys_to_bcm2712_dma(phys_addr_t phys) noexcept {
    return phys | kRp1DmaWindowBase;
}

/* The same under the name that nvme_drive_code.hpp has for it on every chip */
inline constexpr dma_addr_t phys_to_dma(phys_addr_t phys) noexcept {
    return phys_to_bcm2712_dma(phys);
}

inline constexpr dma_addr_t phys_to_rp1_dma(phys_addr_t phys) noexcept {
    return phys_to_bcm2712_dma(phys);
}

inline constexpr phys_addr_t rp1_dma_to_phys(dma_addr_t dma) noexcept {
    return dma & ~kRp1DmaWindowBase;
}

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

/* Program the hardware-verified BCM2712 PCIe inbound DMA layout (bcm2712.dtsi):
 *   - RC_BAR4: 64 GiB @ PCIe 0x10_0000_0000 -> Host 0x00_0000_0000 (hole-free)
 *   - RC_BAR2/5/6 fallback windows for legacy 32/36-bit accesses
 *   - Enables RC MEM + Bus Master and SCB_ACCESS_EN with >= 64 GiB SCB0 size.
 */
inline void configure_bcm2712_inbound_dma(MmioRegion &rc) noexcept {
    const uint32_t rc_cmd = rc.rd32(0x0004u);
    if ((rc_cmd & 0x06u) != 0x06u) rc.wr32(0x0004u, rc_cmd | 0x06u);

    uint32_t mc = rc.rd32(kPcieMiscCtrl) | (1u << 12); /* SCB_ACCESS_EN */
    if (((mc >> 27) & 0x1Fu) < 19u) {
        mc = (mc & ~(0x1Fu << 27)) | (19u << 27);
    }
    rc.wr32(kPcieMiscCtrl, mc);

    /* RC_BAR2: PCIe 0x00_0000_0000, size=2 GiB (0x10) -> Host 0x0 */
    rc.wr32(kPcieMiscRcBar2CfgLo, 0x00000010u);
    rc.wr32(kPcieMiscRcBar2CfgHi, 0x00000000u);
    rc.wr32(kPcieMiscUbusBar2RemapHi, 0x00000000u);
    rc.wr32(kPcieMiscUbusBar2Remap, 0x00000001u);

    /* RC_BAR4: PCIe 0x10_0000_0000, size=64 GiB (0x15) -> Host 0x0 (hole-free!) */
    rc.wr32(kPcieMiscRcBar4CfgLo, 0x00000015u);
    rc.wr32(kPcieMiscRcBar4CfgHi, 0x00000010u);
    rc.wr32(kPcieMiscUbusBar4RemapHi, 0x00000000u);
    rc.wr32(kPcieMiscUbusBar4RemapLo, 0x00000001u);

    /* RC_BAR5: PCIe 0x01_0000_0000, size=4 GiB (0x11) -> Host 0x01_0000_0000 */
    rc.wr32(kPcieMiscRcBar5CfgLo, 0x00000011u);
    rc.wr32(kPcieMiscRcBar5CfgHi, 0x00000001u);
    rc.wr32(kPcieMiscUbusBar5RemapHi, 0x00000001u);
    rc.wr32(kPcieMiscUbusBar5RemapLo, 0x00000001u);

    /* RC_BAR6: PCIe 0x00_C000_0000, size=1 GiB (0x0F) -> Host 0x00_C000_0000 */
    rc.wr32(kPcieMiscRcBar6CfgLo, 0xC000000Fu);
    rc.wr32(kPcieMiscRcBar6CfgHi, 0x00000000u);
    rc.wr32(kPcieMiscUbusBar6RemapHi, 0x00000000u);
    rc.wr32(kPcieMiscUbusBar6RemapLo, 0xC0000001u);
    dsb_sy();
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

/* Forward bridge for the Malum -> Malum rename (chore/rename-malum-2): the clean-room HDMI audio sources
 * (hdmi_audio_*) are already written against malum::. Drop this block when the rename lands. */
namespace malum {
using namespace malum;
} // namespace malum
