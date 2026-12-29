/*
 * Host unit test driver for drivers/bcm2712/freeze_probe.{hpp,cpp}.
 *
 * Verifies:
 *   1. compute_timer_overdue_us(): disabled, masked, not past deadline, overdue, default freq, clamp
 *   2. collect_sample(): GIC-400 / timer register capture, 3-read NOIRQ detection vs early exit
 *   3. Tracker::step(): LATE / NOIRQ / TMR classification, kMaxEventLogs cap, 60s HB window reset
 *   4. start() / enabled(): default off, malum_hb=1, pi5_hb=1, malum_hb=0 override, map/thread errors
 */

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "freeze_probe.hpp"
#include "apple_usb.hpp"
#include "status_bcm2712.hpp"
#include "trap_census.hpp"
#include "vma2_kpi.hpp"

namespace {

alignas(16384) uint8_t g_fake_gic_page[16384];
bool g_map_fail_gicd = false;
bool g_map_fail_gicc = false;
int g_map_calls = 0;

bool g_has_malum_hb = false;
uint32_t g_malum_hb = 0;
bool g_has_pi5_hb = false;
uint32_t g_pi5_hb = 0;

bool g_thread_create_ok = true;
int g_thread_create_calls = 0;
malum::IOThreadFunc g_last_thread_fn = nullptr;

uint64_t g_fake_uptime_ns = 123000000000ULL;
std::vector<std::string> g_logs;

void reset_runtime_stubs() {
    std::memset(g_fake_gic_page, 0, sizeof(g_fake_gic_page));
    g_map_fail_gicd = false;
    g_map_fail_gicc = false;
    g_map_calls = 0;
    g_has_malum_hb = false;
    g_malum_hb = 0;
    g_has_pi5_hb = false;
    g_pi5_hb = 0;
    g_thread_create_ok = true;
    g_thread_create_calls = 0;
    g_last_thread_fn = nullptr;
    g_fake_uptime_ns = 123000000000ULL;
    g_logs.clear();
}

void write_fake_reg(uint32_t page_offset, uint32_t val) {
    std::memcpy(g_fake_gic_page + page_offset, &val, sizeof(val));
}

struct MockMmio {
    uint32_t regs[0x100]{};
    uint32_t hppir_seq[4]{1023u, 1023u, 1023u, 1023u};
    mutable uint32_t hppir_reads = 0u;

    uint32_t rd32(uint32_t off) const noexcept {
        if (off == malum::freeze_probe::kGiccHppir) {
            const uint32_t idx = (hppir_reads < 4u) ? hppir_reads : 3u;
            ++hppir_reads;
            return hppir_seq[idx];
        }
        return regs[off >> 2];
    }
};

struct MockSysRegs {
    uint64_t mpidr_val = 0x80000002ULL;
    uint64_t isr_seq[4]{0ULL, 0ULL, 0ULL, 0ULL};
    mutable uint32_t isr_reads = 0u;
    uint64_t cntv_ctl_val = 0ULL;
    uint64_t cntv_cval_val = 0ULL;
    uint64_t cntvct_val = 0ULL;
    uint64_t cntfrq_val = 54000000ULL;

