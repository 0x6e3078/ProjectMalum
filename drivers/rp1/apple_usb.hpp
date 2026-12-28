#pragma once
/* Apple's own USB stack (AppleUSBXHCIPCI and up) on the two RP1 xHCI controllers.
 * Design and kernelcache facts: docs/APPLE-USB-STACK.md. */

#include <stdint.h>

namespace malum::apple_usb {

/* Boot-arg malum_usb=apple (RP1 MSI-X interrupts) or malum_usb=apple-poll (1 ms polled interrupts).
 * Apple's driver then owns both controllers, so xhci_rp1 must not touch them. Any other value, or none,
 * keeps Malum's own xhci_rp1 driver. */
bool selected() noexcept;

/* Interrupts of xHCI `c` that never arrived and that the watchdog raised by hand. ~0 without MSI-X. */
uint64_t lost_interrupts(unsigned c) noexcept;

} // namespace malum::apple_usb
