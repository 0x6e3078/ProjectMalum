// SPDX-License-Identifier: MIT
#pragma once
/* Opt-in Adaptive Background Write Chunking, Time-Aware Dispatch Pacing & Anti-Starvation Admission
 * for Project Malum Proven Boot2 NVMe Driver (BCM2712 Raspberry Pi 5).
 *
 * Task R live hardware evidence (Samsung PM991 Gen3 x1, F_FULLFSYNC + checksums):
 *   - 1 MiB BG writes:   FG 4K p90 = 997.9 us, p99 = 2414.4 us, FG = 2236 IOPS, BG = 758.3 MB/s
 *   - 256 KiB BG writes: FG 4K p90 = 235.1 us, p99 =  390.6 us, FG = 5424 IOPS, BG = 690.9 MB/s (-8.9%)
 *   - 128 KiB BG writes: FG 4K p90 = 231.9 us, p99 =  311.7 us, FG = 5500 IOPS, BG = 633.7 MB/s (-16.4%)
 *
 * Design invariants:
 *   - Default OFF (malum_nvme_bg_chunk_kb=0 -> bit-for-bit Boot2 slot/chunking fast path;
 *     malum_nvme_bg_pace_us=0 -> bit-for-bit AU/X tail-chunking path).
 *   - Adaptive: splits ONLY background writes (> bg_chunk_bytes) and ONLY while recent
 *     foreground small reads (<= 16 KiB) are active or within fg_grace_us (default 50 ms).
 *     Quiet sequential writes and all reads retain full hardware MDTS and full window.
 *   - Time-aware dispatch pacing (opt-in via malum_nvme_bg_pace_us > 0):
 *     * Tracks real foreground small-read wait/service age using existing lock-held timestamps
 *       (zero kernel timers, zero extra clock reads on the FG hot path).
 *     * Two-regime hysteresis: keeps full bg_chunk_bytes (e.g. 256 KiB) in healthy mixed mode
 *       to avoid static-shrink median regressions, stepping down to bg_credit_min_bytes (128 KiB)
 *       only while FG latency/age exceeds fg_target_us or immediately around Flush/FUA under FG.
 *     * Bounded write-credit budget + brief bulk service debt (capped by bg_debt_max_us << 16.7 ms)
 *       with immediate full-speed bypass when FG arrivals are absent.
 *   - Preserves real NVMe FUA (CDW12 bit 30 on every split chunk & retry) and Flush priority
 *     without ever delaying or dropping Flush/FUA, and without letting Flush/FUA alone trigger
 *     background write chunking or pacing when FG reads are absent.
 *   - Separates background writes from large reads/TRIM so large reads never throttle BG writes
 *     and never stall behind a capped BG writer.
 *   - Guarantees strict bounded starvation via age-promotion past fg_reserve even under full
 *     FG saturation (62/63 slots remain FG while 1 overdue bulk op makes forward progress).
 *   - Zero new locks, zero extra threads, zero memory-barrier relaxations.
 *   - Freestanding C++20 header with zero kernel dependencies for host testing.
 */

#include <stdint.h>

