// SPDX-License-Identifier: MIT
/* Lists the SFP28 ports in the I/O Registry, so macOS offers them in System Settings > Network.
 * configd makes a network service from an IONetworkInterface object, and from no other kind of BSD interface. Each port
 * gets one, below an object for its controller. They only describe the port: sfp_altra.cpp moves the frames.
 * The method is that of drivers/rp1/eth_registry.cpp. */

#include "sfp_list_altra.hpp"

#include "vma2_kpi.hpp"

namespace malum::sfp_altra {

struct ListedPort {
    IOService *controller, *interface;
    void *ifnet;
    const char *prefix;
    uint32_t unit;
};

namespace {

constexpr uint32_t kMaxListed = 2u, kObjectSize = 0x200u;
constexpr uint32_t kTypeEthernet = 6u;                /* IOInterfaceType: IFT_ETHER */
constexpr uint32_t kLinkValid = 1u, kLinkActive = 2u; /* IOLinkStatus */

CustomMetaClass g_controller_meta{}, g_interface_meta{};
uint64_t *g_controller_vptr, *g_interface_vptr;
ListedPort g_ports[kMaxListed];
uint32_t g_count;
bool g_tried;

const ListedPort *port_of(const void *interface) noexcept {
    for (const ListedPort &p : g_ports)
        if (p.interface == interface) return &p;
    return nullptr;
}

OSObject *no_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void keep(void *) noexcept {}
const OSMetaClass *controller_class(const void *) noexcept {
    return g_controller_meta.as_meta();
}
const OSMetaClass *interface_class(const void *) noexcept {
    return g_interface_meta.as_meta();
}
bool no(const void *) noexcept {
    return false;
}
bool yes(const void *) noexcept {
    return true;
}
void *get_controller(const void *self) noexcept {
    const ListedPort *p = port_of(self);
    return p ? p->controller : nullptr;
}
void *get_ifnet(const void *self) noexcept {
    const ListedPort *p = port_of(self);
    return p ? p->ifnet : nullptr;
}
const char *get_prefix(const void *self) noexcept {
    const ListedPort *p = port_of(self);
    return p ? p->prefix : "";
}
uint32_t get_unit(const void *self) noexcept {
    const ListedPort *p = port_of(self);
    return p ? p->unit : 0u;
}

void set_basics(uint64_t *vptr, const OSMetaClass *(*get_class)(const void *)) noexcept {
    set_vslot(vptr, kpi::kSlotDtorD1, keep);
    set_vslot(vptr, kpi::kSlotDtorD0, keep);
    set_vslot(vptr, kpi::kSlotGetMetaClass, get_class);
}

bool make_classes() noexcept {
    if (g_interface_vptr) return true;
    const int e = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    if (e != 0 || *reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOEthernetInterface) == 0u) {
        klog("[MALUM-SFP] no IONetworkingFamily: %#x\n", static_cast<uint32_t>(e));
        return false;
    }
    /* Classes can be registered only once. */
    if (g_tried) return false;
    g_tried = true;
    void *mod =
        kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit"); /* the kext whose place this one took */
    const bool ok =
        g_controller_meta.init("MalumSfpPort", &kpi_gMetaClass_IOService, kObjectSize, no_alloc) &&
        g_interface_meta.init("MalumSfpInterface", &kpi_gMetaClass_IOEthernetInterface, kObjectSize,
                              no_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return false;
    g_controller_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    uint64_t *v = clone_vtable(kpi_vtable_IOEthernetInterface, kpi::kVtableSlotsIOEthernetInterface);
    if (!g_controller_vptr || !v) return false;
    set_basics(g_controller_vptr, controller_class);
    /* IONetworkInterface's versions of IOService's functions use state that only its init() makes, and panic without. */
    static_assert(kpi::kVtableSlotsIOService <= kpi::kSlotEthIsPrimary);
    for (uint32_t i = 0; i < kpi::kVtableSlotsIOService; ++i)
        v[i] = kpi_vtable_IOService[2u + i];
    set_basics(v, interface_class);
    set_vslot(v, kpi::kSlotEthIsPrimary, no); /* en0 is */
    set_vslot(v, kpi::kSlotEthIsRegistered, yes);
    set_vslot(v, kpi::kSlotEthGetController, get_controller);
    set_vslot(v, kpi::kSlotEthGetNamePrefix, get_prefix);
    set_vslot(v, kpi::kSlotEthGetUnitNumber, get_unit);
    set_vslot(v, kpi::kSlotEthGetIfnet, get_ifnet);
    g_interface_vptr = v;
    return true;
}

IOService *make_object(const CustomMetaClass &meta, const uint64_t *vptr, bool interface) noexcept {
    void *mem = kpi_IOMallocData(kObjectSize);
    if (!mem) return nullptr;
    mem_zero(mem, kObjectSize);
    auto *s = static_cast<IOService *>(mem);
    if (interface)
        kpi_IOEthernetInterface_ctor(s, meta.as_meta());
    else
        kpi_IOService_ctor(s, meta.as_meta());
    install_vptr(s, vptr);
    kpi_OSMetaClass_instanceConstructed(meta.as_meta());
    return kpi_IOService_init(s, nullptr) ? s : nullptr;
}

bool publish(IOService *s, IOService *provider) noexcept {
    if (!kpi_IOService_attach(s, provider)) return false;
    if (!kpi_IOService_start(s, provider)) {
        kpi_IOService_detach(s, provider);
        return false;
    }
    kpi_IOService_registerService(s, 0u);
    return true;
}

} // namespace

ListedPort *list_port(void *ifnet, const char *prefix, uint32_t unit, const uint8_t mac[6]) noexcept {
    IOService *resources = kpi_IOService_getResourceService();
    if (g_count == kMaxListed || unit > 8u || !resources || !make_classes()) return nullptr;
    char name[16] = {}, label[] = "SFP28 1"; /* the label: System Settings puts "Ethernet" before it */
    uint32_t n = 0;
    for (; prefix[n] && n < sizeof(name) - 2u; ++n)
        name[n] = prefix[n];
    name[n] = static_cast<char>('0' + unit);
    label[6] = static_cast<char>('1' + unit);

    ListedPort *p = &g_ports[g_count];
    p->ifnet = ifnet;
    p->prefix = prefix;
    p->unit = unit;
    p->controller = make_object(g_controller_meta, g_controller_vptr, false);
    p->interface = make_object(g_interface_meta, g_interface_vptr, true);
    OSData *address = kpi_OSData_withBytes(mac, 6u);
    if (!p->controller || !p->interface || !address) return nullptr;
    ++g_count;
    kpi_IORegistryEntry_setName(p->controller, "sfp28", nullptr);
    kpi_IORegistryEntry_setPropObj(p->controller, "IOMACAddress", reinterpret_cast<OSObject *>(address));
    kpi_OSObject_release(reinterpret_cast<OSObject *>(address));
    list_link(p, false, 0u);
    /* All of it before publish(): configd reads the properties once, and with "BSD Name" there it leaves the name alone. */
    kpi_IORegistryEntry_setName(p->interface, name, nullptr);
    kpi_IORegistryEntry_setPropStr(p->interface, "BSD Name", name);
    kpi_IORegistryEntry_setPropStr(p->interface, "IOInterfaceNamePrefix", prefix);
    kpi_IORegistryEntry_setPropU64(p->interface, "IOInterfaceUnit", unit, 32u);
    kpi_IORegistryEntry_setPropU64(p->interface, "IOInterfaceType", kTypeEthernet, 32u);
    kpi_IORegistryEntry_setPropBool(p->interface, "IOBuiltin", true);
    kpi_IORegistryEntry_setPropStr(p->interface, "IOLocation", label);
    return publish(p->controller, resources) && publish(p->interface, p->controller) ? p : nullptr;
}

void list_link(ListedPort *port, bool up, uint64_t bits_per_second) noexcept {
    kpi_IORegistryEntry_setPropU64(port->controller, "IOLinkStatus", kLinkValid | (up ? kLinkActive : 0u),
                                   32u);
    kpi_IORegistryEntry_setPropU64(port->controller, "IOLinkSpeed", bits_per_second, 64u);
}

} // namespace malum::sfp_altra
