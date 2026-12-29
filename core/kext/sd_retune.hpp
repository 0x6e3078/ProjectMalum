#pragma once
/* Error recovery policy for the SD bus (sdhci_bcm2712.cpp), pure so tests/sd_retune_driver.cpp
 * can check it on the host.
 *
 * At SDR104 and SDR50 the host samples read data with a clock phase found by CMD19 tuning. That
 * phase drifts with temperature and supply, and the first sign is CRC or timeout errors. The
 * recovery ladder, in our own terms:
 *   1. A transfer attempt ends in a CRC, end-bit or timeout error in a tuned mode -> re-tune
 *      before the next attempt.
 *   2. After two re-tunes that did not lead to a good transfer, or a tuning run that fails
 *      outright -> drop one speed step: SDR104 -> SDR50 -> DDR50 -> HS (SDR25 at 1.8 V).
 *   3. In an untuned mode (DDR50) three signal errors without a good transfer drop one step.
 * A good transfer resets the counters. HS is the floor; nothing below it is attempted here.
 *
 * SDHCI error interrupt status bits (upper half of the 32-bit register at 0x30, SD Host
 * Controller Simplified Spec 3.00): 16 command timeout, 17 command CRC, 18 command end bit,
 * 20 data timeout, 21 data CRC, 22 data end bit, 24 auto-CMD error. */

#include <stdint.h>

namespace malum::sdhci::retune {

enum class Mode : uint8_t { None, Hs, Ddr50, Sdr50, Sdr104 };

inline constexpr uint32_t kErrCmdTimeout = 1u << 16;
inline constexpr uint32_t kErrCmdCrc = 1u << 17;
inline constexpr uint32_t kErrCmdEndBit = 1u << 18;
inline constexpr uint32_t kErrDataTimeout = 1u << 20;
inline constexpr uint32_t kErrDataCrc = 1u << 21;
inline constexpr uint32_t kErrDataEndBit = 1u << 22;
inline constexpr uint32_t kErrAutoCmd = 1u << 24;
inline constexpr uint32_t kSignalErrors = kErrCmdTimeout | kErrCmdCrc | kErrCmdEndBit | kErrDataTimeout |
                                          kErrDataCrc | kErrDataEndBit | kErrAutoCmd;

inline constexpr uint32_t kMaxRetunes = 2u;
inline constexpr uint32_t kUntunedErrorsPerStep = 3u;

/* CMD6 function group 1 support bits (switch status byte 13): bit 2 SDR50, bit 4 DDR50. */
inline constexpr uint8_t kG1Sdr50 = 1u << 2;
inline constexpr uint8_t kG1Ddr50 = 1u << 4;

inline constexpr bool is_tuned(Mode m) noexcept {
    return m == Mode::Sdr104 || m == Mode::Sdr50;
}

inline constexpr bool is_signal_error(uint32_t int_status) noexcept {
    return (int_status & kSignalErrors) != 0u;
}

/* No bit error, only silence. The card's own trouble looks like this too, so ask it first (sd_card_status.hpp). */
inline constexpr bool is_only_timeout(uint32_t int_status) noexcept {
    return (int_status & kSignalErrors & ~(kErrCmdTimeout | kErrDataTimeout)) == 0u;
}

/* The data command itself got its answer (no error in bits 16-19, none in the controller's own command). */
inline constexpr bool was_answered(uint32_t int_status) noexcept {
    return int_status != 0u && (int_status & (0xFu << 16 | kErrAutoCmd)) == 0u;
}

/* Next slower mode the card supports, or None at the floor (or when not tracking a mode). */
inline constexpr Mode next_lower(Mode m, uint8_t g1_mask) noexcept {
    switch (m) {
    case Mode::Sdr104:
        if (g1_mask & kG1Sdr50) return Mode::Sdr50;
        [[fallthrough]];
    case Mode::Sdr50:
        if (g1_mask & kG1Ddr50) return Mode::Ddr50;
        [[fallthrough]];
    case Mode::Ddr50:
        return Mode::Hs;
    default:
        return Mode::None;
    }
}

enum class Action : uint8_t { None, Retune, StepDown };

struct Policy {
    uint8_t retunes; /* re-tunes since the last good transfer (zero-initialised) */
    uint8_t errors;  /* signal errors since the last good transfer */

    void on_success() noexcept {
        retunes = 0u;
        errors = 0u;
    }

    /* After a failed attempt with the controller's error status. */
    Action on_error(Mode m, uint8_t g1_mask, uint32_t int_status) noexcept {
        if (m == Mode::None || !is_signal_error(int_status)) return Action::None;
        if (errors < 0xFFu) ++errors;
        if (is_tuned(m)) {
            if (retunes < kMaxRetunes) {
                ++retunes;
                return Action::Retune;
            }
        } else if (errors < kUntunedErrorsPerStep) {
            return Action::None;
        }
        if (next_lower(m, g1_mask) == Mode::None) return Action::None;
        on_success();
        return Action::StepDown;
    }

    /* A tuning run that did not lock leaves no usable sampling point at this speed. */
    Action after_retune(bool tuned) noexcept {
        if (tuned) return Action::None;
        on_success();
        return Action::StepDown;
    }
};

} // namespace malum::sdhci::retune
