/* Host test for malum-kext/sd_retune.hpp (SD bus re-tune / speed step-down policy). */

#include <cstdint>
#include <cstdio>

#include "sd_retune.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

using namespace ravyn::sdhci::retune;

constexpr uint8_t kAll = kG1Sdr50 | kG1Ddr50 | (1u << 3);
constexpr uint32_t kCrc = 0x8000u | kErrDataCrc;

void ladder() {
    CHECK(next_lower(Mode::Sdr104, kAll) == Mode::Sdr50);
    CHECK(next_lower(Mode::Sdr50, kAll) == Mode::Ddr50);
    CHECK(next_lower(Mode::Ddr50, kAll) == Mode::Hs);
    CHECK(next_lower(Mode::Hs, kAll) == Mode::None);
    CHECK(next_lower(Mode::None, kAll) == Mode::None);
    // Unsupported steps are skipped.
    CHECK(next_lower(Mode::Sdr104, kG1Ddr50) == Mode::Ddr50);
    CHECK(next_lower(Mode::Sdr104, 0u) == Mode::Hs);
    CHECK(next_lower(Mode::Sdr50, 0u) == Mode::Hs);
}

void classify() {
    CHECK(is_signal_error(kCrc));
    CHECK(is_signal_error(kErrCmdTimeout));
    CHECK(is_signal_error(kErrAutoCmd));
    CHECK(!is_signal_error(0u));
    CHECK(!is_signal_error(0x8000u | (1u << 25))); // ADMA error alone: not a bus signal problem
    CHECK(is_tuned(Mode::Sdr104) && is_tuned(Mode::Sdr50) && !is_tuned(Mode::Ddr50) && !is_tuned(Mode::Hs));
}

void tuned_mode_sequence() {
    Policy p{};
    // Two re-tunes, then a step down; counters reset after the step.
    CHECK(p.on_error(Mode::Sdr104, kAll, kCrc) == Action::Retune);
    CHECK(p.on_error(Mode::Sdr104, kAll, kCrc) == Action::Retune);
    CHECK(p.on_error(Mode::Sdr104, kAll, kCrc) == Action::StepDown);
    CHECK(p.retunes == 0u && p.errors == 0u);
    // A good transfer in between restarts the count.
    CHECK(p.on_error(Mode::Sdr50, kAll, kCrc) == Action::Retune);
    p.on_success();
    CHECK(p.on_error(Mode::Sdr50, kAll, kCrc) == Action::Retune);
    CHECK(p.on_error(Mode::Sdr50, kAll, kCrc) == Action::Retune);
    CHECK(p.on_error(Mode::Sdr50, kAll, kCrc) == Action::StepDown);
    // Non-signal failures and untracked modes never act.
    CHECK(p.on_error(Mode::Sdr104, kAll, 0u) == Action::None);
    CHECK(p.on_error(Mode::None, kAll, kCrc) == Action::None);
    CHECK(p.retunes == 0u && p.errors == 0u);
}

void failed_tuning_steps_down() {
    Policy p{};
    CHECK(p.on_error(Mode::Sdr104, kAll, kCrc) == Action::Retune);
    CHECK(p.after_retune(false) == Action::StepDown);
    CHECK(p.retunes == 0u);
    CHECK(p.after_retune(true) == Action::None);
}

void untuned_modes() {
    Policy p{};
    CHECK(p.on_error(Mode::Ddr50, kAll, kCrc) == Action::None);
    CHECK(p.on_error(Mode::Ddr50, kAll, kCrc) == Action::None);
    CHECK(p.on_error(Mode::Ddr50, kAll, kCrc) == Action::StepDown);
    // HS is the floor: errors there never ask for anything.
    for (int i = 0; i < 10; ++i)
        CHECK(p.on_error(Mode::Hs, kAll, kCrc) == Action::None);
}

void bounded() {
    // Worst case from SDR104 walks at most three steps before the floor stops it.
    Policy p{};
    Mode m = Mode::Sdr104;
    int steps = 0;
    for (int i = 0; i < 100; ++i) {
        const Action a = p.on_error(m, kAll, kCrc);
        if (a == Action::StepDown) {
            m = next_lower(m, kAll);
            ++steps;
        }
    }
    CHECK(steps == 3 && m == Mode::Hs);
}

} // namespace

int main() {
    ladder();
    classify();
    tuned_mode_sequence();
    failed_tuning_steps_down();
    untuned_modes();
    bounded();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("sd_retune: all checks passed");
    return 0;
}
