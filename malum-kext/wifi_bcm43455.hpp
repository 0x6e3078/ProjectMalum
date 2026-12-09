#pragma once

#include <stdint.h>

namespace ravyn::wifi {

// Initialize BCM2712 SDIO2, probe the onboard CYW43455 (0x4345) backplane and
// ARM CR4 / SDIO / D11 cores, register the RavynPi5WiFi IOService + UserClient
// (for userspace firmware streaming, RF scanning, and WPA2-PSK association),
// and prepare native BSD en1 attachment once firmware boots.
bool register_wifi() noexcept;
bool is_ready() noexcept;

} // namespace ravyn::wifi
