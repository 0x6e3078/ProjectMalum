// SPDX-License-Identifier: MIT
/* Host test for core/kext/irq_wait.hpp: real threads stand in for the interrupt, a condition variable for the kernel's
 * wait queue. */
#include "irq_wait.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <thread>

namespace {
using Clock = std::chrono::steady_clock;
using std::chrono::microseconds;

int g_failures = 0;
const char *g_case = "";
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

struct HostWait {
    /* Like assert_wait: prepare() queues the thread under the lock, so a wake before block() is not lost. */
    std::mutex *simple;
    std::condition_variable *queue;
    uint64_t *wakes;
    static thread_local uint64_t seen;
    static thread_local Clock::time_point until;
    static std::atomic<int> pauses, naps;
    static thread_local bool interrupts_off;

    static bool may_sleep() { return !interrupts_off; }
    bool init() {
        simple = new std::mutex;
        queue = new std::condition_variable;
        wakes = new uint64_t{0};
        return true;
    }
    uint64_t now_us() const {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<microseconds>(Clock::now().time_since_epoch()).count());
    }
    void pause(uint64_t) const {
        ++pauses;
        std::this_thread::yield();
    }
    int lock() {
        simple->lock();
        return 0;
    }
    void unlock(int) { simple->unlock(); }
    bool prepare(void *, uint32_t us) {
        seen = *wakes;
        until = Clock::now() + microseconds(us);
        ++naps;
        return true;
    }
    void block() {
        std::unique_lock held(*simple);
        queue->wait_until(held, until, [&] { return *wakes != seen; });
    }
    void wake(void *) {
        ++*wakes;
        queue->notify_all();
    }
};
thread_local uint64_t HostWait::seen;
thread_local Clock::time_point HostWait::until;
std::atomic<int> HostWait::pauses, HostWait::naps;
thread_local bool HostWait::interrupts_off;

using Wait = malum::InterruptWait<HostWait>;

/* A device with a level-triggered interrupt: it fires when done and unmasked, in either order. */
struct Device {
    Wait &irq;
    bool wired = true;
    std::mutex m;
    bool done = false, unmasked = false;
    int fired = 0;

    explicit Device(Wait &w) : irq(w) {}

    void level() { /* m held */
        if (!done || !unmasked || !wired) return;
        unmasked = false; /* the handler masks it */
        ++fired;
        irq.signal();
    }
    void finish() {
        std::lock_guard held(m);
        done = true;
        level();
    }
    void mask(bool on) {
        std::lock_guard held(m);
        unmasked = !on;
        level();
    }
    bool ready() {
        std::lock_guard held(m);
        return done;
    }
    bool wait(const Wait::Limits &limits) {
        return irq.until(limits, [&] { return ready(); }, [&] { mask(false); }, [&] { mask(true); });
    }
};

void begin(const char *name) {
    g_case = name;
    HostWait::pauses = HostWait::naps = 0;
}

