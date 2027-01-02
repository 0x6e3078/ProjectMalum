// SPDX-License-Identifier: MIT
/* Host unit tests for RK3588 TSADC thermal sensor, PWM1 helpers, and fanctl::Controller integration.
 * Uses always-active CHECK assertions (never assert()) so checks remain active under -DNDEBUG. */

#include "fan_control.hpp"
#include "rk3588_fan_proto.hpp"

#include <cstdio>
#include <stdint.h>

using namespace malum::rk3588_fan;
namespace fanctl = malum::fanctl;

namespace {

int g_fails = 0;

#define CHECK(cond, ...)                                                                                     \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::printf("FAIL (line %d): ", __LINE__);                                                       \
            std::printf(__VA_ARGS__);                                                                        \
            std::printf("\n");                                                                               \
            ++g_fails;                                                                                       \
        }                                                                                                    \
    } while (0)

void test_hiword_and_register_constants() {
    CHECK(hiword_update(0x0000u, 0x0000u) == 0x00000000u, "zero hiword");
    CHECK(hiword_update(0x0003u, 0x000Fu) == 0x000F0003u, "mux hiword");
    CHECK(hiword_update(0xFFFFu, 0x000Fu) == 0x000F000Fu, "hiword must mask value bits");
    CHECK(hiword_update(0x010Bu, 0x01FFu) == 0x01FF010Bu, "CLK_TSADC hiword");
    CHECK(hiword_update(0x0400u, 0x0600u) == 0x06000400u, "CLK_PMU1PWM hiword");
    CHECK(hiword_update(0x0003u, 0x0003u) == 0x00030003u, "SRST assert hiword");
    CHECK(hiword_update(0x0000u, 0x0003u) == 0x00030000u, "SRST release hiword");

    /* Verify register offsets and bases against OpenBSD rkclock.c / rkpinctrl.c / rktemp.c / rkpwm.c. */
    CHECK(kPmu2IocPhys == 0xFD5F4000ULL, "PMU2_IOC phys");
    CHECK(kCruPhys == 0xFD7C0000ULL, "CRU phys");
    CHECK(kPmuCruPhys == 0xFD7F0000ULL, "PMUCRU phys");
    CHECK(kPwm0BankPhys == 0xFD8B0000ULL, "PWM0..3 bank phys");
    CHECK(kTsadcPhys == 0xFEC00000ULL, "TSADC phys");

    CHECK(kCruClkselCon41 == 0x03A4u, "CRU_CLKSEL_CON(41)");
    CHECK(kCruSoftrstCon12 == 0x0A30u, "CRU_SOFTRST_CON(12)");
    CHECK(kPmuCruClkselCon2 == 0x0308u, "PMUCRU_CLKSEL_CON(2)");
    CHECK(kPmu2IocGpio0CL == 0x0004u, "PMU2_IOC GPIO0C_L");
    CHECK(kPmu2IocGpio0C0Mask == 0x000Fu && kPmu2IocGpio0C0Pwm1M0 == 0x0003u, "GPIO0_C0 PWM1_M0");
    CHECK(kPmu2IocGpio0CPull == 0x002Cu && kPmu2IocGpio0C0PullMask == 0x0003u, "GPIO0_C0 pull");

    CHECK(kPwm1Offset == 0x0010u, "PWM1 offset");
    CHECK(kPwmPeriodTicks == 1200u, "24 MHz * 50 us = 1200 ticks, got %u", kPwmPeriodTicks);

    CHECK(tsadc_v3_data_reg(0u) == 0x002Cu && tsadc_v3_data_reg(6u) == 0x0044u, "TSADC_V3_DATA(0..6)");
    CHECK(tsadc_v3_comp_shut_reg(0u) == 0x010Cu && tsadc_v3_comp_shut_reg(6u) == 0x0124u,
          "TSADC_V3_COMP_SHUT(0..6)");
    CHECK(kTsadcAllChMask == 0x007Fu, "7-channel mask");
    CHECK(kNoTachRpm == fanctl::kTachStopped, "kNoTachRpm matches fanctl::kTachStopped");
}

