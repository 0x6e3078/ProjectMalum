/* SPDX-License-Identifier: MIT */
/* Host test: the IORegistry entry of the RK3588 boards' en0, with and without a network interface behind it. */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "rk3588_eth.hpp"

struct malum::OSMetaClass {
    uint64_t vtable;
};
using namespace malum;

namespace {

int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond), ++g_failures;              \
    } while (0)

/* Not callable. A slot that still holds one of these belongs to the class it names. */
constexpr uint64_t kService = 0x5E, kEthernet = 0xE7;
#define X20(v) v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, v
#define X320(v)                                                                                              \
    {X20(v), X20(v), X20(v), X20(v), X20(v), X20(v), X20(v), X20(v),                                         \
     X20(v), X20(v), X20(v), X20(v), X20(v), X20(v), X20(v), X20(v)}

std::map<void *, std::map<std::string, uint64_t>> g_numbers;
std::vector<void *> g_published;
std::string g_mac;
int g_classes = 0, g_family = 0;
bool g_attach = true, g_start = true, g_primary = false, fail_interface = false;
int allocations = 0, attachments = 0;
void *controller, *interface;

template <typename R> R call(void *object, uint32_t slot) {
    const uint64_t *vtable = *static_cast<uint64_t **>(object);
    return reinterpret_cast<R (*)(const void *)>(vtable[slot])(object);
}

} // namespace

extern "C" {
const OSMetaClass kpi_gMetaClass_IOService{1}, kpi_gMetaClass_IOEthernetInterface{1};
const uint64_t kpi_vtable_OSMetaClass[320] = X320(1), kpi_vtable_IOService[320] = X320(kService),
               kpi_vtable_IOEthernetInterface[320] = X320(kEthernet);
int kpi_OSKextLoadKextWithIdentifier(const char *) {
    return g_family;
}
void *kpi_OSMetaClass_preModLoad(const char *) {
    return &g_classes;
}
int kpi_OSMetaClass_postModLoad(void *) {
    return 0;
}
void kpi_OSMetaClass_ctor(OSMetaClass *, const char *, const OSMetaClass *, unsigned) {
    ++g_classes;
}
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *) {}
IOService *kpi_IOService_getResourceService() {
    return reinterpret_cast<IOService *>(&g_classes);
}
void kpi_IOService_ctor(IOService *p, const OSMetaClass *) {
    controller = p;
}
void kpi_IOEthernetInterface_ctor(void *p, const OSMetaClass *) {
    interface = p;
}
bool kpi_IOService_init(IOService *, OSDictionary *) {
    return true;
}
bool kpi_IOService_attach(IOService *, IOService *) {
    attachments += g_attach;
    return g_attach;
}
void kpi_IOService_detach(IOService *, IOService *) {
    --attachments;
}
void kpi_IOFreeData(void *p, size_t) {
    --allocations;
    std::free(p);
}
bool kpi_IOService_start(IOService *p, IOService *) {
    return p != interface || g_start;
}
void kpi_IOService_registerService(IOService *self, IOOptionBits) {
    g_published.push_back(self);
}
void kpi_IORegistryEntry_setName(void *, const char *, const IORegistryPlane *) {}
bool kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) {
    return true;
}
bool kpi_IORegistryEntry_setPropBool(void *self, const char *key, bool value) {
    if (self == interface && !std::strcmp(key, "IOPrimaryInterface")) g_primary = value;
    return true;
}
bool kpi_IORegistryEntry_setPropU64(void *self, const char *key, uint64_t value, uint32_t) {
    g_numbers[self][key] = value;
    return true;
}
bool kpi_IORegistryEntry_setPropObj(void *, const char *, OSObject *) {
    return true;
}
void *kpi_IOMallocData(size_t n) {
    if (controller && fail_interface) return nullptr;
    ++allocations;
    return std::malloc(n);
}
OSData *kpi_OSData_withBytes(const void *bytes, unsigned n) {
    g_mac.assign(static_cast<const char *>(bytes), n);
    return reinterpret_cast<OSData *>(&g_mac);
}
OSObject *kpi_OSDictionary_withCapacity(unsigned) {
    return reinterpret_cast<OSObject *>(&g_mac);
}
bool kpi_OSDictionary_setObject(OSObject *, const char *, const OSObject *) {
    return true;
}
OSObject *kpi_OSNumber_withNumber(uint64_t, uint32_t) {
    return reinterpret_cast<OSObject *>(&g_mac);
}
void kpi_OSObject_release(const OSObject *p) {
    void *obj = const_cast<OSObject *>(p);
    if (obj != controller && obj != interface) return;
    const auto *vt = *static_cast<uint64_t **>(obj);
    reinterpret_cast<void (*)(void *)>(vt[kpi::kSlotDtorD0])(obj);
}
void malum_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}

