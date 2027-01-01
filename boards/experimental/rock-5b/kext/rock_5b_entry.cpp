// SPDX-License-Identifier: MIT
/* The drivers of the Radxa ROCK 5B: read-only NVMe, microSD storage, and USB 2.0 OHCI HID.
 * drivers/experimental/rk3588/rk3588_entry.cpp calls this. */

#include "nvme_drive.hpp"
#include "rk3588_board.hpp"
#include "rk3588_dwmmc.hpp"
#include "rk3588_usb2.hpp"
#include "rk3588_usb3.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588 {

void start_drivers() noexcept {
    kpi_IOLog("[MALUM-RK3588] Radxa ROCK 5B\n");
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
    (void)nvme::shutdown_notify();
}

} // namespace malum::rk3588
