#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

namespace ravyn::wifi_native {

/* Returns true when boot-arg `malum_wifi=native` is explicitly requested. */
bool selected() noexcept;

/* Brings up BCM2712 SDIO2 + CYW43455 with native macOS IO80211/Skywalk/WCL
 * Wi-Fi menu integration using external firmware staged in `/chosen/pi5-wifi-firmware`. */
bool register_wifi() noexcept;

} // namespace ravyn::wifi_native
