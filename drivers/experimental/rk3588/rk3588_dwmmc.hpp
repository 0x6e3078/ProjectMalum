// SPDX-License-Identifier: MIT
#pragma once
/* Public interface for the RK3588 Synopsys DesignWare dw_mmc microSD storage driver. */

namespace malum::rk3588_dwmmc {

bool register_service() noexcept;
void quiesce() noexcept;

} // namespace malum::rk3588_dwmmc
