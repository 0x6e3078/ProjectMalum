// SPDX-License-Identifier: MIT
/* Radxa ROCK 5B (RK3588) TSADC thermal sensor and PWM1 fan controller entry points. */

#pragma once

namespace malum::rk3588_fan {

/* Initialize RK3588 TSADC (7 channels, 120 C hardware shutdown) and PWM1 (GPIO0_C0 / PWM1_M0,
 * 20 kHz), apply the initial 4 s 100% spin-up kick, and start the polling worker thread.
 * Returns false if MMIO mapping or worker thread creation fails. */
bool start_fan() noexcept;

/* Stop the fan polling worker thread cleanly prior to PSCI SYSTEM_OFF / SYSTEM_RESET.
 * Safe to call even if start_fan() failed or was never called. */
void quiesce() noexcept;

} // namespace malum::rk3588_fan
