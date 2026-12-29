// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

/* From MordorMinion/ProjectMalum (d07dd2f). HYM8563 in UTC, PCF8563 rev. 11.1 pp.10-17.
 * Read or write seconds through years in one access so a carry cannot split the date. */
namespace malum::rtc {

/* Days since 1970 of a date from 2000 to 2099, where every fourth year has a 29 February. */
constexpr uint32_t days_since_1970(uint32_t year, uint32_t month, uint32_t day) noexcept {
    constexpr uint16_t before[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    const uint32_t n = year - 2000u;
    return 10957u + n * 365u + (n + 3u) / 4u + before[month - 1u] + (month > 2u && n % 4u == 0u ? 1u : 0u) +
           day - 1u;
}

template <typename Bus> class Hym8563 {
  public:
    Bus &bus;
    enum class Is { Right, Stopped, Invalid, Silent };

    Is read(uint32_t &epoch) noexcept {
        uint8_t control[1], v[7];
        if (!bus.read(kControl, control)) return Is::Silent;
        if (control[0] & kStop) return Is::Stopped;
        if (!bus.read(kSeconds, v)) return Is::Silent;
        if (v[0] & kLost) return Is::Stopped;
        const uint32_t second = digits(v[0], 0x7fu), minute = digits(v[1], 0x7fu), hour = digits(v[2], 0x3fu),
                       day = digits(v[3], 0x3fu), month = digits(v[5], 0x1fu), year = digits(v[6], 0xffu);
        if (second > 59u || minute > 59u || hour > 23u || day < 1u || day > 31u || month < 1u ||
            month > 12u || year > 99u)
            return Is::Invalid;
        constexpr uint8_t lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        if (day > lengths[month - 1] + unsigned(month == 2 && year % 4 == 0)) return Is::Invalid;
        const uint32_t days = days_since_1970(2000u + year, month, day);
        epoch = ((days * 24u + hour) * 60u + minute) * 60u + second;
        return Is::Right;
    }

    Is wait_second(uint64_t (*now_us)(), void (*sleep_ms)(unsigned)) noexcept {
        uint8_t before[1], now[1];
        if (!bus.read(kSeconds, before)) return Is::Silent;
        if (before[0] & kLost) return Is::Stopped;
        const uint64_t start = now_us();
        for (unsigned i = 0; i < 1200 && now_us() - start < 1200000u; ++i) {
            if (!bus.read(kSeconds, now)) return Is::Silent;
            if (now[0] & kLost) return Is::Stopped;
            if (now[0] != before[0]) return Is::Right;
            sleep_ms(1u);
        }
        return Is::Stopped;
    }

    bool write(uint32_t epoch) noexcept {
        const uint32_t days = epoch / 86400u, seconds = epoch % 86400u;
        if (days < days_since_1970(2000u, 1u, 1u) || days > days_since_1970(2099u, 12u, 31u)) return false;
        uint32_t year = 2000u, month = 1u;
        while (year < 2099u && days >= days_since_1970(year + 1u, 1u, 1u))
            ++year;
        while (month < 12u && days >= days_since_1970(year, month + 1u, 1u))
            ++month;
        const uint32_t v[7] = {seconds % 60u,    seconds / 60u % 60u,
                               seconds / 3600u,  days - days_since_1970(year, month, 1u) + 1u,
                               (days + 4u) % 7u, month,
                               year - 2000u};
        uint8_t date[7];
        for (unsigned i = 0; i < 7; ++i)
            date[i] = static_cast<uint8_t>(v[i] / 10u << 4 | v[i] % 10u);
        // Leave STOP set on a partial update. A later complete write can repair the date.
        const uint8_t stop[] = {kStop}, run[] = {0};
        if (!bus.write(kControl, stop) || !bus.write(kSeconds, date)) return false;
        uint8_t control[1];
        return bus.write(kControl, run) && bus.read(kControl, control) && !(control[0] & kStop);
    }

  private:
    // PCF8563 pp.11,13-14: STOP freezes the counters, VL invalidates the calendar.
    static constexpr uint8_t kControl = 0x00u, kStop = 1u << 5, kSeconds = 0x02u, kLost = 0x80u;

    /* 100 and more for what is no number */
    static constexpr uint32_t digits(uint8_t value, uint8_t mask) noexcept {
        const uint32_t v = value & mask;
        return (v & 0xfu) > 9u ? 1000u : (v >> 4) * 10u + (v & 0xfu);
    }
};

} // namespace malum::rtc
