#pragma once
/* Pure Radxa ROCK 5B (RK3588) TSADC thermal sensor & PWM1 fan protocol helpers.
 * Shared by rk3588_fan.cpp and C++20 host unit tests.
 *
 * Register maps and conversion tables verified against upstream Linux v6.14 (GPL-2.0):
 *   - drivers/thermal/rockchip_thermal.c (rk3588_tsadc_data, rk3588_code_table)
 *   - drivers/pwm/pwm-rockchip.c (pwm_data_v3: rockchip,rk3328-pwm / rockchip,rk3588-pwm)
 *   - drivers/pinctrl/pinctrl-rockchip.c (PMU2_IOC GPIO0_C0 mux=3 -> PWM1_M0)
 *   - drivers/clk/rockchip/clk-rk3588.c & rst-rk3588.c (CLK_TSADC, CLK_PMU1PWM)
 * and ROCK 5B DTB (u-boot-inindev-v2025.10-rock5b.bin: pwm-fan, pwm@fd8b0010, tsadc@fec00000).
 */

#include <stdint.h>

namespace ravyn::rk3588_thermal {

/* Verified RK3588 physical MMIO bases (ROCK 5B DTB). */
inline constexpr uint64_t kIocPmu2Phys = 0xFD5F4000ULL; /* syscon@fd5f0000 + RK3588_PMU2_IOC_REG (0x4000) */
inline constexpr uint64_t kCruPhys = 0xFD7C0000ULL;
inline constexpr uint64_t kPmuCruPhys = kCruPhys + 0x30000ULL;
inline constexpr uint64_t kPwm0BankPhys = 0xFD8B0000ULL;
inline constexpr uint32_t kPwm1RegOff = 0x0010u; /* pwm1: pwm@fd8b0010 */
inline constexpr uint64_t kTsadcPhys = 0xFEC00000ULL;

constexpr uint32_t hiword_update(uint16_t val, uint16_t mask) noexcept {
    return (static_cast<uint32_t>(mask) << 16) | static_cast<uint32_t>(val & mask);
}

constexpr uint32_t cru_clksel(uint32_t n) noexcept { return 0x0300u + n * 4u; }
constexpr uint32_t cru_clkgate(uint32_t n) noexcept { return 0x0800u + n * 4u; }
constexpr uint32_t cru_softrst(uint32_t n) noexcept { return 0x0A00u + n * 4u; }

/* PMU2_IOC GPIO0C_IOMUX_SEL_L: bank 0 pin 16 (GPIO0_C0), mux 3 = PWM1_M0.
 * Linux pinctrl-rockchip.c: offset 0x10 + (0x4000 - 0x0C) = 0x4004 -> +0x04 inside PMU2_IOC. */
inline constexpr uint32_t kPmu2IocGpio0cSelL = 0x0004u;
inline constexpr uint16_t kGpio0c0Pwm1M0Val = 0x0003u;
inline constexpr uint16_t kGpio0c0MuxMask = 0x000Fu;

/* Rockchip PWM v3 (rockchip,rk3588-pwm / pwm_data_v3) register offsets inside channel base. */
inline constexpr uint32_t kPwmCntrOff = 0x00u;
inline constexpr uint32_t kPwmPeriodOff = 0x04u;
inline constexpr uint32_t kPwmDutyOff = 0x08u;
inline constexpr uint32_t kPwmCtrlOff = 0x0Cu;

inline constexpr uint32_t kPwmEnable = 1u << 0;
inline constexpr uint32_t kPwmContinuous = 1u << 1;
inline constexpr uint32_t kPwmDutyPositive = 1u << 3;
inline constexpr uint32_t kPwmInactiveNegative = 0u << 4;
inline constexpr uint32_t kPwmOutputLeft = 0u << 5;
inline constexpr uint32_t kPwmLockEn = 1u << 6;
inline constexpr uint32_t kPwmPolarityMask = (1u << 3) | (1u << 4);
inline constexpr uint32_t kPwmActiveCtrl =
    kPwmEnable | kPwmContinuous | kPwmDutyPositive | kPwmInactiveNegative | kPwmOutputLeft;

/* ROCK 5B DTB pwm-fan: period = 50,000 ns (20 kHz).
 * Clocking CLK_PMU1PWM from xin24m (24 MHz) yields exact period = 24,000,000 / 20,000 = 1200 ticks. */
inline constexpr uint32_t kPwmClkHz = 24000000u;
inline constexpr uint32_t kPwmPeriodNs = 50000u;
inline constexpr uint32_t kPwmPeriodTicks = 1200u;

/* Map 0..255 fan duty (fan_control.hpp) to PWM duty ticks (0..period_ticks). */
constexpr uint32_t pwm_duty_ticks(uint32_t duty_0_255, uint32_t period_ticks = kPwmPeriodTicks) noexcept {
    if (duty_0_255 == 0u || period_ticks == 0u) return 0u;
    if (duty_0_255 >= 255u) return period_ticks;
    return static_cast<uint32_t>((static_cast<uint64_t>(duty_0_255) * period_ticks + 127u) / 255u);
}

/* RK3588 TSADC v4/v8 registers (drivers/thermal/rockchip_thermal.c). */
inline constexpr uint32_t kTsadcAutoCon = 0x0004u;
inline constexpr uint32_t kTsadcAutoSrcCon = 0x000Cu;
inline constexpr uint32_t kTsadcHtIntEn = 0x0014u;
inline constexpr uint32_t kTsadcHshutGpioIntEn = 0x0018u;
inline constexpr uint32_t kTsadcHshutCruIntEn = 0x001Cu;
inline constexpr uint32_t kTsadcIntPd = 0x0024u;
inline constexpr uint32_t kTsadcHshutPd = 0x0028u;
inline constexpr uint32_t kTsadcHighIntDebounce = 0x014Cu;
inline constexpr uint32_t kTsadcHighTshutDebounce = 0x0150u;
inline constexpr uint32_t kTsadcAutoPeriod = 0x0154u;
inline constexpr uint32_t kTsadcAutoPeriodHt = 0x0158u;
inline constexpr uint32_t kTsadcChannels = 7u; /* top, big0, big1, little, center, gpu, npu */
inline constexpr uint32_t kTsadcDataMask = 0x1FFu;
inline constexpr uint32_t kTsadcAutoPeriodTime = 5000u; /* 2.5 ms @ 2 MHz CLK_TSADC */
inline constexpr uint32_t kTsadcDebounceCount = 4u;
inline constexpr int32_t kTsadcHwTshutMilliC = 120000; /* DTB rockchip,hw-tshut-temp = 120 C */

constexpr uint32_t tsadc_data_reg(uint32_t chn) noexcept { return 0x002Cu + chn * 4u; }
constexpr uint32_t tsadc_comp_shut_reg(uint32_t chn) noexcept { return 0x010Cu + chn * 4u; }

struct TsadcPoint {
    uint32_t code;
    int32_t millic;
};

/* Exact rk3588_code_table[] from Linux v6.14 rockchip_thermal.c (ADC_INCREMENT, 9-bit). */
inline constexpr TsadcPoint kRk3588TsadcTable[] = {
    {0u, -40000},
    {215u, -40000},
    {285u, 25000},
    {350u, 85000},
    {395u, 125000},
    {kTsadcDataMask, 125000},
};

/* Convert raw 9-bit RK3588 TSADC reading to milli-degrees C. Returns false on out-of-range/unready code. */
constexpr bool tsadc_code_to_millic(uint32_t raw, int32_t &out_millic) noexcept {
    const uint32_t code = raw & kTsadcDataMask;
    if (code < kRk3588TsadcTable[1].code || code >= kTsadcDataMask) return false;
    constexpr uint32_t kLen = static_cast<uint32_t>(sizeof(kRk3588TsadcTable) / sizeof(kRk3588TsadcTable[0]));
    for (uint32_t i = 1u; i < kLen; ++i) {
        if (code <= kRk3588TsadcTable[i].code) {
            const uint32_t c0 = kRk3588TsadcTable[i - 1u].code;
            const uint32_t c1 = kRk3588TsadcTable[i].code;
            const int32_t t0 = kRk3588TsadcTable[i - 1u].millic;
            const int32_t t1 = kRk3588TsadcTable[i].millic;
            if (c1 <= c0) {
                out_millic = t0;
                return true;
            }
            const int64_t num = static_cast<int64_t>(t1 - t0) * static_cast<int64_t>(code - c0);
            out_millic = static_cast<int32_t>(t0 + num / static_cast<int64_t>(c1 - c0));
            return true;
        }
    }
    return false;
}

/* Convert target temperature (milli-degrees C) to 9-bit RK3588 TSADC code for hardware TSHUT programming. */
constexpr uint32_t tsadc_millic_to_code(int32_t millic) noexcept {
    constexpr uint32_t kLast =
        static_cast<uint32_t>(sizeof(kRk3588TsadcTable) / sizeof(kRk3588TsadcTable[0])) - 2u;
    if (millic <= kRk3588TsadcTable[1].millic) return kRk3588TsadcTable[1].code;
    if (millic >= kRk3588TsadcTable[kLast].millic) return kRk3588TsadcTable[kLast].code;
    for (uint32_t i = 1u; i < kLast; ++i) {
        const int32_t t0 = kRk3588TsadcTable[i].millic;
        const int32_t t1 = kRk3588TsadcTable[i + 1u].millic;
        if (millic >= t0 && millic <= t1 && t1 > t0) {
            const uint32_t c0 = kRk3588TsadcTable[i].code;
            const uint32_t c1 = kRk3588TsadcTable[i + 1u].code;
            const int64_t num = static_cast<int64_t>(c1 - c0) * static_cast<int64_t>(millic - t0);
            return static_cast<uint32_t>(c0 + num / static_cast<int64_t>(t1 - t0));
        }
    }
    return kTsadcDataMask;
}

} // namespace ravyn::rk3588_thermal
