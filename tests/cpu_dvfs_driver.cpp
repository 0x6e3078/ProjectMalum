/* Host unit test driver for malum-kext/cpu_dvfs_governor.hpp, clock_policy.hpp, and
 * interplay with fan_control.hpp. Driven by tests/test_cpu_dvfs.py.
 * Ported and extended from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clock_policy.hpp"
#include "cpu_dvfs_governor.hpp"
#include "cpu_report.hpp"
#include "fan_control.hpp"

using namespace ravyn::dvfs;
using namespace ravyn::mbox::clock_policy;

namespace {

constexpr uint32_t MHz(uint32_t m) {
    return m * 1000000u;
}

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

Table pi5_stock_table() {
    Table t{};
    build_table(MHz(1500), MHz(2400), t);
    return t;
}

Table pi5_oc_table() {
    Table t{};
    build_table(MHz(1500), MHz(3100), t);
    return t;
}

void case_table() {
    Table t = pi5_stock_table();
    CHECK(t.count == 10u);
    for (uint32_t i = 0; i < t.count; ++i)
        CHECK(t.hz[i] == MHz(1500 + 100 * i));

    Table oc = pi5_oc_table();
    CHECK(oc.count == 17u);
    CHECK(oc.hz[0] == MHz(1500));
    CHECK(oc.hz[9] == MHz(2400));
    CHECK(oc.hz[16] == MHz(3100));

    Table u{};
    build_table(MHz(1500), MHz(2450), u); /* max not on the 100 MHz grid: kept exactly */
    CHECK(u.count == 11u && u.hz[9] == MHz(2400) && u.hz[10] == MHz(2450));

    build_table(0u, MHz(3100), u); /* no min from firmware: single level */
    CHECK(u.count == 1u && u.hz[0] == MHz(3100));
    build_table(MHz(3100), MHz(1500), u); /* inverted: single level max */
    CHECK(u.count == 1u && u.hz[0] == MHz(1500));
    build_table(MHz(1500), 0u, u); /* no max: governor must not run */
    CHECK(u.count == 0u);

    build_table(MHz(100), 0xffffffffu, u); /* huge range: bounded by kMaxLevels */
    CHECK(u.count == kMaxLevels && u.hz[kMaxLevels - 1u] == 0xffffffffu);
    for (uint32_t i = 1; i < u.count; ++i)
        CHECK(u.hz[i] > u.hz[i - 1u]);

    CHECK(cap_index(t, 0u) == 9u);
    CHECK(cap_index(t, MHz(2400)) == 9u);
    CHECK(cap_index(t, MHz(2399)) == 8u);
    CHECK(cap_index(t, MHz(1000)) == 0u); /* never below the lowest level */
    CHECK(cap_index(oc, 0u) == 16u);
    CHECK(cap_index(oc, MHz(3100)) == 16u);
    CHECK(cap_index(oc, MHz(2400)) == 9u);
    CHECK(nearest_index(t, MHz(1549)) == 0u);
    CHECK(nearest_index(t, MHz(1550)) == 1u); /* tie -> faster */
    CHECK(nearest_index(t, 9999000000ull) == 9u);
    CHECK(index_of_rate(oc, MHz(3100)) == 16u);
}

void case_load() {
    const uint64_t tick = 10000000ull; /* hz = 100 */
    CHECK(load_permille(100, 110, tick, 100000000ull) == 0u);
    CHECK(load_permille(100, 105, tick, 100000000ull) == 500u);
    CHECK(load_permille(100, 100, tick, 100000000ull) == 1000u);
    CHECK(load_permille(100, 112, tick, 100000000ull) == 0u); /* tick rounding: clamp */
    CHECK(load_permille(0xfffffffbu, 3u, tick, 100000000ull) == 200u); /* 32-bit wrap: 8 ticks idle */
    CHECK(load_permille(0, 5, tick, 0u) == 0u);
    CHECK(load_permille(0, 5, 0u, 100000000ull) == 0u);
    CHECK(load_permille(0, 0xffffffffu, tick, 1ull) == 0u); /* no overflow */
}

