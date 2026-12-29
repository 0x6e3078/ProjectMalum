// SPDX-License-Identifier: MIT
/* Ported from Pectin (github.com/Cosmo/pectin) by Cosmo; used with permission.
 *
 * Freeze probe: one read-only diagnostic thread sleeping 100 ms at a time.
 *
 * What it can show before the machine stops:
 *  - LATE: an IOSleep(100) that returned >= 1 s late, i.e. a timer wakeup that was not delivered
 *    on time (the thread itself did nothing else).
 *  - NOIRQ: on the CPU the thread runs on, the GIC CPU interface reports a pending interrupt
 *    (GICC_HPPIR != 1023) while the core sees no IRQ (ISR_EL1.I == 0) on three reads 2 us apart,
 *    taken with IRQs masked so the interrupt cannot simply have been taken in between.
 *  - TMR: this CPU's virtual timer has been firing (CNTV_CTL enable=1, imask=0, istatus=1) for
 *    more than 20 ms although the thread ran with IRQs unmasked until the sample.
 *  - HB: a summary every 60 s.
 *  - The "MalumInterrupts" property (InterruptStats), every second.
 *
 * Opt-in only (malum_hb=1 or pi5_hb=1) so normal boots pay zero runtime or UART overhead.
 * All GIC-400 registers read here are side-effect free; GICC_IAR is never read.
 */

#include "freeze_probe.hpp"
#include "apple_usb.hpp"
#include "status_bcm2712.hpp"
#include "trap_census.hpp"
#include "vma2_kpi.hpp"

extern "C" malum::trap_census::Abi malum_trap_census_abi;

namespace malum::freeze_probe {

namespace {

MmioRegion g_gicd{};
MmioRegion g_gicc{};

struct AArch64SysRegs {
    uint64_t mpidr() const noexcept {
        uint64_t v = 0;
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST) /* needs EL1 */
        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(v));
#endif
        return v;
    }
    uint64_t isr() const noexcept {
        uint64_t v = 0;
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
        __asm__ volatile("mrs %0, isr_el1" : "=r"(v));
#endif
        return v;
    }
    uint64_t cntv_ctl() const noexcept {
        uint64_t v = 0;
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
        __asm__ volatile("mrs %0, cntv_ctl_el0" : "=r"(v));
#endif
        return v;
    }
    uint64_t cntv_cval() const noexcept {
        uint64_t v = 0;
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
        __asm__ volatile("mrs %0, cntv_cval_el0" : "=r"(v));
#endif
        return v;
    }
    uint64_t cntvct() const noexcept {
        uint64_t v = 0;
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
        __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(v));
#endif
        return v;
    }
    uint64_t cntfrq() const noexcept {
        uint64_t v = 0;
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
#endif
        return v;
    }
};

void sample_this_cpu(Sample &s) noexcept {
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
    uint64_t daif = 0;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    __asm__ volatile("msr daifset, #3" ::: "memory"); /* IRQ + FIQ off: stay on this CPU */
#endif

    collect_sample(g_gicd, g_gicc, AArch64SysRegs{}, udelay, s);

#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
    __asm__ volatile("msr daif, %0" ::"r"(daif) : "memory");
#endif
}

void log_event(const char *what, uint32_t n, uint32_t up_s, uint32_t detail, const Sample &s) noexcept {
    klog("[malum:heartbeat] %s #%u up=%us v=%u cpu=%u hppir=%u isr=%u rpr=%x apr=%x act=%x pend=%x en=%x "
         "ctlr=%x pmr=%x cntv=%x ovd=%uus\n",
         what, n, up_s, detail, s.cpu, s.hppir, s.isr_i, s.rpr, s.apr0, s.active0, s.pend0, s.enable0, s.ctlr,
         s.pmr, s.cntv_ctl, s.timer_overdue_us);
}

