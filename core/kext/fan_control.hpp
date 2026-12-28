#pragma once
/* Pi 5 fan policy: mode selection, Raspberry Pi OS curve, target-temperature controller, overclock
 * safeguard, stall and temperature-failure handling, and AppleSMC manual RPM control. Pure integer logic with
 * no MMIO or kernel calls, so the kext (freestanding, no FP) and the host unit tests
 * (tests/test_fan_control.py) share it.
 * Temperatures are milli-degrees C, times are milliseconds (uint32, wrap-safe), duty is 0..255. */

#include <stdint.h>

namespace malum::fanctl {

enum class Mode : uint8_t { Frosty, Quiet, Pios, Max };

struct ModeChoice {
    Mode mode;
    bool from_arg;    /* the boot-arg named a mode */
    bool unknown_arg; /* the boot-arg was present but not a mode name */
};

struct Inputs {
    uint32_t now_ms;
    bool temp_ok; /* false when the mailbox temperature read failed */
    uint32_t temp_millic;
    uint32_t tach; /* RP1 PWM1 tach register; 0 when the fan is not turning */
};

inline constexpr uint32_t kFlagSpinUp = 1u;
inline constexpr uint32_t kFlagSafeguard = 2u;
inline constexpr uint32_t kFlagStalled = 4u;
inline constexpr uint32_t kFlagTempFail = 8u;
inline constexpr uint32_t kFlagManual = 16u;
inline constexpr uint32_t kFlagOvertemp = 32u;

/* bcm2712-rpi-5-b.dts rpm-regmap points at PWM1 + 0x3c. With that
 * binding Linux drivers/hwmon/pwm-fan.c reports the word directly as RPM. */
constexpr uint32_t tach_rpm(uint32_t tach) noexcept {
    return tach;
}
constexpr bool stalled(uint32_t flags) noexcept {
    return (flags & kFlagStalled) != 0;
}

struct Outputs {
    uint32_t duty;  /* 0..255 */
    uint32_t flags; /* kFlag* */
    bool log_now;   /* a flag changed, or the duty changed and the last duty line is >= 10 s old */
};

inline constexpr uint32_t kPollMs = 1000u;
inline constexpr uint32_t kOverclockArmHz = 2400000000u; /* above this the boot is overclocked */

inline constexpr uint32_t kFull = 255u;
inline constexpr uint32_t kFrostyTarget = 45000u;
inline constexpr uint32_t kFrostyFloor = 102u; /* 40% */
inline constexpr uint32_t kQuietTarget = 60000u;
inline constexpr uint32_t kQuietFloor = 55u; /* gentle minimum spin */
inline constexpr uint32_t kSafeOnMilliC = 68000u;
inline constexpr uint32_t kSafeOffMilliC = 60000u;
inline constexpr uint32_t kSpinUpMs = 4000u;
inline constexpr uint32_t kStallDuty = 77u; /* 30% */
inline constexpr uint32_t kStallMs = 6000u;
inline constexpr uint32_t kTachStopped = 64u; /* the register reads 0 at rest and thousands when turning */
inline constexpr uint32_t kTempFailLimit = 3u;
inline constexpr uint32_t kLogEveryMs = 10000u;
inline constexpr uint32_t kManualPanicOnMilliC = 85000u;
inline constexpr uint32_t kManualPanicOffMilliC = 78000u;
inline constexpr uint32_t kMinSpinDuty = kQuietFloor; /* 55 (~21.6%): lowest reliable 4-wire PWM spin */
inline constexpr uint32_t kDefaultMinRpm = 1500u;
inline constexpr uint32_t kDefaultMaxRpm = 5050u; /* Pi 5 PWM fan bench: duty 102->~2650, 255->~5050 RPM */
inline constexpr uint32_t kCalMinRpmLo = 600u;
inline constexpr uint32_t kCalMinRpmHi = 3500u;
inline constexpr uint32_t kCalMaxRpmLo = 2500u;
inline constexpr uint32_t kCalMaxRpmHi = 12000u;
inline constexpr uint32_t kCalMinSpanRpm = 500u;
inline constexpr int32_t kManualTrimMax = 25;
/* The smoothed temperature stays within this of the raw read (about the sensor's noise envelope). */
inline constexpr int64_t kFiltLagMilliC = 1000;

/* Self-calibrating affine duty <-> RPM curve. Seeded with bench defaults at boot so F0Mn/F0Mx/F0Tg are
 * immediately usable, then refined from steady tach readings (4 s spin-up at 255 and low-duty plateaus). */
struct TachCurve {
    uint32_t min_duty = kMinSpinDuty;
    uint32_t min_rpm = kDefaultMinRpm;
    uint32_t max_rpm = kDefaultMaxRpm;

