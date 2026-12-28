/* Pi 5 fan header: RP1 PWM1 channel 3 on GPIO45. The policy is in fan_control.hpp.
 * The thermal watchdog in vc_mailbox.cpp calls update(); AppleSMC (smc_pi5.cpp) sets the manual mode from
 * other threads. g_fan_lock guards g_ctl and g_oc. The registers, g_level and the log state belong to the
 * watchdog once init() has set g_ready. */

#include "vc_mailbox.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"
#include "eth_rp1_macb.hpp"
#include "fan_control.hpp"

namespace malum::fan {

namespace {

/* RP1 register blocks, as offsets from RP1 BAR1 (RP1 address 0x4000_0000), per the
 * Raspberry Pi rp1.dtsi / clk-rp1 / pinctrl-rp1 / pwm-rp1 sources. */
inline constexpr uint64_t kClocksOff = 0x18000u; /* clocks_main */
inline constexpr uint64_t kPwm1Off = 0x9c000u;   /* pwm1 */
inline constexpr uint64_t kIoBank2 = 0xd8000u;   /* io_bank0 + 0x8000 (GPIO34..53) */
inline constexpr uint64_t kPadsBank2 = 0xf8000u; /* pads_bank0 + 0x8000 */

inline constexpr uint32_t kClkPwm1Ctrl = 0x84u;
inline constexpr uint32_t kClkPwm1DivInt = 0x88u;
inline constexpr uint32_t kClkPwm1DivFrac = 0x8cu;
inline constexpr uint32_t kClkCtrlEnable = 1u << 11;
inline constexpr uint32_t kClkAuxSrcMask = 0x3e0u;
inline constexpr uint32_t kClkAuxXosc = 2u << 5; /* 50 MHz crystal */

inline constexpr uint32_t kGpio45Index = 45u - 34u;
inline constexpr uint32_t kGpioCtrl = kGpio45Index * 8u + 4u;
inline constexpr uint32_t kPadReg = 0x4u + kGpio45Index * 4u;

inline constexpr uint32_t kPwmGlobal = 0x00u;
inline constexpr uint32_t kPwmChan = 3u;
inline constexpr uint32_t kPwmCtrl = 0x14u + kPwmChan * 16u;
inline constexpr uint32_t kPwmRange = 0x18u + kPwmChan * 16u;
inline constexpr uint32_t kPwmDuty = 0x20u + kPwmChan * 16u;
inline constexpr uint32_t kPwmTach = 0x3cu; /* pwm-fan rpm-offset */
inline constexpr uint32_t kPwmUpdate = 1u << 31;
inline constexpr uint32_t kPwmCtrlInv = (1u << 8) | (1u << 0) | (1u << 3); /* FIFO_POP, M/S, inverted */
inline constexpr uint32_t kPwmRangeCounts = 2078u; /* 41566 ns period at 50 MHz, like Linux */

/* The policy (modes, controller, safeguard, stall) lives in fan_control.hpp; this file only drives the
 * hardware. Level is 0..255. */
MmioRegion g_pwm;
IOLock *g_fan_lock = nullptr;
bool g_ready = false;
uint32_t g_level = 0xffffffffu;
fanctl::Controller g_ctl;
fanctl::Mode g_mode = fanctl::Mode::Pios;
bool g_oc = false;
bool g_prev_manual = false;
bool g_test_mode = false;
uint32_t g_flags = 0;
bool g_throttled = false;
uint32_t g_last_duty = 0u;
uint32_t g_last_rpm = 0u;
bool g_last_measured = false;

bool overclocked() noexcept {
    return mbox::arm_target_hz() > fanctl::kOverclockArmHz;
}

void set_level(uint32_t level) noexcept {
    if (level > 255u) level = 255u;
    g_pwm.wr32(kPwmDuty, kPwmRangeCounts * level / 255u);
    g_pwm.wr32(kPwmGlobal, g_pwm.rd32(kPwmGlobal) | kPwmUpdate);
    g_level = level;
}

} // namespace

bool init() noexcept {
    const uint64_t bar = eth::rp1_bar1_phys();
    if (!bar) {
        klog("[MALUM-FAN] RP1 BAR1 unknown (Ethernet not up) -> fan left alone\n");
        return false;
    }
    MmioRegion clk{}, io{}, pads{};
    if (!clk.map(bar + kClocksOff, 0x1000u) || !io.map(bar + kIoBank2, 0x1000u) ||
        !pads.map(bar + kPadsBank2, 0x1000u) || !g_pwm.map(bar + kPwm1Off, 0x100u)) {
        klog("[MALUM-FAN] failed to map RP1 clock/GPIO/PWM blocks\n");
        return false;
    }
    const uint32_t clk0 = clk.rd32(kClkPwm1Ctrl), div0 = clk.rd32(kClkPwm1DivInt);
    const uint32_t io0 = io.rd32(kGpioCtrl), pad0 = pads.rd32(kPadReg);
    const uint32_t g0 = g_pwm.rd32(kPwmGlobal), c0 = g_pwm.rd32(kPwmCtrl);

    /* clk_pwm1 = xosc / 1 = 50 MHz */
    clk.wr32(kClkPwm1Ctrl, (clk0 & ~(kClkAuxSrcMask | kClkCtrlEnable)) | kClkAuxXosc);
    clk.wr32(kClkPwm1DivInt, 1u);
    clk.wr32(kClkPwm1DivFrac, 0u);
    clk.wr32(kClkPwm1Ctrl, clk.rd32(kClkPwm1Ctrl) | kClkCtrlEnable);

    /* PWM1 channel 3: inverted trailing-edge M/S, start at full for a spin-up kick */
    g_pwm.wr32(kPwmCtrl, kPwmCtrlInv);
    g_pwm.wr32(kPwmRange, kPwmRangeCounts);
    g_pwm.wr32(kPwmDuty, kPwmRangeCounts);
    g_pwm.wr32(kPwmGlobal, g_pwm.rd32(kPwmGlobal) | (1u << kPwmChan) | kPwmUpdate);

    /* GPIO45 -> function 0 (pwm1), peripheral-driven output; pad: input on, output on, pull-down */
    pads.wr32(kPadReg, (pad0 & ~(0x80u | 0x0cu)) | 0x40u | 0x04u);
    io.wr32(kGpioCtrl, io0 & ~(0x1fu | 0x3000u | 0xc000u));
    g_level = 255u;

    klog(
        "[MALUM-FAN] RP1 @0x%llx: clk_pwm1 ctrl 0x%x->0x%x div %u->1, gpio45 ctrl 0x%x->0x%x pad 0x%x->0x%x, "
        "pwm glob 0x%x->0x%x ch3 0x%x->0x%x tach=0x%x; spin-up at 100%%\n",
        static_cast<unsigned long long>(bar), clk0, clk.rd32(kClkPwm1Ctrl), div0, io0, io.rd32(kGpioCtrl),
        pad0, pads.rd32(kPadReg), g0, g_pwm.rd32(kPwmGlobal), c0, g_pwm.rd32(kPwmCtrl), g_pwm.rd32(kPwmTach));

    g_fan_lock = kpi_IOLockAlloc();
    if (!g_fan_lock) {
        klog("[MALUM-FAN] failed to allocate fan state lock\n");
        return false;
    }

    char arg[16] = {};
    const bool have_arg = kpi_PE_parse_boot_argn("malum_fan", arg, sizeof(arg) - 1) != 0;
    const uint32_t arm_hz = mbox::arm_target_hz();
    const fanctl::ModeChoice mc = fanctl::select_mode(have_arg ? arg : nullptr, arm_hz);
    g_oc = overclocked();
    g_mode = mc.mode;
    g_ctl.reset(mc.mode, g_oc, static_cast<uint32_t>(now_usec() / 1000u));
    if (mc.unknown_arg)
        klog("[MALUM-FAN] unknown malum_fan='%s', using %s\n", arg, fanctl::mode_name(mc.mode));
    if (g_ctl.target_millic() != 0u) {
        klog("[MALUM-FAN] mode=%s target=%u C floor=%u/255 (%s: arm %u MHz)\n", fanctl::mode_name(mc.mode),
             g_ctl.target_millic() / 1000u, g_ctl.floor_level(), mc.from_arg ? "boot-arg" : "default",
             arm_hz / 1000000u);
    } else {
        klog("[MALUM-FAN] mode=%s (%s: arm %u MHz)\n", fanctl::mode_name(mc.mode),
             mc.from_arg ? "boot-arg" : "default", arm_hz / 1000000u);
    }
    if (g_oc) klog("[MALUM-FAN] overclocked: fan locks at 100%% from 68 C until 60 C\n");

    const uint32_t tach0 = g_pwm.rd32(kPwmTach);
    __atomic_store_n(&g_last_duty, 255u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_rpm, (tach0 != 0xFFFFFFFFu) ? fanctl::tach_rpm(tach0) : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_measured, tach0 != 0xFFFFFFFFu, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ready, true, __ATOMIC_RELEASE); /* the watchdog thread may already be polling */
    return true;
}

Sample update(bool temp_ok, uint32_t temp_millic, uint32_t now_ms, bool throttled) noexcept {
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return {};

    const bool oc = overclocked(); /* the V3D service can change the Arm target at runtime */
    const uint32_t tach = g_pwm.rd32(kPwmTach);
    bool oc_changed = false;
    fanctl::Outputs out{};
    bool manual_now = false;
    uint32_t target_now = 0u;

    kpi_IOLockLock(g_fan_lock);
    if (oc != g_oc) {
        g_oc = oc;
        g_ctl.set_overclocked(oc);
        oc_changed = true;
    }
    out = g_ctl.step({now_ms, temp_ok, temp_millic, tach});
    manual_now = g_ctl.manual();
    target_now = g_ctl.target_rpm();
    kpi_IOLockUnlock(g_fan_lock);

    if (out.duty != g_level) set_level(out.duty);

    if (oc_changed) {
        klog("[MALUM-FAN] arm target now %u MHz -> 68 C fan lock %s\n", mbox::arm_target_hz() / 1000000u,
             oc ? "on" : "off");
    }
    if (manual_now != g_prev_manual) {
        g_prev_manual = manual_now;
        if (manual_now)
            klog("[MALUM-FAN] smc: manual mode on (target=%u RPM, duty=%u/255)\n", target_now, out.duty);
        else
            klog("[MALUM-FAN] smc: returned to auto (%s)\n", fanctl::mode_name(g_mode));
    }

    const uint32_t rose = out.flags & ~g_flags, fell = g_flags & ~out.flags;
    if (rose & fanctl::kFlagStalled) klog("[MALUM-FAN] stalled: duty>=30%% with tach 0 for 6 s -> 100%%\n");
    if (fell & fanctl::kFlagStalled) klog("[MALUM-FAN] tach recovered (0x%x)\n", tach);
    if (rose & fanctl::kFlagOvertemp)
        klog("[MALUM-FAN] overtemp: die=%u.%u C >= 85.0 C -> forcing 100%%\n", temp_millic / 1000u,
             (temp_millic % 1000u) / 100u);
    if (fell & fanctl::kFlagOvertemp)
        klog("[MALUM-FAN] overtemp cleared: die=%u.%u C <= 78.0 C\n", temp_millic / 1000u,
             (temp_millic % 1000u) / 100u);
    if (out.log_now || throttled != g_throttled) {
        klog("[MALUM-FAN] die=%u.%u C%s -> fan %u/255 tach=0x%x%s%s%s%s%s%s%s\n", temp_millic / 1000u,
             (temp_millic % 1000u) / 100u, temp_ok ? "" : " (read failed)", out.duty, tach,
             (out.flags & fanctl::kFlagSpinUp) ? " [spinup]" : "",
             (out.flags & fanctl::kFlagSafeguard) ? " [safeguard]" : "",
             (out.flags & fanctl::kFlagStalled) ? " [stalled]" : "",
             (out.flags & fanctl::kFlagTempFail) ? " [tempfail]" : "",
             (out.flags & fanctl::kFlagManual) ? " [manual]" : "",
             (out.flags & fanctl::kFlagOvertemp) ? " [overtemp]" : "", throttled ? " [throttled]" : "");
    }
    g_flags = out.flags;
    g_throttled = throttled;
    const uint32_t rpm = fanctl::tach_rpm(tach);
    __atomic_store_n(&g_last_duty, out.duty, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_rpm, rpm, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_measured, tach != 0xFFFFFFFFu, __ATOMIC_RELEASE);
    return {true, out.duty, rpm, fanctl::stalled(out.flags)};
}

void query_telemetry(Telemetry &out) noexcept {
    mem_zero(&out, sizeof(out));
    (void)mbox::latest_temperature_millic(&out.temp_millic);
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return;
    out.active = true;
    out.automatic = true;
    out.controllable = true;
    out.measured = __atomic_load_n(&g_last_measured, __ATOMIC_ACQUIRE);
    out.duty = __atomic_load_n(&g_last_duty, __ATOMIC_RELAXED);
    out.tach_rpm = out.measured ? __atomic_load_n(&g_last_rpm, __ATOMIC_RELAXED) : 0u;
    out.test_mode = __atomic_load_n(&g_test_mode, __ATOMIC_ACQUIRE);
    kpi_IOLockLock(g_fan_lock);
    out.manual = g_ctl.manual();
    out.requested_rpm = g_ctl.target_rpm();
    out.min_rpm = g_ctl.curve().min_rpm;
    out.max_rpm = g_ctl.curve().max_rpm;
    kpi_IOLockUnlock(g_fan_lock);
}

bool set_manual_mode(bool manual) noexcept {
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return false;
    const bool oc = overclocked();
    kpi_IOLockLock(g_fan_lock);
    if (oc != g_oc) {
        g_oc = oc;
        g_ctl.set_overclocked(oc);
    }
    g_ctl.set_manual(manual);
    kpi_IOLockUnlock(g_fan_lock);
    return true;
}

bool set_target_rpm(uint32_t rpm) noexcept {
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return false;
    const bool oc = overclocked();
    kpi_IOLockLock(g_fan_lock);
    if (oc != g_oc) {
        g_oc = oc;
        g_ctl.set_overclocked(oc);
    }
    g_ctl.set_target_rpm(rpm);
    kpi_IOLockUnlock(g_fan_lock);
    return true;
}

bool set_test_mode(bool enabled) noexcept {
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return false;
    __atomic_store_n(&g_test_mode, enabled, __ATOMIC_RELEASE);
    return true;
}

} // namespace malum::fan
