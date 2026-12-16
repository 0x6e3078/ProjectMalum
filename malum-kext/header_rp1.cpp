/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "header_rp1.hpp"
#include "fdt_console.hpp"
#include "header_controller.hpp"
#include "header_edges.hpp"
#include "header_requests.hpp"
#include "i2c_transaction.hpp"
#include "malum_platform.hpp"
#include "rp1_bus.hpp"
#include "spi_ssi.hpp"

namespace ravyn::header {
Controller *board;

namespace {
struct Connection {
    Interface port;
    bool closed;
};
Connection &connection(void *client) {
    auto *end = static_cast<uint8_t *>(client) + board->clientBytes;
    return *reinterpret_cast<Connection *>(end - sizeof(Connection));
}

inline uint64_t load_le64(const uint8_t *p) noexcept {
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8u; ++i)
        v |= static_cast<uint64_t>(p[i]) << (8u * i);
    return v;
}

// Check whether macOS's own serial console (/arm-io/uart0) is already using RP1 UART0
// (0x1c00030000 - 0x1000000000 = 0x0c00030000). Never steal GPIO 14/15 if so.
bool console_uses_rp1_uart0() noexcept {
    IORegistryEntry *uart = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/arm-io/uart0"));
    if (!uart) return false;
    OSObject *prop = kpi_IORegistryEntry_copyProperty(uart, "reg");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(uart));
    if (!prop) return false;
    bool uses_rp1 = false;
    if (kpi_OSMetaClassBase_metaCast(prop, "OSData")) {
        const auto *data = reinterpret_cast<const OSData *>(prop);
        const auto *obj = reinterpret_cast<const OSObject *>(data);
        const auto *bytes = static_cast<const uint8_t *>(kpi_OSData_getBytesNoCopy(obj));
        if (bytes && kpi_OSData_getLength(obj) >= 8u) {
            const uint64_t off = load_le64(bytes);
            uses_rp1 = (off == 0x0c00030000ULL);
        }
    }
    kpi_OSObject_release(prop);
    return uses_rp1;
}

void free_targets(Target *targets) noexcept {
    while (targets) {
        Target *next = targets->next;
        kpi_IOFreeData(targets, sizeof(Target));
        targets = next;
    }
}

bool discover_from_firmware_fdt(Config &out, bool &header_console) noexcept {
    out = {};
    header_console = console_uses_rp1_uart0();
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/chosen"));
    if (!chosen) return false;
    OSObject *prop = kpi_IORegistryEntry_copyProperty(chosen, "firmware-fdt");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!prop) return false;

    uint64_t pa = 0, size = 0;
    if (kpi_OSMetaClassBase_metaCast(prop, "OSData")) {
        const auto *data = reinterpret_cast<const OSData *>(prop);
        const auto *obj = reinterpret_cast<const OSObject *>(data);
        const auto *bytes = static_cast<const uint8_t *>(kpi_OSData_getBytesNoCopy(obj));
        if (bytes && kpi_OSData_getLength(obj) == 16u) {
            pa = load_le64(bytes);
            size = load_le64(bytes + 8);
        }
    }
    kpi_OSObject_release(prop);
    if (!firmware::range_valid(pa, size)) return false;

    const uint64_t page_base = pa & ~(static_cast<uint64_t>(kHostPageSize) - 1u);
    const uint64_t offset = pa - page_base;
    const uint64_t map_len =
        (offset + size + kHostPageSize - 1u) & ~(static_cast<uint64_t>(kHostPageSize) - 1u);
    const uintptr_t va = kpi_ml_io_map(page_base, map_len);
    if (!va) return false;

    const uint32_t words = static_cast<uint32_t>((size + 3u) / 4u);
    const size_t copy_bytes = static_cast<size_t>(words) * 4u;
    auto *copy = static_cast<uint8_t *>(kpi_IOMallocData(copy_bytes));
    if (!copy) return false;
    const auto *src = reinterpret_cast<const volatile uint32_t *>(va + offset);
    for (uint32_t i = 0; i < words; ++i) {
        const uint32_t w = src[i];
        mem_copy(copy + 4u * i, &w, 4u);
    }
    __asm__ volatile("dmb ld" ::: "memory");

    Target *targets = nullptr;
    const bool walked = walk_targets(copy, static_cast<uint32_t>(size), targets,
                                     [](size_t n) -> void * { return kpi_IOMallocData(n); });
    if (walked) {
        const firmware::Tree tree{copy, static_cast<uint32_t>(size)};
        if (firmware::console::select(tree) == firmware::console::Route::header) header_console = true;
        out = discover(tree, header_console, targets);
    }
    if (!out.valid) free_targets(targets);
    kpi_IOFreeData(copy, copy_bytes);
    return out.valid;
}

