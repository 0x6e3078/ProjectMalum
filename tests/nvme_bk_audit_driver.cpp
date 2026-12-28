// SPDX-License-Identifier: MIT
// Independent Adversarial Audit Driver for Task BK (Pacing Review & Hardening over BB/AU).
// Compiles the real cut functions from drivers/bcm2712/nvme_bcm2712.cpp including unlock_and_sleep.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nvme_io_slots.hpp"
#include "nvme_tail_chunk.hpp"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

namespace {

using namespace malum::nvme;
constexpr uint32_t kIoSlots = 63u;
constexpr int kThreadUnint = 0;
constexpr int kThreadWaiting = 1;
constexpr int kThreadAwakened = 0;

struct IOLock {
    std::mutex mu;
    std::atomic<std::thread::id> owner{};
};

void kpi_IOLockLock(IOLock *l) noexcept {
    l->mu.lock();
    l->owner.store(std::this_thread::get_id(), std::memory_order_release);
}

void kpi_IOLockUnlock(IOLock *l) noexcept {
    l->owner.store(std::thread::id{}, std::memory_order_release);
    l->mu.unlock();
}

bool lock_held_by_me(const IOLock *l) noexcept {
    return l->owner.load(std::memory_order_acquire) == std::this_thread::get_id();
}

namespace platform {
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lock) noexcept : l(lock) { kpi_IOLockLock(l); }
    ~ScopedIoLock() noexcept { kpi_IOLockUnlock(l); }
};
} // namespace platform

std::atomic<bool> g_use_fake_clock{true};
std::atomic<uint64_t> g_fake_now_us{1000000ULL};
std::atomic<uint64_t> g_fake_uptime_abs{0ULL};
std::atomic<bool> g_use_fake_uptime{false};

uint64_t now_usec() noexcept {
    if (g_use_fake_clock.load(std::memory_order_acquire))
        return g_fake_now_us.load(std::memory_order_acquire);
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

void kpi_clock_get_uptime(uint64_t *out) noexcept {
    if (g_use_fake_uptime.load(std::memory_order_acquire)) {
        *out = g_fake_uptime_abs.load(std::memory_order_acquire);
        return;
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    *out = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) noexcept {
    *out = ns;
}

struct WaitHub {
    std::mutex mu;
    std::condition_variable cv;
    std::unordered_map<void *, uint64_t> gen;
} g_wait_hub;

struct PendingWait {
    void *chan = nullptr;
    uint64_t gen_before = 0ULL;
    uint64_t deadline_ns = 0ULL;
    uint64_t delta_ns = 0ULL;
    bool active = false;
};

thread_local PendingWait tls_wait;
IOLock *g_checked_lock = nullptr;
std::atomic<uint64_t> g_assert_wait_calls{0ULL};
std::atomic<uint64_t> g_thread_block_calls{0ULL};
std::atomic<uint64_t> g_last_deadline_abs{0ULL};
std::atomic<uint64_t> g_last_delta_ns{0ULL};
std::atomic<bool> g_force_immediate_wake{false};
std::atomic<bool> g_block_saw_lock_held{false};

int kpi_assert_wait_deadline(void *chan, int, uint64_t deadline) noexcept {
    g_assert_wait_calls.fetch_add(1ULL, std::memory_order_relaxed);
    g_last_deadline_abs.store(deadline, std::memory_order_relaxed);
    // Lock MUST be held when registering the wait (XNU lock-then-assert-wait invariant).
    if (g_checked_lock != nullptr) CHECK(lock_held_by_me(g_checked_lock));
    if (g_force_immediate_wake.load(std::memory_order_acquire)) return kThreadAwakened;
    uint64_t now_ns = 0ULL;
    kpi_clock_get_uptime(&now_ns);
    const uint64_t delta_ns = (deadline >= now_ns) ? (deadline - now_ns) : 0ULL;
    g_last_delta_ns.store(delta_ns, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_wait_hub.mu);
        tls_wait.chan = chan;
        tls_wait.gen_before = g_wait_hub.gen[chan];
        tls_wait.deadline_ns = deadline;
        tls_wait.delta_ns = delta_ns;
        tls_wait.active = true;
    }
    return kThreadWaiting;
}

int kpi_thread_block(void *) noexcept {
    g_thread_block_calls.fetch_add(1ULL, std::memory_order_relaxed);
    // Lock MUST NOT be held when blocking (no serialized wait while lock held!).
    if (g_checked_lock != nullptr && lock_held_by_me(g_checked_lock)) {
        g_block_saw_lock_held.store(true, std::memory_order_release);
    }
    if (!tls_wait.active) return 0;
    const PendingWait w = tls_wait;
    tls_wait.active = false;
    if (g_use_fake_uptime.load(std::memory_order_acquire)) return 0;
    std::unique_lock<std::mutex> lk(g_wait_hub.mu);
    const uint64_t wait_us = (w.delta_ns + 999ULL) / 1000ULL;
    const uint64_t bounded_us = wait_us < 1ULL ? 1ULL : (wait_us > 1000ULL ? 1000ULL : wait_us);
    g_wait_hub.cv.wait_for(lk, std::chrono::microseconds(bounded_us),
                           [&]() { return g_wait_hub.gen[w.chan] != w.gen_before; });
    return 0;
}

int kpi_thread_wakeup_prim(void *chan, bool one, int) noexcept {
    {
        std::lock_guard<std::mutex> lk(g_wait_hub.mu);
        ++g_wait_hub.gen[chan];
    }
    if (one)
        g_wait_hub.cv.notify_one();
    else
        g_wait_hub.cv.notify_all();
    return 0;
}

struct ControllerInfo {
    bool online = true;
    uint32_t sector_bytes = 512u;
    uint32_t max_transfer_bytes = 1024u * 1024u;
};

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
    ControllerInfo info{};
};

