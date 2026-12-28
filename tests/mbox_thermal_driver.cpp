/* Host unit test driver for drivers/bcm2712/mbox_protocol.hpp:
 *  - VideoCore mailbox RX FIFO drain, slot rotation, stale-reply discard, timeouts
 *  - Thermal watchdog implausible-temperature rejection, repeated-failure fail-safe, clean recovery
 *  - Separated low-priority telemetry poller schedule (PMIC ADC + NVMe SMART)
 * Driven by tests/test_mbox_thermal.py. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbox_protocol.hpp"

using namespace malum::mbox;

namespace {

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

constexpr uint64_t kTestDmaPhys = 0x06000000ULL;
constexpr uint32_t kTagTemp = 0x00030006u;
constexpr uint32_t kTagGencmd = 0x00030080u;

struct FakeEvent {
    uint64_t deliver_at_us;
    uint32_t rx_word;
    bool overwrite_slot;
    uint32_t slot_offset;
    uint32_t reply_code;
    uint32_t reply_tag;
    uint32_t reply_val_word6;
};

struct FakeMboxOps {
    static constexpr uint32_t kFifoCap = 128u;
    static constexpr uint32_t kEventCap = 16u;

    uint32_t dma_mem[0x1000u / 4u]{};
    uint32_t rx_fifo[kFifoCap]{};
    uint32_t rx_head = 0u;
    uint32_t rx_tail = 0u;

    FakeEvent events[kEventCap]{};
    uint32_t event_count = 0u;

    bool tx_always_full = false;
    bool auto_reply = false;
    uint64_t auto_reply_delay_us = 100ull;
    uint32_t auto_reply_code = 0x80000000u;
    uint32_t auto_reply_tag_override = 0u;
    uint32_t auto_reply_val = 55000u;

    uint64_t clock_us = 1000ull;
    uint64_t pause_step_us = 1000ull;
    uint32_t tx_writes = 0u;
    uint32_t last_tx_msg = 0u;

    void push_rx(uint32_t word) noexcept {
        CHECK(rx_tail - rx_head < kFifoCap);
        rx_fifo[rx_tail % kFifoCap] = word;
        ++rx_tail;
    }

    void schedule_event(const FakeEvent &ev) noexcept {
        CHECK(event_count < kEventCap);
        events[event_count++] = ev;
    }

    void pump_events() noexcept {
        uint32_t dst = 0u;
        for (uint32_t i = 0; i < event_count; ++i) {
            if (events[i].deliver_at_us <= clock_us) {
                if (events[i].overwrite_slot) {
                    const uint32_t base = events[i].slot_offset / 4u;
                    dma_mem[base + 1u] = events[i].reply_code;
                    if (events[i].reply_tag != 0u) dma_mem[base + 2u] = events[i].reply_tag;
                    dma_mem[base + 6u] = events[i].reply_val_word6;
                }
                push_rx(events[i].rx_word);
            } else {
                events[dst++] = events[i];
            }
        }
        event_count = dst;
    }

    uint32_t rd_reg(uint32_t off) noexcept {
        pump_events();
        if (off == proto::kMboxRegStatus) {
            uint32_t st = 0u;
            if (tx_always_full) st |= proto::kMboxFull;
            if (rx_head == rx_tail) st |= proto::kMboxEmpty;
            return st;
        }
        if (off == proto::kMboxRegRead) {
            if (rx_head == rx_tail) return 0u;
            return rx_fifo[(rx_head++) % kFifoCap];
        }
        return 0u;
    }

    void wr_reg(uint32_t off, uint32_t val) noexcept {
        if (off == proto::kMboxRegWrite) {
            ++tx_writes;
            last_tx_msg = val;
            if (auto_reply) {
                const uint32_t slot_off = (val & ~0xfu) - static_cast<uint32_t>(kTestDmaPhys);
                schedule_event({clock_us + auto_reply_delay_us, val, true, slot_off, auto_reply_code,
                                auto_reply_tag_override, auto_reply_val});
            }
        }
    }

    volatile uint32_t *dma_slot(uint32_t slot_offset) noexcept {
        CHECK(slot_offset + proto::kSlotBytes <= sizeof(dma_mem));
        return &dma_mem[slot_offset / 4u];
    }

    void barrier() noexcept {}
    uint64_t now_us() noexcept { return clock_us; }
    void pause() noexcept { clock_us += pause_step_us; }
};

void case_mbox_stale_rx_drain() {
    FakeMboxOps ops{};
    ops.auto_reply = true;
    ops.auto_reply_delay_us = 1000ull;
    ops.auto_reply_val = 48500u;

    /* Three stale replies sitting in the RX FIFO before our request starts. */
    ops.push_rx(proto::SlotRing::encode_msg(kTestDmaPhys, 0u));
    ops.push_rx(proto::SlotRing::encode_msg(kTestDmaPhys, proto::kSlotBytes));
    ops.push_rx(0x12345671u); /* unrelated channel 1 */

    proto::SlotRing ring{};
    proto::TransactionStats stats{};
    uint32_t req[8] = {32u, 0u, kTagTemp, 8u, 4u, 0u, 0u, 0u};

    CHECK(proto::transact(ops, ring, kTestDmaPhys, req, 8u, proto::kDefaultTimeoutUs, &stats));
    CHECK(stats.drained == 3u);
    CHECK(stats.discarded == 0u);
    CHECK(!stats.tx_timeout && !stats.rx_timeout && !stats.header_mismatch);
    CHECK(req[1] == 0x80000000u);
    CHECK(req[2] == kTagTemp);
    CHECK(req[6] == 48500u);
}

