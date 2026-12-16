#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* VideoCore pmic_read_adc parser (DA9091 PMIC voltage/current rails).
 * Pure integer arithmetic (no floating point) for -mgeneral-regs-only kext and host tests.
 * Channels are identified by their label and unit; firmware line order is immaterial.
 */

#include <stdint.h>

namespace ravyn::pmic {

inline constexpr const char *rails[] = {
    "VDD_CORE", "3V7_WL_SW", "3V3_SYS", "1V8_SYS", "DDR_VDD2", "DDR_VDDQ", "1V1_SYS",
    "0V8_SW",   "3V3_DAC",   "3V3_ADC", "0V8_AON", "HDMI",     "EXT5V",    "BATT",
};

struct Reading {
    uint32_t uv;
    uint32_t ua;
    bool voltage;
    bool current;

    constexpr bool paired() const noexcept { return voltage && current; }
    constexpr uint64_t microwatts() const noexcept { return (static_cast<uint64_t>(uv) * ua) / 1000000ULL; }
};

/* Parse decimal micro-units without floating point. Require a complete value
 * including its unit suffix, since the mailbox gencmd reply has a fixed buffer. */
inline bool channel(const char *text, const char *rail, char unit, uint32_t &out) noexcept {
    for (const char *line = text; line && *line;) {
        const char *p = line;
        while (*line && *line != '\n')
            ++line;
        if (*line) ++line;
        while (*p == ' ' || *p == '\t')
            ++p;
        const char *name = rail;
        while (*name && *name == *p) {
            ++name;
            ++p;
        }
        if (*name || *p++ != '_' || *p++ != unit || (*p != ' ' && *p != '\t')) continue;
        while (*p == ' ' || *p == '\t')
            ++p;
        const char *kind = unit == 'V' ? "volt(" : "current(";
        while (*kind && *p == *kind) {
            ++kind;
            ++p;
        }
        if (*kind || *p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9')
            ++p;
        if (*p++ != ')' || *p++ != '=' || *p < '0' || *p > '9') return false;

        uint64_t value = 0;
        while (*p >= '0' && *p <= '9') {
            value = value * 10u + static_cast<unsigned>(*p++ - '0');
            if (value > UINT32_MAX / 1000000u) return false;
        }
        uint32_t scale = 1000000u;
        value *= scale;
        if (*p == '.') {
            ++p;
            if (*p < '0' || *p > '9') return false;
            while (*p >= '0' && *p <= '9') {
                scale /= 10u;
                value += static_cast<unsigned>(*p++ - '0') * scale;
            }
        }
        if (*p++ != unit || value > UINT32_MAX) return false;
        while (*p == ' ' || *p == '\t' || *p == '\r')
            ++p;
        if (*p && *p != '\n') return false;
        out = static_cast<uint32_t>(value);
        return true;
    }
    return false;
}

inline Reading read(const char *text, const char *rail) noexcept {
    Reading r{};
    r.voltage = channel(text, rail, 'V', r.uv);
    r.current = channel(text, rail, 'A', r.ua);
    return r;
}

} // namespace ravyn::pmic