void run() {
    static Wait irq{};
    begin("polls until enabled");
    {
        Device d{irq};
        std::thread t([&] {
            std::this_thread::sleep_for(microseconds(3000));
            d.finish();
        });
        CHECK(!irq.enabled());
        irq.signal(); /* before enable(): must not touch the missing lock */
        CHECK(d.wait({20u, 10000u, 5000000u}));
        t.join();
        CHECK(HostWait::naps == 0 && HostWait::pauses > 0 && irq.stats().sleeps == 0);
    }
    CHECK(irq.enable() && irq.enabled());

    begin("already done");
    {
        Device d{irq};
        d.finish();
        CHECK(d.wait({20u, 10000u, 0u}));
        CHECK(HostWait::naps == 0 && HostWait::pauses == 0);
    }

    begin("sleeps instead of polling");
    {
        Device d{irq};
        std::thread t([&] {
            std::this_thread::sleep_for(microseconds(20000));
            d.finish();
        });
        CHECK(d.wait({0u, 2000000u, 5000000u}));
        t.join();
        CHECK(HostWait::pauses == 0 && HostWait::naps == 1 && d.fired == 1 && irq.stats().sleeps == 1);
    }

    begin("polls with interrupts off");
    {
        Device d{irq};
        const uint64_t spun = irq.stats().spun;
        std::thread t([&] {
            std::this_thread::sleep_for(microseconds(3000));
            d.finish();
        });
        HostWait::interrupts_off = true;
        CHECK(d.wait({0u, 2000000u, 5000000u}));
        HostWait::interrupts_off = false;
        t.join();
        CHECK(HostWait::naps == 0 && HostWait::pauses > 0 && d.fired == 0);
        CHECK(irq.enabled() && irq.stats().spun == spun + 1);
    }

    begin("a late handler of the last request");
    for (int i = 0; i < 3000; ++i) {
        /* It silences the device after this wait has unmasked it. Its signal has to make the wait unmask again. */
        Device d{irq};
        std::thread late([&] {
            for (volatile int n = 0; n < i % 61 * 40;)
                n = n + 1;
            {
                std::lock_guard held(d.m);
                d.unmasked = false;
            }
            irq.signal();
            d.finish();
        });
        const auto start = Clock::now();
        CHECK(d.wait({0u, 3000000u, 9000000u}));
        CHECK(Clock::now() - start < std::chrono::seconds(2));
        late.join();
        if (g_failures) return;
    }

    begin("done between the look and the unmask");
    for (int i = 0; i < 20000; ++i) {
        Device d{irq};
        std::thread t;
        bool looked = false;
        const auto start = Clock::now();
        /* finish() lands after done() said no and before unmask(): the level must still fire. */
        CHECK(irq.until(
            {0u, 3000000u, 9000000u},
            [&] {
                const bool was = d.ready();
                if (!looked) d.finish();
                looked = true;
                return was;
            },
            [&] { d.mask(false); }, [&] { d.mask(true); }));
        CHECK(Clock::now() - start < std::chrono::seconds(2));
        if (g_failures) return;
    }

    begin("a race on every side");
    for (int i = 0; i < 3000; ++i) {
        Device d{irq};
        std::thread t([&] {
            for (volatile int n = 0; n < i % 97 * 40;)
                n = n + 1;
            d.finish();
        });
        const auto start = Clock::now();
        CHECK(d.wait({static_cast<uint32_t>(i % 3) * 5u, 3000000u, 9000000u}));
        CHECK(Clock::now() - start < std::chrono::seconds(2)); /* a lost wake-up would take the whole nap */
        t.join();
        if (g_failures) return;
    }
    CHECK(irq.enabled());

    begin("never done");
    {
        Device d{irq};
        const auto start = Clock::now();
        CHECK(!d.wait({20u, 5000u, 30000u}));
        CHECK(Clock::now() - start >= microseconds(30000));
        CHECK(irq.enabled()); /* a dead device says nothing about the interrupt */
    }

    begin("a stale ticket does not sleep");
    {
        const uint32_t ticket = irq.ticket();
        irq.signal();
        CHECK(irq.sleep(ticket, 5000000u));
        CHECK(HostWait::naps == 0);
        CHECK(!irq.sleep(irq.ticket(), 1000u));
    }

    begin("the interrupt never comes");
    for (uint32_t n = 1; n <= Wait::kMaxMissed; ++n) {
        Device d{irq};
        d.wired = false;
        std::thread t([&] {
            std::this_thread::sleep_for(microseconds(500));
            d.finish();
        });
        CHECK(d.wait({0u, 30000u, 5000000u})); /* the answer is still right */
        t.join();
        CHECK(irq.enabled() == (n < Wait::kMaxMissed));
    }
    {
        Device d{irq};
        d.wired = false;
        HostWait::naps = 0;
        std::thread t([&] {
            std::this_thread::sleep_for(microseconds(2000));
            d.finish();
        });
        CHECK(d.wait({0u, 30000u, 5000000u}));
        t.join();
        CHECK(HostWait::naps == 0); /* polling again */
    }
}
} // namespace

int main() {
    run();
    if (g_failures) return 1;
    std::puts("irq_wait: OK");
    return 0;
}
