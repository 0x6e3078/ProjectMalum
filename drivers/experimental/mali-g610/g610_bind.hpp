// SPDX-License-Identifier: MIT
#pragma once
#include "g610_tables.hpp"
#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_uapi.h"

namespace malum::g610 {

// One per connection, under the VM lock. Buffer handles are non-recycled
// for the lifetime of the connection. The owner retains each wired descriptor
// while referenced and waits for submissions and revokes translations before releasing memory.
struct Buffer {
    uintptr_t owner;
    uint32_t handle;
    uint64_t bytes;
    bool writable, executable;
    bool exported{};
    int references{}; // to the descriptor, before any export

    // An IOMemoryMap retains the descriptor past handle close and there is no callback on the last
    // unmap. The VM keeps such a buffer and its charge until the count is back.
    bool mapped(int now) const noexcept { return exported && now > references; }
};

class Bindings {
    static constexpr uint64_t max_bytes = 1ULL << 30;
    uintptr_t owner_;
    MalumMaliVmBind *entries_;
    unsigned capacity_, count_{};
    uint64_t bytes_{};

  public:
    Bindings() = default;
    Bindings(uintptr_t owner, MalumMaliVmBind *entries, unsigned capacity) noexcept {
        init(owner, entries, capacity);
    }
    void init(uintptr_t owner, MalumMaliVmBind *entries, unsigned capacity) noexcept {
        owner_ = owner;
        entries_ = entries;
        capacity_ = entries && capacity <= 16384 ? capacity : 0;
        count_ = 0;
        bytes_ = 0;
    }
    Bindings(const Bindings &) = delete;
    Bindings &operator=(const Bindings &) = delete;

    bool bind(const MalumMaliVmBind &op, const Buffer *bo, uint32_t *removed = nullptr) noexcept {
        const uint64_t va = op.gpu_va, n = op.size_bytes;
        constexpr auto end = rk3588_mali::kPanthorUserVaRange;
        if (!owner_ || !va || !n || va >= end || n > end - va || ((va | n | op.bo_offset) & 4095) ||
            (op.flags & ~MALUM_MALI_BIND_VALID_FLAGS))
            return false;
        if (!op.bo_handle) {
            if (bo || op.flags || op.bo_offset) return false;
            for (unsigned i = 0; i < count_; ++i) {
                const auto m = entries_[i];
                if (va < m.gpu_va || va + n > m.gpu_va + m.size_bytes) continue;
                const auto left = va - m.gpu_va, right = m.size_bytes - left - n;
                if (left && right && count_ == capacity_) return false;
                if (!left && !right) entries_[i] = entries_[--count_];
                if (left) entries_[i].size_bytes = left;
                if (right)
                    entries_[left ? count_++ : i] = {m.bo_handle, m.flags, m.bo_offset + left + n, va + n,
                                                     right};
                if (removed) *removed = m.bo_handle;
                bytes_ -= n;
                return true;
            }
            return false;
        }
        if (!bo || bo->owner != owner_ || bo->handle != op.bo_handle || bo->bytes > MALUM_MALI_MAX_BO_BYTES ||
            op.bo_offset > bo->bytes || n > bo->bytes - op.bo_offset ||
            (!bo->writable && !(op.flags & MALUM_MALI_BIND_READONLY)) ||
            (!bo->executable && !(op.flags & MALUM_MALI_BIND_NOEXEC)) || full(n))
            return false;
        for (unsigned i = 0; i < count_; ++i) {
            const auto &m = entries_[i];
            if (m.gpu_va < va + n && va < m.gpu_va + m.size_bytes) return false;
        }
        entries_[count_++] = op;
        bytes_ += n;
        return true;
    }

    bool full(uint64_t n) const noexcept { return count_ == capacity_ || n > max_bytes - bytes_; }

    bool references(uint32_t handle) const noexcept {
        for (unsigned i = 0; i < count_; ++i)
            if (entries_[i].bo_handle == handle) return true;
        return false;
    }

    bool stream(uint64_t va, uint32_t bytes) const noexcept {
        if (!bytes || bytes > MALUM_MALI_MAX_CALL_BYTES || ((va | bytes) & 7)) return false;
        for (unsigned i = 0; i < count_; ++i) {
            const auto &m = entries_[i];
            if (va >= m.gpu_va && bytes <= m.size_bytes && va - m.gpu_va <= m.size_bytes - bytes) return true;
        }
        return false;
    }
};

} // namespace malum::g610