IOReturn dispatch(void *client, unsigned op, const RP1Request &r, RP1Reply &out) {
    auto &b = *board;
    auto &c = b.config;
    auto &pins = b.bank;
    auto &claims = b.claims;
    const unsigned n = r.target;
    if (connection(client).closed) return kIOReturnNotOpen;
    out.version = RP1Version;
    if (op == RP1Inventory) {
        switch (connection(client).port) {
        case Interface::gpio:
            out.interrupts = b.irq.enabled & 1;
            out.reserved = claims.reserved;
            out.claimed = claims.used;
            break;
        case Interface::i2c:
            out.i2cHz = c.i2cHz;
            break;
        case Interface::spi:
            out.spiMask = (c.spiHz[0] ? 1u : 0u) | (c.spiHz[1] ? 2u : 0u);
            break;
        }
        return kIOReturnSuccess;
    }
    if (op == RP1I2CTransfer) {
        if (!c.i2cHz) return kIOReturnOffline;
        auto result = i2c::transfer(b.wire, now_usec, c.busClock, c.i2cHz, n, r.bytes, r.writeCount,
                                    out.bytes, r.readCount);
        if (result == i2c::Result::noDevice) return kIOReturnNoDevice;
        if (result != i2c::Result::success) return kIOReturnIOError;
        out.count = r.readCount;
        out.hz = c.i2cHz;
        return kIOReturnSuccess;
    }
    if (op == RP1SPITransfer) {
        if (!c.spiHz[n]) return kIOReturnOffline;
        for (auto *d = c.targets; d; d = d->next)
            if (d->spi && d->address == n && d->mode != r.mode) return kIOReturnBadArgument;
        if (r.hz > c.spiHz[n] || !spi::divisor(c.busClock, r.hz)) return kIOReturnBadArgument;
        auto select = [&pins, n](bool on) { pins.set(8 - n, !on); };
        if (!spi::exchange(b.ssi, now_usec, select, c.busClock, r.hz, r.mode, n, r.bytes, out.bytes,
                           r.writeCount))
            return kIOReturnIOError;
        out.hz = c.busClock / spi::divisor(c.busClock, r.hz);
        out.count = r.readCount;
        return kIOReturnSuccess;
    }
    if (op == RP1Claim)
        return claims.claim(pins, n, client, r.bias, r.direction != 0u, r.level != 0u)
                   ? kIOReturnSuccess
                   : kIOReturnExclusiveAccess;
    if (claims.owner[n] != client) return kIOReturnNotOpen;
    switch (op) {
    case RP1Read:
        out.level = pins.read(n);
        break;
    case RP1Write:
        if (!(claims.outputs & bit(n))) return kIOReturnBadArgument;
        pins.set(n, r.level != 0u);
        break;
    case RP1Release:
        releasePin(n, client);
        break;
    case RP1Watch:
        if (!(b.irq.enabled & 1)) return kIOReturnOffline;
        if (claims.outputs & bit(n)) return kIOReturnBadArgument;
        watch(n, r.level != 0u);
        break;
    default:
        return kIOReturnUnsupported;
    }
    return kIOReturnSuccess;
}