#include "nvme_bk_driver.inc"

void init_driver(NvmeDriver &d, IOLock &lk, uint32_t chunk_kb, uint32_t pace_us) {
    d = NvmeDriver{};
    d.lock = &lk;
    d.online = true;
    d.tail_cfg.hw_slots = kIoSlots;
    d.tail_cfg.bg_chunk_bytes = tail::sanitize_chunk_bytes(chunk_kb, 512u, 1024u * 1024u);
    d.tail_cfg.bg_pace_us = tail::sanitize_pace_us(pace_us);
    d.tail_pace.reset(d.tail_cfg.bg_credit_bytes);
}

void test_real_unlock_and_sleep_semantics() {
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 80u);
    g_checked_lock = &lk;
    g_block_saw_lock_held.store(false);
    g_use_fake_uptime.store(true);
    g_force_immediate_wake.store(false);

    // 1. Clamps 0 -> 1 us, preserves 10 ms quarantine backoff, caps huge -> 100 ms, drops lock before thread_block
    g_fake_uptime_abs.store(1000000ULL);
    kpi_IOLockLock(&lk);
    unlock_and_sleep(d, &d.tail_bg_waiters, 0ULL);
    CHECK(!lock_held_by_me(&lk));
    CHECK(!g_block_saw_lock_held.load());
    CHECK(g_last_delta_ns.load() == 1000ULL);

    kpi_IOLockLock(&lk);
    unlock_and_sleep(d, &d.tail_bg_waiters, 10000ULL);
    CHECK(!lock_held_by_me(&lk));
    CHECK(!g_block_saw_lock_held.load());
    CHECK(g_last_delta_ns.load() == 10000000ULL); // 10 ms quarantine backoff preserved

    kpi_IOLockLock(&lk);
    unlock_and_sleep(d, &d.tail_bg_waiters, 5000000ULL);
    CHECK(!lock_held_by_me(&lk));
    CHECK(!g_block_saw_lock_held.load());
    CHECK(g_last_delta_ns.load() == 100000000ULL); // capped at 100 ms

    // 2. Saturating addition at UINT64_MAX (no wrap-around!)
    g_fake_uptime_abs.store(std::numeric_limits<uint64_t>::max() - 500ULL);
    kpi_IOLockLock(&lk);
    unlock_and_sleep(d, &d.tail_bg_waiters, 120ULL);
    CHECK(!lock_held_by_me(&lk));
    CHECK(g_last_deadline_abs.load() == std::numeric_limits<uint64_t>::max());

    // 3. When assert_wait_deadline returns non-waiting, thread_block is NOT called
    const uint64_t before_blocks = g_thread_block_calls.load();
    g_force_immediate_wake.store(true);
    kpi_IOLockLock(&lk);
    unlock_and_sleep(d, &d.tail_bg_waiters, 80ULL);
    CHECK(!lock_held_by_me(&lk));
    CHECK(g_thread_block_calls.load() == before_blocks);

    g_force_immediate_wake.store(false);
    g_use_fake_uptime.store(false);
    g_checked_lock = nullptr;
}

