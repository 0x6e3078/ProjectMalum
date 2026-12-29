// SPDX-License-Identifier: MIT
/* The drivers of the Radxa ROCK 5B: none yet. drivers/experimental/rk3588/rk3588_entry.cpp calls this. */

#include "rk3588_board.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588 {

void start_drivers() noexcept {
    kpi_IOLog("[MALUM-RK3588] Radxa ROCK 5B: no drivers yet\n");
}

void stop_drivers() noexcept {}

} // namespace malum::rk3588
