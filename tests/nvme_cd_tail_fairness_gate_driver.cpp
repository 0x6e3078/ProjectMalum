// SPDX-License-Identifier: MIT
/* Deterministic fake-clock + real-thread native/TSAN tests for Task CD:
 * tail fairness gate, oldest-waiter timestamp preservation, BG-to-BG barging guard,
 * and < 16.7 ms anti-starvation promotion admission/wakeup.
 *
 * Compiles REAL slot-admission/fairness functions (reset_tail_pace_locked,
 * wake_offline_waiters_locked, tail_state_locked, try_acquire_slot_locked,
 * try_acquire_slot, unlock_and_sleep, acquire_slot, release_slot) directly from
 * drivers/bcm2712/nvme_bcm2712.cpp.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "nvme_io_slots.hpp"
#include "nvme_tail_chunk.hpp"

namespace slots = malum::nvme::slots;
namespace tail = malum::nvme::tail;

namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kIoSlots = 63u;
constexpr int kThreadUnint = 0;
constexpr int kThreadWaiting = -1;
constexpr int kThreadAwakened = 0;

std::atomic<int> g_failures{0};
const char *g_case = "";

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            g_failures.fetch_add(1, std::memory_order_relaxed);                                              \
        }                                                                                                    \
    } while (0)

std::atomic<bool> g_use_fake_clock{false};
std::atomic<uint64_t> g_fake_now_us{100000ULL};

uint64_t now_usec() noexcept {
    if (g_use_fake_clock.load(std::memory_order_acquire)) {
        return g_fake_now_us.load(std::memory_order_acquire);
    }
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

struct IOLock {
    std::mutex m;
};
void kpi_IOLockLock(IOLock *l) noexcept {
    l->m.lock();
}
void kpi_IOLockUnlock(IOLock *l) noexcept {
    l->m.unlock();
}

namespace platform {
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lk) noexcept : l(lk) { kpi_IOLockLock(l); }
    ~ScopedIoLock() { kpi_IOLockUnlock(l); }
};
} // namespace platform

std::mutex g_sleep_m;
std::condition_variable g_sleep_cv;
std::atomic<uint64_t> g_sleep_gen{0ULL};
std::atomic<uint64_t> g_wake_one_calls{0ULL};
std::atomic<uint64_t> g_wake_all_calls{0ULL};
thread_local uint64_t t_prepared_gen = 0ULL;
thread_local uint64_t t_deadline_ns = 0ULL;

void kpi_clock_get_uptime(uint64_t *out) noexcept {
    if (g_use_fake_clock.load(std::memory_order_acquire)) {
        *out = g_fake_now_us.load(std::memory_order_acquire) * 1000ULL;
        return;
    }
    *out = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs_out) noexcept {
    *abs_out = ns;
}
int kpi_assert_wait_deadline(void *, int, uint64_t deadline) noexcept {
    t_prepared_gen = g_sleep_gen.load(std::memory_order_acquire);
    t_deadline_ns = deadline;
    return kThreadWaiting;
}
int kpi_thread_block(void *) noexcept {
    std::unique_lock<std::mutex> ul(g_sleep_m);
    const uint64_t gen = t_prepared_gen;
    uint64_t now_ns = 0ULL;
    kpi_clock_get_uptime(&now_ns);
    if (t_deadline_ns > now_ns) {
        g_sleep_cv.wait_for(ul, std::chrono::nanoseconds(t_deadline_ns - now_ns),
                            [gen]() { return g_sleep_gen.load(std::memory_order_acquire) != gen; });
    }
    return kThreadAwakened;
}
int kpi_thread_wakeup_prim(void *, bool one_thread, int) noexcept {
    if (one_thread)
        g_wake_one_calls.fetch_add(1ULL, std::memory_order_relaxed);
    else
        g_wake_all_calls.fetch_add(1ULL, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lg(g_sleep_m);
        g_sleep_gen.fetch_add(1ULL, std::memory_order_release);
    }
    g_sleep_cv.notify_all();
    return 0;
}

struct NvmeDriver {
    bool online = true;
    IOLock *lock = nullptr;
    slots::Table<kIoSlots> io{};
    uint32_t io_free_waiters = 0u;
    uint8_t tail_slot_class[kIoSlots]{};
    uint32_t tail_fg_reads_in_flight = 0u;
    uint32_t tail_fg_in_flight = 0u;
    uint32_t tail_bg_in_flight = 0u;
    uint32_t tail_bg_writes_in_flight = 0u;
    uint32_t tail_fg_waiters = 0u;
    uint32_t tail_fg_read_waiters = 0u;
    uint32_t tail_bg_waiters = 0u;
    uint32_t tail_bg_other_waiters = 0u;
    uint64_t tail_last_fg_read_us = 0ULL;
    uint64_t tail_oldest_bg_wait_us = 0ULL;
    uint64_t tail_slot_start_us[kIoSlots]{};
    uint64_t tail_oldest_fg_read_start_us = 0ULL;
    tail::Config tail_cfg{};
    tail::PaceState tail_pace{};
    uint64_t tail_split_reqs = 0ULL;
    uint64_t tail_split_chunks = 0ULL;
    uint64_t tail_fg_read_signals = 0ULL;
    uint64_t tail_bg_throttled = 0ULL;
    uint64_t tail_bg_promoted = 0ULL;
    uint64_t tail_bg_paced = 0ULL;
};

#include "nvme_cd_real.inc"

void init_driver(NvmeDriver &d, IOLock &lk, uint32_t chunk_kb, uint32_t pace_us = 0u) {
    d = NvmeDriver{};
    d.lock = &lk;
    d.online = true;
    d.tail_cfg = tail::Config{};
    d.tail_cfg.hw_slots = kIoSlots;
    d.tail_cfg.bg_chunk_bytes = tail::sanitize_chunk_bytes(chunk_kb, 512u, 1024u * 1024u);
    d.tail_cfg.bg_pace_us = tail::sanitize_pace_us(pace_us);
    d.tail_pace.reset(d.tail_cfg.bg_credit_bytes);
}

/* 1. Deterministic fake-clock test: Bulk reads and fresh barging must NOT clobber oldest_bg_wait_us. */
void test_fake_clock_oldest_wait_preserved() {
    g_case = "fake_clock_oldest_wait_preserved";
    g_use_fake_clock.store(true, std::memory_order_release);
    g_fake_now_us.store(100000ULL, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 0u);

    int fg = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    int bg_holder = try_acquire_slot(d, tail::SlotClass::BgWrite, true);
    CHECK(fg >= 0 && bg_holder >= 0);

    {
        platform::ScopedIoLock guard(d.lock);
        d.tail_bg_waiters = 1u;
        d.tail_bg_other_waiters = 0u;
        d.tail_oldest_bg_wait_us = 100000ULL;
    }

    for (int k = 1; k <= 10; ++k) {
        g_fake_now_us.store(100000ULL + static_cast<uint64_t>(k) * 1000ULL, std::memory_order_release);
        int bulk = try_acquire_slot(d, tail::SlotClass::Bulk, false);
        CHECK(bulk >= 0);
        CHECK(d.tail_oldest_bg_wait_us == 100000ULL);
        if (bulk >= 0) release_slot(d, bulk);
    }

    release_slot(d, bg_holder, 256u * 1024u);
    int oldest_slot = -1;
    {
        platform::ScopedIoLock guard(d.lock);
        d.tail_bg_waiters = 0u;
        oldest_slot = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 100000ULL, 110000ULL);
        CHECK(oldest_slot >= 0);
        CHECK(d.tail_oldest_bg_wait_us == 0ULL);
    }
    if (oldest_slot >= 0) release_slot(d, oldest_slot, 256u * 1024u);
    release_slot(d, fg);
    g_use_fake_clock.store(false, std::memory_order_release);
}