void test_out_of_order_oldest_fg_and_present_age() {
    g_use_fake_clock.store(true);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 80u);
    d.tail_cfg.fg_target_us = 350u;

    // Also test t=0 sentinel normalization
    g_fake_now_us.store(0ULL);
    int s0 = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    CHECK(s0 >= 0);
    CHECK(d.tail_slot_start_us[s0] == 1ULL);
    CHECK(d.tail_oldest_fg_read_start_us == 1ULL);
    g_fake_now_us.store(100ULL);
    release_slot(d, s0);
    CHECK(d.tail_oldest_fg_read_start_us == 0ULL);

    // Out-of-order FG read completions with duplicate earliest timestamp
    g_fake_now_us.store(1000ULL);
    int fg1 = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    int fg4 = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false); // same tick tie!
    g_fake_now_us.store(1100ULL);
    int fg2 = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    g_fake_now_us.store(1200ULL);
    int fg3 = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    CHECK(fg1 >= 0 && fg2 >= 0 && fg3 >= 0 && fg4 >= 0);
    CHECK(d.tail_oldest_fg_read_start_us == 1000ULL);

    // Middle read fg2 completes first: oldest MUST remain 1000
    g_fake_now_us.store(1250ULL);
    release_slot(d, fg2);
    CHECK(d.tail_oldest_fg_read_start_us == 1000ULL);

    // Adversarial present age: at t=1360 (age 360 >= 350), BG write MUST be paced immediately
    g_fake_now_us.store(1360ULL);
    CHECK(try_acquire_slot(d, tail::SlotClass::BgWrite, true) == -1);
    CHECK(d.tail_bg_paced >= 1ULL);

    // Flush (FgPriority) and Bulk (large read) MUST NOT be paced even when present age >= 350!
    int fl = try_acquire_slot(d, tail::SlotClass::FgPriority, false);
    CHECK(fl >= 0);
    release_slot(d, fl);
    int bulk = try_acquire_slot(d, tail::SlotClass::Bulk, false);
    CHECK(bulk >= 0);
    release_slot(d, bulk);

    // fg1 (1000) completes -> rescan MUST find fg4 (also 1000), keeping oldest == 1000!
    g_fake_now_us.store(1370ULL);
    release_slot(d, fg1);
    CHECK(d.tail_oldest_fg_read_start_us == 1000ULL);

    // fg4 (1000) completes -> rescan MUST advance oldest to fg3 (1200)!
    g_fake_now_us.store(1380ULL);
    release_slot(d, fg4);
    CHECK(d.tail_oldest_fg_read_start_us == 1200ULL);

    // Check present age of fg3 at t=1380: 180 us < 350 us (no longer live-age-paced)
    {
        platform::ScopedIoLock guard(d.lock);
        tail::State st = tail_state_locked(d, 1380ULL);
        CHECK(st.fg_oldest_age_us == 180ULL);
    }

    // Advance to t=1560: fg3 age is now 360 >= 350 -> BG write paced again!
    g_fake_now_us.store(1560ULL);
    CHECK(try_acquire_slot(d, tail::SlotClass::BgWrite, true) == -1);

    // fg3 completes -> oldest cleared to 0
    release_slot(d, fg3);
    CHECK(d.tail_oldest_fg_read_start_us == 0ULL);
    CHECK(d.tail_fg_reads_in_flight == 0u);
}

