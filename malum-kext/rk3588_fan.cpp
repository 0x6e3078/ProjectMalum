/* Radxa ROCK 5B (RK3588) TSADC SoC Thermal Monitor & PWM1 Fan Controller.
 *
 * Reuses Malum's shared integer fan control policy (fan_control.hpp, malum_fan= boot-arg)
 * and drives ROCK 5B's 2-pin 5V PWM fan header (pwm@fd8b0010, GPIO0_C0 PWM1_M0, 20 kHz)
 * from the hottest of RK3588's 7 internal TSADC sensors (tsadc@fec00000), while arming
 * RK3588's hardware 120 C CRU thermal shutdown safety threshold (matching ROCK 5B DTB).
 */

#include "fan_control.hpp"
#include "rk3588_thermal_proto.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_thermal {
namespace {

/* ROCK 5B's 2-pin fan header has no tachometer wire; report a non-stalled sentinel so
 * fanctl::Controller applies its curves, spin-up kick, and tempfail->100% safeguard cleanly. */
inline constexpr uint32_t kNoTachSentinel = 1000u;

MmioRegion g_pwm{};
MmioRegion g_tsadc{};
fanctl::Controller g_ctl{};
uint32_t g_last_flags = 0u;
bool g_started = false;
bool g_thermal_guard_ok = false;

bool all_tsadc_channels_valid() noexcept {
    if (!g_tsadc.valid()) return false;
    if ((g_tsadc.rd32(kTsadcAutoCon) & 1u) == 0u) return false;
    if ((g_tsadc.rd32(kTsadcHshutCruIntEn) & 0x7Fu) != 0x7Fu) return false;
    for (uint32_t ch = 0u; ch < kTsadcChannels; ++ch) {
        int32_t t = 0;
        if (!tsadc_code_to_millic(g_tsadc.rd32(tsadc_data_reg(ch)), t)) return false;
        if (t <= -40000 || t >= 125000) return false;
    }
    return true;
}

void pwm1_set_duty(uint32_t duty_0_255) noexcept {
    const uint32_t duty_ticks = pwm_duty_ticks(duty_0_255, kPwmPeriodTicks);
    /* Lock period+duty updates until unlock so PWM transitions are glitch-free (pwm-rockchip.c). */
    uint32_t ctrl = g_pwm.rd32(kPwm1RegOff + kPwmCtrlOff);
    ctrl |= kPwmLockEn;
    g_pwm.wr32(kPwm1RegOff + kPwmCtrlOff, ctrl);

    g_pwm.wr32(kPwm1RegOff + kPwmPeriodOff, kPwmPeriodTicks);
    g_pwm.wr32(kPwm1RegOff + kPwmDutyOff, duty_ticks);

    ctrl &= ~(kPwmPolarityMask | kPwmLockEn);
    ctrl |= kPwmActiveCtrl;
    g_pwm.wr32(kPwm1RegOff + kPwmCtrlOff, ctrl);
}

bool read_max_soc_temp_millic(uint32_t &out_millic, uint32_t &out_hot_ch) noexcept {
    bool any_ok = false;
    int32_t best = -100000;
    uint32_t best_ch = 0u;
    for (uint32_t ch = 0u; ch < kTsadcChannels; ++ch) {
        int32_t t = 0;
        const uint32_t raw = g_tsadc.rd32(tsadc_data_reg(ch));
        if (tsadc_code_to_millic(raw, t)) {
            if (!any_ok || t > best) {
                best = t;
                best_ch = ch;
                any_ok = true;
            }
        }
    }
    if (!any_ok) return false;
    out_millic = (best > 0) ? static_cast<uint32_t>(best) : 0u;
    out_hot_ch = best_ch;
    return true;
}

void init_tsadc_and_pwm1_clocks(const MmioRegion &cru, const MmioRegion &pmu_cru,
                                const MmioRegion &pmu2_ioc) noexcept {
    /* 1. TSADC: CLK_TSADC = xin24m / 12 = 2 MHz (DTB assigned-clock-rates = 2,000,000 Hz). */
    cru.wr32(cru_clksel(41u), hiword_update((1u << 8) | 11u, (1u << 8) | 0xFFu));
    cru.wr32(cru_clkgate(12u), hiword_update(0u, (1u << 0) | (1u << 1)));
    /* Reset pulse on SRST_P_TSADC + SRST_TSADC so TSADC starts in a clean state. */
    cru.wr32(cru_softrst(12u), hiword_update((1u << 0) | (1u << 1), (1u << 0) | (1u << 1)));
    udelay(20u);
    cru.wr32(cru_softrst(12u), hiword_update(0u, (1u << 0) | (1u << 1)));
    udelay(20u);

    /* 2. PMU1 PWM0..3 bank: select xin24m (24 MHz, mux=2) on CLK_PMU1PWM, ungate & deassert reset. */
    pmu_cru.wr32(cru_clksel(2u), hiword_update(2u << 9, 3u << 9));
    pmu_cru.wr32(cru_clkgate(1u), hiword_update(0u, (1u << 12) | (1u << 13)));
    pmu_cru.wr32(cru_softrst(1u), hiword_update(0u, (1u << 12) | (1u << 13)));
    udelay(10u);

    /* 3. Route GPIO0_C0 (ROCK 5B fan header pin) to PWM1_M0 (func 3) in PMU2_IOC. */
    pmu2_ioc.wr32(kPmu2IocGpio0cSelL, hiword_update(kGpio0c0Pwm1M0Val, kGpio0c0MuxMask));
}

void init_tsadc_hw() noexcept {
    /* rk_tsadcv8_initialize (rockchip_thermal.c): 2.5 ms auto period, 4-sample debounce, active-low TSHUT. */
    g_tsadc.wr32(kTsadcAutoPeriod, kTsadcAutoPeriodTime);
    g_tsadc.wr32(kTsadcAutoPeriodHt, kTsadcAutoPeriodTime);
    g_tsadc.wr32(kTsadcHighIntDebounce, kTsadcDebounceCount);
    g_tsadc.wr32(kTsadcHighTshutDebounce, kTsadcDebounceCount);
    g_tsadc.wr32(kTsadcAutoCon, 1u << 24); /* TSHUT polarity = low-active (bit 8 = 0, mask bit 24 = 1) */

    /* Program 120 C hardware CRU shutdown threshold on all 7 channels and enable auto sampling. */
    const uint32_t shut_code = tsadc_millic_to_code(kTsadcHwTshutMilliC);
    for (uint32_t ch = 0u; ch < kTsadcChannels; ++ch) {
        g_tsadc.wr32(tsadc_comp_shut_reg(ch), shut_code);
        const uint32_t mask_val = (1u << (16u + ch)) | (1u << ch);
        g_tsadc.wr32(kTsadcHshutCruIntEn, mask_val);
        g_tsadc.wr32(kTsadcHshutGpioIntEn, 1u << (16u + ch));
        g_tsadc.wr32(kTsadcAutoSrcCon, mask_val);
    }
    g_tsadc.wr32(kTsadcIntPd, 0xFFFFFFFFu);
    g_tsadc.wr32(kTsadcHshutPd, 0xFFFFFFFFu);
    /* rk_tsadcv4_control(on): enable AUTO_EN (bit 0) with write-mask (bit 16). */
    g_tsadc.wr32(kTsadcAutoCon, (1u << 16) | (1u << 0));
}

void fan_worker_thread(void *) noexcept {
    for (;;) {
        kpi_IOSleep(fanctl::kPollMs);
        const uint32_t now_ms = static_cast<uint32_t>(now_usec() / 1000ULL);
        uint32_t temp_mc = 0u;
        uint32_t hot_ch = 0u;
        const bool ok = read_max_soc_temp_millic(temp_mc, hot_ch);
        const fanctl::Outputs out = g_ctl.step({now_ms, ok, temp_mc, kNoTachSentinel});
        pwm1_set_duty(out.duty);

        const uint32_t rose = out.flags & ~g_last_flags;
        g_last_flags = out.flags;
        if (rose & fanctl::kFlagTempFail) {
            klog("[RK3588-FAN] TSADC read failed 3x -> failsafe 100%%\n");
        }
        if (out.log_now) {
            klog("[RK3588-FAN] T=%u.%uC(ch%u) duty=%u/255 (%u%%)%s%s\n", temp_mc / 1000u,
                 (temp_mc % 1000u) / 100u, hot_ch, out.duty, (out.duty * 100u + 127u) / 255u,
                 (out.flags & fanctl::kFlagSpinUp) ? " [spinup]" : "",
                 (out.flags & fanctl::kFlagTempFail) ? " [tempfail]" : "");
        }
    }
}

} // namespace

