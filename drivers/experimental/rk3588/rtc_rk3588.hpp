// SPDX-License-Identifier: MIT
#pragma once
/* The boot probe owns I2C6 until publication. Only the single store worker uses it afterwards. */
#include <stdint.h>

namespace malum::rtc {

enum class ChipState : uint8_t {
    Absent, /* bus unavailable or chip did not acknowledge */
    Unset,  /* chip answered, but lost power or holds no valid date */
    Valid,  /* chip answered and is ticking with a calendar date */
};

struct ChipTime {
    ChipState state;
    uint32_t epoch; /* valid when state == Valid */
    uint64_t at_us; /* the uptime at which this second began */
};
enum class I2c6Route : uint8_t {
    M3, /* GPIO4_B0/B1 (Orange Pi 5 default) */
    M0, /* GPIO0_C7/D0 via PMU2_IOC + BUS_IOC (Radxa ROCK 5B) */
};

void set_i2c6_route(I2c6Route route) noexcept;
ChipTime read_chip() noexcept;
bool store_chip(uint32_t epoch) noexcept;

} // namespace malum::rtc