void case_boost_and_hold() {
    Table t = pi5_stock_table();
    Params p = default_params();
    State s{0u, 1u};
    /* idle stays at the bottom */
    for (int i = 0; i < 20; ++i)
        CHECK(evaluate(t, p, s, 50u, 0u) == 0u);
    CHECK(s.rate_mult == 1u);
    /* > 50 % -> straight to the top, with sampling_down_factor */
    uint32_t n = evaluate(t, p, s, 501u, 0u);
    CHECK(n == 9u && s.rate_mult == 50u);
    s.idx = n;
    /* exactly 50 % is not "above up_threshold" */
    State e{0u, 1u};
    CHECK(evaluate(t, p, e, 500u, 0u) != 9u);
    /* still busy at the top: stay, keep the long cadence */
    CHECK(evaluate(t, p, s, 900u, 0u) == 9u && s.rate_mult == 50u);
    /* load falls: proportional, cadence back to every sample */
    n = evaluate(t, p, s, 0u, 0u);
    CHECK(n == 0u && s.rate_mult == 1u);
}

void case_proportional_and_hysteresis() {
    Table t = pi5_stock_table();
    Params p = default_params();
    CHECK(p.target_permille == 400u);
    /* freq_next = cur * load / 40 %; from 1500 a move needs more than one step (> 1600 MHz) */
    State s{0u, 1u};
    CHECK(evaluate(t, p, s, 426u, 0u) == 0u); /* 1597.5 MHz: within one step of 1500 */
    CHECK(evaluate(t, p, s, 427u, 0u) == 1u); /* 1601.25 MHz -> 1600 */
    CHECK(evaluate(t, p, s, 500u, 0u) == 4u); /* 1875 MHz -> 1900 (nearest) */
    CHECK(evaluate(t, p, s, 501u, 0u) == 9u); /* above up_threshold: boost */
    /* at 1800 MHz: stay while freq_next is within 1700..1900 */
    for (uint32_t l = 378u; l <= 422u; ++l) {
        State h{3u, 1u};
        CHECK(evaluate(t, p, h, l, 0u) == 3u);
    }
    State d{3u, 1u};
    CHECK(evaluate(t, p, d, 377u, 0u) == 2u); /* 1696.5 MHz */
    State u{3u, 1u};
    CHECK(evaluate(t, p, u, 423u, 0u) == 4u); /* 1903.5 MHz */
    /* from the top, a quiet desktop drops to the bottom in one evaluation */
    State q{9u, 1u};
    CHECK(evaluate(t, p, q, 100u, 0u) == 0u);
    /* steady 40 % at 2400 MHz settles without cycling */
    State c{9u, 1u};
    CHECK(evaluate(t, p, c, 400u, 0u) == 9u);
}

void case_caps() {
    Table t = pi5_oc_table();
    Params p = default_params();
    State s{16u, 50u};
    /* a cap below the current level applies immediately, whatever the load */
    CHECK(evaluate(t, p, s, 0u, MHz(2400)) == 9u);
    State b{0u, 1u};
    CHECK(evaluate(t, p, b, 1000u, MHz(2400)) == 9u); /* boost goes to cap, not max */
    CHECK(b.rate_mult == 50u);
    State c{2u, 1u};
    CHECK(evaluate(t, p, c, 1000u, MHz(1000)) == 0u); /* cap under min -> min */
    /* out-of-range state is repaired */
    State o{77u, 0u};
    CHECK(evaluate(t, p, o, 0u, 0u) < t.count);
    /* empty table: never indexes */
    Table z{};
    State zs{0u, 1u};
    CHECK(evaluate(z, p, zs, 1000u, 0u) == 0u);
}

void case_random_invariants() {
    Table t = pi5_oc_table();
    Params p = default_params();
    State s{0u, 1u};
    uint32_t seed = 12345u;
    auto rnd = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    for (int i = 0; i < 500000; ++i) {
        const uint32_t load = rnd() % 1101u;
        const uint32_t cap = (rnd() % 4u == 0u) ? MHz(1000 + rnd() % 2500u) : 0u;
        const uint32_t top = cap_index(t, cap);
        const uint32_t n = evaluate(t, p, s, load, cap);
        CHECK(n < t.count && n <= top);
        if (load > p.up_permille) CHECK(n == top);
        CHECK(s.rate_mult >= 1u);
        s.idx = n;
    }
}