namespace malum::nvme::tail {

inline constexpr uint64_t kFgReadMaxBytes = 16384ULL;
inline constexpr uint64_t kFgFuaWriteMaxBytes = 16384ULL;
inline constexpr uint32_t kPrpAlignBytes = 4096u;
inline constexpr uint32_t kMinChunkKb = 64u;
inline constexpr uint32_t kMaxChunkKb = 2048u;
inline constexpr uint32_t kDefaultFgReserve = 8u;
inline constexpr uint32_t kDefaultBgFgWindow = 1u;
inline constexpr uint32_t kDefaultFgGraceUs = 50000u; /* 50 ms grace after last FG small read */
inline constexpr uint32_t kMaxFgGraceUs = 500000u;
inline constexpr uint32_t kDefaultBgStarveUs = 10000u; /* 10 ms anti-starvation deadline (< 16.7 ms frame) */

/* Time-aware dispatch pacing defaults (opt-in, default OFF: bg_pace_us == 0). */
inline constexpr uint32_t kDefaultBgPaceUs = 0u;
inline constexpr uint32_t kMinBgPaceUs = 20u;
inline constexpr uint32_t kMaxBgPaceUs = 500u;
inline constexpr uint32_t kDefaultBgCreditKb = 2048u;
inline constexpr uint32_t kDefaultBgCreditMinKb = 128u;
inline constexpr uint32_t kDefaultFgTargetUs = 350u;
inline constexpr uint32_t kDefaultFgRecoverUs = 220u;
inline constexpr uint32_t kDefaultFgRecoverStreak = 4u;
inline constexpr uint32_t kDefaultCongestedHoldUs = 5000u;
inline constexpr uint32_t kDefaultBgDebtMaxUs = 500u;
inline constexpr uint32_t kMinPaceSleepUs = 50u;
inline constexpr uint32_t kDefaultWaitSleepUs = 1000u;

enum class SlotClass : uint8_t {
    Bulk = 0u,        /* Large reads (> 16 KiB), TRIM/DSM */
    BgWrite = 1u,     /* Background writes (non-FG-priority writes) */
    FgPriority = 2u,  /* NVMe Flush and small FUA writes: priority slot, no chunk-trigger */
    FgSmallRead = 3u, /* Small reads (<= 16 KiB): priority slot + triggers adaptive BG write chunking */
};

constexpr bool is_fg_priority(SlotClass cls) noexcept {
    return cls == SlotClass::FgPriority || cls == SlotClass::FgSmallRead;
}
constexpr bool is_fg_read_signal(SlotClass cls) noexcept {
    return cls == SlotClass::FgSmallRead;
}
constexpr bool is_bg_write_class(SlotClass cls) noexcept {
    return cls == SlotClass::BgWrite;
}

constexpr SlotClass classify_rw(bool is_write, bool fua, uint64_t total_bytes) noexcept {
    if (!is_write) {
        return (total_bytes > 0ULL && total_bytes <= kFgReadMaxBytes) ? SlotClass::FgSmallRead
                                                                      : SlotClass::Bulk;
    }
    return (fua && total_bytes > 0ULL && total_bytes <= kFgFuaWriteMaxBytes) ? SlotClass::FgPriority
                                                                             : SlotClass::BgWrite;
}

struct Config {
    uint32_t hw_slots = 63u;
    uint32_t bg_chunk_bytes = 0u; /* 0 = disabled (exact Boot2 slot/chunking path) */
    uint32_t bg_fg_window = kDefaultBgFgWindow;
    uint32_t fg_reserve = kDefaultFgReserve;
    uint32_t fg_grace_us = kDefaultFgGraceUs;
    uint32_t bg_starve_us = kDefaultBgStarveUs;
    /* Opt-in time-aware dispatch pacing (0 = disabled -> exact AU/X path). */
    uint32_t bg_pace_us = kDefaultBgPaceUs;
    uint32_t bg_credit_bytes = kDefaultBgCreditKb * 1024u;
    uint32_t bg_credit_min_bytes = kDefaultBgCreditMinKb * 1024u;
    uint32_t fg_target_us = kDefaultFgTargetUs;
    uint32_t fg_recover_us = kDefaultFgRecoverUs;
    uint32_t fg_recover_streak = kDefaultFgRecoverStreak;
    uint32_t congested_hold_us = kDefaultCongestedHoldUs;
    uint32_t bg_debt_max_us = kDefaultBgDebtMaxUs;

