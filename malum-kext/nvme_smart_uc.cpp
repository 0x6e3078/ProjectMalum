/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * NVMe SMART / Health Information IOUserClient (`RavynPi5NVMeSMARTClient`) for macOS
 * `NVMeSMARTLib.plugin`. One IOUserClient instance per connection; never holds the
 * NVMe controller lock across kpi_copyout().
 */

#include "nvme_smart_uc.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::nvme::smart {

namespace {

using DtorFn = void (*)(void *);

CustomMetaClass g_client_meta{};
uint32_t g_client_size = 0u;
uint64_t *g_client_methods = nullptr;
DtorFn g_base_dtor = nullptr;
IOService *g_blk_inst = nullptr;
Backend g_backend{};

OSObject *meta_alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}

const OSMetaClass *smart_meta(const void *) noexcept {
    return g_client_meta.as_meta();
}

void smart_destroy(void *self) noexcept {
    if (g_base_dtor) g_base_dtor(self);
    kpi_IOFreeData(self, g_client_size);
}

IOReturn smart_close(void *self) noexcept {
    kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

IOReturn smart_read(void *, uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                    OSObject *, void *) noexcept {
    if (!args) return kIOReturnBadArgument;
    Request request{};
    const IOReturn status = decode(selector, *args, request);
    if (status != kIOReturnSuccess) return status;
    if (!g_backend.ctx || !g_backend.get_identify || !g_backend.read_health) {
        return kIOReturnOffline;
    }

    if (request.read == Read::controller || request.read == Read::first_namespace) {
        const uint8_t *data = g_backend.get_identify(g_backend.ctx, request.read == Read::first_namespace);
        if (!data) return kIOReturnOffline;
        return kpi_copyout(data, request.destination, request.size) ? kIOReturnBadArgument : kIOReturnSuccess;
    }

    uint8_t page[kHealthSize]{};
    SmartHealth summary{};
    const IOReturn st = g_backend.read_health(g_backend.ctx, request.read == Read::health ? page : nullptr,
                                              request.size, &summary);
    if (st != kIOReturnSuccess) return st;

    if (request.read == Read::warning) {
        args->scalarOutput[0] = summary.critical_warning != 0u ? 1ULL : 0ULL;
        return kIOReturnSuccess;
    }
    return kpi_copyout(page, request.destination, request.size) ? kIOReturnBadArgument : kIOReturnSuccess;
}

IOReturn smart_open(void *self, task_t task, void *security, uint32_t type, OSDictionary *properties,
                    IOUserClient **handler) noexcept {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != kClientType || self != g_blk_inst || !g_client_methods || g_client_size == 0u) {
        return kIOReturnUnsupported;
    }
    auto *client = static_cast<IOService *>(kpi_IOMallocData(g_client_size));
    if (!client) return kIOReturnNoMemory;
    mem_zero(client, g_client_size);
    kpi_IOUserClient_ctor(client, g_client_meta.as_meta());
    install_vptr(client, g_client_methods);
    kpi_OSMetaClass_instanceConstructed(g_client_meta.as_meta());
    auto *block = static_cast<IOService *>(self);
    if (kpi_IOUserClient_initWithTask4(client, task, security, type, properties) &&
        kpi_IOService_attach(client, block)) {
        if (kpi_IOService_start(client, block)) {
            *handler = reinterpret_cast<IOUserClient *>(client);
            return kIOReturnSuccess;
        }
        kpi_IOService_detach(client, block);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(client));
    return kIOReturnError;
}

IOReturn smart_open_basic(void *self, task_t task, void *security, uint32_t type,
                          IOUserClient **handler) noexcept {
    return smart_open(self, task, security, type, nullptr, handler);
}

} // namespace

bool init_metaclass() noexcept {
    g_client_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOUserClient);
    if (g_client_size == 0u) return false;
    return g_client_meta.init("RavynPi5NVMeSMARTClient", &kpi_gMetaClass_IOUserClient, g_client_size,
                              meta_alloc_null);
}

bool publish(IOService *block, uint64_t *blk_vptr, const Backend &backend) noexcept {
    if (!block || !blk_vptr || !g_client_meta.vptr || g_client_size == 0u) return false;
    if (!backend.ctx || !backend.get_identify || !backend.read_health) return false;

    uint64_t *methods = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient);
    if (!methods) return false;
    g_base_dtor = reinterpret_cast<DtorFn>(methods[kpi::kSlotDtorD1]);
    set_vslot(methods, kpi::kSlotDtorD0, smart_destroy);
    set_vslot(methods, kpi::kSlotGetMetaClass, smart_meta);
    set_vslot(methods, kpi::kSlotUCClientClose, smart_close);
    set_vslot(methods, kpi::kSlotUCExternalMethod, smart_read);

    OSObject *plugins = kpi_OSDictionary_withCapacity(1u);
    if (!plugins) return false;
    OSObject *name = kpi_OSString_withCString(kPluginName);
    const bool ok = name && kpi_OSDictionary_setObject(plugins, kPluginUuid, name) &&
                    kpi_IORegistryEntry_setPropObj(block, "IOCFPlugInTypes", plugins);
    if (name) kpi_OSObject_release(name);
    kpi_OSObject_release(plugins);
    if (!ok) return false;

    g_client_methods = methods;
    g_blk_inst = block;
    g_backend = backend;
    set_vslot(blk_vptr, kpi::kSlotNewUserClient5, smart_open);
    set_vslot(blk_vptr, kpi::kSlotNewUserClient4, smart_open_basic);
    kpi_IORegistryEntry_setPropBool(block, "NVMe SMART Capable", true);
    klog("[PI5-NVME] Published NVMeSMARTLib IOUserClient (client_type=%u)\n", kClientType);
    return true;
}

} // namespace ravyn::nvme::smart
