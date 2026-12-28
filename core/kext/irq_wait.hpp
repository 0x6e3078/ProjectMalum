#pragma once
/* Waiting for a device: poll briefly, then sleep until its interrupt instead of keeping a core busy.
 *
 * The interrupt only ends a sleep early. Whether the device is done is always read from the device, and every
 * sleep is bounded, so a lost interrupt costs one nap and never a wrong answer. After kMaxMissed naps in a row
 * that ran out although the device was done, the interrupt is taken for dead and all waits poll again.
 *
 * Kernel is irq_kernel.hpp in the kext and a pthread stand-in in tests/irq_wait_driver.cpp. */
#include <stdint.h>

namespace malum {

struct WaitStats {
    bool interrupts; /* false: polling */
    uint64_t sleeps;
    uint64_t spun; /* waits that ended while still polling, before the first sleep */
};

template <class Kernel> class InterruptWait {
  public:
    static constexpr uint32_t kMaxMissed = 3u;

    bool enable() noexcept {
        if (!__atomic_load_n(&ready_, __ATOMIC_ACQUIRE)) {
            if (!kernel_.init()) return false;
            __atomic_store_n(&ready_, true, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&on_, true, __ATOMIC_RELEASE);
        return true;
    }
    void disable() noexcept { __atomic_store_n(&on_, false, __ATOMIC_RELEASE); }
    bool enabled() const noexcept { return __atomic_load_n(&on_, __ATOMIC_ACQUIRE); }

    /* Interrupt handler, after it has silenced the device. Also wakes a sleeper by hand.
     * Dekker zero-waiter skip: increment count_ (SEQ_CST), then load sleeping_waiters_ (SEQ_CST).
     * When 0 threads are sleeping on this channel (99.99% of async high-IOPS NVMe IRQs), return
     * immediately without disabling interrupts, taking kernel_.lock(), or calling thread_wakeup_prim. */
    void signal() noexcept {
        if (!__atomic_load_n(&ready_, __ATOMIC_ACQUIRE)) return;
        (void)__atomic_fetch_add(&count_, 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&sleeping_waiters_, __ATOMIC_SEQ_CST) == 0u) return;
        const auto held = kernel_.lock();
        kernel_.wake(&count_);
        kernel_.unlock(held);
    }

    /* Take a ticket before looking at the device: a signal after that ends the sleep, or prevents it. */
    uint32_t ticket() const noexcept { return __atomic_load_n(&count_, __ATOMIC_ACQUIRE); }
    uint32_t sleeping_waiters() const noexcept {
        return __atomic_load_n(&sleeping_waiters_, __ATOMIC_RELAXED);
    }

    /* Sleep until a signal later than `ticket`, at most `us`. False when the time ran out. */
    bool sleep(uint32_t ticket, uint32_t us) noexcept {
        (void)__atomic_fetch_add(&sleeping_waiters_, 1u, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST); /* ARM64 dmb ish before count_ check (Dekker pair) */
        if (__atomic_load_n(&count_, __ATOMIC_SEQ_CST) != ticket) {
            (void)__atomic_fetch_sub(&sleeping_waiters_, 1u, __ATOMIC_RELEASE);
            return true;
        }
        const auto held = kernel_.lock();
        const bool wait =
            __atomic_load_n(&count_, __ATOMIC_ACQUIRE) == ticket && kernel_.prepare(&count_, us);
        kernel_.unlock(held);
        if (wait) kernel_.block();
        (void)__atomic_fetch_sub(&sleeping_waiters_, 1u, __ATOMIC_RELEASE);
        return this->ticket() != ticket;
    }

    struct Limits {
        uint32_t spin_us; /* poll this long first: a sleep and wake-up costs about as much */
        uint32_t nap_us;  /* longest single sleep */
        uint64_t total_us;
    };

    /* Until done() is true; false after limits.total_us. unmask() lets the device interrupt, mask() stops it. The
     * device has to interrupt at once if it is already done when it is unmasked (level-triggered). */
    template <class Done, class Unmask, class Mask>
    bool until(const Limits &limits, Done done, Unmask unmask, Mask mask) noexcept {
        const uint64_t start = kernel_.now_us();
        bool slept = false;
        for (;;) {
            const uint32_t before = ticket();
            /* The clock first: a thread that lost the CPU past the limit still sees a finished device. */
            const uint64_t elapsed = kernel_.now_us() - start;
            if (done()) {
                if (!slept) __atomic_add_fetch(&spun_, 1u, __ATOMIC_RELAXED);
                return true;
            }
            if (elapsed >= limits.total_us) return false;
            /* may_sleep(): never with interrupts off, as in a panic. */
            if (!enabled() || elapsed < limits.spin_us || !kernel_.may_sleep()) {
                kernel_.pause(elapsed);
                continue;
            }
            slept = true;
            unmask();
            /* Mandatory post-unmask re-check: catch completions that arrived while masked (critical for
             * edge-triggered MSI-X) so zero interrupts are ever missed before sleeping. */
            if (done()) {
                mask();
                return true;
            }
            const bool woken = sleep(before, limits.nap_us);
            mask();
            __atomic_add_fetch(&sleeps_, 1u, __ATOMIC_RELAXED);
            if (woken) {
                missed_ = 0u;
            } else if (done()) {
                if (++missed_ >= kMaxMissed) disable();
                return true;
            }
        }
    }

    WaitStats stats() const noexcept {
        return {enabled(), __atomic_load_n(&sleeps_, __ATOMIC_RELAXED),
                __atomic_load_n(&spun_, __ATOMIC_RELAXED)};
    }

  private:
    Kernel kernel_;
    uint32_t count_;
    uint32_t missed_;
    uint64_t sleeps_;
    uint64_t spun_;
    bool ready_;
    bool on_;
    uint32_t sleeping_waiters_; /* fits in existing 6B tail padding: +0B sizeof(DeviceInterrupt) */
};

} // namespace malum
