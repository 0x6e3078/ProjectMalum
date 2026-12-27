/* Host C++20 ASan+UBSan stress & port-sanity harness for custom xHCI RP1 MSI-X interrupt handling. */
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "quiesce_policy.hpp"
#include "rp1_msi.hpp"

namespace malum {
struct OSObject {};
struct IORegistryEntry : OSObject {};
struct IOService : IORegistryEntry {};
struct IOLock {
    std::mutex m;
};
using IOReturn = int;
inline constexpr IOReturn kIOReturnSuccess = 0;
inline constexpr IOReturn kIOReturnError = -1;
using IOInterruptHandlerFn = void (*)(OSObject *, void *, IOService *, int);
inline constexpr int kThreadUnint = 0;
inline constexpr int kThreadWaiting = 0;
inline constexpr int kThreadTimedOut = 1;
inline constexpr int kThreadAwakened = 0;
} // namespace malum

namespace malum::xhci {
using namespace malum;

struct StopWorker : std::exception {};

/* ---- Minimal host mocks for XNU KPIs, MMIO, RP1 MSI-X, and FDT gate ---- */
struct FakeMmio;
struct MmioRegion {
    FakeMmio *dev = nullptr;
    uint32_t rd32(uint32_t off) const;
    void wr32(uint32_t off, uint32_t v) const;
    void wr32_relaxed(uint32_t off, uint32_t v) const { wr32(off, v); }
};

struct alignas(16) Trb {
    uint32_t p0, p1, status, ctrl;
};

struct DmaPage {
    void *nc_va = nullptr;
    uint64_t pa = 0u;
};

struct HidDeviceCtx {
    bool active = false;
    uint8_t hc_idx = 0u;
    volatile bool out_pending = false;
};

struct HubState {
    uint8_t ports = 0u;
};

struct FakeReadiness {
    bool due(uint64_t) const { return false; }
};
struct FakeProbe {
    FakeReadiness readiness;
    bool resume() { return true; }
};
struct BulkTransportCtx {
    FakeProbe probe;
    bool active = false;
    uint8_t hc_idx = 0u;
};
struct DeviceDone {};

#include "xhci_irq_types.inc"

inline constexpr uint32_t kOpUsbCmdRs = 1u << 0;

struct XhciController {
    bool online = false;
    uint8_t idx = 0u;
    MmioRegion mmio{};
    uint32_t op_off = 0x20u;
    uint32_t db_off = 0x2000u;
    uint32_t rt_off = 0x1000u;
    uint32_t max_slots = 16u;
    uint32_t max_ports = 2u;
    uint32_t ctx_size = 64u;
    uint32_t cmd_enq = 0u;
    uint8_t cmd_pcs = 1u;
    uint32_t evt_deq = 0u;
    uint8_t evt_ccs = 1u;
    IOLock *lock = nullptr;
    uint8_t port_enumerated[16]{};
    uint8_t port_tries[16]{};
    uint8_t port_slot[16]{};
    uint8_t slot_live[kMaxSlotsPerHc + 1u]{};
    HubState hub[kMaxSlotsPerHc + 1u]{};
    DmaPage evt_ring{};

    bool irq_routed = false;
    bool irq_enabled = false;
    bool irq_level = false;
    IOService *irq_nub = nullptr;
    volatile uint32_t irq_hits = 0u;
    volatile uint32_t irq_empty = 0u;
    volatile uint32_t irq_pending = 0u;
};

struct UsbDriverState {
    XhciController hc[kNumControllers];
    HidDeviceCtx hid[kMaxHidDevs];
    BulkTransportCtx bulk[1];
    uint64_t rp1_bar1_pa = 0x1c00000000ULL;
    uint32_t irq_wake = 0u;
    bool irq_on = false;
    uint32_t irq_wakeups = 0u;
    uint32_t irq_late = 0u;
    uint32_t irq_storms = 0u;
};

UsbDriverState *g_usb = nullptr;

inline uint64_t to_rp1_dma(uint64_t host_pa) {
    return host_pa | kRp1DmaHiMask;
}
inline uint32_t op_rd32(const XhciController &hc, uint32_t off) {
    return hc.mmio.rd32(hc.op_off + off);
}
inline void op_wr32(const XhciController &hc, uint32_t off, uint32_t v) {
    hc.mmio.wr32(hc.op_off + off, v);
}
inline uint32_t ir_rd32(const XhciController &hc, uint32_t off) {
    return hc.mmio.rd32(hc.rt_off + 0x20u + off);
}
inline void ir_wr32(const XhciController &hc, uint32_t off, uint32_t v) {
    hc.mmio.wr32(hc.rt_off + 0x20u + off, v);
}

namespace platform {
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lock) : l(lock) {
        if (l) l->m.lock();
    }
    ~ScopedIoLock() {
        if (l) l->m.unlock();
    }
};
template <class Fn> bool wait_us_until(uint32_t, uint32_t, Fn &&fn) {
    for (int i = 0; i < 10; ++i)
        if (fn()) return true;
    return false;
}
} // namespace platform

