#pragma once

#include <stdint.h>

#include "board_info.hpp"

namespace malum::led {

enum class Mode { Activity, Steady, Off, Invalid };

constexpr Mode mode(const char *arg) noexcept {
    if (!arg) return Mode::Activity;
    auto matches = [arg](const char *name) {
        unsigned i = 0;
        while (name[i] && name[i] == arg[i])
            ++i;
        return name[i] == arg[i];
    };
    if (matches("activity")) return Mode::Activity;
    if (matches("steady")) return Mode::Steady;
    if (matches("off")) return Mode::Off;
    return Mode::Invalid;
}

/* Raspberry Pi revision codes: new format, BCM2712, model 5. Only the
 * 5 B DT specifies this ACT line. Follow pwrbtn's C0/D0 board revision test. */
constexpr bool is_pi5(uint32_t rev) noexcept {
    return (rev & (1u << 23)) && ((rev >> 12) & 15u) == 4u && ((rev >> 4) & 255u) == 0x17u;
}
constexpr uint32_t mux_shift(uint32_t rev) noexcept {
    return board::is_bcm2712_d0(rev) ? 0u : 4u;
}

inline constexpr uint32_t kAct = 1u << 9;
constexpr uint32_t level(uint32_t data, bool high) noexcept {
    return high ? data | kAct : data & ~kAct;
}

/* Each pulse gets a dark and a lit interval, even under continuous traffic.
 * Leave arrivals during the dark interval for the next pulse. */
struct Pulse {
    uint32_t seen, count;
    bool dark;
    bool step(uint32_t seq) noexcept {
        if (dark) {
            dark = false;
            ++count;
        } else {
            if (seen == seq) return false;
            seen = seq;
            dark = true;
        }
        return true;
    }
};

/* Zero-MESI dirty-flag activity indicator: 99.98% of I/Os execute a single Shared-state L1D load
 * instead of a global cross-core atomic ldadd RMW for a 31 Hz LED blinker. */
extern uint32_t io_active;
inline void activity() noexcept {
    if (__builtin_expect(__atomic_load_n(&io_active, __ATOMIC_RELAXED) == 0u, 0))
        __atomic_store_n(&io_active, 1u, __ATOMIC_RELAXED);
}

bool init() noexcept;
uint32_t pulses() noexcept;

} // namespace malum::led