void case_closed_loop() {
    Table t = pi5_oc_table();
    Params p = default_params();
    for (uint32_t w_mhz = 0; w_mhz <= 3200u; w_mhz += 10u) {
        State s{16u, 1u};
        uint32_t changes_late = 0u, prev = s.idx;
        for (int k = 0; k < 400; ++k) {
            const uint64_t f = t.hz[s.idx];
            uint64_t load = (static_cast<uint64_t>(MHz(w_mhz)) * 1000u) / f;
            if (load > 1000u) load = 1000u;
            const uint32_t n = evaluate(t, p, s, static_cast<uint32_t>(load), MHz(3100));
            if (k > 100 && n != prev) ++changes_late;
            s.idx = prev = n;
        }
        CHECK(changes_late == 0u); /* settled without limit cycle */
        const uint64_t f = t.hz[s.idx];
        if (static_cast<uint64_t>(MHz(w_mhz)) * 2u > f) CHECK(s.idx == 16u);
        if (w_mhz <= 150u) CHECK(s.idx == 0u);
    }
    /* idle -> burst latency: one sample reaches configured 3100 MHz */
    State s{0u, 1u};
    CHECK(evaluate(t, p, s, 1000u, MHz(3100)) == 16u);
}

void case_noise() {
    Table t = pi5_oc_table();
    Params p = default_params();
    State s{0u, 1u};
    for (int i = 0; i < 10000; ++i) {
        const uint32_t load = (i % 3 == 0) ? 50u : (i % 3 == 1) ? 150u : 100u;
        CHECK(evaluate(t, p, s, load, MHz(3100)) == 0u);
    }
}

void case_ack_rules() {
    CHECK(!ack_accepted(MHz(1500), MHz(2400)));
    CHECK(!ack_exact(MHz(1500), MHz(2400)));
    CHECK(ack_accepted(MHz(1500), MHz(1500)) && ack_exact(MHz(1500), MHz(1500)));
    CHECK(ack_accepted(MHz(1500), MHz(1550)) && ack_exact(MHz(1500), MHz(1550)));
    CHECK(!ack_accepted(MHz(1500), MHz(1551)));
    CHECK(ack_accepted(MHz(3100), MHz(2400))); /* firmware thermal cap: accepted... */
    CHECK(!ack_exact(MHz(3100), MHz(2400)));   /* ...but not exact */
    CHECK(!ack_accepted(MHz(1500), 0u) && !ack_exact(MHz(1500), 0u));
    CHECK(ack_accepted(0xffffffffu, 0xffffffffu));

    Table t = pi5_oc_table();
    collapse_to_endpoints(t);
    CHECK(t.count == 2u && t.hz[0] == MHz(1500) && t.hz[1] == MHz(3100));
    for (uint32_t i = 2; i < kMaxLevels; ++i)
        CHECK(t.hz[i] == 0u);
    collapse_to_endpoints(t);
    CHECK(t.count == 2u);
    Table one{};
    build_table(0u, MHz(3100), one);
    collapse_to_endpoints(one);
    CHECK(one.count == 1u && one.hz[0] == MHz(3100));
    /* two-level state machine: idle -> 1500, busy -> 3100 */
    Params p = default_params();
    State s{1u, 1u};
    CHECK(evaluate(t, p, s, 100u, MHz(3100)) == 0u);
    s.idx = 0u;
    CHECK(evaluate(t, p, s, 501u, MHz(3100)) == 1u);
}