/* ---- Hardware simulation state ---- */
struct FakeMmio {
    uint32_t usbcmd = kOpUsbCmdRs | kOpUsbCmdInte;
    uint32_t usbsts = 0u;
    uint32_t iman = 0u;
    uint32_t imod = kIrImodDefault;
    uint32_t erdp_lo = 0u;
    uint32_t erdp_hi = 0u;
    uint32_t portsc[16]{};
    bool ehb = false;

    /* Order tracking for spec verification */
    uint32_t seq = 0u;
    uint32_t last_eint_clear_seq = 0u;
    uint32_t last_iman_ip_clear_seq = 0u;
    uint32_t last_iman_read_seq = 0u;
    uint32_t last_ack_seq = 0u;
    bool saw_imod_zero_on_cmd = false;
    bool saw_ehb_clear_before_route = false;
    bool saw_iman_read_before_ack = false;
    uint32_t erdp_ehb_clears = 0u;
};

struct Harness {
    FakeMmio hw[kNumControllers];
    Trb evt_rings[kNumControllers][kRingTrbs]{};
    uint32_t evt_enq[kNumControllers]{};
    uint8_t evt_pcs[kNumControllers]{1u, 1u};
    IOLock locks[kNumControllers];
    IOService fake_nub;

    /* Configurable knobs */
    bool boot_arg_irq_present = true;
    uint32_t boot_arg_irq = 1u;
    bool boot_arg_level_present = false;
    uint32_t boot_arg_level = 0u;
    unsigned fdt_usb_mask = 0x3u;
    bool nub_present = true;
    bool msi_prepare_ok = true;
    bool msi_route_ok[kNumControllers] = {true, true};
    bool deliver_selftest_irq[kNumControllers] = {true, true};
    bool enumerate_ok = false;

    /* Tracking */
    std::atomic<uint64_t> fake_now_us{0u};
    std::atomic<uint32_t> prepare_calls{0u};
    std::atomic<uint32_t> route_calls{0u};
    std::atomic<uint32_t> ack_calls{0u};
    std::atomic<uint32_t> register_calls{0u};
    std::atomic<uint32_t> unregister_calls{0u};
    std::atomic<uint32_t> enable_calls{0u};
    std::atomic<uint32_t> disable_calls{0u};
    std::atomic<uint32_t> release_calls{0u};
    std::atomic<uint32_t> hid_events_dispatched{0u};
    std::atomic<uint32_t> hid_outputs_sent{0u};
    std::atomic<uint32_t> poll_sleeps{0u};
    std::atomic<uint32_t> port_enumerations{0u};
    std::atomic<uint32_t> port_teardowns{0u};
    std::atomic<uint32_t> hub_scans{0u};
    std::atomic<uint32_t> hid_watchdogs{0u};
    rp1::msi::Trigger routed_trigger[kNumControllers] = {rp1::msi::Trigger::edge, rp1::msi::Trigger::edge};
    IOInterruptHandlerFn handlers[kNumControllers]{};
    void *handler_refcons[kNumControllers]{};
    bool irq_registered[kNumControllers]{};
    bool irq_enabled[kNumControllers]{};

