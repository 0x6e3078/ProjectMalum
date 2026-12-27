// SPDX-License-Identifier: MIT
/* Independent Task AL adversarial harness testing unmodified AJ and AL fail-closed fixes. */
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <mutex>
#include <thread>
#include <vector>

#include "device_memory.hpp"
#include "irq_wait.hpp"
#include "nvme_bcm2712.hpp"
#include "nvme_io_slots.hpp"
#include "nvme_lowqd_spin.hpp"
#include "nvme_msix.hpp"
#include "nvme_smart.hpp"
#include "nvme_smart_uc.hpp"
#include "nvme_tail_chunk.hpp"
#include "quiesce_policy.hpp"
#include "rp1_msi.hpp"

namespace rp1 = malum::rp1;
namespace msix = malum::nvme::msix;
namespace slots = malum::nvme::slots;
namespace lowqd = malum::nvme::lowqd;
namespace smart = malum::nvme::smart;
namespace tail = malum::nvme::tail;
namespace quiesce = malum::quiesce;
using malum::DeviceDone;
using malum::nvme::ControllerInfo;
using malum::nvme::decode_smart_log;
using malum::nvme::SmartHealth;
using malum::nvme::SmartRefreshPolicy;
using malum::nvme::temperature_c;

namespace {
using Clock = std::chrono::steady_clock;

std::atomic<int> g_failures{0};
const char *g_case = "";
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

uint64_t now_ns() {
    return static_cast<uint64_t>(std::chrono::nanoseconds(Clock::now().time_since_epoch()).count());
}
uint64_t now_usec() {
    return now_ns() / 1000u;
}
constexpr int kThreadUnint = 0, kThreadWaiting = -1, kThreadAwakened = 0;

struct Waiter {
    void *event;
    uint64_t deadline;
    bool woken;
    std::condition_variable cv;
};
std::mutex g_queue_lock;
std::list<Waiter *> g_queue;
thread_local Waiter t_waiter;

int kpi_assert_wait_deadline(void *event, int, uint64_t deadline) {
    std::lock_guard held(g_queue_lock);
    t_waiter.event = event;
    t_waiter.deadline = deadline;
    t_waiter.woken = false;
    g_queue.push_back(&t_waiter);
    return kThreadWaiting;
}
int kpi_thread_block(void *) {
    std::unique_lock held(g_queue_lock);
    const auto until = Clock::time_point(std::chrono::nanoseconds(t_waiter.deadline));
    t_waiter.cv.wait_until(held, until, [] { return t_waiter.woken; });
    g_queue.remove(&t_waiter);
    return 0;
}
int kpi_thread_wakeup_prim(void *event, bool one, int) {
    std::lock_guard held(g_queue_lock);
    for (Waiter *w : g_queue) {
        if (w->event != event || w->woken) continue;
        w->woken = true;
        w->cv.notify_one();
        if (one) break;
    }
    return 0;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = now_ns();
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns;
}

struct IOLock {
    std::mutex m;
};
void kpi_IOLockLock(IOLock *l) {
    l->m.lock();
}
void kpi_IOLockUnlock(IOLock *l) {
    l->m.unlock();
}

template <typename... A> void klog(const char *, A...) {}
void mem_copy(void *to, const void *from, size_t n) {
    std::memcpy(to, from, n);
}
void mem_zero(void *to, size_t n) {
    std::memset(to, 0, n);
}
void pause_io() {
    std::this_thread::yield();
}

std::mutex g_simple;
struct KernelWait {
    bool init() { return true; }
    uint64_t now_us() const { return now_usec(); }
    void pause(uint64_t) const { pause_io(); }
    static bool may_sleep() { return true; }
    int lock() {
        g_simple.lock();
        return 0;
    }
    void unlock(int) { g_simple.unlock(); }
    bool prepare(void *event, uint32_t us) {
        return kpi_assert_wait_deadline(event, 0, now_ns() + us * 1000ull) == kThreadWaiting;
    }
    void block() { kpi_thread_block(nullptr); }
    void wake(void *event) { kpi_thread_wakeup_prim(event, false, 0); }
};
using DeviceInterrupt = malum::InterruptWait<KernelWait>;

struct OSObject;
struct IOService {};

namespace platform {
constexpr uint32_t kPcieMiscPcieStatus = 0x4068u;
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lock) : l(lock) { kpi_IOLockLock(l); }
    ~ScopedIoLock() { kpi_IOLockUnlock(l); }
};
struct UncachedDmaRegion {
    uint64_t phys = 0;
    uintptr_t uncached_va = 0;
    size_t size_bytes = 0;
    alignas(64) uint8_t bytes[4096]{};
    void init() {
        uncached_va = reinterpret_cast<uintptr_t>(bytes);
        phys = uncached_va;
        size_bytes = sizeof(bytes);
    }
    bool valid() const { return uncached_va != 0u; }
    template <typename T> T *as() const { return reinterpret_cast<T *>(uncached_va); }
};
void dsb_ld() {
    std::atomic_thread_fence(std::memory_order_acquire);
}
void dsb_st() {
    std::atomic_thread_fence(std::memory_order_release);
}
void dsb_sy() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
uint64_t phys_to_bcm2712_dma(uint64_t pa) {
    return pa;
}
template <typename Pred> bool wait_us_until(uint64_t timeout_us, uint32_t step_us, Pred &&pred) {
    const uint64_t start = now_usec();
    for (;;) {
        if (pred()) return true;
        if (now_usec() - start >= timeout_us) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(step_us ? step_us : 1u));
    }
}
} // namespace platform

