// SPDX-License-Identifier: MIT
#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin) by Cosmo; used with permission.
 *
 * Local bring-up diagnostic: a read-only kernel thread that reports timer-wakeup lateness and
 * the GIC-400 / ARM generic-timer state of the CPU it runs on, to diagnose silent desktop
 * freezes that leave no panic. Never writes any GIC or timer register and never reads GICC_IAR.
 */

#include <stdint.h>

namespace malum::freeze_probe {

/* BCM2712 GIC-400 physical base addresses and ARM GICv2 (IHI 0048B) read-only register offsets. */
inline constexpr uint64_t kGicdPhys = 0x107fff9000ULL;
inline constexpr uint64_t kGiccPhys = 0x107fffa000ULL;
inline constexpr uint32_t kGicdMapSize = 0x400u;
inline constexpr uint32_t kGiccMapSize = 0x100u;

inline constexpr uint32_t kGiccCtlr = 0x000u;
inline constexpr uint32_t kGiccPmr = 0x004u;
inline constexpr uint32_t kGiccRpr = 0x014u;
inline constexpr uint32_t kGiccHppir = 0x018u;
inline constexpr uint32_t kGiccApr0 = 0x0d0u;

inline constexpr uint32_t kGicdIsenabler0 = 0x100u;
inline constexpr uint32_t kGicdIspendr0 = 0x200u;
inline constexpr uint32_t kGicdIsactiver0 = 0x300u;

inline constexpr uint32_t kSpuriousIrqId = 1023u;
inline constexpr uint64_t kDefaultTimerFreqHz = 54000000ULL;

inline constexpr uint32_t kSleepMs = 100u;
inline constexpr uint32_t kLateMs = 1000u;
inline constexpr uint32_t kTimerOverdueUs = 20000u;
inline constexpr uint32_t kPublishLoops = 10u;           /* "MalumInterrupts" every second */
inline constexpr uint32_t kMaxEventLogs = 40u;           /* LATE + NOIRQ + TMR lines in total */
inline constexpr uint64_t kReportPeriodUs = 60000000ULL; /* HB summary every 60 s */
inline constexpr uint32_t kNoIrqReads = 3u;
inline constexpr uint32_t kNoIrqGapUs = 2u;

struct Sample {
    uint32_t cpu;
    uint32_t hppir;
    uint32_t isr_i;
    uint32_t rpr;
    uint32_t apr0;
    uint32_t ctlr;
    uint32_t pmr;
    uint32_t active0;
    uint32_t pend0;
    uint32_t enable0;
    uint32_t cntv_ctl;
    uint32_t timer_overdue_us; /* 0 unless the timer is enabled, unmasked and past its deadline */
    bool pending_not_signalled;
};

/* Compute how many microseconds the virtual timer is past its deadline, or 0 if not overdue. */
inline uint32_t compute_timer_overdue_us(uint64_t cntv_ctl, uint64_t cntv_cval, uint64_t cntvct,
                                         uint64_t cntfrq) noexcept {
    if ((cntv_ctl & 3u) != 1u || cntvct <= cntv_cval) return 0u;
    const uint64_t freq = (cntfrq == 0u) ? kDefaultTimerFreqHz : cntfrq;
    const uint64_t delta = cntvct - cntv_cval;
    const uint64_t whole_sec = delta / freq;
    if (whole_sec > 0xffffffffULL / 1000000ULL) return 0xffffffffu;
    const uint64_t rem_ticks = delta % freq;
    const uint64_t us = whole_sec * 1000000ULL + (rem_ticks * 1000000ULL) / freq;
    return (us > 0xffffffffULL) ? 0xffffffffu : static_cast<uint32_t>(us);
}

/* Sample GIC-400 and generic-timer state for the current CPU (caller must mask IRQ/FIQ). */
template <class GicdReg, class GiccReg, class SysRegs, class Delay>
inline void collect_sample(const GicdReg &gicd, const GiccReg &gicc, SysRegs &&sys, Delay &&delay,
                           Sample &s) noexcept {
    s.cpu = static_cast<uint32_t>(sys.mpidr() & 0xffu);

    bool stuck = true;
    uint32_t hppir = kSpuriousIrqId;
    uint32_t isr_i = 0u;
    for (uint32_t i = 0u; i < kNoIrqReads; ++i) {
        hppir = gicc.rd32(kGiccHppir) & 0x3ffu;
        isr_i = static_cast<uint32_t>((sys.isr() >> 7) & 1u);
        if (hppir == kSpuriousIrqId || isr_i != 0u) {
            stuck = false;
            break;
        }
        if (i + 1u < kNoIrqReads) delay(kNoIrqGapUs);
    }
    s.hppir = hppir;
    s.isr_i = isr_i;
    s.pending_not_signalled = stuck;
    s.rpr = gicc.rd32(kGiccRpr);
    s.apr0 = gicc.rd32(kGiccApr0);
    s.ctlr = gicc.rd32(kGiccCtlr);
    s.pmr = gicc.rd32(kGiccPmr);
    s.active0 = gicd.rd32(kGicdIsactiver0);
    s.pend0 = gicd.rd32(kGicdIspendr0);
    s.enable0 = gicd.rd32(kGicdIsenabler0);

    const uint64_t ctl = sys.cntv_ctl();
    const uint64_t cval = sys.cntv_cval();
    const uint64_t now = sys.cntvct();
    const uint64_t freq = sys.cntfrq();
    s.cntv_ctl = static_cast<uint32_t>(ctl & 7u);
    s.timer_overdue_us = compute_timer_overdue_us(ctl, cval, now, freq);
}

/* The "MalumInterrupts" property of MalumPi5Status (OSData, native-endian). tests/pi/irqbench.c reads it. */
struct InterruptStats {
    static constexpr uint32_t kCpus = 4u;
    uint64_t uptime_us;
    struct Cpu {
        uint64_t mode;    /* IRQ_MODE_* in malum-xlate/malum_el2.c: 1 native, 2 relay forced, 4/8/16 checks */
        uint64_t relayed; /* interrupts EL2 had to pass on */
        uint64_t wfi_traps;
        uint64_t irqs; /* sleh_irq entries */
    } cpu[kCpus];
    uint64_t
        usb_lost[2]; /* xHCI interrupts the 50 ms safety net raised again; ~0 = controller has no MSI-X */
    uint64_t noirq, late, overdue; /* Tracker's NOIRQ, LATE and TMR counts */
};
static_assert(sizeof(InterruptStats) == 22u * sizeof(uint64_t));

struct StepResult {
    uint32_t slept_ms;
    uint32_t late_ms;
    uint32_t up_s;
    bool log_late;
    bool log_noirq;
    bool log_tmr;
    bool log_hb;
    uint32_t hb_win_late_max_ms;
    uint32_t hb_win_ovd_max_us;
};

struct Tracker {
    uint32_t loops = 0u;
    uint32_t late = 0u;
    uint32_t noirq = 0u;
    uint32_t tmr = 0u;
    uint32_t events = 0u;
    uint32_t win_late_max_ms = 0u;
    uint32_t win_ovd_max_us = 0u;
    uint64_t last_report_us = 0ULL;

