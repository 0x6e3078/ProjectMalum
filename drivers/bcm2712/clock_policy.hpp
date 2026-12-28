#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Pure ARM/V3D clock target and thermal-throttle policy (no kernel dependencies).
 * Shared between vc_mailbox.cpp (boot targets, thermal watchdog, DVFS ceiling) and
 * the host unit tests (tests/test_cpu_dvfs.py / tests/cpu_dvfs_driver.cpp).
 */

#include <stdint.h>

namespace malum::mbox::clock_policy {

inline constexpr uint32_t kThermalSafeArmHz = 2400000000u;
inline constexpr uint32_t kThermalSafeV3dHz = 800000000u;
inline constexpr uint32_t kThermalHighMilliC = 82000u;
inline constexpr uint32_t kThermalLowMilliC = 72000u;

struct Rates {
    uint32_t arm, v3d;
};

struct Range {
    uint32_t low, high;

    /* MHz request -> Hz clamped to firmware [low, high]. Done in 64 bits so huge values never wrap. */
    constexpr uint32_t from_mhz(uint32_t mhz) const noexcept {
        const uint64_t hz = static_cast<uint64_t>(mhz) * 1000000ull;
        const uint32_t ceiling = high ? high : 0xffffffffu;
        return hz >= ceiling ? ceiling : hz < low ? low : static_cast<uint32_t>(hz);
    }
};

/* A zero boot option requests the firmware maximum (e.g. 3100 MHz when overclocked in config.txt).
 * A zero in a later update leaves that clock alone. */
struct Policy {
    Range arm, v3d;
    Rates requested;

    constexpr void start(Rates mhz) noexcept {
        requested = {arm.high, v3d.high};
        update(mhz);
    }

    constexpr void update(Rates mhz) noexcept {
        if (mhz.arm) requested.arm = arm.from_mhz(mhz.arm);
        if (mhz.v3d) requested.v3d = v3d.from_mhz(mhz.v3d);
    }

    /* Effective ceiling: configured target, capped to 2400/800 MHz while thermally throttled. */
    constexpr Rates limits(bool hot) const noexcept {
        Rates hz = requested;
        if (hot && hz.arm > kThermalSafeArmHz) hz.arm = kThermalSafeArmHz;
        if (hot && hz.v3d > kThermalSafeV3dHz) hz.v3d = kThermalSafeV3dHz;
        return hz;
    }

    static constexpr bool throttled(bool hot, uint32_t milli_c) noexcept {
        return hot ? milli_c > kThermalLowMilliC : milli_c >= kThermalHighMilliC;
    }

    /* Zero in the result represents a read/no-write. Only the governor may move
     * the ARM PLL while it owns it, even during thermal transitions. */
    constexpr Rates writes(bool hot, bool governed, bool change_arm, bool change_v3d) const noexcept {
        const Rates cap = limits(hot);
        return {change_arm && !governed ? cap.arm : 0u, change_v3d ? cap.v3d : 0u};
    }
};

} // namespace malum::mbox::clock_policy
