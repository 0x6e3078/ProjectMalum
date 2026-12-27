// SPDX-License-Identifier: MIT
/* Deterministic fake-clock + real-thread native/TSAN tests for Task CG:
 * independent offline edge-case audit of CD (009721fd) fairness guard:
 *   1. Sleeping oldest Bulk read must not false-gate BgWrite waiters.
 *   2. Promoted younger BgWrite must yield to older waiting BgWrite.
 *   3. Admitting the oldest waiter must preserve the next-oldest waiter's exact timestamp.
 *   4. Controller pace reset must not corrupt active intrusive wait lists.
 *   5. Real-thread multi-BG-writer stress, FG-saturation promotion order, and offline wakes.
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
    uint64_t tail_fg_read_signals = 0ULL;
    uint64_t tail_bg_throttled = 0ULL;
    uint64_t tail_bg_promoted = 0ULL;
    uint64_t tail_bg_paced = 0ULL;
};

#include "nvme_cg_real.inc"

void init_driver(NvmeDriver &d, IOLock &lk, uint32_t bg_chunk_kb = 256u, uint32_t pace_us = 0u) noexcept {
    d = NvmeDriver{};
    d.lock = &lk;
    d.online = true;
    d.tail_cfg = tail::Config{};
    d.tail_cfg.bg_chunk_bytes = bg_chunk_kb * 1024u;
    d.tail_cfg.hw_slots = kIoSlots;
    d.tail_cfg.bg_pace_us = pace_us;
    d.tail_pace.reset(d.tail_cfg.bg_credit_bytes);
}

void sync_oldest(NvmeDriver &d) noexcept {
    d.tail_oldest_bg_wait_us = tail::min_nonzero_u64(
        d.tail_pace.bg_write_wait_head ? d.tail_pace.bg_write_wait_head->wait_start_us : 0ULL,
        d.tail_pace.bg_other_wait_head ? d.tail_pace.bg_other_wait_head->wait_start_us : 0ULL);
}

void test_fake_clock_sleeping_bulk_does_not_false_gate_bg_write() {
    g_case = "fake_clock_sleeping_bulk_no_false_gate";
    g_use_fake_clock.store(true, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk);

    g_fake_now_us.store(100000ULL, std::memory_order_release);
    int fg = -1;
    {
        platform::ScopedIoLock g(d.lock);
        fg = try_acquire_slot_locked(d, tail::SlotClass::FgSmallRead, false, 0ULL, 100000ULL);
        CHECK(fg >= 0);

        tail::BgWaitNode r0{100000ULL, nullptr, nullptr};
        tail::BgWaitNode b1{104900ULL, nullptr, nullptr};
        tail::BgWaitNode b2{104950ULL, nullptr, nullptr};
        tail::bg_wait_insert(d.tail_pace.bg_other_wait_head, &r0);
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b1);
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b2);
        d.tail_bg_waiters = 3u;
        d.tail_bg_other_waiters = 1u;
        sync_oldest(d);

        // At t=105000, R0 is 5000us old, but B1 (100us) and B2 (50us) are NOT fair-yield due.
        const tail::State st0 = tail_state_locked(d, 105000ULL);
        CHECK(st0.oldest_bg_wait_us == 100000ULL);
        CHECK(st0.oldest_bg_write_wait_us == 104900ULL);
        CHECK(!tail::is_bg_fair_yield_due(d.tail_cfg, st0));

        // B1 wakes, unlinks, and must be admitted immediately (no false gate!).
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b1);
        --d.tail_bg_waiters;
        sync_oldest(d);
        int b1_slot = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 104900ULL, 105000ULL);
        CHECK(b1_slot >= 0);
        CHECK(d.tail_oldest_bg_wait_us == 100000ULL);
        CHECK(d.tail_pace.bg_write_wait_head == &b2);

        // Release B1 at t=110000: now R0 is 10000us overdue AND B2 (104950) is 5050us fair-yield due.
        kpi_IOLockUnlock(d.lock);
        g_fake_now_us.store(110000ULL, std::memory_order_release);
        release_slot(d, b1_slot, 256u * 1024u);
        kpi_IOLockLock(d.lock);

        // Fresh/newer BgWrite (0 or 104990) must yield to B2 (104950).
        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 0ULL, 110000ULL) == -1);
        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 104990ULL, 110000ULL) == -1);

        // B2 itself wakes, unlinks, and is admitted.
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b2);
        --d.tail_bg_waiters;
        sync_oldest(d);
        int b2_slot = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 104950ULL, 110000ULL);
        CHECK(b2_slot >= 0);
        // R0 is still sleeping and overdue (100000)!
        CHECK(d.tail_oldest_bg_wait_us == 100000ULL);
        CHECK(tail::is_bg_age_promoted(d.tail_cfg, d.tail_oldest_bg_wait_us, 110000ULL));

        // Clean up R0 & slots
        tail::bg_wait_remove(d.tail_pace.bg_other_wait_head, &r0);
        --d.tail_bg_waiters;
        --d.tail_bg_other_waiters;
        sync_oldest(d);
        CHECK(d.tail_oldest_bg_wait_us == 0ULL);

        kpi_IOLockUnlock(d.lock);
        release_slot(d, b2_slot, 256u * 1024u);
        release_slot(d, fg, 4096u);
        kpi_IOLockLock(d.lock);
    }
    g_use_fake_clock.store(false, std::memory_order_release);
}

void test_fake_clock_promoted_younger_yields_to_older_bg_write() {
    g_case = "fake_clock_promoted_younger_yields";
    g_use_fake_clock.store(true, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk);

    g_fake_now_us.store(100000ULL, std::memory_order_release);
    {
        platform::ScopedIoLock g(d.lock);
        int fg = try_acquire_slot_locked(d, tail::SlotClass::FgSmallRead, false, 0ULL, 100000ULL);
        CHECK(fg >= 0);

        tail::BgWaitNode b1{100000ULL, nullptr, nullptr};
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b1);
        d.tail_bg_waiters = 1u;
        sync_oldest(d);

        // At t=115000, both B1 (age=15000) and B2 (104000, age=11000) are promoted.
        // B2 must yield to older B1 under active FG!
        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 104000ULL, 115000ULL) == -1);
        CHECK(d.tail_bg_promoted == 0ULL);

        // Also under FG saturation (62/63 slots held, fg_waiters=2, bg_in_flight=0):
        std::vector<int> fg_fill;
        for (int k = 0; k < 61; ++k) {
            int s = try_acquire_slot_locked(d, tail::SlotClass::FgSmallRead, false, 0ULL, 115000ULL);
            CHECK(s >= 0);
            fg_fill.push_back(s);
        }
        d.tail_fg_waiters = 2u;
        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 104000ULL, 115000ULL) == -1);
        CHECK(d.tail_bg_promoted == 0ULL);

        // Now B1 wakes, unlinks, and promotes immediately!
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b1);
        d.tail_bg_waiters = 0u;
        sync_oldest(d);
        int b1_slot = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 100000ULL, 115000ULL);
        CHECK(b1_slot >= 0);
        CHECK(d.tail_bg_promoted == 1ULL);

        d.tail_fg_waiters = 0u;
        kpi_IOLockUnlock(d.lock);
        release_slot(d, b1_slot, 256u * 1024u);
        for (int s : fg_fill)
            release_slot(d, s, 4096u);
        release_slot(d, fg, 4096u);
        kpi_IOLockLock(d.lock);
    }
    g_use_fake_clock.store(false, std::memory_order_release);
}

void test_fake_clock_oldest_preserved_after_admission() {
    g_case = "fake_clock_oldest_preserved_after_admit";
    g_use_fake_clock.store(true, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk);

    g_fake_now_us.store(100000ULL, std::memory_order_release);
    {
        platform::ScopedIoLock g(d.lock);
        int fg = try_acquire_slot_locked(d, tail::SlotClass::FgSmallRead, false, 0ULL, 100000ULL);
        CHECK(fg >= 0);

        tail::BgWaitNode b1{100000ULL, nullptr, nullptr};
        tail::BgWaitNode b2{100100ULL, nullptr, nullptr};
        tail::BgWaitNode b3{100200ULL, nullptr, nullptr};
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b1);
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b2);
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b3);
        d.tail_bg_waiters = 3u;
        sync_oldest(d);

        // At t=105000, B1 wakes, unlinks, and is admitted -> B2 (100100) is IMMEDIATELY oldest!
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b1);
        --d.tail_bg_waiters;
        sync_oldest(d);
        int b1_slot = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 100000ULL, 105000ULL);
        CHECK(b1_slot >= 0);
        CHECK(d.tail_oldest_bg_wait_us == 100100ULL);
        CHECK(tail_state_locked(d, 105000ULL).oldest_bg_write_wait_us == 100100ULL);

        // A brand-new B4 (105050) sleeps -> must NOT overwrite oldest (100100)!
        tail::BgWaitNode b4{105050ULL, nullptr, nullptr};
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b4);
        ++d.tail_bg_waiters;
        sync_oldest(d);
        CHECK(d.tail_oldest_bg_wait_us == 100100ULL);

        // B1 finishes at 105200 and loops back fresh (wait_start_us=0) -> MUST yield to B2 (age 5100us)!
        kpi_IOLockUnlock(d.lock);
        g_fake_now_us.store(105200ULL, std::memory_order_release);
        release_slot(d, b1_slot, 256u * 1024u);
        kpi_IOLockLock(d.lock);

        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 0ULL, 105200ULL) == -1);

        // At t=110100 under FG waiters, choose_wake_target must immediately see B2 overdue -> BulkAll!
        d.tail_fg_waiters = 1u;
        CHECK(tail::choose_wake_target(d.tail_cfg, tail_state_locked(d, 110100ULL)) ==
              tail::WakeTarget::BulkAll);
        d.tail_fg_waiters = 0u;

        // Pace reset must NOT clobber active wait lists!
        reset_tail_pace_locked(d);
        CHECK(d.tail_pace.bg_write_wait_head == &b2);

        // Clean up
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b2);
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b3);
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b4);
        d.tail_bg_waiters = 0u;
        sync_oldest(d);
        CHECK(d.tail_pace.bg_write_wait_head == nullptr && d.tail_oldest_bg_wait_us == 0ULL);

        kpi_IOLockUnlock(d.lock);
        release_slot(d, fg, 4096u);
        kpi_IOLockLock(d.lock);
    }
    g_use_fake_clock.store(false, std::memory_order_release);
}

void test_real_thread_multi_bg_and_saturation_order() {
    g_case = "real_thread_multi_bg_and_saturation";
    g_use_fake_clock.store(false, std::memory_order_release);

    // Part A: 4 BG writers + 2 FG + 1 Bulk + 1 Flush for 160 ms
    {
        IOLock lk;
        NvmeDriver d;
        init_driver(d, lk);
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> max_bg_wait_us{0ULL};
        std::atomic<uint64_t> bg_cnt[4]{{0}, {0}, {0}, {0}};
        auto rec = [&](uint64_t w) {
            uint64_t cur = max_bg_wait_us.load(std::memory_order_relaxed);
            while (w > cur && !max_bg_wait_us.compare_exchange_weak(cur, w, std::memory_order_relaxed)) {
            }
        };

        std::vector<std::thread> ts;
        for (int f = 0; f < 2; ++f) {
            ts.emplace_back([&]() {
                while (!stop.load(std::memory_order_acquire)) {
                    int s = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
                    if (s < 0) break;
                    std::this_thread::sleep_for(std::chrono::microseconds(60));
                    release_slot(d, s, 4096u);
                }
            });
        }
        ts.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                int s = acquire_slot(d, tail::SlotClass::FgPriority, false);
                if (s < 0) break;
                std::this_thread::sleep_for(std::chrono::microseconds(100));
                release_slot(d, s, 0u);
                std::this_thread::sleep_for(std::chrono::microseconds(300));
            }
        });
        ts.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                int s = acquire_slot(d, tail::SlotClass::Bulk, false);
                if (s < 0) break;
                std::this_thread::sleep_for(std::chrono::microseconds(120));
                release_slot(d, s, 256u * 1024u);
            }
        });
        for (int b = 0; b < 4; ++b) {
            ts.emplace_back([&, b]() {
                while (!stop.load(std::memory_order_acquire)) {
                    uint64_t t0 = now_usec();
                    int s = acquire_slot(d, tail::SlotClass::BgWrite, true);
                    if (s < 0) break;
                    rec(now_usec() - t0);
                    bg_cnt[b].fetch_add(1ULL, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::microseconds(250));
                    release_slot(d, s, 256u * 1024u);
                }
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(160));
        stop.store(true, std::memory_order_release);
        for (auto &t : ts)
            t.join();

        for (int b = 0; b < 4; ++b)
            CHECK(bg_cnt[b].load() >= 30ULL);
        CHECK(d.tail_bg_waiters == 0u && d.tail_bg_other_waiters == 0u);
        CHECK(d.tail_pace.bg_write_wait_head == nullptr && d.tail_pace.bg_other_wait_head == nullptr);
        CHECK(d.tail_oldest_bg_wait_us == 0ULL);
        std::printf("  CG_4BG_MIXED: cnt=%llu/%llu/%llu/%llu max_wait_us=%llu\n",
                    (unsigned long long)bg_cnt[0].load(), (unsigned long long)bg_cnt[1].load(),
                    (unsigned long long)bg_cnt[2].load(), (unsigned long long)bg_cnt[3].load(),
                    (unsigned long long)max_bg_wait_us.load());
    }

    // Part B: FG-reserve saturation (55 FG slots held -> free_slots == 8 == fg_reserve)
    // with 3 staggered BG writers (B1 @ 0ms, B2 @ 2ms, B3 @ 4ms): B1 must promote first!
    {
        IOLock lk;
        NvmeDriver d;
        init_driver(d, lk);
        std::vector<int> fg_held;
        for (int i = 0; i < 55; ++i) {
            int s = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
            CHECK(s >= 0);
            fg_held.push_back(s);
        }
        std::atomic<int> first_admitted{-1};
        std::atomic<uint64_t> wait_us[3]{{0}, {0}, {0}};
        std::vector<std::thread> bg;
        for (int idx = 0; idx < 3; ++idx) {
            bg.emplace_back([&, idx]() {
                if (idx > 0) std::this_thread::sleep_for(std::chrono::milliseconds(idx * 2));
                uint64_t t0 = now_usec();
                int s = acquire_slot(d, tail::SlotClass::BgWrite, true);
                if (s >= 0) {
                    int expected = -1;
                    first_admitted.compare_exchange_strong(expected, idx, std::memory_order_acq_rel);
                    wait_us[idx].store(now_usec() - t0, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::microseconds(300));
                    release_slot(d, s, 256u * 1024u);
                }
            });
        }
        for (auto &t : bg)
            t.join();
        for (int s : fg_held)
            release_slot(d, s, 4096u);

        CHECK(first_admitted.load() == 0);
        CHECK(wait_us[0].load() >= 9000ULL && wait_us[0].load() < 16700ULL);
        CHECK(d.tail_pace.bg_write_wait_head == nullptr && d.tail_oldest_bg_wait_us == 0ULL);
        std::printf("  CG_FG_SAT_ORDER: first=%d waits_us=%llu/%llu/%llu promo=%llu\n", first_admitted.load(),
                    (unsigned long long)wait_us[0].load(), (unsigned long long)wait_us[1].load(),
                    (unsigned long long)wait_us[2].load(), (unsigned long long)d.tail_bg_promoted);
    }
}

void test_real_thread_offline_wake_mixed_waiters() {
    g_case = "real_thread_offline_wake";
    g_use_fake_clock.store(false, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk);

    std::vector<int> held;
    for (uint32_t i = 0; i < kIoSlots; ++i) {
        int s = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(s >= 0);
        held.push_back(s);
    }
    std::atomic<int> exited_neg1{0};
    std::vector<std::thread> waiters;
    for (int i = 0; i < 2; ++i)
        waiters.emplace_back([&]() {
            if (acquire_slot(d, tail::SlotClass::FgSmallRead, false) == -1) ++exited_neg1;
        });
    for (int i = 0; i < 2; ++i)
        waiters.emplace_back([&]() {
            if (acquire_slot(d, tail::SlotClass::Bulk, false) == -1) ++exited_neg1;
        });
    for (int i = 0; i < 4; ++i)
        waiters.emplace_back([&]() {
            if (acquire_slot(d, tail::SlotClass::BgWrite, true) == -1) ++exited_neg1;
        });

    uint64_t deadline = now_usec() + 100000ULL;
    while (now_usec() < deadline) {
        kpi_IOLockLock(d.lock);
        uint32_t w = d.tail_fg_waiters + d.tail_bg_waiters;
        kpi_IOLockUnlock(d.lock);
        if (w == 8u) break;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    uint64_t t_off = now_usec();
    kpi_IOLockLock(d.lock);
    d.online = false;
    wake_offline_waiters_locked(d);
    kpi_IOLockUnlock(d.lock);
    for (auto &t : waiters)
        t.join();
    uint64_t wake_us = now_usec() - t_off;
    for (int s : held)
        release_slot(d, s, 4096u);

    CHECK(exited_neg1.load() == 8);
    CHECK(d.tail_fg_waiters == 0u && d.tail_bg_waiters == 0u && d.tail_bg_other_waiters == 0u);
    CHECK(d.tail_pace.bg_write_wait_head == nullptr && d.tail_pace.bg_other_wait_head == nullptr);
    CHECK(d.tail_oldest_bg_wait_us == 0ULL);
    std::printf("  CG_OFFLINE_WAKE: exited=%d/8 wake_us=%llu\n", exited_neg1.load(),
                (unsigned long long)wake_us);
}

} // namespace

int main() {
    test_fake_clock_sleeping_bulk_does_not_false_gate_bg_write();
    test_fake_clock_promoted_younger_yields_to_older_bg_write();
    test_fake_clock_oldest_preserved_after_admission();
    test_real_thread_multi_bg_and_saturation_order();
    test_real_thread_offline_wake_mixed_waiters();
    if (g_failures.load() != 0) {
        std::fprintf(stderr, "nvme_cg_fairness_edge_audit: %d FAILURES\n", g_failures.load());
        return 1;
    }
    std::printf("nvme_cg_fairness_edge_audit: OK\n");
    return 0;
}