/* 2. Deterministic fake-clock test: BG-to-BG barging guard exact threshold (bg_fair_yield_us = 5000 us). */
void test_fake_clock_bg_barging_guard() {
    g_case = "fake_clock_bg_barging_guard";
    g_use_fake_clock.store(true, std::memory_order_release);
    g_fake_now_us.store(100000ULL, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 0u);
    CHECK(d.tail_cfg.bg_starve_us == 10000u);
    CHECK(tail::bg_fair_yield_us(d.tail_cfg) == 5000u);

    int fg = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    CHECK(fg >= 0);

    {
        platform::ScopedIoLock guard(d.lock);
        d.tail_bg_waiters = 1u;
        d.tail_bg_other_waiters = 0u;
        d.tail_oldest_bg_wait_us = 100000ULL;
    }

    /* Before yield threshold (age = 4999 us): fresh BG writer IS allowed (no per-chunk convoying). */
    g_fake_now_us.store(104999ULL, std::memory_order_release);
    int barger_early = try_acquire_slot(d, tail::SlotClass::BgWrite, true);
    CHECK(barger_early >= 0);
    CHECK(d.tail_oldest_bg_wait_us == 100000ULL);
    if (barger_early >= 0) release_slot(d, barger_early, 256u * 1024u);

    /* At exact yield threshold (age = 5000 us): fresh BG writer AND newer waiter MUST yield. */
    g_fake_now_us.store(105000ULL, std::memory_order_release);
    const uint64_t throt0 = d.tail_bg_throttled;
    CHECK(try_acquire_slot(d, tail::SlotClass::BgWrite, true) == -1);
    CHECK(d.tail_bg_throttled == throt0 + 1ULL);

    int fl = -1, bulk = -1, oldest = -1;
    {
        platform::ScopedIoLock guard(d.lock);
        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 102000ULL, 105000ULL) == -1);
        /* Flush (FgPriority) and Bulk (large read) are NEVER delayed by BG write yield guard. */
        fl = try_acquire_slot_locked(d, tail::SlotClass::FgPriority, false, 0ULL, 105000ULL);
        bulk = try_acquire_slot_locked(d, tail::SlotClass::Bulk, false, 0ULL, 105000ULL);
        CHECK(fl >= 0 && bulk >= 0);
        CHECK(d.tail_oldest_bg_wait_us == 100000ULL);
        /* Multi-waiter wake target promotes to BulkAll when fair-yield is due. */
        d.tail_bg_waiters = 2u;
        CHECK(tail::choose_wake_target(d.tail_cfg, tail_state_locked(d, 105000ULL)) ==
              tail::WakeTarget::BulkAll);
        d.tail_bg_waiters = 1u;
        /* Oldest BG waiter (100000 <= 100000) IS immediately admitted and clears oldest_bg_wait_us. */
        oldest = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 100000ULL, 105000ULL);
        CHECK(oldest >= 0);
        CHECK(d.tail_oldest_bg_wait_us == 0ULL);
        d.tail_bg_waiters = 0u;
    }
    if (fl >= 0) release_slot(d, fl);
    if (bulk >= 0) release_slot(d, bulk);
    if (oldest >= 0) release_slot(d, oldest, 256u * 1024u);
    release_slot(d, fg);
    g_use_fake_clock.store(false, std::memory_order_release);
}