void case_mbox_late_reply_discarded() {
    FakeMboxOps ops{};
    ops.pause_step_us = 10000ull; /* 10 ms per poll */
    proto::SlotRing ring{};

    /* Call A (slow gencmd on slot 0) times out before firmware replies. */
    uint32_t req_a[8] = {32u, 0u, kTagGencmd, 8u, 4u, 0u, 0u, 0u};
    proto::TransactionStats stats_a{};
    CHECK(!proto::transact(ops, ring, kTestDmaPhys, req_a, 8u, 50000ull, &stats_a));
    CHECK(stats_a.rx_timeout);
    const uint32_t msg_a = ops.last_tx_msg;
    CHECK(msg_a == proto::SlotRing::encode_msg(kTestDmaPhys, 0u));

    /* Call B (get_temperature) must rotate to slot 1 so its bus address differs from Call A.
     * Firmware delivers Call A's late reply (slot 0) 20 ms after Call B starts, and delivers
     * Call B's real reply (slot 1) at 40 ms. Call B must discard A's reply and return 61200 mC. */
    const uint32_t msg_b_expected = proto::SlotRing::encode_msg(kTestDmaPhys, proto::kSlotBytes);
    CHECK(msg_b_expected != msg_a);
    ops.schedule_event({ops.clock_us + 20000ull, msg_a, true, 0u, 0x80000000u, kTagGencmd, 999999u});
    ops.schedule_event(
        {ops.clock_us + 40000ull, msg_b_expected, true, proto::kSlotBytes, 0x80000000u, kTagTemp, 61200u});

    uint32_t req_b[8] = {32u, 0u, kTagTemp, 8u, 4u, 0u, 0u, 0u};
    proto::TransactionStats stats_b{};
    CHECK(proto::transact(ops, ring, kTestDmaPhys, req_b, 8u, proto::kDefaultTimeoutUs, &stats_b));
    CHECK(ops.last_tx_msg == msg_b_expected);
    CHECK(stats_b.discarded == 1u);
    CHECK(req_b[2] == kTagTemp);
    CHECK(req_b[6] == 61200u);
}