void nvme_interrupt(OSObject *, void *, IOService *, int) noexcept;
constexpr uint32_t kCap = 0xB0u, kTable = 0x2000u;

struct Drive {
    std::mutex m;
    uint32_t config[64]{};
    uint32_t table[4]{};
    uint64_t asq = 0, acq = 0, iosq = 0, iocq = 0;
    uint16_t admin_tail = 0, admin_cq = 0, io_tail = 0, io_cq = 0;
    uint8_t admin_phase = 1, io_phase = 1;
    bool link = true;
    bool ready = false, cfs = false;
    bool hung_io = false, hung_admin = false, dead = false, reset_hangs_rdy = false;
    bool shn_seen = false, shn_complete = false, shn_hang = false;
    bool complete_io_on_shn = false;
    uint16_t force_io_status = 0u;
    uint32_t cc_val = 0;
    uint32_t resets = 0, cfg_cmd_writes = 0;
    uint64_t io_delay_us = 200u;
    struct Pending {
        uint16_t cid;
        uint64_t due;
    };
    std::vector<Pending> pending_io;
    bool stop = false;
    std::thread worker;

    Drive() {
        config[0x04 / 4] = 0x00100006u;
        config[0x34 / 4] = kCap;
        config[kCap / 4] = 0x0011u | (7u << 16);
        config[kCap / 4 + 1] = kTable;
        worker = std::thread([this] { run(); });
    }
    ~Drive() {
        {
            std::lock_guard held(m);
            stop = true;
        }
        worker.join();
    }
    uint32_t rd32(uint32_t off);
    void wr32(uint32_t off, uint32_t v);
    void run();
};
Drive *g_drive = nullptr;

struct MmioRegion {
    uint32_t rd32(uint32_t off) const { return g_drive->rd32(off); }
    void wr32(uint32_t off, uint32_t v) const { g_drive->wr32(off, v); }
};
namespace pcie {
uint32_t ep_rd32(MmioRegion &, uint16_t off) {
    std::lock_guard held(g_drive->m);
    return g_drive->config[off / 4u];
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) {
    std::lock_guard held(g_drive->m);
    if (off == 0x04u) ++g_drive->cfg_cmd_writes;
    g_drive->config[off / 4u] = v;
}
} // namespace pcie

#include "nvme_dma_types.inc"

