#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Cortex-A76 idle <-> boost governor (pure logic, no kernel dependencies).
 *
 * vc_mailbox.cpp feeds it the per-CPU idle time XNU accounts for every processor (the
 * PROCESSOR_CPU_LOAD_INFO counters Activity Monitor and top read) and applies the level it
 * picks through the VideoCore property mailbox (SET_CLOCK_RATE, clock id 3 = ARM). The same
 * header is compiled into the host unit tests (tests/test_cpu_dvfs.py / tests/cpu_dvfs_driver.cpp).
 *
 * The policy follows Linux's "ondemand" governor with the tunables Raspberry Pi OS ships for
 * this board (raspberrypi-sys-mods, raspberrypi-sys-mods-ondemand-governor.conf):
 *   up_threshold = 50 %, sampling_rate = 100 ms, sampling_down_factor = 50,
 * and the frequency table Linux's raspberrypi-cpufreq builds from the firmware's min/max ARM
 * clock (100 MHz steps; 1500..2400 MHz stock, or 1500..3100 MHz when overclocked):
 *   - busiest CPU's load > up_threshold -> jump straight to the highest allowed level (the
 *     configured target or thermal ceiling), and (if that was a change) evaluate again only
 *     after sampling_down_factor samples (5 s). This is ondemand's boost, unchanged.
 *   - otherwise -> the level that would run the same work at target load (4/5 of
 *     up_threshold, 40 %): freq_next = cur * load / target, nearest level.
 * Two deliberate differences from ondemand, both about the "otherwise" branch:
 *   1. Scaling by the current clock puts the fixed point at ~40 % load, below the boost
 *      threshold, so a steady load settles on one level instead of cycling.
 *   2. A level change here is a firmware mailbox round trip, not a register write, so a
 *      proportional move is made only when freq_next is more than one step
 *      (kHysteresisPermilleOfStep) away from the current clock. Boosts and caps are never
 *      delayed.
 */

#include <stdint.h>

