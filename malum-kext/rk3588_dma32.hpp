#pragma once
/* Pure, host-testable 32-bit Low-DRAM DMA pool and bounce tracker for RK3588.
 *
 * RK3588's Synopsys DWC3 controllers report HCCPARAMS1.AC64=0 (32-bit DMA only, < 4 GiB).
 * Under the --mem-gb 12 high-DRAM profile (PHYS_BASE=0x100f04000, all XNU RAM >= 4 GiB),
 * we carve a 64 MiB window out of unused low-DRAM ([0x50000000..0x54000000)) mapped
 * Write-Combine (Normal Non-Cacheable):
 *   - 16 MiB (1024 x 16 KiB) persistent ring/context/scratchpad pool (Sub-pool A)
 *   - 48 MiB (3072 x 16 KiB) transient IODMACommand bounce pool (Sub-pool B)
 */
#include <stddef.h>
#include <stdint.h>

namespace ravyn::rk3588_dma32 {

inline constexpr uint64_t kPageSize = 0x4000ULL; /* 16 KiB ARM64 granule */
inline constexpr uint64_t kDma32Limit = 0x100000000ULL;

/* Reserved collision-free Low-DRAM window for --mem-gb 12 USB 3.0 DMA. */
inline constexpr uint64_t kLowDramPoolPhys = 0x50000000ULL;
inline constexpr uint64_t kRingPoolBytes = 16ULL * 1024ULL * 1024ULL;   /* 16 MiB = 1024 pages */
inline constexpr uint64_t kBouncePoolBytes = 48ULL * 1024ULL * 1024ULL; /* 48 MiB = 3072 pages */
inline constexpr uint64_t kLowDramPoolBytes = kRingPoolBytes + kBouncePoolBytes;

struct Allocation {
    uint64_t pa = 0;
    uintptr_t va = 0;
    uint32_t pages = 0;
    bool valid() const noexcept { return pages != 0u && pa != 0ULL && va != 0u; }
};

template <uint32_t kMaxPages> class PageBitmapPool {
    static_assert(kMaxPages > 0u && (kMaxPages % 64u) == 0u, "kMaxPages must be a non-zero multiple of 64");

  public:
    bool init(uint64_t base_pa, uintptr_t base_va, uint32_t page_count) noexcept {
        if (page_count == 0u || page_count > kMaxPages) return false;
        if ((base_pa & (kPageSize - 1u)) != 0u || (base_va & (kPageSize - 1u)) != 0u) return false;
        const uint64_t span = static_cast<uint64_t>(page_count) * kPageSize;
        if (base_pa >= kDma32Limit || span > kDma32Limit - base_pa) return false;
        base_pa_ = base_pa;
        base_va_ = base_va;
        total_pages_ = page_count;
        used_pages_ = 0u;
        for (uint32_t i = 0; i < kWords; ++i) bits_[i] = 0ULL;
        return true;
    }

    Allocation alloc_pages(uint32_t count, uint32_t align_pages = 1u) noexcept {
        if (total_pages_ == 0u || count == 0u || count > total_pages_) return {};
        if (align_pages == 0u || (align_pages & (align_pages - 1u)) != 0u) return {};
        if (used_pages_ > total_pages_ - count) return {};

        for (uint32_t start = 0u; start + count <= total_pages_; start += align_pages) {
            if (!range_free(start, count)) continue;
            set_range(start, count, true);
            used_pages_ += count;
            const uint64_t off = static_cast<uint64_t>(start) * kPageSize;
            return {base_pa_ + off, base_va_ + static_cast<uintptr_t>(off), count};
        }
        return {};
    }

    bool free_pages(uint64_t pa, uint32_t count) noexcept {
        if (total_pages_ == 0u || count == 0u || pa < base_pa_) return false;
        const uint64_t off = pa - base_pa_;
        if ((off & (kPageSize - 1u)) != 0u) return false;
        const uint64_t start64 = off / kPageSize;
        if (start64 >= total_pages_ || count > total_pages_ - start64) return false;
        const uint32_t start = static_cast<uint32_t>(start64);
        if (!range_used(start, count)) return false;
        set_range(start, count, false);
        used_pages_ -= count;
        return true;
    }

    uint32_t used_pages() const noexcept { return used_pages_; }
    uint32_t total_pages() const noexcept { return total_pages_; }

  private:
    static constexpr uint32_t kWords = kMaxPages / 64u;
    uint64_t base_pa_ = 0;
    uintptr_t base_va_ = 0;
    uint32_t total_pages_ = 0;
    uint32_t used_pages_ = 0;
    uint64_t bits_[kWords] = {};

    bool is_used(uint32_t idx) const noexcept { return (bits_[idx >> 6] & (1ULL << (idx & 63u))) != 0ULL; }

    bool range_free(uint32_t start, uint32_t count) const noexcept {
        for (uint32_t i = 0u; i < count; ++i) {
            if (is_used(start + i)) return false;
        }
        return true;
    }

    bool range_used(uint32_t start, uint32_t count) const noexcept {
        for (uint32_t i = 0u; i < count; ++i) {
            if (!is_used(start + i)) return false;
        }
        return true;
    }

    void set_range(uint32_t start, uint32_t count, bool used) noexcept {
        for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t idx = start + i;
            const uint64_t mask = 1ULL << (idx & 63u);
            if (used)
                bits_[idx >> 6] |= mask;
            else
                bits_[idx >> 6] &= ~mask;
        }
    }
};