// Register the wait under the same lock as the ISR. Release both locks
// before blocking, then recheck ownership in case the connection closed.
IOReturn collect(void *client, const RP1Request &r, RP1Reply &out) {
    auto &b = *board;
    const auto n = r.target;
    uint64_t deadline, delta;
    kpi_clock_get_uptime(&deadline);
    kpi_nanoseconds_to_absolutetime(uint64_t(r.timeoutMs) * 1000000, &delta);
    deadline += delta;
    bool wait = r.timeoutMs != 0;
    for (;;) {
        int result;
        {
            platform::ScopedIoLock guard(b.lock);
            if (connection(client).closed || b.claims.owner[n] != client) return kIOReturnNotOpen;
            if (!(b.watched & bit(n))) return kIOReturnNotReady;
            EdgeGuard events;
            auto &record = b.events[n];
            if (!wait || record.rising || record.falling) {
                out.version = RP1Version;
                out.rising = record.rising;
                out.falling = record.falling;
                out.edges = (out.rising ? RP1Rising : 0) | (out.falling ? RP1Falling : 0);
                record = {};
                return kIOReturnSuccess;
            }
            result = kpi_assert_wait_deadline(&record, 2, deadline);
        }
        if (result == kThreadWaiting) result = kpi_thread_block(nullptr);
        if (result == kThreadTimedOut)
            wait = false;
        else if (result != kThreadAwakened)
            return kIOReturnAborted;
    }
}

IOReturn invoke(void *client, uint32_t op, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                OSObject *, void *) {
    if (!args || args->scalarInputCount || args->scalarOutputCount || args->asyncWakePort ||
        args->structureInputDescriptor || args->structureOutputDescriptor || !args->structureInput ||
        !args->structureOutput || args->structureInputSize != sizeof(RP1Request) ||
        args->structureOutputSize != sizeof(RP1Reply))
        return kIOReturnBadArgument;
    if (!accepts(connection(client).port, op)) return kIOReturnUnsupported;
    if (op != RP1Inventory && kpi_kauth_getuid() != 0) return kIOReturnNotPrivileged;
    RP1Request request;
    mem_copy(&request, args->structureInput, sizeof(request));
    if (!valid(op, request)) return kIOReturnBadArgument;
    RP1Reply out;
    mem_zero(&out, sizeof(out));
    IOReturn result;
    if (op == RP1Edges)
        result = collect(client, request, out);
    else {
        platform::ScopedIoLock guard(board->lock);
        result = dispatch(client, op, request, out);
    }
    if (!result)
        mem_copy(args->structureOutput, &out, sizeof(out));
    else
        args->structureOutputSize = 0;
    return result;
}

