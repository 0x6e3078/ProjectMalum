// SPDX-License-Identifier: MIT
#pragma once
/* Standalone frontier IOPS microarchitecture helpers for MalumPi5NVMe (BCM2712
 * Cortex-A76):
 *   1. PackedCqHeadPhase: torn-free single-word atomic (cq_head | (cq_phase <<
 * 16)) for lock-free cqe_posted_hint() without wrap races.
 *   2. PerCpuDeliverGuard: cache-line-padded, hash-indexed reentrant deliverer
 * guard that eliminates 16-slot ldar scans and cache-line-0 CAS bouncing inside
 * the queue spinlock.
 *   3. Cortex-A76 poll_pause(): ISB pipeline pause instead of 1-cycle-NOP
 * YIELD.
 *   4. CoarseDeadlineClock: raw cntvct_el0 tick deadlines with zero per-I/O
 * 128-bit mul/div.
 *   5. Batch-reap prefetch & single dmb ld helpers.
 *   6. Posted BAR0 doorbell offset/fallback routing helper.
 *
 * Freestanding C++20 with zero kernel headers so every primitive is
 * host-testable under C++20 multi-threaded stress harnesses.
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::nvme::frontier {

/* 1. Torn-free single-word packed (cq_head, cq_phase) state for lock-free CQE
 * phase peeks. */
struct CqHeadPhase {
    uint16_t head;
    bool phase;
};

struct PackedCqHeadPhase {
    uint32_t packed = (1u << 16); /* NVMe initial phase = 1, head = 0 */

    static constexpr uint32_t pack(uint16_t head, bool phase) noexcept {
        return static_cast<uint32_t>(head) | (phase ? (1u << 16) : 0u);
    }

    static constexpr CqHeadPhase unpack(uint32_t raw) noexcept {
        return {static_cast<uint16_t>(raw & 0xFFFFu), ((raw >> 16) & 1u) != 0u};
    }

    void reset(uint16_t head = 0u, bool phase = true) noexcept {
        __atomic_store_n(&packed, pack(head, phase), __ATOMIC_RELEASE);
    }

    CqHeadPhase load_relaxed() const noexcept { return unpack(__atomic_load_n(&packed, __ATOMIC_RELAXED)); }

    CqHeadPhase load_acquire() const noexcept { return unpack(__atomic_load_n(&packed, __ATOMIC_ACQUIRE)); }

    void store_release(uint16_t head, bool phase) noexcept {
        __atomic_store_n(&packed, pack(head, phase), __ATOMIC_RELEASE);
    }

    /* Advance CQ head by 1 (caller holds queue lock), flipping phase atomically
   * on wrap. */
    CqHeadPhase advance_under_lock(uint16_t ring_depth) noexcept {
        const CqHeadPhase cur = unpack(__atomic_load_n(&packed, __ATOMIC_RELAXED));
        if (ring_depth == 0u) return cur;
        uint16_t next_head = static_cast<uint16_t>(cur.head + 1u);
        bool next_phase = cur.phase;
        if (next_head >= ring_depth) {
            next_head = 0u;
            next_phase = !next_phase;
        }
        store_release(next_head, next_phase);
        return {next_head, next_phase};
    }
};

/* 2. Zero-contention cache-line-padded, hash-indexed reentrant deliverer guard.
 * Each slot sits on its own 64 B Cortex-A76 cache line so concurrent cores
 * never false-share during enter()/leave(). A thread only queries its own tid
 * in contains(), so __ATOMIC_RELAXED is strictly sufficient under ARM64
 * single-thread program order (zero ldar inside spinlock). */
template <size_t kSlots = 16u> class PerCpuDeliverGuard {
    static_assert(kSlots >= 4u && (kSlots & (kSlots - 1u)) == 0u, "kSlots must be a power of 2 >= 4");

  public:
    struct alignas(64) Slot {
        uintptr_t tid = 0u;
        uint32_t depth = 0u;
    };

    static constexpr size_t slot_count() noexcept { return kSlots; }

    static constexpr size_t hash_slot(uintptr_t tid) noexcept {
        return static_cast<size_t>(((tid >> 4) ^ (tid >> 12)) & (kSlots - 1u));
    }

    bool enter(uintptr_t tid) noexcept {
        if (tid == 0u) return false;
        const size_t base = hash_slot(tid);
        /* Fast path 1: check reentrancy at hashed slot or probed slot (same thread
     * -> relaxed). */
        for (size_t i = 0u; i < kSlots; ++i) {
            const size_t idx = (base + i) & (kSlots - 1u);
            if (__atomic_load_n(&slots_[idx].tid, __ATOMIC_RELAXED) == tid) {
                ++slots_[idx].depth;
                return true;
            }
        }
        /* Fast path 2: claim hashed slot first, linear-probe only on collision. */
        for (size_t i = 0u; i < kSlots; ++i) {
            const size_t idx = (base + i) & (kSlots - 1u);
            uintptr_t expected = 0u;
            if (__atomic_compare_exchange_n(&slots_[idx].tid, &expected, tid, false, __ATOMIC_ACQUIRE,
                                            __ATOMIC_RELAXED)) {
                slots_[idx].depth = 1u;
                return true;
            }
        }
        return false;
    }

    void leave(uintptr_t tid) noexcept {
        if (tid == 0u) return;
        const size_t base = hash_slot(tid);
        for (size_t i = 0u; i < kSlots; ++i) {
            const size_t idx = (base + i) & (kSlots - 1u);
            if (__atomic_load_n(&slots_[idx].tid, __ATOMIC_RELAXED) == tid) {
                if (slots_[idx].depth > 1u) {
                    --slots_[idx].depth;
                    return;
                }
                slots_[idx].depth = 0u;
                __atomic_store_n(&slots_[idx].tid, uintptr_t{0u}, __ATOMIC_RELEASE);
                return;
            }
        }
    }

    bool contains(uintptr_t tid) const noexcept {
        if (tid == 0u) return false;
        const size_t base = hash_slot(tid);
        if (__atomic_load_n(&slots_[base].tid, __ATOMIC_RELAXED) == tid) return true;
        for (size_t i = 1u; i < kSlots; ++i) {
            const size_t idx = (base + i) & (kSlots - 1u);
            if (__atomic_load_n(&slots_[idx].tid, __ATOMIC_RELAXED) == tid) return true;
        }
        return false;
    }

  private:
    Slot slots_[kSlots]{};
};

