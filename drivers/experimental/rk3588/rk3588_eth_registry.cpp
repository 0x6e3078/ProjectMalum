/* SPDX-License-Identifier: MIT */
/* Attaches the RK3588 boards' en0 and registers its IOEthernetInterface in the IORegistry, so that macOS
 * configd / IPConfiguration discover it and start DHCP automatically. */

#include "ethernet_link.hpp"
#include "rk3588_eth.hpp"

namespace malum::rk3588_eth {

namespace {

inline constexpr uint32_t kProvInstanceSize = 0x180u;
inline constexpr uint32_t kEthInstanceSize = 0x200u;

CustomMetaClass g_ctrl_meta{};
CustomMetaClass g_if_meta{};
bool g_attempted = false; /* boot thread only, classes cannot be registered twice */
void *g_ctrl_instance = nullptr;
void *g_if_instance = nullptr;
ifnet_t g_ifp = nullptr;
bool g_registered = false;

bool ready() noexcept {
    return __atomic_load_n(&g_registered, __ATOMIC_ACQUIRE);
}

const OSMetaClass *ctrl_get_meta(const void *) noexcept {
    return g_ctrl_meta.as_meta();
}
const OSMetaClass *if_get_meta(const void *) noexcept {
    return g_if_meta.as_meta();
}
bool if_is_primary(const void *) noexcept {
    return true;
}
bool if_is_registered(const void *) noexcept {
    return true;
}
void *if_get_controller(const void *) noexcept {
    return ready() ? g_ctrl_instance : nullptr;
}
const char *if_get_name_prefix(const void *) noexcept {
    return "en";
}
uint32_t if_get_unit_number(const void *) noexcept {
    return 0u;
}
void *if_get_ifnet(const void *) noexcept {
    return __atomic_load_n(&g_ifp, __ATOMIC_ACQUIRE);
}
OSObject *alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {}
// Each stub has its own method table. Keep both in one allocation until
// OSObject::free balances the metaclass and calls the deleting destructor.
template <uint32_t Size, uint32_t Slots> struct Stub {
    alignas(8) uint8_t object[Size];
    uint64_t table[Slots + 2u];

    static void destroy(void *obj) noexcept { kpi_IOFreeData(obj, sizeof(Stub)); }
};

using Controller = Stub<kProvInstanceSize, kpi::kVtableSlotsIOService>;
using InterfaceStub = Stub<kEthInstanceSize, kpi::kVtableSlotsIOEthernetInterface>;

bool attach_service(IOService *svc, IOService *provider) noexcept {
    if (!kpi_IOService_attach(svc, provider)) return false;
    if (kpi_IOService_start(svc, provider)) return true;
    kpi_IOService_detach(svc, provider);
    return false;
}

bool set_mac_prop(void *service, const uint8_t mac[6]) noexcept {
    OSData *data = kpi_OSData_withBytes(mac, 6u);
    if (!data) return false;
    const bool ok =
        kpi_IORegistryEntry_setPropObj(service, "IOMACAddress", reinterpret_cast<OSObject *>(data));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(data));
    return ok;
}

void set_medium_dict(void *service) noexcept {
    OSObject *media = kpi_OSDictionary_withCapacity(2u);
    if (!media) return;
    auto add_mode = [&](const char *name, uint64_t speed) {
        if (OSObject *m = kpi_OSDictionary_withCapacity(1u)) {
            if (OSObject *spd = kpi_OSNumber_withNumber(speed, 64u)) {
                kpi_OSDictionary_setObject(m, "Speed", spd);
                kpi_OSObject_release(spd);
            }
            kpi_OSDictionary_setObject(media, name, m);
            kpi_OSObject_release(m);
        }
    };
    add_mode("1000baseT", 1000000000ULL);
    kpi_IORegistryEntry_setPropObj(service, "IOMediumDictionary", media);
    kpi_OSObject_release(media);
}

} // namespace

