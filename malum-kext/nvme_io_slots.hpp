// SPDX-License-Identifier: MIT
#pragma once
/* NVMe I/O commands in flight at once: which slot each command occupies, and matching completions to
 * slots. No kernel dependencies, so the bookkeeping is host-tested (tests/nvme_io_slots_driver.cpp).
 *
 * The caller serializes every call but done() with one lock. A slot is Free, Owned (taken; its PRP list
 * is being written, outside the lock) or Issued (in the SQ). A command's ID encodes its slot index and
 * a generation sequence above, so a stale or stray completion is recognized and not credited to the
 * slot's next command. NVMe 2.0 base specification: the CQE phase tag (status bit 0) flips on each
 * pass through the queue; an SQ of N entries holds N - 1 commands.
 */

#include "nvme_frontier_opt.hpp"
#include <stdint.h>

namespace malum::nvme::slots {

inline constexpr uint32_t kFree = 0u, kOwned = 1u, kIssued = 2u;
inline constexpr uint16_t kAborted = 0xFFFFu; /* status of a command ended by a controller reset */

struct Slot {
    uint32_t state;
    uint32_t done; /* set with release order once status is final; read with acquire order */
    uint16_t cid;
    uint16_t status; /* CQE status without the phase bit */
};

template <uint32_t N> struct Table {
    static_assert(N >= 1u && N <= 64u, "the slot number lives in the CID's low six bits");
    static constexpr uint64_t kAllMask = (N == 64u) ? ~0ULL : ((1ULL << N) - 1ULL);
    Slot slots[N];
    uint64_t used_mask;   /* bit i = 1: Owned or Issued; zero-init safe (all free) */
    uint64_t issued_mask; /* bit i = 1: Issued and not yet completed; zero-init safe */
    uint64_t limit_mask;  /* 0 => kAllMask (zero-init safe), or low max_slots bits for CAP.MQES clamp */
    uint16_t seq;

    void set_limit(uint32_t max_slots) noexcept {
        limit_mask = (max_slots == 0u || max_slots >= N) ? kAllMask : ((1ULL << max_slots) - 1ULL);
    }

    uint64_t allowed_mask() const noexcept { return limit_mask ? (limit_mask & kAllMask) : kAllMask; }

    /* A free slot, now Owned, or -1. O(1) via free-slot bitmap. */
    int try_acquire() noexcept {
        const uint64_t free_mask = (~used_mask) & allowed_mask();
        if (free_mask == 0ULL) return -1;
        const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(free_mask));
        used_mask |= (1ULL << i);
        slots[i].state = kOwned;
        __atomic_store_n(&slots[i].done, 0u, __ATOMIC_RELAXED);
        return static_cast<int>(i);
    }

    /* Marks Owned slot i Issued and returns the CID to put in its SQE. Also used to issue a retry. */
    uint16_t issue(int i) noexcept {
        const uint32_t idx = static_cast<uint32_t>(i);
        Slot &s = slots[idx];
        seq = static_cast<uint16_t>(seq + 1u);
        s.cid = static_cast<uint16_t>(((seq & 0x3FFu) << 6) | idx);
        s.status = 0u;
        __atomic_store_n(&s.done, 0u, __ATOMIC_RELAXED);
        s.state = kIssued;
        issued_mask |= (1ULL << idx);
        return s.cid;
    }

    /* Credits one CQE. False for a CQE that matches no command in flight. */
    bool complete(uint16_t cid, uint16_t status) noexcept {
        const uint32_t i = cid & 0x3Fu;
        if (i >= N) return false;
        Slot &s = slots[i];
        if (s.state != kIssued || s.cid != cid || __atomic_load_n(&s.done, __ATOMIC_ACQUIRE)) return false;
        s.status = status;
        issued_mask &= ~(1ULL << i);
        __atomic_store_n(&s.done, 1u, __ATOMIC_RELEASE);
        return true;
    }

