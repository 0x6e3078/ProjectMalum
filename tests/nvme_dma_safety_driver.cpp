// SPDX-License-Identifier: MIT
/* Adversarial host test for single-lock NVMe DMA failure safety over Task X.
 * Compiles the REAL nvme_bcm2712.cpp functions (including real stop_controller_dma,
 * nvme_recover_controller_locked, await_io, issue_io, acquire_slot, release_slot,
 * submit_admin_cmd_locked, shutdown_notify, poll_smart, query_info, read_temperature_millic)
 * against a multi-threaded asynchronous NVMe controller model with fault injection. */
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
    std::atomic<uint64_t> acquires{0};
};
thread_local bool t_lock_held = false;
std::atomic<uint64_t> g_double_locks{0};

void kpi_IOLockLock(IOLock *l) {
    if (t_lock_held) {
        g_double_locks.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "FATAL DOUBLE-LOCK [%s]\n", g_case);
        std::abort();
    }
    l->m.lock();
    t_lock_held = true;
    l->acquires.fetch_add(1, std::memory_order_relaxed);
}
void kpi_IOLockUnlock(IOLock *l) {
    t_lock_held = false;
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
    bool ready = false, io_interrupts = false;
    bool hung_io = false, hung_admin = false, dead = false, silent = false;
    bool shn_seen = false, shn_complete = false, shn_hang = false, keeps_bus_master = false,
         cfg_all_ones = false, reset_after_shn = false;
    uint32_t cfg_cmd_writes = 0;
    uint32_t cc_val = 0;
    uint32_t resets = 0, messages = 0, admin_cmds = 0;
    uint64_t io_delay_us = 200u;
    uint64_t admin_delay_us = 0u;
    uint16_t smart_temp_k = 315u;
    struct Pending {
        uint16_t cid;
        uint32_t lba;
        uint64_t due;
    };
    struct PendingAdmin {
        uint16_t cid;
        uint8_t opc;
        uint64_t prp1;
        uint32_t cdw10;
        uint32_t cdw11;
        uint64_t due;
    };
    std::vector<Pending> pending_io;
    std::vector<PendingAdmin> pending_admin;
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
    bool msix() const { return (config[kCap / 4] & (1u << 31)) != 0u; }
    void message() {
        if (silent || !msix() || (config[kCap / 4] & (1u << 30)) || (table[3] & 1u)) return;
        if (table[0] != static_cast<uint32_t>(rp1::msi::messageAddress) ||
            table[1] != static_cast<uint32_t>(rp1::msi::messageAddress >> 32) ||
            table[2] != rp1::msi::nvmeVector)
            return;
        ++messages;
        nvme_interrupt(nullptr, nullptr, nullptr, 0);
    }
    uint32_t rd32(uint32_t off);
    void wr32(uint32_t off, uint32_t v);
    void enqueue_admin();
    void complete_admin(const PendingAdmin &pa);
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
    if (off == 0x04u && g_drive->cfg_all_ones) return 0xFFFFFFFFu;
    return g_drive->config[off / 4u];
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) {
    std::lock_guard held(g_drive->m);
    if (off == 0x04u) {
        ++g_drive->cfg_cmd_writes;
        if (g_drive->keeps_bus_master) v |= 0x0004u;
    }
    g_drive->config[off / 4u] = v;
}
} // namespace pcie

/* ---- Real driver types and functions cut from nvme_bcm2712.cpp ---- */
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
    uint32_t tail_fg_reads_in_flight;
    uint32_t tail_fg_in_flight;
    uint32_t tail_bg_in_flight;
    uint32_t tail_bg_writes_in_flight;
    uint32_t tail_fg_waiters;
    uint32_t tail_fg_read_waiters;
    uint32_t tail_bg_waiters;
    uint32_t tail_bg_other_waiters;
    uint64_t tail_last_fg_read_us;
    uint64_t tail_oldest_bg_wait_us;
    tail::Config tail_cfg;
    uint64_t tail_split_reqs;
    uint64_t tail_split_chunks;
    uint64_t tail_fg_read_signals;
    uint64_t tail_bg_throttled;
    uint64_t tail_bg_promoted;
    uint64_t tail_bg_paced;
    uint64_t tail_slot_start_us[kIoSlots];
    uint64_t tail_oldest_fg_read_start_us;
    tail::PaceState tail_pace;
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
std::atomic<uint32_t> g_published_props{0};

