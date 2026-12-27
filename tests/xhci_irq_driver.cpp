// SPDX-License-Identifier: MIT
/* Host test for the xHCI worker and its RP1 MSI-X interrupt path. It runs the driver's own
 * xhci_interrupt / start_interrupts / wait_for_interrupt / xhci_worker_thread (cut out of
 * xhci_rp1.cpp by test_xhci_irq.py) against a simulated dual-controller RP1 xHCI + MSI-X model. */

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <semaphore>
#include <thread>

#include "rp1_msi.hpp"

namespace rp1 = malum::rp1;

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

constexpr uint32_t kThreadUnint = 0u;
constexpr int kThreadWaiting = -1, kThreadAwakened = 0, kThreadTimedOut = 1, kIOReturnSuccess = 0;

struct OSObject {};
struct IORegistryEntry {};
struct IOService {};
struct IOLock {
    int held;
};

void kpi_IOLockLock(IOLock *l) {
    CHECK(l->held++ == 0);
}
void kpi_IOLockUnlock(IOLock *l) {
    CHECK(--l->held == 0);
}

namespace platform {
struct ScopedIoLock {
    IOLock *lock;
    explicit ScopedIoLock(IOLock *l) : lock(l) { kpi_IOLockLock(lock); }
    ~ScopedIoLock() { kpi_IOLockUnlock(lock); }
};
} // namespace platform

#include "xhci_irq_types.inc"

struct DmaPage {
    uint8_t *nc_va;
    uint64_t pa;
};

struct HubState {
    uint8_t ports;
};

struct MmioRegion;
struct XhciController;

struct Stop {};
std::thread g_worker;
std::binary_semaphore g_go(0), g_paused(0);
bool g_quit = false;

struct HcModel {
    Trb ring[kRingTrbs];
    uint32_t prod;
    uint8_t pcs;
    uint32_t iman;
    uint32_t usbsts;
    uint32_t erdp_writes;
    bool routed;
    bool waiting_for_ack;
    bool message;
    bool registered;
    bool enabled;
    bool lose;
    void (*handler)(OSObject *, void *, IOService *, int);
    void *handler_arg;
    uint32_t port_scans;
};

struct Model {
    uint64_t now;
    uint64_t end;
    uint32_t boot_arg_irq;
    bool registry_ready;
    bool prepare_ok;
    uint32_t prepare_calls;
    uint32_t route_calls;
    uint32_t ack_calls;
    uint32_t noop_cmds;
    uint32_t hid_dispatched;
    uint32_t hid_out_sent;
    uint32_t sleep_calls;
    uint64_t event_every;
    uint64_t next_event;
    uint32_t next_event_hc;
    uint64_t max_event_lat;
    uint64_t event_arrived[kNumControllers][kRingTrbs];
    const void *asleep_on;
    uint64_t wake_at;
    bool woken;
    HcModel hc[kNumControllers];
} g;

struct MmioRegion {
    uint32_t hc_idx;
    uint32_t rd32(uint32_t off) const {
        if (off >= 0x400u && off < 0x500u) {
            g.hc[hc_idx].port_scans++;
            return 0u;
        }
        return 0u;
    }
    void wr32(uint32_t off, uint32_t v) const;
    void wr32_relaxed(uint32_t off, uint32_t v) const { wr32(off, v); }
};

struct XhciController {
    bool online;
    uint8_t idx;
    MmioRegion mmio;
    uint32_t op_off;
    uint32_t rt_off;
    uint32_t max_ports;
    uint32_t evt_deq;
    uint8_t evt_ccs;
    unsigned msi_line;
    unsigned msi_vector;
    bool irq_routed;
    bool irq_on;
    uint32_t irq_hits;
    IOLock *lock;
    uint8_t port_enumerated[16];
    uint8_t port_tries[16];
    uint8_t slot_live[kMaxSlotsPerHc + 1u];
    HubState hub[kMaxSlotsPerHc + 1u];
    DmaPage evt_ring;
};

struct HidDeviceCtx {
    bool active;
    uint8_t hc_idx;
    volatile bool out_pending;
};

struct Readiness {
    bool due(uint64_t) const { return false; }
};
struct Probe {
    Readiness readiness;
    bool resume() { return true; }
};
struct BulkTransportCtx {
    Probe probe;
    bool active;
    uint8_t hc_idx;
};

