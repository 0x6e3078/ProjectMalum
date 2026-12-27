// SPDX-License-Identifier: MIT
#pragma once
/* Bounded, opt-in predictive adaptive spin and early-yield policy for low-QD small NVMe reads.
 *
 * Explicit OFF by default (malum_nvme_lowqd_spin_us=0): returns kBaseSpinUs (20 us), preserving
 * proven Boot2 behavior identically.
 *
 * Opt-in modes:
 *   - 1..20 (e.g. 1): pure early-yield mode — eligible low-QD small reads skip Boot2's 20 us
 *     spin and sleep immediately on MSI-X IRQ (0 us spin) to cut CPU cost with zero latency loss.
 *   - 21..120 (e.g. 110, hard-capped at 120 us): predictive adaptive spin with:
 *       1. Jacobson EWMA + jitter dynamic spin cap (ewma + 2*dev + slack), clamped to [25, cap].
 *       2. Preemption/contention detection (non-sleeping wait exceeding used_spin + 40 us).
 *       3. Predictive admission + exponential backoff (16..128 ops) that yields at 0 us spin during
 *          cooldown or sustained slow regimes (e.g. HMB misses, HoL behind large writes) while
 *          continuing to track real completion times via IRQ wakeup so fast regimes resume cleanly.
 *
 * Zero kernel dependencies so the policy is deterministically host-tested.
 */

#include <stdint.h>

namespace malum::nvme::lowqd {

inline constexpr uint32_t kBaseSpinUs = 20u;
inline constexpr uint32_t kEarlyYieldSpinUs = 0u;
inline constexpr uint32_t kMinAdaptiveSpinUs = 25u;
inline constexpr uint32_t kMaxSpinUs = 120u;
inline constexpr uint64_t kMaxReadBytes = 16384ULL;
inline constexpr uint32_t kMaxInFlight = 2u;
inline constexpr uint32_t kWarmupSamples = 4u;
inline constexpr uint32_t kBudgetSlackUs = 16u;
inline constexpr uint32_t kPreemptMarginUs = 40u;
inline constexpr uint32_t kSevereMissMarginUs = 100u;
inline constexpr uint32_t kMissBackoffThreshold = 2u;
inline constexpr uint32_t kMinCooldownOps = 16u;
inline constexpr uint32_t kMaxCooldownOps = 128u;
inline constexpr uint32_t kMaxSampleUs = 500u;

struct AdaptiveSpin {
    uint32_t target_us;
    uint32_t consec_misses;
    uint32_t cooldown;
    uint32_t backoff_ops;
    uint32_t sample_count;
    uint32_t ewma_us;
    uint32_t dev_us;
    uint64_t hits;
    uint64_t misses;
    uint64_t backoffs;
    uint64_t early_yields;
    uint64_t preempts;

    void configure(uint32_t boot_arg_us) noexcept {
        if (boot_arg_us == 0u) {
            target_us = 0u;
        } else if (boot_arg_us <= kBaseSpinUs) {
            target_us = 1u; /* pure early-yield mode (0 us spin on eligible low-QD reads) */
        } else {
            target_us = boot_arg_us > kMaxSpinUs ? kMaxSpinUs : boot_arg_us;
        }
        reset_runtime();
        __atomic_store_n(&hits, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&misses, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&backoffs, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&early_yields, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&preempts, 0ULL, __ATOMIC_RELAXED);
    }

    /* Clears volatile predictor state on controller reset while preserving target_us and stats. */
    void reset_runtime() noexcept {
        __atomic_store_n(&consec_misses, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cooldown, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&backoff_ops, kMinCooldownOps, __ATOMIC_RELAXED);
        __atomic_store_n(&sample_count, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&ewma_us, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&dev_us, 0u, __ATOMIC_RELAXED);
    }

    uint32_t configured_us() const noexcept { return target_us; }
    bool is_early_yield_only() const noexcept { return target_us > 0u && target_us <= kBaseSpinUs; }

    /* True when this I/O qualifies for opt-in low-QD policy (called with driver lock held). */
    bool eligible(bool is_read, uint64_t bytes, uint32_t in_flight, uint32_t pollers,
                  uint32_t free_waiters) const noexcept {
        if (target_us == 0u) return false;
        if (!is_read || bytes == 0ULL || bytes > kMaxReadBytes) return false;
        if (in_flight == 0u || in_flight > kMaxInFlight || pollers > 1u || free_waiters > 0u) return false;
        return true;
    }

