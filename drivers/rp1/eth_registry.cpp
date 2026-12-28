// Preserve Malum's IOTimeSyncClockManager registration independently of HDMI.
#include "eth_rp1_macb.hpp"
#include "link_state.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace malum::eth {
namespace {
inline constexpr uint32_t kProvInstanceSize = 0x180u;
inline constexpr uint32_t kEthInstanceSize = 0x200u;
/* Minimal IOEthernetInterface stub for IOTimeSyncClockManager */
CustomMetaClass g_eth_ctrl_meta{};
CustomMetaClass g_eth_if_meta{};
uint64_t *g_eth_ctrl_vptr = nullptr;
uint64_t *g_eth_if_vptr = nullptr;
void *g_eth_ctrl_instance = nullptr;
void *g_eth_if_instance = nullptr;
const OSMetaClass *eth_ctrl_getMetaClass(const void *) noexcept {
    return g_eth_ctrl_meta.as_meta();
}
const OSMetaClass *eth_if_getMetaClass(const void *) noexcept {
    return g_eth_if_meta.as_meta();
}
bool eth_if_isPrimary(const void *) noexcept {
    return true;
}
bool eth_if_isRegistered(const void *) noexcept {
    return true;
}
void *eth_if_getController(const void *) noexcept {
    return g_eth_ctrl_instance;
}
const char *eth_if_getNamePrefix(const void *) noexcept {
    return "en";
}
uint32_t eth_if_getUnitNumber(const void *) noexcept {
    return 0u;
}
void *eth_if_getIfnet(const void *) noexcept {
    return malum::eth::get_ifnet();
}
OSObject *alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {}

bool set_mac_property(void *service, const uint8_t mac[6]) noexcept {
    OSData *data = kpi_OSData_withBytes(mac, 6u);
    if (!data) return false;
    const bool ok =
        kpi_IORegistryEntry_setPropObj(service, "IOMACAddress", reinterpret_cast<OSObject *>(data));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(data));
    return ok;
}

/* IOMediumDictionary {"1000baseT": {"Speed": 1e9}} so System Information has a medium to show
 * for the stub controller. */
void set_medium_dict(void *service) noexcept {
    OSObject *media = kpi_OSDictionary_withCapacity(1u);
    if (!media) return;
    if (OSObject *m1000 = kpi_OSDictionary_withCapacity(1u)) {
        if (OSObject *speed = kpi_OSNumber_withNumber(1000000000ULL, 64u)) {
            kpi_OSDictionary_setObject(m1000, "Speed", speed);
            kpi_OSObject_release(speed);
        }
        kpi_OSDictionary_setObject(media, "1000baseT", m1000);
        kpi_OSObject_release(m1000);
    }
    kpi_IORegistryEntry_setPropObj(service, "IOMediumDictionary", media);
    kpi_OSObject_release(media);
}

} // namespace

