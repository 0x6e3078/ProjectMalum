// SPDX-License-Identifier: MIT AND ISC
/* Radxa ROCK 5B (RK3588) TSADC thermal sensor and PWM1 fan controller driver.
 *
 * Configures CRU/PMUCRU clocks, TSADC resets, and PMU2_IOC GPIO0_C0 -> PWM1_M0 pinmux per OpenBSD
 * rkclock.c and rkpinctrl.c (ISC), initializes the 7-channel RK3588 TSADC per OpenBSD rktemp.c
 * (ISC), and drives PWM1 (0xFD8B0010, 20 kHz) per OpenBSD rkpwm.c (ISC) using Malum's shared
 * fan policy in core/kext/fan_control.hpp (MIT). Full upstream notices are in rk3588_fan_proto.hpp
 * and THIRD_PARTY_NOTICES.md.
 */

#include <stdint.h>

#include "fan_control.hpp"
#include "malum_platform.hpp"
#include "rk3588_fan.hpp"
#include "rk3588_fan_proto.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_fan {
namespace {

static_assert(kNoTachRpm == fanctl::kTachStopped,
              "kNoTachRpm must match fanctl::kTachStopped to keep stall detection off on 2-wire PWM");

constexpr uint32_t kSleepSliceMs = 50u;
constexpr uint32_t kSleepSlicesPerPoll = fanctl::kPollMs / kSleepSliceMs;
constexpr uint32_t kQuiescePollMs = 2u;
constexpr uint32_t kQuiesceMaxPolls = 150u; /* 300 ms bounded wait for 50 ms sleep slices */

MmioRegion g_pwm_bank{};
MmioRegion g_tsadc{};
fanctl::Controller g_ctl{};
uint32_t g_applied_duty = 0xFFFFFFFFu;
bool g_started = false;
bool g_stopping = false;
bool g_worker_running = false;

/* Program PWM1 strictly per OpenBSD rkpwm_set_state() (normal polarity, 20 kHz @ 24 MHz). */
void apply_pwm_duty(uint32_t duty) noexcept {
    if (!g_pwm_bank.valid()) return;
    if (duty > fanctl::kFull) duty = fanctl::kFull;

    const uint32_t ctrl_off = kPwm1Offset + kPwmV2Ctrl;
    const uint32_t stop_bits = kPwmCtrlEnable | kPwmCtrlContinuous;
    uint32_t ctrl = g_pwm_bank.rd32(ctrl_off) & ~stop_bits;
    g_pwm_bank.wr32(ctrl_off, ctrl);

    if (duty == 0u) {
        g_applied_duty = 0u;
        return;
    }

    const uint32_t ticks = pwm_duty_ticks(duty, kPwmPeriodTicks);
    g_pwm_bank.wr32(kPwm1Offset + kPwmV2Period, kPwmPeriodTicks);
    g_pwm_bank.wr32(kPwm1Offset + kPwmV2Duty, ticks);

    ctrl &= ~(kPwmCtrlInactivePositive | kPwmCtrlDutyPositive);
    ctrl |= kPwmCtrlDutyPositive;
    g_pwm_bank.wr32(ctrl_off, ctrl);

    ctrl |= stop_bits;
    g_pwm_bank.wr32(ctrl_off, ctrl);
    g_applied_duty = duty;
}

bool read_max_temp(uint32_t &out_millic, uint32_t &out_channel) noexcept {
    if (!g_tsadc.valid()) {
        out_millic = 0u;
        out_channel = 0u;
        return false;
    }
    uint32_t raw[kTsadcChannels] = {};
    for (uint32_t ch = 0u; ch < kTsadcChannels; ++ch)
        raw[ch] = g_tsadc.rd32(tsadc_v3_data_reg(ch));
    return select_max_temp_millic(raw, out_millic, out_channel);
}

bool sleep_interruptible_poll() noexcept {
    for (uint32_t i = 0u; i < kSleepSlicesPerPoll; ++i) {
        if (__atomic_load_n(&g_stopping, __ATOMIC_ACQUIRE)) return false;
        kpi_IOSleep(kSleepSliceMs);
    }
    return !__atomic_load_n(&g_stopping, __ATOMIC_ACQUIRE);
}

void fan_worker_thread(void *) {
    /* Allow TSADC auto-conversion (2.5 ms * 7 channels) to populate DATA registers before first read. */
    if (!sleep_interruptible_poll()) {
        __atomic_store_n(&g_worker_running, false, __ATOMIC_RELEASE);
        kpi_IOExitThread();
        return;
    }

    while (!__atomic_load_n(&g_stopping, __ATOMIC_ACQUIRE)) {
        uint32_t temp_millic = 0u;
        uint32_t hot_ch = 0u;
        const bool temp_ok = read_max_temp(temp_millic, hot_ch);
        const uint32_t now_ms = static_cast<uint32_t>(now_usec() / 1000ULL);

        const fanctl::Outputs out = g_ctl.step({now_ms, temp_ok, temp_millic, kNoTachRpm});
        if (out.duty != g_applied_duty) apply_pwm_duty(out.duty);

        if (out.log_now) {
            const char *ch_name = (temp_ok && hot_ch < kTsadcChannels) ? kTsadcChannelNames[hot_ch] : "none";
            klog("[RK3588-FAN] die=%u.%u C (%s)%s -> fan %u/255%s%s%s\n", temp_millic / 1000u,
                 (temp_millic % 1000u) / 100u, ch_name, temp_ok ? "" : " (read failed)", out.duty,
                 (out.flags & fanctl::kFlagSpinUp) ? " [spinup]" : "",
                 (out.flags & fanctl::kFlagTempFail) ? " [tempfail]" : "",
                 (out.flags & fanctl::kFlagOvertemp) ? " [overtemp]" : "");
        }

        if (!sleep_interruptible_poll()) break;
    }

    __atomic_store_n(&g_worker_running, false, __ATOMIC_RELEASE);
    kpi_IOExitThread();
}

} // namespace