    /* Wait/wakeup synchronization */
    std::mutex wait_mu;
    std::condition_variable wait_cv;
    bool waiter_asleep = false;
    bool wakeup_pending = false;
    std::atomic<bool> stop_worker{false};
    std::atomic<uint32_t> max_sleeps_before_stop{0u};
};

Harness *g_h = nullptr;

uint32_t MmioRegion::rd32(uint32_t off) const {
    if (off == 0x20u + kOpUsbCmd) return dev->usbcmd;
    if (off == 0x20u + kOpUsbSts) return dev->usbsts;
    if (off >= 0x20u + kOpPortScBase && off < 0x20u + kOpPortScBase + 16u * 0x10u &&
        ((off - (0x20u + kOpPortScBase)) & 0xFu) == 0u) {
        const uint32_t p = (off - (0x20u + kOpPortScBase)) / 0x10u;
        return dev->portsc[p];
    }
    if (off == 0x1020u + kIrIman) {
        dev->last_iman_read_seq = ++dev->seq;
        return dev->iman;
    }
    if (off == 0x1020u + kIrImod) return dev->imod;
    if (off == 0x1020u + kIrErdpLo) return (dev->erdp_lo & ~kIrErdpEhb) | (dev->ehb ? kIrErdpEhb : 0u);
    if (off == 0x1020u + kIrErdpHi) return dev->erdp_hi;
    return 0u;
}

void MmioRegion::wr32(uint32_t off, uint32_t v) const {
    if (off == 0x20u + kOpUsbCmd) {
        dev->usbcmd = v;
        if ((v & kOpUsbCmdRs) == 0u) dev->usbsts |= quiesce::kXhciStsHch;
        return;
    }
    if (off == 0x20u + kOpUsbSts) {
        if (v & kOpUsbStsEint) {
            dev->usbsts &= ~kOpUsbStsEint;
            dev->last_eint_clear_seq = ++dev->seq;
        }
        return;
    }
    if (off >= 0x20u + kOpPortScBase && off < 0x20u + kOpPortScBase + 16u * 0x10u &&
        ((off - (0x20u + kOpPortScBase)) & 0xFu) == 0u) {
        const uint32_t p = (off - (0x20u + kOpPortScBase)) / 0x10u;
        if (v & (1u << 17)) dev->portsc[p] &= ~(1u << 17); /* RW1C CSC */
        return;
    }
    if (off == 0x1020u + kIrIman) {
        if (v & kIrImanIp) {
            dev->iman &= ~kIrImanIp;
            dev->last_iman_ip_clear_seq = ++dev->seq;
        }
        if (v & kIrImanIe)
            dev->iman |= kIrImanIe;
        else
            dev->iman &= ~kIrImanIe;
        return;
    }
    if (off == 0x1020u + kIrImod) {
        dev->imod = v;
        return;
    }
    if (off == 0x1020u + kIrErdpLo) {
        dev->erdp_lo = v & ~kIrErdpEhb;
        if (v & kIrErdpEhb) {
            dev->ehb = false;
            dev->erdp_ehb_clears++;
        }
        return;
    }
    if (off == 0x1020u + kIrErdpHi) {
        dev->erdp_hi = v;
        return;
    }
}

void post_event_trb(uint32_t c, uint32_t trb_type, bool raise_irq) {
    Trb &slot = g_h->evt_rings[c][g_h->evt_enq[c]];
    slot.p0 = 0u;
    slot.p1 = 0u;
    slot.status = 1u << 24;
    slot.ctrl = (trb_type << 10) | (g_h->evt_pcs[c] & 1u);
    g_h->evt_enq[c]++;
    if (g_h->evt_enq[c] >= kRingTrbs) {
        g_h->evt_enq[c] = 0u;
        g_h->evt_pcs[c] ^= 1u;
    }
    FakeMmio &hw = g_h->hw[c];
    /* Hardware only asserts interrupt if EHB==0, USBCMD.INTE==1, and IMAN.IE==1 (xHCI 1.1 §4.17.2). */
    const bool can_assert = !hw.ehb && (hw.usbcmd & kOpUsbCmdInte) != 0u && (hw.iman & kIrImanIe) != 0u;
    hw.ehb = true;
    hw.usbsts |= kOpUsbStsEint;
    hw.iman |= kIrImanIp;
    if (raise_irq && can_assert && g_h->irq_enabled[c] && g_h->handlers[c]) {
        g_h->handlers[c](&g_h->fake_nub, g_h->handler_refcons[c], &g_h->fake_nub,
                         static_cast<int>(kXhciMsiVectorBase + c));
    }
}