void test_overflow_time_wrap_and_backward_clock() {
    tail::Config cfg{};
    cfg.bg_chunk_bytes = 256u * 1024u;
    cfg.bg_pace_us = 120u;
    cfg.bg_debt_max_us = 500u;
    cfg.congested_hold_us = 5000u;
    cfg.fg_target_us = 350u;
    cfg.bg_credit_bytes = 512u * 1024u;

    tail::PaceState ps{};
    ps.reset(cfg.bg_credit_bytes);

    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();

    // 1. UINT64_MAX wrap saturation on FG slow read, Flush, and BG write completion
    tail::on_fg_read_complete(cfg, ps, 500ULL, kMax - 100ULL);
    CHECK(ps.congested);
    CHECK(ps.congested_until_us == kMax);

    tail::on_flush_or_fua(cfg, ps, kMax - 20ULL, true);
    CHECK(ps.congested_until_us == kMax);
    CHECK(ps.bg_debt_until_us == kMax);

    tail::on_bg_write_complete(cfg, ps, 256u * 1024u, kMax - 10ULL, true);
    CHECK(ps.bg_debt_until_us == kMax);

    // 2. EWMA overflow resistance with huge latencies
    ps.fg_lat_ewma_us = kMax - 100ULL;
    tail::on_fg_read_complete(cfg, ps, kMax - 50ULL, 1000000ULL);
    CHECK(ps.fg_lat_ewma_us > (kMax / 2ULL)); // did not wrap to a small number

    // 3. Backward clock jump clamps stale future deadlines to now + max bound
    ps.congested = true;
    ps.congested_until_us = 9000000ULL;
    ps.bg_debt_until_us = 9000000ULL;
    tail::on_bg_write_complete(cfg, ps, 256u * 1024u, 1000000ULL, true);
    CHECK(ps.congested_until_us <= 1000000ULL + cfg.congested_hold_us);
    CHECK(ps.bg_debt_until_us <= 1000000ULL + cfg.bg_debt_max_us);
}

void test_waiters_and_no_missed_wakeups() {
    tail::Config cfg{};
    cfg.hw_slots = kIoSlots;
    cfg.bg_chunk_bytes = 256u * 1024u;
    cfg.bg_pace_us = 100u;
    cfg.bg_debt_max_us = 500u;
    cfg.fg_reserve = 8u;

    // When BgWrite is paced and a Bulk waiter (large read/TRIM) is also waiting, BulkAll must wake it
    tail::State st{};
    st.now_us = 2000ULL;
    st.last_fg_read_us = 1990ULL;
    st.free_slots = 40u;
    st.bg_debt_until_us = 2100ULL;
    st.bg_waiters = 2u;
    st.bg_other_waiters = 1u;
    st.oldest_bg_wait_us = 1995ULL;
    CHECK(tail::choose_wake_target(cfg, st) == tail::WakeTarget::BulkAll);

    // When only BgWrite is waiting and paced, WakeTarget::None (deadline timer wakes it)
    st.bg_other_waiters = 0u;
    CHECK(tail::choose_wake_target(cfg, st) == tail::WakeTarget::None);

    // Once FG waiter (including Flush) arrives, ForegroundOne takes strict priority
    st.fg_waiters = 1u;
    CHECK(tail::choose_wake_target(cfg, st) == tail::WakeTarget::ForegroundOne);
}