struct NvmeDriver {
    bool online, needs_reset, dma_exposed, dma_quarantined, dma_stop_pending;
    uint64_t dma_stop_next_us;
    IOLock *lock;
    MmioRegion rc, bar0;
    uint32_t db_stride_bytes, timeout_ms;
    QueuePair admin_q, io_q;
    platform::UncachedDmaRegion scratch_dma;
    slots::Table<kIoSlots> io;
    uint64_t io_progress_us;
    uint32_t io_pollers, io_poller_max;
    uint8_t io_sleeping[kIoSlots];
    uint32_t io_free_waiters;
    uint8_t tail_slot_class[kIoSlots];
    uint32_t tail_fg_reads_in_flight, tail_fg_in_flight, tail_bg_in_flight, tail_bg_writes_in_flight;
    uint32_t tail_fg_waiters, tail_fg_read_waiters, tail_bg_waiters, tail_bg_other_waiters;
    uint64_t tail_last_fg_read_us, tail_oldest_bg_wait_us;
    tail::Config tail_cfg;
    uint64_t tail_split_reqs, tail_split_chunks, tail_fg_read_signals, tail_bg_throttled, tail_bg_promoted;
    lowqd::AdaptiveSpin lowqd_spin;
    bool irq_wanted, msix;
    ::msix::Place msix_place;
    struct {
        uint32_t count;
    } hmb;
    ControllerInfo info;
    uint8_t controller_id[smart::kIdentifySize];
    uint8_t namespace_id[smart::kIdentifySize];
    smart::HealthLog health;
    uint64_t io_errors;
    uint32_t resets;
};

NvmeDriver *g_nvme = nullptr;
DeviceInterrupt g_irq{};
IOService g_prov_obj{};
void *g_prov_inst = &g_prov_obj;
SmartRefreshPolicy g_smart_policy{};

void publish_smart_props(IOService *, const SmartHealth &) noexcept {}
bool enable_host_memory(NvmeDriver &, bool) noexcept {
    return true;
}

#include "nvme_dma.inc"

void post(uint64_t cq, uint16_t &head, uint8_t &phase, uint32_t depth, uint16_t cid, uint16_t status) {
    auto &e = reinterpret_cast<NvmeCqe *>(cq)[head];
    e.cid = cid;
    e.dw0 = 1u;
    __atomic_store_n(&e.status, static_cast<uint16_t>((status << 1) | phase), __ATOMIC_RELEASE);
    if (++head == depth) {
        head = 0u;
        phase ^= 1u;
    }
}

uint32_t Drive::rd32(uint32_t off) {
    std::lock_guard held(m);
    if (off == platform::kPcieMiscPcieStatus) return link ? (kPcieStatusPhylinkup | kPcieStatusDlActive) : 0u;
    if (off == kRegCc) return cc_val;
    if (off == kRegCsts) {
        uint32_t v = ready ? 1u : 0u;
        if (cfs) v |= (1u << 1);
        if (shn_complete) v |= (2u << 2);
        return v;
    }
    return 0u;
}

void Drive::wr32(uint32_t off, uint32_t v) {
    std::lock_guard held(m);
    if (off == kRegCc) {
        cc_val = v;
        if (((v >> 14) & 3u) != 0u) {
            shn_seen = true;
            if (complete_io_on_shn) {
                for (const auto &p : pending_io)
                    post(iocq, io_cq, io_phase, kIoQDepth, p.cid, 0u);
                pending_io.clear();
            }
            if (!shn_hang) shn_complete = true;
            return;
        }
        if (!(v & 1u)) {
            if (reset_hangs_rdy) return; /* CSTS.RDY stays 1 */
            pending_io.clear();
            if (ready) ++resets;
            hung_io = false;
            hung_admin = false;
            cfs = false;
            ready = false;
        } else {
            admin_tail = admin_cq = io_tail = io_cq = 0u;
            admin_phase = io_phase = 1u;
            ready = !dead;
        }
    } else if (off == kRegAsqLo) {
        asq = (asq & ~0xFFFFFFFFull) | v;
    } else if (off == kRegAsqHi) {
        asq = (asq & 0xFFFFFFFFull) | (uint64_t(v) << 32);
    } else if (off == kRegAcqLo) {
        acq = (acq & ~0xFFFFFFFFull) | v;
    } else if (off == kRegAcqHi) {
        acq = (acq & 0xFFFFFFFFull) | (uint64_t(v) << 32);
    } else if (off == kRegDoorbellBase) {
        const auto &c = reinterpret_cast<NvmeSqe *>(asq)[admin_tail];
        admin_tail = static_cast<uint16_t>((admin_tail + 1u) % kAdminQDepth);
        if (!hung_admin) {
            if (c.opc == kAdminCreateIoCq) iocq = c.prp1;
            if (c.opc == kAdminCreateIoSq) iosq = c.prp1;
            post(acq, admin_cq, admin_phase, kAdminQDepth, c.cid, 0u);
        }
    } else if (off == kRegDoorbellBase + 8u) {
        for (; io_tail != v; io_tail = static_cast<uint16_t>((io_tail + 1u) % kIoQDepth)) {
            const auto &c = reinterpret_cast<NvmeSqe *>(iosq)[io_tail];
            pending_io.push_back({c.cid, now_usec() + io_delay_us});
        }
    }
}

