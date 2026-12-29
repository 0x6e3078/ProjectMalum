/* Host test for drivers/rp1/header_edges.hpp. */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "header_edges.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

struct TraceEvent {
    enum Kind { IrqOff, IrqOn, Lock, Unlock, Wakeup, Ack } kind;
    void *ptr;
    unsigned arg;
};

std::vector<TraceEvent> g_trace;
bool g_irqs_enabled = true;
int g_lock_depth = 0;
uint8_t g_mock_ctrl[0x4000];
uint8_t g_mock_pads[0x1000];
uint8_t g_mock_rio[0x4000];

uint32_t &reg32(uint8_t *base, uint32_t off) {
    return *reinterpret_cast<uint32_t *>(base + off);
}

void reset_hw() {
    g_trace.clear();
    g_irqs_enabled = true;
    g_lock_depth = 0;
    std::memset(g_mock_ctrl, 0, sizeof(g_mock_ctrl));
    std::memset(g_mock_pads, 0, sizeof(g_mock_pads));
    std::memset(g_mock_rio, 0, sizeof(g_mock_rio));
}

} // namespace

namespace malum::header {
Controller *board = nullptr;
} // namespace malum::header

namespace malum::rp1::msi {
void acknowledge(unsigned line) noexcept {
    g_trace.push_back({TraceEvent::Ack, nullptr, line});
}
} // namespace malum::rp1::msi

extern "C" uintptr_t kpi_ml_io_map(uint64_t phys, uint64_t) {
    if (phys == 0x10000ULL) return reinterpret_cast<uintptr_t>(g_mock_ctrl);
    if (phys == 0x20000ULL) return reinterpret_cast<uintptr_t>(g_mock_pads);
    if (phys == 0x30000ULL) return reinterpret_cast<uintptr_t>(g_mock_rio);
    return 0;
}

extern "C" bool kpi_ml_set_interrupts_enabled(bool enable) {
    const bool prev = g_irqs_enabled;
    g_irqs_enabled = enable;
    g_trace.push_back({enable ? TraceEvent::IrqOn : TraceEvent::IrqOff, nullptr, prev ? 1u : 0u});
    return prev;
}

extern "C" void kpi_IOSimpleLockLock(malum::IOSimpleLock *) {
    ++g_lock_depth;
    g_trace.push_back({TraceEvent::Lock, nullptr, static_cast<unsigned>(g_lock_depth)});
}

extern "C" void kpi_IOSimpleLockUnlock(malum::IOSimpleLock *) {
    --g_lock_depth;
    g_trace.push_back({TraceEvent::Unlock, nullptr, static_cast<unsigned>(g_lock_depth)});
}

extern "C" int kpi_thread_wakeup_prim(void *event, bool one_thread, int result) {
    (void)one_thread;
    g_trace.push_back({TraceEvent::Wakeup, event, static_cast<unsigned>(result)});
    return 0;
}