void test_tsadc_table_and_interpolation() {
    int32_t temp = 999;

    /* Exact rk3588_temps[] endpoints. */
    for (size_t i = 0u; i < kRk3588TempsCount; ++i) {
        CHECK(tsadc_code_to_millic(kRk3588Temps[i].code, temp), "endpoint code %u rejected",
              kRk3588Temps[i].code);
        CHECK(temp == kRk3588Temps[i].temp_millic, "code %u -> %d mC, want %d", kRk3588Temps[i].code, temp,
              kRk3588Temps[i].temp_millic);
        CHECK(tsadc_millic_to_code(kRk3588Temps[i].temp_millic) == kRk3588Temps[i].code,
              "temp %d -> code %u, want %u", kRk3588Temps[i].temp_millic,
              tsadc_millic_to_code(kRk3588Temps[i].temp_millic), kRk3588Temps[i].code);
    }

    /* Interior interpolation check: midpoint between (285, 25000) and (350, 85000):
     * code 317 -> 25000 + (317 - 285) * 60000 / 65 = 25000 + 29538 = 54538 mC. */
    CHECK(tsadc_code_to_millic(317u, temp) && temp == 54538, "code 317 -> %d mC, want 54538", temp);

    /* Strict monotonicity and round-trip across the entire valid code range [215, 395]. */
    int32_t prev = -1000000;
    for (uint32_t code = 215u; code <= 395u; ++code) {
        CHECK(tsadc_code_to_millic(code, temp), "valid code %u failed", code);
        CHECK(temp > prev, "non-monotonic at code %u: %d <= %d", code, temp, prev);
        prev = temp;
        const uint32_t rt = tsadc_millic_to_code(temp);
        const uint32_t diff = rt > code ? rt - code : code - rt;
        CHECK(diff <= 1u, "round-trip code %u -> %d mC -> %u", code, temp, rt);
    }

    /* Reject out-of-range, zero, and garbage codes cleanly. */
    const uint32_t bad_codes[] = {0u, 1u, 100u, 214u, 396u, 512u, 0xFFFu, 0xFFFFu, 0xFFFFFFFFu};
    for (uint32_t raw : bad_codes) {
        temp = 12345;
        CHECK(!tsadc_code_to_millic(raw, temp) && temp == 0, "bad code %u should fail (got temp=%d)", raw,
              temp);
    }

    /* 120 C hardware thermal shutdown threshold: 350 + (120000 - 85000) * 45 / 40000 = 389. */
    CHECK(tsadc_millic_to_code(kTsadcHwTshutMilliC) == 389u, "120 C -> code %u, want 389",
          tsadc_millic_to_code(kTsadcHwTshutMilliC));

    /* Clamping and monotonicity of tsadc_millic_to_code(). */
    CHECK(tsadc_millic_to_code(-100000) == 215u, "below min clamps to 215");
    CHECK(tsadc_millic_to_code(-40000) == 215u, "-40 C -> 215");
    CHECK(tsadc_millic_to_code(125000) == 395u, "125 C -> 395");
    CHECK(tsadc_millic_to_code(200000) == 395u, "above max clamps to 395");
    uint32_t prev_code = 0u;
    for (int32_t t = -50000; t <= 140000; t += 1000) {
        const uint32_t c = tsadc_millic_to_code(t);
        CHECK(c >= prev_code && c >= 215u && c <= 395u, "code(%d)=%u < prev %u", t, c, prev_code);
        prev_code = c;
    }
}

