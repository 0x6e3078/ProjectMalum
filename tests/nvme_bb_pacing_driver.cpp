// SPDX-License-Identifier: MIT
// Deterministic + Concurrent TSAN + Overhead Test Driver for Project Malum Task BB
// (Time-Aware Dispatch Pacing in core/kext/nvme_tail_chunk.hpp + real cut functions
//  from drivers/bcm2712/nvme_bcm2712.cpp).
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
constexpr int kThreadAwakened = 0;

struct IOLock {
    std::mutex mu;
};
void kpi_IOLockLock(IOLock *l) noexcept {
    l->mu.lock();
}
void kpi_IOLockUnlock(IOLock *l) noexcept {
    l->mu.unlock();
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

uint64_t now_usec() noexcept {
    if (g_use_fake_clock.load(std::memory_order_acquire))
        return g_fake_now_us.load(std::memory_order_acquire);
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

struct WaitHub {
    std::mutex mu;
    std::condition_variable cv;
    std::unordered_map<void *, uint64_t> gen;
} g_wait_hub;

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

std::atomic<uint64_t> g_last_sleep_us{0ULL};

void unlock_and_sleep(NvmeDriver &d, void *chan, uint64_t sleep_us = 1000ULL) noexcept {
    g_last_sleep_us.store(sleep_us, std::memory_order_relaxed);
    uint64_t gen_before = 0ULL;
    {
        std::lock_guard<std::mutex> lk(g_wait_hub.mu);
        gen_before = g_wait_hub.gen[chan];
    }
    kpi_IOLockUnlock(d.lock);
    std::unique_lock<std::mutex> lk(g_wait_hub.mu);
    const uint64_t wait_us = sleep_us < 50ULL ? 50ULL : (sleep_us > 1000ULL ? 1000ULL : sleep_us);
    g_wait_hub.cv.wait_for(lk, std::chrono::microseconds(wait_us),
                           [&]() { return g_wait_hub.gen[chan] != gen_before; });
}

#include "nvme_bb_driver.inc"

void init_driver(NvmeDriver &d, IOLock &lk, uint32_t chunk_kb, uint32_t pace_us) {
    d = NvmeDriver{};
    d.lock = &lk;
    d.online = true;
    d.tail_cfg.hw_slots = kIoSlots;
    d.tail_cfg.bg_chunk_bytes = tail::sanitize_chunk_bytes(chunk_kb, 512u, 1024u * 1024u);
    d.tail_cfg.bg_pace_us = tail::sanitize_pace_us(pace_us);
    d.tail_pace.reset(d.tail_cfg.bg_credit_bytes);
}

void test_default_off_and_idle_bypass() {
    g_use_fake_clock.store(true);
    g_fake_now_us.store(1000000ULL);
    IOLock lk;
    NvmeDriver d;

    // 1. Default OFF: pace_us = 0 -> exact AU behavior
    init_driver(d, lk, 256u, 0u);
    CHECK(d.tail_cfg.enabled());
    CHECK(!d.tail_cfg.pace_enabled());
    bool fg_act = false, cong = false;
    int s_fg = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    CHECK(s_fg >= 0);
    g_fake_now_us.store(1001000ULL); // 1000 us slow FG read
    release_slot(d, s_fg);
    CHECK(!d.tail_pace.congested);
    CHECK(d.tail_pace.bg_debt_until_us == 0ULL);
    int s_bg = try_acquire_slot(d, tail::SlotClass::BgWrite, true, &fg_act, &cong);
    CHECK(s_bg >= 0 && fg_act && !cong);
    release_slot(d, s_bg, 262144u);
    CHECK(d.tail_bg_paced == 0ULL);

    // 2. Opt-in ON, but FG absent (idle sequential write + Flush): 0 chunking, 0 pacing, 0 debt
    init_driver(d, lk, 256u, 120u);
    CHECK(d.tail_cfg.pace_enabled());
    int s_fl = try_acquire_slot(d, tail::SlotClass::FgPriority, false);
    CHECK(s_fl >= 0);
    release_slot(d, s_fl);
    CHECK(!d.tail_pace.congested);
    CHECK(d.tail_pace.bg_debt_until_us == 0ULL);
    for (int k = 0; k < 16; ++k) {
        fg_act = true;
        cong = true;
        int b = try_acquire_slot(d, tail::SlotClass::BgWrite, true, &fg_act, &cong);
        CHECK(b >= 0 && !fg_act && !cong);
        uint32_t max_blks = 0u, win = 0u;
        tail_limits(d, true, 16u, max_blks, win);
        CHECK(max_blks == 2048u); // full 1 MiB MDTS
        CHECK(win == 16u);        // full hardware window
        release_slot(d, b, 1024u * 1024u);
    }
    CHECK(d.tail_bg_paced == 0ULL);
    CHECK(d.tail_pace.bg_debt_until_us == 0ULL);
}

void test_hysteresis_wait_age_and_adaptive_chunks() {
    g_use_fake_clock.store(true);
    g_fake_now_us.store(2000000ULL);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 120u);
    d.tail_cfg.fg_target_us = 350u;
    d.tail_cfg.fg_recover_us = 220u;
    d.tail_cfg.fg_recover_streak = 4u;
    d.tail_cfg.congested_hold_us = 5000u;

    // Healthy FG read (140 us): stays non-congested -> keeps full 256 KiB chunk (no 192K regression)
    int fg = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    CHECK(fg >= 0);
    g_fake_now_us.store(2000140ULL);
    release_slot(d, fg);
    CHECK(!d.tail_pace.congested);

    bool fg_act = false, cong = false;
    int bg = try_acquire_slot(d, tail::SlotClass::BgWrite, true, &fg_act, &cong);
    CHECK(bg >= 0 && fg_act && !cong);
    CHECK(tail::adaptive_chunk_blocks(d.tail_cfg, 512u, 1024u * 1024u, cong) == 512u); // 256 KiB
    release_slot(d, bg, 256u * 1024u);

    // Live in-flight FG read age >= 350 us: BG write is IMMEDIATELY paced while FG is still in flight!
    fg = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    CHECK(fg >= 0);
    g_fake_now_us.store(2000540ULL); // 400 us wait age in flight
    bg = try_acquire_slot(d, tail::SlotClass::BgWrite, true, &fg_act, &cong);
    CHECK(bg == -1);
    CHECK(d.tail_bg_paced >= 1ULL);

    // Flush (FgPriority) is NEVER delayed even while FG is slow and congested!
    int fl = try_acquire_slot(d, tail::SlotClass::FgPriority, false);
    CHECK(fl >= 0);
    release_slot(d, fl);

    // Slow FG read completes (420 us) -> enters congested regime
    g_fake_now_us.store(2000560ULL);
    release_slot(d, fg);
    CHECK(d.tail_pace.congested);
    CHECK(d.tail_oldest_fg_read_start_us == 0ULL);

    // Advance past post-flush debt -> BG write admitted, but with congested=true -> 128 KiB adaptive chunk!
    g_fake_now_us.store(2000800ULL);
    bg = try_acquire_slot(d, tail::SlotClass::BgWrite, true, &fg_act, &cong);
    CHECK(bg >= 0 && fg_act && cong);
    CHECK(tail::adaptive_chunk_blocks(d.tail_cfg, 512u, 1024u * 1024u, cong) == 256u); // 128 KiB
    release_slot(d, bg, 128u * 1024u);
    CHECK(d.tail_pace.bg_debt_until_us == 2000800ULL + 120u);

    // Hysteresis: 3 healthy reads (<= 220 us) are NOT enough to exit; 4th exits cleanly!
    uint64_t t = 2001000ULL;
    for (int k = 0; k < 3; ++k) {
        g_fake_now_us.store(t);
        int r = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(r >= 0);
        t += 150ULL;
        g_fake_now_us.store(t);
        release_slot(d, r);
        CHECK(d.tail_pace.congested);
        t += 20ULL;
    }
    // 4th healthy read exits congested -> back to 256 KiB!
    g_fake_now_us.store(t);
    int r = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    CHECK(r >= 0);
    t += 150ULL;
    g_fake_now_us.store(t);
    release_slot(d, r);
    CHECK(!d.tail_pace.congested);

    bg = try_acquire_slot(d, tail::SlotClass::BgWrite, true, &fg_act, &cong);
    CHECK(bg >= 0 && fg_act && !cong);
    CHECK(tail::adaptive_chunk_blocks(d.tail_cfg, 512u, 1024u * 1024u, cong) == 512u); // 256 KiB restored
    release_slot(d, bg, 256u * 1024u);
}

void test_credit_bucket_bounded_debt_and_starvation() {
    g_use_fake_clock.store(true);
    g_fake_now_us.store(3000000ULL);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 100u);
    d.tail_cfg.bg_credit_bytes = 512u * 1024u; // 2 x 256 KiB chunks before 1 brief debt
    d.tail_cfg.bg_debt_max_us = 400u;
    d.tail_pace.reset(d.tail_cfg.bg_credit_bytes);

    // Activate FG window
    int fg = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
    CHECK(fg >= 0);
    g_fake_now_us.store(3000100ULL);
    release_slot(d, fg);

    // Chunk 1 (256 KiB): credit 512K -> 256K, no debt
    int bg1 = try_acquire_slot(d, tail::SlotClass::BgWrite, true);
    CHECK(bg1 >= 0);
    release_slot(d, bg1, 256u * 1024u);
    CHECK(d.tail_pace.bg_debt_until_us == 0ULL);

    // Chunk 2 (256 KiB): credit exhausted -> refills to 512K and sets 100 us brief debt
    int bg2 = try_acquire_slot(d, tail::SlotClass::BgWrite, true);
    CHECK(bg2 >= 0);
    release_slot(d, bg2, 256u * 1024u);
    CHECK(d.tail_pace.bg_debt_until_us == 3000200ULL);

    // Immediate next BG write is paced, while Bulk (large read) is NOT paced!
    CHECK(try_acquire_slot(d, tail::SlotClass::BgWrite, true) == -1);
    int bulk = try_acquire_slot(d, tail::SlotClass::Bulk, false);
    CHECK(bulk >= 0);
    release_slot(d, bulk);

    // Bounded debt: even if debt keeps getting pushed out, wait_elapsed >= bg_debt_max_us admits BG!
    tail::State st{};
    st.now_us = 3000500ULL;
    st.last_fg_read_us = 3000490ULL;
    st.free_slots = 60u;
    st.bg_debt_until_us = 3005000ULL;
    st.fg_oldest_age_us = 1000ULL;
    bool paced = false;
    // At elapsed=100 us (< 400 us): paced
    CHECK(!tail::can_admit(d.tail_cfg, st, tail::SlotClass::BgWrite, true, 3000400ULL, nullptr, nullptr,
                           &paced));
    CHECK(paced);
    // At elapsed=400 us (== bg_debt_max_us): admitted! Never stalls > bg_debt_max_us!
    CHECK(tail::can_admit(d.tail_cfg, st, tail::SlotClass::BgWrite, true, 3000100ULL, nullptr, nullptr,
                          &paced));
    CHECK(!paced);

    // Bounded sleep duration
    const uint64_t slp = tail::bg_sleep_us(d.tail_cfg, st, 3000400ULL);
    CHECK(slp >= tail::kMinPaceSleepUs && slp <= 300ULL);
}

