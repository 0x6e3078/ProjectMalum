// SPDX-License-Identifier: MIT
#pragma once
/* The RK3588: where its devices are. The addresses are those of Linux's rk3588-base.dtsi and, for the PCIe
 * controller, rk3588-extra.dtsi (GPL-2.0+ or MIT, used under MIT: THIRD_PARTY_NOTICES.md). */

#include "platform_helpers.hpp"
#include <stdint.h>

namespace malum::platform {

inline constexpr uint64_t kUart2Base = 0xFEB50000ULL; /* a DesignWare 16550, the serial console */
inline constexpr uint64_t kGicdBase = 0xFE600000ULL;  /* a GIC-600: the distributor, */
inline constexpr uint64_t kGicrBase =
    0xFE680000ULL; /* and a redistributor of 128 KiB for each of the eight cores */
inline constexpr uint64_t kGicItsBase = 0xFE640000ULL;
inline constexpr uint64_t kTimerHz = 24000000ULL;
inline constexpr uint64_t kLowRamEnd = 0xF0000000ULL; /* the devices begin here; more RAM comes after 4 GiB */
inline constexpr uint64_t kRamEnd = 36ULL << 30; /* no board's RAM ends later: MAX_BANK_END in rk3588_ram.c */

/* The PCIe controller with four lanes, "pcie3x4": its registers, which begin with the configuration space of its own port, and
 * where it passes accesses on to devices */
inline constexpr uint64_t kPcie3Dbi = 0xA40000000ULL;
inline constexpr uint64_t kPcie3Window = 0xF0200000ULL;
inline constexpr uint64_t kPcie3WindowBytes = 0xE00000ULL;
inline constexpr uint64_t kPcie3Mem64Window = 0x900000000ULL;
inline constexpr uint64_t kPcie3Mem64WindowBytes = 0x40000000ULL;
/* Memory has the same address for a device behind it as for the processor. Measured: a drive's reads arrive. */
inline constexpr dma_addr_t phys_to_dma(phys_addr_t phys) noexcept {
    return phys;
}

inline constexpr uint64_t kScanoutPhys = 0x41000000ULL; /* two 8 MiB banks before the device tree */

/* Where the loader leaves U-Boot's device tree, outside the kernel's memory */
inline constexpr uint64_t kFirmwareFdtPhys = 0x42000000ULL;
inline constexpr uint64_t kFirmwareFdtMaxBytes = 0x100000u;

/* Memory that macOS never gets, for devices that only have 32-bit addresses: macOS's own may be above 4 GiB. */
inline constexpr uint64_t kDmaPhys = 0x42200000ULL;
inline constexpr uint64_t kDmaBytes = 0xD00000u;

inline constexpr uint64_t kGicdBytes = 0x10000u;
inline constexpr uint32_t kGicdPidr2 = 0xFFE8u; /* bits 7:4: the GIC's version (Arm IHI 0069) */

} // namespace malum::platform