void test_pwm_helpers() {
    CHECK(pwm_duty_ticks(0u) == 0u, "duty 0 -> 0");
    CHECK(pwm_duty_ticks(1u) == 5u, "duty 1 -> %u, want 5", pwm_duty_ticks(1u));
    CHECK(pwm_duty_ticks(127u) == 598u, "duty 127 -> %u, want 598", pwm_duty_ticks(127u));
    CHECK(pwm_duty_ticks(128u) == 602u, "duty 128 -> %u, want 602", pwm_duty_ticks(128u));
    CHECK(pwm_duty_ticks(255u) == 1200u, "duty 255 -> %u, want 1200", pwm_duty_ticks(255u));
    CHECK(pwm_duty_ticks(256u) == 1200u, "duty >255 clamps to period");
    CHECK(pwm_duty_ticks(0xFFFFFFFFu) == 1200u, "duty UINT32_MAX clamps to period");
    CHECK(pwm_duty_ticks(128u, 0u) == 0u, "period 0 -> 0");
    CHECK(pwm_duty_ticks(255u, 0u) == 0u, "period 0 full duty -> 0");
    CHECK(pwm_duty_ticks(255u, 1000u) == 1000u, "custom period full duty");

    uint32_t prev = 0u;
    for (uint32_t d = 0u; d <= 255u; ++d) {
        const uint32_t ticks = pwm_duty_ticks(d);
        CHECK(ticks >= prev && ticks <= kPwmPeriodTicks, "non-monotonic pwm_duty_ticks(%u)=%u", d, ticks);
        prev = ticks;
    }

    CHECK(pwm_ctrl_for_duty(0u) == 0u, "duty 0 disables PWM");
    const uint32_t active_ctrl = kPwmCtrlDutyPositive | kPwmCtrlContinuous | kPwmCtrlEnable;
    CHECK(pwm_ctrl_for_duty(1u) == active_ctrl, "duty 1 ctrl=%#x, want %#x", pwm_ctrl_for_duty(1u),
          active_ctrl);
    CHECK(pwm_ctrl_for_duty(255u) == active_ctrl, "duty 255 ctrl=%#x, want %#x", pwm_ctrl_for_duty(255u),
          active_ctrl);
    CHECK((pwm_ctrl_for_duty(128u) & kPwmCtrlInactivePositive) == 0u, "normal polarity must not invert");
}

void test_select_max_temp() {
    uint32_t temp = 0u;
    uint32_t ch = 99u;

    /* Normal 7-channel array: channel 2 (code 350 -> 85 C) is hottest. */
    const uint32_t normal[kTsadcChannels] = {285u, 310u, 350u, 300u, 290u, 320u, 305u};
    CHECK(select_max_temp_millic(normal, temp, ch), "normal channels failed");
    CHECK(temp == 85000u && ch == 2u, "got temp=%u ch=%u, want 85000 ch=2", temp, ch);

    /* Mix of invalid (0, 0xFFF, 214, 400), valid sub-zero (215 -> -40 C), and valid positive channels. */
    const uint32_t partial[kTsadcChannels] = {0u, 215u, 0xFFFu, 214u, 300u, 400u, 285u};
    int32_t expected_ch4 = 0;
    CHECK(tsadc_code_to_millic(300u, expected_ch4), "code 300 conversion");
    CHECK(select_max_temp_millic(partial, temp, ch), "partial valid channels failed");
    CHECK(temp == static_cast<uint32_t>(expected_ch4) && ch == 4u, "got temp=%u ch=%u, want %d ch=4", temp,
          ch, expected_ch4);

    /* All invalid or below plausible range -> returns false and zeroes outputs. */
    const uint32_t all_bad[kTsadcChannels] = {0u, 100u, 214u, 215u, 250u, 396u, 0xFFFFFFFFu};
    temp = 777u;
    ch = 777u;
    CHECK(!select_max_temp_millic(all_bad, temp, ch), "all-invalid channels must fail");
    CHECK(temp == 0u && ch == 0u, "outputs not zeroed on failure: temp=%u ch=%u", temp, ch);
}

