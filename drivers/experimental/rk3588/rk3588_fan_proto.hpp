// SPDX-License-Identifier: MIT AND ISC
#pragma once
/* Pure, host-testable RK3588 TSADC thermal sensor and PWM1 fan controller definitions.
 * Freestanding C++20: no kernel headers, no MMIO, no floating point.
 *
 * Register layouts, clock/reset indices, pinmux mapping, and RK3588 TSADC temperature table
 * follow OpenBSD's ISC-licensed Rockchip drivers and dual-licensed (GPL-2.0+ OR MIT, used under
 * MIT) RK3588 devicetree descriptions:
 *
 *   - OpenBSD sys/dev/fdt/rktemp.c (rev 1.15, SHA-256 5abe1f9a5b38003a37162c90bc76f72fb7059938365371d3c4b5e8148e8a41a3)
 *   - OpenBSD sys/dev/fdt/rkclock.c (rev 1.100, SHA-256 d5dd4100f7b93c6b412351eee1aa6044b50d822e66fadfc90bb8be05bb1e91dd)
 *   - OpenBSD sys/dev/fdt/rkclock_clocks.h (Public Domain, SHA-256 03deeb9593da60884d85c5c7d83e6190776fbfab7066f5ffe62c4e159c8ceecc)
 *   - OpenBSD sys/dev/fdt/rkpinctrl.c (rev 1.18, SHA-256 b12d059eac0c4c062d8e7d726a5ef67ced4bec60969ab07449439a8dcbec5399)
 *
 *     Copyright (c) 2017 Mark Kettenis <kettenis@openbsd.org>
 *     Copyright (c) 2017, 2018 Mark Kettenis <kettenis@openbsd.org>
 *
 *     Permission to use, copy, modify, and distribute this software for any
 *     purpose with or without fee is hereby granted, provided that the above
 *     copyright notice and this permission notice appear in all copies.
 *
 *     THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *     WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *     MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *     ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *     WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *     ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *     OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 *   - OpenBSD sys/dev/fdt/rkpwm.c (rev 1.4, SHA-256 692ccbb0526e274262de4bfceef161e3109802a9bb3bb45156eaddefc1dccb62)
 *
 *     Copyright (c) 2019 Krystian Lewandowski
 *     Copyright (c) 2019 Patrick Wildt <patrick@blueri.se>
 *
 *     Permission to use, copy, modify, and distribute this software for any
 *     purpose with or without fee is hereby granted, provided that the above
 *     copyright notice and this permission notice appear in all copies.
 *
 *     THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *     WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *     MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *     ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *     WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *     ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *     OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 *   - Devicetree descriptions (dual GPL-2.0+ OR MIT, used under MIT):
 *     rk3588-base.dtsi (ioc@fd5f0000, cru@fd7c0000, pwm0..3@fd8b0000, tsadc@fec00000),
 *     rk3588-base-pinctrl.dtsi (pwm1m0_pins: GPIO0_C0 mux 3 pull none),
 *     rk3588-rock-5b-5bp-5t.dtsi (fan: pwm-fan on &pwm1, 50000 ns period, normal polarity).
 */

#include <stdint.h>