void Drive::run() {
    for (;;) {
        {
            std::lock_guard held(m);
            if (stop) return;
            const uint64_t now = now_usec();
            for (size_t i = 0; ready && !hung_io && i < pending_io.size();) {
                if (pending_io[i].due > now) {
                    ++i;
                    continue;
                }
                post(iocq, io_cq, io_phase, kIoQDepth, pending_io[i].cid, force_io_status);
                pending_io.erase(pending_io.begin() + static_cast<long>(i));
            }
        }
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
}

IOLock g_io_lock;
NvmeDriver g_drv;

struct Rig {
    Drive drive;
    NvmeDriver &d = g_drv;
    Rig(const char *name) {
        g_case = name;
        g_drive = &drive;
        g_irq = {};
        g_drv = {};
        d.lock = &g_io_lock;
        d.db_stride_bytes = 4u;
        d.timeout_ms = 50u;
        d.io_poller_max = 1u;
        d.scratch_dma.init();
        for (auto *q : {&d.admin_q, &d.io_q}) {
            q->sq_dma.init();
            q->cq_dma.init();
        }
        d.admin_q.depth = kAdminQDepth;
        d.io_q.depth = kIoQDepth;
        d.io_q.qid = 1u;
        CHECK(enable_controller_and_create_ioq(d));
        __atomic_store_n(&d.online, true, __ATOMIC_RELEASE);
        d.info.online = true;
        g_nvme = &d;
    }
    ~Rig() { g_nvme = nullptr; }
};

/* Scenario 1: Concurrent reset_queue_indices() mem_zero vs lockless cqe_posted() (TSAN race). */
void test_reset_vs_cqe_posted_race() {
    Rig r("reset_queue_indices vs lockless cqe_posted");
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
        r.drive.hung_admin = true;
    }
    std::atomic<bool> io_issued{false};
    std::thread t_io([&] {
        const int i = acquire_slot(r.d);
        CHECK(i >= 0);
        NvmeSqe c{};
        c.opc = kIoRead;
        CHECK(issue_io(r.d, i, c));
        io_issued.store(true, std::memory_order_release);
        (void)await_io(r.d, i, 200000u);
        release_slot(r.d, i);
    });
    while (!io_issued.load(std::memory_order_acquire))
        std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    /* Repeatedly call reset_queue_indices(d.io_q) under d.lock (as nvme_recover_controller_locked does)
     * while t_io is actively polling cqe_posted(d) without d.lock! */
    for (int k = 0; k < 200; ++k) {
        platform::ScopedIoLock guard(r.d.lock);
        reset_queue_indices(r.d.io_q);
    }
    {
        platform::ScopedIoLock guard(r.d.lock);
        NvmeSqe adm{};
        adm.opc = kAdminGetFeatures;
        (void)submit_admin_cmd_locked(r.d, adm, 5000u);
    }
    t_io.join();
}

/* Scenario 2: await_io() unlocked atomic store to needs_reset vs sample_health_locked() plain read (TSAN race). */
void test_needs_reset_race() {
    Rig r("await_io unlocked needs_reset store vs sample_health_locked read");
    {
        std::lock_guard held(r.drive.m);
        r.drive.force_io_status = 0x0001u;
        r.drive.cfs = true;
        r.drive.io_delay_us = 100u;
    }
    std::atomic<bool> stop{false};
    std::thread t_health([&] {
        while (!stop.load(std::memory_order_acquire)) {
            platform::ScopedIoLock guard(r.d.lock);
            bool refreshed = false;
            (void)sample_health_locked(r.d, 1000u, refreshed);
        }
    });
    for (int iter = 0; iter < 50; ++iter) {
        const int i = acquire_slot(r.d);
        if (i < 0) break;
        NvmeSqe c{};
        c.opc = kIoRead;
        if (issue_io(r.d, i, c)) (void)await_io(r.d, i, 50000u);
        release_slot(r.d, i);
    }
    stop.store(true, std::memory_order_release);
    t_health.join();
}

