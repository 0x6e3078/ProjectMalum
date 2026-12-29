// SPDX-License-Identifier: MIT
#pragma once
/* Wave 3 Task W2 — Per-I/O CPU Slayer primitives (zero kernel dependencies; host-testable).
 *
 * Covers:
 *  1. ResetGate: two-phase sleep-safe reset coordination so IoQueue::lock can use preemption-disabled
 *     IOSimpleLock without ever holding a spinlock across kpi_IOSleep() during controller recovery.
 *  2. 4K aligned fast-path helpers: single-page predicate, 4x-unrolled 64-line ARM64 cache sync,
 *     and direct 8x64-bit QWORD NVMe R/W SQE writer (no stack NvmeSqe zero-init / by-value copy / mem_copy).
 *  3. Adaptive submit-side SQ doorbell coalescing predicate (zero QD1/QD2 penalty; strict liveness).
 *  4. 2-slot lock-free VptrCache for request_memory::has_segments() (skips OSMetaClassBase::metaCast).
 *  5. Strict post-DMA read DC IVAC eligibility gate (64B-aligned exclusive zero-map reads only).
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::nvme::w2 {

inline constexpr uint32_t kFast4kBytes = 4096u;
inline constexpr uint32_t kFast4kMask = kFast4kBytes - 1u;
inline constexpr uint32_t kDefaultCoalesceDbMax = 4u;
inline constexpr uint32_t kMaxCoalesceDbMax = 8u;

enum class CacheSyncOp : uint8_t { Clean = 0u, CleanInvalidate = 1u, Invalidate = 2u };

/* Two-phase sleep-safe reset gate.
 *   epoch even => normal I/O active; epoch odd => controller reset quiesce in progress.
 * Reset recovery sets quiescing=1 and increments epoch (to odd), then briefly acquires/releases each
 * IoQueue spinlock to mark q.active=false so no submitter/reaper touches hardware rings while the
 * reset thread sleeps in enable_controller_and_create_ioq() / stop_controller_dma(). In Phase 2 it
 * briefly re-acquires each queue spinlock to abort issued slots / re-activate queues, then sets
 * quiescing=0 and increments epoch (to even). */
struct ResetGate {
    uint32_t epoch = 0u;
    uint32_t quiescing = 0u;

    void begin_quiesce() noexcept {
        __atomic_store_n(&quiescing, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&epoch, 1u, __ATOMIC_ACQ_REL);
    }

    void end_quiesce() noexcept {
        __atomic_add_fetch(&epoch, 1u, __ATOMIC_ACQ_REL);
        __atomic_store_n(&quiescing, 0u, __ATOMIC_RELEASE);
    }

    bool is_quiescing() const noexcept { return __atomic_load_n(&quiescing, __ATOMIC_ACQUIRE) != 0u; }

    uint32_t load_epoch() const noexcept { return __atomic_load_n(&epoch, __ATOMIC_ACQUIRE); }
};

/* Lock-free 2-slot vptr cache for IOMemoryDescriptor subclasses known to support getPhysicalSegment
 * (IOGeneralMemoryDescriptor and IOSubMemoryDescriptor). Pointer-sized atomic CAS; zero static .bss
 * when embedded in heap-allocated NvmeDriver. */
struct alignas(64) VptrCache {
    uintptr_t slot0 = 0u;
    uintptr_t slot1 = 0u;

    bool matches(uintptr_t vptr) const noexcept {
        if (vptr == 0u) return false;
        const uintptr_t s0 = __atomic_load_n(&slot0, __ATOMIC_RELAXED);
        if (s0 == vptr) return true;
        const uintptr_t s1 = __atomic_load_n(&slot1, __ATOMIC_RELAXED);
        return s1 == vptr;
    }