bool attach_en0(const Interface &config, ifnet_t &ifp) noexcept {
    constexpr uint8_t kEthHeader = 14u;
    static constexpr uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    ifnet_init_params init{};
    init.uniqueid = config.id;
    while (config.id[init.uniqueid_len])
        ++init.uniqueid_len;
    init.name = "en";
    init.unit = 0u;
    init.family = kIfnetFamilyEther;
    init.type = kIftEther;
    init.output = config.output;
    init.demux = kpi_ether_demux;
    init.add_proto = kpi_ether_add_proto;
    init.del_proto = kpi_ether_del_proto;
    init.check_multi = kpi_ether_check_multi;
    init.framer = kpi_ether_frameout;
    init.softc = config.softc;
    init.ioctl = config.ioctl;
    init.broadcast_addr = kBroadcast;
    init.broadcast_len = 6u;

    errno_t err = kpi_ifnet_allocate(&init, &ifp);
    if (err != 0 || !ifp) {
        klog("[RK3588-ETH] ifnet_allocate(en0) failed: err=%d\n", err);
        return false;
    }

    kpi_ifnet_set_mtu(ifp, config.mtu);
    kpi_ifnet_set_addrlen(ifp, 6u);
    kpi_ifnet_set_hdrlen(ifp, kEthHeader);
    kpi_ifnet_set_baudrate(ifp, config.baudrate);
    kpi_ifnet_set_flags(ifp, kIffBroadcast | kIffSimplex | kIffMulticast | kIffRunning, 0xFFFFu);
    kpi_ifnet_set_offload(ifp, 0u);

    sockaddr_dl sdl{};
    sdl.sdl_len = sizeof(sockaddr_dl);
    sdl.sdl_family = kAfLink;
    sdl.sdl_type = kIftEther;
    sdl.sdl_alen = 6u;
    mem_copy(sdl.sdl_data, config.mac, 6u);

    err = kpi_ifnet_attach(ifp, &sdl);
    if (err != 0) {
        klog("[RK3588-ETH] ifnet_attach(en0) failed: err=%d\n", err);
        kpi_ifnet_release(ifp);
        ifp = nullptr;
        return false;
    }
    kpi_bpfattach(ifp, kDltEn10mb, kEthHeader);
    return true;
}

static void set_link(IOService *ctrl, bool up, uint32_t speed_mbps) noexcept {
    const link::RegistryLinkProps p = link::registry_link_props(up, speed_mbps);
    kpi_IORegistryEntry_setPropU64(ctrl, "IOLinkStatus", p.status, 32u);
    kpi_IORegistryEntry_setPropU64(ctrl, "IOLinkSpeed", p.speed_bps, 64u);
}

void update_registry_link(bool up, uint32_t speed_mbps) noexcept {
    if (ready()) set_link(static_cast<IOService *>(g_ctrl_instance), up, speed_mbps);
}

void update_registry_mac(const uint8_t mac[6]) noexcept {
    if (!mac || !ready()) return;
    (void)set_mac_prop(g_ctrl_instance, mac);
    (void)set_mac_prop(g_if_instance, mac);
}

