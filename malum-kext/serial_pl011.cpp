/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "header_controller.hpp"
#include "rp1_bus.hpp"
#include "serial_line.hpp"

namespace ravyn::header {
namespace {
using namespace serial;
constexpr unsigned txStop = 8, rxStop = 16, anyRestart = 0x400;
constexpr unsigned hardwareFlow = kPdRs232SRts | kPdRs232SCts;

struct Port {
    alignas(8) uint8_t base[256]; // IORS232SerialStreamSync, size checked before construction
    MmioRegion io;
    IOSimpleLock *lock;
    Line line;
    Queue tx, rx;
    unsigned vector, flags, flow;
    bool wired, paused, throttled;
    uint8_t xon, xoff, urgent;
    bool controlPending, awaitingTx;

    bool active() const { return (flags & kPdSActive) != 0u; }
    void wake() { kpi_thread_wakeup_prim(this, false, kThreadAwakened); }
    void control() {
        uint32_t value = active() ? 0x301 : 0;
        if (wired && active()) {
            if (flow & kPdRs232SCts) value |= 1u << 15;
            if (flow & kPdRs232SRts)
                value |= 1u << 14;
            else if (flags & kPdRs232SRts)
                value |= 1u << 11;
        }
        io.wr32(0x30, value);
    }
    void program() {
        const auto d = line.divisor();
        io.wr32(0x30, 0);
        io.wr32(0x24, d >> 6);
        io.wr32(0x28, d & 63);
        io.wr32(0x2c, line.format());
        control();
    }
    void receive(uint8_t c) {
        if (flow & txStop) {
            if (c == xoff) {
                paused = true;
                return;
            }
            if (c == xon) {
                paused = false;
                return;
            }
            if (flow & anyRestart) paused = false;
        }
        rx.push(c);
    }
    bool transmitting() const { return (flags & kPdSTxEnable) && !paused && tx.count; }
    void pump(bool txInterrupt = false) {
        if (!active()) return;
        // Bound the hard interrupt even with a continuously active peer.
        if (flags & kPdSRxEnable) {
            for (unsigned i = 0; i < 64 && rx.count < Queue::capacity && !(io.rd32(0x18) & 16); ++i) {
                unsigned sample = io.rd32(0);
                if (sample & 0xf00) io.wr32(4, 0);
                if (sample & 0xf00)
                    rx.push(static_cast<uint16_t>(sample));
                else
                    receive(static_cast<uint8_t>(sample));
            }
        }
        if ((!throttled && (flow & rxStop) && rx.count >= Queue::capacity * 3 / 4) ||
            (throttled && (!(flow & rxStop) || rx.count <= Queue::capacity / 4))) {
            throttled = !throttled;
            urgent = throttled ? xoff : xon;
            controlPending = true;
        }
        // The RP1 PL011 has 32 FIFO entries. Only prime an idle transmitter
        // or service its own threshold interrupt. Refilling from every RX
        // callback starves receive service on a busy PCIe link.
        if (txInterrupt || !awaitingTx) {
            for (unsigned i = 0; i < 16 && (controlPending || transmitting()) && !(io.rd32(0x18) & 32); ++i) {
                io.wr32(0, controlPending ? urgent : tx.pop());
                controlPending = false;
            }
        }
        unsigned mask = wired ? 2 : 0;
        if ((flags & kPdSRxEnable) && rx.count < Queue::capacity)
            mask |= 0x7d0; // receive, timeout and errors
        awaitingTx = transmitting() || controlPending;
        if (awaitingTx) mask |= 32;
        io.wr32(0x38, mask);
    }
    uint32_t state() const {
        auto result = flags | tx.flags() | (rx.flags() >> 7);
        if (active()) {
            auto fr = io.rd32(0x18);
            if (wired && (fr & 1)) result |= kPdRs232SCts;
            if (tx.count || controlPending || (fr & 8)) result |= kPdSTxBusy;
        }
        return result;
    }
    void stop() {
        flags &= kPdSAcquired;
        io.wr32(0x38, 0);
        control();
        io.wr32(0x44, 0x7ff);
        io.wr32(0x2c, 0);
        tx.clear();
        rx.clear();
        throttled = paused = controlPending = awaitingTx = false;
        wake();
    }
};

// All queue changes (including the ISR) hold the same simple lock. Enroll
// the waiter before unlocking so the last receive interrupt cannot be lost.
struct Guard {
    Port &p;
    bool previous;
    explicit Guard(void *self) : p(*static_cast<Port *>(self)) { take(); }
    void take() {
        previous = kpi_ml_set_interrupts_enabled(false);
        kpi_IOSimpleLockLock(p.lock);
    }
    void drop() {
        kpi_IOSimpleLockUnlock(p.lock);
        kpi_ml_set_interrupts_enabled(previous);
    }
    ~Guard() { drop(); }
    bool wait(bool drain = false) {
        uint64_t deadline = 0;
        if (drain) {
            // PL011 interrupts at a FIFO threshold, not when the shifter
            // empties. Only a client waiting for drain needs a timed wake.
            uint64_t delta;
            kpi_clock_get_uptime(&deadline);
            kpi_nanoseconds_to_absolutetime(20000000000ull / p.line.rate + 100000, &delta);
            deadline += delta;
        }
        constexpr int abortSafe = 2, interrupted = 2;
        int result = kpi_assert_wait_deadline(&p, abortSafe, deadline);
        drop();
        if (result == kThreadWaiting) result = kpi_thread_block(nullptr);
        take();
        return result != interrupted;
    }
};

void interrupt(OSObject *, void *arg, IOService *, int) {
    auto &p = *static_cast<Port *>(arg);
    kpi_IOSimpleLockLock(p.lock);
    const auto pending = p.io.rd32(0x40);
    p.io.wr32(0x44, pending);
    p.pump((pending & 32) != 0u);
    board->irq.acknowledge(p.vector);
    p.wake();
    kpi_IOSimpleLockUnlock(p.lock);
}
IOReturn acquire(void *self, bool sleep) {
    Guard g(self);
    auto &p = g.p;
    while (p.flags & kPdSAcquired) {
        if (!sleep) return kIOReturnExclusiveAccess;
        if (!g.wait()) return kIOReturnAborted;
    }
    p.flags = kPdSAcquired;
    p.line = {230400, 16, 1, 2, false};
    p.flow = 0;
    p.xon = 0x11;
    p.xoff = 0x13;
    return kIOReturnSuccess;
}
IOReturn release(void *self) {
    Guard g(self);
    g.p.stop();
    g.p.flags = 0;
    return kIOReturnSuccess;
}
uint32_t get(void *self) {
    Guard g(self);
    return g.p.state();
}
IOReturn set(void *self, unsigned value, unsigned mask) {
    Guard g(self);
    auto &p = g.p;
    if (!(p.flags & kPdSAcquired)) return kIOReturnNotOpen;
    mask &= kPdSTxEvent | kPdSRxEvent | kPdSTxEnable | kPdSRxEnable | (p.wired ? kPdRs232SRts : 0u);
    p.flags = (p.flags & ~mask) | (mask & value);
    if (mask & kPdRs232SRts) p.control();
    p.pump();
    p.wake();
    return kIOReturnSuccess;
}
IOReturn watchState(void *self, unsigned *value, unsigned mask) {
    if (!value || !mask) return kIOReturnBadArgument;
    Guard g(self);
    auto &p = g.p;
    const auto desired = *value;
    for (;;) {
        *value = p.state();
        if (!p.active()) return kIOReturnNotOpen;
        if ((~(*value ^ desired)) & mask) return kIOReturnSuccess;
        const bool drain = (mask & kPdSTxBusy) && !p.tx.count && !p.controlPending && (*value & kPdSTxBusy);
        if (!g.wait(drain)) return kIOReturnAborted;
    }
}

IOReturn execute(void *self, unsigned event, unsigned value) {
    Guard g(self);
    auto &p = g.p;
    if (!(p.flags & kPdSAcquired)) return kIOReturnNotOpen;
    auto next = p.line;
    switch (event) {
    case kPdEActive:
        if (!value) {
            p.stop();
            return kIOReturnSuccess;
        }
        if (!p.active()) {
            p.flags |= kPdSActive;
            p.io.wr32(0x34, 0); // 1/8 FIFO thresholds
            p.program();
        }
        break;
    case kPdETxqFlush:
        p.tx.clear();
        break;
    case kPdERxqFlush:
        p.rx.clear();
        for (unsigned i = 0; i < 64 && !(p.io.rd32(0x18) & 16); ++i)
            (void)p.io.rd32(0);
        break;
    case kPdEDataRate:
        next.rate = value;
        break;
    case kPdEDataSize:
        next.bits = value;
        break;
    case kPdEDataIntegrity:
        next.parity = value;
        break;
    case kPdRs232EStopBits:
        next.stops = value;
        break;
    case kPdRs232ELineBreak:
        next.sendBreak = value != 0u;
        break;
    case kPdEFlowControl:
        if (value & ~(txStop | rxStop | anyRestart | (p.wired ? hardwareFlow : 0)))
            return kIOReturnUnsupported;
        p.flow = value;
        if (!(value & txStop)) p.paused = false;
        p.control();
        break;
    case kPdRs232EXonByte:
        p.xon = static_cast<uint8_t>(value);
        break;
    case kPdRs232EXoffByte:
        p.xoff = static_cast<uint8_t>(value);
        break;
    default:
        return kIOReturnUnsupported;
    }
    if (!next.valid()) return kIOReturnBadArgument;
    if (next.rate != p.line.rate || next.format() != p.line.format()) {
        if ((p.io.rd32(0x18) & 8) && !p.line.sendBreak) return kIOReturnBusy;
        p.line = next;
        p.program();
    }
    p.pump();
    p.wake();
    return kIOReturnSuccess;
}
IOReturn request(void *self, unsigned event, unsigned *v) {
    if (!v) return kIOReturnBadArgument;
    Guard g(self);
    auto &p = g.p;
    switch (event) {
    case kPdEActive:
        *v = p.active();
        break;
    case kPdETxqSize:
    case kPdERxqSize:
        *v = Queue::capacity;
        break;
    case kPdETxqAvailable:
        *v = Queue::capacity - p.tx.count;
        break;
    case kPdERxqAvailable:
        *v = p.rx.count;
        break;
    case kPdEDataRate:
    case kPdERxDataRate:
        *v = p.line.rate;
        break;
    case kPdEDataSize:
    case kPdERxDataSize:
        *v = p.line.bits;
        break;
    case kPdEDataIntegrity:
    case kPdERxDataIntegrity:
        *v = p.line.parity;
        break;
    case kPdRs232EStopBits:
    case kPdRs232ERxStopBits:
        *v = p.line.stops;
        break;
    case kPdEFlowControl:
        *v = p.flow;
        break;
    case kPdRs232EXonByte:
        *v = p.xon;
        break;
    case kPdRs232EXoffByte:
        *v = p.xoff;
        break;
    default:
        return kIOReturnUnsupported;
    }
    return kIOReturnSuccess;
}
IOReturn send(void *self, uint8_t *bytes, unsigned size, unsigned *done, bool sleep) {
    if (!done || (size && !bytes)) return kIOReturnBadArgument;
    Guard g(self);
    auto &p = g.p;
    *done = 0;
    while (*done < size) {
        if (!p.active()) return kIOReturnNotOpen;
        if (p.tx.count == Queue::capacity) {
            if (!sleep) break;
            if (!g.wait()) return kIOReturnAborted;
            continue;
        }
        while (*done < size && p.tx.count < Queue::capacity)
            p.tx.push(bytes[(*done)++]);
        p.pump();
        p.wake();
    }
    return kIOReturnSuccess;
}
IOReturn readBytes(void *self, uint8_t *bytes, unsigned size, unsigned *done, unsigned minimum) {
    if (!done || (size && !bytes) || minimum > size) return kIOReturnBadArgument;
    Guard g(self);
    auto &p = g.p;
    *done = 0;
    for (;;) {
        if (!p.active()) return kIOReturnNotOpen;
        while (*done < size && p.rx.event() == kPdEValidDataByte)
            bytes[(*done)++] = p.rx.pop();
        p.pump();
        if (*done >= minimum || (p.rx.count && p.rx.event() != kPdEValidDataByte)) return kIOReturnSuccess;
        if (!p.rx.count && !g.wait()) return kIOReturnAborted;
    }
}
uint32_t nextEvent(void *self) {
    Guard g(self);
    return g.p.rx.event();
}
IOReturn dequeue(void *self, unsigned *event, unsigned *value, bool sleep) {
    if (!event || !value) return kIOReturnBadArgument;
    Guard g(self);
    auto &rx = g.p.rx;
    while (sleep && !rx.count) {
        if (!g.p.active()) return kIOReturnNotOpen;
        if (!g.wait()) return kIOReturnAborted;
    }
    *event = rx.event();
    *value = 0;
    if (rx.count) {
        if (rx.bytes[rx.first] & 0x800)
            rx.bytes[rx.first] &= static_cast<uint16_t>(~0x800u);
        else
            *value = rx.pop();
        g.p.pump();
    }
    return kIOReturnSuccess;
}
IOReturn enqueue(void *self, unsigned event, unsigned value, bool sleep) {
    if (event == kPdEDelay && sleep) {
        kpi_IOSleep(value / 1000 + (value % 1000 != 0));
        return kIOReturnSuccess;
    }
    return execute(self, event, value);
}

const OSMetaClass *meta(void *) {
    return board->serialClass.as_meta();
}
OSObject *noFactory(const OSMetaClass *) {
    return nullptr;
}
void freePort(void *) {} // permanently attached platform device
bool methods() {
    auto &b = *board;
    auto *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!mod) return false;
    bool ok = b.serialClass.init("RavynRP1Serial", &kpi_gMetaClass_IORS232SerialStreamSync, sizeof(Port),
                                 noFactory);
    kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return false;
    auto *m = clone_vtable(kpi_vtable_IORS232SerialStreamSync, kpi::kVtableSlotsIORS232SerialStreamSync);
    if (!m) return false;
    set_vslot(m, kpi::kSlotGetMetaClass, meta);
    set_vslot(m, kpi::kSlotFree, freePort);
    set_vslot(m, kpi::kSlotSerAttach, kpi_IOService_attach);
    set_vslot(m, kpi::kSlotSerAcquirePort, acquire);
    set_vslot(m, kpi::kSlotSerReleasePort, release);
    set_vslot(m, kpi::kSlotSerSetState, set);
    set_vslot(m, kpi::kSlotSerGetState, get);
    set_vslot(m, kpi::kSlotSerWatchState, watchState);
    set_vslot(m, kpi::kSlotSerNextEvent, nextEvent);
    set_vslot(m, kpi::kSlotSerExecuteEvent, execute);
    set_vslot(m, kpi::kSlotSerRequestEvent, request);
    set_vslot(m, kpi::kSlotSerEnqueueEvent, enqueue);
    set_vslot(m, kpi::kSlotSerDequeueEvent, dequeue);
    set_vslot(m, kpi::kSlotSerEnqueueData, send);
    set_vslot(m, kpi::kSlotSerDequeueData, readBytes);
    b.serialMethods = m;
    return true;
}
bool publish(unsigned i) {
    auto &b = *board;
    auto *p = static_cast<Port *>(kpi_IOMallocData(sizeof(Port)));
    if (!p) return false;
    mem_zero(p, sizeof(Port));
    p->lock = kpi_IOSimpleLockAlloc();
    if (!p->lock || !p->io.map(rp1::base() + uartOffset(i), 0x100) || (p->io.rd32(0x18) & 8) ||
        p->io.rd32(0x38) || p->io.rd32(0x48)) {
        if (p->lock) kpi_IOSimpleLockFree(p->lock);
        kpi_IOFreeData(p, sizeof(Port));
        return false;
    }
    p->wired = (b.config.flow & bit(i)) != 0u;
    p->vector = i + 1;
    auto *svc = reinterpret_cast<IOService *>(p);
    kpi_IORS232SerialStreamSync_ctor(p, b.serialClass.as_meta());
    install_vptr(p, b.serialMethods);
    kpi_OSMetaClass_instanceConstructed(b.serialClass.as_meta());
    if (!kpi_IOService_init(svc, nullptr)) return false;
    char name[] = "uart0";
    name[4] = static_cast<char>(name[4] + i);
    kpi_IORegistryEntry_setName(svc, name, nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOTTYBaseName", "uart");
    kpi_IORegistryEntry_setPropStr(svc, "IOTTYSuffix", name + 4);
    kpi_IORegistryEntry_setPropStr(svc, "compatible", "arm,pl011-axi");
    kpi_IORegistryEntry_setPropU64(svc, "RP1RegisterOffset", uartOffset(i), 32);
    kpi_IORegistryEntry_setPropU64(svc, "GPIOPinMask", uartPins(i, p->wired), 32);
    if (!b.irq.route(p->vector, interrupt, p)) return false;
    p->stop();
    auto pin = txPin(i), alt = i ? 2u : 4u;
    b.bank.mux(pin, alt, RP1NoPull);
    b.bank.mux(pin + 1, alt, RP1PullUp);
    if (p->wired) {
        b.bank.mux(pin + 2, alt, RP1PullUp);
        b.bank.mux(pin + 3, alt, RP1NoPull);
    }
    if (!kpi_IOService_attach(svc, rp1::provider())) return false;
    kpi_IOService_registerService(svc, 0);
    return true;
}
} // namespace

void publishSerial() noexcept {
    auto &b = *board;
    const unsigned enabled = b.config.uarts;
    b.config.uarts = 0;
    const auto size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IORS232SerialStreamSync);
    if (!enabled || !size || size > sizeof(Port::base) || (b.clocks.rd32(0x54) & 0xbe0) != 0x840 ||
        b.clocks.rd32(0x58) != 1 || !methods())
        return;
    for (unsigned i = 0; i < 5; ++i)
        if ((enabled & bit(i)) && publish(i)) b.config.uarts |= static_cast<uint8_t>(bit(i));
}
} // namespace ravyn::header