void publish_smart_props(IOService *, const SmartHealth &) noexcept {
    g_published_props.fetch_add(1, std::memory_order_relaxed);
}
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
    if (off == kRegCapLo) return (1u << 24) | 0x3Fu;
    if (off == kRegCc) return cc_val;
    if (off == kRegCsts) {
        uint32_t v = ready ? 1u : 0u;
        if (shn_complete) v |= (2u << 2); /* CSTS.SHST = 10b (shutdown complete) */
        return v;
    }
    if (off >= kTable && off < kTable + 16u) return table[(off - kTable) / 4u];
    return 0u;
}

void Drive::wr32(uint32_t off, uint32_t v) {
    std::lock_guard held(m);
    if (off >= kTable && off < kTable + 16u) {
        table[(off - kTable) / 4u] = v;
    } else if (off == kRegCc) {
        cc_val = v;
        if (((v >> 14) & 3u) != 0u) {
            shn_seen = true;
            if (!shn_hang) shn_complete = true;
            return;
        }
        if (shn_seen) {
            reset_after_shn = true;
            shn_complete = false;
        }
        if (!(v & 1u)) {
            pending_io.clear();
            pending_admin.clear();
            if (ready) ++resets;
            hung_io = false;
            hung_admin = false;
        } else {
            admin_tail = admin_cq = io_tail = io_cq = 0u;
            admin_phase = io_phase = 1u;
        }
        ready = (v & 1u) != 0u && !dead;
    } else if (off == kRegAsqLo) {
        asq = (asq & ~0xFFFFFFFFull) | v;
    } else if (off == kRegAsqHi) {
        asq = (asq & 0xFFFFFFFFull) | (uint64_t(v) << 32);
    } else if (off == kRegAcqLo) {
        acq = (acq & ~0xFFFFFFFFull) | v;
    } else if (off == kRegAcqHi) {
        acq = (acq & 0xFFFFFFFFull) | (uint64_t(v) << 32);
    } else if (off == kRegDoorbellBase) {
        enqueue_admin();
    } else if (off == kRegDoorbellBase + 8u) {
        for (; io_tail != v; io_tail = static_cast<uint16_t>((io_tail + 1u) % kIoQDepth)) {
            const auto &c = reinterpret_cast<NvmeSqe *>(iosq)[io_tail];
            pending_io.push_back({c.cid, c.cdw10, now_usec() + io_delay_us});
        }
    }
}

void Drive::enqueue_admin() {
    const auto &c = reinterpret_cast<NvmeSqe *>(asq)[admin_tail];
    admin_tail = static_cast<uint16_t>((admin_tail + 1u) % kAdminQDepth);
    PendingAdmin pa{c.cid, c.opc, c.prp1, c.cdw10, c.cdw11, now_usec() + admin_delay_us};
    if (admin_delay_us == 0u && !hung_admin) {
        complete_admin(pa);
    } else {
        pending_admin.push_back(pa);
    }
}

void Drive::complete_admin(const PendingAdmin &pa) {
    ++admin_cmds;
    if (pa.opc == kAdminCreateIoCq) {
        iocq = pa.prp1;
        io_interrupts = (pa.cdw11 & 2u) != 0u;
    }
    if (pa.opc == kAdminCreateIoSq) iosq = pa.prp1;
    if (pa.opc == kAdminGetLogPage && pa.prp1 != 0u) {
        auto *buf = reinterpret_cast<uint8_t *>(pa.prp1);
        std::memset(buf, 0, 512);
        const uint16_t tk = smart_temp_k++;
        buf[1] = static_cast<uint8_t>(tk & 0xFFu);
        buf[2] = static_cast<uint8_t>(tk >> 8);
        buf[3] = 100u;
    }
    post(acq, admin_cq, admin_phase, kAdminQDepth, pa.cid, 0u);
    message();
}