void reclaim(void *client) {
    platform::ScopedIoLock guard(board->lock);
    if (connection(client).closed) return;
    connection(client).closed = true;
    if (connection(client).port == Interface::gpio)
        for (unsigned i = 0; i < pinCount; ++i)
            releasePin(i, client);
}
IOReturn closeClient(void *client) {
    reclaim(client);
    kpi_IOService_terminate(static_cast<IOService *>(client), 0);
    return kIOReturnSuccess;
}
void destroy(void *client) {
    reclaim(client);
    auto base = reinterpret_cast<void (*)(void *)>(kpi_vtable_IOUserClient[2 + kpi::kSlotDtorD1]);
    base(client);
    kpi_IOFreeData(client, board->clientBytes);
}
IOReturn openClient(void *self, task_t task, void *security, uint32_t type, OSDictionary *props,
                    IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    auto &b = *board;
    if (type || !self) return kIOReturnUnsupported;
    auto *provider = static_cast<IOService *>(self);
    Interface port;
    if (provider == b.gpio.node)
        port = Interface::gpio;
    else if (provider == b.i2c.node)
        port = Interface::i2c;
    else if (provider == b.spi.node)
        port = Interface::spi;
    else
        return kIOReturnUnsupported;
    auto *client = static_cast<IOService *>(kpi_IOMallocData(b.clientBytes));
    if (!client) return kIOReturnNoMemory;
    mem_zero(client, b.clientBytes);
    kpi_IOUserClient_ctor(client, b.clientClass.as_meta());
    connection(client).port = port;
    install_vptr(client, b.clientMethods);
    kpi_OSMetaClass_instanceConstructed(b.clientClass.as_meta());
    if (kpi_IOUserClient_initWithTask4(client, task, security, type, props) &&
        kpi_IOService_attach(client, provider)) {
        if (kpi_IOService_start(client, provider)) {
            *handler = reinterpret_cast<IOUserClient *>(client);
            return kIOReturnSuccess;
        }
        kpi_IOService_detach(client, provider);
    }
    kpi_OSObject_release(reinterpret_cast<OSObject *>(client));
    return kIOReturnError;
}
IOReturn basic(void *self, task_t task, void *security, uint32_t type, IOUserClient **handler) {
    return openClient(self, task, security, type, nullptr, handler);
}
OSObject *noFactory(const OSMetaClass *) {
    return nullptr;
}
const OSMetaClass *meta(void *self) {
    auto &b = *board;
    if (self == b.gpio.node) return b.gpio.type.as_meta();
    if (self == b.i2c.node) return b.i2c.type.as_meta();
    return b.spi.type.as_meta();
}
const OSMetaClass *clientMeta(void *) {
    return board->clientClass.as_meta();
}

bool prepareClients(Controller &b) {
    const auto base = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOUserClient);
    if (!base || base > 8192) return false;
    b.clientBytes = base + 16;
    static_assert(sizeof(Connection) <= 16);
    auto *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!mod) return false;
    const bool ready =
        b.clientClass.init("RavynRP1IOClient", &kpi_gMetaClass_IOUserClient, b.clientBytes, noFactory);
    if (kpi_OSMetaClass_postModLoad(mod) || !ready) return false;
    b.clientMethods = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient);
    if (!b.clientMethods) return false;
    set_vslot(b.clientMethods, kpi::kSlotDtorD0, destroy);
    set_vslot(b.clientMethods, kpi::kSlotGetMetaClass, clientMeta);
    set_vslot(b.clientMethods, kpi::kSlotUCClientClose, closeClient);
    set_vslot(b.clientMethods, kpi::kSlotUCExternalMethod, invoke);
    return true;
}

IOService *create(Service &s, const char *type, const char *name, const char *compatible, unsigned offset,
                  unsigned pins) {
    auto *parent = rp1::provider();
    const auto bytes = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOService);
    if (!parent || !bytes || bytes > 8192) return nullptr;
    auto *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!mod) return nullptr;
    const bool ready = s.type.init(type, &kpi_gMetaClass_IOService, bytes, noFactory);
    if (kpi_OSMetaClass_postModLoad(mod) || !ready) return nullptr;
    auto *methods = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    if (!methods) return nullptr;
    set_vslot(methods, kpi::kSlotGetMetaClass, meta);
    set_vslot(methods, kpi::kSlotNewUserClient5, openClient);
    set_vslot(methods, kpi::kSlotNewUserClient4, basic);
    s.node = static_cast<IOService *>(kpi_IOMallocData(bytes));
    auto *svc = s.node;
    if (!svc) return nullptr;
    mem_zero(svc, bytes);
    kpi_IOService_ctor(svc, s.type.as_meta());
    install_vptr(svc, methods);
    kpi_OSMetaClass_instanceConstructed(s.type.as_meta());
    if (!kpi_IOService_init(svc, nullptr)) return s.node = nullptr;
    kpi_IORegistryEntry_setName(svc, name, nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", type);
    kpi_IORegistryEntry_setPropStr(svc, "IOUserClientClass", "RavynRP1IOClient");
    kpi_IORegistryEntry_setPropStr(svc, "compatible", compatible);
    kpi_IORegistryEntry_setPropU64(svc, "RP1RegisterOffset", offset, 32);
    kpi_IORegistryEntry_setPropU64(svc, "GPIOPinMask", pins, 32);
    if (!kpi_IOService_attach(svc, parent)) return s.node = nullptr;
    if (!kpi_IOService_start(svc, parent)) {
        kpi_IOService_detach(svc, parent);
        return s.node = nullptr;
    }
    return svc;
}