bool ifnet_owned = false;
errno_t kpi_ifnet_allocate(const ifnet_init_params *, ifnet_t *out) {
    *out = reinterpret_cast<ifnet_t>(&ifnet_owned);
    ifnet_owned = true;
    return 0;
}
errno_t kpi_ifnet_release(ifnet_t) {
    CHECK(ifnet_owned);
    ifnet_owned = false;
    return 0;
}
errno_t kpi_ifnet_attach(ifnet_t, const sockaddr_dl *) {
    return 1;
}
errno_t kpi_ifnet_set_mtu(ifnet_t, uint32_t) {
    return 0;
}
errno_t kpi_ifnet_set_addrlen(ifnet_t, uint8_t) {
    return 0;
}
errno_t kpi_ifnet_set_hdrlen(ifnet_t, uint8_t) {
    return 0;
}
errno_t kpi_ifnet_set_baudrate(ifnet_t, uint64_t) {
    return 0;
}
errno_t kpi_ifnet_set_flags(ifnet_t, uint16_t, uint16_t) {
    return 0;
}
errno_t kpi_ifnet_set_offload(ifnet_t, ifnet_offload_t) {
    return 0;
}
void kpi_bpfattach(ifnet_t, uint32_t, uint32_t) {}
errno_t kpi_ether_demux(ifnet_t, mbuf_t, char *, protocol_family_t *) {
    return 0;
}
errno_t kpi_ether_frameout(ifnet_t, mbuf_t *, const sockaddr *, const char *, const char *, uint32_t *,
                           uint32_t *) {
    return 0;
}
errno_t kpi_ether_add_proto(ifnet_t, protocol_family_t, const void *, uint32_t) {
    return 0;
}
errno_t kpi_ether_del_proto(ifnet_t, protocol_family_t) {
    return 0;
}
errno_t kpi_ether_check_multi(ifnet_t, const sockaddr *) {
    return 0;
}
}

int main(int argc, char **argv) {
    using namespace malum::rk3588_eth;
    const std::string mode = argc > 1 ? argv[1] : "";
    const uint8_t first[6] = {2, 0, 0, 0, 0, 1}, second[6] = {2, 0, 0, 0, 0, 2};
    auto *ifp = reinterpret_cast<ifnet_t>(&g_failures);

    if (mode == "failure" || mode == "allocation" || mode == "start") {
        const Interface config{"test", nullptr, nullptr, nullptr, first, 1500u, 0u};
        ifnet_t failed = nullptr;
        CHECK(!attach_en0(config, failed) && !failed && !ifnet_owned);
        /* No family: nothing is made, and a later call may still work. */
        g_family = 1;
        CHECK(!register_io_ethernet_registry(ifp, first) && g_classes == 0);
        /* A half-made entry is not repeated: its classes exist already. */
        g_family = 0;
        g_attach = mode != "failure";
        fail_interface = mode == "allocation";
        g_start = mode != "start";
        CHECK(!register_io_ethernet_registry(ifp, first) && g_classes == 2);
        CHECK(attachments == 0 && allocations == 2); // only the registered metaclasses
        g_numbers.clear();
        g_mac.clear();
        update_registry_link(true, 1000);
        update_registry_mac(second);
        CHECK(g_numbers.empty() && g_mac.empty());
        g_attach = true;
        CHECK(!register_io_ethernet_registry(ifp, first) && g_classes == 2 && g_published.empty());
        return g_failures != 0;
    }

    CHECK(register_io_ethernet_registry(ifp, first));
    CHECK(g_published.size() == 2 && g_classes == 2 && g_mac == std::string("\2\0\0\0\0\1", 6));
    CHECK(g_primary);
    if (g_published.size() != 2) return 1;
    void *controller = g_published[0], *en0 = g_published[1];
    CHECK(g_numbers[controller]["IOLinkStatus"] == 1 && g_numbers[controller]["IOLinkSpeed"] == 0);

    /* IONetworkInterface's private state is never set up, so none of its overrides of IOService may be left. */
    const uint64_t *vtable = *static_cast<uint64_t **>(en0);
    for (uint32_t i = 0; i < kpi::kVtableSlotsIOService; ++i)
        CHECK(vtable[i] != kEthernet);
    CHECK(call<void *>(en0, kpi::kSlotEthGetIfnet) == ifp);
    CHECK(call<void *>(en0, kpi::kSlotEthGetController) == controller);
    CHECK(call<const char *>(en0, kpi::kSlotEthGetNamePrefix) == std::string("en"));
    CHECK(call<uint32_t>(en0, kpi::kSlotEthGetUnitNumber) == 0);
    CHECK(call<bool>(en0, kpi::kSlotEthIsPrimary) && call<bool>(en0, kpi::kSlotEthIsRegistered));

    update_registry_link(true, 1000);
    update_registry_mac(second);
    CHECK(g_numbers[controller]["IOLinkStatus"] == 3 && g_mac.back() == 2);
    /* Only once */
    CHECK(!register_io_ethernet_registry(ifp, first) && g_published.size() == 2 && g_classes == 2);
    return g_failures != 0;
}
