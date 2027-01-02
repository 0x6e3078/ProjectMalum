// SPDX-License-Identifier: MIT
/* From MordorMinion/ProjectMalum (d07dd2f). See docs/clean-room/rk3588-i2c.md. */
#include "rtc_rk3588.hpp"
#include "i2c_rk3588.hpp"
#include "rtc_hym8563.hpp"
#include "vma2_kpi.hpp"

namespace malum::rtc {
namespace {

using Bus = i2c::Master<MmioRegion, kpi_IODelay>;
Bus g_bus{};
Hym8563<Bus> g_chip{g_bus};
I2c6Route g_route = I2c6Route::M3;

bool connect() noexcept {
    MmioRegion ioc, cru;
    if (!ioc.map(i2c::kBusIocPhys, 0x1000u) || !cru.map(i2c::kCruPhys, 0x1000u) ||
        !g_bus.regs.map(i2c::kI2c6Phys, 0x1000u))
        return false;
    if (g_route == I2c6Route::M0) {
        MmioRegion pmu2_ioc;
        if (!pmu2_ioc.map(i2c::kPmu2IocPhys, 0x1000u) || !i2c::connect_i2c6_m0(pmu2_ioc, ioc, cru))
            return false;
    } else if (!i2c::connect_i2c6(ioc, cru)) {
        return false;
    }
    g_bus.init();
    return true;
}

} // namespace

void set_i2c6_route(I2c6Route route) noexcept {
    g_route = route;
}

ChipTime read_chip() noexcept {
    if (!connect()) {
        klog("[MALUM-RTC] cannot configure I2C6\n");
        return {};
    }
    uint32_t epoch = 0;
    using Is = Hym8563<Bus>::Is;
    auto state = g_chip.read(epoch);
    uint64_t at_us = 0;
    if (state == Is::Right) {
        state = g_chip.wait_second(now_usec, kpi_IOSleep);
        at_us = now_usec();
        if (state == Is::Right) state = g_chip.read(epoch);
    }
    switch (state) {
    case Is::Silent:
        klog("[MALUM-RTC] HYM8563 transfer failed (NAK or timeout)\n");
        return {};
    case Is::Stopped:
        klog("[MALUM-RTC] HYM8563 stopped or lost voltage\n");
        break;
    case Is::Invalid:
        klog("[MALUM-RTC] invalid HYM8563 calendar fields\n");
        break;
    case Is::Right:
        return {ChipState::Valid, epoch, at_us};
    }
    return {ChipState::Unset, 0u, 0u};
}

bool store_chip(uint32_t epoch) noexcept {
    if (!g_chip.write(epoch)) {
        klog("[MALUM-RTC] the clock chip did not take %u\n", epoch);
        return false;
    }
    if (g_chip.wait_second(now_usec, kpi_IOSleep) == Hym8563<Bus>::Is::Right) return true;
    klog("[MALUM-RTC] could not confirm a tick after setting %u\n", epoch);
    return false;
}

} // namespace malum::rtc