namespace malum::rk3588_fan {

/* Physical MMIO base addresses (rk3588-base.dtsi; PMU2_IOC offset 0x4000 from rkpinctrl.c
 * RK3588_PMU2_IOC; PMUCRU offset 0x30000 from rkclock.c RK3588_PMUCRU_CLKSEL_CON). */
inline constexpr uint64_t kPmu2IocPhys = 0xFD5F4000ULL;
inline constexpr uint64_t kCruPhys = 0xFD7C0000ULL;
inline constexpr uint64_t kPmuCruPhys = 0xFD7F0000ULL;
inline constexpr uint64_t kPwm0BankPhys = 0xFD8B0000ULL;
inline constexpr uint64_t kTsadcPhys = 0xFEC00000ULL;

/* Rockchip hiword-masked register write: upper 16 bits hold write-enable mask, lower 16 hold value. */
constexpr uint32_t hiword_update(uint16_t val, uint16_t mask) noexcept {
    return (static_cast<uint32_t>(mask) << 16) | static_cast<uint32_t>(val & mask);
}

/* CRU registers for TSADC clock and soft reset (rkclock.c: RK3588_CRU_CLKSEL_CON(i) = 0x00300 + i*4,
 * RK3588_CRU_SOFTRST_CON(i) = 0x00a00 + i*4, rk3588_clocks[RK3588_CLK_TSADC], rk3588_reset). */
inline constexpr uint32_t kCruClkselCon41 = 0x03A4u;       /* RK3588_CRU_CLKSEL_CON(41) */
inline constexpr uint16_t kCruClkTsadcSelMask = 1u << 8;   /* rk3588_clocks: SEL(8, 8) */
inline constexpr uint16_t kCruClkTsadcSelXin24m = 1u << 8; /* parent[1] = RK3588_XIN24M (24 MHz) */
inline constexpr uint16_t kCruClkTsadcDivMask = 0x00FFu;   /* rk3588_clocks: DIV(7, 0) */
inline constexpr uint16_t kCruClkTsadcDiv2Mhz = 11u;       /* rkclock_div_con: 24 MHz / (11 + 1) = 2 MHz */
inline constexpr uint16_t kCruClkTsadcMask = kCruClkTsadcSelMask | kCruClkTsadcDivMask;
inline constexpr uint16_t kCruClkTsadcVal2Mhz = kCruClkTsadcSelXin24m | kCruClkTsadcDiv2Mhz;

inline constexpr uint32_t kCruSoftrstCon12 = 0x0A30u;  /* RK3588_CRU_SOFTRST_CON(12) */
inline constexpr uint16_t kCruSrstPTsadcBit = 1u << 0; /* rk3588_reset: RK3588_SRST_P_TSADC */
inline constexpr uint16_t kCruSrstTsadcBit = 1u << 1;  /* rk3588_reset: RK3588_SRST_TSADC */
inline constexpr uint16_t kCruSrstTsadcMask = kCruSrstPTsadcBit | kCruSrstTsadcBit;

/* PMUCRU clock select for PWM0..3 (rkclock.c: RK3588_PMUCRU_CLKSEL_CON(2) = 0x30308 from CRU base,
 * i.e. 0x0308 from PMUCRU 0xFD7F0000; rk3588_clocks[RK3588_CLK_PMU1PWM]). */
inline constexpr uint32_t kPmuCruClkselCon2 = 0x0308u;       /* PMUCRU_CLKSEL_CON(2) */
inline constexpr uint16_t kPmuCruClkPwm1SelMask = 3u << 9;   /* rk3588_clocks: SEL(10, 9) */
inline constexpr uint16_t kPmuCruClkPwm1SelXin24m = 2u << 9; /* parent[2] = RK3588_XIN24M (24 MHz) */

/* PMU2_IOC pinmux and pull for GPIO0_C0 -> PWM1_M0 (rk3588-base-pinctrl.dtsi pwm1m0_pins:
 * <0 RK_PC0 3 &pcfg_pull_none>; rkpinctrl.c rk3588_pinctrl: bank=0, idx=RK_PC0=16, mux=3).
 *   IOMUX offset in PMU2_IOC: (idx - 12) / 4 * 0x04 = 0x0004, shift (idx % 4) * 4 = 0, mask 0xF, val 3.
 *   Pull  offset in PMU2_IOC: 0x0024 + (idx / 8) * 0x04 = 0x002C, shift (idx % 8) * 2 = 0, mask 0x3, val 0. */
inline constexpr uint32_t kPmu2IocGpio0CL = 0x0004u; /* rk3588_pinctrl: PMU2_IOC GPIO0C_L */
inline constexpr uint16_t kPmu2IocGpio0C0Mask = 0x000Fu;
inline constexpr uint16_t kPmu2IocGpio0C0Pwm1M0 = 0x0003u;
inline constexpr uint32_t kPmu2IocGpio0CPull = 0x002Cu; /* rk3588_pinctrl: p_base + 0x08 */
inline constexpr uint16_t kPmu2IocGpio0C0PullMask = 0x0003u;
inline constexpr uint16_t kPmu2IocGpio0C0PullNone = 0x0000u; /* rk3588_pull: bias-disable = 0 */

/* TSADC V3 registers (rktemp.c: TSADC_AUTO_CON and TSADC_V3_*). */
inline constexpr uint32_t kTsadcChannels = 7u;                  /* rktemp_attach: rockchip,rk3588-tsadc */
inline constexpr uint32_t kTsadcAutoCon = 0x0004u;              /* TSADC_AUTO_CON (hiword-masked on V3) */
inline constexpr uint16_t kTsadcAutoConAutoEn = 1u << 0;        /* TSADC_AUTO_CON_AUTO_EN */
inline constexpr uint16_t kTsadcAutoConTshutPolarity = 1u << 8; /* TSADC_AUTO_CON_TSHUT_POLARITY */
inline constexpr uint32_t kTsadcV3AutoSrc = 0x000Cu;            /* TSADC_V3_AUTO_SRC (hiword-masked) */
inline constexpr uint32_t kTsadcV3HtIntEn = 0x0014u;            /* TSADC_V3_HT_INT_EN */
inline constexpr uint32_t kTsadcV3GpioEn = 0x0018u;             /* TSADC_V3_GPIO_EN (hiword-masked) */
inline constexpr uint32_t kTsadcV3CruEn = 0x001Cu;              /* TSADC_V3_CRU_EN (hiword-masked) */
inline constexpr uint32_t kTsadcV3HltIntPd = 0x0024u;           /* TSADC_V3_HLT_INT_PD (W1C) */
inline constexpr uint32_t kTsadcV3Data0 = 0x002Cu;              /* TSADC_V3_DATA(0) */
inline constexpr uint32_t kTsadcV3CompInt0 = 0x006Cu;           /* TSADC_V3_COMP_INT(0) */
inline constexpr uint32_t kTsadcV3CompShut0 = 0x010Cu;          /* TSADC_V3_COMP_SHUT(0) */
inline constexpr uint32_t kTsadcV3HightIntDebounce = 0x014Cu;   /* TSADC_V3_HIGHT_INT_DEBOUNCE */
inline constexpr uint32_t kTsadcV3HightTshutDebounce = 0x0150u; /* TSADC_V3_HIGHT_TSHUT_DEBOUNCE */
inline constexpr uint32_t kTsadcV3AutoPeriod = 0x0154u;         /* TSADC_V3_AUTO_PERIOD */
inline constexpr uint32_t kTsadcV3AutoPeriodHt = 0x0158u;       /* TSADC_V3_AUTO_PERIOD_HT */

inline constexpr uint32_t kTsadcAutoPeriodVal = 5000u;                   /* rktemp_attach: 2.5 ms @ 2 MHz */
inline constexpr uint32_t kTsadcDebounceVal = 4u;                        /* rktemp_attach: 4 samples */
inline constexpr int32_t kTsadcHwTshutMilliC = 120000;                   /* rk3588-base.dtsi: hw-tshut-temp */
inline constexpr uint16_t kTsadcAllChMask = (1u << kTsadcChannels) - 1u; /* bits [6:0] */

constexpr uint32_t tsadc_v3_data_reg(uint32_t ch) noexcept {
    return kTsadcV3Data0 + ch * 4u;
}
constexpr uint32_t tsadc_v3_comp_shut_reg(uint32_t ch) noexcept {
    return kTsadcV3CompShut0 + ch * 4u;
}

/* RK3588 ADC code <-> milli-degree C lookup table (rktemp.c: rk3588_temps[]). */
struct TsadcEntry {
    int32_t temp_millic;
    uint32_t code;
};

inline constexpr TsadcEntry kRk3588Temps[] = {
    {-40000, 215u},
    {25000, 285u},
    {85000, 350u},
    {125000, 395u},
};

inline constexpr uint32_t kRk3588TempsCount =
    static_cast<uint32_t>(sizeof(kRk3588Temps) / sizeof(kRk3588Temps[0]));

/* Channel descriptions (rktemp.c: rk3588_names[]). */
inline constexpr const char *const kTsadcChannelNames[kTsadcChannels] = {
    "Top", "CPU (big0)", "CPU (big1)", "CPU (little)", "Center", "GPU", "NPU",
};

/* Plausible operating range for unsigned fan-policy input (0 C .. 125 C). */
inline constexpr int32_t kMinPlausibleTempMilliC = 0;
inline constexpr int32_t kMaxPlausibleTempMilliC = 125000;

/* PWM V2 channel registers (rkpwm.c: PWM_V2_*, rkpwm_set_state).
 * PWM1 sits at +0x10 inside the 0xFD8B0000 PWM0..3 bank (rk3588-base.dtsi: pwm1@fd8b0010). */
inline constexpr uint32_t kPwm1Offset = 0x0010u;
inline constexpr uint32_t kPwmV2Cntr = 0x00u;                 /* PWM_V2_CNTR */
inline constexpr uint32_t kPwmV2Period = 0x04u;               /* PWM_V2_PERIOD */
inline constexpr uint32_t kPwmV2Duty = 0x08u;                 /* PWM_V2_DUTY */
inline constexpr uint32_t kPwmV2Ctrl = 0x0Cu;                 /* PWM_V2_CTRL */
inline constexpr uint32_t kPwmCtrlEnable = 1u << 0;           /* PWM_V2_CTRL_ENABLE */
inline constexpr uint32_t kPwmCtrlContinuous = 1u << 1;       /* PWM_V2_CTRL_CONTINUOUS */
inline constexpr uint32_t kPwmCtrlDutyPositive = 1u << 3;     /* PWM_V2_CTRL_DUTY_POSITIVE */
inline constexpr uint32_t kPwmCtrlInactivePositive = 1u << 4; /* PWM_V2_CTRL_INACTIVE_POSITIVE */

/* PWM1 timing on Radxa ROCK 5B (rk3588-rock-5b-5bp-5t.dtsi: pwms = <&pwm1 0 50000 0>). */
inline constexpr uint32_t kPwmClkHz = 24000000u; /* XIN24M */
inline constexpr uint32_t kPwmPeriodNs = 50000u; /* 20 kHz */
inline constexpr uint32_t kPwmPeriodTicks =
    static_cast<uint32_t>((static_cast<uint64_t>(kPwmClkHz) * kPwmPeriodNs) / 1000000000ULL); /* 1200 */

/* Default Arm clock passed to fanctl::select_mode() so absent malum_fan selects Mode::Pios. */
inline constexpr uint32_t kDefaultArmTargetHz = 2400000000u;

/* ROCK 5B uses a 2-wire PWM fan header with no tachometer wire. Passing 0xFFFFFFFFu to
 * core/kext/fan_control.hpp treats the fan as stopped and permanently latches kFlagStalled
 * (100% duty) after 6 s at any duty >= kStallDuty. Passing kTachStopped (64u) keeps stall
 * detection inactive while remaining below kCalMinRpmLo (600u) so TachCurve is untouched. */
inline constexpr uint32_t kNoTachRpm = 64u;

/* Convert a raw RK3588 TSADC code to milli-degrees C (rktemp.c: rktemp_valid + rktemp_calc_temp).
 * Returns false and sets out_millic = 0 for uninitialized (0) or out-of-range codes. */
constexpr bool tsadc_code_to_millic(uint32_t raw, int32_t &out_millic) noexcept {
    constexpr uint32_t kMinCode = kRk3588Temps[0].code;
    constexpr uint32_t kMaxCode = kRk3588Temps[kRk3588TempsCount - 1u].code;
    if (raw < kMinCode || raw > kMaxCode) {
        out_millic = 0;
        return false;
    }
    if (raw == kMinCode) {
        out_millic = kRk3588Temps[0].temp_millic;
        return true;
    }
    if (raw == kMaxCode) {
        out_millic = kRk3588Temps[kRk3588TempsCount - 1u].temp_millic;
        return true;
    }

    uint32_t i = 1u;
    for (; i < kRk3588TempsCount; ++i) {
        if (raw < kRk3588Temps[i].code) break;
    }
    const int64_t code0 = kRk3588Temps[i - 1u].code;
    const int64_t temp0 = kRk3588Temps[i - 1u].temp_millic;
    const int64_t delta_code = static_cast<int64_t>(kRk3588Temps[i].code) - code0;
    const int64_t delta_temp = static_cast<int64_t>(kRk3588Temps[i].temp_millic) - temp0;
    out_millic = static_cast<int32_t>(temp0 + (static_cast<int64_t>(raw) - code0) * delta_temp / delta_code);
    return true;
}

/* Convert milli-degrees C to an RK3588 TSADC comparator code (rktemp.c: rktemp_calc_code). */
constexpr uint32_t tsadc_millic_to_code(int32_t millic) noexcept {
    if (millic <= kRk3588Temps[0].temp_millic) return kRk3588Temps[0].code;
    if (millic >= kRk3588Temps[kRk3588TempsCount - 1u].temp_millic) {
        return kRk3588Temps[kRk3588TempsCount - 1u].code;
    }

    uint32_t i = 1u;
    for (; i < kRk3588TempsCount; ++i) {
        if (millic < kRk3588Temps[i].temp_millic) break;
    }
    const int64_t code0 = kRk3588Temps[i - 1u].code;
    const int64_t temp0 = kRk3588Temps[i - 1u].temp_millic;
    const int64_t delta_code = static_cast<int64_t>(kRk3588Temps[i].code) - code0;
    const int64_t delta_temp = static_cast<int64_t>(kRk3588Temps[i].temp_millic) - temp0;
    return static_cast<uint32_t>(code0 + (static_cast<int64_t>(millic) - temp0) * delta_code / delta_temp);
}

/* Scale an 8-bit duty cycle (0..255, values >255 clamped) into PWM_V2_DUTY ticks. */
constexpr uint32_t pwm_duty_ticks(uint32_t duty_0_255, uint32_t period_ticks = kPwmPeriodTicks) noexcept {
    if (period_ticks == 0u || duty_0_255 == 0u) return 0u;
    if (duty_0_255 >= 255u) return period_ticks;
    return static_cast<uint32_t>((static_cast<uint64_t>(period_ticks) * duty_0_255 + 127u) / 255u);
}

/* Target PWM_V2_CTRL value for normal polarity (rkpwm.c: rkpwm_set_state).
 * Duty 0 disables the channel; nonzero duty enables continuous mode with DUTY_POSITIVE. */
constexpr uint32_t pwm_ctrl_for_duty(uint32_t duty_0_255) noexcept {
    if (duty_0_255 == 0u) return 0u;
    return kPwmCtrlDutyPositive | kPwmCtrlContinuous | kPwmCtrlEnable;
}

/* Pick the hottest valid temperature across the 7 RK3588 TSADC channels.
 * Returns false if no channel produces a valid reading inside [0 C, 125 C]. */
constexpr bool select_max_temp_millic(const uint32_t raw_codes[kTsadcChannels], uint32_t &out_millic,
                                      uint32_t &out_channel) noexcept {
    bool found = false;
    int32_t best = 0;
    uint32_t best_ch = 0u;

    for (uint32_t ch = 0u; ch < kTsadcChannels; ++ch) {
        int32_t temp = 0;
        if (!tsadc_code_to_millic(raw_codes[ch], temp)) continue;
        if (temp < kMinPlausibleTempMilliC || temp > kMaxPlausibleTempMilliC) continue;
        if (!found || temp > best) {
            found = true;
            best = temp;
            best_ch = ch;
        }
    }

    if (!found) {
        out_millic = 0u;
        out_channel = 0u;
        return false;
    }
    out_millic = static_cast<uint32_t>(best);
    out_channel = best_ch;
    return true;
}

} // namespace malum::rk3588_fan
