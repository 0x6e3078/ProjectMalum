// SPDX-License-Identifier: MIT
/* The drivers of the Radxa ROCK 5B: HYM8563 RTC (I2C6_M0), read-only NVMe, microSD storage, USB 2.0 OHCI HID, and USB 3.0 xHCI.
 * drivers/experimental/rk3588/rk3588_entry.cpp calls this. */

#include "nvme_drive.hpp"
#include "rk3588_board.hpp"
#include "rk3588_dwmmc.hpp"
#include "rk3588_fan.hpp"
#include "rk3588_usb2.hpp"
#include "rk3588_usb3.hpp"
#include "rtc_boot.hpp"
#include "rtc_rk3588.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588 {

void start_drivers() noexcept {
    kpi_IOLog("[MALUM-RK3588] Radxa ROCK 5B\n");
    rtc::set_i2c6_route(rtc::I2c6Route::M0);
    if (!rtc::start_clock()) kpi_IOLog("[MALUM-RK3588] RTC not enabled\n");
    if (!rk3588_fan::start_fan()) kpi_IOLog("[MALUM-RK3588] fan controller not enabled\n");
    if (!nvme::register_nvme()) kpi_IOLog("[MALUM-RK3588] no NVMe drive\n");
    (void)rk3588_dwmmc::register_service();
    (void)rk3588_usb2::register_usb2();
}

/* The drive counts a stop without this one as a power failure. */
void stop_drivers() noexcept {
    uint64_t daif = 0u;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    if ((daif & 0x80u) != 0u) return; /* after a panic: locks/DMA state may not be safe to touch */
    rk3588_usb3::quiesce();
    rk3588_usb2::quiesce();
    rk3588_dwmmc::quiesce();
    rk3588_fan::quiesce();
    (void)nvme::shutdown_notify();
}

} // namespace malum::rk3588