    constexpr void observe_steady(uint32_t duty, uint32_t rpm) noexcept {
        if (rpm < kTachStopped) return;
        if (duty == kFull && rpm >= kCalMaxRpmLo && rpm <= kCalMaxRpmHi) {
            if (rpm >= min_rpm + kCalMinSpanRpm) {
                max_rpm = rpm;
            } else if (rpm > kCalMinRpmLo + kCalMinSpanRpm) {
                max_rpm = rpm;
                min_rpm = rpm - kCalMinSpanRpm;
            }
            return;
        }
        if (duty == min_duty && rpm >= kCalMinRpmLo && rpm <= kCalMinRpmHi &&
            rpm + kCalMinSpanRpm <= max_rpm) {
            min_rpm = rpm;
            min_direct_ = true;
            return;
        }
        if (!min_direct_ && duty > min_duty && duty <= 115u && rpm < max_rpm) {
            const uint32_t d_hi = kFull - duty;
            const uint32_t r_hi = max_rpm - rpm;
            const uint32_t drop = ((duty - min_duty) * r_hi + d_hi / 2u) / d_hi;
            if (rpm > drop) {
                const uint32_t est = rpm - drop;
                if (est >= kCalMinRpmLo && est <= kCalMinRpmHi && est + kCalMinSpanRpm <= max_rpm)
                    min_rpm = est;
            }
        }
    }

    constexpr uint32_t clamp_target_rpm(uint32_t rpm, bool overclocked) const noexcept {
        if (rpm == 0u && !overclocked) return 0u;
        if (rpm <= min_rpm) return min_rpm;
        if (rpm >= max_rpm) return max_rpm;
        return rpm;
    }

    constexpr uint32_t rpm_to_duty(uint32_t rpm, bool overclocked) const noexcept {
        if (rpm == 0u) return overclocked ? min_duty : 0u;
        if (rpm <= min_rpm) return min_duty;
        if (rpm >= max_rpm || max_rpm <= min_rpm) return kFull;
        const uint32_t span = max_rpm - min_rpm;
        const uint32_t duty_span = kFull - min_duty;
        return min_duty + ((rpm - min_rpm) * duty_span + span / 2u) / span;
    }

    constexpr uint32_t duty_to_rpm(uint32_t duty) const noexcept {
        if (duty == 0u) return 0u;
        if (duty <= min_duty) return min_rpm;
        if (duty >= kFull || max_rpm <= min_rpm) return max_rpm;
        const uint32_t span = max_rpm - min_rpm;
        const uint32_t duty_span = kFull - min_duty;
        return min_rpm + ((duty - min_duty) * span + duty_span / 2u) / duty_span;
    }