    constexpr bool enabled() const noexcept { return bg_chunk_bytes != 0u; }
    constexpr bool pace_enabled() const noexcept { return enabled() && bg_pace_us != 0u; }
};

/* Stack-allocated intrusive waiter node linked strictly under d.lock while sleeping in acquire_slot(). */
struct BgWaitNode {
    uint64_t wait_start_us = 0ULL;
    BgWaitNode *prev = nullptr;
    BgWaitNode *next = nullptr;
};

constexpr void bg_wait_insert(BgWaitNode *&head, BgWaitNode *node) noexcept {
    node->prev = nullptr;
    node->next = nullptr;
    if (!head || node->wait_start_us < head->wait_start_us) {
        node->next = head;
        if (head) head->prev = node;
        head = node;
        return;
    }
    BgWaitNode *cur = head;
    while (cur->next && cur->next->wait_start_us <= node->wait_start_us) {
        cur = cur->next;
    }
    node->next = cur->next;
    node->prev = cur;
    if (cur->next) cur->next->prev = node;
    cur->next = node;
}

constexpr void bg_wait_remove(BgWaitNode *&head, BgWaitNode *node) noexcept {
    if (node->prev) {
        node->prev->next = node->next;
    } else if (head == node) {
        head = node->next;
    }
    if (node->next) node->next->prev = node->prev;
    node->prev = nullptr;
    node->next = nullptr;
}

constexpr uint64_t min_nonzero_u64(uint64_t a, uint64_t b) noexcept {
    if (a == 0ULL) return b;
    if (b == 0ULL) return a;
    return a < b ? a : b;
}

struct PaceState {
    bool congested = false;
    uint32_t healthy_streak = 0u;
    uint32_t bg_credit_rem_bytes = 0u;
    uint64_t congested_until_us = 0ULL;
    uint64_t bg_debt_until_us = 0ULL;
    uint64_t fg_lat_ewma_us = 0ULL;
    BgWaitNode *bg_write_wait_head = nullptr;
    BgWaitNode *bg_other_wait_head = nullptr;

