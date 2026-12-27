// SPDX-License-Identifier: MIT
// Adapted from Project Malum (MordorMinion, rtc_hym8563.hpp) for Radxa ROCK 5B HYM8563 RTC.
#pragma once
#include <stdint.h>

/* HYM8563 (PCF8563-compatible) BCD UTC real-time clock on RK3588 boards (I2C6 @ 0x51). */
namespace malum::rk3588_rtc {

/* Days since 1970-01-01 for any date in 2000..2099 (every 4th year is a leap year). */
constexpr uint32_t days_since_1970(uint32_t year, uint32_t month, uint32_t day) noexcept {
    constexpr uint16_t before[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    const uint32_t n = year - 2000u;
    return 10957u + n * 365u + (n + 3u) / 4u + before[month - 1u] + ((month > 2u && (n % 4u) == 0u) ? 1u : 0u) +
           day - 1u;
}

template <typename Bus> class Hym8563 {
  public:
    Bus &bus;

    enum class Status : uint8_t { Ok, Stopped, Silent };

    Status read(uint32_t &epoch) noexcept {
        for (uint32_t tries = 0u; tries < 3u; ++tries) {
            uint8_t v[7]{};
            uint8_t again = 0u;
            for (uint8_t i = 0u; i < 7u; ++i) {
                if (!bus.read(kDevice, static_cast<uint8_t>(kSeconds + i), v[i])) return Status::Silent;
            }
            if (!bus.read(kDevice, kSeconds, again)) return Status::Silent;
            if ((v[0] & kLost) != 0u) return Status::Stopped;
            if ((again & 0x7fu) < (v[0] & 0x7fu)) continue; /* rolled over during read */
            const uint32_t second = bcd(v[0], 0x7fu);
            const uint32_t minute = bcd(v[1], 0x7fu);
            const uint32_t hour = bcd(v[2], 0x3fu);
            const uint32_t day = bcd(v[3], 0x3fu);
            const uint32_t month = bcd(v[5], 0x1fu);
            const uint32_t year = bcd(v[6], 0xffu);
            if (second > 59u || minute > 59u || hour > 23u || day < 1u || day > 31u || month < 1u ||
                month > 12u || year > 99u) {
                return Status::Stopped;
            }
            epoch = ((days_since_1970(2000u + year, month, day) * 24u + hour) * 60u + minute) * 60u + second;
            return Status::Ok;
        }
        return Status::Silent;
    }

    bool write(uint32_t epoch) noexcept {
        const uint32_t days = epoch / 86400u;
        const uint32_t seconds = epoch % 86400u;
        if (days < days_since_1970(2000u, 1u, 1u) || days > days_since_1970(2099u, 12u, 31u)) return false;
        uint32_t year = 2000u;
        uint32_t month = 1u;
        while (year < 2099u && days >= days_since_1970(year + 1u, 1u, 1u)) ++year;
        while (month < 12u && days >= days_since_1970(year, month + 1u, 1u)) ++month;
        const uint32_t v[7] = {
            seconds % 60u,
            (seconds / 60u) % 60u,
            seconds / 3600u,
            days - days_since_1970(year, month, 1u) + 1u,
            (days + 4u) % 7u, /* 1970-01-01 was Thursday */
            month,
            year - 2000u,
        };
        bool ok = bus.write(kDevice, kControl, kStop);
        for (uint8_t i = 0u; ok && i < 7u; ++i) {
            const uint8_t enc = static_cast<uint8_t>(((v[i] / 10u) << 4) | (v[i] % 10u));
            ok = bus.write(kDevice, static_cast<uint8_t>(kSeconds + i), enc);
        }
        return bus.write(kDevice, kControl, 0u) && ok;
    }

  private:
    static constexpr uint8_t kDevice = 0x51u;
    static constexpr uint8_t kControl = 0x00u;
    static constexpr uint8_t kStop = 1u << 5;
    static constexpr uint8_t kSeconds = 0x02u;
    static constexpr uint8_t kLost = 1u << 7;

    static constexpr uint32_t bcd(uint8_t value, uint8_t mask) noexcept {
        const uint32_t v = value & mask;
        return ((v & 0xfu) > 9u || (v >> 4) > 9u) ? 1000u : (v >> 4) * 10u + (v & 0xfu);
    }
};

} // namespace malum::rk3588_rtc