void case_mbox_wrong_channel_discarded() {
    FakeMboxOps ops{};
    ops.pause_step_us = 5000ull;
    proto::SlotRing ring{};

    const uint32_t expected_msg = proto::SlotRing::encode_msg(kTestDmaPhys, 0u);
    /* Wrong channel (channel 1) with same upper bits, then valid channel 8 reply. */
    ops.schedule_event({ops.clock_us + 5000ull, (expected_msg & ~0xfu) | 1u, false, 0u, 0u, 0u, 0u});
    ops.schedule_event({ops.clock_us + 10000ull, expected_msg, true, 0u, 0x80000000u, kTagTemp, 52000u});

    uint32_t req[8] = {32u, 0u, kTagTemp, 8u, 4u, 0u, 0u, 0u};
    proto::TransactionStats stats{};
    CHECK(proto::transact(ops, ring, kTestDmaPhys, req, 8u, proto::kDefaultTimeoutUs, &stats));
    CHECK(stats.discarded == 1u);
    CHECK(req[6] == 52000u);
}

void case_mbox_timeout_and_gencmd_budget() {
    /* TX full timeout */
    {
        FakeMboxOps ops{};
        ops.tx_always_full = true;
        ops.pause_step_us = 25000ull;
        proto::SlotRing ring{};
        proto::TransactionStats stats{};
        uint32_t req[8] = {32u, 0u, kTagTemp, 8u, 4u, 0u, 0u, 0u};
        CHECK(!proto::transact(ops, ring, kTestDmaPhys, req, 8u, proto::kDefaultTimeoutUs, &stats));
        CHECK(stats.tx_timeout && !stats.rx_timeout);
        CHECK(ops.tx_writes == 0u);
    }

    /* Slow 900 ms firmware reply: fails under kDefaultTimeoutUs (500 ms), succeeds under kGencmdTimeoutUs (2000 ms). */
    {
        FakeMboxOps ops{};
        ops.auto_reply = true;
        ops.auto_reply_delay_us = 900000ull;
        ops.auto_reply_val = 42u;
        ops.pause_step_us = 20000ull;
        proto::SlotRing ring{};
        proto::TransactionStats stats{};

        uint32_t req_short[8] = {32u, 0u, kTagGencmd, 8u, 4u, 0u, 0u, 0u};
        CHECK(!proto::transact(ops, ring, kTestDmaPhys, req_short, 8u, proto::kDefaultTimeoutUs, &stats));
        CHECK(stats.rx_timeout);

        /* Drain + rotate slot on retry with kGencmdTimeoutUs. */
        uint32_t req_long[8] = {32u, 0u, kTagGencmd, 8u, 4u, 0u, 0u, 0u};
        proto::TransactionStats stats_long{};
        CHECK(proto::transact(ops, ring, kTestDmaPhys, req_long, 8u, proto::kGencmdTimeoutUs, &stats_long));
        CHECK(req_long[6] == 42u);
        CHECK(!stats_long.rx_timeout);
    }
}

void case_mbox_header_mismatch_rejected() {
    FakeMboxOps ops{};
    ops.auto_reply = true;
    ops.auto_reply_delay_us = 1000ull;
    ops.auto_reply_code = 0x80000001u; /* error response code */
    proto::SlotRing ring{};
    proto::TransactionStats stats{};
    uint32_t req[8] = {32u, 0u, kTagTemp, 8u, 4u, 0u, 0u, 0u};
    CHECK(!proto::transact(ops, ring, kTestDmaPhys, req, 8u, proto::kDefaultTimeoutUs, &stats));
    CHECK(stats.header_mismatch);

    /* Wrong echoed tag must also be rejected even with 0x80000000 response code. */
    ops.auto_reply_code = 0x80000000u;
    ops.auto_reply_tag_override = kTagGencmd;
    uint32_t req2[8] = {32u, 0u, kTagTemp, 8u, 4u, 0u, 0u, 0u};
    CHECK(!proto::transact(ops, ring, kTestDmaPhys, req2, 8u, proto::kDefaultTimeoutUs, &stats));
    CHECK(stats.header_mismatch);
}

