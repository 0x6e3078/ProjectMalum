// SPDX-License-Identifier: MIT
#pragma once
/* Radxa ROCK 5B (RK3588) PCIe Realtek RTL8125B 2.5GbE driver entry points. */

namespace malum::rk3588_rtl8125 {

/* Probe pcie@fe190000 for RTL8125B, initialize DMA rings, and register BSD ifnet en0 + IORegistry. */
bool register_ethernet() noexcept;

/* Quiesce RTL8125B TX/RX DMA and worker thread prior to PSCI SYSTEM_OFF / SYSTEM_RESET. */
void quiesce() noexcept;

} // namespace malum::rk3588_rtl8125
