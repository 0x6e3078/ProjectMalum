#pragma once
#include <stdint.h>

#include "v3d_jobs.h"

namespace ravyn::v3d {

// MMU_VIO_ADDR keeps the top 32 bits of the faulting address. va_width comes from
// MMU_DEBUG_INFO (init); the same shift is in Mesa's v3dx_simulator.c (MIT).
constexpr uint64_t fault_address(uint32_t vio, uint32_t va_width) noexcept {
    return uint64_t{vio} << (va_width > 32u ? va_width - 32u : 0u);
}

// QUERY_QUEUE word [6] (v3d_jobs.h).
constexpr uint64_t failure_word(uint32_t reason, uint32_t flags, uint32_t ct0cs, uint32_t ct1cs) noexcept {
    return (reason & 0xffu) | (uint64_t{flags & 0xffffu} << 16) | (uint64_t{ct0cs & 0xffffu} << 32) |
           (uint64_t{ct1cs & 0xffffu} << 48);
}

constexpr bool mmu_failure(uint32_t reason) noexcept {
    return reason == MALUM_FAIL_BCL_MMU || reason == MALUM_FAIL_RCL_MMU || reason == MALUM_FAIL_PIPE_MMU ||
           reason == MALUM_FAIL_PAIR_MMU;
}

constexpr bool timeout_failure(uint32_t reason) noexcept {
    return reason == MALUM_FAIL_BCL_TIMEOUT || reason == MALUM_FAIL_RCL_TIMEOUT ||
           reason == MALUM_FAIL_PIPE_TIMEOUT || reason == MALUM_FAIL_PAIR_TIMEOUT;
}

// Kernel log budget for one kind of message: the first `burst` lines, then one per
// interval, reporting how many were held back. The caller serializes admit().
struct LogGate {
    uint32_t burst;
    uint64_t interval_us;
    uint32_t sent;
    uint64_t last_us;
    uint64_t held;

    bool admit(uint64_t now_us, uint64_t &skipped) noexcept {
        if (sent >= burst && now_us - last_us < interval_us) {
            ++held;
            return false;
        }
        if (sent < burst) ++sent;
        last_us = now_us;
        skipped = held;
        held = 0;
        return true;
    }
};

// Recently released buffer ranges, to tell a fault on memory that has gone from a
// wild address. Writers hold the BO table lock; so do readers.
template <uint32_t N> struct ReleasedRanges {
    static_assert(N && !(N & (N - 1)), "the index wraps with next");
    struct Range {
        uint32_t handle, va, bytes;
    };
    Range ranges[N];
    uint32_t next;

    void add(uint32_t handle, uint32_t va, uint32_t bytes) noexcept {
        ranges[next++ % N] = Range{handle, va, bytes};
    }

    // The newest release that covered va, or nullptr. Unused slots have handle 0.
    const Range *find(uint32_t va) const noexcept {
        for (uint32_t k = 1; k <= N; ++k) {
            const Range &r = ranges[(next - k) % N];
            if (r.handle && va >= r.va && va - r.va < r.bytes) return &r;
        }
        return nullptr;
    }
};

} // namespace ravyn::v3d
