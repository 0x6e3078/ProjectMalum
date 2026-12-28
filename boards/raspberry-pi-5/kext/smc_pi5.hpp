#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* Native AppleSMC + Apple Silicon IOHIDEventService thermal sensors for Raspberry Pi 5 / CM5.
 *
 * Exposes live BCM2712 hardware telemetry (SoC/GPU die temperature, NVMe SMART temperature,
 * DA9091 PMIC VDD_CORE voltage/current, and RP1 PWM1 cooling fan RPM) through both standard
 * macOS monitoring interfaces:
 *   1. `MalumPi5SMC` (AppleSMC subclass) + `MalumPi5SMCClient` (IOUserClient, selector 2)
 *   2. `MalumPi5ThermalSensor` (IOHIDEventService, usage 0xFF00/0x0005, kIOHIDEventTypeTemperature)
 */

namespace malum::smc {

bool start() noexcept;

} // namespace malum::smc
