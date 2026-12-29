// SPDX-License-Identifier: MIT
#include "watchdog_bcm2712.hpp"

#include "boot_device.hpp"
#include "irq_kernel.hpp"
#include "vma2_kpi.hpp"

namespace malum::watchdog {

namespace {

Watchdog<MmioRegion> g_dog;
bool g_started = false;

void interrupt(OSObject *, void *, IOService *, int) noexcept {
    g_dog.interrupt();
}

/* Nothing here may allocate: that can wait for memory. The log lines are for measuring; both gaps stay far below
 * the limits on a healthy Pi. */
void feed(void *) noexcept {
    uint32_t told_interrupt = 2000u, told_thread = kThreadPeriodMs + 2000u;
    for (;;) {
        kpi_IOSleep(kThreadPeriodMs); /* first: arm() comes after this thread's creation */
        g_dog.thread();
        const uint32_t irq = g_dog.interrupt_gap_ms(), thread = g_dog.thread_gap_ms();
        if (irq > told_interrupt || thread > told_thread) {
            klog("[malum:watchdog] longest gap: interrupt %u ms of 15000, thread %u ms of 120000\n", irq,
                 thread);
            if (irq > told_interrupt) told_interrupt = irq;
            if (thread > told_thread) told_thread = thread;
        }
    }
}

/* What is missing, or null. The countdown starts last, once the interrupt has arrived. */
const char *start_all() noexcept {
    if (!g_dog.power.map(kPowerPhys, 0x28u) || !g_dog.timer.map(kTimerPhys, 0x1cu)) return "no registers";
    g_dog.schedule(1000u);
    IOService *nub = take_interrupt("/arm-io/watchdog", 0, interrupt, nullptr);
    if (!nub) return "no interrupt in the device tree";
    if (relay_spi(kIntId, true))
        for (uint32_t ms = 0u; ms < 100u && g_dog.interrupts() == 0u; ++ms)
            kpi_IOSleep(1u);
    const char *missing = nullptr;
    if (g_dog.interrupts() == 0u)
        missing = "its interrupt doesn't arrive";
    else if (!kpi_IOCreateThread(feed, nullptr))
        missing = "no thread";
    if (missing) {
        give_back_interrupt(nub, 0);
        return missing;
    }
    g_dog.arm();
    return nullptr;
}

} // namespace

void start() noexcept {
    if (__atomic_exchange_n(&g_started, true, __ATOMIC_ACQ_REL)) return; /* XNU can look for the disk again */
    const char *off = nullptr;
    if (has_word(kpi_PE_boot_args(), "malum_watchdog=0") ||
        has_word(bootdev::firmware_cmdline(), "malum_watchdog=0"))
        off = "malum_watchdog=0";
    else
        off = start_all();
    if (off)
        klog("[malum:watchdog] off (%s): a frozen Pi stays frozen\n", off);
    else
        klog("[malum:watchdog] on: a frozen Pi restarts after 15 seconds\n");
}

void stop() noexcept {
    g_dog.stop();
    udelay(1000u); /* a core that is about to refill is done by then */
}

} // namespace malum::watchdog