void case_format() {
    Table t = pi5_oc_table();
    uint64_t tis[kMaxLevels] = {};
    tis[0] = 123456789012ull; /* 123.4 s */
    tis[16] = 50000000ull;    /* 0.0 s */
    char buf[512];
    format_time_in_state(t, tis, buf, sizeof(buf));
    CHECK(strncmp(buf, "1500:123.4 1600:0.0 ", 20) == 0);
    CHECK(strstr(buf, " 3100:0.0") != nullptr);
    /* truncation is NUL-terminated and never overruns */
    for (uint32_t cap = 1u; cap < 40u; ++cap) {
        char small[40];
        memset(small, 'x', sizeof(small));
        const uint32_t n = format_time_in_state(t, tis, small, cap);
        CHECK(n < cap && small[n] == '\0' && strlen(small) == n);
        for (uint32_t k = cap; k < sizeof(small); ++k)
            CHECK(small[k] == 'x');
    }
    char b2[8];
    CHECK(append_dec(b2, sizeof(b2), 0u, 0u) == 1u && strcmp(b2, "0") == 0);
    CHECK(append_dec(b2, sizeof(b2), 0u, 18446744073709551615ull) == 7u);
    CHECK(strcmp(b2, "1844674") == 0);
}

void case_overclock_boost_target() {
    Table t = pi5_oc_table();
    Params p = default_params();

    /* Default pi5_arm_mhz=0 uses firmware max (3100 MHz overclock), never hardcoded 2400 MHz. */
    Policy pol{{MHz(1500), MHz(3100)}, {MHz(500), MHz(1200)}, {}};
    pol.start({0u, 0u});
    CHECK(pol.requested.arm == MHz(3100));
    CHECK(pol.requested.v3d == MHz(1200));
    CHECK(pol.limits(false).arm == MHz(3100));

    State s{0u, 1u};
    uint32_t next = evaluate(t, p, s, 800u, pol.limits(false).arm);
    CHECK(t.hz[next] == MHz(3100));

    /* Explicit pi5_arm_mhz=2800 caps boost to 2800 MHz (not 2400 and not 3100). */
    pol.start({2800u, 1000u});
    CHECK(pol.requested.arm == MHz(2800));
    CHECK(pol.limits(false).arm == MHz(2800));
    s = {0u, 1u};
    next = evaluate(t, p, s, 800u, pol.limits(false).arm);
    CHECK(t.hz[next] == MHz(2800));

    /* Huge MHz value clamps in 64 bits to firmware max without 32-bit wrap. */
    pol.update({5000u, 0u});
    CHECK(pol.requested.arm == MHz(3100));
    CHECK(pol.requested.v3d == MHz(1000)); /* 0 left V3D unchanged */
}

void case_thermal_watchdog_82c_drop_and_72c_restore() {
    Table t = pi5_oc_table();
    Params p = default_params();
    Policy pol{{MHz(1500), MHz(3100)}, {MHz(500), MHz(1200)}, {}};
    pol.start({3100u, 1200u});

    bool hot = false;
    /* Boost to 3100 MHz under load */
    State s{0u, 1u};
    s.idx = evaluate(t, p, s, 900u, pol.limits(hot).arm);
    CHECK(t.hz[s.idx] == MHz(3100) && s.rate_mult == 50u);

    /* 81.9 C: still not thermally throttled */
    hot = Policy::throttled(hot, 81900u);
    CHECK(!hot);
    CHECK(pol.limits(hot).arm == MHz(3100));

    /* 82.0 C: thermal watchdog trips -> ARM ceiling 2400 MHz, V3D ceiling 800 MHz */
    hot = Policy::throttled(hot, 82000u);
    CHECK(hot);
    CHECK(pol.limits(hot).arm == MHz(2400));
    CHECK(pol.limits(hot).v3d == MHz(800));

    /* When governed, watchdog writes V3D only (governor owns ARM); when ungoverned, writes both. */
    const Rates w_gov = pol.writes(hot, true, true, true);
    CHECK(w_gov.arm == 0u && w_gov.v3d == MHz(800));
    const Rates w_ungov = pol.writes(hot, false, true, true);
    CHECK(w_ungov.arm == MHz(2400) && w_ungov.v3d == MHz(800));

    /* Governor immediately respects 2400 MHz ceiling under both 100% load and 0% load */
    State busy = s;
    busy.idx = evaluate(t, p, busy, 1000u, pol.limits(hot).arm);
    CHECK(t.hz[busy.idx] == MHz(2400));

    State idle = s;
    idle.idx = evaluate(t, p, idle, 0u, pol.limits(hot).arm);
    CHECK(t.hz[idle.idx] == MHz(2400));

    /* Hysteresis: 72.1 C remains throttled */
    hot = Policy::throttled(hot, 72100u);
    CHECK(hot);
    CHECK(pol.limits(hot).arm == MHz(2400));

    /* 72.0 C clears throttle -> ceiling returns to 3100 MHz */
    hot = Policy::throttled(hot, 72000u);
    CHECK(!hot);
    CHECK(pol.limits(hot).arm == MHz(3100));
    CHECK(pol.limits(hot).v3d == MHz(1200));

    /* Busy CPU boosts back to 3100 MHz; idle CPU drops to 1500 MHz instead of jumping to 3100 */
    busy.idx = evaluate(t, p, busy, 900u, pol.limits(hot).arm);
    CHECK(t.hz[busy.idx] == MHz(3100));

    State quiet{cap_index(t, MHz(2400)), 1u};
    quiet.idx = evaluate(t, p, quiet, 50u, pol.limits(hot).arm);
    CHECK(t.hz[quiet.idx] == MHz(1500));
}