namespace ravyn::dvfs {

inline constexpr uint32_t kMaxLevels = 32u;
inline constexpr uint32_t kStepHz = 100000000u;              /* RASPBERRYPI_FREQ_INTERVAL */
inline constexpr uint32_t kDefaultSampleMs = 100u;           /* ondemand sampling_rate */
inline constexpr uint32_t kDefaultUpPermille = 500u;         /* up_threshold 50 % */
inline constexpr uint32_t kDefaultDownFactor = 50u;          /* sampling_down_factor */
inline constexpr uint32_t kHysteresisPermilleOfStep = 1000u; /* see header comment */

struct Table {
    uint32_t count;          /* >= 1 once built */
    uint32_t hz[kMaxLevels]; /* ascending, hz[0] = min, hz[count - 1] = max */
};

struct Params {
    uint32_t up_permille;     /* boost when the busiest CPU's load is above this */
    uint32_t down_factor;     /* samples to wait after a boost before re-evaluating */
    uint32_t target_permille; /* load the proportional branch aims for (< up_permille) */
};

inline constexpr Params make_params(uint32_t up_permille, uint32_t down_factor) noexcept {
    return Params{up_permille, down_factor, (up_permille * 4u) / 5u};
}

inline constexpr Params default_params() noexcept {
    return make_params(kDefaultUpPermille, kDefaultDownFactor);
}

struct State {
    uint32_t idx;       /* current level in Table */
    uint32_t rate_mult; /* samples until the next evaluation (1 = every sample) */
};

/* Levels like raspberrypi-cpufreq: min, min + 100 MHz, ... up to max. The firmware max is
 * always the top level (it is never rounded up past what the firmware reported), so the table
 * never asks for a clock above the firmware's GET_MAX_CLOCK_RATE. A table with min == 0 or
 * max < min (firmware did not answer) collapses to the single level max. */
inline void build_table(uint32_t min_hz, uint32_t max_hz, Table &t) noexcept {
    /* filled in place: the kext is freestanding and has no memcpy for a Table copy */
    t.count = 0u;
    for (uint32_t i = 0; i < kMaxLevels; ++i)
        t.hz[i] = 0u;
    if (max_hz == 0u) return; /* count 0: governor must not run */
    if (min_hz == 0u || min_hz >= max_hz) {
        t.count = 1u;
        t.hz[0] = max_hz;
        return;
    }
    uint64_t f = min_hz;
    while (f < max_hz && t.count < kMaxLevels - 1u) {
        t.hz[t.count++] = static_cast<uint32_t>(f);
        f += kStepHz;
    }
    t.hz[t.count++] = max_hz;
}

/* Highest level <= cap_hz (cap 0 = no cap). Never below level 0. */
inline uint32_t cap_index(const Table &t, uint32_t cap_hz) noexcept {
    if (t.count == 0u) return 0u;
    if (cap_hz == 0u) return t.count - 1u;
    uint32_t i = t.count - 1u;
    while (i > 0u && t.hz[i] > cap_hz)
        --i;
    return i;
}

/* Level nearest to hz (ties go to the faster level). */
inline uint32_t nearest_index(const Table &t, uint64_t hz) noexcept {
    if (t.count == 0u) return 0u;
    uint32_t best = 0u;
    uint64_t best_d = ~0ull;
    for (uint32_t i = 0; i < t.count; ++i) {
        const uint64_t d = (t.hz[i] > hz) ? (t.hz[i] - hz) : (hz - t.hz[i]);
        if (d <= best_d) {
            best = i;
            best_d = d;
        }
    }
    return best;
}

/* Did the firmware do what SET_CLOCK_RATE(ARM, req) asked? ack is the rate it answered with.
 *   - 0, or more than half a step ABOVE the request: no (the clock did not come down; seen on
 *     the Pi 5 with skip_turbo = 1 while turbo was on: 1500 MHz asked, 2400 MHz answered);
 *   - within half a step: yes;
 *   - lower than asked: accepted, the firmware capped it (over-temperature / under-voltage);
 *     the caller records the lower rate, never the request. */
inline bool ack_accepted(uint32_t req_hz, uint32_t ack_hz) noexcept {
    if (ack_hz == 0u) return false;
    return static_cast<uint64_t>(ack_hz) <= static_cast<uint64_t>(req_hz) + kStepHz / 2u;
}

/* The same, strictly: the firmware set the requested level (used by the boot self-test). */
inline bool ack_exact(uint32_t req_hz, uint32_t ack_hz) noexcept {
    const uint64_t d = (ack_hz > req_hz) ? (ack_hz - req_hz) : (req_hz - ack_hz);
    return ack_hz != 0u && d <= kStepHz / 2u;
}

/* Keep only the lowest and the highest level (self-test: the firmware refused a middle one). */
inline void collapse_to_endpoints(Table &t) noexcept {
    if (t.count <= 2u) return;
    t.hz[1] = t.hz[t.count - 1u];
    for (uint32_t i = 2; i < t.count; ++i)
        t.hz[i] = 0u;
    t.count = 2u;
}

/* Index of the level whose rate the firmware actually reported (exact match, else nearest). */
inline uint32_t index_of_rate(const Table &t, uint32_t hz) noexcept {
    return nearest_index(t, hz);
}

/* Busy fraction of one CPU over a sampling window, in permille, from XNU's idle accounting.
 * idle_ticks_prev/now: PROCESSOR_CPU_LOAD_INFO cpu_ticks[CPU_STATE_IDLE] (32-bit, wraps; the
 * unsigned difference is correct across one wrap). tick_ns: 1e9 / hz. elapsed_ns: wall time of
 * the window. Ticks are truncated counts of 1/hz units, so the result is accurate to about one
 * tick per window (10 % of a 100 ms window at hz = 100). */
inline uint32_t load_permille(uint32_t idle_ticks_prev, uint32_t idle_ticks_now, uint64_t tick_ns,
                              uint64_t elapsed_ns) noexcept {
    if (elapsed_ns == 0u || tick_ns == 0u) return 0u;
    const uint64_t idle_ticks = static_cast<uint32_t>(idle_ticks_now - idle_ticks_prev);
    /* idle_ticks <= 2^32 and tick_ns is ~1e7: the product fits in 64 bits. */
    uint64_t idle_ns = idle_ticks * tick_ns;
    if (idle_ns > elapsed_ns) idle_ns = elapsed_ns;
    return static_cast<uint32_t>(((elapsed_ns - idle_ns) * 1000u) / elapsed_ns);
}

/* One governor evaluation. busiest_permille: the highest per-CPU load of the window (all four
 * Cortex-A76 cores share the ARM clock, so the busiest core decides). cap_hz: configured target
 * or thermal ceiling (0 = none). Returns the new level; the caller applies it if it differs
 * from s.idx and then stores the level the firmware confirmed. */
inline uint32_t evaluate(const Table &t, const Params &p, State &s, uint32_t busiest_permille,
                         uint32_t cap_hz) noexcept {
    if (t.count == 0u) return 0u;
    const uint32_t top = cap_index(t, cap_hz);
    if (s.idx >= t.count) s.idx = t.count - 1u;

    if (busiest_permille > p.up_permille) {
        /* ondemand: "If switching to max speed, apply sampling_down_factor". */
        if (s.idx < top) s.rate_mult = (p.down_factor > 0u) ? p.down_factor : 1u;
        if (s.rate_mult == 0u) s.rate_mult = 1u;
        return top;
    }

    s.rate_mult = 1u;            /* no longer fully busy */
    if (s.idx > top) return top; /* a new cap always applies at once */
    const uint32_t cur = s.idx;
    const uint64_t load = busiest_permille > 1000u ? 1000u : busiest_permille;
    const uint64_t target = p.target_permille ? p.target_permille : 1u;
    const uint64_t next_hz = (static_cast<uint64_t>(t.hz[cur]) * load) / target;
    uint32_t next = nearest_index(t, next_hz);
    if (next > top) next = top;

    if (next != cur) {
        const uint64_t cur_hz = t.hz[cur];
        const uint64_t d = (next_hz > cur_hz) ? (next_hz - cur_hz) : (cur_hz - next_hz);
        if (d * 1000u <= static_cast<uint64_t>(kStepHz) * kHysteresisPermilleOfStep) return cur;
    }
    return next;
}

/* ---- text formatting for the IORegistry / log (host-tested) ---- */

/* Appends v in decimal; always NUL-terminates when cap > 0; returns the new length. */
inline uint32_t append_dec(char *buf, uint32_t cap, uint32_t pos, uint64_t v) noexcept {
    if (!buf || cap == 0u) return 0u;
    char tmp[20];
    uint32_t n = 0;
    do {
        tmp[n++] = static_cast<char>('0' + (v % 10u));
        v /= 10u;
    } while (v && n < 20u);
    while (n > 0u && pos + 1u < cap)
        buf[pos++] = tmp[--n];
    buf[pos < cap ? pos : cap - 1u] = '\0';
    return pos < cap ? pos : cap - 1u;
}

inline uint32_t append_str(char *buf, uint32_t cap, uint32_t pos, const char *str) noexcept {
    if (!buf || cap == 0u) return 0u;
    while (str && *str && pos + 1u < cap)
        buf[pos++] = *str++;
    buf[pos < cap ? pos : cap - 1u] = '\0';
    return pos < cap ? pos : cap - 1u;
}

/* "1500:12.3 1600:0.0 ... 3100:47.7": MHz of each level, then seconds spent there (0.1 s). */
inline uint32_t format_time_in_state(const Table &t, const uint64_t *tis_ns, char *buf,
                                     uint32_t cap) noexcept {
    if (!buf || cap == 0u) return 0u;
    buf[0] = '\0';
    uint32_t pos = 0;
    for (uint32_t i = 0; i < t.count && i < kMaxLevels; ++i) {
        if (i) pos = append_str(buf, cap, pos, " ");
        pos = append_dec(buf, cap, pos, t.hz[i] / 1000000u);
        pos = append_str(buf, cap, pos, ":");
        const uint64_t ds = tis_ns ? tis_ns[i] / 100000000ull : 0u; /* tenths of a second */
        pos = append_dec(buf, cap, pos, ds / 10u);
        pos = append_str(buf, cap, pos, ".");
        pos = append_dec(buf, cap, pos, ds % 10u);
    }
    return pos;
}

} // namespace ravyn::dvfs