void register_timesync_ethernet_stub() noexcept {
    IOService *resources = kpi_IOService_getResourceService();
    if (g_eth_if_instance || !resources) return;
    const int krc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    const bool has_eth =
        (krc == 0) &&
        (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOEthernetInterface) != 0ULL);
    if (!has_eth) {
        klog("[MALUM-ETH] IONetworkingFamily load rc=0x%x (skipping stub)\n", krc);
        return;
    }

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok =
        g_eth_ctrl_meta.init("MalumPi5EtherCtrl", &kpi_gMetaClass_IOService, kProvInstanceSize, alloc_null) &&
        g_eth_if_meta.init("MalumPi5EthernetStub", &kpi_gMetaClass_IOEthernetInterface, kEthInstanceSize,
                           alloc_null);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return;

    g_eth_ctrl_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    g_eth_if_vptr = clone_vtable(kpi_vtable_IOEthernetInterface, kpi::kVtableSlotsIOEthernetInterface);
    g_eth_ctrl_instance = kpi_IOMallocData(kProvInstanceSize);
    g_eth_if_instance = kpi_IOMallocData(kEthInstanceSize);
    if (!g_eth_ctrl_vptr || !g_eth_if_vptr || !g_eth_ctrl_instance || !g_eth_if_instance) return;

    uint8_t mac[6] = {};
    const bool have_mac = board_mac(mac);

    mem_zero(g_eth_ctrl_instance, kProvInstanceSize);
    set_vslot(g_eth_ctrl_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_eth_ctrl_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_eth_ctrl_vptr, kpi::kSlotGetMetaClass, eth_ctrl_getMetaClass);
    auto *ctrl = static_cast<IOService *>(g_eth_ctrl_instance);
    kpi_IOService_ctor(ctrl, g_eth_ctrl_meta.as_meta());
    install_vptr(ctrl, g_eth_ctrl_vptr);
    kpi_OSMetaClass_instanceConstructed(g_eth_ctrl_meta.as_meta());
    if (!kpi_IOService_init(ctrl, nullptr)) return;
    kpi_IORegistryEntry_setName(ctrl, "ethernet", nullptr);
    kpi_IORegistryEntry_setPropStr(ctrl, "IOClass", "MalumPi5EtherCtrl");
    if (have_mac) (void)set_mac_property(ctrl, mac);
    kpi_IORegistryEntry_setPropBool(ctrl, "IOBuiltin", true);
    kpi_IORegistryEntry_setPropU64(ctrl, "IOLinkStatus", 3ULL, 32u);
    kpi_IORegistryEntry_setPropU64(ctrl, "IOLinkSpeed", 1000000000ULL, 64u);
    set_medium_dict(ctrl);
    if (!kpi_IOService_attach(ctrl, resources)) return;
    kpi_IOService_start(ctrl, resources);
    kpi_IOService_registerService(ctrl, 0u);

    mem_zero(g_eth_if_instance, kEthInstanceSize);
    set_vslot(g_eth_if_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_eth_if_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_eth_if_vptr, kpi::kSlotGetMetaClass, eth_if_getMetaClass);
    set_vslot(g_eth_if_vptr, kpi::kSlotEthIsPrimary, eth_if_isPrimary);
    set_vslot(g_eth_if_vptr, kpi::kSlotEthIsRegistered, eth_if_isRegistered);
    set_vslot(g_eth_if_vptr, kpi::kSlotEthGetController, eth_if_getController);
    set_vslot(g_eth_if_vptr, kpi::kSlotEthGetNamePrefix, eth_if_getNamePrefix);
    set_vslot(g_eth_if_vptr, kpi::kSlotEthGetUnitNumber, eth_if_getUnitNumber);
    set_vslot(g_eth_if_vptr, kpi::kSlotEthGetIfnet, eth_if_getIfnet);
    /* The stub never runs IONetworkInterface::init, so its private state (_ifp, _clientSet, _lock, MTU,
     * flags) stays NULL. IONetworkInterface's overrides of IOService methods read it: serializeProperties
     * panicked any registry dump (system_profiler, ioreg -l) in getMaxTransferUnit, and handleOpen/Close,
     * message, newUserClient, the power calls and free would do the same. Use IOService's implementation
     * for every slot in the IOService range (entries start 2 past the ZTV header), then put back the three
     * stub overrides that live in that range. The interface values are set as properties. */
    const uint32_t svc_slots = kpi::kVtableSlotsIOService < kpi::kVtableSlotsIOEthernetInterface
                                   ? kpi::kVtableSlotsIOService
                                   : kpi::kVtableSlotsIOEthernetInterface;
    for (uint32_t i = 0u; i < svc_slots; ++i)
        g_eth_if_vptr[i] = kpi_vtable_IOService[2u + i];
    set_vslot(g_eth_if_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_eth_if_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_eth_if_vptr, kpi::kSlotGetMetaClass, eth_if_getMetaClass);
    auto *eth = static_cast<IOService *>(g_eth_if_instance);
    kpi_IOEthernetInterface_ctor(eth, g_eth_if_meta.as_meta());
    install_vptr(eth, g_eth_if_vptr);
    kpi_OSMetaClass_instanceConstructed(g_eth_if_meta.as_meta());
    if (!kpi_IOService_init(eth, nullptr)) return;
    kpi_IORegistryEntry_setName(eth, "en0", nullptr);
    kpi_IORegistryEntry_setPropStr(eth, "IOClass", "MalumPi5EthernetStub");
    kpi_IORegistryEntry_setPropStr(eth, "BSD Name", "en0");
    kpi_IORegistryEntry_setPropStr(eth, "IOInterfaceNamePrefix", eth_if_getNamePrefix(eth));
    kpi_IORegistryEntry_setPropU64(eth, "IOInterfaceUnit", 0ULL, 32u);
    kpi_IORegistryEntry_setPropU64(eth, "IOInterfaceType", 6ULL, 32u);
    kpi_IORegistryEntry_setPropU64(eth, "IOMaxTransferUnit", 1500ULL, 32u);
    if (have_mac) (void)set_mac_property(eth, mac);
    kpi_IORegistryEntry_setPropBool(eth, "IOBuiltin", true);
    /* isPrimary() already answers true; the registry property is what user space matches on
     * (IOPropertyMatch {IOPrimaryInterface: true} under IOEthernetInterface is the usual way to find
     * the machine's own MAC). Without it that match finds nothing on Malum. */
    kpi_IORegistryEntry_setPropBool(eth, "IOPrimaryInterface", true);
    if (!kpi_IOService_attach(eth, ctrl)) return;
    kpi_IOService_start(eth, ctrl);
    kpi_IOService_registerService(eth, 0u);
    klog("[MALUM-ETH] Registered IOEthernetInterface stub (MAC %02x:%02x:%02x:%02x:%02x:%02x) for "
         "IOTimeSyncClockManager\n",
         mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void update_ethernet_stub_mac(const uint8_t mac[6]) noexcept {
    if (!mac || !g_eth_ctrl_instance || !g_eth_if_instance) return;
    const bool ctrl_ok = set_mac_property(g_eth_ctrl_instance, mac);
    const bool if_ok = set_mac_property(g_eth_if_instance, mac);
    klog("[MALUM-ETH] TimeSync en0 stub MAC updated (controller=%u interface=%u)\n", ctrl_ok, if_ok);
}

void update_ethernet_stub_link(bool up, uint32_t speed_mbps) noexcept {
    if (!g_eth_ctrl_instance) return;
    const link::RegistryLinkProps p = link::registry_link_props(up, speed_mbps);
    auto *ctrl = static_cast<IOService *>(g_eth_ctrl_instance);
    kpi_IORegistryEntry_setPropU64(ctrl, "IOLinkStatus", p.status, 32u);
    kpi_IORegistryEntry_setPropU64(ctrl, "IOLinkSpeed", p.speed_bps, 64u);
}

void publish_ethernet_counter(const char *key, uint64_t value) noexcept {
    if (g_eth_ctrl_instance) kpi_IORegistryEntry_setPropU64(g_eth_ctrl_instance, key, value, 64u);
}

} // namespace malum::eth