void test_fanctl_integration() {
    /* Boot-arg mode selection with RK3588 stock default clock (2.4 GHz -> pios). */
    CHECK(fanctl::select_mode(nullptr, kDefaultArmTargetHz).mode == fanctl::Mode::Pios, "default -> pios");
    CHECK(fanctl::select_mode("frosty", kDefaultArmTargetHz).mode == fanctl::Mode::Frosty, "frosty");
    CHECK(fanctl::select_mode("quiet", kDefaultArmTargetHz).mode == fanctl::Mode::Quiet, "quiet");
    CHECK(fanctl::select_mode("pios", kDefaultArmTargetHz).mode == fanctl::Mode::Pios, "pios");
    CHECK(fanctl::select_mode("max", kDefaultArmTargetHz).mode == fanctl::Mode::Max, "max");
    const fanctl::ModeChoice bad = fanctl::select_mode("turbo", kDefaultArmTargetHz);
    CHECK(bad.mode == fanctl::Mode::Pios && bad.unknown_arg && !bad.from_arg, "unknown falls back to pios");

    /* Pios mode: 4 s spin-up kick, then steps & hysteresis, running >10 s at >=60 C without false stall. */
    fanctl::Controller ctl{};
    ctl.reset(fanctl::Mode::Pios, false, 0u);
    for (uint32_t t = 0u; t <= 3000u; t += 1000u) {
        const fanctl::Outputs o = ctl.step({t, true, 40000u, kNoTachRpm});
        CHECK(o.duty == fanctl::kFull && (o.flags & fanctl::kFlagSpinUp) != 0u,
              "spin-up t=%u duty=%u flags=%u", t, o.duty, o.flags);
    }
    fanctl::Outputs o = ctl.step({4000u, true, 40000u, kNoTachRpm});
    CHECK(o.duty == 0u && o.flags == 0u, "40 C after spin-up: duty=%u flags=%u", o.duty, o.flags);

    /* Hold 60 C (duty=125 >= kStallDuty) for 10 s: must NOT trip kFlagStalled on tach-less header. */
    for (uint32_t t = 5000u; t <= 15000u; t += 1000u) {
        o = ctl.step({t, true, 60000u, kNoTachRpm});
        CHECK(o.duty == 125u && (o.flags & fanctl::kFlagStalled) == 0u, "pios 60 C t=%u duty=%u flags=%u", t,
              o.duty, o.flags);
    }
    /* Hysteresis: 56 C holds 125, 54.9 C drops to 75, 44.9 C stops fan. */
    o = ctl.step({16000u, true, 56000u, kNoTachRpm});
    CHECK(o.duty == 125u, "pios hysteresis 56 C -> %u, want 125", o.duty);
    o = ctl.step({17000u, true, 54900u, kNoTachRpm});
    CHECK(o.duty == 75u, "pios hysteresis 54.9 C -> %u, want 75", o.duty);
    o = ctl.step({18000u, true, 44900u, kNoTachRpm});
    CHECK(o.duty == 0u, "pios hysteresis 44.9 C -> %u, want 0", o.duty);

    /* 3x consecutive sensor failure (all TSADC channels invalid) -> failsafe 100% duty, then recovery. */
    const uint32_t invalid_raw[kTsadcChannels] = {0u, 0u, 0u, 0u, 0u, 0u, 0u};
    uint32_t temp = 0u, ch = 0u;
    CHECK(!select_max_temp_millic(invalid_raw, temp, ch), "invalid TSADC read");
    o = ctl.step({19000u, false, temp, kNoTachRpm});
    CHECK(o.duty == 0u && (o.flags & fanctl::kFlagTempFail) == 0u, "1st temp fail holds duty");
    o = ctl.step({20000u, false, temp, kNoTachRpm});
    CHECK(o.duty == 0u && (o.flags & fanctl::kFlagTempFail) == 0u, "2nd temp fail holds duty");
    o = ctl.step({21000u, false, temp, kNoTachRpm});
    CHECK(o.duty == fanctl::kFull && (o.flags & fanctl::kFlagTempFail) != 0u,
          "3rd temp fail forces 100%% (duty=%u flags=%u)", o.duty, o.flags);

    const uint32_t valid_raw[kTsadcChannels] = {285u, 285u, 285u, 285u, 285u, 285u, 285u};
    CHECK(select_max_temp_millic(valid_raw, temp, ch) && temp == 25000u, "valid recovery read");
    o = ctl.step({22000u, true, temp, kNoTachRpm});
    CHECK(o.duty == 0u && (o.flags & fanctl::kFlagTempFail) == 0u,
          "recovery clears tempfail (duty=%u flags=%u)", o.duty, o.flags);

    /* Overtemp latch at >= 85 C -> 100%, clears at <= 78 C. */
    o = ctl.step({23000u, true, 85000u, kNoTachRpm});
    CHECK(o.duty == fanctl::kFull && (o.flags & fanctl::kFlagOvertemp) != 0u, "overtemp engage");
    o = ctl.step({24000u, true, 78000u, kNoTachRpm});
    CHECK(o.duty == 250u && (o.flags & fanctl::kFlagOvertemp) == 0u, "overtemp release at 78 C");

    /* Frosty mode: sits at floor (102 >= kStallDuty) for >10 s without tripping stall, ramps on heat. */
    ctl.reset(fanctl::Mode::Frosty, false, 0u);
    for (uint32_t t = 0u; t <= 15000u; t += 1000u)
        o = ctl.step({t, true, 40000u, kNoTachRpm});
    CHECK(o.duty == fanctl::kFrostyFloor && o.flags == 0u, "frosty idle duty=%u flags=%u", o.duty, o.flags);
    o = ctl.step({16000u, true, 65000u, kNoTachRpm});
    CHECK(o.duty > fanctl::kFrostyFloor, "frosty ramps on 65 C load (duty=%u)", o.duty);

    /* Quiet mode: sits at floor (55) when cool, ramps proportionally above 60 C target, no false stall. */
    ctl.reset(fanctl::Mode::Quiet, false, 0u);
    for (uint32_t t = 0u; t <= 15000u; t += 1000u)
        o = ctl.step({t, true, 50000u, kNoTachRpm});
    CHECK(o.duty == fanctl::kQuietFloor && o.flags == 0u, "quiet idle duty=%u flags=%u", o.duty, o.flags);
    for (uint32_t t = 16000u; t <= 26000u; t += 1000u)
        o = ctl.step({t, true, 61000u, kNoTachRpm});
    CHECK(o.duty > fanctl::kQuietFloor && o.duty < fanctl::kFull && (o.flags & fanctl::kFlagStalled) == 0u,
          "quiet 61 C duty=%u flags=%u", o.duty, o.flags);
    for (uint32_t t = 27000u; t <= 35000u; t += 1000u)
        o = ctl.step({t, true, 65000u, kNoTachRpm});
    CHECK(o.duty == fanctl::kFull && (o.flags & fanctl::kFlagStalled) == 0u,
          "quiet 65 C saturated duty=%u flags=%u", o.duty, o.flags);

    /* Max mode: always 255. */
    ctl.reset(fanctl::Mode::Max, false, 0u);
    for (uint32_t t = 0u; t <= 10000u; t += 1000u) {
        o = ctl.step({t, true, 30000u, kNoTachRpm});
        CHECK(o.duty == fanctl::kFull, "max mode t=%u duty=%u", t, o.duty);
    }
}

} // namespace

int main() {
    test_hiword_and_register_constants();
    test_tsadc_table_and_interpolation();
    test_pwm_helpers();
    test_select_max_temp();
    test_fanctl_integration();

    if (g_fails == 0) {
        std::printf("PASS rk3588_fan_host_test\n");
        return 0;
    }
    std::printf("FAILED %d checks\n", g_fails);
    return 1;
}