const OSMetaClass *peripheralMeta(void *) {
    return board->peripheralClass.as_meta();
}

// Only the firmware can identify a target on these buses. Publish matching
// properties without sending any traffic, even to an address that would ACK.
void publishTargets(Controller &b) {
    if (!b.config.targets) return;
    const auto bytes = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOService);
    if (!bytes || bytes > 8192) return;
    auto *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!mod) return;
    constexpr auto type = "RavynRP1Peripheral";
    const bool ready = b.peripheralClass.init(type, &kpi_gMetaClass_IOService, bytes, noFactory);
    if (kpi_OSMetaClass_postModLoad(mod) || !ready) return;
    auto *methods = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    if (!methods) return;
    set_vslot(methods, kpi::kSlotGetMetaClass, peripheralMeta);
    for (auto *d = b.config.targets; d; d = d->next) {
        auto *parent = d->spi ? b.spi.node : b.i2c.node;
        if (!parent || !d->compatible[0] || (d->spi && !b.config.spiHz[d->address])) continue;
        auto *svc = static_cast<IOService *>(kpi_IOMallocData(bytes));
        if (!svc) return;
        mem_zero(svc, bytes);
        kpi_IOService_ctor(svc, b.peripheralClass.as_meta());
        install_vptr(svc, methods);
        kpi_OSMetaClass_instanceConstructed(b.peripheralClass.as_meta());
        if (!kpi_IOService_init(svc, nullptr)) continue;
        kpi_IORegistryEntry_setName(svc, d->compatible, nullptr);
        kpi_IORegistryEntry_setPropStr(svc, "IOClass", type);
        kpi_IORegistryEntry_setPropStr(svc, "compatible", d->compatible);
        kpi_IORegistryEntry_setPropU64(svc, d->spi ? "ChipSelect" : "I2CAddress", d->address, 32);
        if (d->spi) {
            kpi_IORegistryEntry_setPropU64(svc, "MaxClockFrequency", d->hz, 32);
            kpi_IORegistryEntry_setPropU64(svc, "SPIMode", d->mode, 32);
        }
        if (!kpi_IOService_attach(svc, parent)) continue;
        if (kpi_IOService_start(svc, parent))
            kpi_IOService_registerService(svc, 0);
        else
            kpi_IOService_detach(svc, parent);
    }
}

bool publishControllers(Controller &b) {
    const auto &c = b.config;
    if (!prepareClients(b)) return false;
    bool any = false;
    if (auto *s = create(b.gpio, RP1_GPIO_SERVICE, "gpio", "raspberrypi,rp1-gpio", 0xd0000,
                         ((1u << pinCount) - 1) & ~c.reserved)) {
        kpi_IORegistryEntry_setPropU64(s, "ReservedGPIO", c.reserved, 32);
        kpi_IORegistryEntry_setPropU64(s, "ConflictGPIO", c.conflict, 32);
        kpi_IORegistryEntry_setPropBool(s, "EdgeInterrupts", (b.irq.enabled & 1) != 0u);
        kpi_IOService_registerService(s, 0);
        any = true;
    }
    if (c.i2cHz) {
        if (auto *s = create(b.i2c, RP1_I2C_SERVICE, "i2c1", "snps,designware-i2c", 0x74000, i2cPins)) {
            kpi_IORegistryEntry_setPropU64(s, "ClockFrequency", c.i2cHz, 32);
            kpi_IOService_registerService(s, 0);
            any = true;
        }
    }
    if (c.spiHz[0] || c.spiHz[1]) {
        if (auto *s = create(b.spi, RP1_SPI_SERVICE, "spi0", "snps,dw-apb-ssi", 0x50000, spiPins)) {
            kpi_IORegistryEntry_setPropU64(s, "ChipSelectMask",
                                           (c.spiHz[0] ? 1u : 0u) | (c.spiHz[1] ? 2u : 0u), 32);
            kpi_IOService_registerService(s, 0);
            any = true;
        }
    }
    return any;
}
} // namespace

