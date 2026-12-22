/* IORegistry IOEthernetInterface registration for Radxa ROCK 5B (RK3588) RTL8125B en0.
 * Allows macOS configd / IPConfiguration to discover en0 and start DHCP automatically. */

#include "link_state.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::rk3588_rtl8125 {

void *get_ifnet() noexcept;

namespace {

inline constexpr uint32_t kIftEther = 6u;
inline constexpr uint32_t kProvInstanceSize = 0x180u;
inline constexpr uint32_t kEthInstanceSize = 0x200u;

CustomMetaClass g_ctrl_meta{};
CustomMetaClass g_if_meta{};
uint64_t *g_ctrl_vptr = nullptr;
uint64_t *g_if_vptr = nullptr;
void *g_ctrl_instance = nullptr;
void *g_if_instance = nullptr;

const OSMetaClass *ctrl_get_meta(const void *) noexcept { return g_ctrl_meta.as_meta(); }
const OSMetaClass *if_get_meta(const void *) noexcept { return g_if_meta.as_meta(); }
bool if_is_primary(const void *) noexcept { return true; }
bool if_is_registered(const void *) noexcept { return true; }
void *if_get_controller(const void *) noexcept { return g_ctrl_instance; }
const char *if_get_name_prefix(const void *) noexcept { return "en"; }
uint32_t if_get_unit_number(const void *) noexcept { return 0u; }
void *if_get_ifnet(const void *) noexcept { return get_ifnet(); }
OSObject *alloc_null(const OSMetaClass *) noexcept { return nullptr; }
void dtor_noop(void *) noexcept {}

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
    add_mode("2500baseT", 2500000000ULL);
    add_mode("1000baseT", 1000000000ULL);
    kpi_IORegistryEntry_setPropObj(service, "IOMediumDictionary", media);
    kpi_OSObject_release(media);
}

} // namespace

void update_registry_link(bool up, uint32_t speed_mbps) noexcept {
    if (!g_ctrl_instance) return;
    const link::RegistryLinkProps p = link::registry_link_props(up, speed_mbps);
    auto *ctrl = static_cast<IOService *>(g_ctrl_instance);
    kpi_IORegistryEntry_setPropU64(ctrl, "IOLinkStatus", p.status, 32u);
    kpi_IORegistryEntry_setPropU64(ctrl, "IOLinkSpeed", p.speed_bps, 64u);
}

void update_registry_mac(const uint8_t mac[6]) noexcept {
    if (!mac) return;
    if (g_ctrl_instance) (void)set_mac_prop(g_ctrl_instance, mac);
    if (g_if_instance) (void)set_mac_prop(g_if_instance, mac);
}

