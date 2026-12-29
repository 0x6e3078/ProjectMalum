// SPDX-License-Identifier: MIT
/* The drivers of the Orange Pi 5 Plus: so far the one for an NVMe drive, read-only. drivers/experimental/rk3588/rk3588_entry.cpp calls this. */

#include "nvme_drive.hpp"
#include "rk3588_board.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588 {

void start_drivers() noexcept {
    kpi_IOLog("[MALUM-RK3588] Orange Pi 5 Plus\n");
    if (!nvme::register_nvme()) kpi_IOLog("[MALUM-RK3588] no NVMe drive\n");
}

/* The drive counts a stop without this one as a power failure. */
void stop_drivers() noexcept {
    uint64_t daif = 0u;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    if ((daif & 0x80u) != 0u) return; /* after a panic: the driver's lock may never be free */
    (void)nvme::shutdown_notify();
}

} // namespace malum::rk3588
