/* SPDX-License-Identifier: MIT */
#pragma once
/* RK3588 PMU power-domain reachability checks for PHP and GMAC. */

#include <stdint.h>

namespace malum::rk3588_power {

/* TRM Part 1 Table 1-1 p.18 (PMU base), pp.1185-1186 (PMU_BIU_IDLE_STS0), pp.1264-1265 (PMU_BISR_STS4). */
inline constexpr uint32_t kPmuPhys = 0xFD8D0000u;
inline constexpr uint32_t kPmuIdleStatus = 0x8120u;   /* PMU_BIU_IDLE_STS0: 0 = not idle, 1 = idle */
inline constexpr uint32_t kPmuRepairStatus = 0x8290u; /* PMU_BISR_STS4: 1 = power up and repair complete */

inline constexpr uint32_t kRepairPhp = 1u << 20;
inline constexpr uint32_t kRepairGmac = 1u << 21;
inline constexpr uint32_t kIdlePhp = 1u << 21;

struct Domain {
    uint32_t repair_mask;
    uint32_t idle_mask;
};

/* PD_GMAC is nested inside PD_PHP (Table 7-2 p.1268) and sits behind BIU_PHP (Table 7-1 p.1096),
 * so reaching GMAC requires both power domains repaired and BIU_PHP not idle. */
inline constexpr Domain kPhp{kRepairPhp, kIdlePhp};
inline constexpr Domain kGmac{kRepairPhp | kRepairGmac, kIdlePhp};

constexpr bool reachable(Domain domain, uint32_t repair_status, uint32_t idle_status) noexcept {
    return (repair_status & domain.repair_mask) == domain.repair_mask &&
           (idle_status & domain.idle_mask) == 0u;
}

} // namespace malum::rk3588_power