void case_fan_overclock_lock_interplay() {
    using namespace ravyn::fanctl;

    Table t = pi5_oc_table();
    Params p = default_params();
    Policy pol{{MHz(1500), MHz(3100)}, {MHz(500), MHz(1200)}, {}};
    pol.start({3100u, 1200u});

    /* Overclocked 3100 MHz boot selects Frosty and enables the 68 C fan safeguard lock. */
    const ModeChoice mc = select_mode(nullptr, pol.requested.arm);
    CHECK(mc.mode == Mode::Frosty);
    const bool oc_boot = pol.requested.arm > kOverclockArmHz;
    CHECK(oc_boot);

    Controller fan;
    fan.reset(mc.mode, oc_boot, 0u);

    /* Past 4 s spin-up, DVFS idles ARM down to 1500 MHz.
     * Configured target (pol.requested.arm) stays 3100 MHz, so fan stays overclocked! */
    State dv{16u, 1u};
    dv.idx = evaluate(t, p, dv, 50u, pol.limits(false).arm);
    CHECK(t.hz[dv.idx] == MHz(1500));
    CHECK(pol.requested.arm > kOverclockArmHz);
    fan.set_overclocked(pol.requested.arm > kOverclockArmHz);

    /* Die hits 68.0 C while CPU is idling at 1500 MHz: fan MUST still latch 100% safeguard. */
    Outputs out = fan.step({5000u, true, 68000u, 3000u});
    CHECK((out.flags & kFlagSafeguard) != 0u);
    CHECK(out.duty == kFull);

    /* Die rises to 82.0 C: thermal watchdog caps DVFS to 2400 MHz, fan remains locked at 100%. */
    bool hot = Policy::throttled(false, 82000u);
    CHECK(hot);
    dv.idx = evaluate(t, p, dv, 1000u, pol.limits(hot).arm);
    CHECK(t.hz[dv.idx] == MHz(2400));
    fan.set_overclocked(pol.requested.arm > kOverclockArmHz);
    out = fan.step({6000u, true, 82000u, 4500u});
    CHECK((out.flags & kFlagSafeguard) != 0u && out.duty == kFull);

    /* Die cools to 72.0 C: thermal throttle clears (DVFS boosts back to 3100 MHz),
     * but fan safeguard stays latched until <= 60.0 C. */
    hot = Policy::throttled(hot, 72000u);
    CHECK(!hot);
    dv.idx = evaluate(t, p, dv, 1000u, pol.limits(hot).arm);
    CHECK(t.hz[dv.idx] == MHz(3100));
    out = fan.step({7000u, true, 72000u, 4500u});
    CHECK((out.flags & kFlagSafeguard) != 0u && out.duty == kFull);

    /* Die cools to 60.0 C: fan safeguard releases. */
    out = fan.step({8000u, true, 60000u, 4500u});
    CHECK((out.flags & kFlagSafeguard) == 0u);

    /* Runtime target lowered to 2400 MHz: fan overclock lock turns off, DVFS caps at 2400 MHz. */
    pol.update({2400u, 0u});
    CHECK(pol.requested.arm == MHz(2400));
    fan.set_overclocked(pol.requested.arm > kOverclockArmHz);
    out = fan.step({9000u, true, 70000u, 4500u});
    CHECK((out.flags & kFlagSafeguard) == 0u);
    dv.idx = evaluate(t, p, dv, 1000u, pol.limits(false).arm);
    CHECK(t.hz[dv.idx] == MHz(2400));
}