struct UsbDriverState {
    XhciController hc[kNumControllers];
    HidDeviceCtx hid[kMaxHidDevs];
    BulkTransportCtx bulk[4];
    uint64_t rp1_bar1_pa;
    uint32_t irq_hits;
    uint32_t irq_late;
    uint64_t wakeups;
    bool irq_on;
};

UsbDriverState g_state{};
UsbDriverState *g_usb = &g_state;
IOLock g_locks[kNumControllers]{};
IORegistryEntry g_entry{};
IOService g_nub{};

uint64_t to_rp1_dma(uint64_t pa) {
    return pa | 0x1000000000ULL;
}
uint32_t op_rd32(const XhciController &hc, uint32_t off) {
    return hc.mmio.rd32(hc.op_off + off);
}
void op_wr32(const XhciController &hc, uint32_t off, uint32_t v) {
    hc.mmio.wr32(hc.op_off + off, v);
}
void ir_wr32(const XhciController &hc, uint32_t off, uint32_t v) {
    hc.mmio.wr32(hc.rt_off + 0x20u + off, v);
}

void deliver_interrupts(uint32_t c) {
    auto &m = g.hc[c];
    if (m.routed && (m.iman & kIrImanIp) && (m.iman & kIrImanIe) && !m.waiting_for_ack) {
        m.waiting_for_ack = true;
        m.message = !m.lose;
    }
    if (m.message && m.registered && m.enabled && m.handler) {
        m.message = false;
        m.handler(nullptr, m.handler_arg, nullptr, 0);
    }
}

void push_hw_event(uint32_t c, uint32_t trb_type, uint32_t p0 = 0u) {
    auto &m = g.hc[c];
    const uint32_t idx = m.prod;
    m.ring[idx].p0 = p0;
    m.ring[idx].p1 = 0u;
    m.ring[idx].status = (1u << 24); /* kCompSuccess */
    m.ring[idx].ctrl = (trb_type << 10) | (m.pcs & 1u);
    g.event_arrived[c][idx] = g.now;
    m.prod++;
    if (m.prod >= kRingTrbs) {
        m.prod = 0u;
        m.pcs ^= 1u;
    }
    m.usbsts |= kOpUsbStsEint;
    m.iman |= kIrImanIp;
    deliver_interrupts(c);
}

void MmioRegion::wr32(uint32_t off, uint32_t v) const {
    auto &m = g.hc[hc_idx];
    if (off == kOpUsbSts) {
        m.usbsts &= ~v;
    } else if (off == 0x20u + kIrIman) {
        if (v & kIrImanIp) m.iman &= ~kIrImanIp;
        if (v & kIrImanIe)
            m.iman |= kIrImanIe;
        else
            m.iman &= ~kIrImanIe;
        deliver_interrupts(hc_idx);
    } else if (off == 0x20u + kIrErdpHi) {
        m.erdp_writes++;
    }
}

void advance(uint64_t us) {
    g.now += us;
    while (g.event_every && g.next_event <= g.now) {
        const uint32_t c = g.next_event_hc % kNumControllers;
        g.next_event_hc++;
        push_hw_event(c, kTrbXferEvt);
        g.next_event += g.event_every;
    }
    for (uint32_t c = 0u; c < kNumControllers; ++c)
        deliver_interrupts(c);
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

void kpi_IOSleep(uint32_t ms) {
    g.sleep_calls++;
    advance(static_cast<uint64_t>(ms) * 1000ULL);
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = g.now;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns / 1000ULL;
}
int kpi_assert_wait_deadline(const void *ev, uint32_t, uint64_t dl) {
    g.asleep_on = ev;
    g.wake_at = dl;
    g.woken = false;
    return kThreadWaiting;
}
int kpi_thread_wakeup_prim(const void *ev, bool, int) {
    if (g.asleep_on == ev) g.woken = true;
    return 0;
}
int kpi_thread_block(void *) {
    const uint64_t target = g.wake_at;
    while (!g.woken && g.now < target) {
        uint64_t step = target - g.now;
        if (g.event_every && g.next_event > g.now && g.next_event - g.now < step) step = g.next_event - g.now;
        if (step > 5000ULL) step = 5000ULL;
        advance(step);
    }
    const bool timed_out = !g.woken;
    g.asleep_on = nullptr;
    return timed_out ? kThreadTimedOut : kThreadAwakened;
}

bool kpi_PE_parse_boot_argn(const char *name, void *arg, int) {
    if (std::strcmp(name, "malum_xhci_irq") == 0) {
        *static_cast<uint32_t *>(arg) = g.boot_arg_irq;
        return true;
    }
    return false;
}

IORegistryEntry *kpi_IOBSDRegistryEntryForDeviceTree(char *) {
    return g.registry_ready ? &g_entry : nullptr;
}
const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *, const char *) {
    return reinterpret_cast<const OSObject *>(&g_nub);
}
void kpi_OSObject_release(const OSObject *) {}

