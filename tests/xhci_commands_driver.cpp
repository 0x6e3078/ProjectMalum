// SPDX-License-Identifier: MIT
/* Host test for what the xHCI driver does when the controller answers late or not at all. It compiles the
 * driver's own functions (cut out of xhci_rp1.cpp by test_xhci_commands.py) against a model controller whose
 * events arrive at a set time. */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <vector>

#include "device_memory.hpp"
#include "usb_protocol.hpp"

namespace usb = malum::usb;
using malum::DeviceDone;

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

constexpr uint32_t kTrbSetup = 2u, kTrbData = 3u, kTrbStatus = 4u, kTrbXferEvt = 32u, kTrbCmdCompEvt = 33u;
constexpr uint32_t kMaxSlotsPerHc = 16u, kMaxHidDevs = 2u, kMaxBulkDevs = 2u;
constexpr uint64_t kNever = ~0ULL;

struct Trb {
    uint32_t p0, p1, status, ctrl;
};
struct DmaPage {
    void *md;
    uint8_t *nc_va;
    uint64_t pa;
};
struct DmaBuffer {
    void *md;
    uint8_t *va;
    uint64_t pa;
    uint32_t size;
};
struct OSObject {};
struct IOService {};
struct HidDeviceCtx {
    bool active;
    uint8_t hc_idx, slot_id;
    DmaPage ep_ring, report_buf;
    void *report_md, *iohid_obj;
};
struct BulkTransportCtx {
    struct {
        int cancels;
        void cancel() { ++cancels; }
    } probe;
    bool active;
    uint8_t hc_idx, slot_id;
    uint8_t in_dci, out_dci;
    DmaPage in_ring, out_ring;
    DmaBuffer xfer_buf;
};
struct XhciController {
    uint8_t idx;
    uint32_t cmd_enq;
    uint8_t cmd_pcs;
    uint8_t slot_parent[kMaxSlotsPerHc + 1u], slot_live[kMaxSlotsPerHc + 1u];
    uint8_t slot_hub_port[kMaxSlotsPerHc + 1u];
    struct {
        uint8_t ports;
    } hub[kMaxSlotsPerHc + 1u];
    DmaPage dcbaa, cmd_ring, ctrl_buf;
    DmaPage dev_ctx[kMaxSlotsPerHc + 1u], ep0_ring[kMaxSlotsPerHc + 1u];
    uint32_t ep0_enq[kMaxSlotsPerHc + 1u];
    uint8_t ep0_pcs[kMaxSlotsPerHc + 1u];
};
struct {
    HidDeviceCtx hid[kMaxHidDevs];
    BulkTransportCtx bulk[kMaxBulkDevs];
} g_state, *g_usb = &g_state;

/* The model: commands complete in order, each g_delay after it was issued and never before an earlier one. */
struct Event {
    uint64_t at;
    Trb trb;
};
uint64_t g_now, g_delay, g_last_done;
std::deque<Event> g_events;
std::vector<Trb> g_commands;
Trb g_pushed;
uint64_t g_pushed_at;
int g_pages_freed, g_buffers_freed;
uint8_t g_next_slot = 5u;

uint64_t now_usec() {
    return g_now += 10u;
}
void udelay(uint32_t us) {
    g_now += us;
}
uint64_t to_rp1_dma(uint64_t pa) {
    return pa | 0x1000000000ULL;
}
uint64_t ring_push(Trb *, uint64_t dma, uint32_t &enq, uint8_t &, uint32_t p0, uint32_t p1, uint32_t status,
                   uint32_t ctrl) {
    g_pushed = {p0, p1, status, ctrl};
    return g_pushed_at = dma + 16u * enq++;
}
void ring_db(XhciController &, uint32_t slot, uint32_t) {
    if (slot != 0u) return; /* a device that never answers */
    g_commands.push_back(g_pushed);
    if (g_delay == kNever) return;
    const uint32_t type = (g_pushed.ctrl >> 10) & 0x3Fu;
    const uint32_t id = type == 9u ? g_next_slot : g_pushed.ctrl >> 24;
    const uint64_t at = g_now + g_delay > g_last_done ? g_now + g_delay : g_last_done + 1u;
    g_last_done = at;
    g_events.push_back({at,
                        {static_cast<uint32_t>(g_pushed_at), static_cast<uint32_t>(g_pushed_at >> 32),
                         1u << 24, (kTrbCmdCompEvt << 10) | (id << 24) | 1u}});
}
void flush_erdp(XhciController &) noexcept {}
bool poll_event(XhciController &, Trb &out) {
    if (g_events.empty() || g_events.front().at > g_now) return false;
    out = g_events.front().trb;
    g_events.pop_front();
    return true;
}
void dispatch_hid_xfer_event_locked(XhciController &, const Trb &) {}
void free_dma_page(DmaPage &pg) {
    g_pages_freed += pg.md != nullptr;
    pg = {};
}
void free_dma_buffer(DmaBuffer &b) {
    g_buffers_freed += b.md != nullptr;
    b = {};
}
void mem_copy(void *, const void *, size_t) {}
void kpi_IOService_terminate(IOService *, uint32_t) {}
void kpi_OSObject_release(const OSObject *) {}
template <typename... A> void klog(const char *, A...) {}
namespace usb_stor {
void detach_slot(uint8_t, uint8_t) {}
} // namespace usb_stor

void reset_halted_ep_locked(XhciController &hc, uint8_t slot_id, uint8_t dci, uint64_t ring_pa, uint32_t enq,
                            uint8_t pcs) noexcept;

#include "xhci_commands.inc"