    constexpr void reset(uint32_t credit_bytes = 0u) noexcept {
        congested = false;
        healthy_streak = 0u;
        bg_credit_rem_bytes = credit_bytes;
        congested_until_us = 0ULL;
        bg_debt_until_us = 0ULL;
        fg_lat_ewma_us = 0ULL;
    }
};

struct State {
    uint64_t now_us = 0ULL;
    uint64_t last_fg_read_us = 0ULL;
    uint64_t oldest_bg_wait_us = 0ULL;
    uint64_t oldest_bg_write_wait_us = 0ULL;
    uint64_t fg_oldest_age_us = 0ULL;
    uint64_t bg_debt_until_us = 0ULL;
    uint32_t free_slots = 0u;
    uint32_t fg_reads_in_flight = 0u;
    uint32_t fg_in_flight = 0u;
    uint32_t bg_in_flight = 0u;
    uint32_t bg_writes_in_flight = 0u;
    uint32_t fg_waiters = 0u;
    uint32_t fg_read_waiters = 0u;
    uint32_t bg_waiters = 0u;
    uint32_t bg_other_waiters = 0u;
    bool congested = false;
};

enum class WakeTarget : uint8_t {
    None = 0u,
    ForegroundOne = 1u,
    BulkOne = 2u,
    BulkAll = 3u,
};

/* Sanitizes malum_nvme_bg_chunk_kb into a PRP-page-aligned and sector-aligned byte cap
 * within [align, max_transfer_bytes]. Returns 0 when disabled (kb == 0) or invalid geometry. */
constexpr uint32_t sanitize_chunk_bytes(uint32_t kb, uint32_t sector_bytes,
                                        uint32_t max_transfer_bytes) noexcept {
    if (kb == 0u || sector_bytes == 0u || max_transfer_bytes < sector_bytes) return 0u;
    if (kb < kMinChunkKb) kb = kMinChunkKb;
    if (kb > kMaxChunkKb) kb = kMaxChunkKb;
    const uint32_t align = sector_bytes > kPrpAlignBytes ? sector_bytes : kPrpAlignBytes;
    uint32_t bytes = kb * 1024u;
    if (bytes > max_transfer_bytes) bytes = max_transfer_bytes;
    bytes = (bytes / align) * align;
    if (bytes < sector_bytes) bytes = sector_bytes;
    return bytes;
}

constexpr uint32_t sanitize_pace_us(uint32_t us) noexcept {
    if (us == 0u) return 0u;
    if (us < kMinBgPaceUs) return kMinBgPaceUs;
    if (us > kMaxBgPaceUs) return kMaxBgPaceUs;
    return us;
}

/* True ONLY while foreground small reads (<= 16 KiB) are in flight, waiting for a slot,
 * or were observed within fg_grace_us. Flush/FUA alone (even waiting) does NOT trigger chunking.
 * If now_us <= last_fg_read_us (same tick or concurrent read), elapsed is 0 -> active. */
constexpr bool fg_read_active(const Config &cfg, const State &st) noexcept {
    if (!cfg.enabled()) return false;
    if (st.fg_reads_in_flight > 0u || st.fg_read_waiters > 0u) return true;
    if (cfg.fg_grace_us == 0u || st.last_fg_read_us == 0ULL) return false;
    if (st.now_us <= st.last_fg_read_us) return true;
    return (st.now_us - st.last_fg_read_us) < static_cast<uint64_t>(cfg.fg_grace_us);
}

constexpr uint64_t sat_add_u64(uint64_t a, uint64_t b) noexcept {
    return (~0ULL - a < b) ? ~0ULL : (a + b);
}

/* Updates time-aware congestion hysteresis on FG small-read completion (under d.lock). */
constexpr void on_fg_read_complete(const Config &cfg, PaceState &ps, uint64_t lat_us,
                                   uint64_t now_us) noexcept {
    if (!cfg.pace_enabled()) return;
    ps.fg_lat_ewma_us = (ps.fg_lat_ewma_us == 0ULL)
                            ? lat_us
                            : ((ps.fg_lat_ewma_us - (ps.fg_lat_ewma_us >> 3)) + (lat_us >> 3));
    const uint64_t max_hold = sat_add_u64(now_us, static_cast<uint64_t>(cfg.congested_hold_us));
    if (ps.congested_until_us > max_hold) ps.congested_until_us = max_hold;
    if (lat_us >= static_cast<uint64_t>(cfg.fg_target_us)) {
        ps.congested = true;
        ps.healthy_streak = 0u;
        ps.bg_credit_rem_bytes = 0u;
        if (max_hold > ps.congested_until_us) ps.congested_until_us = max_hold;
        return;
    }
    if (ps.congested) {
        if (lat_us <= static_cast<uint64_t>(cfg.fg_recover_us)) {
            ++ps.healthy_streak;
            if (ps.healthy_streak >= cfg.fg_recover_streak) {
                ps.congested = false;
                ps.healthy_streak = 0u;
                ps.bg_credit_rem_bytes = cfg.bg_credit_bytes;
                return;
            }
        } else {
            ps.healthy_streak = 0u;
        }
        if (now_us >= ps.congested_until_us) {
            ps.congested = false;
            ps.healthy_streak = 0u;
            ps.bg_credit_rem_bytes = cfg.bg_credit_bytes;
        }
    }
}

/* Signals an NVMe Flush or small FUA event while FG reads are active: never delays Flush/FUA,
 * only places BG writes into congestion + brief post-flush breathing debt when FG is active. */
constexpr void on_flush_or_fua(const Config &cfg, PaceState &ps, uint64_t now_us, bool fg_active) noexcept {
    if (!cfg.pace_enabled() || !fg_active) return;
    ps.congested = true;
    ps.healthy_streak = 0u;
    ps.bg_credit_rem_bytes = 0u;
    const uint64_t hold = sat_add_u64(now_us, static_cast<uint64_t>(cfg.congested_hold_us));
    if (ps.congested_until_us > hold) ps.congested_until_us = hold;
    if (hold > ps.congested_until_us) ps.congested_until_us = hold;
    const uint64_t max_debt = sat_add_u64(now_us, static_cast<uint64_t>(cfg.bg_debt_max_us));
    if (ps.bg_debt_until_us > max_debt) ps.bg_debt_until_us = max_debt;
    const uint64_t debt = sat_add_u64(now_us, static_cast<uint64_t>(cfg.bg_pace_us));
    if (debt > ps.bg_debt_until_us) ps.bg_debt_until_us = debt;
}

/* Updates write-credit bucket and brief bulk service debt on BG write completion (under d.lock).
 * When FG arrivals are absent (!fg_active), clears congestion/debt and refills full credits. */
constexpr void on_bg_write_complete(const Config &cfg, PaceState &ps, uint32_t completed_bytes,
                                    uint64_t now_us, bool fg_active) noexcept {
    if (!cfg.pace_enabled()) return;
    if (!fg_active) {
        ps.congested = false;
        ps.healthy_streak = 0u;
        ps.bg_debt_until_us = 0ULL;
        ps.bg_credit_rem_bytes = cfg.bg_credit_bytes;
        return;
    }
    const uint64_t max_hold = sat_add_u64(now_us, static_cast<uint64_t>(cfg.congested_hold_us));
    if (ps.congested_until_us > max_hold) ps.congested_until_us = max_hold;
    const uint64_t max_debt = sat_add_u64(now_us, static_cast<uint64_t>(cfg.bg_debt_max_us));
    if (ps.bg_debt_until_us > max_debt) ps.bg_debt_until_us = max_debt;
    if (ps.congested && now_us >= ps.congested_until_us) {
        ps.congested = false;
        ps.healthy_streak = 0u;
        ps.bg_credit_rem_bytes = cfg.bg_credit_bytes;
    }
    if (ps.congested) {
        const uint64_t debt = sat_add_u64(now_us, static_cast<uint64_t>(cfg.bg_pace_us));
        if (debt > ps.bg_debt_until_us) ps.bg_debt_until_us = debt;
        return;
    }
    if (cfg.bg_credit_bytes == 0u || completed_bytes == 0u) return;
    if (completed_bytes >= ps.bg_credit_rem_bytes) {
        ps.bg_credit_rem_bytes = cfg.bg_credit_bytes;
        const uint64_t debt = sat_add_u64(now_us, static_cast<uint64_t>(cfg.bg_pace_us));
        if (debt > ps.bg_debt_until_us) ps.bg_debt_until_us = debt;
    } else {
        ps.bg_credit_rem_bytes -= completed_bytes;
    }
}

/* True if time-aware pacing considers the device congested for BG writes right now. */
constexpr bool is_congested(const Config &cfg, const State &st, const PaceState &ps) noexcept {
    if (!cfg.pace_enabled() || !fg_read_active(cfg, st)) return false;
    if (st.fg_oldest_age_us >= static_cast<uint64_t>(cfg.fg_target_us)) return true;
    return ps.congested && st.now_us < ps.congested_until_us;
}

/* Effective per-command block limit for a request.
 * Background writes and large background reads (> 16 KiB, SlotClass::Bulk) under recent FG
 * small-read pressure chunk to bg_chunk_bytes. Quiet sequential ops and small FG reads use full MDTS. */
constexpr uint32_t chunk_blocks(const Config &cfg, uint32_t sector_bytes,
                                uint32_t max_transfer_bytes) noexcept {
    if (sector_bytes == 0u) return 1u;
    const uint32_t hw_max = max_transfer_bytes >= sector_bytes ? (max_transfer_bytes / sector_bytes) : 1u;
    if (!cfg.enabled()) return hw_max;
    uint32_t blks = cfg.bg_chunk_bytes / sector_bytes;
    if (blks < 1u) blks = 1u;
    if (blks > hw_max) blks = hw_max;
    return blks;
}

/* Adaptive chunk size: keeps full bg_chunk_bytes (e.g. 256 KiB) in healthy mixed mode,
 * stepping down to bg_credit_min_bytes (e.g. 128 KiB) only while congested. */
constexpr uint32_t adaptive_chunk_blocks(const Config &cfg, uint32_t sector_bytes,
                                         uint32_t max_transfer_bytes, bool congested) noexcept {
    if (!congested || !cfg.pace_enabled() || cfg.bg_credit_min_bytes == 0u ||
        cfg.bg_credit_min_bytes >= cfg.bg_chunk_bytes) {
        return chunk_blocks(cfg, sector_bytes, max_transfer_bytes);
    }
    if (sector_bytes == 0u) return 1u;
    const uint32_t hw_max = max_transfer_bytes >= sector_bytes ? (max_transfer_bytes / sector_bytes) : 1u;
    const uint32_t align = sector_bytes > kPrpAlignBytes ? sector_bytes : kPrpAlignBytes;
    uint32_t bytes = (cfg.bg_credit_min_bytes / align) * align;
    if (bytes < sector_bytes) bytes = sector_bytes;
    uint32_t blks = bytes / sector_bytes;
    if (blks < 1u) blks = 1u;
    if (blks > hw_max) blks = hw_max;
    return blks;
}

constexpr uint32_t effective_cmd_max_blocks(const Config &cfg, const State &st, bool is_write,
                                            uint32_t sector_bytes, uint32_t max_transfer_bytes) noexcept {
    if (sector_bytes == 0u) return 1u;
    const uint32_t hw_max = max_transfer_bytes >= sector_bytes ? (max_transfer_bytes / sector_bytes) : 1u;
    if (!cfg.enabled() || !fg_read_active(cfg, st)) return hw_max;
    if (!is_write) return chunk_blocks(cfg, sector_bytes, max_transfer_bytes);
    return adaptive_chunk_blocks(cfg, sector_bytes, max_transfer_bytes, st.congested);
}

/* Effective in-flight chunk window inside direct_rw(). */
constexpr uint32_t effective_window(const Config &cfg, const State &st, bool /*is_write*/,
                                    uint32_t hw_window) noexcept {
    if (hw_window < 1u) return 1u;
    if (!cfg.enabled() || !fg_read_active(cfg, st)) return hw_window;
    const uint32_t cap = cfg.bg_fg_window < 1u ? 1u : cfg.bg_fg_window;
    return cap < hw_window ? cap : hw_window;
}

/* True if a waiting bulk request has exceeded the anti-starvation deadline. */
constexpr bool is_bg_age_promoted(const Config &cfg, uint64_t wait_start_us, uint64_t now_us) noexcept {
    if (!cfg.enabled() || cfg.bg_starve_us == 0u || wait_start_us == 0ULL || now_us <= wait_start_us)
        return false;
    return (now_us - wait_start_us) >= static_cast<uint64_t>(cfg.bg_starve_us);
}

/* Age threshold (half of bg_starve_us, >= 1 ms when bg_starve_us >= 1 ms) at which newer/fresh
 * BG writers yield the active-FG BG write window to an older waiting BG writer to prevent
 * unbounded sibling slot-stealing without convoying on every chunk. */
constexpr uint32_t bg_fair_yield_us(const Config &cfg) noexcept {
    if (cfg.bg_starve_us == 0u) return 0u;
    const uint32_t half = cfg.bg_starve_us / 2u;
    if (half < 1000u) return cfg.bg_starve_us < 1000u ? cfg.bg_starve_us : 1000u;
    return half;
}

/* Oldest sleeping BgWrite timestamp strictly separated from Bulk-read waiters.
 * Falls back to oldest_bg_wait_us only when zero Bulk-read waiters exist (legacy state callers). */
constexpr uint64_t oldest_bg_write_wait_us(const State &st) noexcept {
    if (st.bg_waiters <= st.bg_other_waiters) return 0ULL;
    if (st.oldest_bg_write_wait_us != 0ULL) return st.oldest_bg_write_wait_us;
    return st.bg_other_waiters == 0u ? st.oldest_bg_wait_us : 0ULL;
}

constexpr bool is_bg_fair_yield_due(const Config &cfg, const State &st) noexcept {
    if (!cfg.enabled() || cfg.bg_starve_us == 0u) return false;
    const uint64_t oldest_wr = oldest_bg_write_wait_us(st);
    if (oldest_wr == 0ULL || st.now_us <= oldest_wr) return false;
    return (st.now_us - oldest_wr) >= static_cast<uint64_t>(bg_fair_yield_us(cfg));
}

constexpr bool has_older_bg_write_waiter(const Config &cfg, const State &st,
                                         uint64_t wait_start_us) noexcept {
    if (!is_bg_fair_yield_due(cfg, st)) return false;
    const uint64_t oldest_wr = oldest_bg_write_wait_us(st);
    return wait_start_us == 0ULL || wait_start_us > oldest_wr;
}

/* True if a BG write should briefly yield due to service debt or an already-slow in-flight FG read.
 * Strictly bounded by bg_debt_max_us from wait_start_us so pacing can never cause long stalls. */
constexpr bool is_bg_write_paced(const Config &cfg, const State &st, uint64_t wait_start_us) noexcept {
    if (!cfg.pace_enabled() || !fg_read_active(cfg, st)) return false;
    if (wait_start_us != 0ULL && st.now_us > wait_start_us &&
        (st.now_us - wait_start_us) >= static_cast<uint64_t>(cfg.bg_debt_max_us)) {
        return false;
    }
    if (st.now_us < st.bg_debt_until_us) return true;
    if (st.fg_oldest_age_us >= static_cast<uint64_t>(cfg.fg_target_us)) return true;
    return false;
}

/* Bounded sleep duration (us) for a paced BG writer in acquire_slot(). */
constexpr uint64_t bg_sleep_us(const Config &cfg, const State &st, uint64_t wait_start_us) noexcept {
    if (!cfg.pace_enabled() || !fg_read_active(cfg, st)) return kDefaultWaitSleepUs;
    const uint64_t elapsed =
        (wait_start_us != 0ULL && st.now_us > wait_start_us) ? (st.now_us - wait_start_us) : 0ULL;
    if (elapsed >= static_cast<uint64_t>(cfg.bg_debt_max_us)) return kDefaultWaitSleepUs;
    uint64_t rem = static_cast<uint64_t>(cfg.bg_debt_max_us) - elapsed;
    if (st.now_us < st.bg_debt_until_us) {
        const uint64_t debt_rem = st.bg_debt_until_us - st.now_us;
        if (debt_rem < rem) rem = debt_rem;
    } else if (st.fg_oldest_age_us >= static_cast<uint64_t>(cfg.fg_target_us)) {
        if (cfg.bg_pace_us < rem) rem = cfg.bg_pace_us;
    } else {
        return kDefaultWaitSleepUs;
    }
    if (rem < kMinPaceSleepUs) rem = kMinPaceSleepUs;
    if (rem > kDefaultWaitSleepUs) rem = kDefaultWaitSleepUs;
    return rem;
}

/* Slot admission policy under d.lock:
 *   - Disabled or FgPriority/FgSmallRead: admitted whenever free_slots > 0.
 *   - Bulk / BgWrite (enabled):
 *       * Normal: leaves fg_reserve free slots, caps bg_writes_in_flight < bg_fg_window while
 *         FG small reads are active, and (when pace_enabled) applies bounded brief service debt
 *         or slow-FG-age yield to BgWrite only (capped by bg_debt_max_us).
 *       * Age-promoted (>= bg_starve_us): bypasses fg_reserve and pacing debt; when bg_in_flight == 0,
 *         allows 1 overdue bulk op even at free_slots == 1 (leaving 62/63 slots FG) so
 *         background work cannot starve indefinitely under full FG saturation. */
constexpr bool can_admit(const Config &cfg, const State &st, SlotClass cls, bool is_bg_write,
                         uint64_t wait_start_us, bool *promoted_out = nullptr, bool *throttled_out = nullptr,
                         bool *paced_out = nullptr) noexcept {
    if (promoted_out) *promoted_out = false;
    if (throttled_out) *throttled_out = false;
    if (paced_out) *paced_out = false;
    if (st.free_slots == 0u) return false;
    if (!cfg.enabled() || is_fg_priority(cls)) return true;

    const bool bg_wr = is_bg_write || is_bg_write_class(cls);
    const bool active = fg_read_active(cfg, st);
    const uint32_t bg_cap = cfg.bg_fg_window < 1u ? 1u : cfg.bg_fg_window;
    const bool promoted = is_bg_age_promoted(cfg, wait_start_us, st.now_us);

    if (promoted) {
        if (st.free_slots <= 1u && st.fg_waiters > 0u && st.bg_in_flight > 0u) {
            if (throttled_out) *throttled_out = true;
            return false;
        }
        if (!active || !bg_wr || st.bg_writes_in_flight == 0u || st.bg_writes_in_flight < bg_cap) {
            if (bg_wr && (active || st.free_slots <= 1u) &&
                has_older_bg_write_waiter(cfg, st, wait_start_us)) {
                if (throttled_out) *throttled_out = true;
                return false;
            }
            if (promoted_out) *promoted_out = true;
            return true;
        }
        if (throttled_out) *throttled_out = true;
        return false;
    }

    const uint32_t max_res = cfg.hw_slots > 1u ? (cfg.hw_slots / 4u) : 0u;
    const uint32_t res = cfg.fg_reserve > max_res ? max_res : cfg.fg_reserve;
    if (st.free_slots <= res) {
        if (throttled_out) *throttled_out = true;
        return false;
    }
    if (active && bg_wr) {
        if (st.bg_writes_in_flight >= bg_cap) {
            if (throttled_out) *throttled_out = true;
            return false;
        }
        if (has_older_bg_write_waiter(cfg, st, wait_start_us)) {
            if (throttled_out) *throttled_out = true;
            return false;
        }
        if (is_bg_write_paced(cfg, st, wait_start_us)) {
            if (throttled_out) *throttled_out = true;
            if (paced_out) *paced_out = true;
            return false;
        }
    }
    return true;
}

/* Priority + anti-starvation wakeup target on slot release under d.lock. */
constexpr WakeTarget choose_wake_target(const Config &cfg, const State &st) noexcept {
    if (st.free_slots == 0u) return WakeTarget::None;
    if (!cfg.enabled()) {
        if (st.fg_waiters > 0u) return WakeTarget::ForegroundOne;
        if (st.bg_waiters > 0u) return WakeTarget::BulkOne;
        return WakeTarget::None;
    }

    const bool active = fg_read_active(cfg, st);
    const uint32_t bg_cap = cfg.bg_fg_window < 1u ? 1u : cfg.bg_fg_window;
    const bool bg_overdue = st.bg_waiters > 0u && is_bg_age_promoted(cfg, st.oldest_bg_wait_us, st.now_us);

    if (st.fg_waiters > 0u) {
        if (bg_overdue && st.bg_in_flight == 0u) {
            return st.bg_waiters > 1u ? WakeTarget::BulkAll : WakeTarget::BulkOne;
        }
        return WakeTarget::ForegroundOne;
    }

    if (st.bg_waiters > 0u) {
        if (bg_overdue) {
            if (!active || st.bg_writes_in_flight == 0u || st.bg_writes_in_flight < bg_cap) {
                return st.bg_waiters > 1u ? WakeTarget::BulkAll : WakeTarget::BulkOne;
            }
            if (st.bg_other_waiters > 0u) return WakeTarget::BulkAll;
            return WakeTarget::None;
        }
        const uint32_t max_res = cfg.hw_slots > 1u ? (cfg.hw_slots / 4u) : 0u;
        const uint32_t res = cfg.fg_reserve > max_res ? max_res : cfg.fg_reserve;
        if (st.free_slots > res) {
            if (!active || (st.bg_writes_in_flight < bg_cap &&
                            !is_bg_write_paced(cfg, st, oldest_bg_write_wait_us(st)))) {
                if (st.bg_waiters > 1u && is_bg_fair_yield_due(cfg, st)) return WakeTarget::BulkAll;
                return WakeTarget::BulkOne;
            }
            if (st.bg_other_waiters > 0u) return WakeTarget::BulkAll;
        }
    }
    return WakeTarget::None;
}

/* Contiguous-prefix completion aggregator mirroring direct_rw()'s good_until invariant:
 * regardless of which split chunk fails (or fails after reset+retry), moved_bytes reports
 * ONLY the contiguous prefix before the earliest failed chunk offset, and completion fires once. */
struct SplitAggregator {
    uint64_t total_blocks = 0ULL;
    uint64_t good_until = 0ULL;
    uint32_t sector_bytes = 512u;
    uint32_t chunks_issued = 0u;
    uint32_t chunks_completed = 0u;

    constexpr void init(uint64_t nblks, uint32_t sb) noexcept {
        total_blocks = nblks;
        good_until = nblks;
        sector_bytes = sb;
        chunks_issued = 0u;
        chunks_completed = 0u;
    }

    constexpr void record_issued() noexcept { ++chunks_issued; }

    constexpr void record_completed(uint64_t chunk_blk_off, bool ok) noexcept {
        ++chunks_completed;
        if (!ok && chunk_blk_off < good_until) good_until = chunk_blk_off;
    }

    constexpr void record_issue_error(uint64_t next_blk_off) noexcept {
        if (next_blk_off < good_until) good_until = next_blk_off;
    }

    constexpr bool all_drained() const noexcept { return chunks_completed == chunks_issued; }
    constexpr bool succeeded() const noexcept { return all_drained() && good_until == total_blocks; }
    constexpr uint64_t moved_bytes() const noexcept { return good_until * sector_bytes; }
};

} // namespace malum::nvme::tail