    /* After a controller reset: no command in flight will complete. Returns mask of aborted slots. */
    uint64_t fail_issued() noexcept {
        uint64_t aborted_mask = 0ULL;
        uint64_t m = issued_mask;
        while (m != 0ULL) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(m));
            m &= m - 1ULL;
            Slot &s = slots[i];
            if (s.state == kIssued && !__atomic_load_n(&s.done, __ATOMIC_ACQUIRE)) {
                s.status = kAborted;
                __atomic_store_n(&s.done, 1u, __ATOMIC_RELEASE);
                aborted_mask |= (1ULL << i);
            }
        }
        issued_mask = 0ULL;
        return aborted_mask;
    }

    void release(int i) noexcept {
        const uint32_t idx = static_cast<uint32_t>(i);
        slots[idx].state = kFree;
        used_mask &= ~(1ULL << idx);
        issued_mask &= ~(1ULL << idx);
    }

    /* May be called without the lock. */
    bool done(int i) const noexcept { return __atomic_load_n(&slots[i].done, __ATOMIC_ACQUIRE) != 0u; }

    uint32_t in_flight() const noexcept { return static_cast<uint32_t>(__builtin_popcountll(issued_mask)); }

    uint32_t free_count() const noexcept {
        return static_cast<uint32_t>(__builtin_popcountll((~used_mask) & allowed_mask()));
    }
};

/* Consumes every posted CQE from cq (depth entries), crediting each to t. Cqe needs cid and status
 * members; barrier() runs before each phase check, and after it so that the command id is not read
 * before the controller wrote it. Returns the number consumed (the caller rings the CQ head doorbell if
 * non-zero) and counts strays. If completed_mask is non-null, sets bit (cid & 0x3F) for each credited CQE. */
template <typename Cqe, typename TableT, typename Barrier>
uint32_t reap(volatile Cqe *cq, uint32_t depth, uint16_t &head, uint8_t &phase, TableT &t, uint32_t &strays,
              Barrier &&barrier, uint64_t *completed_mask = nullptr) noexcept {
    uint32_t n = 0;
    uint64_t mask = 0ULL;
    for (;;) {
        barrier();
        const uint16_t status = __atomic_load_n(&cq[head].status, __ATOMIC_ACQUIRE);
        if ((status & 1u) != phase) break;
        barrier();
        const uint16_t cid = cq[head].cid;
        if (!t.complete(cid, static_cast<uint16_t>(status >> 1))) {
            ++strays;
        } else {
            mask |= (1ULL << (cid & 0x3Fu));
        }
        if (++head >= depth) {
            head = 0u;
            phase ^= 1u;
        }
        ++n;
    }
    if (completed_mask) *completed_mask = mask;
    return n;
}

/* Fast-barrier CQE reaper for fixed Table<N>: uses dmb ld per CQE + single trailing dsb ld per batch. */
template <typename Cqe, typename TableT, typename EntryBarrier, typename FinalBarrier>
uint32_t reap_fast(volatile Cqe *cq, uint32_t depth, uint16_t &head, uint8_t &phase, TableT &t,
                   uint32_t &strays, EntryBarrier &&entry_barrier, FinalBarrier &&final_barrier,
                   uint64_t *completed_mask = nullptr) noexcept {
    uint32_t n = 0u;
    uint64_t mask = 0ULL;
    for (;;) {
#if defined(__aarch64__)
        const uint16_t status = cq[head].status;
#else
        const uint16_t status = __atomic_load_n(&cq[head].status, __ATOMIC_ACQUIRE);
#endif
        if ((status & 1u) != phase) break;
        entry_barrier();
        const uint16_t cid = cq[head].cid;
        if (!t.complete(cid, static_cast<uint16_t>(status >> 1))) {
            ++strays;
        } else {
            mask |= (1ULL << (cid & 0x3Fu));
        }
        if (++head >= depth) {
            head = 0u;
            phase ^= 1u;
        }
        ++n;
    }
    if (n > 0u) final_barrier();
    if (completed_mask) *completed_mask = mask;
    return n;
}

/* Dynamically sized slot table (1..255 slots per I/O queue) for negotiated queue depths up to 256.
 * O(1) free-slot acquisition, release, in_flight(), free_count(), and issued-slot iteration via
 * 4 x 64-bit bitmaps (256 bits) + __builtin_ctzll. Slot index lives in the low 8 bits of CID,
 * 8-bit sequence in the high 8 bits. Backed by caller-owned heap memory (0 B static .bss). */
struct DynamicTable {
    static constexpr uint32_t kMaxSlots = 255u;
    static constexpr uint32_t kBitmapWords = 4u;