void Drive::run() {
    for (;;) {
        {
            std::lock_guard held(m);
            if (stop) return;
            const uint64_t now = now_usec();
            for (size_t i = 0; ready && !hung_admin && i < pending_admin.size();) {
                if (pending_admin[i].due > now) {
                    ++i;
                    continue;
                }
                PendingAdmin pa = pending_admin[i];
                pending_admin.erase(pending_admin.begin() + static_cast<long>(i));
                complete_admin(pa);
            }
            for (size_t i = 0; ready && !hung_io && i < pending_io.size();) {
                if (pending_io[i].due > now) {
                    ++i;
                    continue;
                }
                post(iocq, io_cq, io_phase, kIoQDepth, pending_io[i].cid, 0u);
                pending_io.erase(pending_io.begin() + static_cast<long>(i));
                if (io_interrupts) message();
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
    Rig(const char *name, bool wanted_irq = true) {
        g_case = name;
        g_drive = &drive;
        g_irq = {};
        g_drv = {};
        g_smart_policy = {};
        d.lock = &g_io_lock;
        d.db_stride_bytes = 4u;
        d.timeout_ms = 1000u;
        d.io_poller_max = 1u;
        d.irq_wanted = wanted_irq;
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
    bool start_msix() {
        platform::ScopedIoLock guard(d.lock);
        DriveConfig config{d.rc};
        d.msix_place = ::msix::find(config, kBar0Bytes);
        return g_irq.enable() && start_msix_locked(d);
    }
    int do_io(uint32_t lba, uint64_t timeout_us = 500000u) {
        const int i = acquire_slot(d);
        if (i < 0) return -2;
        NvmeSqe c{};
        c.opc = kIoRead;
        c.cdw10 = lba;
        const bool ok = issue_io(d, i, c) && await_io(d, i, timeout_us);
        const int r = ok ? 1 : (d.io.slots[i].status == slots::kAborted ? -1 : 0);
        release_slot(d, i);
        return r;
    }
};

/* The request has to end by itself. If it doesn't, its thread can't be joined and the test ends here. */
template <typename Pred> void must_end(int line, Pred &&ended) {
    const uint64_t start = now_usec();
    while (!ended()) {
        if (now_usec() - start > 2000000u) {
            std::fprintf(stderr, "FAIL %s:%d: a request never ended [%s]\n", __FILE__, line, g_case);
            std::_Exit(1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

bool reaches_memory(Rig &r) {
    std::lock_guard held(r.drive.m);
    return r.drive.link && (r.drive.config[0x04 / 4] & 0x0004u) != 0u;
}

/* 1. Shutdown while I/O is in flight and stalled: must NOT reset controller during drain;
 *    waiter must NOT exit before CC.SHN completes. */
void test_shutdown_drains_without_reset() {
    Rig r("shutdown drains in-flight I/O without spurious reset", true);
    CHECK(r.start_msix());
    {
        std::lock_guard held(r.drive.m);
        r.drive.io_delay_us = 80000u; /* 80 ms slow I/O */
    }
    std::atomic<bool> io_issued{false};
    std::atomic<bool> io_ok{false};
    std::thread t_io([&] {
        const int i = acquire_slot(r.d);
        CHECK(i >= 0);
        NvmeSqe c{};
        c.opc = kIoRead;
        c.cdw10 = 10u;
        CHECK(issue_io(r.d, i, c));
        io_issued.store(true, std::memory_order_release);
        io_ok.store(await_io(r.d, i, 20000u), std::memory_order_release);
        release_slot(r.d, i);
    });
    while (!io_issued.load(std::memory_order_acquire))
        std::this_thread::yield();
    CHECK(shutdown_notify());
    t_io.join();
    CHECK(!is_online());
    CHECK(io_ok.load(std::memory_order_acquire));
    CHECK(r.drive.shn_seen && r.drive.shn_complete);
    CHECK(r.drive.resets == 0u);
    CHECK(!r.drive.reset_after_shn);
}

/* 2. Cross-thread shutdown_notify() vs poll_smart(), read_temperature_millic(), query_info(), and I/O (TSAN). */
void test_shutdown_cross_thread_races() {
    Rig r("cross-thread shutdown vs poll_smart/read_temp/query_info/IO", true);
    CHECK(r.start_msix());
    {
        std::lock_guard held(r.drive.m);
        r.drive.admin_delay_us = 2000u;
        r.drive.io_delay_us = 200u;
    }
    std::atomic<bool> stop{false};
    std::thread t_poll([&] {
        uint32_t ms = 100000u;
        while (!stop.load(std::memory_order_acquire)) {
            poll_smart(ms);
            ms += 65000u;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    std::thread t_temp([&] {
        while (!stop.load(std::memory_order_acquire)) {
            uint32_t mc = 0;
            (void)read_temperature_millic(&mc);
            ControllerInfo ci{};
            (query_info)(ci);
            std::this_thread::yield();
        }
    });
    std::thread t_io([&] {
        uint32_t n = 0;
        while (!stop.load(std::memory_order_acquire)) {
            (void)r.do_io(n++, 100000u);
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    CHECK(shutdown_notify());
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    stop.store(true, std::memory_order_release);
    t_poll.join();
    t_temp.join();
    t_io.join();
    CHECK(!is_online());
    CHECK(r.drive.shn_seen && !r.drive.reset_after_shn);
}

/* 3. CC.SHN timeout, or a controller that isn't ready and can't be told: shutdown_notify() must stop controller DMA
 *    before waking stalled waiters. */
void test_shutdown_timeout_stops_dma_before_wake(bool ready) {
    Rig r(ready ? "shutdown CC.SHN timeout stops DMA before wake"
                : "shutdown of a controller that isn't ready stops DMA before wake",
          true);
    CHECK(r.start_msix());
    const uint32_t rtd3e = 1000000u;
    std::memcpy(r.d.controller_id + quiesce::kNvmeIdRtd3eOffset, &rtd3e, sizeof(rtd3e));
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
        r.drive.shn_hang = true;
    }
    std::atomic<bool> io_issued{false};
    std::atomic<bool> dma_still_enabled_on_exit{false};
    std::atomic<bool> await_returned{false};
    std::atomic<bool> await_ok{true};
    std::atomic<uint16_t> await_status{0u};
    std::thread t_io([&] {
        const int i = acquire_slot(r.d);
        CHECK(i >= 0);
        NvmeSqe c{};
        c.opc = kIoRead;
        c.cdw10 = 101u;
        CHECK(issue_io(r.d, i, c));
        io_issued.store(true, std::memory_order_release);
        await_ok.store(await_io(r.d, i, 80000u), std::memory_order_release);
        dma_still_enabled_on_exit.store(reaches_memory(r), std::memory_order_release);
        await_status.store(r.d.io.slots[i].status, std::memory_order_release);
        await_returned.store(true, std::memory_order_release);
        release_slot(r.d, i);
    });
    while (!io_issued.load(std::memory_order_acquire))
        std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    {
        std::lock_guard held(r.drive.m);
        r.drive.ready = ready;
    }
    CHECK(!shutdown_notify());
    CHECK(!is_online());
    CHECK(r.drive.shn_seen == ready && !r.drive.shn_complete);
    /* The drive is stopped, so the request ends: with an error, and not before the drive lost the bus. */
    CHECK(!__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
    CHECK(__atomic_load_n(&r.d.dma_quarantined, __ATOMIC_ACQUIRE));
    CHECK(!reaches_memory(r));
    must_end(__LINE__, [&] { return await_returned.load(std::memory_order_acquire); });
    t_io.join();
    CHECK(!dma_still_enabled_on_exit.load(std::memory_order_acquire));
    CHECK(!await_ok.load(std::memory_order_acquire));
    CHECK(await_status.load(std::memory_order_acquire) == slots::kAborted);
    CHECK(r.d.io.in_flight() == 0u);
}

/* 4. CC.SHN timeout + unkillable controller (keeps Bus Master): must NOT fail_issued / release buffers. */
void test_shutdown_unkillable_retains_buffers() {
    Rig r("shutdown unkillable controller retains buffers", true);
    CHECK(r.start_msix());
    const uint32_t rtd3e = 1000000u;
    std::memcpy(r.d.controller_id + quiesce::kNvmeIdRtd3eOffset, &rtd3e, sizeof(rtd3e));
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
        r.drive.shn_hang = true;
        r.drive.keeps_bus_master = true;
    }
    const int i = acquire_slot(r.d);
    CHECK(i >= 0);
    NvmeSqe c{};
    c.opc = kIoRead;
    c.cdw10 = 102u;
    CHECK(issue_io(r.d, i, c));
    for (int again = 0; again < 3; ++again) { /* the first time it was online, then it is offline */
        CHECK(!shutdown_notify());
        CHECK(!is_online());
        CHECK(__atomic_load_n(&r.d.dma_quarantined, __ATOMIC_ACQUIRE));
        CHECK(__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
        CHECK(!r.d.io.done(i));
        CHECK(r.d.io.in_flight() == 1u);
        CHECK(r.d.io.slots[i].state == slots::kIssued);
    }
    {
        std::lock_guard held(r.drive.m);
        r.drive.keeps_bus_master = false;
    }
    CHECK(!shutdown_notify());
    CHECK(!__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
    CHECK(__atomic_load_n(&r.d.dma_quarantined, __ATOMIC_ACQUIRE));
    CHECK(!reaches_memory(r));
    CHECK(r.d.io.done(i) && r.d.io.slots[i].status == slots::kAborted);
    CHECK(r.d.io.in_flight() == 0u);
}

/* 5. Recovery failure + unkillable controller: must NOT fail_issued / release in-flight buffers,
 *    AND must still wake blocked acquire_slot() waiters (Task X V6a/X2 invariant). */
void test_recover_unkillable_retains_buffers_and_wakes_slot_waiters() {
    Rig r("recover unkillable retains buffers and wakes slot waiters", true);
    r.d.timeout_ms = 50u;
    r.d.tail_cfg = {256u * 1024u, 20000u, 1u};
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
        r.drive.dead = true;
        r.drive.keeps_bus_master = true;
    }
    /* Fill all slots so a background waiter blocks in acquire_slot(). */
    std::vector<int> held_slots;
    for (uint32_t k = 0; k < kIoSlots; ++k) {
        const int s = acquire_slot(r.d, tail::SlotClass::FgSmallRead, false);
        CHECK(s >= 0);
        held_slots.push_back(s);
    }
    NvmeSqe c{};
    c.opc = kIoRead;
    c.cdw10 = 103u;
    CHECK(issue_io(r.d, held_slots[0], c));

    std::atomic<bool> waiter_done{false};
    std::atomic<int> waiter_slot{99};
    std::thread t_wait([&] {
        waiter_slot.store(acquire_slot(r.d, tail::SlotClass::BgWrite, true), std::memory_order_release);
        waiter_done.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(!waiter_done.load(std::memory_order_acquire));

    {
        platform::ScopedIoLock guard(r.d.lock);
        CHECK(!nvme_recover_controller_locked(r.d));
    }
    t_wait.join();
    CHECK(waiter_done.load(std::memory_order_acquire));
    CHECK(waiter_slot.load(std::memory_order_acquire) == -1);
    CHECK(!is_online());
    CHECK(__atomic_load_n(&r.d.dma_quarantined, __ATOMIC_ACQUIRE));
    CHECK(__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
    CHECK(!r.d.io.done(held_slots[0]));
    CHECK(r.d.io.in_flight() == 1u);
}

/* 6. Online I/O timeout + failed reset + Bus Master stuck (IRQ and polled):
 *    Must NOT break out of await_io(), must NOT return false success, must NOT release slot,
 *    must NOT busy-spin while quarantined, and must return error (kAborted) once DMA stops. */
void test_online_timeout_failed_reset_bus_master_stuck(bool wanted_irq) {
    Rig r(wanted_irq ? "online timeout failed reset bus-master-stuck (IRQ)"
                     : "online timeout failed reset bus-master-stuck (polled)",
          wanted_irq);
    if (wanted_irq) CHECK(r.start_msix());
    r.d.timeout_ms = 30u;
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
        r.drive.dead = true;
        r.drive.keeps_bus_master = true;
    }
    std::atomic<int> slot_idx{-1};
    std::atomic<bool> io_issued{false};
    std::atomic<bool> await_returned{false};
    std::atomic<bool> await_ok{true};
    std::atomic<uint16_t> await_status{0u};
    std::thread t_io([&] {
        const int i = acquire_slot(r.d);
        CHECK(i >= 0);
        slot_idx.store(i, std::memory_order_release);
        NvmeSqe c{};
        c.opc = kIoRead;
        c.cdw10 = 201u;
        CHECK(issue_io(r.d, i, c));
        io_issued.store(true, std::memory_order_release);
        const bool ok = await_io(r.d, i, 25000u);
        await_ok.store(ok, std::memory_order_release);
        await_status.store(r.d.io.slots[i].status, std::memory_order_release);
        CHECK(!reaches_memory(r));
        await_returned.store(true, std::memory_order_release);
        release_slot(r.d, i);
    });
    while (!io_issued.load(std::memory_order_acquire))
        std::this_thread::yield();
    const uint64_t wait_start = now_usec();
    while (is_online() && now_usec() - wait_start < 1000000u)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(!is_online());
    const int i = slot_idx.load(std::memory_order_acquire);
    const uint64_t lock_acq_before = g_io_lock.acquires.load(std::memory_order_relaxed);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const uint64_t lock_acq_delta = g_io_lock.acquires.load(std::memory_order_relaxed) - lock_acq_before;
    CHECK(!await_returned.load(std::memory_order_acquire));
    CHECK(!r.d.io.done(i));
    {
        platform::ScopedIoLock guard(r.d.lock);
        CHECK(r.d.io.in_flight() == 1u);
        CHECK(r.d.io.slots[i].state == slots::kIssued);
    }
    CHECK(lock_acq_delta < 50u);
    CHECK(__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
    {
        std::lock_guard held(r.drive.m);
        r.drive.keeps_bus_master = false;
    }
    /* The first attempts to stop the drive failed. The waiter tries again, and now the request ends. */
    must_end(__LINE__, [&] { return await_returned.load(std::memory_order_acquire); });
    CHECK(!__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
    CHECK(__atomic_load_n(&r.d.dma_quarantined, __ATOMIC_ACQUIRE));
    t_io.join();
    CHECK(await_returned.load(std::memory_order_acquire));
    CHECK(!await_ok.load(std::memory_order_acquire));
    CHECK(await_status.load(std::memory_order_acquire) == slots::kAborted);
    {
        platform::ScopedIoLock guard(r.d.lock);
        CHECK(r.d.io.in_flight() == 0u);
        CHECK(r.d.io.slots[i].state == slots::kFree);
    }
}

/* 7. Admin timeout triggers failed reset + Bus Master stuck while I/O is in flight. */
void test_admin_timeout_failed_reset_bus_master_stuck() {
    Rig r("admin timeout failed reset bus-master-stuck", true);
    CHECK(r.start_msix());
    r.d.timeout_ms = 30u;
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
        r.drive.hung_admin = true;
        r.drive.dead = true;
        r.drive.keeps_bus_master = true;
    }
    std::atomic<int> slot_idx{-1};
    std::atomic<bool> io_issued{false};
    std::atomic<bool> await_returned{false};
    std::atomic<bool> await_ok{true};
    std::thread t_io([&] {
        const int i = acquire_slot(r.d);
        CHECK(i >= 0);
        slot_idx.store(i, std::memory_order_release);
        NvmeSqe c{};
        c.opc = kIoRead;
        c.cdw10 = 202u;
        CHECK(issue_io(r.d, i, c));
        io_issued.store(true, std::memory_order_release);
        await_ok.store(await_io(r.d, i, 2000000u), std::memory_order_release);
        await_returned.store(true, std::memory_order_release);
        release_slot(r.d, i);
    });
    while (!io_issued.load(std::memory_order_acquire))
        std::this_thread::yield();
    {
        platform::ScopedIoLock guard(r.d.lock);
        NvmeSqe smart{};
        smart.opc = kAdminGetLogPage;
        smart.prp1 = platform::phys_to_bcm2712_dma(r.d.scratch_dma.phys);
        CHECK(!submit_admin_cmd_locked(r.d, smart, 20000u));
    }
    CHECK(!is_online());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!await_returned.load(std::memory_order_acquire));
    CHECK(!r.d.io.done(slot_idx.load(std::memory_order_acquire)));
    CHECK(__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
    {
        std::lock_guard held(r.drive.m);
        r.drive.keeps_bus_master = false;
    }
    must_end(__LINE__, [&] { return await_returned.load(std::memory_order_acquire); });
    CHECK(!__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
    CHECK(__atomic_load_n(&r.d.dma_quarantined, __ATOMIC_ACQUIRE));
    CHECK(!reaches_memory(r));
    t_io.join();
    CHECK(await_returned.load(std::memory_order_acquire));
    CHECK(!await_ok.load(std::memory_order_acquire));
    CHECK(r.d.io.in_flight() == 0u);
}

/* 8. issue_io() reset fails + Bus Master stuck while another I/O is in flight. */
void test_issue_reset_failed_bus_master_stuck() {
    Rig r("issue_io reset failed bus-master-stuck", true);
    CHECK(r.start_msix());
    r.d.timeout_ms = 30u;
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
    }
    std::atomic<bool> io0_issued{false};
    std::atomic<bool> await0_returned{false};
    std::atomic<bool> await0_ok{true};
    std::thread t_io0([&] {
        const int i = acquire_slot(r.d);
        CHECK(i >= 0);
        NvmeSqe c{};
        c.opc = kIoRead;
        c.cdw10 = 203u;
        CHECK(issue_io(r.d, i, c));
        io0_issued.store(true, std::memory_order_release);
        await0_ok.store(await_io(r.d, i, 2000000u), std::memory_order_release);
        await0_returned.store(true, std::memory_order_release);
        release_slot(r.d, i);
    });
    while (!io0_issued.load(std::memory_order_acquire))
        std::this_thread::yield();
    {
        std::lock_guard held(r.drive.m);
        r.drive.dead = true;
        r.drive.keeps_bus_master = true;
    }
    __atomic_store_n(&r.d.needs_reset, true, __ATOMIC_RELEASE);
    const int i1 = acquire_slot(r.d);
    CHECK(i1 >= 0);
    NvmeSqe c1{};
    c1.opc = kIoRead;
    c1.cdw10 = 204u;
    CHECK(!issue_io(r.d, i1, c1));
    release_slot(r.d, i1);
    CHECK(!is_online());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!await0_returned.load(std::memory_order_acquire));
    {
        platform::ScopedIoLock guard(r.d.lock);
        CHECK(r.d.io.in_flight() == 1u);
    }
    {
        std::lock_guard held(r.drive.m);
        r.drive.keeps_bus_master = false;
    }
    must_end(__LINE__, [&] { return await0_returned.load(std::memory_order_acquire); });
    CHECK(!__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
    CHECK(__atomic_load_n(&r.d.dma_quarantined, __ATOMIC_ACQUIRE));
    CHECK(!reaches_memory(r));
    t_io0.join();
    CHECK(await0_returned.load(std::memory_order_acquire));
    CHECK(!await0_ok.load(std::memory_order_acquire));
    CHECK(r.d.io.in_flight() == 0u);
}

/* 9. Repeated timeouts + multi-waiter quarantine + already-offline shutdown_notify() ending the requests. */
void test_repeated_timeout_and_shutdown_release() {
    Rig r("repeated timeout multi-waiter quarantine + shutdown release", false);
    r.d.timeout_ms = 30u;
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
    }
    CHECK(r.do_io(300u, 25000u) == -1);
    CHECK(is_online());
    CHECK(r.d.resets == 1u);

    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
        r.drive.dead = true;
        r.drive.keeps_bus_master = true;
    }
    std::atomic<int> issued_cnt{0};
    std::atomic<int> returned_cnt{0};
    std::atomic<int> ok_cnt{0};
    auto worker = [&](uint32_t lba) {
        const int i = acquire_slot(r.d);
        CHECK(i >= 0);
        NvmeSqe c{};
        c.opc = kIoRead;
        c.cdw10 = lba;
        if (!issue_io(r.d, i, c)) {
            release_slot(r.d, i);
            return;
        }
        issued_cnt.fetch_add(1, std::memory_order_release);
        if (await_io(r.d, i, 25000u)) ok_cnt.fetch_add(1, std::memory_order_relaxed);
        returned_cnt.fetch_add(1, std::memory_order_release);
        release_slot(r.d, i);
    };
    std::thread t1(worker, 301u);
    std::thread t2(worker, 302u);
    while (issued_cnt.load(std::memory_order_acquire) < 2)
        std::this_thread::yield();
    const uint64_t wait_start = now_usec();
    while (is_online() && now_usec() - wait_start < 1000000u)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(!is_online());
    const uint64_t lock_before = g_io_lock.acquires.load(std::memory_order_relaxed);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const uint64_t lock_delta = g_io_lock.acquires.load(std::memory_order_relaxed) - lock_before;
    CHECK(returned_cnt.load(std::memory_order_acquire) == 0);
    CHECK(r.d.resets == 2u);
    CHECK(lock_delta < 80u);
    /* Defer await_io retry timer far into the future so shutdown_notify() itself must end the requests. */
    __atomic_store_n(&r.d.dma_stop_next_us, now_usec() + 60000000ULL, __ATOMIC_RELAXED);
    {
        std::lock_guard held(r.drive.m);
        r.drive.keeps_bus_master = false;
    }
    CHECK(!shutdown_notify());
    /* It could stop the drive, so both requests end. */
    CHECK(!__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
    CHECK(__atomic_load_n(&r.d.dma_quarantined, __ATOMIC_ACQUIRE));
    CHECK(!reaches_memory(r));
    must_end(__LINE__, [&] { return returned_cnt.load(std::memory_order_acquire) == 2; });
    t1.join();
    t2.join();
    CHECK(returned_cnt.load(std::memory_order_acquire) == 2);
    CHECK(ok_cnt.load(std::memory_order_acquire) == 0);
    CHECK(r.d.io.in_flight() == 0u);
}

/* 10. All-ones (0xFFFFFFFFu) PCI config read during stop_controller_dma: must NOT write PCI Command,
 *     must hold the request, and must end it once the PCIe link drops. */
void test_config_all_ones_no_write_then_link_down_releases() {
    Rig r("config all-ones no write then link-down release", true);
    CHECK(r.start_msix());
    r.d.timeout_ms = 30u;
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung_io = true;
        r.drive.dead = true;
        r.drive.cfg_all_ones = true;
        r.drive.cfg_cmd_writes = 0u;
    }
    std::atomic<bool> io_issued{false};
    std::atomic<bool> await_returned{false};
    std::atomic<bool> await_ok{true};
    std::thread t_io([&] {
        const int i = acquire_slot(r.d);
        CHECK(i >= 0);
        NvmeSqe c{};
        c.opc = kIoRead;
        c.cdw10 = 401u;
        CHECK(issue_io(r.d, i, c));
        io_issued.store(true, std::memory_order_release);
        await_ok.store(await_io(r.d, i, 25000u), std::memory_order_release);
        await_returned.store(true, std::memory_order_release);
        release_slot(r.d, i);
    });
    while (!io_issued.load(std::memory_order_acquire))
        std::this_thread::yield();
    const uint64_t wait_start = now_usec();
    while (is_online() && now_usec() - wait_start < 1000000u)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(!is_online());
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    CHECK(!await_returned.load(std::memory_order_acquire));
    {
        std::lock_guard held(r.drive.m);
        CHECK(r.drive.cfg_cmd_writes == 0u);
        r.drive.link = false; /* without a link it can't reach memory any more */
    }
    must_end(__LINE__, [&] { return await_returned.load(std::memory_order_acquire); });
    CHECK(!__atomic_load_n(&r.d.dma_stop_pending, __ATOMIC_ACQUIRE));
    CHECK(__atomic_load_n(&r.d.dma_quarantined, __ATOMIC_ACQUIRE));
    {
        std::lock_guard held(r.drive.m);
        CHECK(r.drive.cfg_cmd_writes == 0u);
    }
    t_io.join();
    CHECK(await_returned.load(std::memory_order_acquire));
    CHECK(!await_ok.load(std::memory_order_acquire));
}

} // namespace

int main() {
    test_shutdown_drains_without_reset();
    test_shutdown_cross_thread_races();
    test_shutdown_timeout_stops_dma_before_wake(true);
    test_shutdown_timeout_stops_dma_before_wake(false);
    test_shutdown_unkillable_retains_buffers();
    test_recover_unkillable_retains_buffers_and_wakes_slot_waiters();
    test_online_timeout_failed_reset_bus_master_stuck(true);
    test_online_timeout_failed_reset_bus_master_stuck(false);
    test_admin_timeout_failed_reset_bus_master_stuck();
    test_issue_reset_failed_bus_master_stuck();
    test_repeated_timeout_and_shutdown_release();
    test_config_all_ones_no_write_then_link_down_releases();
    CHECK(g_double_locks.load() == 0u);
    if (g_failures.load() != 0) return 1;
    std::puts("nvme_dma_safety: OK");
    return 0;
}