/* 3. Deterministic fake-clock test: anti-starvation promotion wakes & admits at exact bg_starve_us (10 ms)
 *    under full 63-slot FG saturation while keeping 62/63 slots FG. */
void test_fake_clock_promotion_under_fg_saturation() {
    g_case = "fake_clock_promotion_under_fg_saturation";
    g_use_fake_clock.store(true, std::memory_order_release);
    g_fake_now_us.store(100000ULL, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 0u);

    std::vector<int> fg_slots;
    for (uint32_t i = 0; i < kIoSlots - 1u; ++i) {
        int s = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(s >= 0);
        if (s >= 0) fg_slots.push_back(s);
    }
    CHECK(fg_slots.size() == kIoSlots - 1u);

    int bg_promo = -1;
    {
        platform::ScopedIoLock guard(d.lock);
        d.tail_fg_waiters = 3u;
        d.tail_fg_read_waiters = 3u;
        d.tail_bg_waiters = 1u;
        d.tail_bg_other_waiters = 0u;
        d.tail_oldest_bg_wait_us = 100000ULL;

        tail::State st_before = tail_state_locked(d, 109999ULL);
        CHECK(tail::choose_wake_target(d.tail_cfg, st_before) == tail::WakeTarget::ForegroundOne);
        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 100000ULL, 109999ULL) == -1);
        CHECK(d.tail_bg_promoted == 0ULL);

        tail::State st_at = tail_state_locked(d, 110000ULL);
        CHECK(tail::choose_wake_target(d.tail_cfg, st_at) == tail::WakeTarget::BulkOne);
        d.tail_bg_waiters = 2u;
        CHECK(tail::choose_wake_target(d.tail_cfg, tail_state_locked(d, 110000ULL)) ==
              tail::WakeTarget::BulkAll);
        d.tail_bg_waiters = 1u;

        bg_promo = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 100000ULL, 110000ULL);
        CHECK(bg_promo >= 0);
        CHECK(d.tail_bg_promoted == 1ULL);
        CHECK(d.tail_bg_in_flight == 1u);
        CHECK(d.tail_oldest_bg_wait_us == 0ULL);

        /* With 1 BG already in flight, a 2nd overdue BG must NOT steal the last slot from waiting FG. */
        d.tail_oldest_bg_wait_us = 100000ULL;
        tail::State st_second = tail_state_locked(d, 110000ULL);
        st_second.free_slots = 1u;
        CHECK(tail::choose_wake_target(d.tail_cfg, st_second) == tail::WakeTarget::ForegroundOne);
        bool prom2 = false, throt2 = false;
        CHECK(!tail::can_admit(d.tail_cfg, st_second, tail::SlotClass::BgWrite, true, 100000ULL, &prom2,
                               &throt2));
        CHECK(!prom2 && throt2);

        d.tail_fg_waiters = 0u;
        d.tail_fg_read_waiters = 0u;
        d.tail_bg_waiters = 0u;
        d.tail_oldest_bg_wait_us = 0ULL;
    }
    if (bg_promo >= 0) release_slot(d, bg_promo, 256u * 1024u);
    for (int s : fg_slots)
        release_slot(d, s);
    g_use_fake_clock.store(false, std::memory_order_release);
}