    Slot *slots = nullptr;
    uint32_t count = 0u;
    uint32_t used_count = 0u;
    uint32_t active = 0u;
    uint64_t valid_mask[kBitmapWords] = {0ULL, 0ULL, 0ULL, 0ULL};
    uint64_t used_mask[kBitmapWords] = {0ULL, 0ULL, 0ULL, 0ULL};
    uint64_t issued_mask[kBitmapWords] = {0ULL, 0ULL, 0ULL, 0ULL};
    uint16_t seq = 0u;

    void init(Slot *storage, uint32_t n) noexcept {
        slots = storage;
        count = n > kMaxSlots ? kMaxSlots : n;
        used_count = 0u;
        active = 0u;
        seq = 0u;
        for (uint32_t w = 0u; w < kBitmapWords; ++w) {
            used_mask[w] = 0ULL;
            issued_mask[w] = 0ULL;
            const uint32_t base = w << 6;
            if (base >= count) {
                valid_mask[w] = 0ULL;
            } else {
                const uint32_t rem = count - base;
                valid_mask[w] = rem >= 64u ? ~0ULL : ((1ULL << rem) - 1ULL);
            }
        }
    }

    /* O(1) acquisition: at most 4 bitmap word checks + __builtin_ctzll. Starting at word 0 keeps
     * active low-index slots hot in L1D cache. */
    int try_acquire() noexcept {
        if (!slots || used_count >= count) return -1;
        for (uint32_t w = 0u; w < kBitmapWords; ++w) {
            const uint64_t free_bits = (~used_mask[w]) & valid_mask[w];
            if (free_bits != 0ULL) {
                const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(free_bits));
                const uint32_t idx = (w << 6) | bit;
                used_mask[w] |= (1ULL << bit);
                ++used_count;
                slots[idx].state = kOwned;
                __atomic_store_n(&slots[idx].done, 0u, __ATOMIC_RELAXED);
                return static_cast<int>(idx);
            }
        }
        return -1;
    }

    uint16_t issue(int i) noexcept {
        const uint32_t idx = static_cast<uint32_t>(i);
        Slot &s = slots[idx];
        seq = static_cast<uint16_t>(seq + 1u);
        s.cid = static_cast<uint16_t>(((seq & 0xFFu) << 8) | (idx & 0xFFu));
        s.status = 0u;
        __atomic_store_n(&s.done, 0u, __ATOMIC_RELAXED);
        s.state = kIssued;
        const uint32_t w = idx >> 6;
        const uint64_t bit = 1ULL << (idx & 63u);
        if ((issued_mask[w] & bit) == 0ULL) {
            issued_mask[w] |= bit;
            ++active;
        }
        return s.cid;
    }

    bool complete(uint16_t cid, uint16_t status, uint32_t *slot_out = nullptr) noexcept {
        const uint32_t i = cid & 0xFFu;
        if (!slots || i >= count) return false;
        Slot &s = slots[i];
        if (s.state != kIssued || s.cid != cid || __atomic_load_n(&s.done, __ATOMIC_ACQUIRE)) return false;
        s.status = status;
        const uint32_t w = i >> 6;
        const uint64_t bit = 1ULL << (i & 63u);
        if ((issued_mask[w] & bit) != 0ULL) {
            issued_mask[w] &= ~bit;
            if (active > 0u) --active;
        }
        __atomic_store_n(&s.done, 1u, __ATOMIC_RELEASE);
        if (slot_out) *slot_out = i;
        return true;
    }

    /* Aborts every issued slot in O(in_flight) time via issued_mask. Optionally populates aborted_mask[4]. */
    uint32_t fail_issued(uint64_t aborted_mask[kBitmapWords] = nullptr) noexcept {
        if (aborted_mask) {
            for (uint32_t w = 0u; w < kBitmapWords; ++w)
                aborted_mask[w] = 0ULL;
        }
        if (!slots) return 0u;
        uint32_t aborted_n = 0u;
        for (uint32_t w = 0u; w < kBitmapWords; ++w) {
            uint64_t m = issued_mask[w];
            while (m != 0ULL) {
                const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(m));
                m &= m - 1ULL;
                const uint32_t idx = (w << 6) | bit;
                Slot &s = slots[idx];
                if (s.state == kIssued && !__atomic_load_n(&s.done, __ATOMIC_ACQUIRE)) {
                    s.status = kAborted;
                    __atomic_store_n(&s.done, 1u, __ATOMIC_RELEASE);
                    if (aborted_mask) aborted_mask[w] |= (1ULL << bit);
                    ++aborted_n;
                }
            }
            issued_mask[w] = 0ULL;
        }
        active = 0u;
        return aborted_n;
    }

    void release(int i) noexcept {
        if (!slots || i < 0 || static_cast<uint32_t>(i) >= count) return;
        const uint32_t idx = static_cast<uint32_t>(i);
        const uint32_t w = idx >> 6;
        const uint64_t bit = 1ULL << (idx & 63u);
        slots[idx].state = kFree;
        if ((used_mask[w] & bit) != 0ULL) {
            used_mask[w] &= ~bit;
            if (used_count > 0u) --used_count;
        }
        if ((issued_mask[w] & bit) != 0ULL) {
            issued_mask[w] &= ~bit;
            if (active > 0u) --active;
        }
    }

    /* O(1) lookup of the first slot index that is both in sleep_mask and currently issued. */
    int first_issued_in_mask(const uint64_t sleep_mask[kBitmapWords]) const noexcept {
        for (uint32_t w = 0u; w < kBitmapWords; ++w) {
            const uint64_t m = sleep_mask[w] & issued_mask[w];
            if (m != 0ULL) {
                return static_cast<int>((w << 6) | static_cast<uint32_t>(__builtin_ctzll(m)));
            }
        }
        return -1;
    }

    bool done(int i) const noexcept { return __atomic_load_n(&slots[i].done, __ATOMIC_ACQUIRE) != 0u; }

    uint32_t in_flight() const noexcept { return __atomic_load_n(&active, __ATOMIC_RELAXED); }

    uint32_t free_count() const noexcept { return count > used_count ? (count - used_count) : 0u; }
};