void case_thermal_plausible_bounds() {
    CHECK(thermal::is_plausible_temp_millic(static_cast<uint32_t>(-40000)));
    CHECK(thermal::is_plausible_temp_millic(static_cast<uint32_t>(-10000)));
    CHECK(thermal::is_plausible_temp_millic(0u));
    CHECK(thermal::is_plausible_temp_millic(55000u));
    CHECK(thermal::is_plausible_temp_millic(82000u));
    CHECK(thermal::is_plausible_temp_millic(150000u));

    CHECK(!thermal::is_plausible_temp_millic(150001u));
    CHECK(!thermal::is_plausible_temp_millic(200000u));
    CHECK(!thermal::is_plausible_temp_millic(0x7fffffffu));
    CHECK(!thermal::is_plausible_temp_millic(0x80000000u));
    CHECK(!thermal::is_plausible_temp_millic(static_cast<uint32_t>(-40001)));
    CHECK(!thermal::is_plausible_temp_millic(static_cast<uint32_t>(-50000)));
    CHECK(!thermal::is_plausible_temp_millic(0xffffffffu));
}

void case_thermal_reject_implausible_never_throttles() {
    thermal::ThermalWatchdog wd{};

    /* Normal 55 C baseline */
    auto s = wd.step(true, 55000u);
    CHECK(s.temp_valid && !s.implausible && !s.throttled && !s.changed && s.consecutive_failures == 0u);

    /* Implausible high temperature (> 150 C) must be rejected and NEVER throttle. */
    s = wd.step(true, 200000u);
    CHECK(!s.temp_valid && s.implausible && !s.throttled && !s.thermal_hot && !s.fail_safe);
    CHECK(s.consecutive_failures == 1u);

    /* 0xffffffff bus sentinel must be rejected and NEVER throttle. */
    s = wd.step(true, 0xffffffffu);
    CHECK(!s.temp_valid && s.implausible && !s.throttled && s.consecutive_failures == 2u);

    /* Implausible cold temperature (< -40 C) must be rejected and NEVER throttle. */
    s = wd.step(true, static_cast<uint32_t>(-50000));
    CHECK(!s.temp_valid && s.implausible && !s.throttled && s.consecutive_failures == 3u);

    /* Valid read resets failure counter cleanly. */
    s = wd.step(true, 60000u);
    CHECK(s.temp_valid && !s.throttled && s.consecutive_failures == 0u);

    /* Real 82 C trip throttles; an implausible cold read while hot must NOT falsely unthrottle. */
    s = wd.step(true, 82000u);
    CHECK(s.temp_valid && s.thermal_hot && s.throttled && s.changed);
    s = wd.step(true, static_cast<uint32_t>(-60000));
    CHECK(!s.temp_valid && s.implausible && s.thermal_hot && s.throttled && !s.changed);

    /* Real 72 C restores clocks. */
    s = wd.step(true, 72000u);
    CHECK(s.temp_valid && !s.thermal_hot && !s.throttled && s.changed);
}

