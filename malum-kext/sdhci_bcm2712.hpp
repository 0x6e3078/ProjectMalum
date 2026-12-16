#pragma once
/* Clean-room BCM2712 SDHCI v3.0 (microSD) IOBlockStorageDevice driver for macOS 27.2.1. */

namespace ravyn::sdhci {

bool register_service() noexcept;
void root_device_resolved() noexcept;
bool is_online() noexcept;

} // namespace ravyn::sdhci