/* ---- Stubs for functions referenced by xhci_rp1.cpp ---- */
void klog(const char *, ...) {}
uint64_t now_usec() {
    return g_h->fake_now_us.fetch_add(1000u, std::memory_order_relaxed);
}
void kpi_IOSleep(uint32_t ms) {
    g_h->fake_now_us.fetch_add(uint64_t(ms) * 1000u, std::memory_order_relaxed);
    const uint32_t n = g_h->poll_sleeps.fetch_add(1u) + 1u;
    if (g_h->stop_worker.load() ||
        (g_h->max_sleeps_before_stop.load() && n >= g_h->max_sleeps_before_stop.load()))
        throw StopWorker{};
}
void kpi_PE_parse_boot_argn(const char *name, void *val, int) {
    if (std::strcmp(name, "malum_xhci_irq") == 0 && g_h->boot_arg_irq_present)
        *static_cast<uint32_t *>(val) = g_h->boot_arg_irq;
    if (std::strcmp(name, "malum_xhci_irq_level") == 0 && g_h->boot_arg_level_present)
        *static_cast<uint32_t *>(val) = g_h->boot_arg_level;
}
IORegistryEntry *kpi_IOBSDRegistryEntryForDeviceTree(char *) {
    return g_h->nub_present ? &g_h->fake_nub : nullptr;
}
const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *o, const char *) {
    return o;
}
void kpi_OSObject_release(const OSObject *) {
    g_h->release_calls++;
}
IOReturn kpi_IOService_registerInterrupt(IOService *, int idx, OSObject *, IOInterruptHandlerFn fn,
                                         void *ref) {
    const uint32_t c = static_cast<uint32_t>(idx) - kXhciMsiVectorBase;
    assert(c < kNumControllers);
    g_h->handlers[c] = fn;
    g_h->handler_refcons[c] = ref;
    g_h->irq_registered[c] = true;
    g_h->register_calls++;
    return kIOReturnSuccess;
}
IOReturn kpi_IOService_unregisterInterrupt(IOService *, int idx) {
    const uint32_t c = static_cast<uint32_t>(idx) - kXhciMsiVectorBase;
    assert(c < kNumControllers);
    g_h->irq_registered[c] = false;
    g_h->handlers[c] = nullptr;
    g_h->unregister_calls++;
    return kIOReturnSuccess;
}
IOReturn kpi_IOService_enableInterrupt(IOService *, int idx) {
    const uint32_t c = static_cast<uint32_t>(idx) - kXhciMsiVectorBase;
    assert(c < kNumControllers);
    g_h->irq_enabled[c] = true;
    g_h->enable_calls++;
    return kIOReturnSuccess;
}
IOReturn kpi_IOService_disableInterrupt(IOService *, int idx) {
    const uint32_t c = static_cast<uint32_t>(idx) - kXhciMsiVectorBase;
    assert(c < kNumControllers);
    g_h->irq_enabled[c] = false;
    g_h->disable_calls++;
    return kIOReturnSuccess;
}
void kpi_clock_get_uptime(uint64_t *out) {
    *out = g_h->fake_now_us.load();
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) {
    *out = ns / 1000u;
}
int kpi_assert_wait_deadline(volatile void *, int, uint64_t) {
    std::lock_guard<std::mutex> lk(g_h->wait_mu);
    g_h->waiter_asleep = true;
    return kThreadWaiting;
}
int kpi_thread_wakeup_prim(volatile void *, bool, int) {
    {
        std::lock_guard<std::mutex> lk(g_h->wait_mu);
        g_h->wakeup_pending = true;
    }
    g_h->wait_cv.notify_all();
    return 0;
}
int kpi_thread_block(void *) {
    std::unique_lock<std::mutex> lk(g_h->wait_mu);
    const bool woken = g_h->wait_cv.wait_for(lk, std::chrono::milliseconds(8),
                                             []() { return g_h->wakeup_pending || g_h->stop_worker.load(); });
    g_h->waiter_asleep = false;
    const bool was_pending = g_h->wakeup_pending;
    g_h->wakeup_pending = false;
    lk.unlock();
    if (g_h->stop_worker.load()) throw StopWorker{};
    if (!woken && !was_pending) {
        g_h->fake_now_us.fetch_add(kIrqWakeTimeoutUs, std::memory_order_relaxed);
        return kThreadTimedOut;
    }
    return kThreadAwakened;
}

