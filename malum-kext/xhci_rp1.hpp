#pragma once
/* Clean-room RP1 Synopsys DWC3 / USB 3.0 xHCI Host Controller & Native macOS IOHIDDevice
 * Keyboard/Mouse Driver for Project Malum (Raspberry Pi 5 / BCM2712 + RP1). */

namespace ravyn::xhci {

bool register_usb() noexcept;
/* Halt/restart path only: halt both controllers (RS off, wait HCH) and leave them offline. */
void quiesce() noexcept;

}  // namespace ravyn::xhci
