#pragma once
/* Apple's own USB stack (AppleUSBXHCIPCI and up) on the two RP1 xHCI controllers.
 * Design and kernelcache facts: docs/APPLE-USB-STACK.md. */

namespace ravyn::apple_usb {

/* Boot-arg malum_usb=apple (RP1 MSI-X interrupts) or malum_usb=apple-poll (1 ms polled interrupts).
 * Apple's driver then owns both controllers, so xhci_rp1 must not touch them. Any other value, or none,
 * keeps Malum's own xhci_rp1 driver. */
bool selected() noexcept;

} // namespace ravyn::apple_usb