bool submit_cmd(XhciController &hc, uint32_t, uint32_t, uint32_t, uint32_t ctrl, Trb &comp) {
    const uint32_t type = (ctrl >> 10) & 0x3Fu;
    assert(type == kTrbNoOpCmd);
    FakeMmio &hw = g_h->hw[hc.idx];
    if (hw.imod == 0u) hw.saw_imod_zero_on_cmd = true;
    /* Simulate controller writing Command Completion Event TRB & asserting interrupt if IMOD==0 and EHB==0 */
    const bool should_fire = g_h->deliver_selftest_irq[hc.idx] && (hw.imod == 0u);
    post_event_trb(hc.idx, kTrbCmdCompEvt, should_fire);
    /* Consume the event as wait_event_type() would */
    comp.ctrl = (kTrbCmdCompEvt << 10);
    return true;
}

void dispatch_hid_xfer_event_locked(XhciController &, const Trb &) {
    g_h->hid_events_dispatched++;
}
void recover_hid_eps_locked(XhciController &) {}
void send_hid_output_reports_locked(XhciController &hc) {
    for (uint32_t i = 0; i < kMaxHidDevs; ++i) {
        if (g_usb->hid[i].active && g_usb->hid[i].hc_idx == hc.idx && g_usb->hid[i].out_pending) {
            g_usb->hid[i].out_pending = false;
            g_h->hid_outputs_sent++;
        }
    }
}
void teardown_port_slot_locked(XhciController &, uint32_t) {
    g_h->port_teardowns++;
}
bool enumerate_port_locked(XhciController &hc, uint32_t p) {
    if (!g_h->enumerate_ok) return false;
    g_h->port_enumerations++;
    /* Mark port enabled after reset, matching real xHCI root-port reset */
    g_h->hw[hc.idx].portsc[p] = (1u << 0) | (1u << 1) | (1u << 9);
    return true;
}
void scan_hub_locked(XhciController &, uint8_t, bool) {
    g_h->hub_scans++;
}
void hid_watchdog_locked(XhciController &) {
    g_h->hid_watchdogs++;
}
DeviceDone stop_bulk_locked(XhciController &, BulkTransportCtx &) {
    return {};
}
void release_bulk_memory(BulkTransportCtx &, DeviceDone) {}

} // namespace malum::xhci

namespace malum::bootdev {
unsigned usb_interrupts() {
    return malum::xhci::g_h->fdt_usb_mask;
}
} // namespace malum::bootdev

namespace malum::rp1::msi {
bool prepare(uint64_t) noexcept {
    malum::xhci::g_h->prepare_calls++;
    return malum::xhci::g_h->msi_prepare_ok;
}
bool route(unsigned line, unsigned vector, Trigger trigger, unsigned) noexcept {
    const uint32_t c = vector - malum::xhci::kXhciMsiVectorBase;
    assert(c < malum::xhci::kNumControllers);
    assert(line == malum::xhci::kXhciMsiLines[c]);
    auto &hw = malum::xhci::g_h->hw[c];
    if (!hw.ehb && hw.erdp_ehb_clears > 0u) hw.saw_ehb_clear_before_route = true;
    malum::xhci::g_h->routed_trigger[c] = trigger;
    malum::xhci::g_h->route_calls++;
    return malum::xhci::g_h->msi_route_ok[c];
}
void acknowledge(unsigned line) noexcept {
    malum::xhci::g_h->ack_calls++;
    for (uint32_t c = 0; c < malum::xhci::kNumControllers; ++c) {
        if (line == malum::xhci::kXhciMsiLines[c]) {
            auto &hw = malum::xhci::g_h->hw[c];
            hw.last_ack_seq = ++hw.seq;
            if (hw.last_iman_read_seq > 0u && hw.last_iman_read_seq < hw.last_ack_seq)
                hw.saw_iman_read_before_ack = true;
        }
    }
}
} // namespace malum::rp1::msi