  private:
    bool min_direct_ = false;
};

/* Controller gains in duty per degree C, per degree C * s and per degree C/s (inputs are milli-C).
 * On the host thermal model they take frosty from idle to 255 within 5 s of a full-load step and settle
 * quiet within +-2 C of target without hunting. The rate term is rise-only and kept small: a larger one
 * (or one that also acts on cooling) makes quiet hunt between its floor and ~180. */
inline constexpr int64_t kKp = 50;
inline constexpr int64_t kKi = 2;
inline constexpr int64_t kKd = 5;

namespace detail {
constexpr bool streq(const char *a, const char *b) noexcept {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
} // namespace detail

constexpr const char *mode_name(Mode m) noexcept {
    switch (m) {
    case Mode::Frosty:
        return "frosty";
    case Mode::Quiet:
        return "quiet";
    case Mode::Pios:
        return "pios";
    case Mode::Max:
        return "max";
    }
    return "?";
}

/* arg is the malum_fan boot-arg, or nullptr when absent. */
constexpr ModeChoice select_mode(const char *arg, uint32_t arm_target_hz) noexcept {
    const Mode dflt = arm_target_hz > kOverclockArmHz ? Mode::Frosty : Mode::Pios;
    if (arg == nullptr) return {dflt, false, false};
    constexpr Mode kModes[] = {Mode::Frosty, Mode::Quiet, Mode::Pios, Mode::Max};
    for (Mode m : kModes)
        if (detail::streq(arg, mode_name(m))) return {m, true, false};
    return {dflt, false, true};
}

/* Raspberry Pi OS curve: 50 / 60 / 67.5 / 75 C -> 75 / 125 / 175 / 250, 5 C hysteresis on the way down. */
constexpr uint32_t pios_level(uint32_t temp_millic, uint32_t prev_level) noexcept {
    constexpr uint32_t kTemp[] = {50000u, 60000u, 67500u, 75000u};
    constexpr uint32_t kLevel[] = {75u, 125u, 175u, 250u};
    constexpr uint32_t kHyst = 5000u;
    uint32_t want = 0;
    for (int i = 0; i < 4; ++i) {
        if (temp_millic >= kTemp[i] || (prev_level >= kLevel[i] && temp_millic + kHyst >= kTemp[i]))
            want = kLevel[i];
    }
    return want;
}

class Controller {
  public:
    constexpr void reset(Mode mode, bool overclocked, uint32_t now_ms) noexcept {
        *this = Controller{};
        mode_ = mode;
        oc_ = overclocked;
        start_ms_ = now_ms;
        last_log_ms_ = now_ms;
    }

    /* The Arm target can change after boot (V3D service clock call): the safeguard follows it. */
    constexpr void set_overclocked(bool overclocked) noexcept {
        oc_ = overclocked;
        if (!oc_) safe_ = false;
        if (oc_ && has_target_ && target_rpm_ == 0u) {
            target_rpm_ = curve_.min_rpm;
            trim_ = 0;
            manual_stable_ = 0u;
        }
    }

    constexpr void set_manual(bool enable) noexcept {
        if (!enable) {
            manual_ = false;
            has_target_ = false;
            target_rpm_ = 0u;
            trim_ = 0;
            manual_stable_ = 0u;
            return;
        }
        if (manual_) return;
        manual_ = true;
        trim_ = 0;
        manual_stable_ = 0u;
        if (!has_target_) {
            target_rpm_ = curve_.clamp_target_rpm(curve_.duty_to_rpm(applied_), oc_);
            has_target_ = true;
        } else {
            target_rpm_ = curve_.clamp_target_rpm(target_rpm_, oc_);
        }
    }

    constexpr void set_target_rpm(uint32_t rpm) noexcept {
        const uint32_t clamped = curve_.clamp_target_rpm(rpm, oc_);
        if (!has_target_ || clamped != target_rpm_) {
            target_rpm_ = clamped;
            has_target_ = true;
            trim_ = 0;
            manual_stable_ = 0u;
        }
    }

    constexpr bool manual() const noexcept { return manual_; }
    constexpr bool overclocked() const noexcept { return oc_; }
    constexpr const TachCurve &curve() const noexcept { return curve_; }
    constexpr uint32_t target_rpm() const noexcept {
        return has_target_ ? curve_.clamp_target_rpm(target_rpm_, oc_) : curve_.duty_to_rpm(applied_);
    }

    constexpr uint32_t target_millic() const noexcept {
        return mode_ == Mode::Frosty ? kFrostyTarget : mode_ == Mode::Quiet ? kQuietTarget : 0u;
    }
    constexpr uint32_t floor_level() const noexcept {
        return mode_ == Mode::Frosty ? kFrostyFloor : mode_ == Mode::Quiet ? kQuietFloor : 0u;
    }

