// SPDX-License-Identifier: MIT
/* Host test for the Ethernet worker and its interrupt. It runs the driver's own worker loop (cut out of
 * eth_rp1_macb.cpp by test_eth_irq.py) against a model of the GEM, of RP1's interrupt bridge, which sends one
 * message and then waits for the acknowledgement, and of the interrupt controller. Time is simulated. */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <semaphore>
#include <thread>

#include "eth_tx.hpp"
#include "link_state.hpp"

namespace eth_tx = malum::eth_tx;
/* A macro, not a namespace alias: <thread> may declare the system's link() in the global namespace. */
#define link malum::link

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
constexpr uint32_t kTxCtrlWrap = eth_tx::kTxCtrlWrap, kTxCtrlUsed = eth_tx::kTxCtrlUsed;
constexpr uint32_t kDltEn10mb = 1u, kThreadUnint = 0u;
constexpr uint32_t kMbufCsumDidIp = 1u, kMbufCsumIpGood = 2u, kMbufCsumDidData = 4u, kMbufCsumPseudoHdr = 8u;
constexpr int kThreadWaiting = -1, kThreadAwakened = 0, kThreadTimedOut = 1, kIOReturnSuccess = 0;

struct mbuf {};
using mbuf_t = mbuf *;
struct ifnet {};
using ifnet_t = ifnet *;
struct ifnet_stat_increment_param {
    uint32_t packets_in, bytes_in, errors_in, dropped;
};
struct OSObject {};
struct IORegistryEntry {};
struct IOService {};
struct IOLock {
    int held;
};
void kpi_IOLockLock(IOLock *l) {
    CHECK(l->held++ == 0);
}
void kpi_IOLockWakeup(IOLock *, void *, bool) {}
void kpi_IOLockUnlock(IOLock *l) {
    CHECK(--l->held == 0);
}

void kpi_mbuf_freem(mbuf_t) {}

#include "eth_irq_types.inc"

/* Time, and what the hardware does as it passes. */
struct Stop {};
std::thread g_worker; /* it and the test take turns */
std::binary_semaphore g_go(0), g_paused(0);
bool g_quit;
struct Model {
    uint64_t now, end, frame_every, next_frame, arrived[kRxRingSize], latest;
    uint32_t rx_next, isr, masked, rsr, tsr, mdio_reads;
    bool routed, waiting_for_ack, message; /* RP1's bridge, and the interrupt controller */
    bool registered, enabled;
    bool lose, deaf; /* messages vanish; messages are delivered later */
    void (*handler)(OSObject *, void *, IOService *, int);
    const void *asleep_on;
    uint64_t wake_at;
    bool woken, late_overrun;
} g;
GemDesc64 g_rx_ring[kRxRingSize], g_tx_ring[kTxRingSize];

void interrupts() {
    if (g.routed && (g.isr & ~g.masked) && !g.waiting_for_ack) {
        g.waiting_for_ack = true;
        g.message = !g.lose;
    }
    if (g.message && g.registered && g.enabled && !g.deaf) {
        g.message = false;
        g.handler(nullptr, nullptr, nullptr, 0);
    }
}
void advance(uint64_t us) {
    g.now += us;
    while (g.frame_every && g.next_frame <= g.now) {
        CHECK(!(g_rx_ring[g.rx_next].addr & kRxAddrUsed));
        g.arrived[g.rx_next] = g.next_frame;
        g_rx_ring[g.rx_next].ctrl = kRxCtrlSof | kRxCtrlEof | 60u;
        g_rx_ring[g.rx_next].addr = kRxAddrUsed;
        g.rx_next = (g.rx_next + 1u) % kRxRingSize;
        g.isr |= kIntRxDone;
        g.next_frame += g.frame_every;
    }
    interrupts();
}
uint64_t now_usec() {
    if (g.now >= g.end) {
        g_paused.release();
        g_go.acquire();
        if (g_quit) throw Stop{};
    }
    advance(1u);
    return g.now;
}
void udelay(uint32_t us) {
    advance(us);
}
void kpi_IOSleep(uint32_t ms) {
    advance(ms * 1000u);
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = g.now;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns / 1000u;
}
int kpi_assert_wait_deadline(const void *on, uint32_t, uint64_t at) {
    g.asleep_on = on;
    g.wake_at = at;
    g.woken = false;
    return kThreadWaiting;
}
int kpi_thread_wakeup_prim(const void *on, bool, int) {
    if (on == g.asleep_on) g.woken = true;
    return 0;
}
int kpi_thread_block(void *) {
    while (!g.woken && g.now < g.wake_at)
        advance(50u);
    g.asleep_on = nullptr;
    return g.woken ? kThreadAwakened : kThreadTimedOut;
}

