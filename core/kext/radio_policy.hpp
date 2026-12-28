#pragma once
/* Which Wi-Fi and Bluetooth path a boot takes, and when a failed Wi-Fi transport may restart.
 * No hardware or kernel calls, so tests/radio_policy_driver.cpp covers it on the host. */

#include <stdint.h>

namespace malum::radio {

enum class WifiMode : uint8_t {
    Auto,   /* native driver when firmware was staged, otherwise off with the pins untouched */
    Native, /* malum_wifi=native: same, but reports missing firmware as an error */
    Legacy, /* malum_wifi=legacy: the older en1 driver and the malum-wifi command */
    Off,    /* malum_wifi=off (or 0) */
};

/* Buffer for the malum_wifi boot-arg. XNU stores a numeric value as an integer of the buffer's size and only
 * accepts 1, 2, 4 or 8 bytes there, so 8 is the one size that is safe for both "native" and "0". */
inline constexpr unsigned kWifiArgBytes = 8;

constexpr bool arg_is(const char (&arg)[kWifiArgBytes], const char *word) noexcept {
    for (unsigned i = 0; i < kWifiArgBytes; ++i) {
        if (arg[i] != word[i]) return false;
        if (word[i] == '\0') return true;
    }
    return false;
}

/* `present` is what PE_parse_boot_argn returned. A numeric 0 arrives as zero bytes. */
constexpr WifiMode wifi_mode(bool present, const char (&arg)[kWifiArgBytes]) noexcept {
    if (!present) return WifiMode::Auto;
    if (arg_is(arg, "native")) return WifiMode::Native;
    if (arg_is(arg, "legacy") || arg_is(arg, "cli")) return WifiMode::Legacy;
    if (arg_is(arg, "off") || arg_is(arg, "")) return WifiMode::Off;
    return WifiMode::Auto; /* a typo must not cost the user their Wi-Fi */
}

/* Bluetooth is on unless malum_bt=0. Without a staged HCD it still stays off, see register_bluetooth(). */
constexpr bool bluetooth_wanted(bool present, int value) noexcept {
    return !present || value != 0;
}

/* Restarts of a dead Wi-Fi transport: at most kMaxRestarts in a row, and the count clears once the radio has
 * stayed up for kHealthyUs. A chip that is really gone then costs a few seconds, not a loop. */
class RestartBudget {
  public:
    static constexpr unsigned kMaxRestarts = 3;
    static constexpr uint64_t kHealthyUs = 60000000u;

    constexpr void came_up(uint64_t now_us) noexcept { up_since_us_ = now_us; }

    /* Called when the transport failed. True if another restart is allowed; it is then counted. */
    constexpr bool take(uint64_t now_us) noexcept {
        if (now_us - up_since_us_ >= kHealthyUs) used_ = 0;
        up_since_us_ = now_us;
        if (used_ >= kMaxRestarts) return false;
        ++used_;
        return true;
    }

    constexpr unsigned used() const noexcept { return used_; }

  private:
    uint64_t up_since_us_ = 0;
    unsigned used_ = 0;
};

} // namespace malum::radio