    constexpr Outputs step(const Inputs &in) noexcept {
        const uint32_t old_duty = applied_;
        const bool spin_up = in.now_ms - start_ms_ < kSpinUpMs;

        if (in.temp_ok)
            fails_ = 0;
        else if (fails_ < kTempFailLimit)
            ++fails_;
        const bool temp_fail = fails_ >= kTempFailLimit;

        if (in.temp_ok && oc_) {
            if (in.temp_millic >= kSafeOnMilliC)
                safe_ = true;
            else if (in.temp_millic <= kSafeOffMilliC)
                safe_ = false;
        }
        if (in.temp_ok) {
            if (in.temp_millic >= kManualPanicOnMilliC)
                overtemp_ = true;
            else if (in.temp_millic <= kManualPanicOffMilliC)
                overtemp_ = false;
        }

        const bool held = spin_up || safe_ || stalled_ || overtemp_ || manual_;
        if (in.temp_ok) base_ = base_duty(in.temp_millic, in.now_ms, held); /* else hold the last base */

        const bool measured = in.tach != 0xFFFFFFFFu;
        const uint32_t rpm = measured ? tach_rpm(in.tach) : 0u;

        /* Calibrate tach endpoints from sustained plateaus (including the 4 s 100% spin-up kick). */
        if (measured && rpm >= kTachStopped) {
            const bool tach_steady = prev_rpm_ >= kTachStopped &&
                                     (rpm > prev_rpm_ ? rpm - prev_rpm_ : prev_rpm_ - rpm) <= prev_rpm_ / 16u;
            if ((old_duty == kFull && stable_steps_ >= 4u) || (stable_steps_ >= 3u && tach_steady))
                curve_.observe_steady(old_duty, rpm);
        }

        /* Stall: the duty applied last step should have the fan turning. */
        const bool stopped = !measured || rpm < kTachStopped;
        if (applied_ >= kStallDuty && stopped) {
            if (!stall_timing_) {
                stall_timing_ = true;
                stall_since_ms_ = in.now_ms;
            }
            if (in.now_ms - stall_since_ms_ >= kStallMs) stalled_ = true;
        } else {
            stall_timing_ = false;
            if (!stopped) stalled_ = false;
        }

        uint32_t flags = 0u;
        uint32_t duty = kFull;
        if (manual_) {
            const uint32_t override_flags = (stalled_ ? kFlagStalled : 0u) |
                                            (temp_fail ? kFlagTempFail : 0u) |
                                            (overtemp_ ? kFlagOvertemp : 0u);
            flags = kFlagManual | override_flags;
            if (override_flags != 0u) {
                duty = kFull;
                manual_stable_ = 0u;
            } else {
                const uint32_t want_rpm = curve_.clamp_target_rpm(target_rpm_, oc_);
                const uint32_t est = curve_.rpm_to_duty(want_rpm, oc_);
                if (est == 0u || est == kFull) {
                    trim_ = 0;
                    duty = est;
                } else {
                    if (manual_stable_ >= 2u && !stopped) {
                        const uint32_t band = want_rpm / 32u;
                        if (rpm + band < want_rpm && trim_ < kManualTrimMax) {
                            const int32_t step_up = (want_rpm - rpm > want_rpm / 8u) ? 2 : 1;
                            trim_ = (trim_ + step_up > kManualTrimMax) ? kManualTrimMax : (trim_ + step_up);
                            manual_stable_ = 0u;
                        } else if (rpm > want_rpm + band && trim_ > -kManualTrimMax) {
                            const int32_t step_dn = (rpm - want_rpm > want_rpm / 8u) ? 2 : 1;
                            trim_ = (trim_ - step_dn < -kManualTrimMax) ? -kManualTrimMax : (trim_ - step_dn);
                            manual_stable_ = 0u;
                        }
                    }
                    int32_t d = static_cast<int32_t>(est) + trim_;
                    if (d < static_cast<int32_t>(curve_.min_duty)) d = static_cast<int32_t>(curve_.min_duty);
                    if (d > static_cast<int32_t>(kFull)) d = static_cast<int32_t>(kFull);
                    duty = static_cast<uint32_t>(d);
                }
            }
        } else {
            flags = (spin_up ? kFlagSpinUp : 0u) | (safe_ ? kFlagSafeguard : 0u) |
                    (stalled_ ? kFlagStalled : 0u) | (temp_fail ? kFlagTempFail : 0u) |
                    (overtemp_ ? kFlagOvertemp : 0u);
            duty = flags ? kFull : base_;
        }

        if (duty == old_duty) {
            if (stable_steps_ < 16u) ++stable_steps_;
            if (manual_ && manual_stable_ < 16u) ++manual_stable_;
        } else {
            stable_steps_ = 1u;
            manual_stable_ = 1u;
        }
        prev_rpm_ = rpm;
        applied_ = duty;

        bool log = first_ || flags != last_flags_;
        if (!log && duty != last_logged_duty_ && in.now_ms - last_log_ms_ >= kLogEveryMs) log = true;
        if (log) {
            last_log_ms_ = in.now_ms;
            last_logged_duty_ = duty;
        }
        first_ = false;
        last_flags_ = flags;
        return {duty, flags, log};
    }