int kpi_IOService_registerInterrupt(IOService *, int idx, OSObject *,
                                    void (*h)(OSObject *, void *, IOService *, int), void *arg) {
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        if (static_cast<int>(g_usb->hc[c].msi_vector) == idx) {
            g.hc[c].registered = true;
            g.hc[c].handler = h;
            g.hc[c].handler_arg = arg;
            return kIOReturnSuccess;
        }
    }
    return -1;
}
int kpi_IOService_enableInterrupt(IOService *, int idx) {
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        if (static_cast<int>(g_usb->hc[c].msi_vector) == idx) {
            g.hc[c].enabled = true;
            deliver_interrupts(c);
            return kIOReturnSuccess;
        }
    }
    return -1;
}
int kpi_IOService_disableInterrupt(IOService *, int idx) {
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        if (static_cast<int>(g_usb->hc[c].msi_vector) == idx) {
            g.hc[c].enabled = false;
            return kIOReturnSuccess;
        }
    }
    return -1;
}
int kpi_IOService_unregisterInterrupt(IOService *, int idx) {
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        if (static_cast<int>(g_usb->hc[c].msi_vector) == idx) {
            g.hc[c].registered = false;
            g.hc[c].handler = nullptr;
            g.hc[c].handler_arg = nullptr;
            return kIOReturnSuccess;
        }
    }
    return -1;
}

void klog(const char *, ...) {}

void dispatch_hid_xfer_event_locked(XhciController &hc, const Trb &) {
    const uint32_t prev = (hc.evt_deq == 0u) ? (kRingTrbs - 1u) : (hc.evt_deq - 1u);
    const uint64_t lat = g.now - g.event_arrived[hc.idx][prev];
    if (lat > g.max_event_lat) g.max_event_lat = lat;
    g.hid_dispatched++;
}
void recover_hid_eps_locked(XhciController &) {}
void send_hid_output_reports_locked(XhciController &hc) {
    for (uint32_t i = 0u; i < kMaxHidDevs; ++i) {
        if (g_usb->hid[i].active && g_usb->hid[i].hc_idx == hc.idx && g_usb->hid[i].out_pending) {
            g_usb->hid[i].out_pending = false;
            g.hid_out_sent++;
        }
    }
}
void teardown_port_slot_locked(XhciController &, uint32_t) {}
bool enumerate_port_locked(XhciController &, uint32_t) {
    return false;
}
void scan_hub_locked(XhciController &, uint8_t, bool) {}
void hid_watchdog_locked(XhciController &) {}
int stop_bulk_locked(XhciController &, BulkTransportCtx &) {
    return 0;
}
void release_bulk_memory(BulkTransportCtx &, int) {}

bool submit_cmd(XhciController &hc, uint32_t, uint32_t, uint32_t, uint32_t ctrl, Trb &out_comp) {
    const uint32_t type = (ctrl >> 10) & 0x3Fu;
    if (type == kTrbNoOpCmd) {
        g.noop_cmds++;
        push_hw_event(hc.idx, kTrbCmdCompEvt, 0x100u);
        /* Consume the command completion event just as the real submit_cmd does. */
        auto *ring = reinterpret_cast<Trb *>(hc.evt_ring.nc_va);
        out_comp = ring[hc.evt_deq];
        hc.evt_deq++;
        if (hc.evt_deq >= kRingTrbs) {
            hc.evt_deq = 0u;
            hc.evt_ccs ^= 1u;
        }
        g.hc[hc.idx].erdp_writes++;
        return true;
    }
    return false;
}

} // namespace