bool start_fan_controller() noexcept {
    if (g_started) return true;

    MmioRegion cru{}, pmu_cru{}, pmu2_ioc{};
    if (!cru.map(kCruPhys, 0x1000u) || !pmu_cru.map(kPmuCruPhys, 0x1000u) ||
        !pmu2_ioc.map(kIocPmu2Phys, 0x1000u) || !g_pwm.map(kPwm0BankPhys, 0x1000u) ||
        !g_tsadc.map(kTsadcPhys, 0x1000u)) {
        klog("[RK3588-FAN] failed to map CRU/PMU2_IOC/PWM1/TSADC MMIO\n");
        return false;
    }

    init_tsadc_and_pwm1_clocks(cru, pmu_cru, pmu2_ioc);
    init_tsadc_hw();
    /* Wait for all 7 TSADC channels to complete at least one auto-scan (7 * 2.5 ms, bounded 100 ms). */
    for (uint32_t i = 0u; i < 20u; ++i) {
        udelay(5000u);
        if (all_tsadc_channels_valid()) break;
    }

    char arg[32]{};
    const bool have_arg = kpi_PE_parse_boot_argn("malum_fan", arg, sizeof(arg));
    const fanctl::ModeChoice mc = fanctl::select_mode(have_arg ? arg : nullptr, 2400000000u);
    if (mc.unknown_arg) {
        klog("[RK3588-FAN] unknown malum_fan='%s', using %s\n", arg, fanctl::mode_name(mc.mode));
    }

    const uint32_t now_ms = static_cast<uint32_t>(now_usec() / 1000ULL);
    g_ctl.reset(mc.mode, false, now_ms);
    pwm1_set_duty(fanctl::kFull); /* 4 s boot spin-up kick */

    uint32_t init_temp = 0u;
    uint32_t init_ch = 0u;
    const bool init_ok = read_max_soc_temp_millic(init_temp, init_ch);
    if (init_ok) {
        klog("[RK3588-FAN] ONLINE! PWM1@20kHz + TSADC(7ch) mode=%s T=%u.%uC(ch%u) tshut=120C\n",
             fanctl::mode_name(mc.mode), init_temp / 1000u, (init_temp % 1000u) / 100u, init_ch);
    } else {
        klog("[RK3588-FAN] ONLINE! PWM1@20kHz + TSADC(7ch) mode=%s (warming up, failsafe 100%%)\n",
             fanctl::mode_name(mc.mode));
    }

    if (kpi_IOCreateThread(fan_worker_thread, nullptr) != nullptr) {
        g_started = true;
        g_thermal_guard_ok = all_tsadc_channels_valid();
        return true;
    }
    klog("[RK3588-FAN] failed to start fan worker thread (leaving fan at 100%%)\n");
    return false;
}

bool thermal_guard_ready() noexcept {
    return g_started && g_thermal_guard_ok && all_tsadc_channels_valid();
}

} // namespace malum::rk3588_thermal
