// SPDX-License-Identifier: MIT
/* Host test for the NVMe driver's MSI-X interrupt. It compiles the driver's own queue, wait, reset and MSI-X functions
 * (cut out of the .cpp file by test_nvme_irq.py) with real threads against a model controller, which answers I/O
 * commands late and out of order, and raises the interrupt only as the driver has set it up. */
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <list>
#include <mutex>
#include <thread>
#include <vector>

#include "irq_wait.hpp"
#include "nvme_io_slots.hpp"
#include "nvme_lowqd_spin.hpp"
#include "nvme_msix.hpp"
#include "nvme_tail_chunk.hpp"
#include "quiesce_policy.hpp"
#include "rp1_msi.hpp"

namespace rp1 = malum::rp1;
namespace msix = malum::nvme::msix;
namespace slots = malum::nvme::slots;
namespace lowqd = malum::nvme::lowqd;
namespace tail = malum::nvme::tail;
namespace quiesce = malum::quiesce;

namespace {
using Clock = std::chrono::steady_clock;

std::atomic<int> g_failures;
const char *g_case = "";
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

/* ---- The kernel ---- */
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

std::atomic<uint64_t> g_pauses;       /* how often a thread looked again without the interrupt */
std::atomic<uint64_t> g_longest_spin; /* us that a thread had looked when it did so again before it slept */
void pause_io() {
    ++g_pauses;
    std::this_thread::yield();
}

std::mutex g_simple;
struct KernelWait {
    bool init() { return true; }
    uint64_t now_us() const { return now_usec(); }
    void pause(uint64_t elapsed) const {
        uint64_t longest = g_longest_spin;
        while (elapsed > longest && !g_longest_spin.compare_exchange_weak(longest, elapsed)) {
        }
        std::this_thread::yield();
    }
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
struct IOService;

namespace platform {
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lock) : l(lock) { l->m.lock(); }
    ~ScopedIoLock() { l->m.unlock(); }
};
struct UncachedDmaRegion {
    uint64_t phys;
    uintptr_t uncached_va;
    size_t size_bytes;
    alignas(64) uint8_t bytes[4096];
    void init() {
        uncached_va = reinterpret_cast<uintptr_t>(bytes);
        phys = uncached_va;
        size_bytes = sizeof bytes;
    }
    bool valid() const { return uncached_va != 0u; }
    template <typename T> T *as() const { return reinterpret_cast<T *>(uncached_va); }
};
uint64_t phys_to_bcm2712_dma(uint64_t pa) {
    return pa;
}
void dsb_st() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
void dsb_sy() {
    dsb_st();
}
void dsb_ld() {
    dsb_st();
}
template <typename P> bool wait_us_until(uint64_t us, uint32_t, P &&done) {
    const uint64_t start = now_usec();
    while (!done()) {
        if (now_usec() - start >= us) return false;
        std::this_thread::yield();
    }
    return true;
}
} // namespace platform

/* ---- The drive: registers, configuration space and queues ---- */
constexpr uint32_t kCap = 0x70u, kTable = 0x3000u;
void nvme_interrupt(OSObject *, void *, IOService *, int) noexcept;

struct Drive {
    std::mutex m;
    uint32_t config[64]{}, table[4]{0u, 0u, 0u, 1u};
    uint64_t asq = 0, acq = 0, iosq = 0, iocq = 0;
    bool ready = false, io_interrupts = false, intms_all = false;
    uint16_t admin_tail = 0, admin_cq = 0, io_head = 0, io_tail = 0, io_cq = 0;
    uint8_t admin_phase = 1, io_phase = 1;
    /* Behaviour */
    bool silent = false; /* never sends its message */
    bool silent_after_reset = false;
    bool hung = false; /* leaves I/O commands unanswered */
    bool dead = false; /* never gets ready again */
    unsigned delay_us = 300;
    std::atomic<unsigned> messages{0}, resets{0};
    struct Pending {
        uint16_t cid;
        uint32_t lba;
        uint64_t due;
    };
    std::vector<Pending> pending;
    bool stop = false;
    std::thread worker;

