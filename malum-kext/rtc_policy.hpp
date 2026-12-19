#pragma once

#include <stdint.h>

namespace ravyn::rtc {

enum class Charge { Absent, Invalid, Voltage, Max };

struct ChargeRequest {
    Charge mode;
    uint32_t uv;

    /* Zero means no register write. Both limits must come from firmware. */
    constexpr uint32_t clamp(uint32_t min_uv, uint32_t max_uv) const noexcept {
        if (!min_uv || min_uv > max_uv) return 0;
        if (mode == Charge::Max) return max_uv;
        if (mode != Charge::Voltage || !uv) return 0;
        if (uv < min_uv) return min_uv;
        return uv > max_uv ? max_uv : uv;
    }
};

/* PE_parse_boot_argn coerces bare options to 1 and accepts numeric suffixes.
 * Require one literal assignment in the NUL-terminated PE_boot_args string. */
inline ChargeRequest charge_request(const char *args) noexcept {
    constexpr char name[] = "malum_rtc_charge";
    constexpr ChargeRequest invalid{Charge::Invalid, 0};
    ChargeRequest request{Charge::Absent, 0};
    while (args && *args) {
        if (*args == ' ' || *args == '\t') {
            ++args;
            continue;
        }
        const char *p = args;
        while (*args && *args != ' ' && *args != '\t')
            ++args;
        unsigned i = 0;
        while (name[i] && p != args && *p == name[i]) {
            ++p;
            ++i;
        }
        if (name[i] || (p != args && *p != '=')) continue;
        if (p == args || request.mode != Charge::Absent) return invalid;
        ++p;
        if (args - p == 3 && p[0] == 'm' && p[1] == 'a' && p[2] == 'x') {
            request.mode = Charge::Max;
            continue;
        }
        uint32_t uv = 0;
        for (; p != args; ++p) {
            if (*p < '0' || *p > '9') return invalid;
            const uint32_t digit = *p - '0';
            if (uv > (UINT32_MAX - digit) / 10u) return invalid;
            uv = uv * 10u + digit;
        }
        if (!uv) return invalid;
        request = {Charge::Voltage, uv};
    }
    return request;
}

enum class Battery { Unknown, Low, Good };

constexpr Battery battery_state(bool plausible, uint32_t uv, uint32_t min_uv, bool voltage_ok) noexcept {
    if (!plausible) return Battery::Low;
    if (!voltage_ok || !min_uv) return Battery::Unknown;
    return uv < min_uv ? Battery::Low : Battery::Good;
}

inline constexpr uint32_t kFloorEpoch = 1796083200u;

constexpr bool epoch_plausible(uint32_t epoch) noexcept {
    return epoch >= kFloorEpoch;
}

struct AlarmEnableProp {
    uint32_t value{0u};
    bool published{false};

    constexpr bool wrote(bool ok, uint32_t enable) noexcept {
        if (!ok) return false;
        const uint32_t next = enable & 1u;
        if (published && value == next) return false;
        value = next;
        published = true;
        return true;
    }
};

/* Write-back debounce for setGMTTimeOfDay/setUTCTimeOfDay. timed and NTP retry their adjustments
 * in bursts, and each write is a VideoCore mailbox round trip. Within kWriteDebounceUs of the last
 * write, skip one that lands less than kWriteStepSec from where the RTC already is (the last value
 * written plus the elapsed time, rounded to whole seconds). A real step, such as the first NTP sync
 * or a change in System Settings, is always written. The first write and any after the window are
 * always written. Follows Pectin's WriteLimiter (github.com/Cosmo/pectin, drivers/rtc/rtc_bcm2712.hpp,
 * 3c57ff2) by Cosmo. */
inline constexpr uint64_t kWriteDebounceUs = 5000000ULL;
inline constexpr uint32_t kWriteStepSec = 2u;

struct WriteLimiter {
    bool written{false};
    uint32_t last_epoch{0u};
    uint64_t last_us{0u};

    constexpr bool should_write(uint32_t epoch, uint64_t now_us) const noexcept {
        if (!written || now_us < last_us) return true;
        const uint64_t elapsed_us = now_us - last_us;
        if (elapsed_us >= kWriteDebounceUs) return true;
        const uint64_t predicted = static_cast<uint64_t>(last_epoch) + (elapsed_us + 500000ULL) / 1000000ULL;
        const uint64_t diff = epoch >= predicted ? epoch - predicted : predicted - epoch;
        return diff >= kWriteStepSec;
    }

    constexpr void record(uint32_t epoch, uint64_t now_us) noexcept {
        written = true;
        last_epoch = epoch;
        last_us = now_us;
    }
};

} // namespace ravyn::rtc
