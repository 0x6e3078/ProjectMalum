#pragma once
/* Freestanding VideoCore mailbox transaction protocol, thermal watchdog sanity/fail-safe
 * state machine, and low-priority telemetry poller schedule (no kernel dependencies).
 * Shared between vc_mailbox.cpp and host unit tests (tests/test_mbox_thermal.py). */

#include <stdint.h>

#include "clock_policy.hpp"

namespace malum::mbox::proto {

inline constexpr uint32_t kMboxRegRead = 0x00u;
inline constexpr uint32_t kMboxRegStatus = 0x18u;
inline constexpr uint32_t kMboxRegWrite = 0x20u;
inline constexpr uint32_t kMboxFull = 0x80000000u;
inline constexpr uint32_t kMboxEmpty = 0x40000000u;
inline constexpr uint32_t kPropChannel = 8u;

inline constexpr uint32_t kMinWords = 4u;
inline constexpr uint32_t kMaxWords = 272u; /* 1088 B <= kSlotBytes */
inline constexpr uint32_t kSlotBytes = 0x800u;
inline constexpr uint32_t kSlotCount = 2u; /* 2 x 2 KiB slots in the 4 KiB DMA arena */
inline constexpr uint32_t kMaxDrainReads = 64u;

inline constexpr uint64_t kTxReadyTimeoutUs = 200000ull; /* 200 ms */
inline constexpr uint64_t kDefaultTimeoutUs = 500000ull; /* 500 ms */
inline constexpr uint64_t kGencmdTimeoutUs = 2000000ull; /* 2000 ms for slow firmware gencmd */

struct SlotRing {
    uint32_t next_slot = 0u;

    constexpr uint32_t alloc_offset() noexcept {
        const uint32_t slot = next_slot % kSlotCount;
        ++next_slot;
        return slot * kSlotBytes;
    }

    static constexpr uint32_t encode_msg(uint64_t dma_phys, uint32_t slot_offset) noexcept {
        return (static_cast<uint32_t>(dma_phys + slot_offset) & ~0xfu) | kPropChannel;
    }
};

struct TransactionStats {
    uint32_t drained = 0u;
    uint32_t discarded = 0u;
    bool tx_timeout = false;
    bool rx_timeout = false;
    bool header_mismatch = false;
};

/* Execute a single VideoCore Property Mailbox transaction:
 *  1. Drain any stale RX FIFO entries left behind by an earlier timed-out call.
 *  2. Stage the request in the next alternating 2 KiB DMA slot so a late firmware reply
 *     for a previous call carries a different bus address and cannot clobber this buffer.
 *  3. Wait for TX FIFO space, send (slot_phys | kPropChannel), and wait up to timeout_us
 *     for a reply whose channel AND buffer address match the sent word verbatim.
 *  4. Discard any mismatched channel or stale-address replies while waiting. */
template <typename Ops>
bool transact(Ops &ops, SlotRing &ring, uint64_t dma_phys, uint32_t *words, uint32_t count,
              uint64_t timeout_us = kDefaultTimeoutUs, TransactionStats *stats = nullptr) noexcept {
    TransactionStats local{};
    if (!words || count < kMinWords || count > kMaxWords) {
        if (stats) *stats = local;
        return false;
    }

    const uint32_t total_bytes = count * 4u;
    const uint32_t req_tag = words[2];

    /* Drain stale RX FIFO entries before writing a new request. */
    while (local.drained < kMaxDrainReads && (ops.rd_reg(kMboxRegStatus) & kMboxEmpty) == 0u) {
        (void)ops.rd_reg(kMboxRegRead);
        ++local.drained;
    }

    const uint32_t slot_offset = ring.alloc_offset();
    volatile uint32_t *dst = ops.dma_slot(slot_offset);
    for (uint32_t i = 0; i < count; ++i)
        dst[i] = words[i];
    ops.barrier();

    bool tx_ready = false;
    const uint64_t tx_start = ops.now_us();
    for (;;) {
        if ((ops.rd_reg(kMboxRegStatus) & kMboxFull) == 0u) {
            tx_ready = true;
            break;
        }
        if ((ops.now_us() - tx_start) >= kTxReadyTimeoutUs) break;
        ops.pause();
    }
    if (!tx_ready) {
        local.tx_timeout = true;
        if (stats) *stats = local;
        return false;
    }

    const uint32_t msg = SlotRing::encode_msg(dma_phys, slot_offset);
    ops.wr_reg(kMboxRegWrite, msg);

    bool got_reply = false;
    const uint64_t rx_start = ops.now_us();
    for (;;) {
        if ((ops.rd_reg(kMboxRegStatus) & kMboxEmpty) == 0u) {
            const uint32_t resp = ops.rd_reg(kMboxRegRead);
            if (resp == msg) {
                got_reply = true;
                break;
            }
            /* Wrong channel or stale reply from an earlier timed-out call: discard. */
            ++local.discarded;
            continue;
        }
        if ((ops.now_us() - rx_start) >= timeout_us) break;
        ops.pause();
    }
    ops.barrier();

    if (!got_reply) {
        local.rx_timeout = true;
        if (stats) *stats = local;
        return false;
    }

    for (uint32_t i = 0; i < count; ++i)
        words[i] = dst[i];
    const bool ok = (words[0] == total_bytes) && (words[1] == 0x80000000u) && (words[2] == req_tag);
    if (!ok) local.header_mismatch = true;
    if (stats) *stats = local;
    return ok;
}

} // namespace malum::mbox::proto

