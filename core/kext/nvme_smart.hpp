#pragma once
/* Clean-room NVMe 1.4 SMART / Health Information Log (Log Page 0x02) decoder and refresh policy.
 * Layout follows the NVM Express Base Specification 1.4 (SMART / Health log, 512 bytes).
 * Shared between MalumPi5NVMe registry telemetry and the SMART IOUserClient.
 */

#include <stdint.h>

namespace malum::nvme {

struct SmartHealth {
    bool valid;
    uint8_t critical_warning;
    uint16_t temperature_k;
    uint8_t avail_spare;
    uint8_t avail_spare_thresh;
    uint8_t pct_used;
    uint64_t data_units_read;
    uint64_t data_units_written;
    uint64_t power_cycles;
    uint64_t power_on_hours;
    uint64_t unsafe_shutdowns;
    uint64_t media_errors;
};

namespace detail {
inline constexpr uint16_t smart_le16(const uint8_t *p) noexcept {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}
inline constexpr uint64_t smart_le64(const uint8_t *p) noexcept {
    uint64_t v = 0ULL;
    for (uint32_t i = 0; i < 8u; ++i)
        v |= static_cast<uint64_t>(p[i]) << (i * 8u);
    return v;
}
} // namespace detail

inline constexpr uint32_t temperature_c(uint16_t temp_k) noexcept {
    return temp_k > 273u ? static_cast<uint32_t>(temp_k - 273u) : 0u;
}

inline constexpr SmartHealth decode_smart_log(const uint8_t raw[512]) noexcept {
    SmartHealth out{};
    out.valid = true;
    out.critical_warning = raw[0u];
    out.temperature_k = detail::smart_le16(raw + 1u);
    out.avail_spare = raw[3u];
    out.avail_spare_thresh = raw[4u];
    out.pct_used = raw[5u];
    out.data_units_read = detail::smart_le64(raw + 32u);
    out.data_units_written = detail::smart_le64(raw + 48u);
    out.power_cycles = detail::smart_le64(raw + 112u);
    out.power_on_hours = detail::smart_le64(raw + 128u);
    out.unsafe_shutdowns = detail::smart_le64(raw + 144u);
    out.media_errors = detail::smart_le64(raw + 160u);
    return out;
}

struct SmartRefreshPolicy {
    static constexpr uint32_t kIntervalMs = 60000u;

    uint32_t last_refresh_ms{0u};
    bool has_refreshed{false};
    uint8_t last_critical_warning{0u};
    bool has_warning_state{false};

    constexpr bool should_refresh(uint32_t now_ms) const noexcept {
        if (!has_refreshed) return true;
        return static_cast<uint32_t>(now_ms - last_refresh_ms) >= kIntervalMs;
    }

    constexpr void mark_refreshed(uint32_t now_ms) noexcept {
        last_refresh_ms = now_ms;
        has_refreshed = true;
    }

    constexpr bool warning_changed(uint8_t critical_warning, uint8_t &prev_out) noexcept {
        if (!has_warning_state) {
            prev_out = 0u;
            last_critical_warning = critical_warning;
            has_warning_state = true;
            return critical_warning != 0u;
        }
        prev_out = last_critical_warning;
        if (critical_warning == last_critical_warning) return false;
        last_critical_warning = critical_warning;
        return true;
    }
};

} // namespace malum::nvme