/* 4. Real-thread FG-reserve saturation promotion: BG writer wakes and acquires in < 16.7 ms. */
void test_real_thread_fg_reserve_promotion_cap() {
    g_case = "real_thread_fg_reserve_promotion_cap";
    g_use_fake_clock.store(false, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 0u);

    std::vector<int> fg_slots;
    for (uint32_t i = 0; i < kIoSlots - d.tail_cfg.fg_reserve; ++i) {
        int s = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(s >= 0);
        if (s >= 0) fg_slots.push_back(s);
    }

    std::atomic<uint64_t> wait_us{0ULL};
    std::atomic<int> acquired_slot{-1};
    std::thread bg_t([&]() {
        const uint64_t t0 = now_usec();
        int s = acquire_slot(d, tail::SlotClass::BgWrite, true);
        wait_us.store(now_usec() - t0, std::memory_order_release);
        acquired_slot.store(s, std::memory_order_release);
        if (s >= 0) release_slot(d, s, 256u * 1024u);
    });
    bg_t.join();

    CHECK(acquired_slot.load() >= 0);
    CHECK(d.tail_bg_promoted >= 1ULL);
    CHECK(wait_us.load() >= 9000ULL);
    CHECK(wait_us.load() < 16700ULL);
    std::printf("cd_fg_reserve_promo: wait_us=%llu promo=%llu\n",
                static_cast<unsigned long long>(wait_us.load()),
                static_cast<unsigned long long>(d.tail_bg_promoted));

    for (int s : fg_slots)
        release_slot(d, s);
    CHECK(d.tail_fg_in_flight == 0u && d.tail_bg_in_flight == 0u && d.tail_bg_waiters == 0u);
}

