#pragma once
/* Clean-room BCM2712 SDHCI v3.0 (microSD) IOBlockStorageDevice driver for macOS 27.2.1. */

#include "irq_wait.hpp"

namespace malum::sdhci {

bool register_service() noexcept;
/* Transfers sleep until the controller interrupts instead of polling it (malum_sd_irq). */
bool enable_interrupt() noexcept;
WaitStats wait_stats() noexcept;
void root_device_resolved() noexcept;
bool is_online() noexcept;

} // namespace malum::sdhci