uint32_t type_of(const Trb &t) {
    return (t.ctrl >> 10) & 0x3Fu;
}

XhciController g_hc;
uint8_t g_memory[4096];

void reset(const char *name, uint64_t delay) {
    g_case = name;
    g_now = 1000u;
    g_last_done = 0u;
    g_delay = delay;
    g_events.clear();
    g_commands.clear();
    g_pages_freed = g_buffers_freed = 0;
    g_state = {};
    g_hc = {};
    g_hc.cmd_ring.pa = 0x10000u;
    g_hc.dcbaa.nc_va = g_memory;
    g_hc.ep0_ring[3].pa = 0x20000u;
    g_hc.ep0_pcs[3] = 1u;
}

/* Address Device takes 400 ms. The next command must not take its completion. */
void late_completion() {
    reset("late completion", 400000u);
    Trb comp{};
    CHECK(!submit_cmd(g_hc, 0u, 0u, 0u, (11u << 10) | (3u << 24), comp));
    CHECK(comp.ctrl == 0u && comp.status == 0u);
    g_delay = 100u;
    CHECK(submit_cmd(g_hc, 0u, 0u, 0u, 9u << 10, comp));
    CHECK(comp.ctrl >> 24 == g_next_slot);
}

void no_completion() {
    reset("no completion", kNever);
    Trb comp{1u, 2u, 3u, 4u};
    const uint64_t start = g_now;
    CHECK(!submit_cmd(g_hc, 0u, 0u, 0u, 9u << 10, comp));
    CHECK(comp.ctrl == 0u && g_now - start < 260000u);
}

void unplug(const char *name, uint64_t delay, bool freed) {
    reset(name, delay);
    static int page;
    auto *dcbaa = reinterpret_cast<volatile uint64_t *>(g_memory);
    dcbaa[3] = 0x1234u;
    g_hc.slot_live[3] = 1u;
    g_hc.dev_ctx[3].md = g_hc.ep0_ring[3].md = &page;
    g_state.hid[0] = {true, 0u, 3u, {&page, nullptr, 0u}, {&page, nullptr, 0u}, &page, &page};
    auto &b = g_state.bulk[0];
    b.active = true;
    b.slot_id = 3u;
    b.in_ring.md = b.out_ring.md = b.xfer_buf.md = &page;
    teardown_slot_locked(g_hc, 3u);
    CHECK(g_pages_freed == (freed ? 6 : 0) && g_buffers_freed == (freed ? 1 : 0));
    CHECK(dcbaa[3] == (freed ? 0u : 0x1234u));
    /* Either way the driver has let go of it. */
    CHECK(!g_hc.slot_live[3] && !g_hc.dev_ctx[3].md && !g_hc.ep0_ring[3].md);
    CHECK(!b.active && b.probe.cancels == 1 && !b.in_ring.md && !b.xfer_buf.md);
    CHECK(!g_state.hid[0].active && !g_state.hid[0].ep_ring.md);
}

/* A disk that never got ready is given up while it stays plugged in. */
void give_up_bulk(const char *name, uint64_t delay, bool freed) {
    reset(name, delay);
    static int page;
    auto &b = g_state.bulk[0];
    b.slot_id = 3u, b.in_dci = 3u, b.out_dci = 4u;
    b.in_ring.md = b.out_ring.md = b.xfer_buf.md = &page;
    release_bulk_memory(b, stop_bulk_locked(g_hc, b));
    CHECK(g_commands.size() == 2u);
    for (const Trb &t : g_commands)
        CHECK(type_of(t) == usb::kTrbStopEp && t.ctrl >> 24 == 3u);
    CHECK(((g_commands[0].ctrl >> 16) & 0x1Fu) == 3u && ((g_commands[1].ctrl >> 16) & 0x1Fu) == 4u);
    CHECK(g_pages_freed == (freed ? 2 : 0) && g_buffers_freed == (freed ? 1 : 0));
    CHECK(!b.in_ring.md && !b.xfer_buf.md);
}

/* A request that times out is taken back: stop, clear a halt, move past it. */
void control_timeout() {
    reset("control timeout", 100u);
    CHECK(!usb_control_xfer(g_hc, 3u, 0x21u, 10u, 0u, 0u, 0u, nullptr, nullptr));
    CHECK(g_last_ctrl_cc == 0xFFFFu);
    CHECK(g_commands.size() == 3u);
    if (g_commands.size() == 3u) {
        CHECK(type_of(g_commands[0]) == usb::kTrbStopEp && type_of(g_commands[1]) == usb::kTrbResetEp);
        CHECK(type_of(g_commands[2]) == usb::kTrbSetTrDeq);
        const uint64_t next = to_rp1_dma(0x20000u) + 16u * g_hc.ep0_enq[3];
        CHECK(g_commands[2].p0 == static_cast<uint32_t>(next | 1u) && g_commands[2].p1 == next >> 32);
        for (const Trb &t : g_commands)
            CHECK(t.ctrl >> 24 == 3u && ((t.ctrl >> 16) & 0x1Fu) == 1u);
    }
    reset("control timeout, dead controller", kNever);
    CHECK(!usb_control_xfer(g_hc, 3u, 0x21u, 10u, 0u, 0u, 0u, nullptr, nullptr));
    CHECK(g_commands.size() == 1u);
}

} // namespace

int main() {
    late_completion();
    no_completion();
    unplug("unplug", 100u, true);
    unplug("unplug, no answer", kNever, false);
    give_up_bulk("give up a disk", 100u, true);
    give_up_bulk("give up a disk, no answer", kNever, false);
    control_timeout();
    if (g_failures) return 1;
    std::puts("xhci commands: OK");
    return 0;
}