/* Scenario 3: Delayed inbound posted MWr after BME=0 readback (unproven drain UAF test). */
void test_unproven_bme_drain_quarantine() {
    Rig r("unproven BME=0 drain must quarantine in-flight buffer");
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
        r.drive.reset_hangs_rdy = true; /* CC.EN=0 does not clear CSTS.RDY */
    }
    std::atomic<bool> io_issued{false};
    std::atomic<bool> waiter_exited{false};
    std::thread t_io([&] {
        const int i = acquire_slot(r.d);
        CHECK(i >= 0);
        NvmeSqe c{};
        c.opc = kIoRead;
        CHECK(issue_io(r.d, i, c));
        io_issued.store(true, std::memory_order_release);
        (void)await_io(r.d, i, 30000u);
        waiter_exited.store(true, std::memory_order_release);
        release_slot(r.d, i);
    });
    while (!io_issued.load(std::memory_order_acquire))
        std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const bool exited_early = waiter_exited.load(std::memory_order_acquire);
    std::printf("  [unproven_bme_drain] online=%d bme=%u quarantined=%d waiter_exited=%d\n",
                driver_online(r.d) ? 1 : 0, (r.drive.config[1] & 4u) ? 1u : 0u,
                __atomic_load_n(&r.d.dma_quarantined, __ATOMIC_ACQUIRE) ? 1 : 0, exited_early ? 1 : 0);
    CHECK(!driver_online(r.d));
    CHECK((r.drive.config[1] & 4u) == 0u);
    CHECK(!exited_early);
    if (!exited_early) {
        std::lock_guard held(r.drive.m);
        for (const auto &p : r.drive.pending_io)
            post(r.drive.iocq, r.drive.io_cq, r.drive.io_phase, kIoQDepth, p.cid, 0u);
        r.drive.pending_io.clear();
    }
    t_io.join();
}

/* Scenario 4: Shutdown CC.SHN completes after late CQE posted -> must reap CQE, not overwrite with kAborted. */
void test_shutdown_reaps_cqe_before_fail_issued() {
    Rig r("shutdown CC.SHN complete reaps late CQE");
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
        r.drive.complete_io_on_shn = true;
    }
    std::atomic<bool> io_issued{false};
    std::atomic<bool> io_ok{false};
    std::thread t_io([&] {
        const int i = acquire_slot(r.d);
        CHECK(i >= 0);
        NvmeSqe c{};
        c.opc = kIoRead;
        CHECK(issue_io(r.d, i, c));
        io_issued.store(true, std::memory_order_release);
        io_ok.store(await_io(r.d, i, 5000000u), std::memory_order_release);
        release_slot(r.d, i);
    });
    while (!io_issued.load(std::memory_order_acquire))
        std::this_thread::yield();
    CHECK(shutdown_notify());
    t_io.join();
    std::printf("  [shutdown_reap_late_cqe] io_ok=%d\n", io_ok.load(std::memory_order_acquire) ? 1 : 0);
    CHECK(io_ok.load(std::memory_order_acquire));
}

} // namespace

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "all";
    if (std::strcmp(mode, "races") == 0 || std::strcmp(mode, "all") == 0) {
        test_reset_vs_cqe_posted_race();
        test_needs_reset_race();
    }
    if (std::strcmp(mode, "drain") == 0 || std::strcmp(mode, "all") == 0) {
        test_unproven_bme_drain_quarantine();
    }
    if (std::strcmp(mode, "shn") == 0 || std::strcmp(mode, "all") == 0) {
        test_shutdown_reaps_cqe_before_fail_issued();
    }
    if (g_failures.load()) return 1;
    std::puts("al_adversarial: OK");
    return 0;
}