    void record(uintptr_t vptr) noexcept {
        if (vptr == 0u || matches(vptr)) return;
        uintptr_t expected = 0u;
        if (__atomic_compare_exchange_n(&slot0, &expected, vptr, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return;
        if (expected == vptr) return;
        expected = 0u;
        (void)__atomic_compare_exchange_n(&slot1, &expected, vptr, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
};

/* True iff the transfer is a single 4 KiB page-aligned contiguous buffer (100% of 4K random I/Os).
 * Because ARM64 macOS host pages are 16 KiB (4 * 4 KiB), a 4 KiB-aligned 4 KiB buffer NEVER crosses
 * a 16 KiB host page boundary and requires exactly 1 ml_static_ptovirt() call and 1 PRP entry (prp2=0). */
inline bool is_fast_4k_aligned(uint64_t total_bytes, uint64_t pa, uint64_t seg_len) noexcept {
    return total_bytes == kFast4kBytes && seg_len >= kFast4kBytes && pa != 0ULL &&
           (pa & static_cast<uint64_t>(kFast4kMask)) == 0ULL;
}

/* Strict architectural gate for post-DMA read DC IVAC on Cortex-A76:
 *   - Explicitly opted in via malum_nvme_dc_ivac=1 (default OFF)
 *   - Zero-map linear physical aperture (EL1 RW mapping -> never takes Stage-1 permission fault)
 *   - 64-byte aligned PA and 64-byte multiple length (no sub-cacheline neighbor data)
 *   - Post-DMA read only (pre-DMA DC CIVAC already flushed dirty lines; any lines brought in during
 *     DMA by Cortex-A76 speculative prefetch are clean). */
inline bool can_use_post_read_dc_ivac(bool ivac_enabled, bool used_zeromap, uint64_t fast_pa,
                                      uint64_t bytes) noexcept {
    return ivac_enabled && used_zeromap && fast_pa != 0ULL && bytes > 0ULL &&
           ((fast_pa | bytes) & 63ULL) == 0ULL;
}

/* Strict architectural gate for pre-DMA read DC IVAC on Cortex-A76:
 *   - Explicitly opted in via malum_nvme_dc_ivac_pre=1 (default OFF)
 *   - Zero-map linear physical aperture (EL1 RW mapping -> never takes Stage-1 permission fault)
 *   - Strictly 64-byte aligned PA and 64-byte multiple length so DC IVAC NEVER discards
 *     unrelated dirty neighbor data sharing a leading or trailing 64-byte cache line. */
inline bool can_use_pre_read_dc_ivac(bool ivac_pre_enabled, bool used_zeromap, uint64_t pa,
                                     uint64_t bytes) noexcept {
    return ivac_pre_enabled && used_zeromap && pa != 0ULL && bytes > 0ULL && ((pa | bytes) & 63ULL) == 0ULL;
}

/* 4x-unrolled 64-cacheline (4 KiB) ARM64 data cache maintenance without trailing barrier.
 * Caller MUST guarantee kva is 64-byte aligned (guaranteed for 4 KiB-aligned buffers) and issue
 * the appropriate dsb sy after the call (or once per completion batch). */
inline void dcache_4k_aligned_unrolled(uintptr_t kva, CacheSyncOp op) noexcept {
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST) /* dc ivac needs EL1 */
    uintptr_t p = kva;
    const uintptr_t end = kva + kFast4kBytes;
    if (op == CacheSyncOp::Clean) {
        for (; p < end; p += 256u) {
            __asm__ volatile("dc cvac, %0\n\t"
                             "dc cvac, %1\n\t"
                             "dc cvac, %2\n\t"
                             "dc cvac, %3"
                             :
                             : "r"(p), "r"(p + 64u), "r"(p + 128u), "r"(p + 192u)
                             : "memory");
        }
    } else if (op == CacheSyncOp::Invalidate) {
        for (; p < end; p += 256u) {
            __asm__ volatile("dc ivac, %0\n\t"
                             "dc ivac, %1\n\t"
                             "dc ivac, %2\n\t"
                             "dc ivac, %3"
                             :
                             : "r"(p), "r"(p + 64u), "r"(p + 128u), "r"(p + 192u)
                             : "memory");
        }
    } else {
        for (; p < end; p += 256u) {
            __asm__ volatile("dc civac, %0\n\t"
                             "dc civac, %1\n\t"
                             "dc civac, %2\n\t"
                             "dc civac, %3"
                             :
                             : "r"(p), "r"(p + 64u), "r"(p + 128u), "r"(p + 192u)
                             : "memory");
        }
    }
#else
    (void)kva;
    (void)op;
#endif
}

/* Direct 8x64-bit QWORD writer for a 64-byte NVMe Read/Write SQE into write-combined SQ DMA memory.
 * Eliminates stack NvmeSqe zero-init, by-value 64-byte parameter copy, and byte-wise mem_copy.
 * Little-endian layout matches NVMe 2.0 Base Specification Figure 92 / Read-Write command:
 *   qw0: [7:0] opc | [15:8] flags=0 | [31:16] cid | [63:32] nsid=1
 *   qw1: rsvd2 = 0
 *   qw2: mptr = 0
 *   qw3: prp1
 *   qw4: prp2 (0 for single 4 KiB page)
 *   qw5: [31:0] cdw10 (slba_lo) | [63:32] cdw11 (slba_hi) == block
 *   qw6: [31:0] cdw12 ((nblocks - 1) | fua_bit) | [63:32] cdw13=0
 *   qw7: [31:0] cdw14=0 | [63:32] cdw15=0 */
inline void write_rw_sqe_qwords(volatile void *dst, uint8_t opc, uint16_t cid, uint64_t prp1, uint64_t prp2,
                                uint64_t block, uint32_t nblocks_minus_1, uint32_t fua_bit) noexcept {
    auto *q = reinterpret_cast<volatile uint64_t *>(dst);
    const uint64_t qw0 = static_cast<uint64_t>(opc) | (static_cast<uint64_t>(cid) << 16) | (1ULL << 32);
    const uint64_t qw6 = static_cast<uint64_t>(nblocks_minus_1 | fua_bit);
    q[0] = qw0;
    q[1] = 0ULL;
    q[2] = 0ULL;
    q[3] = prp1;
    q[4] = prp2;
    q[5] = block;
    q[6] = qw6;
    q[7] = 0ULL;
}

/* Adaptive submit-side SQ doorbell coalescing predicate (zero QD1/QD2 penalty).
 * Defers the BAR0 MMIO SQ doorbell ONLY when:
 *   1. coalescing is enabled (coalesce_max > 1), AND
 *   2. in_flight > 2 (QD1/QD2 NEVER defer — 0 us latency impact on quiet/low-QD workloads), AND
 *   3. (sq_unrung + 1) < coalesce_max (bounded batch size, default 4), AND
 *   4. pending_submitters > 0 (another thread is ALREADY queued right outside q.lock to submit).
 * Liveness invariant: every thread that incremented pending_submitters MUST flush any remaining
 * sq_unrung > 0 under q.lock if it does not itself issue & defer. */
inline bool should_defer_sq_doorbell(uint32_t coalesce_max, uint32_t in_flight, uint32_t sq_unrung,
                                     uint32_t pending_submitters) noexcept {
    return coalesce_max > 1u && in_flight > 2u && (sq_unrung + 1u) < coalesce_max && pending_submitters > 0u;
}

} // namespace malum::nvme::w2