    uint64_t mpidr() const noexcept { return mpidr_val; }
    uint64_t isr() const noexcept {
        const uint32_t idx = (isr_reads < 4u) ? isr_reads : 3u;
        ++isr_reads;
        return isr_seq[idx];
    }
    uint64_t cntv_ctl() const noexcept { return cntv_ctl_val; }
    uint64_t cntv_cval() const noexcept { return cntv_cval_val; }
    uint64_t cntvct() const noexcept { return cntvct_val; }
    uint64_t cntfrq() const noexcept { return cntfrq_val; }
};

void test_timer_overdue() {
    using malum::freeze_probe::compute_timer_overdue_us;
    // Disabled (enable=0) or masked (imask=1) -> 0
    assert(compute_timer_overdue_us(0u, 100ULL, 54000000ULL, 54000000ULL) == 0u);
    assert(compute_timer_overdue_us(3u, 100ULL, 54000000ULL, 54000000ULL) == 0u);
    // Enabled and unmasked (ctl & 3 == 1), but not past deadline -> 0
    assert(compute_timer_overdue_us(1u, 500ULL, 500ULL, 54000000ULL) == 0u);
    assert(compute_timer_overdue_us(1u, 600ULL, 500ULL, 54000000ULL) == 0u);
    // 25 ms past deadline at 54 MHz (1,350,000 ticks)
    assert(compute_timer_overdue_us(5u, 1000ULL, 1000ULL + 1350000ULL, 54000000ULL) == 25000u);
    // cntfrq == 0 falls back to 54 MHz
    assert(compute_timer_overdue_us(1u, 0ULL, 540000ULL, 0ULL) == 10000u);
    // Huge delta clamps to UINT32_MAX without uint64 overflow
    assert(compute_timer_overdue_us(1u, 0ULL, 0xffffffffffffffffULL, 54000000ULL) == 0xffffffffu);
}

void test_collect_sample() {
    using namespace malum::freeze_probe;

    // Case 1: Stuck pending IRQ (HPPIR=27 on all 3 reads, ISR_EL1.I=0 on all 3 reads)
    MockMmio gicd{};
    MockMmio gicc{};
    gicd.regs[kGicdIsenabler0 >> 2] = 0x08000000u;
    gicd.regs[kGicdIspendr0 >> 2] = 0x08000000u;
    gicd.regs[kGicdIsactiver0 >> 2] = 0x00000001u;
    gicc.regs[kGiccCtlr >> 2] = 0x1u;
    gicc.regs[kGiccPmr >> 2] = 0xf0u;
    gicc.regs[kGiccRpr >> 2] = 0xa0u;
    gicc.regs[kGiccApr0 >> 2] = 0x2u;
    gicc.hppir_seq[0] = 27u;
    gicc.hppir_seq[1] = 27u;
    gicc.hppir_seq[2] = 27u;

    MockSysRegs sys{};
    sys.mpidr_val = 0x80000003ULL;
    sys.cntv_ctl_val = 5u; // enable=1, imask=0, istatus=1
    sys.cntv_cval_val = 1000ULL;
    sys.cntvct_val = 1000ULL + 1620000ULL; // 30 ms overdue @ 54 MHz

    uint32_t delay_calls = 0u;
    uint32_t delay_total_us = 0u;
    auto delay = [&](uint32_t us) {
        ++delay_calls;
        delay_total_us += us;
    };

    Sample s{};
    collect_sample(gicd, gicc, sys, delay, s);
    assert(s.cpu == 3u);
    assert(s.pending_not_signalled);
    assert(s.hppir == 27u);
    assert(s.isr_i == 0u);
    assert(gicc.hppir_reads == 3u);
    assert(delay_calls == 2u && delay_total_us == 4u);
    assert(s.rpr == 0xa0u && s.apr0 == 0x2u && s.ctlr == 0x1u && s.pmr == 0xf0u);
    assert(s.active0 == 0x1u && s.pend0 == 0x08000000u && s.enable0 == 0x08000000u);
    assert(s.cntv_ctl == 5u && s.timer_overdue_us == 30000u);

    // Case 2: Spurious IRQ (1023) on first read -> immediate exit, not stuck, zero delays
    MockMmio gicc2{};
    gicc2.hppir_seq[0] = kSpuriousIrqId;
    MockSysRegs sys2{};
    delay_calls = 0u;
    Sample s2{};
    collect_sample(gicd, gicc2, sys2, delay, s2);
    assert(!s2.pending_not_signalled);
    assert(s2.hppir == kSpuriousIrqId);
    assert(gicc2.hppir_reads == 1u);
    assert(delay_calls == 0u);

    // Case 3: IRQ signalled on 2nd read (ISR_EL1.I == 1) -> not stuck, 1 delay
    MockMmio gicc3{};
    gicc3.hppir_seq[0] = 27u;
    gicc3.hppir_seq[1] = 27u;
    MockSysRegs sys3{};
    sys3.isr_seq[0] = 0ULL;
    sys3.isr_seq[1] = (1ULL << 7);
    delay_calls = 0u;
    Sample s3{};
    collect_sample(gicd, gicc3, sys3, delay, s3);
    assert(!s3.pending_not_signalled);
    assert(s3.isr_i == 1u);
    assert(gicc3.hppir_reads == 2u);
    assert(delay_calls == 1u);
}

void test_tracker() {
    using namespace malum::freeze_probe;
    Tracker tr{};
    tr.last_report_us = 1000000ULL;

    // Normal 100 ms sleep -> no events, no HB yet
    Sample normal{};
    normal.hppir = kSpuriousIrqId;
    StepResult r1 = tr.step(1000000ULL, 1100000ULL, normal);
    assert(r1.slept_ms == 100u && r1.late_ms == 0u);
    assert(!r1.log_late && !r1.log_noirq && !r1.log_tmr && !r1.log_hb);
    assert(tr.loops == 1u && tr.events == 0u);

    // Trigger LATE (slept 1200ms -> late 1100ms), NOIRQ, and TMR (25000us) simultaneously
    Sample bad{};
    bad.hppir = 27u;
    bad.pending_not_signalled = true;
    bad.timer_overdue_us = 25000u;
    StepResult r2 = tr.step(1100000ULL, 2300000ULL, bad);
    assert(r2.slept_ms == 1200u && r2.late_ms == 1100u);
    assert(r2.log_late && r2.log_noirq && r2.log_tmr && !r2.log_hb);
    assert(tr.late == 1u && tr.noirq == 1u && tr.tmr == 1u && tr.events == 3u);
    assert(tr.win_late_max_ms == 1100u && tr.win_ovd_max_us == 25000u);

    // Hit 60s heartbeat boundary -> emits HB with window maxes and resets them
    StepResult r3 = tr.step(60900000ULL, 61000000ULL, normal);
    assert(r3.log_hb);
    assert(r3.hb_win_late_max_ms == 1100u && r3.hb_win_ovd_max_us == 25000u);
    assert(tr.win_late_max_ms == 0u && tr.win_ovd_max_us == 0u);
    assert(tr.last_report_us == 61000000ULL);

    // Exhaust kMaxEventLogs (40) -> counters still increment, log flags stop firing
    tr.events = kMaxEventLogs - 1u;
    StepResult r4 = tr.step(61000000ULL, 62500000ULL, bad);
    assert(r4.log_late && !r4.log_noirq && !r4.log_tmr);
    assert(tr.events == kMaxEventLogs);
    assert(tr.late == 2u && tr.noirq == 2u && tr.tmr == 2u);
}

void test_start_and_boot_args() {
    using namespace malum::freeze_probe;

    // Default off when neither malum_hb nor pi5_hb is set
    reset_runtime_stubs();
    assert(!enabled());
    assert(!start());
    assert(g_map_calls == 0 && g_thread_create_calls == 0);

    // pi5_hb=1 enables probe
    reset_runtime_stubs();
    g_has_pi5_hb = true;
    g_pi5_hb = 1u;
    write_fake_reg(0x2000u + kGiccHppir, kSpuriousIrqId);
    assert(enabled());
    assert(start());
    assert(g_map_calls == 2 && g_thread_create_calls == 1 && g_last_thread_fn != nullptr);

    // malum_hb=0 explicitly overrides pi5_hb=1
    reset_runtime_stubs();
    g_has_malum_hb = true;
    g_malum_hb = 0u;
    g_has_pi5_hb = true;
    g_pi5_hb = 1u;
    assert(!enabled());
    assert(!start());
    assert(g_map_calls == 0);

    // malum_hb=1 with GIC map failure returns false cleanly
    reset_runtime_stubs();
    g_has_malum_hb = true;
    g_malum_hb = 1u;
    g_map_fail_gicc = true;
    assert(enabled());
    assert(!start());
    assert(g_thread_create_calls == 0);

    // malum_hb=1 with thread creation failure returns false cleanly
    reset_runtime_stubs();
    g_has_malum_hb = true;
    g_malum_hb = 1u;
    g_thread_create_ok = false;
    write_fake_reg(0x2000u + kGiccHppir, kSpuriousIrqId);
    assert(!start());
    assert(g_thread_create_calls == 1);
}

} // namespace