bool register_io_ethernet_registry(ifnet_t ifp, const uint8_t mac[6]) noexcept {
    IOService *resources = kpi_IOService_getResourceService();
    if (g_attempted || !resources) return false;
    const int krc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    const bool has_eth =
        (krc == 0) &&
        (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOEthernetInterface) != 0ULL);
    if (!has_eth) {
        klog("[RK3588-ETH] IONetworkingFamily load rc=0x%x (skipping IORegistry stub)\n", krc);
        return false;
    }

    g_attempted = true;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok =
        g_ctrl_meta.init("MalumRk3588EtherCtrl", &kpi_gMetaClass_IOService, kProvInstanceSize, alloc_null) &&
        g_if_meta.init("MalumRk3588EthernetInterface", &kpi_gMetaClass_IOEthernetInterface, kEthInstanceSize,
                       alloc_null);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return false;

    auto *provider = static_cast<Controller *>(kpi_IOMallocData(sizeof(Controller)));
    if (!provider) return false;
    auto *ctrl = reinterpret_cast<IOService *>(provider->object);
    mem_zero(ctrl, kProvInstanceSize);
    mem_copy(provider->table, kpi_vtable_IOService, sizeof(provider->table));
    auto *ctrl_vptr = provider->table + 2;
    set_vslot(ctrl_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(ctrl_vptr, kpi::kSlotDtorD0, Controller::destroy);
    set_vslot(ctrl_vptr, kpi::kSlotGetMetaClass, ctrl_get_meta);
    kpi_IOService_ctor(ctrl, g_ctrl_meta.as_meta());
    install_vptr(ctrl, ctrl_vptr);
    kpi_OSMetaClass_instanceConstructed(g_ctrl_meta.as_meta());
    const auto drop_ctrl = [ctrl]() noexcept {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(ctrl));
        return false;
    };
    if (!kpi_IOService_init(ctrl, nullptr)) return drop_ctrl();
    kpi_IORegistryEntry_setName(ctrl, "ethernet", nullptr);
    kpi_IORegistryEntry_setPropStr(ctrl, "IOClass", "MalumRk3588EtherCtrl");
    (void)set_mac_prop(ctrl, mac);
    kpi_IORegistryEntry_setPropBool(ctrl, "IOBuiltin", true);
    set_medium_dict(ctrl);
    set_link(ctrl, false, 0u);

    auto *stub = static_cast<InterfaceStub *>(kpi_IOMallocData(sizeof(InterfaceStub)));
    if (!stub) return drop_ctrl();
    auto *eth = reinterpret_cast<IOService *>(stub->object);
    mem_copy(stub->table, kpi_vtable_IOEthernetInterface, sizeof(stub->table));
    auto *if_vptr = stub->table + 2;
    mem_zero(eth, kEthInstanceSize);
    /* Mirror eth_registry.cpp: inherit IOService methods for the IOService vtable range so
     * serializeProperties/ioreg never dereference uninitialized IONetworkInterface private state. */
    const uint32_t svc_slots = kpi::kVtableSlotsIOService < kpi::kVtableSlotsIOEthernetInterface
                                   ? kpi::kVtableSlotsIOService
                                   : kpi::kVtableSlotsIOEthernetInterface;
    for (uint32_t i = 0u; i < svc_slots; ++i)
        if_vptr[i] = kpi_vtable_IOService[2u + i];
    set_vslot(if_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(if_vptr, kpi::kSlotDtorD0, InterfaceStub::destroy);
    set_vslot(if_vptr, kpi::kSlotGetMetaClass, if_get_meta);
    set_vslot(if_vptr, kpi::kSlotEthIsPrimary, if_is_primary);
    set_vslot(if_vptr, kpi::kSlotEthIsRegistered, if_is_registered);
    set_vslot(if_vptr, kpi::kSlotEthGetController, if_get_controller);
    set_vslot(if_vptr, kpi::kSlotEthGetNamePrefix, if_get_name_prefix);
    set_vslot(if_vptr, kpi::kSlotEthGetUnitNumber, if_get_unit_number);
    set_vslot(if_vptr, kpi::kSlotEthGetIfnet, if_get_ifnet);
    kpi_IOEthernetInterface_ctor(eth, g_if_meta.as_meta());
    install_vptr(eth, if_vptr);
    kpi_OSMetaClass_instanceConstructed(g_if_meta.as_meta());
    const auto drop_both = [&]() noexcept {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(eth));
        return drop_ctrl();
    };
    if (!kpi_IOService_init(eth, nullptr)) return drop_both();
    kpi_IORegistryEntry_setName(eth, "en0", nullptr);
    kpi_IORegistryEntry_setPropStr(eth, "IOClass", "MalumRk3588EthernetInterface");
    kpi_IORegistryEntry_setPropStr(eth, "BSD Name", "en0");
    kpi_IORegistryEntry_setPropStr(eth, "IOInterfaceNamePrefix", "en");
    kpi_IORegistryEntry_setPropU64(eth, "IOInterfaceUnit", 0ULL, 32u);
    kpi_IORegistryEntry_setPropU64(eth, "IOInterfaceType", kIftEther, 32u);
    kpi_IORegistryEntry_setPropU64(eth, "IOMaxTransferUnit", 1500ULL, 32u);
    (void)set_mac_prop(eth, mac);
    kpi_IORegistryEntry_setPropBool(eth, "IOBuiltin", true);
    /* Programs look for this property to find the machine's own MAC address, isPrimary() isn't enough. */
    kpi_IORegistryEntry_setPropBool(eth, "IOPrimaryInterface", true);
    if (!attach_service(ctrl, resources)) return drop_both();
    if (!attach_service(eth, ctrl)) {
        kpi_IOService_detach(ctrl, resources);
        return drop_both();
    }
    // Boot publishes once. The ifnet callbacks may already be live.
    g_ctrl_instance = ctrl;
    g_if_instance = eth;
    __atomic_store_n(&g_ifp, ifp, __ATOMIC_RELEASE);
    __atomic_store_n(&g_registered, true, __ATOMIC_RELEASE);
    kpi_IOService_registerService(ctrl, 0u);
    kpi_IOService_registerService(eth, 0u);
    klog("[RK3588-ETH] Registered IOEthernetInterface en0 in IORegistry\n");
    return true;
}

} // namespace malum::rk3588_eth