namespace malum::xhci {
#include "xhci_irq.inc"

void reset_env(UsbDriverState &st, Harness &h) {
    st = UsbDriverState{};
    h.~Harness();
    new (&h) Harness{};
    g_usb = &st;
    g_h = &h;
    for (uint32_t c = 0; c < kNumControllers; ++c) {
        XhciController &hc = st.hc[c];
        hc.online = true;
        hc.idx = static_cast<uint8_t>(c);
        hc.mmio.dev = &h.hw[c];
        hc.lock = &h.locks[c];
        hc.evt_ring.nc_va = h.evt_rings[c];
        hc.evt_ring.pa = 0x40000000ULL + c * 0x1000ULL;
    }
}

/* Test 1: Default boot (malum_xhci_irq unset -> 0) stays in polling mode and passes full port sanity */
void test_default_boot_polling_and_port_sanity() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    h.boot_arg_irq_present = false; /* leave default irq_arg untouched */
    h.enumerate_ok = true;
    /* Connected devices on xHCI0 port 0 and xHCI1 port 1 */
    h.hw[0].portsc[0] = (1u << 0) | (1u << 9);
    h.hw[1].portsc[1] = (1u << 0) | (1u << 9);
    post_event_trb(0u, kTrbXferEvt, false);
    h.fake_now_us.store(4000000u);
    h.max_sleeps_before_stop.store(5u);
    try {
        xhci_worker_thread(nullptr);
    } catch (const StopWorker &) {
    }
    assert(!st.irq_on);
    assert(h.prepare_calls.load() == 0u);
    assert(h.route_calls.load() == 0u);
    assert(h.hid_events_dispatched.load() == 1u);
    assert(st.hc[0].port_enumerated[0] == 1u);
    assert(st.hc[1].port_enumerated[1] == 1u);
    assert(h.port_enumerations.load() == 2u);
    assert(h.hid_watchdogs.load() >= 2u);
}

/* Test 2: FDT capability gate denial prevents any MSI-X routing */
void test_fdt_gate_denial() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    h.fdt_usb_mask = 0x1u; /* only xHCI0 present in FDT, xHCI1 missing -> must roll back xHCI0 */
    assert(!start_interrupts(0x1c00000000ULL, false, h.fdt_usb_mask));
    assert(!st.hc[0].irq_enabled);
    assert(!st.hc[1].irq_enabled);
    assert(h.unregister_calls.load() == h.register_calls.load());
    assert(h.disable_calls.load() == h.enable_calls.load());

    reset_env(st, h);
    h.fdt_usb_mask = 0x0u;
    assert(!start_interrupts(0x1c00000000ULL, false, h.fdt_usb_mask));
    assert(h.prepare_calls.load() == 0u);
    assert(h.route_calls.load() == 0u);
}