struct MmioRegion {
    uint32_t rd32(uint32_t off) const {
        return off == kRegIsr ? g.isr : off == kRegRsr ? g.rsr : off == kRegTsr ? g.tsr : 0u;
    }
    void wr32(uint32_t off, uint32_t v) const {
        if (off == kRegIsr) g.isr &= ~v;
        if (off == kRegRsr) g.rsr &= ~v;
        if (off == kRegTsr) g.tsr &= ~v;
        if (off == kRegIer) g.masked &= ~v;
        if (off == kRegIdr) g.masked |= v;
    }
};

struct DriverState {
    uint32_t tx_wait = 0u;
    uint32_t tx_waiters = 0u;
    MmioRegion mmio;
    IOLock *tx_lock;
    uint32_t phy_addr;
    ifnet_t ifp;
    GemDesc64 *rx_ring, *tx_ring;
    uint64_t rp1_bar1_pa;
    eth_tx::BouncePool tx_lin_pool;
    mbuf_t rx_mbufs[kRxRingSize];
    TxSlotMeta tx_meta[kTxRingSize];
    uint32_t rx_tail, tx_head, tx_tail, tx_bytes, raw_used;
    bool link_up, running, raw_on, tx_kick, worker_asleep, irq_on, irq_routed, isr_read_clears;
    uint64_t tx_done, rx_packets, rx_drops, rate_start_us, wakeups, last_activity_us;
    uint32_t irq_hits, irq_status, irq_empty, irq_late;
    eth_tx::Counters tx_counters;
};
IOLock g_lock;
DriverState g_state, *g_drv = &g_state;

mbuf g_mbuf;
ifnet g_if;
uint8_t g_data[kRxBufSize];
void *kpi_mbuf_data(mbuf_t) {
    return g_data;
}
uint64_t kpi_mbuf_data_to_physical(void *) {
    return 0u;
}
uint64_t to_rp1_dma(uint64_t pa) {
    return pa;
}
mbuf_t alloc_rx_mbuf(uint64_t *) {
    return &g_mbuf;
}
void arm_rx_desc(uint32_t i, uint64_t) {
    const uint64_t took = g.now - g.arrived[i];
    if (took > g.latest) g.latest = took;
    g_rx_ring[i].addr = 0u;
}
template <typename... A> void cpu_cache_clean_inv(A...) {}
template <typename... A> void kpi_mbuf_pkthdr_setheader(A...) {}
template <typename... A> void kpi_mbuf_setdata(A...) {}
template <typename... A> void kpi_mbuf_pkthdr_setlen(A...) {}
template <typename... A> void kpi_mbuf_pkthdr_setrcvif(A...) {}
template <typename... A> void kpi_mbuf_setnextpkt(A...) {}
template <typename... A> void kpi_mbuf_set_csum_performed(A...) {}
template <typename... A> void kpi_bpf_tap_in(A...) {}
template <typename... A> void klog(const char *, A...) {}
template <typename... A> void kpi_OSObject_release(A...) {}
namespace netdisk {
bool receive(const uint8_t *, uint32_t) {
    return false;
}
} // namespace netdisk

IORegistryEntry g_entry;
OSObject g_nub;
IORegistryEntry *kpi_IOBSDRegistryEntryForDeviceTree(char *) {
    return &g_entry;
}
const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *, const char *) {
    return &g_nub;
}
int kpi_IOService_registerInterrupt(IOService *, int, OSObject *, decltype(g.handler) handler, void *) {
    CHECK(!g.registered);
    g.registered = true;
    g.handler = handler;
    return kIOReturnSuccess;
}
int kpi_IOService_enableInterrupt(IOService *, int) {
    g.enabled = true;
    return kIOReturnSuccess;
}
int kpi_IOService_disableInterrupt(IOService *, int) {
    g.enabled = false;
    return kIOReturnSuccess;
}
int kpi_IOService_unregisterInterrupt(IOService *, int) {
    g.registered = false;
    return kIOReturnSuccess;
}
namespace rp1::msi {
enum class Trigger { edge, level };
bool prepare(uint64_t) {
    return true;
}
bool route(unsigned, unsigned, Trigger) { /* once per vector, as in rp1_msi.cpp */
    if (g.routed) return false;
    return g.routed = true;
}
void acknowledge(unsigned) {
    g.waiting_for_ack = false;
}
unsigned intid(unsigned line) {
    return 160u + line;
}
} // namespace rp1::msi