void test_sustained_mixed_fairness_and_tsan_quarantine() {
    g_use_fake_clock.store(false);
    g_use_fake_uptime.store(false);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 80u);
    d.tail_cfg.bg_credit_bytes = 512u * 1024u;
    d.tail_cfg.bg_debt_max_us = 400u;
    d.tail_cfg.fg_target_us = 250u;
    d.tail_pace.reset(d.tail_cfg.bg_credit_bytes);

    g_checked_lock = &lk;
    g_block_saw_lock_held.store(false);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> fg_done{0}, bg1_done{0}, bg2_done{0}, fl_done{0}, bulk_done{0};
    std::atomic<uint64_t> max_bg_wait_us{0};

    auto run_fg = [&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(80));
            release_slot(d, s);
            fg_done.fetch_add(1, std::memory_order_relaxed);
        }
    };

    auto run_bg = [&](std::atomic<uint64_t> &counter) {
        while (!stop.load(std::memory_order_acquire)) {
            bool fg_act = false, cong = false;
            const auto t0 = std::chrono::steady_clock::now();
            int s = acquire_slot(d, tail::SlotClass::BgWrite, true, &fg_act, &cong);
            if (s < 0) break;
            const uint64_t wait_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                    .count());
            uint64_t prev = max_bg_wait_us.load(std::memory_order_relaxed);
            while (wait_us > prev && !max_bg_wait_us.compare_exchange_weak(prev, wait_us)) {
            }
            const uint32_t bytes = cong ? (128u * 1024u) : (256u * 1024u);
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            release_slot(d, s, bytes);
            counter.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::thread fg1(run_fg), fg2(run_fg);
    std::thread bg1(run_bg, std::ref(bg1_done)), bg2(run_bg, std::ref(bg2_done));
    std::thread fl([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            int s = acquire_slot(d, tail::SlotClass::FgPriority, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(120));
            release_slot(d, s);
            fl_done.fetch_add(1, std::memory_order_relaxed);
        }
    });
    std::thread bulk([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::Bulk, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(90));
            release_slot(d, s);
            bulk_done.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    {
        platform::ScopedIoLock guard(d.lock);
        reset_tail_pace_locked(d);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    stop.store(true, std::memory_order_release);
    {
        platform::ScopedIoLock guard(d.lock);
        d.online = false;
        reset_tail_pace_locked(d);
        wake_offline_waiters_locked(d);
    }

    fg1.join();
    fg2.join();
    bg1.join();
    bg2.join();
    fl.join();
    bulk.join();
    g_checked_lock = nullptr;

    CHECK(!g_block_saw_lock_held.load());
    CHECK(fg_done.load() > 20);
    CHECK(bg1_done.load() > 10);
    CHECK(bg2_done.load() > 10);
    CHECK(fl_done.load() >= 4);
    CHECK(bulk_done.load() > 20);
    // Strict fairness & no 16.7ms stall under sustained mixed writes
    CHECK(max_bg_wait_us.load() < 16700ULL);
    CHECK(d.tail_fg_waiters == 0u && d.tail_bg_waiters == 0u && d.tail_bg_other_waiters == 0u);
    CHECK(d.tail_fg_in_flight == 0u && d.tail_bg_in_flight == 0u && d.tail_bg_writes_in_flight == 0u);
    CHECK(!d.tail_pace.congested && d.tail_pace.bg_debt_until_us == 0ULL);
    CHECK(d.tail_oldest_fg_read_start_us == 0ULL);
    std::printf(
        "BK_MIXED_FAIRNESS fg=%llu bg1=%llu bg2=%llu fl=%llu bulk=%llu max_bg_wait_us=%llu\n",
        static_cast<unsigned long long>(fg_done.load()), static_cast<unsigned long long>(bg1_done.load()),
        static_cast<unsigned long long>(bg2_done.load()), static_cast<unsigned long long>(fl_done.load()),
        static_cast<unsigned long long>(bulk_done.load()),
        static_cast<unsigned long long>(max_bg_wait_us.load()));
}

} // namespace

int main() {
    test_real_unlock_and_sleep_semantics();
    test_out_of_order_oldest_fg_and_present_age();
    test_overflow_time_wrap_and_backward_clock();
    test_waiters_and_no_missed_wakeups();
    test_sustained_mixed_fairness_and_tsan_quarantine();
    std::printf("nvme_bk_audit: OK\n");
    return 0;
}