/* Test 3: pre-route stuck ERDP.EHB (even with empty ring!) + stale IMAN.IP + IMOD!=0 */
void test_preroute_quiesce_and_edge_selftest() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    /* xHCI0 has stuck EHB=1 with EMPTY event ring (the bug of a conditional flush_erdp). */
    h.hw[0].ehb = true;
    h.hw[0].usbsts = kOpUsbStsEint;
    h.hw[0].iman = kIrImanIp | kIrImanIe;
    h.hw[0].imod = kIrImodDefault;
    /* xHCI1 has stuck EHB=1 PLUS a stale HID event TRB that must be dispatched, not dropped. */
    post_event_trb(1u, kTrbXferEvt, false);
    h.hw[1].ehb = true;
    h.hw[1].usbsts = kOpUsbStsEint;
    h.hw[1].iman = kIrImanIp | kIrImanIe;
    h.hw[1].imod = kIrImodDefault;

    assert(start_interrupts(0x1c00000000ULL, false, 0x3u));
    assert(h.hid_events_dispatched.load() == 1u);
    for (uint32_t c = 0; c < kNumControllers; ++c) {
        assert(st.hc[c].irq_enabled);
        assert(!st.hc[c].irq_level);
        assert(h.routed_trigger[c] == rp1::msi::Trigger::edge);
        assert(h.hw[c].saw_ehb_clear_before_route);
        assert(h.hw[c].saw_imod_zero_on_cmd);
        assert(h.hw[c].imod == kIrImodDefault);                               /* restored after self-test */
        assert((h.hw[c].iman & kIrImanIe) == 0u);                             /* masked until sleep */
        assert(h.hw[c].last_eint_clear_seq < h.hw[c].last_iman_ip_clear_seq); /* xHCI 1.1 §5.4.2 */
    }
    assert(h.ack_calls.load() == 0u); /* edge mode does not write APBS IACK */
    stop_interrupts();
    assert(h.unregister_calls.load() == 2u);
}

/* Test 4: Level-triggered A/B mode calls APBS acknowledge AFTER MMIO readback */
void test_level_mode_ack_ordering() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    assert(start_interrupts(0x1c00000000ULL, true, 0x3u));
    for (uint32_t c = 0; c < kNumControllers; ++c) {
        assert(st.hc[c].irq_level);
        assert(h.routed_trigger[c] == rp1::msi::Trigger::level);
        assert(h.hw[c].saw_iman_read_before_ack);
    }
    assert(h.ack_calls.load() >= 2u);
    stop_interrupts();
}

/* Test 5: No fake selftest success — partial failure rolls back xHCI0 when xHCI1 times out */
void test_partial_rollback() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    h.deliver_selftest_irq[0] = true;
    h.deliver_selftest_irq[1] = false;
    assert(!start_interrupts(0x1c00000000ULL, false, 0x3u));
    assert(!st.hc[0].irq_enabled);
    assert(!st.hc[1].irq_enabled);
    assert(h.register_calls.load() == 2u);
    assert(h.unregister_calls.load() == 2u);
    assert(h.disable_calls.load() == 2u);
}

/* Test 6: Explicit missed-IRQ counterexample — failover after kIrqMissedLimit consecutive late events */
void test_missed_interrupt_failover() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    h.fake_now_us.store(4000000u);

    std::thread worker([]() {
        try {
            xhci_worker_thread(nullptr);
        } catch (const StopWorker &) {
        }
    });

    for (int i = 0; i < 200 && !__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE));

    /* Deliver HID events WITHOUT firing hardware IRQ -> forces kIrqMissedLimit timeouts -> polling fallback */
    for (int round = 0; round < 40 && __atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE); ++round) {
        {
            platform::ScopedIoLock lk(st.hc[0].lock);
            post_event_trb(0u, kTrbXferEvt, false);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(!__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE));
    assert(st.irq_late >= kIrqMissedLimit);
    assert(!st.hc[0].irq_enabled && !st.hc[1].irq_enabled);
    assert(h.hid_events_dispatched.load() >= kIrqMissedLimit);

    h.stop_worker.store(true);
    worker.join();
}

/* Test 7: Explicit spurious / empty-ISR storm counterexample triggers safe fallback to polling */
void test_interrupt_storm_fallback() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    h.fake_now_us.store(4000000u);

    std::thread worker([]() {
        try {
            xhci_worker_thread(nullptr);
        } catch (const StopWorker &) {
        }
    });

    for (int i = 0; i < 200 && !__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE));

    /* Fire spurious empty ISRs (no EINT, no IMAN.IP, no event TRBs) */
    for (uint32_t i = 0; i < kIrqEmptyStormLimit + 10u && __atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE);
         ++i) {
        h.hw[0].usbsts = 0u;
        h.hw[0].iman = 0u;
        if (h.handlers[0]) h.handlers[0](&h.fake_nub, h.handler_refcons[0], &h.fake_nub, kXhciMsiVectorBase);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    for (int i = 0; i < 100 && __atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

    assert(!__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE));
    assert(st.irq_storms >= 1u);
    assert(!st.hc[0].irq_enabled && !st.hc[1].irq_enabled);

    h.stop_worker.store(true);
    worker.join();
}