namespace malum::mbox::thermal {

inline constexpr int32_t kMinPlausibleMilliC = -40000; /* -40.0 C */
inline constexpr int32_t kMaxPlausibleMilliC = 150000; /* +150.0 C */
inline constexpr uint32_t kDefaultFailSafeThreshold = 5u;

constexpr bool is_plausible_temp_millic(uint32_t raw_millic) noexcept {
    if (raw_millic == 0xffffffffu) return false;
    const int32_t signed_mc = static_cast<int32_t>(raw_millic);
    return signed_mc >= kMinPlausibleMilliC && signed_mc <= kMaxPlausibleMilliC;
}

struct WatchdogStep {
    bool temp_valid;        /* true iff read_ok && is_plausible_temp_millic(raw_millic) */
    bool implausible;       /* true iff read_ok && !is_plausible_temp_millic(raw_millic) */
    int32_t temp_millic;    /* signed millicelsius when temp_valid, else 0 */
    uint32_t temp_millic_u; /* non-negative millicelsius for fan/status when temp_valid, else 0 */
    bool thermal_hot;       /* real >= 82 C / <= 72 C thermal hysteresis state */
    bool fail_safe;         /* true iff consecutive_failures >= fail_safe_threshold */
    bool throttled;         /* effective throttle: thermal_hot || fail_safe */
    bool changed;           /* true iff throttled != previous throttled */
    uint32_t consecutive_failures;
};

/* Thermal watchdog sanity & fail-safe state machine:
 *  - Rejects implausible temperatures (> 150 C, < -40 C, or 0xffffffff) and failed reads
 *    so a single corrupt or stale reading NEVER trips the 82 C thermal throttle.
 *  - Fails safe (throttles to safe clocks) after fail_safe_threshold consecutive failures.
 *  - Recovers cleanly as soon as a valid plausible temperature reading succeeds again,
 *    preserving real >= 82 C / <= 72 C hysteresis if it was already hot beforehand. */
struct ThermalWatchdog {
    uint32_t fail_safe_threshold = kDefaultFailSafeThreshold;
    uint32_t consecutive_failures = 0u;
    bool thermal_hot = false;
    bool fail_safe = false;

    constexpr bool throttled() const noexcept { return thermal_hot || fail_safe; }

    constexpr WatchdogStep step(bool read_ok, uint32_t raw_millic) noexcept {
        const bool prev_throttled = throttled();
        const bool plausible = read_ok && is_plausible_temp_millic(raw_millic);
        const bool implausible = read_ok && !plausible;

        if (!plausible) {
            if (consecutive_failures < fail_safe_threshold) ++consecutive_failures;
            if (fail_safe_threshold != 0u && consecutive_failures >= fail_safe_threshold) fail_safe = true;
            const bool now_throttled = throttled();
            return {false,
                    implausible,
                    0,
                    0u,
                    thermal_hot,
                    fail_safe,
                    now_throttled,
                    now_throttled != prev_throttled,
                    consecutive_failures};
        }

        const int32_t signed_mc = static_cast<int32_t>(raw_millic);
        const uint32_t clamped_u = signed_mc > 0 ? static_cast<uint32_t>(signed_mc) : 0u;
        consecutive_failures = 0u;
        fail_safe = false;
        thermal_hot = clock_policy::Policy::throttled(thermal_hot, clamped_u);
        const bool now_throttled = throttled();
        return {true,
                false,
                signed_mc,
                clamped_u,
                thermal_hot,
                fail_safe,
                now_throttled,
                now_throttled != prev_throttled,
                consecutive_failures};
    }
};

} // namespace malum::mbox::thermal

namespace malum::mbox::poller {

inline constexpr uint32_t kPollerTickMs = 1000u;

struct PollerActions {
    bool poll_nvme_smart;
    bool poll_pmic_adc;
    bool retry_pmic_publish;
};

/* Schedule for the low-priority telemetry poller thread (NVMe SMART + PMIC ADC gencmd),
 * decoupled from thermal_watchdog_thread so 82 C thermal protection never blocks on slow I/O. */
struct TelemetryPoller {
    uint32_t pmic_period_s = 0u;
    uint32_t pmic_countdown = 1u;
    bool pmic_have_buf = false;
    bool pmic_published = false;

    constexpr void reset(uint32_t period_s) noexcept {
        pmic_period_s = period_s;
        pmic_countdown = 1u;
        pmic_have_buf = false;
        pmic_published = false;
    }

    constexpr PollerActions tick() noexcept {
        PollerActions act{true, false, false};
        if (pmic_period_s != 0u) {
            if (--pmic_countdown == 0u) {
                pmic_countdown = pmic_period_s;
                act.poll_pmic_adc = true;
            } else if (pmic_have_buf && !pmic_published) {
                act.retry_pmic_publish = true;
            }
        }
        return act;
    }

    constexpr void on_pmic_result(bool read_ok, bool published) noexcept {
        pmic_have_buf = read_ok;
        pmic_published = published;
    }

    constexpr void on_pmic_publish_retry(bool published) noexcept { pmic_published = published; }
};

} // namespace malum::mbox::poller
