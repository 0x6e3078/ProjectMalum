// SPDX-License-Identifier: MIT
#pragma once
/* The RK3588: where its devices are. The addresses are those of Linux's rk3588-base.dtsi (GPL-2.0+ or MIT, used under MIT). */

#include <stdint.h>

namespace malum::platform {

inline constexpr uint64_t kUart2Base = 0xFEB50000ULL; /* a DesignWare 16550, the serial console */
inline constexpr uint64_t kGicdBase = 0xFE600000ULL;  /* a GIC-600: the distributor, */
inline constexpr uint64_t kGicrBase =
    0xFE680000ULL; /* and a redistributor of 128 KiB for each of the eight cores */
inline constexpr uint64_t kGicItsBase = 0xFE640000ULL;
inline constexpr uint64_t kTimerHz = 24000000ULL;

/* Where the loader leaves U-Boot's device tree, outside the kernel's memory */
inline constexpr uint64_t kFirmwareFdtPhys = 0x42000000ULL;
inline constexpr uint64_t kFirmwareFdtMaxBytes = 0x100000u;

/* Memory that macOS never gets, for devices that only have 32-bit addresses: macOS's own may be above 4 GiB. */
inline constexpr uint64_t kDmaPhys = 0x42200000ULL;
inline constexpr uint64_t kDmaBytes = 0xD00000u;

inline constexpr uint64_t kGicdBytes = 0x10000u;
inline constexpr uint32_t kGicdPidr2 = 0xFFE8u; /* bits 7:4: the GIC's version (Arm IHI 0069) */

} // namespace malum::platform