  private:
    /* The duty the mode wants for this temperature; `held` freezes the integral while a latch forces 255. */
    constexpr uint32_t base_duty(uint32_t temp, uint32_t now_ms, bool held) noexcept {
        if (mode_ == Mode::Max) return kFull;
        if (mode_ == Mode::Pios) {
            pios_prev_ = pios_level(temp, pios_prev_);
            return pios_prev_;
        }
        /* The sensor jitters by a 0.54 C step or two from one read to the next; at Kp that alone swings the
         * duty by ~50. Regulate on a 1/8-weight moving average (seeded by the first read) instead, never more
         * than kFiltLagMilliC behind the raw reading so a real load step still reaches the loop at once. The
         * safeguard keeps the raw reading. */
        const int64_t raw = temp;
        filt_ = have_prev_ ? filt_ + (raw - filt_) / 8 : raw;
        if (filt_ < raw - kFiltLagMilliC) filt_ = raw - kFiltLagMilliC;
        if (filt_ > raw + kFiltLagMilliC) filt_ = raw + kFiltLagMilliC;
        temp = static_cast<uint32_t>(filt_);
        const int64_t floor = floor_level();
        const int64_t err = static_cast<int64_t>(temp) - static_cast<int64_t>(target_millic());
        int64_t rate = 0; /* milli-C per second */
        if (have_prev_) {
            const uint32_t dt = now_ms - prev_ms_;
            if (dt != 0u) rate = (static_cast<int64_t>(temp) - prev_temp_) * 1000 / dt;
            if (rate < 0) rate = 0; /* rate of rise only: cooling is left to P and I */
        }
        const uint32_t dt_ms = have_prev_ ? now_ms - prev_ms_ : kPollMs;
        have_prev_ = true;
        prev_temp_ = temp;
        prev_ms_ = now_ms;

        int64_t out = floor + (err * kKp + integ_ + rate * kKd) / 1000;
        /* Anti-windup: integrate only while the output is in range, or when the error pulls it back in. */
        if (!held && (out < kFull || err < 0) && (out > floor || err > 0)) {
            integ_ += err * kKi * dt_ms / 1000;
            out = floor + (err * kKp + integ_ + rate * kKd) / 1000;
        }
        if (out < floor) out = floor;
        if (out > kFull) out = kFull;
        return static_cast<uint32_t>(out);
    }

    Mode mode_ = Mode::Pios;
    bool oc_ = false;
    uint32_t start_ms_ = 0;

    uint32_t fails_ = 0;
    bool safe_ = false;
    bool overtemp_ = false;

    TachCurve curve_{};
    bool manual_ = false;
    bool has_target_ = false;
    uint32_t target_rpm_ = 0;
    int32_t trim_ = 0;
    uint32_t stable_steps_ = 0;
    uint32_t manual_stable_ = 0;
    uint32_t prev_rpm_ = 0;

    uint32_t base_ = kFull;
    uint32_t pios_prev_ = 0;
    bool have_prev_ = false;
    int64_t filt_ = 0; /* smoothed temperature, milli-C */
    int64_t prev_temp_ = 0;
    uint32_t prev_ms_ = 0;
    int64_t integ_ = 0; /* duty x1000 */

    uint32_t applied_ = kFull; /* init leaves the fan at 100% for the spin-up kick */
    bool stall_timing_ = false;
    uint32_t stall_since_ms_ = 0;
    bool stalled_ = false;

    bool first_ = true;
    uint32_t last_flags_ = 0;
    uint32_t last_logged_duty_ = kFull;
    uint32_t last_log_ms_ = 0;
};

} // namespace malum::fanctl
