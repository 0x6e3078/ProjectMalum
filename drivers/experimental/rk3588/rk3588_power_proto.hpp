/* SPDX-License-Identifier: MIT */
#pragma once
/* RK3588 PMU power-domain reachability checks for PHP, GMAC, PCIe, USB, and SDIO/SDMMC. */

#include <stdint.h>

namespace malum::rk3588_power {

/* TRM Part 1 Table 1-1 p.18 (PMU base), pp.1185-1186 (PMU_BIU_IDLE_STS0), pp.1264-1265 (PMU_BISR_STS4). */
inline constexpr uint32_t kPmuPhys = 0xFD8D0000u;
inline constexpr uint32_t kPmuIdleStatus = 0x8120u;   /* PMU_BIU_IDLE_STS0: 0 = not idle, 1 = idle */
inline constexpr uint32_t kPmuRepairStatus = 0x8290u; /* PMU_BISR_STS4: 1 = power up and repair complete */

inline constexpr uint32_t kRepairPhp = 1u << 20;
inline constexpr uint32_t kRepairGmac = 1u << 21;
inline constexpr uint32_t kRepairPcie = 1u << 22;
inline constexpr uint32_t kRepairUsb = 1u << 25;  /* PMU_BISR_STS4 p.1264: PD_USB */
inline constexpr uint32_t kRepairSdio = 1u << 26; /* PMU_BISR_STS4 p.1264: PD_SDIO (SDMMC) */
inline constexpr uint32_t kIdlePhp = 1u << 21;
inline constexpr uint32_t kIdleUsb = 1u << 20; /* PMU_BIU_IDLE_STS0 p.1186: BIU_USB */

struct Domain {
    uint32_t repair_mask;
    uint32_t idle_mask;
};

/* PD_GMAC is nested inside PD_PHP (Table 7-2 p.1268) and sits behind BIU_PHP (Table 7-1 p.1096),
 * so reaching GMAC requires both power domains repaired and BIU_PHP not idle. */
inline constexpr Domain kPhp{kRepairPhp, kIdlePhp};
inline constexpr Domain kGmac{kRepairPhp | kRepairGmac, kIdlePhp};
/* The same for PD_PCIE, which has the controllers with four and two lanes (Table 7-1 p.1096, Table 7-2 p.1268). */
inline constexpr Domain kPcie{kRepairPhp | kRepairPcie, kIdlePhp};
/* PD_USB (USB 2.0 EHCI/OHCI and USB 3.0 controllers) sits behind BIU_USB (pp.1186, 1264). */
inline constexpr Domain kUsb{kRepairUsb, kIdleUsb};
/* PD_SDIO holds the SDMMC microSD host (0xfe2c0000); PMU_BISR_STS4[26] reports power/repair (p.1264). */
inline constexpr Domain kSdio{kRepairSdio, 0u};

constexpr bool reachable(Domain domain, uint32_t repair_status, uint32_t idle_status) noexcept {
    return (repair_status & domain.repair_mask) == domain.repair_mask &&
           (idle_status & domain.idle_mask) == 0u;
}

/* The PCIe controller with four lanes has power and its clock after a start on the Orange Pi 5 Plus, but is held in reset until the
 * boot loader starts it, and then a read of its registers never comes back (measured with U-Boot, before and after `pci enum`).
 * TRM Part 1 p.184, CRU_SOFTRST_CON32: bit 13, resetn_pcie_4l_power_up, 1 = in reset. */
inline constexpr uint32_t kCruPhys = 0xFD7C0000u;
inline constexpr uint32_t kCruSoftReset32 = 0x0A80u;
inline constexpr uint32_t kPcie4lInReset = 1u << 13;

constexpr bool pcie_started(uint32_t repair_status, uint32_t idle_status, uint32_t soft_reset_32) noexcept {
    return reachable(kPcie, repair_status, idle_status) && (soft_reset_32 & kPcie4lInReset) == 0u;
}

} // namespace malum::rk3588_power
