/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "rp1_bus.hpp"
#include "malum_platform.hpp"
#include "rp1_endpoint.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::rp1 {
namespace {
struct State {
    Endpoint endpoint;
    CustomMetaClass pci;
    IOService *service;
};
State *state;

const OSMetaClass *meta(const void *) {
    return state->pci.as_meta();
}
OSObject *noFactory(const OSMetaClass *) {
    return nullptr;
}
void permanent(void *) {}

// This built-in PCI endpoint is managed here. PCI personalities must not
// take ownership of BARs shared by active devices, including the root disk.
bool matches(const void *, OSDictionary *table) {
    const auto *dict = reinterpret_cast<const OSObject *>(table);
    return !dict || (!kpi_OSDictionary_getObject(dict, "IOClass") &&
                     !kpi_OSDictionary_getObject(dict, "CFBundleIdentifier"));
}
bool scored(const void *self, OSDictionary *table, int32_t *) {
    return matches(self, table);
}

void data(IOService *s, const char *key, const void *bytes, unsigned size) {
    auto *value = reinterpret_cast<OSObject *>(kpi_OSData_withBytes(bytes, size));
    if (!value) return;
    kpi_IORegistryEntry_setPropObj(s, key, value);
    kpi_OSObject_release(value);
}

bool publish(const Endpoint &ep) {
    auto *resources = kpi_IOService_getResourceService();
    if (!resources || kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOPCIFamily") ||
        !*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOPCIDevice))
        return false;
    constexpr auto name = "RavynRP1";
    constexpr unsigned bytes = 0x180;
    auto *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!mod) return false;
    const bool ready = state->pci.init(name, &kpi_gMetaClass_IOPCIDevice, bytes, noFactory);
    if (kpi_OSMetaClass_postModLoad(mod) || !ready) return false;
    auto *methods = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    auto *dev = static_cast<IOService *>(kpi_IOMallocData(bytes));
    if (!methods || !dev) return false;
    set_vslot(methods, kpi::kSlotDtorD1, permanent);
    set_vslot(methods, kpi::kSlotDtorD0, permanent);
    set_vslot(methods, kpi::kSlotGetMetaClass, meta);
    set_vslot(methods, kpi::kSlotMatchPropertyTableScore, scored);
    set_vslot(methods, kpi::kSlotMatchPropertyTable, matches);
    mem_zero(dev, bytes);
    kpi_IOService_ctor(dev, state->pci.as_meta());
    install_vptr(dev, methods);
    kpi_OSMetaClass_instanceConstructed(state->pci.as_meta());
    if (!kpi_IOService_init(dev, nullptr)) return false;
    kpi_IORegistryEntry_setName(dev, "RP1@0", nullptr);
    kpi_IORegistryEntry_setPropStr(dev, "IOClass", name);
    kpi_IORegistryEntry_setPropStr(dev, "name", "rp1");
    kpi_IORegistryEntry_setPropStr(dev, "model", "Raspberry Pi RP1");
    // Preserve the reported PCI class, even on silicon classified as Ethernet.
    const uint32_t code = ep.classRevision >> 8;
    data(dev, "class-code", &code, sizeof code);
    // The 26B131 PCI and Ethernet reporters load identifiers as 64-bit OSData.
    auto id = [dev](const char *key, uint64_t value) { data(dev, key, &value, sizeof value); };
    id("vendor-id", ep.id & 0xffff);
    id("device-id", ep.id >> 16);
    id("revision-id", ep.classRevision & 255);
    if (ep.subsystem && ep.subsystem != UINT32_MAX) {
        id("subsystem-vendor-id", ep.subsystem & 0xffff);
        id("subsystem-id", ep.subsystem >> 16);
    }
    kpi_IORegistryEntry_setPropU64(dev, "IOPCIExpressLinkStatus", ep.link, 32);
    data(dev, "AAPL,slot-name", "Built In", sizeof("Built In"));
    const uint8_t builtin = 1;
    data(dev, "built-in", &builtin, 1);
    kpi_IORegistryEntry_setPropBool(dev, "IOBuiltin", true);
    if (!kpi_IOService_attach(dev, resources) || !kpi_IOService_start(dev, resources)) return false;
    state->service = dev;
    kpi_IOService_registerService(dev, 0);
    return true;
}
IOLock *g_config_lock;
Endpoint g_endpoint;
} // namespace

/* From Pectin PR #19 (0fdb947) by Cosmo. */
IOLock *configuration_lock() noexcept {
    IOLock *current = __atomic_load_n(&g_config_lock, __ATOMIC_ACQUIRE);
    if (current) return current;
    IOLock *allocated = kpi_IOLockAlloc();
    if (!allocated) return nullptr;
    if (__atomic_compare_exchange_n(&g_config_lock, &current, allocated, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE))
        return allocated;
    kpi_IOLockFree(allocated);
    return current;
}

// Either AppleUSBXHCIPCI::start or the kext's startup can arrive first. Configure the shared PCIe2
// DMA windows once, before any RP1 client uses them.
Endpoint acquire() noexcept {
    IOLock *lock = configuration_lock();
    if (!lock) return {};
    platform::ScopedIoLock held(lock);
    if (!g_endpoint.base) {
        MmioRegion host;
        if (!host.map(platform::kPcie2RcBase, 0x10000)) return {};
        g_endpoint = discover(host);
        if (g_endpoint.base) platform::configure_bcm2712_inbound_dma(host);
    }
    return g_endpoint;
}

void initialize() noexcept {
    if (state) return;
    const auto ep = acquire();
    if (!ep.base) {
        klog("[RAVYN-RP1] no active RP1 peripheral window on PCIe2\n");
        return;
    }
    state = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    if (!state) return;
    mem_zero(state, sizeof(State));
    state->endpoint = ep;
    if (!publish(ep)) klog("[RAVYN-RP1] PCI service unavailable\n");
}

uint64_t base() noexcept {
    return state ? state->endpoint.base : 0;
}
IOService *provider() noexcept {
    return state ? state->service : nullptr;
}
} // namespace ravyn::rp1
