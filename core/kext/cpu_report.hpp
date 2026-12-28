#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * CPU operating-point table encoding and IOReport residency publisher for macOS
 * Activity Monitor / Stats (IODeviceTree:/pmgr voltage-states5-sram + IOStateReporter).
 */

#include "cpu_dvfs_governor.hpp"

namespace malum::cpu_report {

/* OSData on IODeviceTree:/pmgr. Firmware supplies ARM rates but no SRAM voltage
 * for each operating point. Zero in the second word means unavailable. */
struct OperatingPoint {
    uint32_t hz;
    uint32_t sram_mv;
};
static_assert(sizeof(OperatingPoint) == 8);

inline bool encode(const dvfs::Table &rates, OperatingPoint *points) noexcept {
    if (!points || rates.count < 2u || rates.count > dvfs::kMaxLevels) return false;
    for (uint32_t i = 0; i < rates.count; ++i) {
        if (!rates.hz[i] || (i && rates.hz[i] <= rates.hz[i - 1u])) return false;
        points[i] = {rates.hz[i], 0u};
    }
    return true;
}

bool start(const dvfs::Table &rates, uint32_t current_hz) noexcept;
void acknowledged(uint32_t hz) noexcept;

} // namespace malum::cpu_report
