// SPDX-License-Identifier: MIT
#pragma once
/* The IORTC of the Orange Pi 5. It reads the board's HYM8563 clock chip at boot and writes back calendar updates from
 * macOS. If the chip holds no valid date, it reports the clock as unset (epoch 0) rather than inventing an older date.
 *
 * From MordorMinion/ProjectMalum (d07dd2f, d2f6a9c). */

#include "rtc_policy.hpp"
#include <stdint.h>

namespace malum::rtc {

struct StartTime {
    enum class From { None, Chip } from;
    uint32_t epoch;
};

/* Accept a chip reading only if it falls in the plausible calendar window; otherwise report None (0). */
constexpr StartTime choose_start(uint32_t chip) noexcept {
    if (epoch_plausible(chip)) return {StartTime::From::Chip, chip};
    return {StartTime::From::None, 0u};
}

bool start_clock() noexcept;

} // namespace malum::rtc