struct RingEntry {
    void *md = nullptr;
    uint64_t low_pa = 0;
    uintptr_t low_va = 0;
    uint64_t orig_pa = 0;
    size_t size = 0;
    uint32_t pages = 0;
};

template <uint32_t kCapacity> class RingTable {
  public:
    bool insert(const RingEntry &e) noexcept {
        if (!e.md || e.pages == 0u || e.low_pa >= kDma32Limit) return false;
        int free_slot = -1;
        for (uint32_t i = 0u; i < kCapacity; ++i) {
            if (entries_[i].md == e.md) return false; /* duplicate */
            if (entries_[i].md == nullptr && free_slot < 0) free_slot = static_cast<int>(i);
        }
        if (free_slot < 0) return false;
        entries_[free_slot] = e;
        ++count_;
        return true;
    }

    const RingEntry *find(const void *md) const noexcept {
        if (!md || count_ == 0u) return nullptr;
        for (uint32_t i = 0u; i < kCapacity; ++i) {
            if (entries_[i].md == md) return &entries_[i];
        }
        return nullptr;
    }

    bool remove(const void *md, RingEntry &out) noexcept {
        if (!md || count_ == 0u) return false;
        for (uint32_t i = 0u; i < kCapacity; ++i) {
            if (entries_[i].md == md) {
                out = entries_[i];
                entries_[i] = {};
                --count_;
                return true;
            }
        }
        return false;
    }

    uint32_t count() const noexcept { return count_; }

  private:
    RingEntry entries_[kCapacity] = {};
    uint32_t count_ = 0;
};

struct BounceEntry {
    void *cmd = nullptr;
    uint64_t orig_pa = 0;
    uint64_t bounce_pa = 0;
    uintptr_t bounce_va = 0;
    uint64_t length = 0;
    uint32_t pages = 0;
    uint32_t direction = 0;
};

template <uint32_t kCapacity> class BounceTable {
  public:
    bool add(const BounceEntry &e) noexcept {
        if (!e.cmd || e.pages == 0u || e.length == 0u || e.bounce_pa >= kDma32Limit) return false;
        for (uint32_t i = 0u; i < kCapacity; ++i) {
            if (entries_[i].cmd == nullptr) {
                entries_[i] = e;
                ++count_;
                return true;
            }
        }
        return false;
    }

    bool pop_for_cmd(const void *cmd, BounceEntry &out) noexcept {
        if (!cmd || count_ == 0u) return false;
        for (uint32_t i = 0u; i < kCapacity; ++i) {
            if (entries_[i].cmd == cmd) {
                out = entries_[i];
                entries_[i] = {};
                --count_;
                return true;
            }
        }
        return false;
    }

    bool remove_by_pa(uint64_t bounce_pa, BounceEntry &out) noexcept {
        if (bounce_pa == 0ULL || count_ == 0u) return false;
        for (uint32_t i = 0u; i < kCapacity; ++i) {
            if (entries_[i].cmd != nullptr && entries_[i].bounce_pa == bounce_pa) {
                out = entries_[i];
                entries_[i] = {};
                --count_;
                return true;
            }
        }
        return false;
    }

    uint32_t count() const noexcept { return count_; }

  private:
    BounceEntry entries_[kCapacity] = {};
    uint32_t count_ = 0;
};

} // namespace ravyn::rk3588_dma32
