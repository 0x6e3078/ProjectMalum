// SPDX-License-Identifier: MIT
/* Host test: Ethernet still transmits after en0 goes down and up. It compiles the driver's own ring functions
 * (cut out of eth_rp1_macb.cpp by test_eth_updown.py) against a model of the GEM's transmitter. As the GEM
 * documentation describes, clearing TE takes its queue pointer back to the start of the ring. */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

#include "eth_tx.hpp"

namespace eth_tx = malum::eth_tx;

namespace {

int g_failures = 0;
const char *g_case = "";

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

constexpr uint32_t kTxRingSize = eth_tx::kTxRingSize;
constexpr uint32_t kTxCtrlLast = eth_tx::kTxCtrlLast, kTxCtrlWrap = eth_tx::kTxCtrlWrap,
                   kTxCtrlUsed = eth_tx::kTxCtrlUsed;

struct mbuf {};
using mbuf_t = mbuf *;
mbuf g_mbufs[4096];
int g_freed;
void kpi_mbuf_freem(mbuf_t) {
    ++g_freed;
}

struct IOLock {
    int held;
};
void kpi_IOLockLock(IOLock *l) {
    CHECK(l->held++ == 0);
}
void kpi_IOLockWakeup(IOLock *, void *, bool) {}
void kpi_IOLockUnlock(IOLock *l) {
    --l->held;
}

#include "eth_updown_types.inc"

GemDesc64 g_ring[kTxRingSize];

/* The GEM. busy: it takes a frame but does not finish it, as with the cable out. */
struct Gem {
    uint32_t ncr, next, sent, starts;
    bool busy, tgo;
    uint64_t base;
} g_gem;

void gem_run() {
    if (!(g_gem.ncr & kNcrTe) || g_gem.busy) return;
    while (!(g_ring[g_gem.next].ctrl & kTxCtrlUsed)) {
        uint32_t i = g_gem.next;
        while (!(g_ring[i].ctrl & kTxCtrlLast))
            i = (i + 1u) % kTxRingSize;
        g_ring[g_gem.next].ctrl = g_ring[g_gem.next].ctrl | kTxCtrlUsed;
        g_gem.next = (i + 1u) % kTxRingSize;
        ++g_gem.sent;
    }
}

struct MmioRegion {
    uint32_t rd32(uint32_t off) const {
        if (off == kRegNcr) return g_gem.ncr;
        return off == kRegTsr && g_gem.busy ? eth_tx::kTsrTgo : 0u;
    }
    void wr32(uint32_t off, uint32_t v) const;
};

struct DriverState {
    uint32_t tx_wait = 0u;
    uint32_t tx_waiters = 0u;
    MmioRegion mmio;
    IOLock *tx_lock;
    GemDesc64 *tx_ring;
    uint64_t tx_ring_pa;
    eth_tx::BouncePool tx_lin_pool;
    TxSlotMeta tx_meta[kTxRingSize];
    uint32_t tx_head, tx_tail, raw_used, tx_bytes;
    uint64_t tx_queued, tx_done;
    bool online, running, stopped, raw_on, tx_kick;
    eth_tx::Counters tx_counters;
};
IOLock g_lock;
DriverState g_state, *g_drv = &g_state;

void MmioRegion::wr32(uint32_t off, uint32_t v) const {
    CHECK(g_lock.held == 1); /* the doorbell reads and writes NCR under this lock */
    if (off == kRegTbqp) {
        CHECK(!(g_gem.ncr & kNcrTe));
        g_gem.base = v;
    }
    if (off != kRegNcr) return;
    if (!(v & kNcrTe)) g_gem.next = 0u;
    g_gem.ncr = v & ~(kNcrTstart | kNcrThalt);
    if (v & kNcrTstart) {
        ++g_gem.starts;
        gem_run();
    }
}

namespace platform {
struct ScopedIoLock {
    explicit ScopedIoLock(IOLock *l) { CHECK(l->held++ == 0); }
    ~ScopedIoLock() { --g_lock.held; }
};
uint64_t g_waited;
template <typename P> bool wait_us_until(uint64_t timeout, uint32_t, P &&done) {
    if (done()) return true;
    g_waited += timeout;
    return false;
}
} // namespace platform

uint64_t to_rp1_dma(uint64_t pa) {
    return pa;
}
template <typename... A> void klog(const char *, A...) {}

#include "eth_updown.inc"

void reset(const char *name) {
    g_case = name;
    g_state = {};
    g_state.online = true;
    g_state.tx_lock = &g_lock;
    g_state.tx_ring = g_ring;
    g_state.tx_ring_pa = 0x4000u;
    g_gem = {};
    g_freed = 0;
    for (uint32_t i = 0; i < kTxRingSize; ++i) {
        g_ring[i].ctrl = kTxCtrlUsed;
        g_state.tx_meta[i] = {nullptr, 0u, 0u, eth_tx::kTxLinNoSlot};
    }
    set_running(true);
}

/* Queues one frame of n descriptors as macb_output does. False when the ring is full. */
bool send(uint32_t n, bool bounce = false) {
    platform::ScopedIoLock guard(g_drv->tx_lock);
    TxFreeBatch batch{};
    reclaim_tx_locked(batch);
    batch.flush();
    if (eth_tx::ring_avail(g_drv->tx_head, g_drv->tx_tail) < n) return false;
    const uint32_t head = g_drv->tx_head;
    const uint8_t slot = bounce ? g_drv->tx_lin_pool.alloc() : eth_tx::kTxLinNoSlot;
    g_drv->tx_meta[head] = {&g_mbufs[0], static_cast<uint16_t>(n), 60u, slot};
    for (uint32_t i = n; i-- > 0u;)
        g_ring[(head + i) % kTxRingSize].ctrl = 60u | (i == n - 1u ? kTxCtrlLast : 0u);
    g_drv->tx_head = (head + n) % kTxRingSize;
    g_drv->tx_bytes += 60u;
    g_drv->tx_queued++;
    ring_tx_doorbell_locked();
    return true;
}

void down_up() {
    reset("down and up");
    for (int i = 0; i < 100; ++i)
        CHECK(send(1u + i % 3u));
    CHECK(g_gem.sent == 100u);
    set_running(false);
    CHECK(!g_drv->running && !(g_gem.ncr & (kNcrTe | kNcrRe)) && (g_gem.ncr & kNcrMpe));
    CHECK(g_freed == 100 && g_gem.base == 0x4000u);
    CHECK(g_drv->tx_bytes == 0u && g_drv->tx_done == g_drv->tx_queued);
    set_running(true);
    for (int i = 0; i < 3000; ++i)
        if (!send(1u)) {
            CHECK(!"ring full");
            break;
        }
    CHECK(g_gem.sent == 3100u);
}

/* Down with frames that never left: each buffer comes back once. */
void down_while_stuck() {
    reset("down with frames queued");
    g_gem.busy = true;
    for (int i = 0; i < 200; ++i)
        CHECK(send(2u, i < 3));
    CHECK(g_drv->tx_lin_pool.in_use() == 3u);
    platform::g_waited = 0u;
    set_running(false);
    CHECK(g_freed == 200 && g_drv->tx_lin_pool.in_use() == 0u);
    CHECK(g_drv->tx_head == 0u && g_drv->tx_tail == 0u && platform::g_waited == 2000u);
    g_gem.busy = false;
    set_running(true);
    CHECK(send(1u) && g_gem.sent == 1u);
}

/* The network disk goes on transmitting without en0. */
void network_disk() {
    reset("network disk");
    g_drv->raw_on = true;
    CHECK(send(1u));
    set_running(false);
    CHECK(!g_drv->running && (g_gem.ncr & kNcrTe) && (g_gem.ncr & kNcrRe));
    CHECK(send(1u) && g_gem.sent == 2u);
}

/* What the driver's thread does on each pass. */
void worker_pass() {
    platform::ScopedIoLock guard(g_drv->tx_lock);
    TxFreeBatch batch{};
    const uint32_t reclaimed = reclaim_tx_locked(batch);
    batch.flush();
    restart_stalled_tx_locked(reclaimed);
}

/* A GEM that went idle with frames queued is started again, but not after shutdown has stopped it. */
void stopped_for_shutdown() {
    for (const bool disk : {false, true}) {
        reset(disk ? "stall without en0" : "stall");
        if (disk) {
            g_drv->raw_on = true;
            set_running(false);
        }
        g_gem.busy = true;
        CHECK(send(1u));
        g_gem.busy = false;
        const uint32_t starts = g_gem.starts;
        worker_pass();
        CHECK(g_gem.starts == starts + 1u && g_gem.sent == 1u && g_drv->tx_counters.tx_restarts == 1u);
    }
    reset("shutdown with frames queued");
    g_gem.busy = true;
    for (int i = 0; i < 5; ++i)
        CHECK(send(1u));
    quiesce();
    set_running(true); /* ifconfig en0 up during the shutdown */
    CHECK(!g_drv->running && !(g_gem.ncr & (kNcrTe | kNcrRe)));
    CHECK(!(g_gem.ncr & (kNcrTe | kNcrRe)));
    g_gem.busy = false; /* its status register reads idle once TE is off */
    const uint32_t starts = g_gem.starts;
    for (int i = 0; i < 10; ++i)
        worker_pass();
    CHECK(g_gem.starts == starts && g_drv->tx_counters.tx_restarts == 0u);
}

} // namespace

int main() {
    down_up();
    down_while_stuck();
    network_disk();
    stopped_for_shutdown();
    if (g_failures) return 1;
    std::puts("eth down and up: OK");
    return 0;
}