    Drive() {
        config[0x04 / 4] = 0x00100406u; /* capability list, INTx off, bus master */
        config[0x34 / 4] = 0x40u;
        config[0x40 / 4] = 0x00007001u; /* power management, then MSI-X */
        config[kCap / 4] = 0x001F0011u;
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
    bool msix() const { return (config[kCap / 4] >> 30) == 2u; }
    void message() { /* m held */
        if (silent || !msix() || (table[3] & 1u)) return;
        CHECK(table[0] == 0xFFFFF000u && table[1] == 0xFFu && table[2] == 8u);
        ++messages;
        nvme_interrupt(nullptr, nullptr, nullptr, 0);
    }
    void run();
    uint32_t rd32(uint32_t off);
    void wr32(uint32_t off, uint32_t v);
    void admin();
} *g_drive;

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
    CHECK(off == kCap);
    g_drive->config[off / 4u] = v;
}
} // namespace pcie

/* ---- The driver ---- */
#include "nvme_irq_types.inc"

struct NvmeDriver {
    bool online, needs_reset, dma_exposed, dma_quarantined, dma_stop_pending;
    uint64_t dma_stop_next_us;
    IOLock *lock;
    MmioRegion rc, bar0;
    uint32_t db_stride_bytes, timeout_ms;
    QueuePair admin_q, io_q;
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
    uint64_t tail_slot_start_us[kIoSlots];
    uint64_t tail_oldest_fg_read_start_us;
    tail::Config tail_cfg;
    tail::PaceState tail_pace;
    uint64_t tail_split_reqs;
    uint64_t tail_split_chunks;
    uint64_t tail_fg_read_signals;
    uint64_t tail_bg_throttled;
    uint64_t tail_bg_promoted;
    uint64_t tail_bg_paced;
    lowqd::AdaptiveSpin lowqd_spin;
    bool irq_wanted, msix;
    ::msix::Place msix_place;
    struct {
        uint32_t count;
    } hmb;
    struct {
        bool online;
    } info;
    uint64_t io_errors;
    uint32_t resets;
};
DeviceInterrupt g_irq{};

bool enable_host_memory(NvmeDriver &, bool) {
    return true;
}
bool stop_controller_dma(NvmeDriver &) {
    return true;
}

#include "nvme_irq.inc"

uint32_t Drive::rd32(uint32_t off) {
    std::lock_guard held(m);
    if (off == kRegCapLo) return (1u << 24) | 0x3Fu;
    if (off == kRegCsts) return ready ? 1u : 0u;
    if (off >= kTable && off < kTable + 16u) return table[(off - kTable) / 4u];
    return 0u;
}