    StepResult step(uint64_t t0_us, uint64_t t1_us, const Sample &s) noexcept {
        StepResult r{};
        const uint64_t slept_us = (t1_us >= t0_us) ? (t1_us - t0_us) : 0ULL;
        const uint64_t slept_ms64 = slept_us / 1000ULL;
        r.slept_ms = (slept_ms64 > 0xffffffffULL) ? 0xffffffffu : static_cast<uint32_t>(slept_ms64);
        r.late_ms = (r.slept_ms > kSleepMs) ? (r.slept_ms - kSleepMs) : 0u;
        r.up_s = static_cast<uint32_t>(t1_us / 1000000ULL);
        ++loops;

        if (r.late_ms > win_late_max_ms) win_late_max_ms = r.late_ms;
        if (s.timer_overdue_us > win_ovd_max_us) win_ovd_max_us = s.timer_overdue_us;

        if (r.late_ms >= kLateMs) {
            ++late;
            if (events < kMaxEventLogs) {
                ++events;
                r.log_late = true;
            }
        }
        if (s.pending_not_signalled) {
            ++noirq;
            if (events < kMaxEventLogs) {
                ++events;
                r.log_noirq = true;
            }
        }
        if (s.timer_overdue_us >= kTimerOverdueUs) {
            ++tmr;
            if (events < kMaxEventLogs) {
                ++events;
                r.log_tmr = true;
            }
        }

        if (t1_us >= last_report_us && (t1_us - last_report_us) >= kReportPeriodUs) {
            last_report_us = t1_us;
            r.log_hb = true;
            r.hb_win_late_max_ms = win_late_max_ms;
            r.hb_win_ovd_max_us = win_ovd_max_us;
            win_late_max_ms = 0u;
            win_ovd_max_us = 0u;
        }
        return r;
    }
};

/* Boot-arg opt-in: malum_hb=1 or pi5_hb=1 enables the probe (default off). */
bool enabled() noexcept;

/* Start the read-only freeze-probe thread if enabled. Returns false if disabled or init failed. */
bool start() noexcept;

} // namespace malum::freeze_probe