void case_report_table() {
    using namespace ravyn::cpu_report;
    OperatingPoint points[kMaxLevels]{};
    Table levels{}; build_table(MHz(1500), MHz(2400), levels);
    CHECK(encode(levels, points));
    for (uint32_t i = 0; i < levels.count; ++i) {
        CHECK(points[i].hz == MHz(1500 + 100 * i));
        CHECK(points[i].sram_mv == 0u);
    }
    /* The highest stock clock (2400 MHz = 0x8f0d1800) is unsigned little-endian. */
    const unsigned char expected_2400[] = {0x00, 0x18, 0x0d, 0x8f, 0, 0, 0, 0};
    CHECK(memcmp(&points[9], expected_2400, sizeof(expected_2400)) == 0);

    /* Overclocked Malum baseline (1500..3100 MHz, 17 levels, 3100 MHz = 0xb8c63f00). */
    Table oc{};
    build_table(MHz(1500), MHz(3100), oc);
    CHECK(oc.count == 17u);
    CHECK(encode(oc, points));
    CHECK(points[0].hz == MHz(1500) && points[0].sram_mv == 0u);
    CHECK(points[16].hz == MHz(3100) && points[16].sram_mv == 0u);
    const unsigned char expected_3100[] = {0x00, 0x3f, 0xc6, 0xb8, 0, 0, 0, 0};
    CHECK(memcmp(&points[16], expected_3100, sizeof(expected_3100)) == 0);
    CHECK(index_of_rate(oc, MHz(3100)) == 16u);
    CHECK(index_of_rate(oc, MHz(2400)) == 9u);

    /* Collapsed endpoint table keeps index mapping against original subscriber table. */
    auto reduced = levels;
    collapse_to_endpoints(reduced);
    CHECK(index_of_rate(levels, reduced.hz[1]) == 9u);
    CHECK(encode(reduced, points) && points[1].hz == MHz(2400));

    /* Invalid inputs are rejected. */
    CHECK(!encode(levels, nullptr));
    auto bad = levels;
    bad.hz[2] = bad.hz[1];
    CHECK(!encode(bad, points));
    bad = levels;
    bad.hz[0] = 0u;
    CHECK(!encode(bad, points));
    build_table(0u, MHz(2400), bad);
    CHECK(!encode(bad, points));
    bad.count = kMaxLevels + 1u;
    CHECK(!encode(bad, points));
}

struct Case {
    const char *name;
    void (*fn)();
};

constexpr Case kCases[] = {
    {"table", case_table},
    {"report_table", case_report_table},
    {"load", case_load},
    {"boost_and_hold", case_boost_and_hold},
    {"proportional_and_hysteresis", case_proportional_and_hysteresis},
    {"caps", case_caps},
    {"random_invariants", case_random_invariants},
    {"closed_loop", case_closed_loop},
    {"noise", case_noise},
    {"ack_rules", case_ack_rules},
    {"format", case_format},
    {"overclock_boost_target", case_overclock_boost_target},
    {"thermal_watchdog_82c_drop_and_72c_restore", case_thermal_watchdog_82c_drop_and_72c_restore},
    {"fan_overclock_lock_interplay", case_fan_overclock_lock_interplay},
};

} // namespace

int main(int argc, char **argv) {
    if (argc == 1) {
        for (const auto &c : kCases)
            puts(c.name);
        return 0;
    }
    for (const auto &c : kCases) {
        if (strcmp(argv[1], c.name) == 0) {
            c.fn();
            return 0;
        }
    }
    fprintf(stderr, "unknown case: %s\n", argv[1]);
    return 2;
}
