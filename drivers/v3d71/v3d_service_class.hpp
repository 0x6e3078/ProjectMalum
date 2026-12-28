#pragma once
#include "vma2_kpi.hpp"

namespace malum::v3d_svc {

// Classes and their method tables live for the duration of this boot.
// Clients are ephemeral. Their owning reference passes to IOKit only after start.
template <uint32_t Bytes> struct ServiceClass {
    CustomMetaClass type;
    uint64_t *methods;

    template <class Override>
    bool prepare(const uint64_t *base, uint32_t count, Override overrides) noexcept {
        auto *copy = clone_vtable(base, count);
        if (!copy) return false;
        overrides(copy);
        methods = copy;
        return true;
    }

    template <class Construct> IOService *create(Construct construct) const noexcept {
        if (!methods) return nullptr;
        auto *object = static_cast<IOService *>(kpi_IOMallocData(Bytes));
        if (!object) return nullptr;
        mem_zero(object, Bytes);
        construct(object, type.as_meta());
        install_vptr(object, methods);
        kpi_OSMetaClass_instanceConstructed(type.as_meta());
        return object;
    }

    template <class Initialize>
    IOReturn open(IOService *provider, IOUserClient **reply, Initialize initialize) const noexcept {
        if (!reply) return kIOReturnBadArgument;
        auto *client = create(kpi_IOUserClient_ctor);
        if (!client) return kIOReturnNoMemory;
        if (initialize(client) && kpi_IOService_attach(client, provider)) {
            if (kpi_IOService_start(client, provider)) {
                *reply = reinterpret_cast<IOUserClient *>(client);
                return kIOReturnSuccess;
            }
            kpi_IOService_detach(client, provider);
        }
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(client));
        return kIOReturnError;
    }
};

// A registered metaclass cannot be reconstructed on another startup attempt.
// Keep an incomplete registration invisible to the statistics poller.
struct Publication {
    bool attempted;
    IOService *instance;

    IOService *current() const noexcept { return __atomic_load_n(&instance, __ATOMIC_ACQUIRE); }

    template <class Publish> bool install(Publish publish) noexcept {
        if (__atomic_exchange_n(&attempted, true, __ATOMIC_ACQ_REL)) return current() != nullptr;
        auto *node = publish();
        __atomic_store_n(&instance, node, __ATOMIC_RELEASE);
        return node != nullptr;
    }
};

} // namespace malum::v3d_svc
