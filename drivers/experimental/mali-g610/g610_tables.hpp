// SPDX-License-Identifier: MIT
/* Memory attributes from panthor_mmu.c, Linux v6.14, used under MIT.
 * Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org>
 * Copyright 2023 Collabora ltd.
 */
#pragma once

#include <stdint.h>

namespace malum::g610 {

// Arm DDI 0487B.a D4.3.1-3 and D4.4, stage 1, 4 KiB granule,
// 48-bit VA, no LPA. A failed map takes back what it wrote. An installed tree
// may only gain new leaves or lose leaves followed by synchronous revocation.
class Tables {
  public:
    static constexpr unsigned max_pages = 768;

  private:
    volatile uint64_t *pool_;
    uint64_t base_, limit_;
    unsigned pages_, used_{};
    bool valid_{};
    // Empty leaf tables. The first `ready_` can be used again, the others only after a flush.
    uint16_t free_[max_pages]{};
    unsigned ready_{}, count_{};
    uint64_t dirty_from_{}, dirty_to_{}; // bytes of the pool, written and not yet published

    void touch(volatile uint64_t *entry, uint64_t bytes = 8) noexcept {
        const uint64_t at = uint64_t(entry - pool_) * 8;
        if (dirty_from_ == dirty_to_) dirty_from_ = dirty_to_ = at;
        if (at < dirty_from_) dirty_from_ = at;
        if (at + bytes > dirty_to_) dirty_to_ = at + bytes;
    }
    void write(volatile uint64_t &entry, uint64_t value) noexcept {
        entry = value;
        touch(&entry);
    }

    volatile uint64_t *allocate() noexcept {
        unsigned page = used_;
        if (ready_) {
            page = free_[--ready_];
            free_[ready_] = free_[--count_];
        } else if (used_ == pages_)
            return nullptr;
        else
            ++used_;
        auto *p = pool_ + page * 512;
        for (unsigned i = 0; i < 512; i++)
            p[i] = 0;
        touch(p, 4096);
        return p;
    }

    volatile uint64_t *descend(volatile uint64_t *entry) noexcept {
        const uint64_t value = *entry;
        if (!value) {
            auto *p = allocate();
            if (p) write(*entry, (base_ + uint64_t(p - pool_) * 8) | 3);
            return p;
        }
        const uint64_t offset = (value & ~4095ULL) - base_;
        if ((value & 4095) != 3 || offset >= uint64_t{used_} * 4096) return nullptr;
        return pool_ + offset / 8;
    }

  public:
    Tables() = default;
    // The caller owns contiguous aligned pages, not accessible
    // to clients. Complete all stores before publishing via AS_COMMAND_UPDATE.
    Tables(volatile uint64_t *cpu, uint64_t pa, unsigned pages, unsigned pa_bits) noexcept {
        init(cpu, pa, pages, pa_bits);
    }
    void init(volatile uint64_t *cpu, uint64_t pa, unsigned pages, unsigned pa_bits) noexcept {
        pool_ = cpu;
        base_ = pa;
        limit_ = pa_bits >= 32 && pa_bits <= 48 ? 1ULL << pa_bits : 0;
        pages_ = pages;
        used_ = ready_ = count_ = 0;
        dirty_from_ = dirty_to_ = 0;
        valid_ = cpu && pa && !((reinterpret_cast<uintptr_t>(cpu) | pa) & 4095) && pa < limit_ &&
                 pages <= max_pages && pages <= (limit_ - pa) / 4096 && allocate();
    }
    Tables(const Tables &) = delete;
    Tables &operator=(const Tables &) = delete;

    bool map(uint64_t va, uint64_t pa, uint64_t bytes, bool writable, bool executable,
             bool uncached) noexcept {
        if (!valid_) return false;
        constexpr uint64_t aperture = 1ULL << 48;
        const auto pool_end = base_ + uint64_t{pages_} * 4096;
        if (!bytes || (va | pa | bytes) & 4095 || va >= aperture || bytes > aperture - va || pa >= limit_ ||
            bytes > limit_ - pa || (pa < pool_end && pa + bytes > base_))
            return false;
        // AF, AP[1] (unprivileged), AP[2] (RO), UXN and AttrIndx 0=WB,1=NC.
        // With AS_MEMATTR[0]=0x8f, SH_IS shares WB data within Mali.
        // CPU cache maintenance is still required on this non-coherent bus.
        const uint64_t flags = 3 | (1u << 10) | (1u << 6) | (!writable ? 1u << 7 : 0) |
                               (!executable ? 1ULL << 54 : 0) | (uncached ? 4 : (3u << 8));
        const uint64_t start = va;
        for (; bytes; va += 4096, pa += 4096, bytes -= 4096) {
            auto *table = pool_;
            for (unsigned shift = 39; table && shift > 12; shift -= 9)
                table = descend(&table[(va >> shift) & 511]);
            if (!table || table[(va >> 12) & 511]) {
                remove(start, va - start);
                return false;
            }
            write(table[(va >> 12) & 511], pa | flags);
        }
        return true;
    }

    // The owning VM must invalidate the AS before releasing any removed physical pages, and then
    // call flushed(), which makes the leaf tables that this has emptied available again.
    void remove(uint64_t va, uint64_t bytes) noexcept {
        if (((va | bytes) & 4095) || va >= (1ULL << 48) || bytes > (1ULL << 48) - va) return;
        for (; bytes; va += 4096, bytes -= 4096) {
            volatile uint64_t *table = pool_, *parent = nullptr;
            for (unsigned shift = 39; shift > 12; shift -= 9) {
                parent = &table[(va >> shift) & 511];
                const auto e = *parent;
                const uint64_t offset = (e & ~4095ULL) - base_;
                if ((e & 4095) != 3 || offset >= uint64_t{used_} * 4096) {
                    table = nullptr;
                    break;
                }
                table = pool_ + offset / 8;
            }
            if (!table) continue;
            write(table[(va >> 12) & 511], 0);
            // Look once, with the last page of this table that is removed.
            if (bytes != 4096 && ((va >> 12) & 511) != 511) continue;
            unsigned i = 0;
            while (i < 512 && !table[i])
                ++i;
            if (i < 512) continue;
            write(*parent, 0);
            free_[count_++] = uint16_t((table - pool_) / 512);
        }
    }
    void flushed() noexcept { ready_ = count_; }
    // The part of the pool to clean from the CPU cache before the GPU may walk it.
    uint64_t take_dirty(uint64_t &bytes) noexcept {
        const uint64_t from = dirty_from_;
        bytes = dirty_to_ - from;
        dirty_from_ = dirty_to_ = 0;
        return from;
    }
    unsigned used_bytes() const noexcept { return used_ * 4096; }
    uint64_t root() const noexcept { return valid_ ? base_ : 0; }
};

} // namespace malum::g610