bool start() noexcept {
    int enable_header = 0;
    if (!kpi_PE_parse_boot_argn("malum_header", &enable_header, sizeof(enable_header)) || enable_header != 1)
        return false;
    if (board) return true;

    Config plan{};
    bool header_console = false;
    if (!discover_from_firmware_fdt(plan, header_console)) {
        klog("[RAVYN-HEADER] firmware FDT unavailable or RP1 GPIO node invalid\n");
        return false;
    }
    rp1::initialize();
    const auto base = rp1::base();
    if (!base || !rp1::provider()) {
        free_targets(plan.targets);
        klog("[RAVYN-HEADER] RP1 PCIe2 endpoint/provider unavailable\n");
        return false;
    }
    board = static_cast<Controller *>(kpi_IOMallocData(sizeof(Controller)));
    if (!board) {
        free_targets(plan.targets);
        return false;
    }
    auto &b = *board;
    mem_zero(&b, sizeof(b));
    auto &pins = b.bank;
    b.lock = kpi_IOLockAlloc();
    if (!b.lock || !pins.control.map(base + 0xd0000, 0x4000) || !pins.rio.map(base + 0xe0000, 0x4000) ||
        !pins.pads.map(base + 0xf0000, 0x80) || !b.clocks.map(base + 0x18000, 0x100) ||
        pins.control.rd32(4) == UINT32_MAX) {
        free_targets(plan.targets);
        klog("[RAVYN-HEADER] failed to map RP1 GPIO/clock registers\n");
        return false;
    }
    auto &c = b.config;
    c = plan;
    // A firmware owner may already be driving a pad independently of
    // pinctrl. Never take it away, even if a controller node requests it.
    for (unsigned i = 0; i < pinCount; ++i) {
        if (pins.available(i)) continue;
        if (i < 2 && !(c.uarts & bit(1))) continue;
        if ((uartPins(0, false) & bit(i)) && header_console) continue;
        c.reserve(bit(i));
    }
    c.resolve();
    b.claims.reserved = c.reserved;
    if (c.i2cHz) {
        if (!b.wire.map(base + 0x74000, 0x1000) || b.wire.rd32(0xfc) != 0x44570140u)
            c.i2cHz = 0;
        else
            for (unsigned i = 2; i <= 3; ++i)
                pins.mux(i, 3, RP1PullUp);
    }
    if (c.spiHz[0] || c.spiHz[1]) {
        if (!b.ssi.map(base + 0x50000, 0x130) || b.ssi.rd32(8) != 0)
            c.spiHz[0] = c.spiHz[1] = 0;
        else {
            for (unsigned i = 0; i < 2; ++i)
                if (c.spiHz[i]) pins.mux(8 - i, 5, RP1PullUp, true, true);
            for (unsigned i = 9; i <= 11; ++i)
                pins.mux(i, 0, RP1NoPull, false, false, true);
        }
    }
    b.edgeLock = kpi_IOSimpleLockAlloc();
    if (c.interruptMap && b.edgeLock && !pins.control.rd32(0x11c) && !pins.control.rd32(0x120) &&
        b.irq.prepare(base)) {
        b.irq.route(0, gpioInterrupt, nullptr);
        publishSerial();
    } else {
        c.uarts = 0;
    }
    const bool ok = publishControllers(b);
    publishTargets(b);
    klog("[RAVYN-HEADER] ready: reserved=0x%x irq=%u uarts=0x%x i2c=%u spi0=%u spi1=%u\n", c.reserved,
         b.irq.enabled & 1u, c.uarts, c.i2cHz, c.spiHz[0], c.spiHz[1]);
    return ok;
}
} // namespace ravyn::header
