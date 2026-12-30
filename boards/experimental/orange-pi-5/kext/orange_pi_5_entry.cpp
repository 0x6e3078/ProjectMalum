// SPDX-License-Identifier: MIT
/* The drivers of the Orange Pi 5: Ethernet, clock, HDMI and optional GPU. drivers/experimental/rk3588/rk3588_entry.cpp calls this. */

#include "g610_queue.hpp"
#include "malum_platform.hpp"
#include "rk3588_board.hpp"
#include "rk3588_display.hpp"
#include "rk3588_power_proto.hpp"
#include "rtc_boot.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_gmac {
bool register_ethernet() noexcept;
void quiesce_ethernet() noexcept;
} // namespace malum::rk3588_gmac

namespace malum::rk3588 {
g610::Device *probe_gpu() noexcept;

static void start_gpu() noexcept {
    int enable = 0;
    if (!kpi_PE_parse_boot_argn("malum_mali", &enable, sizeof(enable)) || enable != 1) return;
    auto *gpu = probe_gpu();
    if (!gpu) return;
    if (!g610::start_queues(*gpu)) {
        kpi_IOLog("[MALI] queue setup failed\n");
        return;
    }
    int test = 0;
    if (kpi_PE_parse_boot_argn("malum_mali_test", &test, sizeof(test)) && test == 1 &&
        !g610::selftest(*gpu)) {
        kpi_IOLog("[MALI] service withheld after failed selftest\n");
    } else if (g610::publish(*gpu)) {
        kpi_IOLog("[MALI] MalumRk3588Accelerator v3 registered\n");
        return;
    } else {
        kpi_IOLog("[MALI] service registration failed\n");
    }
    if (!g610::quiesce()) kpi_IOLog("[MALI] shutdown failed\n");
}

void start_drivers() noexcept {
    using namespace rk3588_power;
    kpi_IOLog("[MALUM-RK3588] Orange Pi 5\n");
    if (!rtc::start_clock()) kpi_IOLog("[MALUM-RK3588] RTC not enabled\n");
    start_gpu();
    rk3588_hdmi::start_display(true);
    /* A read from a part of the chip without power can hang the bus. */
    MmioRegion pmu;
    if (!pmu.map(kPmuPhys, 0x10000u)) return;
    const uint32_t on = pmu.rd32(kPmuRepairStatus), idle = pmu.rd32(kPmuIdleStatus);
    if (reachable(kPhp, on, idle) && reachable(kGmac, on, idle))
        (void)rk3588_gmac::register_ethernet(); /* says itself what is wrong */
    else
        kpi_IOLog("[MALUM-RK3588] Ethernet has no power\n");
}

void stop_drivers() noexcept {
    uint64_t daif = 0u;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    if ((daif & 0x80u) != 0u) return; /* after a panic: the driver's lock may never be free */
    if (!g610::quiesce()) kpi_IOLog("[MALI] shutdown failed\n");
    rk3588_hdmi::stop_display();
    rk3588_gmac::quiesce_ethernet();
}

} // namespace malum::rk3588