malum::trap_census::Abi malum_trap_census_abi = {};

namespace malum {
uint64_t apple_usb::lost_interrupts(unsigned) noexcept {
    return ~0ULL;
}
bool status::set_object(const char *, OSObject *) noexcept {
    return true;
}
} // namespace malum

extern "C" {
malum::OSData *kpi_OSData_withBytes(const void *, unsigned int) {
    return nullptr;
}
void kpi_OSObject_release(const malum::OSObject *) {}
void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *, size_t) {
    if (fmt) g_logs.emplace_back(fmt);
}

int kpi_PE_parse_boot_argn(const char *name, void *out, int max_len) {
    if (!name || !out || max_len < 4) return 0;
    if (std::strcmp(name, "malum_hb") == 0 && g_has_malum_hb) {
        std::memcpy(out, &g_malum_hb, sizeof(g_malum_hb));
        return 1;
    }
    if (std::strcmp(name, "pi5_hb") == 0 && g_has_pi5_hb) {
        std::memcpy(out, &g_pi5_hb, sizeof(g_pi5_hb));
        return 1;
    }
    return 0;
}

uintptr_t kpi_ml_io_map(uint64_t, uint64_t) {
    ++g_map_calls;
    if (g_map_calls == 1 && g_map_fail_gicd) return 0;
    if (g_map_calls == 2 && g_map_fail_gicc) return 0;
    return reinterpret_cast<uintptr_t>(g_fake_gic_page);
}

void kpi_clock_get_uptime(uint64_t *result) {
    if (result) *result = g_fake_uptime_ns;
}

void kpi_absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) {
    if (result) *result = abstime;
}

void kpi_IOSleep(unsigned int) {}

void *kpi_IOCreateThread(malum::IOThreadFunc fn, void *) {
    ++g_thread_create_calls;
    g_last_thread_fn = fn;
    return g_thread_create_ok ? reinterpret_cast<void *>(0x1) : nullptr;
}

} // extern "C"

int main() {
    test_timer_overdue();
    test_collect_sample();
    test_tracker();
    test_start_and_boot_args();
    std::printf("freeze_probe_driver: all assertions passed\n");
    return 0;
}
