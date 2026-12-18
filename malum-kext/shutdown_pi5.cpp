/* Halt/restart quiesce for the Pi 5 (see shutdown_pi5.hpp).
 *
 * How the hook works: IOService::registerService() looks for platform action properties on the
 * service. A service carrying an OSNumber under "IOPlatformHaltRestartAction" is queued, by that
 * priority, on the halt/restart action list. When the system halts or restarts, IOPMrootDomain
 * runs that list from the shutting-down thread (drivers alive, filesystems already synced) and
 * calls each service's callPlatformFunction() with the action name and the halt/restart type.
 * We override only that one vtable slot on a plain IOService and forward every other call.
 *
 * Order: Ethernet and USB first (both quick), NVMe last because its shutdown notification can
 * take seconds. Each step is bounded, so a stuck device delays shutdown but cannot hang it. */

#include "shutdown_pi5.hpp"
#include "eth_rp1_macb.hpp"
#include "nvme_bcm2712.hpp"
#include "quiesce_policy.hpp"
#include "vma2_kpi.hpp"
#include "xhci_rp1.hpp"

namespace ravyn::shutdown {

namespace {

using CallPlatformFunctionFn = IOReturn (*)(void *self, const OSObject *name, bool wait, void *p1, void *p2,
                                            void *p3, void *p4);

constexpr const char kHaltRestartActionKey[] = "IOPlatformHaltRestartAction";

CallPlatformFunctionFn g_base_call = nullptr;
bool g_quiesced = false;

bool name_is(const OSObject *sym, const char *want) noexcept {
    const char *s = sym ? kpi_OSString_getCStringNoCopy(sym) : nullptr;
    if (!s) return false;
    while (*s && *s == *want) {
        ++s;
        ++want;
    }
    return *s == *want;
}

void quiesce_all(uint32_t type) noexcept {
    if (__atomic_exchange_n(&g_quiesced, true, __ATOMIC_ACQ_REL)) return; /* once per shutdown */
    const uint64_t t0 = now_usec();
    klog("[MALUM-QUIESCE] %s: stopping DMA masters before PSCI\n",
         type == quiesce::kPeRestartCpu ? "restart" : "halt");
    eth::quiesce();
    xhci::quiesce();
    const bool nvme_ok = nvme::shutdown_notify();
    klog("[MALUM-QUIESCE] done in %u ms (nvme=%s)\n", static_cast<uint32_t>((now_usec() - t0) / 1000ULL),
         nvme_ok ? "shut down" : "absent or not confirmed");
}

IOReturn svc_callPlatformFunction(void *self, const OSObject *name, bool wait, void *p1, void *p2, void *p3,
                                  void *p4) noexcept {
    if (name_is(name, kHaltRestartActionKey)) {
        uint32_t type = 0u;
        if (quiesce::decode_halt_action(reinterpret_cast<uintptr_t>(p1), reinterpret_cast<uintptr_t>(p2),
                                        &type)) {
            quiesce_all(type);
        } else {
            /* Paging-off and other non-final phases come through here too: nothing to do. */
            klog("[MALUM-QUIESCE] halt/restart action ignored (p1=0x%llx p2=0x%llx)\n",
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p1)),
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p2)));
        }
        return kIOReturnSuccess;
    }
    return g_base_call ? g_base_call(self, name, wait, p1, p2, p3, p4) : kIOReturnUnsupported;
}

} // namespace

bool register_quiesce() noexcept {
    uint32_t enabled = 1u;
    kpi_PE_parse_boot_argn("malum_quiesce", &enabled, sizeof(enabled));
    if (enabled == 0u) {
        klog("[MALUM-QUIESCE] disabled by malum_quiesce=0\n");
        return false;
    }
    auto *provider = kpi_IOService_getResourceService();
    if (!provider) return false;
    auto *svc = kpi_IOService_alloc(&kpi_gMetaClass_IOService);
    if (!svc) return false;
    if (!kpi_IOService_init(svc, nullptr)) {
        kpi_OSObject_release(reinterpret_cast<OSObject *>(svc));
        return false;
    }
    uint64_t *vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    if (!vptr) {
        kpi_OSObject_release(reinterpret_cast<OSObject *>(svc));
        return false;
    }
    g_base_call = reinterpret_cast<CallPlatformFunctionFn>(vptr[kpi::kSlotCallPlatformFunction]);
    set_vslot(vptr, kpi::kSlotCallPlatformFunction, svc_callPlatformFunction);
    install_vptr(svc, vptr);

    kpi_IORegistryEntry_setName(svc, "MalumPi5Quiesce", nullptr);
    /* The priority must be set before registerService(), which is when XNU reads it. */
    OSObject *prio = kpi_OSNumber_withNumber(quiesce::kActionPriority, 32u);
    const bool prio_ok = prio && kpi_IORegistryEntry_setPropObj(svc, kHaltRestartActionKey, prio);
    if (prio) kpi_OSObject_release(prio);
    if (!prio_ok || !kpi_IOService_attach(svc, provider)) {
        klog("[MALUM-QUIESCE] could not publish the halt/restart action\n");
        return false;
    }
    kpi_IOService_registerService(svc, 0u);
    klog("[MALUM-QUIESCE] halt/restart action registered (priority %u)\n", quiesce::kActionPriority);
    return true;
}

} // namespace ravyn::shutdown
