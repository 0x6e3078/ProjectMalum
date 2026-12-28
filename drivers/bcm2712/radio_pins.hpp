#pragma once
/* One lock for the BCM2712 GPIO and pin control registers that several drivers share.
 *
 * WL_ON (bit 28), BT_ON (bit 29) and the power button sit in the same brcmstb-gpio bank and the same pinctrl
 * registers, and Bluetooth starts on its own thread. An unlocked read-modify-write in one driver can undo the
 * other's: a Wi-Fi restart could switch the Bluetooth half of the chip off. The always-on bank has the same
 * problem with the activity LED and the SD card's supply. */

#include "vma2_kpi.hpp"

namespace malum::radio {

/* Allocates the lock. Call once, before the first of these drivers starts. */
void init_pins() noexcept;

/* Replaces the masked bits of one register and returns their previous value. */
uint32_t update_pins(const MmioRegion &region, uint32_t offset, uint32_t mask, uint32_t value) noexcept;

} // namespace malum::radio