/* 5. Real-thread 3-BG-writer + 2-FG + Flush + Bulk contention + mid-flight offline wakeup. */
void test_real_thread_three_bg_writers_fairness() {
    g_case = "real_thread_three_bg_writers_fairness";
    g_use_fake_clock.store(false, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 0u);

    /* Quiet single-writer check: zero throttles, zero paces. */
    for (int i = 0; i < 64; ++i) {
        int s = acquire_slot(d, tail::SlotClass::BgWrite, true);
        CHECK(s >= 0);
        if (s >= 0) release_slot(d, s, 256u * 1024u);
    }
    CHECK(d.tail_bg_throttled == 0ULL && d.tail_bg_paced == 0ULL && d.tail_bg_promoted == 0ULL);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> fg_done{0}, bg1{0}, bg2{0}, bg3{0}, fl_done{0}, bulk_done{0};
    std::atomic<uint64_t> max_bg_wait_us{0};

    auto run_fg = [&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(120));
            release_slot(d, s);
            fg_done.fetch_add(1ULL, std::memory_order_relaxed);
        }
    };
    auto run_bg = [&](std::atomic<uint64_t> &cnt) {
        while (!stop.load(std::memory_order_acquire)) {
            const uint64_t t0 = now_usec();
            int s = acquire_slot(d, tail::SlotClass::BgWrite, true);
            const uint64_t w = now_usec() - t0;
            uint64_t prev = max_bg_wait_us.load(std::memory_order_relaxed);
            while (w > prev && !max_bg_wait_us.compare_exchange_weak(prev, w)) {
            }
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            release_slot(d, s, 256u * 1024u);
            cnt.fetch_add(1ULL, std::memory_order_relaxed);
        }
    };
    auto run_fl = [&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::FgPriority, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(80));
            release_slot(d, s);
            fl_done.fetch_add(1ULL, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    };
    auto run_bulk = [&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::Bulk, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(150));
            release_slot(d, s);
            bulk_done.fetch_add(1ULL, std::memory_order_relaxed);
        }
    };

    std::thread tf1(run_fg), tf2(run_fg), tb1(run_bg, std::ref(bg1)), tb2(run_bg, std::ref(bg2)),
        tb3(run_bg, std::ref(bg3)), tfl(run_fl), tbk(run_bulk);
    std::this_thread::sleep_for(std::chrono::milliseconds(160));
    stop.store(true, std::memory_order_release);
    {
        platform::ScopedIoLock guard(d.lock);
        __atomic_store_n(&d.online, false, __ATOMIC_RELEASE);
        wake_offline_waiters_locked(d);
    }
    tf1.join();
    tf2.join();
    tb1.join();
    tb2.join();
    tb3.join();
    tfl.join();
    tbk.join();

    CHECK(fg_done.load() > 20ULL);
    CHECK(bg1.load() > 10ULL && bg2.load() > 10ULL && bg3.load() > 10ULL);
    CHECK(fl_done.load() > 5ULL && bulk_done.load() > 20ULL);
    CHECK(max_bg_wait_us.load() < 16700ULL);
    CHECK(d.tail_fg_waiters == 0u && d.tail_bg_waiters == 0u && d.tail_bg_other_waiters == 0u);
    CHECK(d.tail_fg_in_flight == 0u && d.tail_bg_in_flight == 0u && d.tail_bg_writes_in_flight == 0u);
    CHECK(d.tail_oldest_bg_wait_us == 0ULL);
    std::printf("cd_3bg_fairness: fg=%llu bg1=%llu bg2=%llu bg3=%llu fl=%llu bulk=%llu max_bg_wait_us=%llu "
                "throt=%llu promo=%llu\n",
                static_cast<unsigned long long>(fg_done.load()), static_cast<unsigned long long>(bg1.load()),
                static_cast<unsigned long long>(bg2.load()), static_cast<unsigned long long>(bg3.load()),
                static_cast<unsigned long long>(fl_done.load()),
                static_cast<unsigned long long>(bulk_done.load()),
                static_cast<unsigned long long>(max_bg_wait_us.load()),
                static_cast<unsigned long long>(d.tail_bg_throttled),
                static_cast<unsigned long long>(d.tail_bg_promoted));
}

/* 6. Default-OFF Boot2 fast path & explicit 20 ms starve override still honored. */
void test_default_off_and_explicit_override() {
    g_case = "default_off_and_explicit_override";
    g_use_fake_clock.store(false, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 0u, 80u);
    CHECK(!d.tail_cfg.enabled());
    CHECK(!d.tail_cfg.pace_enabled());
    int s = acquire_slot(d, tail::SlotClass::BgWrite, true);
    CHECK(s >= 0);
    if (s >= 0) release_slot(d, s);
    CHECK(d.tail_bg_throttled == 0ULL && d.tail_bg_paced == 0ULL);

    init_driver(d, lk, 256u, 0u);
    d.tail_cfg.bg_starve_us = 20000u;
    CHECK(tail::bg_fair_yield_us(d.tail_cfg) == 10000u);
}

} // namespace

int main() {
    test_fake_clock_oldest_wait_preserved();
    test_fake_clock_bg_barging_guard();
    test_fake_clock_promotion_under_fg_saturation();
    test_real_thread_fg_reserve_promotion_cap();
    test_real_thread_three_bg_writers_fairness();
    test_default_off_and_explicit_override();
    if (g_failures.load() != 0) return 1;
    std::printf("nvme_cd_tail_fairness_gate: OK\n");
    return 0;
}
