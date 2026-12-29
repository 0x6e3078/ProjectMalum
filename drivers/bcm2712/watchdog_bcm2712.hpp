// SPDX-License-Identifier: MIT
#pragma once
/* The BCM2712's hardware watchdog: it restarts the Pi when macOS is frozen.
 *
 * The power manager counts down from 15 seconds and resets the chip at zero. Two things refill it:
 *
 *   - An interrupt every second, from a compare channel of the 1 MHz system timer. EL2 routes it to all four
 *     cores, so any core that takes interrupts is enough. However busy the Pi is, that works: interrupts come
 *     before every thread.
 *   - A kernel thread every 5 seconds. Its priority is above every ordinary program's.
 *
 * The interrupts alone count for 2 minutes without the thread. So the Pi is frozen when no core takes an
 * interrupt for 15 seconds, or when interrupts still arrive but kernel threads haven't run for 2 minutes. It
 * can't tell whether programs or a disk make progress: a hanging desktop doesn't restart the Pi.
 *
 * Registers: Arm Trusted Firmware v2.12.0, plat/rpi/common/rpi3_pm.c and plat/rpi/rpi5/include/rpi_hw.h,
 * BSD-3-Clause; 65536 ticks a second: FreeBSD's bcm2835_wdog.c, BSD-2-Clause. The system timer as the source of
 * the interrupt, and starting only once it has arrived, follow Pectin's watchdog (github.com/Cosmo/pectin,
 * f1f70b59) by Cosmo; MIT. */
#include <stdint.h>

namespace malum::watchdog {

/* Power manager. It ignores writes without the password. PM_RSTS at 0x20 holds the boot partition and isn't written here. */
inline constexpr uint64_t kPowerPhys = 0x107d200000ULL;
inline constexpr uint32_t kPassword = 0x5a000000u;
inline constexpr uint32_t kControl = 0x1cu;   /* PM_RSTC */
inline constexpr uint32_t kCountdown = 0x24u; /* PM_WDOG, 20 bits */
inline constexpr uint32_t kActionMask = 0x30u;
inline constexpr uint32_t kFullReset = 0x20u;
inline constexpr uint32_t kFull = 15u << 16;

/* System timer. Channel 3 is free: the PL031 driver of macOS, which has this page as its clock, writes to
 * channels 0 and 1. */
inline constexpr uint64_t kTimerPhys = 0x107c003000ULL;
inline constexpr uint32_t kStatus = 0x00u; /* write 1 to clear a match */
inline constexpr uint32_t kCounter = 0x04u;
inline constexpr uint32_t kCompare = 0x18u; /* channel 3 */
inline constexpr uint32_t kMatch = 1u << 3;
inline constexpr uint32_t kIntId = 99u; /* GIC SPI 67 */

inline constexpr uint32_t kPeriodUs = 1000000u;
inline constexpr uint32_t kThreadPeriodMs = 5000u;
inline constexpr uint32_t kThreadLimitUs = 120000000u;

template <class Registers> class Watchdog {
  public:
    Registers power{}, timer{};

    void schedule(uint32_t us) noexcept {
        timer.wr32(kStatus, kMatch);
        timer.wr32(kCompare, timer.rd32(kCounter) + us);
        (void)timer.rd32(kStatus); /* the line is low before the handler returns */
    }

    void interrupt() noexcept {
        const uint32_t now = timer.rd32(kCounter);
        schedule(kPeriodUs);
        if (now - __atomic_load_n(&thread_at_, __ATOMIC_ACQUIRE) < kThreadLimitUs) refill();
        if (armed()) note_gap(interrupt_gap_, now - interrupt_at_);
        interrupt_at_ = now;
        __atomic_fetch_add(&interrupts_, 1u, __ATOMIC_RELEASE);
    }

    void thread() noexcept {
        const uint32_t now = timer.rd32(kCounter);
        refill();
        if (armed()) note_gap(thread_gap_, now - __atomic_load_n(&thread_at_, __ATOMIC_RELAXED));
        __atomic_store_n(&thread_at_, now, __ATOMIC_RELEASE);
    }

    /* The full countdown first: with an old value the reset could come at once. */
    void arm() noexcept {
        interrupt_gap_ = thread_gap_ = 0u;
        __atomic_store_n(&thread_at_, timer.rd32(kCounter), __ATOMIC_RELEASE);
        __atomic_store_n(&armed_, true, __ATOMIC_SEQ_CST);
        refill();
        power.wr32(kControl, kPassword | (power.rd32(kControl) & 0x00ffffffu & ~kActionMask) | kFullReset);
    }

    /* For good. The countdown goes on, so the Pi also restarts if the firmware never gets its call. */
    void stop() noexcept { __atomic_store_n(&stopped_, true, __ATOMIC_SEQ_CST); }

    uint32_t interrupts() const noexcept { return __atomic_load_n(&interrupts_, __ATOMIC_ACQUIRE); }
    uint32_t interrupt_gap_ms() const noexcept {
        return __atomic_load_n(&interrupt_gap_, __ATOMIC_RELAXED) / 1000u;
    }
    uint32_t thread_gap_ms() const noexcept {
        return __atomic_load_n(&thread_gap_, __ATOMIC_RELAXED) / 1000u;
    }

  private:
    bool armed() const noexcept { return __atomic_load_n(&armed_, __ATOMIC_SEQ_CST); }
    void refill() noexcept {
        if (armed() && !__atomic_load_n(&stopped_, __ATOMIC_SEQ_CST))
            power.wr32(kCountdown, kPassword | kFull);
    }
    static void note_gap(uint32_t &longest, uint32_t us) noexcept {
        if (us > longest) __atomic_store_n(&longest, us, __ATOMIC_RELAXED);
    }

    uint32_t interrupts_ = 0u, interrupt_at_ = 0u, thread_at_ = 0u;
    uint32_t interrupt_gap_ = 0u, thread_gap_ = 0u;
    bool armed_ = false, stopped_ = false;
};

/* Whether `word` is one of the words of `args`. */
constexpr bool has_word(const char *args, const char *word) noexcept {
    if (!args) return false;
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    while (*args) {
        const char *w = word;
        while (*w && *args == *w) {
            ++args;
            ++w;
        }
        if (!*w && (!*args || space(*args))) return true;
        while (*args && !space(*args))
            ++args;
        while (space(*args))
            ++args;
    }
    return false;
}

/* Once the startup disk is found. malum_watchdog=0 in cmdline.txt or the packed boot arguments leaves it off. */
void start() noexcept;

/* Last step before PSCI: the firmware restarts and turns off the Pi with the same countdown, set to a few
 * microseconds, and a refill would put that off. Takes no locks. */
void stop() noexcept;

} // namespace malum::watchdog