template <size_t kSlots = 16u> class ScopedDeliverGuard {
  public:
    ScopedDeliverGuard(PerCpuDeliverGuard<kSlots> &guard, uintptr_t tid, bool enabled) noexcept
        : guard_(guard), tid_(tid), active_(enabled && guard.enter(tid)) {}

    ~ScopedDeliverGuard() noexcept {
        if (active_) guard_.leave(tid_);
    }

    ScopedDeliverGuard(const ScopedDeliverGuard &) = delete;
    ScopedDeliverGuard &operator=(const ScopedDeliverGuard &) = delete;

    bool active() const noexcept { return active_; }

  private:
    PerCpuDeliverGuard<kSlots> &guard_;
    uintptr_t tid_;
    bool active_;
};

/* 3. Cortex-A76 poll pause: ISB pauses ~10-20 cycles instead of 1-cycle NOP
 * YIELD. */
inline void poll_pause(bool use_isb = true) noexcept {
#if defined(__aarch64__)
    if (use_isb) {
        __asm__ volatile("isb" ::: "memory");
    } else {
        __asm__ volatile("yield" ::: "memory");
    }
#elif defined(__x86_64__) || defined(__i386__)
    (void)use_isb;
    __asm__ volatile("pause" ::: "memory");
#else
    (void)use_isb;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
#endif
}

/* 4. Batch-reap prefetch (cached AsyncSlot metadata, never Normal-NC CQ ring) &
 * single barrier. */
inline void prefetch_slot_read(const void *ptr) noexcept {
    __builtin_prefetch(ptr, 0, 1);
}

inline void prefetch_slot_write(void *ptr) noexcept {
    __builtin_prefetch(ptr, 1, 1);
}

inline void cqe_batch_load_barrier() noexcept {
#if defined(__aarch64__)
    __asm__ volatile("dmb ld" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

/* 5. Coarse cntvct_el0 deadline clock: eliminates per-submit 128-bit mul/div.
 */
inline uint64_t read_cntvct() noexcept {
#if defined(__aarch64__)
    uint64_t v = 0u;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return 0u;
#endif
}

inline uint64_t read_cntfrq() noexcept {
#if defined(__aarch64__)
    uint64_t v = 0u;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v != 0u ? v : 54000000ULL;
#else
    return 54000000ULL; /* BCM2712 54 MHz generic timer default */
#endif
}

struct CoarseDeadlineClock {
    uint64_t freq_hz = 54000000ULL;

    constexpr uint64_t us_to_ticks(uint64_t us) const noexcept {
        const uint64_t f = freq_hz != 0u ? freq_hz : 54000000ULL;
        const uint64_t whole_sec = us / 1000000ULL;
        const uint64_t rem_us = us % 1000000ULL;
        return whole_sec * f + (rem_us * f) / 1000000ULL;
    }

    constexpr uint64_t ticks_to_us(uint64_t ticks) const noexcept {
        const uint64_t f = freq_hz != 0u ? freq_hz : 54000000ULL;
        const uint64_t whole_sec = ticks / f;
        const uint64_t rem_ticks = ticks % f;
        return whole_sec * 1000000ULL + (rem_ticks * 1000000ULL) / f;
    }

    /* Unsigned wrap-safe expiry test. */
    static constexpr bool is_expired(uint64_t issued_ticks, uint64_t now_ticks,
                                     uint64_t timeout_ticks) noexcept {
        return (now_ticks - issued_ticks) >= timeout_ticks;
    }
};

/* 6. Posted BAR0 doorbell routing helper (host-testable fallback logic). */
inline constexpr uint32_t kDoorbellBaseOffset = 0x1000u;

struct DoorbellRoute {
    bool use_posted;
    uint32_t offset;
};

inline void posted_doorbell_barrier() noexcept {
#if defined(__aarch64__)
    __asm__ volatile("dsb oshst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

constexpr DoorbellRoute resolve_doorbell_route(bool db_posted_enabled, bool db_region_valid,
                                               uint32_t bar0_offset) noexcept {
    if (db_posted_enabled && db_region_valid && bar0_offset >= kDoorbellBaseOffset) {
        return {true, bar0_offset - kDoorbellBaseOffset};
    }
    return {false, bar0_offset};
}

} // namespace malum::nvme::frontier
