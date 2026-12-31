// SPDX-License-Identifier: MIT
#pragma once
/* Ampere Altra. No address of a device is here: they come from the machine's ACPI tables, and the packer hands them to the drivers in
 * the Apple device tree (altra_boot_data.py). */

#include "platform_helpers.hpp"
#include <stdint.h>

namespace malum::platform {

/* Neoverse N1 has 48-bit physical addresses (Arm 100616), and the Altra's RAM is far above 1 TiB. */
inline constexpr uint64_t kPhysicalEnd = 1ULL << 48;

/* Memory has the same address for a PCI Express device as for the processor. Measured: a drive's reads arrive. */
inline constexpr dma_addr_t phys_to_dma(phys_addr_t phys) noexcept {
    return phys;
}

} // namespace malum::platform
