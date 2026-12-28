#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "radio_policy.hpp"

namespace malum::wifi_native {

/* The Wi-Fi path the boot-args ask for. Auto (no `malum_wifi`) is the default. */
radio::WifiMode requested_mode() noexcept;

/* Brings up BCM2712 SDIO2 + CYW43455 with native macOS IO80211/Skywalk/WCL
 * Wi-Fi menu integration using external firmware staged in `/chosen/pi5-wifi-firmware`.
 * Without that firmware it returns false before it touches a pin or the SDIO host. */
bool register_wifi() noexcept;

} // namespace malum::wifi_native
