// SPDX-License-Identifier: MIT
/* The drivers of the Orange Pi 5: Ethernet and clock. drivers/experimental/rk3588/rk3588_entry.cpp calls this. */

#include "malum_platform.hpp"
#include "rk3588_board.hpp"
#include "rk3588_power_proto.hpp"
#include "rtc_boot.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_gmac {
bool register_ethernet() noexcept;
void quiesce_ethernet() noexcept;
} // namespace malum::rk3588_gmac

namespace malum::rk3588 {

void start_drivers() noexcept {
    using namespace rk3588_power;
    kpi_IOLog("[MALUM-RK3588] Orange Pi 5\n");
    if (!rtc::start_clock()) kpi_IOLog("[MALUM-RK3588] RTC not enabled\n");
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
    rk3588_gmac::quiesce_ethernet();
}

} // namespace malum::rk3588