namespace {

void test_header_edges() {
    using namespace malum::header;
    reset_hw();

    Controller ctrl{};
    CHECK(ctrl.bank.control.map(0x10000ULL, sizeof(g_mock_ctrl)));
    CHECK(ctrl.bank.pads.map(0x20000ULL, sizeof(g_mock_pads)));
    CHECK(ctrl.bank.rio.map(0x30000ULL, sizeof(g_mock_rio)));
    board = &ctrl;

    // 1. EdgeGuard RAII ordering (nested from irqs enabled and disabled)
    {
        g_trace.clear();
        g_irqs_enabled = true;
        {
            EdgeGuard g1;
            CHECK(!g_irqs_enabled && g_lock_depth == 1);
            {
                EdgeGuard g2;
                CHECK(!g_irqs_enabled && g_lock_depth == 2);
            }
            CHECK(!g_irqs_enabled && g_lock_depth == 1);
        }
        CHECK(g_irqs_enabled && g_lock_depth == 0);
        CHECK(g_trace.size() == 8u);
        CHECK(g_trace[0].kind == TraceEvent::IrqOff);
        CHECK(g_trace[1].kind == TraceEvent::Lock);
        CHECK(g_trace[2].kind == TraceEvent::IrqOff);
        CHECK(g_trace[3].kind == TraceEvent::Lock);
        CHECK(g_trace[4].kind == TraceEvent::Unlock);
        CHECK(g_trace[5].kind == TraceEvent::IrqOff); // inner restores prev=false
        CHECK(g_trace[6].kind == TraceEvent::Unlock);
        CHECK(g_trace[7].kind == TraceEvent::IrqOn);
    }
    // Verify inner restore actually passed prev=false (IrqOff)
    g_trace.clear();
    g_irqs_enabled = false;
    {
        EdgeGuard g;
        CHECK(!g_irqs_enabled && g_lock_depth == 1);
    }
    CHECK(!g_irqs_enabled && g_lock_depth == 0);
    CHECK(g_trace.size() == 4u && g_trace[3].kind == TraceEvent::IrqOff);

    // 2. watch(n, true) & watch(n, false)
    reset_hw();
    ctrl.watched = 0;
    ctrl.events[5] = {7u, 9u};
    reg32(g_mock_ctrl, ctrl.bank.ctrl(5)) = 0x0000005u; // funcsel = 5
    watch(5, true);
    CHECK((ctrl.watched & bit(5)) != 0u);
    CHECK(ctrl.events[5].rising == 0u && ctrl.events[5].falling == 0u);
    CHECK(reg32(g_mock_ctrl, ctrl.bank.ctrl(5)) == (0x5u | (1u << 28) | (3u << 20)));
    CHECK(reg32(g_mock_ctrl, 0x211c) == bit(5));
    CHECK(g_lock_depth == 0 && g_irqs_enabled);
    bool saw_wake = false;
    for (const auto &ev : g_trace)
        if (ev.kind == TraceEvent::Wakeup) saw_wake = true;
    CHECK(!saw_wake);

    g_trace.clear();
    ctrl.events[5] = {3u, 4u};
    watch(5, false);
    CHECK((ctrl.watched & bit(5)) == 0u);
    CHECK(ctrl.events[5].rising == 0u && ctrl.events[5].falling == 0u);
    CHECK(reg32(g_mock_ctrl, 0x311c) == bit(5));
    CHECK(reg32(g_mock_ctrl, ctrl.bank.ctrl(5)) == (0x5u | (1u << 28)));
    CHECK(g_lock_depth == 0 && g_irqs_enabled);
    saw_wake = false;
    for (const auto &ev : g_trace)
        if (ev.kind == TraceEvent::Wakeup && ev.ptr == &ctrl.events[5] &&
            ev.arg == static_cast<unsigned>(malum::kThreadAwakened))
            saw_wake = true;
    CHECK(saw_wake);

    // 3. gpioInterrupt: unwatched ignored, multiple watched drained, 0-edge no wakeup, saturation
    reset_hw();
    ctrl.watched = bit(2) | bit(4) | bit(6);
    ctrl.events[2] = {UINT32_MAX, 1u};
    ctrl.events[4] = {2u, 3u};
    ctrl.events[6] = {0u, 0u};
    // Pending includes unwatched bit(1) plus watched bit(2), bit(4), bit(6)
    reg32(g_mock_ctrl, 0x124) = bit(1) | bit(2) | bit(4) | bit(6);
    // Pin 1 (unwatched): rising+falling set — must NOT be cleared or counted
    reg32(g_mock_ctrl, 8 * 1) = (3u << 20);
    // Pin 2: rising+falling; rising already UINT32_MAX -> saturates
    reg32(g_mock_ctrl, 8 * 2) = (3u << 20);
    // Pin 4: falling only (RP1Falling == 1 -> bit 20)
    reg32(g_mock_ctrl, 8 * 4) = (RP1Falling << 20);
    // Pin 6: no edge bits -> clears, does NOT wake
    reg32(g_mock_ctrl, 8 * 6) = 0u;

    gpioInterrupt(nullptr, nullptr, nullptr, 0);
    CHECK(g_lock_depth == 0);
    CHECK(ctrl.events[1].rising == 0u && ctrl.events[1].falling == 0u);
    CHECK((reg32(g_mock_ctrl, ctrl.bank.ctrl(1)) & (1u << 28)) == 0u);
    CHECK(ctrl.events[2].rising == UINT32_MAX && ctrl.events[2].falling == 2u);
    CHECK((reg32(g_mock_ctrl, ctrl.bank.ctrl(2)) & (1u << 28)) != 0u);
    CHECK(ctrl.events[4].rising == 2u && ctrl.events[4].falling == 4u);
    CHECK((reg32(g_mock_ctrl, ctrl.bank.ctrl(4)) & (1u << 28)) != 0u);
    CHECK(ctrl.events[6].rising == 0u && ctrl.events[6].falling == 0u);
    CHECK((reg32(g_mock_ctrl, ctrl.bank.ctrl(6)) & (1u << 28)) != 0u);

    int wakes_2 = 0, wakes_4 = 0, wakes_6 = 0, acks = 0;
    for (const auto &ev : g_trace) {
        if (ev.kind == TraceEvent::Wakeup) {
            if (ev.ptr == &ctrl.events[2]) ++wakes_2;
            if (ev.ptr == &ctrl.events[4]) ++wakes_4;
            if (ev.ptr == &ctrl.events[6]) ++wakes_6;
        } else if (ev.kind == TraceEvent::Ack && ev.arg == 0u) {
            ++acks;
        }
    }
    CHECK(wakes_2 == 1 && wakes_4 == 1 && wakes_6 == 0 && acks == 1);
    CHECK(g_trace.front().kind == TraceEvent::Lock);
    CHECK(g_trace.back().kind == TraceEvent::Unlock);

    // 4. releasePin: wrong owner ignored, unwatched releases cleanly, watched unwatches then releases
    reset_hw();
    int c1 = 1, c2 = 2;
    ctrl.claims = {};
    reg32(g_mock_ctrl, ctrl.bank.ctrl(3)) = 31u;
    reg32(g_mock_ctrl, ctrl.bank.ctrl(7)) = 31u;
    CHECK(ctrl.claims.claim(ctrl.bank, 3, &c1, 0, false, false));
    CHECK(ctrl.claims.claim(ctrl.bank, 7, &c1, 0, false, false));
    watch(7, true);
    CHECK((ctrl.watched & bit(7)) != 0u);

    // Wrong client -> no-op
    g_trace.clear();
    releasePin(7, &c2);
    CHECK(ctrl.claims.owner[7] == &c1 && (ctrl.watched & bit(7)) != 0u);
    CHECK(g_trace.empty());

    // Owner, unwatched pin 3 -> releases without watch(3, false)
    g_trace.clear();
    releasePin(3, &c1);
    CHECK(ctrl.claims.owner[3] == nullptr && (ctrl.claims.used & bit(3)) == 0u);
    CHECK(g_trace.empty());

    // Owner, watched pin 7 -> unwatches then releases
    g_trace.clear();
    releasePin(7, &c1);
    CHECK((ctrl.watched & bit(7)) == 0u);
    CHECK(ctrl.claims.owner[7] == nullptr && (ctrl.claims.used & bit(7)) == 0u);
    CHECK(reg32(g_mock_ctrl, 0x311c) == bit(7));

    board = nullptr;
}

} // namespace

int main() {
    test_header_edges();
    return g_failures ? 1 : 0;
}