void register_io_ethernet_registry(const uint8_t mac[6], bool up, uint32_t speed_mbps) noexcept {
    IOService *resources = kpi_IOService_getResourceService();
    if (g_if_instance || !resources) return;
    const int krc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    const bool has_eth =
        (krc == 0) &&
        (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOEthernetInterface) != 0ULL);
    if (!has_eth) {
        klog("[RK3588-ETH] IONetworkingFamily load rc=0x%x (skipping IORegistry stub)\n", krc);
        return;
    }

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok =
        g_ctrl_meta.init("RavynRk3588EtherCtrl", &kpi_gMetaClass_IOService, kProvInstanceSize, alloc_null) &&
        g_if_meta.init("RavynRk3588EthernetInterface", &kpi_gMetaClass_IOEthernetInterface, kEthInstanceSize,
                       alloc_null);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return;

    g_ctrl_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    g_if_vptr = clone_vtable(kpi_vtable_IOEthernetInterface, kpi::kVtableSlotsIOEthernetInterface);
    g_ctrl_instance = kpi_IOMallocData(kProvInstanceSize);
    g_if_instance = kpi_IOMallocData(kEthInstanceSize);
    if (!g_ctrl_vptr || !g_if_vptr || !g_ctrl_instance || !g_if_instance) return;

    mem_zero(g_ctrl_instance, kProvInstanceSize);
    set_vslot(g_ctrl_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_ctrl_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_ctrl_vptr, kpi::kSlotGetMetaClass, ctrl_get_meta);
    auto *ctrl = static_cast<IOService *>(g_ctrl_instance);
    kpi_IOService_ctor(ctrl, g_ctrl_meta.as_meta());
    install_vptr(ctrl, g_ctrl_vptr);
    kpi_OSMetaClass_instanceConstructed(g_ctrl_meta.as_meta());
    if (!kpi_IOService_init(ctrl, nullptr)) return;
    kpi_IORegistryEntry_setName(ctrl, "ethernet", nullptr);
    kpi_IORegistryEntry_setPropStr(ctrl, "IOClass", "RavynRk3588EtherCtrl");
    (void)set_mac_prop(ctrl, mac);
    kpi_IORegistryEntry_setPropBool(ctrl, "IOBuiltin", true);
    set_medium_dict(ctrl);
    update_registry_link(up, speed_mbps);
    if (!kpi_IOService_attach(ctrl, resources)) return;
    kpi_IOService_start(ctrl, resources);
    kpi_IOService_registerService(ctrl, 0u);

    mem_zero(g_if_instance, kEthInstanceSize);
    /* Mirror eth_registry.cpp: inherit IOService methods for the IOService vtable range so
     * serializeProperties/ioreg never dereference uninitialized IONetworkInterface private state. */
    const uint32_t svc_slots = kpi::kVtableSlotsIOService < kpi::kVtableSlotsIOEthernetInterface
                                   ? kpi::kVtableSlotsIOService
                                   : kpi::kVtableSlotsIOEthernetInterface;
    for (uint32_t i = 0u; i < svc_slots; ++i)
        g_if_vptr[i] = kpi_vtable_IOService[2u + i];
    set_vslot(g_if_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_if_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_if_vptr, kpi::kSlotGetMetaClass, if_get_meta);
    set_vslot(g_if_vptr, kpi::kSlotEthIsPrimary, if_is_primary);
    set_vslot(g_if_vptr, kpi::kSlotEthIsRegistered, if_is_registered);
    set_vslot(g_if_vptr, kpi::kSlotEthGetController, if_get_controller);
    set_vslot(g_if_vptr, kpi::kSlotEthGetNamePrefix, if_get_name_prefix);
    set_vslot(g_if_vptr, kpi::kSlotEthGetUnitNumber, if_get_unit_number);
    set_vslot(g_if_vptr, kpi::kSlotEthGetIfnet, if_get_ifnet);
    auto *eth = static_cast<IOService *>(g_if_instance);
    kpi_IOEthernetInterface_ctor(eth, g_if_meta.as_meta());
    install_vptr(eth, g_if_vptr);
    kpi_OSMetaClass_instanceConstructed(g_if_meta.as_meta());
    if (!kpi_IOService_init(eth, nullptr)) return;
    kpi_IORegistryEntry_setName(eth, "en0", nullptr);
    kpi_IORegistryEntry_setPropStr(eth, "IOClass", "RavynRk3588EthernetInterface");
    kpi_IORegistryEntry_setPropStr(eth, "BSD Name", "en0");
    kpi_IORegistryEntry_setPropStr(eth, "IOInterfaceNamePrefix", "en");
    kpi_IORegistryEntry_setPropU64(eth, "IOInterfaceUnit", 0ULL, 32u);
    kpi_IORegistryEntry_setPropU64(eth, "IOInterfaceType", kIftEther, 32u);
    kpi_IORegistryEntry_setPropU64(eth, "IOMaxTransferUnit", 1500ULL, 32u);
    (void)set_mac_prop(eth, mac);
    kpi_IORegistryEntry_setPropBool(eth, "IOBuiltin", true);
    if (!kpi_IOService_attach(eth, ctrl)) return;
    kpi_IOService_start(eth, ctrl);
    kpi_IOService_registerService(eth, 0u);
    klog("[RK3588-ETH] Registered IOEthernetInterface en0 in IORegistry\n");
}

} // namespace ravyn::rk3588_rtl8125
