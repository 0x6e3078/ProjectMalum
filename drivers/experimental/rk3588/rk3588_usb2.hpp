// SPDX-License-Identifier: MIT
/* Radxa ROCK 5B (RK3588) USB 2.0 OHCI HID driver entry points. */

#pragma once

namespace malum::rk3588_usb2 {

/* Start the RK3588 USB 2.0 OHCI host controller + HID bridge worker thread.
 * Safe to call once during early kext init; returns false if allocation or thread creation fails. */
bool register_usb2() noexcept;

/* Halt active OHCI DMA schedules prior to PSCI SYSTEM_OFF / SYSTEM_RESET. */
void quiesce() noexcept;

} // namespace malum::rk3588_usb2
