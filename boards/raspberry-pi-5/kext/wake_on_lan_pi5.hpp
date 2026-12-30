#pragma once
/* Wake on LAN: a power-off by macOS becomes a restart into the listener of stage 1 (stage1_wol.c says how).
 * Off unless `malum_wol=1` is in cmdline.txt or the boot-args. */

#include "display_scanout_ring.hpp"

namespace malum::wol {

/* cmdline.txt wins over the boot-args; there, `2` turns a packed `1` off again. */
constexpr bool wanted(const char *boot_args, const char *cmdline) noexcept {
    const unsigned here = display::ring::digit_arg(cmdline, "malum_wol=", '1', '2');
    return (here ? here : display::ring::digit_arg(boot_args, "malum_wol=", '1', '2')) == 1u;
}

/* "Wake for network access" in System Settings, as the power management root domain knows it. Without an answer the
 * option in cmdline.txt counts alone. */
constexpr bool switched_off(int result, unsigned long value) noexcept {
    return result == 0 && value == 0;
}

/* At startup, only if wanted: maps the place of the note, looks up the Ethernet address and tells macOS that this Mac can
 * wake for network access, so the switch is there without Wi-Fi too. */
void prepare() noexcept;

/* A power-off has begun: looks at the switch. Takes a lock of XNU, so the watchdog must still run. */
void look_at_switch() noexcept;

/* The very last step of a power-off, with everything flushed and stopped. Doesn't return if Wake on LAN is on and the
 * firmware restarts the Pi; otherwise the power-off goes on. */
void before_power_off() noexcept;

} // namespace malum::wol
