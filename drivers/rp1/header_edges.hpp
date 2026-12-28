#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "header_controller.hpp"

namespace malum::header {
// The interrupt handler cannot take an IOLock. Hold this lock only for
// bank event state and the GPIO interrupt registers, never for a bus call.
struct EdgeGuard {
    bool previous;
    EdgeGuard() : previous(kpi_ml_set_interrupts_enabled(false)) { kpi_IOSimpleLockLock(board->edgeLock); }
    ~EdgeGuard() {
        kpi_IOSimpleLockUnlock(board->edgeLock);
        kpi_ml_set_interrupts_enabled(previous);
    }
};
inline void gpioInterrupt(OSObject *, void *, IOService *, int) {
    auto &b = *board;
    kpi_IOSimpleLockLock(b.edgeLock);
    auto pending = b.bank.control.rd32(0x124) & b.watched;
    while (pending) {
        const unsigned n = static_cast<unsigned>(__builtin_ctz(pending));
        pending &= pending - 1;
        auto &record = b.events[n];
        auto edges = b.bank.edges(n);
        b.bank.clear(n);
        if ((edges & RP1Rising) && record.rising != UINT32_MAX) ++record.rising;
        if ((edges & RP1Falling) && record.falling != UINT32_MAX) ++record.falling;
        if (edges) kpi_thread_wakeup_prim(&record, false, kThreadAwakened);
    }
    b.irq.acknowledge(0);
    kpi_IOSimpleLockUnlock(b.edgeLock);
}
inline void watch(unsigned n, bool enable) {
    auto &b = *board;
    EdgeGuard guard;
    auto &io = b.bank.control;
    auto ctrl = b.bank.ctrl(n);
    auto flags = io.rd32(ctrl) & ~(3u << 20);
    if (!enable) {
        io.wr32(0x311c, bit(n));
        b.watched &= ~bit(n);
        kpi_thread_wakeup_prim(&b.events[n], false, kThreadAwakened);
    }
    b.events[n] = {};
    io.wr32(ctrl, flags | (1u << 28) | (enable ? 3u << 20 : 0));
    if (enable) {
        b.watched |= bit(n);
        io.wr32(0x211c, bit(n));
    }
}
inline void releasePin(unsigned n, void *client) {
    auto &b = *board;
    if (b.claims.owner[n] != client) return;
    if (b.watched & bit(n)) watch(n, false);
    b.claims.release(b.bank, n, client);
}
} // namespace malum::header