namespace malum::rp1::msi {
bool prepare(uint64_t) noexcept {
    g.prepare_calls++;
    return g.prepare_ok;
}
bool route(unsigned line, unsigned vector, Trigger trigger, unsigned lines) noexcept {
    g.route_calls++;
    CHECK(trigger == Trigger::level);
    CHECK(lines == 1u);
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        if (g_usb->hc[c].msi_line == line && g_usb->hc[c].msi_vector == vector) {
            g.hc[c].routed = true;
            return true;
        }
    }
    return false;
}
void acknowledge(unsigned line) noexcept {
    g.ack_calls++;
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        if (g_usb->hc[c].msi_line == line) {
            g.hc[c].waiting_for_ack = false;
            deliver_interrupts(c);
        }
    }
}
} // namespace malum::rp1::msi

namespace {

#include "xhci_irq.inc"

void reset(const char *name, uint32_t boot_arg_irq = 1u) {
    g_case = name;
    g = {};
    g_state = {};
    g.boot_arg_irq = boot_arg_irq;
    g.registry_ready = true;
    g.prepare_ok = true;
    g_usb->rp1_bar1_pa = 0x1c00000000ULL;
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        g_locks[c] = {};
        auto &hc = g_usb->hc[c];
        hc.online = true;
        hc.idx = static_cast<uint8_t>(c);
        hc.mmio = {c};
        hc.op_off = 0u;
        hc.rt_off = 0u;
        hc.max_ports = 2u;
        hc.evt_deq = 0u;
        hc.evt_ccs = 1u;
        hc.msi_line = (c == 0u) ? rp1::msi::usb0 : rp1::msi::usb1;
        hc.msi_vector = (c == 0u) ? kMsiVecUsb0 : kMsiVecUsb1;
        hc.lock = &g_locks[c];
        hc.evt_ring.nc_va = reinterpret_cast<uint8_t *>(g.hc[c].ring);
        hc.evt_ring.pa = 0x200000ULL + c * 0x1000ULL;
        g.hc[c].pcs = 1u;
        g.hc[c].iman = kIrImanIe;
    }
}

void start_worker() {
    g_quit = false;
    g.end = 0u;
    g_worker = std::thread([] {
        try {
            xhci_worker_thread(nullptr);
        } catch (Stop) {
        }
    });
    g_paused.acquire();
}

void run_for(uint64_t us) {
    g.end = g.now + us;
    g_go.release();
    g_paused.acquire();
}

void stop_worker() {
    g_quit = true;
    g_go.release();
    g_worker.join();
}

void test_irq_wake_and_idle_rate() {
    reset("irq_wake_and_idle_rate", 1u);
    start_worker();
    /* Advance 3.5s so start_interrupts() runs, passes No-Op self-test on both hosts, and switches to IRQ mode. */
    run_for(3500000ULL);
    CHECK(g_usb->irq_on);
    CHECK(g_usb->hc[0].irq_on && g_usb->hc[1].irq_on);
    CHECK(g.noop_cmds == 2u);
    CHECK(g.route_calls == 2u);
    CHECK(g_usb->hc[0].irq_hits >= 1u && g_usb->hc[1].irq_hits >= 1u);

    /* 2 seconds of idle: should wake only on the ~250 ms (4 Hz) watchdog, NOT 250 Hz! */
    const uint64_t wake0 = g_usb->wakeups;
    run_for(2000000ULL);
    const uint64_t idle_wakes = g_usb->wakeups - wake0;
    CHECK(idle_wakes >= 7u && idle_wakes <= 12u);

    /* Burst of HID events every 10 ms across both controllers: worker wakes immediately on IRQ. */
    g.max_event_lat = 0u;
    g.hid_dispatched = 0u;
    const uint32_t hits0 = g_usb->irq_hits;
    g.event_every = 10000ULL;
    g.next_event = g.now + 5000ULL;
    run_for(200000ULL);
    g.event_every = 0u;
    CHECK(g.hid_dispatched >= 18u);
    CHECK(g_usb->irq_hits - hits0 >= 18u);
    CHECK(g.max_event_lat < 100ULL);
    CHECK(g_usb->irq_late == 0u);

    /* Port Status Change Event wakes root-port scan immediately. */
    const uint32_t scans0 = g.hc[0].port_scans;
    push_hw_event(0u, kTrbPortStatusChgEvt);
    run_for(5000ULL);
    CHECK(g.hc[0].port_scans > scans0);

    stop_worker();
}