int mdio_read(uint32_t, uint32_t) {
    ++g.mdio_reads;
    g.isr |= kIntMdioDone;
    return 0;
}
int make_current_thread_realtime(uint32_t, uint32_t) {
    return 0;
}
void kpi_PE_parse_boot_argn(const char *, void *, size_t) {}
void poll_phy_link(bool) {}
void publish_counters(uint64_t) {}
void follow_rate(uint32_t, uint64_t) {}
void kpi_ifnet_input_extended(ifnet_t, mbuf_t, mbuf_t, ifnet_stat_increment_param *);

#include "eth_irq.inc"

/* A handler of the round before may still run while the worker hands frames to macOS. */
void kpi_ifnet_input_extended(ifnet_t, mbuf_t, mbuf_t, ifnet_stat_increment_param *) {
    if (!g.late_overrun || !g_drv->irq_on) return;
    g.late_overrun = false;
    g.rsr |= 4u;
    g.isr |= kIntRxOverrun;
    eth_interrupt(nullptr, nullptr, nullptr, 0);
}

void stop() {
    if (!g_worker.joinable()) return;
    g_quit = true;
    g_go.release();
    g_worker.join();
    g_quit = false;
}
void reset(const char *name) {
    stop();
    g_case = name;
    g = {};
    g.masked = ~0u;
    g_state = {};
    g_lock = {};
    g_state.tx_lock = &g_lock;
    g_state.ifp = &g_if;
    g_state.rx_ring = g_rx_ring;
    g_state.tx_ring = g_tx_ring;
    g_state.running = g_state.link_up = g_state.tx_kick = true;
    for (auto &d : g_rx_ring)
        d.addr = 0u;
    for (auto &m : g_state.rx_mbufs)
        m = &g_mbuf;
}
/* Lets the worker run for this long. */
void run(uint64_t us) {
    g.end = g.now + us;
    if (g_worker.joinable())
        g_go.release();
    else
        g_worker = std::thread([] {
            try {
                eth_worker_thread(nullptr);
            } catch (const Stop &) {
            }
        });
    g_paused.acquire();
}
void traffic(uint64_t every) {
    g.frame_every = every;
    g.next_frame = g.now + every;
}

void normal() {
    reset("normal");
    traffic(20000u);
    run(4000000u);
    CHECK(g_drv->irq_on);
    g.latest = 0u;
    run(60000000u);
    CHECK(g_drv->irq_on && !g_drv->irq_late && g.latest < 200u && g_drv->rx_packets > 3100u);
}

/* Interrupts worked for a long time and then stop: 100 ms for each packet must not last. */
void interrupts_stop() {
    reset("interrupts stop");
    traffic(500u);
    run(20000000u);
    CHECK(g_drv->irq_on && g_drv->irq_hits > 20000u);
    g.lose = true;
    traffic(10000u);
    run(3000000u);
    CHECK(!g_drv->irq_on);
    g.latest = 0u;
    run(1000000u);
    CHECK(g.latest < 3000u);
}

/* One that is lost now and then is no reason to give up. */
void now_and_then() {
    reset("now and then");
    traffic(150000u);
    run(4000000u);
    for (int i = 0; i < 60; ++i) {
        g.lose = true;
        run(400000u);
        g.lose = false;
        g.waiting_for_ack = false;
        run(400000u);
    }
    CHECK(g_drv->irq_on && g_drv->irq_late > 30u);
}
/* The first test gets no answer in time. The line is routed by then, and a second try must still work. */
void second_try() {
    for (const bool lost : {false, true}) {
        reset(lost ? "first message lost" : "first message late");
        (lost ? g.lose : g.deaf) = true;
        run(3500000u);
        CHECK(!g_drv->irq_on && g.mdio_reads == 1u && !g.registered && !(g.isr & ~g.masked));
        g.lose = g.deaf = false;
        run(3500000u);
        CHECK(g_drv->irq_on && g.registered && g.enabled);
        traffic(20000u);
        g.latest = 0u;
        run(1000000u);
        CHECK(g.latest < 200u);
    }
}
/* Errors that the interrupt reports are counted and cleared, whatever else happens in that moment. */
void errors() {
    reset("transmit error, ring already empty");
    traffic(20000u);
    run(4000000u);
    CHECK(g_drv->irq_on);
    g.tsr = eth_tx::kTsrRle;
    g.isr |= kIntTxRetry;
    run(50000u);
    CHECK(g_drv->tx_counters.hw_tsr_rle == 1u && !g.tsr);
    g_case = "receive error while frames are handed over";
    g.late_overrun = true;
    run(150000u);
    CHECK(!g.late_overrun && !g.rsr);
}

} // namespace

int main() {
    normal();
    interrupts_stop();
    now_and_then();
    second_try();
    errors();
    stop();
    if (g_failures) return 1;
    std::puts("eth interrupt: OK");
    return 0;
}