    /* Returns spin budget (in us) for an already-verified eligible I/O. Called under driver lock. */
    uint32_t spin_budget_us_eligible() noexcept {
        if (target_us == 0u) return kBaseSpinUs;
        if (target_us <= kBaseSpinUs) {
            __atomic_add_fetch(&early_yields, 1ULL, __ATOMIC_RELAXED);
            return kEarlyYieldSpinUs;
        }
        const uint32_t cd = __atomic_load_n(&cooldown, __ATOMIC_RELAXED);
        if (cd > 0u) {
            __atomic_store_n(&cooldown, cd - 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&early_yields, 1ULL, __ATOMIC_RELAXED);
            return kEarlyYieldSpinUs;
        }
        const uint32_t samples = __atomic_load_n(&sample_count, __ATOMIC_RELAXED);
        if (samples < kWarmupSamples) return target_us;
        const uint32_t avg = __atomic_load_n(&ewma_us, __ATOMIC_RELAXED);
        if (avg > target_us) {
            /* Predictive admission denial: observed latency exceeds cap; yield at 0 us spin. */
            enter_backoff_relaxed();
            __atomic_add_fetch(&early_yields, 1ULL, __ATOMIC_RELAXED);
            return kEarlyYieldSpinUs;
        }
        const uint32_t dev = __atomic_load_n(&dev_us, __ATOMIC_RELAXED);
        uint32_t budget = avg + (dev << 1u) + kBudgetSlackUs;
        if (budget < kMinAdaptiveSpinUs) budget = kMinAdaptiveSpinUs;
        if (budget > target_us) budget = target_us;
        return budget;
    }

    /* Convenience wrapper combining eligibility and budget selection. */
    uint32_t spin_budget_us(bool is_read, uint64_t bytes, uint32_t in_flight, uint32_t pollers,
                            uint32_t free_waiters) noexcept {
        if (!eligible(is_read, bytes, in_flight, pollers, free_waiters)) return kBaseSpinUs;
        return spin_budget_us_eligible();
    }

    /* Updates EWMA, jitter, preemption detector, and exponential backoff after an eligible wait. */
    void record_outcome(uint32_t used_spin_us, bool slept, uint64_t elapsed_us) noexcept {
        if (target_us <= kBaseSpinUs) return;
        update_ewma_relaxed(elapsed_us);
        if (used_spin_us <= kBaseSpinUs) return; /* 0 us early-yield observation only updates EWMA */

        if (!slept) {
            if (elapsed_us > static_cast<uint64_t>(used_spin_us) + kPreemptMarginUs) {
                /* Thread was preempted mid-spin under CPU contention: shed spinning immediately. */
                __atomic_add_fetch(&preempts, 1ULL, __ATOMIC_RELAXED);
                enter_backoff_relaxed();
                return;
            }
            __atomic_store_n(&consec_misses, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&backoff_ops, kMinCooldownOps, __ATOMIC_RELAXED);
            __atomic_add_fetch(&hits, 1ULL, __ATOMIC_RELAXED);
            return;
        }

        __atomic_add_fetch(&misses, 1ULL, __ATOMIC_RELAXED);
        if (elapsed_us > static_cast<uint64_t>(target_us) + kSevereMissMarginUs) {
            /* Severe tail / HoL miss: back off immediately instead of burning a second spin. */
            enter_backoff_relaxed();
            return;
        }
        const uint32_t m = __atomic_add_fetch(&consec_misses, 1u, __ATOMIC_RELAXED);
        if (m >= kMissBackoffThreshold) enter_backoff_relaxed();
    }

  private:
    void enter_backoff_relaxed() noexcept {
        __atomic_store_n(&consec_misses, 0u, __ATOMIC_RELAXED);
        const uint32_t cur = __atomic_load_n(&backoff_ops, __ATOMIC_RELAXED);
        const uint32_t dur = cur < kMinCooldownOps ? kMinCooldownOps : cur;
        __atomic_store_n(&cooldown, dur, __ATOMIC_RELAXED);
        const uint32_t next = (dur >= kMaxCooldownOps) ? kMaxCooldownOps : (dur << 1u);
        __atomic_store_n(&backoff_ops, next, __ATOMIC_RELAXED);
        __atomic_add_fetch(&backoffs, 1ULL, __ATOMIC_RELAXED);
    }

    void update_ewma_relaxed(uint64_t elapsed_us) noexcept {
        const uint32_t s = elapsed_us > kMaxSampleUs ? kMaxSampleUs : static_cast<uint32_t>(elapsed_us);
        const uint32_t n = __atomic_load_n(&sample_count, __ATOMIC_RELAXED);
        if (n == 0u) {
            __atomic_store_n(&ewma_us, s, __ATOMIC_RELAXED);
            __atomic_store_n(&dev_us, 8u, __ATOMIC_RELAXED);
            __atomic_store_n(&sample_count, 1u, __ATOMIC_RELAXED);
            return;
        }
        const uint32_t avg = __atomic_load_n(&ewma_us, __ATOMIC_RELAXED);
        const uint32_t dev = __atomic_load_n(&dev_us, __ATOMIC_RELAXED);
        const uint32_t diff = s >= avg ? (s - avg) : (avg - s);
        const uint32_t new_avg = (avg * 3u + s + 2u) >> 2u;
        const uint32_t new_dev = (dev * 3u + diff + 2u) >> 2u;
        __atomic_store_n(&ewma_us, new_avg, __ATOMIC_RELAXED);
        __atomic_store_n(&dev_us, new_dev, __ATOMIC_RELAXED);
        if (n < kWarmupSamples) __atomic_store_n(&sample_count, n + 1u, __ATOMIC_RELAXED);
    }
};

} // namespace malum::nvme::lowqd