void test_selftest_fallback() {
    reset("selftest_fallback", 1u);
    g.hc[0].lose = true;
    g.hc[1].lose = true;
    start_worker();
    /* Run through all 5 retries (3s + 4*2s = 11s) + margin. */
    run_for(12000000ULL);
    CHECK(!g_usb->irq_on);
    CHECK(!g_usb->hc[0].irq_on && !g_usb->hc[1].irq_on);
    CHECK(!g.hc[0].registered && !g.hc[1].registered);
    CHECK((g.hc[0].iman & kIrImanIe) == 0u);

    /* Verify legacy polling still delivers all HID events cleanly. */
    g.hid_dispatched = 0u;
    g.event_every = 10000ULL;
    g.next_event = g.now + 2000ULL;
    run_for(100000ULL);
    g.event_every = 0u;
    CHECK(g.hid_dispatched >= 9u);
    stop_worker();
}

void test_partial_selftest_rollback() {
    reset("partial_selftest_rollback", 1u);
    /* xHCI0 passes self-test, xHCI1 drops IRQ -> xHCI0 must be rolled back cleanly! */
    g.hc[0].lose = false;
    g.hc[1].lose = true;
    start_worker();
    run_for(3500000ULL);
    CHECK(!g_usb->irq_on);
    CHECK(!g_usb->hc[0].irq_on && !g_usb->hc[1].irq_on);
    CHECK(!g.hc[0].registered && !g.hc[1].registered);
    CHECK((g.hc[0].iman & kIrImanIe) == 0u);
    stop_worker();
}

void test_lost_irq_failover() {
    reset("lost_irq_failover", 1u);
    start_worker();
    run_for(3500000ULL);
    CHECK(g_usb->irq_on);

    /* Now interrupts silently die while HID events keep arriving. */
    g.hc[0].lose = true;
    g.hc[1].lose = true;
    g.hid_dispatched = 0u;
    g.event_every = 20000ULL;
    g.next_event = g.now + 5000ULL;
    run_for(1500000ULL);
    g.event_every = 0u;
    CHECK(!g_usb->irq_on);
    CHECK(!g_usb->hc[0].irq_on && !g_usb->hc[1].irq_on);
    CHECK(g_usb->irq_late >= kMaxLateIrqs);
    CHECK(g.hid_dispatched >= 50u);
    stop_worker();
}

void test_boot_arg_opt_out() {
    reset("boot_arg_opt_out", 0u);
    start_worker();
    run_for(5000000ULL);
    CHECK(!g_usb->irq_on);
    CHECK(g.prepare_calls == 0u);
    CHECK(g.route_calls == 0u);
    CHECK(g.noop_cmds == 0u);

    g.hid_dispatched = 0u;
    g.event_every = 10000ULL;
    g.next_event = g.now + 2000ULL;
    run_for(100000ULL);
    g.event_every = 0u;
    CHECK(g.hid_dispatched >= 9u);
    stop_worker();
}

void test_hid_out_wakes_immediately() {
    reset("hid_out_wakes_immediately", 1u);
    g_usb->hid[0].active = true;
    g_usb->hid[0].hc_idx = 0u;
    start_worker();
    run_for(3500000ULL);
    CHECK(g_usb->irq_on);

    g_usb->hid[0].out_pending = true;
    __atomic_fetch_add(&g_usb->irq_hits, 1u, __ATOMIC_RELEASE);
    kpi_thread_wakeup_prim(&g_usb->irq_hits, true, kThreadAwakened);
    run_for(5000ULL);
    CHECK(g.hid_out_sent == 1u);
    stop_worker();
}

} // namespace

int main() {
    test_irq_wake_and_idle_rate();
    test_selftest_fallback();
    test_partial_selftest_rollback();
    test_lost_irq_failover();
    test_boot_arg_opt_out();
    test_hid_out_wakes_immediately();
    if (g_failures) {
        std::fprintf(stderr, "%d xhci_irq check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("xhci_irq_driver: ALL 6 TESTS PASSED\n");
    return 0;
}