bool start_fan() noexcept {
    if (g_started) return true;

    MmioRegion pmu2_ioc{};
    MmioRegion cru{};
    MmioRegion pmucru{};
    if (!pmu2_ioc.map(kPmu2IocPhys, 0x1000u) || !cru.map(kCruPhys, 0x1000u) ||
        !pmucru.map(kPmuCruPhys, 0x1000u) || !g_pwm_bank.map(kPwm0BankPhys, 0x1000u) ||
        !g_tsadc.map(kTsadcPhys, 0x1000u)) {
        klog("[RK3588-FAN] failed to map PMU2_IOC/CRU/PMUCRU/PWM/TSADC registers\n");
        return false;
    }

    /* 1. Reset TSADC while switching CLK_TSADC to XIN24M / 12 = 2 MHz (OpenBSD rkclock.c). */
    cru.wr32(kCruSoftrstCon12, hiword_update(kCruSrstTsadcMask, kCruSrstTsadcMask));
    cru.wr32(kCruClkselCon41, hiword_update(kCruClkTsadcVal2Mhz, kCruClkTsadcMask));
    udelay(20u);
    cru.wr32(kCruSoftrstCon12, hiword_update(0u, kCruSrstTsadcMask));
    udelay(20u);

    /* 2. Source CLK_PMU1PWM from XIN24M (24 MHz) and mux GPIO0_C0 -> PWM1_M0 (OpenBSD rkclock.c,
     * rkpinctrl.c). */
    pmucru.wr32(kPmuCruClkselCon2, hiword_update(kPmuCruClkPwm1SelXin24m, kPmuCruClkPwm1SelMask));
    pmu2_ioc.wr32(kPmu2IocGpio0CL, hiword_update(kPmu2IocGpio0C0Pwm1M0, kPmu2IocGpio0C0Mask));
    pmu2_ioc.wr32(kPmu2IocGpio0CPull, hiword_update(kPmu2IocGpio0C0PullNone, kPmu2IocGpio0C0PullMask));

    /* 3. Initialize RK3588 7-channel TSADC strictly per OpenBSD rktemp_attach(). */
    g_tsadc.wr32(kTsadcV3AutoPeriod, kTsadcAutoPeriodVal);
    g_tsadc.wr32(kTsadcV3AutoPeriodHt, kTsadcAutoPeriodVal);
    g_tsadc.wr32(kTsadcV3HightIntDebounce, kTsadcDebounceVal);
    g_tsadc.wr32(kTsadcV3HightTshutDebounce, kTsadcDebounceVal);
    g_tsadc.wr32(kTsadcAutoCon, hiword_update(0u, kTsadcAutoConTshutPolarity)); /* active-low TSHUT */

    const uint32_t shut_code = tsadc_millic_to_code(kTsadcHwTshutMilliC);
    for (uint32_t ch = 0u; ch < kTsadcChannels; ++ch) {
        g_tsadc.wr32(tsadc_v3_comp_shut_reg(ch), shut_code);
        const uint16_t bit = static_cast<uint16_t>(1u << ch);
        g_tsadc.wr32(kTsadcV3AutoSrc, hiword_update(bit, bit));
    }
    for (uint32_t ch = 0u; ch < kTsadcChannels; ++ch)
        g_tsadc.wr32(kTsadcV3HltIntPd, 1u << ch);

    /* hw-tshut-mode = 0 (CRU reset on 120 C thermal shutdown, disable GPIO shutdown output). */
    g_tsadc.wr32(kTsadcV3GpioEn, hiword_update(0u, kTsadcAllChMask));
    g_tsadc.wr32(kTsadcV3CruEn, hiword_update(kTsadcAllChMask, kTsadcAllChMask));
    g_tsadc.wr32(kTsadcAutoCon, hiword_update(kTsadcAutoConAutoEn, kTsadcAutoConAutoEn));

    /* 4. Configure Malum fan policy and start 4 s 100% spin-up kick on PWM1. */
    char arg[16] = {};
    const bool have_arg = kpi_PE_parse_boot_argn("malum_fan", arg, sizeof(arg) - 1u) != 0;
    const fanctl::ModeChoice mc = fanctl::select_mode(have_arg ? arg : nullptr, kDefaultArmTargetHz);
    g_ctl.reset(mc.mode, false, static_cast<uint32_t>(now_usec() / 1000ULL));

    apply_pwm_duty(fanctl::kFull);

    if (mc.unknown_arg)
        klog("[RK3588-FAN] unknown malum_fan='%s', using %s\n", arg, fanctl::mode_name(mc.mode));
    klog("[RK3588-FAN] TSADC + PWM1 online: mode=%s (%s) hw_tshut=%d C (code=%u) pwm=20 kHz (period=%u); "
         "spin-up 100%%\n",
         fanctl::mode_name(mc.mode), mc.from_arg ? "boot-arg" : "default", kTsadcHwTshutMilliC / 1000,
         shut_code, kPwmPeriodTicks);

    __atomic_store_n(&g_stopping, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_worker_running, true, __ATOMIC_RELEASE);
    if (!kpi_IOCreateThread(fan_worker_thread, nullptr)) {
        __atomic_store_n(&g_worker_running, false, __ATOMIC_RELEASE);
        klog("[RK3588-FAN] IOCreateThread failed; leaving fan at 100%%\n");
        return false;
    }

    g_started = true;
    return true;
}

void quiesce() noexcept {
    __atomic_store_n(&g_stopping, true, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&g_worker_running, __ATOMIC_ACQUIRE)) return;
    for (uint32_t i = 0u; i < kQuiesceMaxPolls && __atomic_load_n(&g_worker_running, __ATOMIC_ACQUIRE); ++i)
        kpi_IOSleep(kQuiescePollMs);
}

} // namespace malum::rk3588_fan