/* Reaps up to max_entries posted CQEs from cq, invoking on_complete(slot_idx, status) for each matched
 * CQE. Bounded batch size prevents stack overflow when delivering async completions outside locks. */
template <typename Cqe, typename Barrier, typename OnComplete>
uint32_t reap_bounded(volatile Cqe *cq, uint32_t depth, uint16_t &head, uint8_t &phase, DynamicTable &t,
                      uint32_t &strays, uint32_t max_entries, Barrier &&barrier,
                      OnComplete &&on_complete) noexcept {
    uint32_t n = 0u;
    while (n < max_entries) {
        barrier();
        const uint16_t status = cq[head].status;
        if ((status & 1u) != phase) break;
        barrier();
        const uint16_t cid = cq[head].cid;
        const uint16_t sc = static_cast<uint16_t>(status >> 1);
        uint32_t slot_idx = 0u;
        if (t.complete(cid, sc, &slot_idx)) {
            on_complete(slot_idx, sc);
        } else {
            ++strays;
        }
        if (++head >= depth) {
            head = 0u;
            phase ^= 1u;
        }
        ++n;
    }
    return n;
}

/* Fast-barrier bounded CQE reaper: uses load-load barrier (dmb ld) between phase check and cid read,
 * plus a single trailing barrier (dsb ld) after the loop when n > 0 (0 barriers when empty). */
template <typename Cqe, typename EntryBarrier, typename FinalBarrier, typename OnComplete>
uint32_t reap_bounded_fast(volatile Cqe *cq, uint32_t depth, uint16_t &head, uint8_t &phase, DynamicTable &t,
                           uint32_t &strays, uint32_t max_entries, EntryBarrier &&entry_barrier,
                           FinalBarrier &&final_barrier, OnComplete &&on_complete) noexcept {
    uint32_t n = 0u;
    while (n < max_entries) {
        const uint16_t status = cq[head].status;
        if ((status & 1u) != phase) break;
        entry_barrier();
        const uint16_t cid = cq[head].cid;
        const uint16_t sc = static_cast<uint16_t>(status >> 1);
        uint32_t slot_idx = 0u;
        if (t.complete(cid, sc, &slot_idx)) {
            on_complete(slot_idx, sc);
        } else {
            ++strays;
        }
        if (++head >= depth) {
            head = 0u;
            phase ^= 1u;
        }
        ++n;
    }
    if (n > 0u) final_barrier();
    return n;
}

} // namespace malum::nvme::slots