void case_thermal_failsafe_and_clean_recovery() {
    thermal::ThermalWatchdog wd{};
    CHECK(wd.fail_safe_threshold == 5u);

    /* 1..4 consecutive failed reads do not throttle yet. */
    for (uint32_t i = 1u; i < wd.fail_safe_threshold; ++i) {
        const auto s = wd.step(false, 0u);
        CHECK(!s.temp_valid && !s.implausible && !s.fail_safe && !s.throttled && !s.changed);
        CHECK(s.consecutive_failures == i);
    }

    /* 5th consecutive failure triggers fail-safe throttle. */
    auto s = wd.step(false, 0u);
    CHECK(!s.temp_valid && s.fail_safe && s.throttled && s.changed);
    CHECK(s.consecutive_failures == 5u);

    /* Additional failures stay fail-safe without re-triggering changed. */
    s = wd.step(false, 0u);
    CHECK(s.fail_safe && s.throttled && !s.changed);

    /* Clean recovery on valid 75 C read (not hot beforehand): fail-safe clears, clocks restore. */
    s = wd.step(true, 75000u);
    CHECK(s.temp_valid && !s.fail_safe && !s.thermal_hot && !s.throttled && s.changed);
    CHECK(s.consecutive_failures == 0u);

    /* Pre-existing real thermal throttle (85 C) + 5 consecutive failures + valid 75 C read:
     * fail-safe clears, but real thermal hysteresis keeps throttled=true until <= 72 C. */
    s = wd.step(true, 85000u);
    CHECK(s.thermal_hot && s.throttled);
    for (uint32_t i = 0u; i < wd.fail_safe_threshold; ++i)
        s = wd.step(false, 0u);
    CHECK(s.fail_safe && s.thermal_hot && s.throttled);
    s = wd.step(true, 75000u);
    CHECK(s.temp_valid && !s.fail_safe && s.thermal_hot && s.throttled && !s.changed);
    s = wd.step(true, 72000u);
    CHECK(s.temp_valid && !s.fail_safe && !s.thermal_hot && !s.throttled && s.changed);

    /* Plausible sub-zero temperature (-10 C) recovers cleanly with clamped unsigned telemetry 0. */
    for (uint32_t i = 0u; i < wd.fail_safe_threshold; ++i)
        s = wd.step(false, 0u);
    CHECK(s.fail_safe && s.throttled);
    s = wd.step(true, static_cast<uint32_t>(-10000));
    CHECK(s.temp_valid && s.temp_millic == -10000 && s.temp_millic_u == 0u);
    CHECK(!s.fail_safe && !s.thermal_hot && !s.throttled && s.changed);
}

void case_poller_schedule_and_retry() {
    poller::TelemetryPoller p{};
    p.reset(5u);

    /* Tick 1: both NVMe SMART and immediate first PMIC ADC poll. */
    auto a = p.tick();
    CHECK(a.poll_nvme_smart && a.poll_pmic_adc && !a.retry_pmic_publish);
    /* Suppose status service wasn't registered yet (read_ok=true, published=false). */
    p.on_pmic_result(true, false);

    /* Tick 2: NVMe SMART polls, PMIC ADC does not, but cached PMIC publish retries. */
    a = p.tick();
    CHECK(a.poll_nvme_smart && !a.poll_pmic_adc && a.retry_pmic_publish);
    p.on_pmic_publish_retry(true);

    /* Ticks 3..5: NVMe SMART polls, PMIC idle (already published). */
    for (int i = 0; i < 3; ++i) {
        a = p.tick();
        CHECK(a.poll_nvme_smart && !a.poll_pmic_adc && !a.retry_pmic_publish);
    }

    /* Tick 6 (5 ticks after tick 1): next periodic PMIC ADC poll fires. */
    a = p.tick();
    CHECK(a.poll_nvme_smart && a.poll_pmic_adc && !a.retry_pmic_publish);

    /* PMIC disabled (period=0): NVMe SMART still polls every tick, PMIC never polls. */
    p.reset(0u);
    for (int i = 0; i < 10; ++i) {
        a = p.tick();
        CHECK(a.poll_nvme_smart && !a.poll_pmic_adc && !a.retry_pmic_publish);
    }
}

struct Case {
    const char *name;
    void (*fn)();
};

constexpr Case kCases[] = {
    {"mbox_stale_rx_drain", case_mbox_stale_rx_drain},
    {"mbox_late_reply_discarded", case_mbox_late_reply_discarded},
    {"mbox_wrong_channel_discarded", case_mbox_wrong_channel_discarded},
    {"mbox_timeout_and_gencmd_budget", case_mbox_timeout_and_gencmd_budget},
    {"mbox_header_mismatch_rejected", case_mbox_header_mismatch_rejected},
    {"thermal_plausible_bounds", case_thermal_plausible_bounds},
    {"thermal_reject_implausible_never_throttles", case_thermal_reject_implausible_never_throttles},
    {"thermal_failsafe_and_clean_recovery", case_thermal_failsafe_and_clean_recovery},
    {"poller_schedule_and_retry", case_poller_schedule_and_retry},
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