/* EL2's counters for one CPU (MALUM_HVC_IRQ_STATS in boards/raspberry-pi-5/boot/malum_el2.c); zeros from an older EL2. */
void read_el2(uint32_t cpu, InterruptStats::Cpu &out) noexcept {
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
    register uint64_t x0 __asm__("x0") = 0x77770020ULL;
    register uint64_t x1 __asm__("x1") = cpu;
    register uint64_t x2 __asm__("x2") = 0u;
    register uint64_t x3 __asm__("x3") = 0u;
    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : : "memory");
    if (x0 != 0u) return;
    out.mode = x1;
    out.relayed = x2;
    out.wfi_traps = x3;
#else
    (void)cpu, (void)out;
#endif
}

void publish_interrupts(const Tracker &t) noexcept {
    InterruptStats st{};
    st.uptime_us = now_usec();
    for (uint32_t i = 0u; i < InterruptStats::kCpus; ++i) {
        read_el2(i, st.cpu[i]);
        st.cpu[i].irqs = __atomic_load_n(&malum_trap_census_abi.irqs[i][0], __ATOMIC_RELAXED);
    }
    st.usb_lost[0] = apple_usb::lost_interrupts(0u);
    st.usb_lost[1] = apple_usb::lost_interrupts(1u);
    st.noirq = t.noirq;
    st.late = t.late;
    st.overdue = t.tmr;
    auto *data = reinterpret_cast<OSObject *>(kpi_OSData_withBytes(&st, sizeof(st)));
    if (!data) return;
    (void)status::set_object("MalumInterrupts", data);
    kpi_OSObject_release(data);
}

void probe_thread(void *) {
    Tracker tracker{};
    tracker.last_report_us = now_usec();
    for (;;) {
        const uint64_t t0 = now_usec();
        kpi_IOSleep(kSleepMs);
        const uint64_t t1 = now_usec();

        Sample s{};
        sample_this_cpu(s);

        const StepResult r = tracker.step(t0, t1, s);
        if (tracker.loops % kPublishLoops == 0u) publish_interrupts(tracker);
        if (r.log_late) log_event("LATE", tracker.late, r.up_s, r.slept_ms, s);
        if (r.log_noirq) log_event("NOIRQ", tracker.noirq, r.up_s, s.hppir, s);
        if (r.log_tmr) log_event("TMR", tracker.tmr, r.up_s, s.timer_overdue_us / 1000u, s);
        if (r.log_hb) {
            klog("[malum:heartbeat] HB up=%us n=%u late=%u noirq=%u tmr=%u win_late=%ums win_ovd=%uus cpu=%u "
                 "hppir=%u isr=%u rpr=%x act=%x pend=%x cntv=%x\n",
                 r.up_s, tracker.loops, tracker.late, tracker.noirq, tracker.tmr, r.hb_win_late_max_ms,
                 r.hb_win_ovd_max_us, s.cpu, s.hppir, s.isr_i, s.rpr, s.active0, s.pend0, s.cntv_ctl);
        }
    }
}

} // namespace

bool enabled() noexcept {
    uint32_t mode = 0u;
    if (kpi_PE_parse_boot_argn("malum_hb", &mode, sizeof(mode))) return mode != 0u;
    if (kpi_PE_parse_boot_argn("pi5_hb", &mode, sizeof(mode))) return mode != 0u;
    return false;
}

bool start() noexcept {
    if (!enabled()) return false;
    if (!g_gicd.map(kGicdPhys, kGicdMapSize) || !g_gicc.map(kGiccPhys, kGiccMapSize)) {
        klog("[malum:heartbeat] GIC map failed -> freeze probe not started\n");
        return false;
    }
    Sample s{};
    sample_this_cpu(s);
    log_event("START", 0u, static_cast<uint32_t>(now_usec() / 1000000ULL), 0u, s);
    if (!kpi_IOCreateThread(probe_thread, nullptr)) {
        klog("[malum:heartbeat] thread create failed\n");
        return false;
    }
    return true;
}

} // namespace malum::freeze_probe