void test_concurrent_tsan_and_reset_ownership() {
    g_use_fake_clock.store(false);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk, 256u, 80u);
    d.tail_cfg.bg_credit_bytes = 512u * 1024u;
    d.tail_cfg.bg_debt_max_us = 250u;
    d.tail_cfg.fg_target_us = 200u;
    d.tail_pace.reset(d.tail_cfg.bg_credit_bytes);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> fg_done{0}, bg_done{0}, fl_done{0};

    std::thread fg_th([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(60));
            release_slot(d, s);
            fg_done.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::thread bg_th([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            bool fg_act = false, cong = false;
            int s = acquire_slot(d, tail::SlotClass::BgWrite, true, &fg_act, &cong);
            if (s < 0) break;
            const uint32_t bytes = cong ? (128u * 1024u) : (256u * 1024u);
            std::this_thread::sleep_for(std::chrono::microseconds(120));
            release_slot(d, s, bytes);
            bg_done.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::thread fl_th([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            int s = acquire_slot(d, tail::SlotClass::FgPriority, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(150));
            release_slot(d, s);
            fl_done.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // Run mixed concurrent traffic, inject a mid-flight controller reset, then clean offline shutdown
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    {
        platform::ScopedIoLock guard(d.lock);
        reset_tail_pace_locked(d);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    stop.store(true, std::memory_order_release);
    {
        platform::ScopedIoLock guard(d.lock);
        d.online = false;
        reset_tail_pace_locked(d);
        wake_offline_waiters_locked(d);
    }

    fg_th.join();
    bg_th.join();
    fl_th.join();

    CHECK(fg_done.load() > 10);
    CHECK(bg_done.load() > 10);
    CHECK(fl_done.load() >= 2);
    CHECK(d.tail_fg_waiters == 0u && d.tail_bg_waiters == 0u);
    CHECK(d.tail_fg_in_flight == 0u && d.tail_bg_in_flight == 0u);
    CHECK(!d.tail_pace.congested && d.tail_pace.bg_debt_until_us == 0ULL);
    CHECK(d.tail_oldest_fg_read_start_us == 0ULL);
}

void bench_hotpath_overhead() {
    g_use_fake_clock.store(true);
    IOLock lk;
    constexpr int kIters = 200000;
    const struct {
        const char *name;
        uint32_t chunk_kb;
        uint32_t pace_us;
    } cases[] = {
        {"Boot2_off", 0u, 0u},
        {"AU_256k", 256u, 0u},
        {"BB_256k_p120", 256u, 120u},
    };
    for (const auto &c : cases) {
        NvmeDriver d;
        init_driver(d, lk, c.chunk_kb, c.pace_us);
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) {
            g_fake_now_us.store(5000000ULL + static_cast<uint64_t>(i) * 100ULL, std::memory_order_relaxed);
            int s = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
            CHECK(s >= 0);
            g_fake_now_us.store(5000090ULL + static_cast<uint64_t>(i) * 100ULL, std::memory_order_relaxed);
            release_slot(d, s);
        }
        auto dt_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
                .count();
        std::printf("HOTPATH %-14s: %.1f ns/op (acquire+release)\n", c.name,
                    static_cast<double>(dt_ns) / kIters);
    }
}

} // namespace

int main() {
    test_default_off_and_idle_bypass();
    test_hysteresis_wait_age_and_adaptive_chunks();
    test_credit_bucket_bounded_debt_and_starvation();
    test_concurrent_tsan_and_reset_ownership();
    bench_hotpath_overhead();
    std::printf("nvme_bb_pacing: OK\n");
    return 0;
}