/* Test 8: Full port sanity gate in opt-in IRQ mode (connect, PSC replug, hub scan, HID output wakeup) */
void test_full_port_sanity_gate_irq_mode() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    h.enumerate_ok = true;
    h.fake_now_us.store(4000000u);
    /* Initial connected port on xHCI0 port 0 and active hub on xHCI1 slot 1 */
    h.hw[0].portsc[0] = (1u << 0) | (1u << 9);
    st.hc[1].slot_live[1] = 1u;
    st.hc[1].hub[1].ports = 4u;
    st.hid[0].active = true;
    st.hid[0].hc_idx = 0u;

    std::thread worker([]() {
        try {
            xhci_worker_thread(nullptr);
        } catch (const StopWorker &) {
        }
    });

    for (int i = 0; i < 200 && !__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE));
    assert(st.hc[0].port_enumerated[0] == 1u);
    assert(h.hub_scans.load() >= 1u);

    /* Simulate fast replug (CCS=1, PED=1, CSC=1) + Port Status Change Event TRB with IRQ */
    {
        platform::ScopedIoLock lk(st.hc[0].lock);
        h.hw[0].portsc[0] = (1u << 0) | (1u << 1) | (1u << 9) | (1u << 17);
        post_event_trb(0u, kTrbPortStatusChgEvt, true);
    }
    for (int i = 0; i < 100 && h.port_teardowns.load() == 0u; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(h.port_teardowns.load() >= 1u);
    assert(h.port_enumerations.load() >= 2u);

    /* Verify HID output report wakes sleeping IRQ worker immediately */
    st.hid[0].out_pending = true;
    __atomic_fetch_add(&st.irq_wake, 1u, __ATOMIC_RELEASE);
    kpi_thread_wakeup_prim(&st.irq_wake, true, kThreadAwakened);
    for (int i = 0; i < 100 && h.hid_outputs_sent.load() == 0u; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(h.hid_outputs_sent.load() == 1u);

    h.stop_worker.store(true);
    kpi_thread_wakeup_prim(&st.irq_wake, true, kThreadAwakened);
    worker.join();
}

/* Test 9: Reset/quiesce mid-flight while worker is asleep in wait_for_xhci_interrupt */
void test_quiesce_mid_flight() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    h.fake_now_us.store(4000000u);

    std::thread worker([]() {
        try {
            xhci_worker_thread(nullptr);
        } catch (const StopWorker &) {
        }
    });

    for (int i = 0; i < 200 && !__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE));

    quiesce();
    assert(!__atomic_load_n(&st.irq_on, __ATOMIC_ACQUIRE));
    assert(!st.hc[0].online && !st.hc[1].online);
    assert(!st.hc[0].irq_enabled && !st.hc[1].irq_enabled);
    assert((h.hw[0].usbcmd & kOpUsbCmdRs) == 0u);
    assert((h.hw[1].usbcmd & kOpUsbCmdRs) == 0u);

    h.stop_worker.store(true);
    kpi_thread_wakeup_prim(&st.irq_wake, true, kThreadAwakened);
    worker.join();
}

} // namespace malum::xhci

int main() {
    malum::xhci::test_default_boot_polling_and_port_sanity();
    malum::xhci::test_fdt_gate_denial();
    malum::xhci::test_preroute_quiesce_and_edge_selftest();
    malum::xhci::test_level_mode_ack_ordering();
    malum::xhci::test_partial_rollback();
    malum::xhci::test_missed_interrupt_failover();
    malum::xhci::test_interrupt_storm_fallback();
    malum::xhci::test_full_port_sanity_gate_irq_mode();
    malum::xhci::test_quiesce_mid_flight();
    std::printf("xhci_irq_driver: all 9 ASan+UBSan stress & port-sanity scenarios PASSED\n");
    return 0;
}