void Drive::wr32(uint32_t off, uint32_t v) {
    std::lock_guard held(m);
    if (off >= kTable && off < kTable + 16u) {
        CHECK(!msix()); /* entries change only while MSI-X is off */
        table[(off - kTable) / 4u] = v;
    } else if (off == kRegIntms || off == kRegIntmc) {
        CHECK(!msix()); /* reserved once MSI-X is on */
        intms_all = off == kRegIntms;
    } else if (off == kRegCc) {
        if (!(v & 1u)) {
            pending.clear();
            if (ready) ++resets;
            if (ready && silent_after_reset) silent = true;
            intms_all = hung = false;
        } else {
            admin_tail = admin_cq = io_head = io_tail = io_cq = 0u;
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
        admin();
    } else if (off == kRegDoorbellBase + 8u) {
        for (; io_tail != v; io_tail = static_cast<uint16_t>((io_tail + 1u) % kIoQDepth)) {
            const auto &c = reinterpret_cast<NvmeSqe *>(iosq)[io_tail];
            /* A later command may be answered first. */
            pending.push_back({c.cid, c.cdw10, now_usec() + delay_us / 2u + (c.cdw10 * 37u) % delay_us});
        }
    }
}

void post(uint64_t cq, uint16_t &head, uint8_t &phase, uint32_t depth, uint16_t cid, uint16_t status) {
    auto &e = reinterpret_cast<NvmeCqe *>(cq)[head];
    e.cid = cid;
    __atomic_store_n(&e.status, static_cast<uint16_t>((status << 1) | phase), __ATOMIC_RELEASE);
    if (++head == depth) {
        head = 0u;
        phase ^= 1u;
    }
}

void Drive::admin() {
    const auto &c = reinterpret_cast<NvmeSqe *>(asq)[admin_tail];
    admin_tail = static_cast<uint16_t>((admin_tail + 1u) % kAdminQDepth);
    if (c.opc == kAdminCreateIoCq) {
        iocq = c.prp1;
        io_interrupts = (c.cdw11 & 2u) != 0u;
        CHECK((c.cdw11 >> 16) == 0u && (c.cdw11 & 1u));
    }
    if (c.opc == kAdminCreateIoSq) iosq = c.prp1;
    post(acq, admin_cq, admin_phase, kAdminQDepth, c.cid, 0u);
    message();
}

void Drive::run() {
    for (;;) {
        {
            std::lock_guard held(m);
            if (stop) return;
            const uint64_t now = now_usec();
            for (size_t i = 0; ready && !hung && i < pending.size();) {
                if (pending[i].due > now) {
                    ++i;
                    continue;
                }
                /* Odd addresses fail, so that each caller can tell whose answer it got. */
                post(iocq, io_cq, io_phase, kIoQDepth, pending[i].cid, pending[i].lba & 1u ? 0x281u : 0u);
                pending.erase(pending.begin() + static_cast<long>(i));
                if (io_interrupts) message();
            }
        }
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
}

/* ---- The cases ---- */
IOLock g_lock;
NvmeDriver g_drv;

struct Rig {
    Drive drive;
    NvmeDriver &d = g_drv;
    Rig(const char *name, bool wanted) {
        g_case = name;
        g_drive = &drive;
        g_pauses = 0u;
        g_irq = {};
        g_drv = {};
        d.lock = &g_lock;
        d.db_stride_bytes = 4u;
        d.timeout_ms = 1000u;
        d.io_poller_max = 1u;
        d.irq_wanted = wanted;
        for (auto *q : {&d.admin_q, &d.io_q}) {
            q->sq_dma.init();
            q->cq_dma.init();
        }
        d.admin_q.depth = kAdminQDepth;
        d.io_q.depth = kIoQDepth;
        d.io_q.qid = 1u;
        CHECK(enable_controller_and_create_ioq(d));
        CHECK(drive.io_interrupts == wanted);
        d.online = true;
    }
    bool start_msix() {
        platform::ScopedIoLock guard(d.lock);
        DriveConfig config{d.rc};
        d.msix_place = ::msix::find(config, kBar0Bytes);
        CHECK(d.msix_place.cap == kCap && d.msix_place.entry == kTable);
        return g_irq.enable() && start_msix_locked(d);
    }
    /* One read of lba; 1: worked, 0: failed, -1: aborted by a reset. */
    int read(uint32_t lba, uint64_t timeout_us = 5000000u) {
        const int i = acquire_slot(d);
        if (i < 0) return 0;
        NvmeSqe c{};
        c.opc = kIoRead;
        c.cdw10 = lba;
        const bool ok = issue_io(d, i, c) && await_io(d, i, timeout_us);
        const int result = ok ? 1 : d.io.slots[i].status == slots::kAborted ? -1 : 0;
        release_slot(d, i);
        return result;
    }
    void load(unsigned threads, unsigned each) {
        std::vector<std::thread> all;
        for (unsigned t = 0; t < threads; ++t) {
            all.emplace_back([&, t] {
                for (unsigned n = 0; n < each; ++n) {
                    const uint32_t lba = t * 1000u + n;
                    CHECK(read(lba) == ((lba & 1u) ? 0 : 1));
                }
            });
        }
        for (auto &t : all)
            t.join();
        CHECK(!d.needs_reset && d.io.in_flight() == 0u && d.io_pollers == 0u);
    }
};

void test_polling() {
    Rig r("polling", false);
    r.load(6, 100);
    CHECK(g_irq.stats().sleeps == 0u && r.drive.messages == 0u && r.drive.resets == 0u);
    CHECK(g_pauses > 0u);
}

void test_interrupt() {
    Rig r("interrupt", true);
    CHECK(r.drive.messages == 0u);
    CHECK(r.start_msix() && r.d.msix && r.drive.messages == 1u && !r.drive.intms_all);
    g_pauses = g_longest_spin = 0u;
    r.load(6, 100);
    CHECK(g_irq.enabled() && g_irq.stats().sleeps > 50u && r.drive.messages == 601u);
    /* A thread looks for a moment and then sleeps. How often it can look in that time is up to the host. */
    CHECK(g_pauses == 0u && g_longest_spin < kPollerWait.spin_us);
    /* More callers than there are slots. */
    r.load(80, 10);
    CHECK(g_irq.enabled() && r.drive.resets == 0u);
}

void test_never_arrives() {
    Rig r("the interrupt never arrives", true);
    r.drive.silent = true;
    CHECK(!r.start_msix() && !r.d.msix && !g_irq.enabled() && !r.drive.msix());
    r.load(4, 30);
    CHECK(r.drive.messages == 0u && r.drive.resets == 0u);
}

void test_goes_missing() {
    Rig r("the interrupt goes missing", true);
    CHECK(r.start_msix());
    r.drive.silent = true;
    r.load(1, 20);
    CHECK(!g_irq.enabled() && r.drive.resets == 0u);
}

void test_reset(bool survives) {
    Rig r(survives ? "reset with commands in flight" : "no interrupt after a reset", true);
    CHECK(r.start_msix());
    r.drive.silent_after_reset = !survives;
    {
        std::lock_guard held(r.drive.m);
        r.drive.hung = true;
    }
    std::vector<std::thread> all;
    const uint64_t start = now_usec();
    for (unsigned t = 0; t < 5; ++t)
        all.emplace_back([&, t] { CHECK(r.read(t * 2u, 100000u) == -1); });
    for (auto &t : all)
        t.join();
    CHECK(now_usec() - start < 2000000u && r.drive.resets == 1u && r.d.online);
    CHECK(r.d.msix == survives && g_irq.enabled() == survives && r.drive.msix() == survives);
    r.load(4, 30);
    CHECK(r.drive.resets == 1u);
}

/* An answer for a command that is no longer in flight goes to no one, and resets the controller. */
void test_stale_answer() {
    Rig r("stale answer", true);
    CHECK(r.start_msix());
    CHECK(r.read(2u) == 1);
    const uint32_t ticket = g_irq.ticket();
    {
        std::lock_guard held(r.drive.m);
        post(r.drive.iocq, r.drive.io_cq, r.drive.io_phase, kIoQDepth, r.d.io.slots[0].cid, 0u);
    }
    {
        platform::ScopedIoLock guard(r.d.lock);
        reap_io_locked(r.d);
        CHECK(r.d.needs_reset);
    }
    CHECK(g_irq.ticket() != ticket); /* a sleeping poller hears of what others reap */
    CHECK(r.read(4u) == 1 && r.drive.resets == 1u && !r.d.needs_reset && g_irq.enabled());
}

/* A request that got its slot before the drive went offline doesn't reset it once more. */
void test_offline(bool fails) {
    Rig r(fails ? "offline after a failed reset" : "offline for the shutdown", false);
    const int i = acquire_slot(r.d);
    CHECK(i >= 0);
    r.d.timeout_ms = 20u;
    r.d.needs_reset = true;
    if (fails) {
        r.drive.dead = true;
        platform::ScopedIoLock guard(r.d.lock);
        CHECK(!nvme_recover_controller_locked(r.d) && !r.d.online);
    } else {
        r.d.online = false;
    }
    const uint32_t before = r.d.resets;
    CHECK(before == (fails ? 1u : 0u) && r.d.needs_reset);
    CHECK(!issue_io(r.d, i, NvmeSqe{}) && r.d.resets == before && r.d.io.in_flight() == 0u);
    CHECK(r.drive.resets == before);
    release_slot(r.d, i);
    CHECK(r.read(2u) == 0 && r.d.resets == before);
}

struct Config {
    uint32_t w[64]{};
    uint32_t read(uint32_t off) const { return w[off / 4u]; }
    void write(uint32_t off, uint32_t v) { w[off / 4u] = v; }
};
struct Regs {
    uint32_t w[0x4200 / 4]{};
    bool stuck = false;
    uint32_t rd32(uint32_t off) const { return w[off / 4u]; }
    void wr32(uint32_t off, uint32_t v) {
        if (!stuck) w[off / 4u] = v;
    }
};

void test_table() {
    g_case = "table";
    Config c;
    c.w[1] = 1u << 20;
    c.w[0x34 / 4] = 0x50u;
    c.w[0x50 / 4] = 0x0000B005u;
    c.w[0xB0 / 4] = 0x00000011u;
    const auto at = [&](uint32_t table) {
        c.w[0xB4 / 4] = table;
        return msix::find(c, 0x10000u);
    };
    CHECK(at(0x2000u).cap == 0xB0u && at(0x2000u).entry == 0x2000u);
    CHECK(at(0xFFF0u).cap && !at(0x10000u).cap); /* inside, outside the mapping */
    CHECK(!at(0x2004u).cap);                     /* BAR4 */
    (void)at(0x2000u);
    c.w[0xB0 / 4] = 0x00005005u; /* a list that loops, without MSI-X */
    CHECK(!msix::find(c, 0x10000u).cap);
    c.w[0xB0 / 4] = 0x11u;
    c.w[1] = 0u;
    CHECK(!msix::find(c, 0x10000u).cap);
    for (auto &v : c.w)
        v = ~0u; /* link lost */
    CHECK(!msix::find(c, 0x10000u).cap);

    Config drive;
    Regs bar;
    const msix::Place place{0xB0u, 0x2000u};
    drive.w[0xB0 / 4] = 0x40000011u;
    CHECK(msix::enable(drive, bar, place, 0xFF'FFFF'F000u, 8u) && drive.w[0xB0 / 4] == 0x80000011u);
    CHECK(bar.rd32(0x2000u) == 0xFFFFF000u && bar.rd32(0x2004u) == 0xFFu && bar.rd32(0x2008u) == 8u);
    msix::disable(drive, place);
    CHECK(drive.w[0xB0 / 4] == 0x11u);
    Regs dead;
    dead.stuck = true;
    CHECK(!msix::enable(drive, dead, place, 0xFF'FFFF'F000u, 8u) && drive.w[0xB0 / 4] == 0x11u);
}

void test_mip1() {
    using namespace rp1::msi;
    g_case = "MIP1";
    Regs host;
    CHECK(map_message_window(host, mip1Base));
    CHECK(host.rd32(0x40ec) == 0xfffff01cu && host.rd32(0x40f0) == 0xffu);
    CHECK(host.rd32(0x4124) == 0x131001u && host.rd32(0x4128) == 0x10u);
    CHECK(!map_message_window(host, mip1Base)); /* never over a window in use */
    Regs mip;
    mip.wr32(0x40, ~0u);
    accept(mip, nvmeVector);
    CHECK(mip.rd32(0x60) == 0x100u && mip.rd32(0x20) == 0x100u && mip.rd32(0x40) == ~0x100u);
    CHECK(nvmeIntid == 287u);
}

} // namespace

int main() {
    test_table();
    test_mip1();
    test_polling();
    test_interrupt();
    test_never_arrives();
    test_goes_missing();
    test_reset(true);
    test_reset(false);
    test_stale_answer();
    test_offline(true);
    test_offline(false);
    if (g_failures) return 1;
    std::puts("nvme interrupt: OK");
    return 0;
}
