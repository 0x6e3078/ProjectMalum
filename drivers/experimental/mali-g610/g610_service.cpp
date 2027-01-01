// SPDX-License-Identifier: MIT
/* Feature reads from panthor_gpu.c, Linux v6.14, used under MIT.
 * Copyright 2018 Marty E. Plummer <hanetzer@startmail.com>
 * Copyright 2019 Linaro, Ltd., Rob Herring <robh@kernel.org>
 * Copyright 2019 Collabora ltd.
 * Also from panthor_regs.h, panthor_fw.c and panthor_fw.h, Linux v6.14, used under MIT.
 * Copyright 2018 Marty E. Plummer <hanetzer@startmail.com>
 * Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org>
 * Copyright 2023 Collabora ltd.
 * Register definitions based on mali_kbase_gpu_regmap.h and mali_kbase_gpu_regmap_csf.h
 * (C) COPYRIGHT 2010-2022 ARM Limited. All rights reserved.
 */
#include "g610_client.hpp"
#include "g610_vm.hpp"
#include "rk3588_display.hpp"
#include "g610_stream.hpp"

namespace malum::g610 {
namespace {
using namespace rk3588_mali;
constexpr char service_name[] = "MalumRk3588Accelerator";
constexpr char client_name[] = "IOAccelRk3588UserClient";
struct Client {
    Access access;
    uintptr_t owner;
    unsigned waiting; // calls that sleep until another one leaves
};
struct VmLock {
    void lock() noexcept { kpi_IOLockLock(vm_lock()); }
    void unlock() noexcept { kpi_IOLockUnlock(vm_lock()); }
    void sleep(void *event) noexcept { vm_sleep_locked(event); }
    void wake(void *event) noexcept { vm_wake_locked(event); }
};
CustomMetaClass service_meta{}, client_meta{};
uint64_t *methods{};
uint32_t client_offset{}, service_size{};
IOService *service{};
MalumMaliPanthorInfo info{};
bool attempted{};
const uint64_t *service_base{};

// Snapshot immutable capability registers once, before any reset can race
// the query. The experimental service exposes one CS per scheduled group.
void read_info(Device &d) noexcept {
    auto &r = d.regs;
    info.gpu_id = d.features.id;
    info.gpu_rev = r.rd32(0x280);
    info.csf_id = d.features.csf;
    info.l2_features = r.rd32(4);
    info.core_features = r.rd32(8);
    info.tiler_features = r.rd32(12);
    info.mem_features = r.rd32(16);
    info.mmu_features = d.features.mmu;
    info.thread_features = r.rd32(0xac);
    info.max_threads = r.rd32(0xa0);
    info.thread_max_workgroup_size = r.rd32(0xa4);
    info.thread_max_barrier_size = r.rd32(0xa8);
    info.coherency_features = r.rd32(0x300);
    for (unsigned i = 0; i < 4; i++)
        info.texture_features[i] = r.rd32(0xb0 + 4 * i);
    info.as_present = d.features.spaces;
    info.csg_slot_count = queue_count;
    info.cs_slot_count = 1;
    auto caps = d.shared[1024 + 16];
    info.cs_reg_count = (caps & 255) + 1;
    info.scoreboard_slot_count = (caps >> 8) & 255;
    info.unpreserved_cs_reg_count = 4;
    info.fw_version = d.shared[0];
    info.shader_present = d.features.shaders;
    info.l2_present = r.rd32(0x120) | (uint64_t{r.rd32(0x124)} << 32);
    info.tiler_present = r.rd32(0x110) | (uint64_t{r.rd32(0x114)} << 32);
    info.user_va_range = kPanthorUserVaRange;
    info.memory_bytes = memory_limit();
}

template <class T> IOReturn copy_info(IOExternalMethodArguments &a, const T &value) noexcept {
    if (!shape(a, 0, 0, 0, sizeof(T))) return kIOReturnBadArgument;
    mem_copy(a.structureOutput, &value, sizeof(T));
    a.structureOutputSize = sizeof(T);
    a.scalarOutputCount = 0;
    return kIOReturnSuccess;
}

bool desktop_rights() noexcept {
    char name[32]{};
    kpi_proc_selfname(name, sizeof(name));
    return plane_rights(kpi_kauth_getuid(), name);
}

IOReturn dispatch(Client &client, uint32_t selector, IOExternalMethodArguments &a) noexcept {
    auto owner = client.owner;
    auto *in = a.scalarInput;
    auto *out = a.scalarOutput;
    const auto result = [&](IOReturn rc, unsigned n = 0) {
        a.scalarOutputCount = rc == kIOReturnSuccess ? n : 0;
        a.structureOutputSize = 0;
        return rc;
    };
    if (!csf_ready()) return kIOReturnOffline;
    switch (selector) {
    case MALUM_MALI_GET_INFO: {
        MalumMaliInfo value{};
        value.abi_version = MALUM_MALI_ABI_VERSION;
        value.flags = MALUM_MALI_FLAG_ONLINE | MALUM_MALI_FLAG_L2_READY | MALUM_MALI_FLAG_FW_BOOTED |
                      MALUM_MALI_FLAG_FW_PING_OK | MALUM_MALI_FLAG_MULTI_AS | MALUM_MALI_FLAG_TILER_HEAP |
                      MALUM_MALI_FLAG_CS_CALL | MALUM_MALI_FLAG_IRQ_ACTIVE | MALUM_MALI_FLAG_GPU_RESET |
                      MALUM_MALI_FLAG_PANTHOR_VM;
        value.gpu_id = info.gpu_id;
        value.csf_id = info.csf_id;
        value.fw_version = info.fw_version;
        value.va_bits = info.mmu_features & 255;
        value.pa_bits = (info.mmu_features >> 8) & 255;
        value.shader_present = info.shader_present;
        value.shader_cores = __builtin_popcountll(info.shader_present);
        value.reserved0 = malum_mali_pack_csif(info.cs_reg_count, info.scoreboard_slot_count,
                                               info.csg_slot_count, info.unpreserved_cs_reg_count);
        value.submit_count = submit_count();
        value.fault_count = fault_count();
        return copy_info(a, value);
    }
    case MALUM_MALI_GET_PANTHOR_INFO:
        return copy_info(a, info);
    case MALUM_MALI_BO_ALLOC:
    case MALUM_MALI_BO_IMPORT_IOSURFACE:
        if (!shape(a, 2, 3) || in[1] > UINT32_MAX) break;
        return result(create_buffer(owner, client.access.task, selector == MALUM_MALI_BO_IMPORT_IOSURFACE,
                                    in[0], uint32_t(in[1]), out),
                      3);
    case MALUM_MALI_BO_FREE:
        if (!shape(a, 1, 0) || in[0] > UINT32_MAX) break;
        return result(free_buffer(owner, uint32_t(in[0])));
    case MALUM_MALI_BO_SYNC:
        if (!shape(a, 4, 0) || in[0] > UINT32_MAX || in[3] > UINT32_MAX) break;
        return result(sync_buffer(owner, uint32_t(in[0]), in[1], in[2], uint32_t(in[3])));
    case MALUM_MALI_VM_BIND: {
        MalumMaliVmBind op{};
        if (!shape(a, 0, 0, sizeof(op))) break;
        mem_copy(&op, a.structureInput, sizeof(op));
        return result(bind_buffer(owner, op));
    }
    case MALUM_MALI_HEAP_CREATE: {
        if (!shape(a, 4, 3)) break;
        for (unsigned i = 0; i < 4; i++)
            if (in[i] > UINT32_MAX) return kIOReturnBadArgument;
        HeapCreateOut heap{};
        const auto rc = create_tiler_heap(owner, in[0], in[1], in[2], in[3], heap);
        if (!rc) {
            out[0] = heap.handle;
            out[1] = heap.heap_ctx_gpu_va;
            out[2] = heap.first_chunk_gpu_va;
        }
        return result(rc, 3);
    }
    case MALUM_MALI_HEAP_DESTROY:
        if (!shape(a, 1, 0) || in[0] > UINT32_MAX) break;
        return result(destroy_tiler_heap(owner, uint32_t(in[0])));
    case MALUM_MALI_WAIT_SWAP:
    case MALUM_MALI_ACQUIRE_SCANOUT:
    case MALUM_MALI_FINISH_SCANOUT:
        if (!desktop_rights()) return result(kIOReturnNotPrivileged);
        if (!scanout_shape(selector, a)) return result(kIOReturnBadArgument);
        if (selector == MALUM_MALI_WAIT_SWAP)
            return result(rk3588_hdmi::wait_swap(in[0], uint32_t(in[1]), out), 2);
        if (selector == MALUM_MALI_ACQUIRE_SCANOUT) return result(acquire_scanout(owner, in[0], out), 7);
        return result(finish_scanout(owner, in[0], in[1]));
    case MALUM_MALI_SUBMIT_STREAM: {
        if (holds_back(owner) && !desktop_rights()) return result(kIOReturnNotPrivileged);
        MalumMaliStreamSubmit req{};
        if (!shape(a, 0, 2, sizeof(req))) break;
        mem_copy(&req, a.structureInput, sizeof(req));
        if (req.flags & MALUM_MALI_SUBMIT_HIGH_PRIO) return kIOReturnNotPrivileged;
        uint64_t seq = 0;
        uint32_t elapsed = 0;
        const auto rc = submit_stream(owner, req, 0, seq, elapsed);
        if (!rc) {
            out[0] = seq;
            out[1] = elapsed;
        }
        return result(rc, 2);
    }
    case MALUM_MALI_SURFACE_WRITING: {
        MalumMaliSurfaceWriting req{};
        if (!shape(a, 0, 0, sizeof(req))) break;
        mem_copy(&req, a.structureInput, sizeof(req));
        return result(surface_writing(owner, client.access.task, req.surface_id, req.step));
    }
    case MALUM_MALI_SURFACE_WAIT: {
        MalumMaliSurfaceWait req{};
        if (!shape(a, 0, 0, sizeof(req))) break;
        mem_copy(&req, a.structureInput, sizeof(req));
        if (req.count > MALUM_MALI_MAX_WAIT_SURFACES) break;
        for (unsigned i = 0; i < req.count; i++) {
            auto *surface = lookup_surface(req.surface_ids[i], client.access.task);
            if (!surface) return kIOReturnNotFound;
            kpi_OSObject_release(reinterpret_cast<OSObject *>(surface));
        }
        return result(surface_wait(req.surface_ids, req.count, req.timeout_us));
    }
    default:
        return kIOReturnUnsupported;
    }
    return kIOReturnBadArgument;
}

// The tail starts past XNU's runtime class size, rounded for task_t.
// Only instances constructed below have these method tables.
Client &state(void *self) noexcept {
    return *reinterpret_cast<Client *>(static_cast<uint8_t *>(self) + client_offset);
}
bool enter(Client &c, task_t caller) noexcept {
    return enter(c.access, c.waiting, caller, VmLock{});
}
void leave(Client &c) noexcept {
    c.access.leave();
    wake(c.waiting, VmLock{});
}
void shutdown(Client &c) noexcept {
    c.access.close();
    wake(c.waiting, VmLock{});
}
IOReturn method(void *self, uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
                OSObject *, void *) noexcept {
    if (!a) return kIOReturnBadArgument;
    auto &c = state(self);
    auto caller = kpi_current_task();
    if (!caller || c.access.task != caller) return kIOReturnNotPrivileged;
    if (only_waits(selector) || runs_beside(selector))
        return c.access.open(caller) ? dispatch(c, selector, *a) : kIOReturnAborted;
    if (!enter(c, caller)) return kIOReturnAborted;
    const auto rc = dispatch(c, selector, *a);
    leave(c);
    return rc;
}
IOReturn memory(void *self, uint32_t type, IOOptionBits *options, IOMemoryDescriptor **md) noexcept {
    if (!options || !md) return kIOReturnBadArgument;
    *md = nullptr;
    auto &c = state(self);
    auto caller = kpi_current_task();
    if (!caller || c.access.task != caller) return kIOReturnNotPrivileged;
    if (!enter(c, caller)) return kIOReturnAborted;
    const auto rc = map_buffer(c.owner, type, options, md);
    leave(c);
    return rc;
}
IOReturn close(void *self) noexcept {
    shutdown(state(self));
    return kpi_IOService_terminate(static_cast<IOService *>(self), 0) ? kIOReturnSuccess : kIOReturnError;
}
using Destructor = void (*)(void *);
void destroy(void *self) noexcept {
    auto &c = state(self);
    shutdown(c);
    if (c.owner) {
        surface_writer_gone(c.owner);
        close_vm(c.owner);
    }
    reinterpret_cast<Destructor>(kpi_vtable_IOUserClient[2 + kpi::kSlotDtorD1])(self);
    kpi_IOFreeData(self, client_offset + sizeof(Client));
}
IOReturn open(void *self, task_t task, void *security, uint32_t type, OSDictionary *props,
              IOUserClient **out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = nullptr;
    if (self != service || !malum_mali_client_type_matches(type)) return kIOReturnUnsupported;
    if (!task || task != kpi_current_task()) return kIOReturnNotPrivileged;
    auto *node = static_cast<IOService *>(kpi_IOMallocData(client_offset + sizeof(Client)));
    if (!node) return kIOReturnNoMemory;
    mem_zero(node, client_offset + sizeof(Client));
    kpi_IOUserClient_ctor(node, client_meta.as_meta());
    install_vptr(node, methods);
    kpi_OSMetaClass_instanceConstructed(client_meta.as_meta());
    auto &c = state(node);
    c.access.task = task;
    // Otherwise IOKit makes each mapping wait until SURFACE_WAIT or WAIT_SWAP returns. Access does the locking here.
    if (kpi_IOUserClient_initWithTask4(node, task, security, type, props) &&
        kpi_IORegistryEntry_setPropBool(node, "IOUserClientDefaultLocking", false)) {
        c.owner = open_vm(task);
        if (c.owner && kpi_IOService_attach(node, service)) {
            if (kpi_IOService_start(node, service)) {
                *out = reinterpret_cast<IOUserClient *>(node);
                return kIOReturnSuccess;
            }
            kpi_IOService_detach(node, service);
        }
    }
    const auto rc = c.owner ? kIOReturnError : kIOReturnNoMemory;
    kpi_OSObject_release(reinterpret_cast<OSObject *>(node));
    return rc;
}
IOReturn open_basic(void *self, task_t task, void *sec, uint32_t type, IOUserClient **out) noexcept {
    return open(self, task, sec, type, nullptr, out);
}

OSObject *no_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
const OSMetaClass *client_class(const void *) noexcept {
    return client_meta.as_meta();
}
const OSMetaClass *service_class(const void *) noexcept {
    return service_meta.as_meta();
}
// Metal finds its bundle by these names (metal/build_mali_metal.py).
bool describe(IOService *svc) noexcept {
    const auto cores = static_cast<uint64_t>(__builtin_popcountll(info.shader_present));
    return kpi_IORegistryEntry_setPropStr(svc, "IOClass", service_name) &&
           kpi_IORegistryEntry_setPropStr(svc, "IOMatchCategory", "IOAccelerator") &&
           kpi_IORegistryEntry_setPropStr(svc, "IOUserClientClass", client_name) &&
           kpi_IORegistryEntry_setPropStr(svc, "MetalPluginName", "MalumMaliMetal") &&
           kpi_IORegistryEntry_setPropStr(svc, "MetalPluginClassName", "MalumMaliMTLDevice") &&
           kpi_IORegistryEntry_setPropStr(svc, "model", "Arm Mali-G610") &&
           kpi_IORegistryEntry_setPropU64(svc, "IOAccelRevision", 2, 32) &&
           kpi_IORegistryEntry_setPropU64(svc, "IOAcceleratorTypes", 1, 32) &&
           kpi_IORegistryEntry_setPropU64(svc, "GPUCoreCount", cores, 32) &&
           kpi_IORegistryEntry_setPropU64(svc, "gpu-core-count", cores, 32);
}
void destroy_service(void *self) noexcept {
    reinterpret_cast<Destructor>(service_base[2 + kpi::kSlotDtorD1])(self);
    kpi_IOFreeData(self, service_size);
}
} // namespace

// Boot thread only. The registered classes and vtables live for this boot.
bool publish(Device &device) noexcept {
    if (attempted || !csf_ready()) return false;
    attempted = true;
    read_info(device);
    if (!init_vm((info.mmu_features >> 8) & 255)) return false;
    auto *provider = kpi_IOService_getResourceService();
    auto n = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOUserClient);
    // Metal only looks at services of these classes, as for the V3D (malum_v3d_service.cpp).
    const bool gpu = !kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily") &&
                     *reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOGPU);
    auto *base = gpu ? &kpi_gMetaClass_IOGPU : &kpi_gMetaClass_IOAccelerator;
    service_base = gpu ? kpi_vtable_IOGPU : kpi_vtable_IOAccelerator;
    const auto slots = gpu ? kpi::kVtableSlotsIOGPU : kpi::kVtableSlotsIOAccelerator;
    const auto ctor = gpu ? kpi_IOGPU_ctor : kpi_IOAccelerator_ctor;
    service_size = kpi_OSMetaClass_getClassSize(base);
    if (!provider || !n || n > 65536 || !service_size || service_size > 65536) return false;
    client_offset = (n + 7) & ~7u;
    auto *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!mod) return false;
    const bool ok = client_meta.init(client_name, &kpi_gMetaClass_IOUserClient,
                                     client_offset + sizeof(Client), no_alloc) &&
                    service_meta.init(service_name, base, service_size, no_alloc);
    if (kpi_OSMetaClass_postModLoad(mod) || !ok) return false;
    methods = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient);
    auto *table = clone_vtable(service_base, slots);
    if (!methods || !table) return false;
    set_vslot(methods, kpi::kSlotDtorD0, destroy);
    set_vslot(methods, kpi::kSlotGetMetaClass, client_class);
    set_vslot(methods, kpi::kSlotUCClientClose, close);
    set_vslot(methods, kpi::kSlotUCClientMemoryForType, memory);
    set_vslot(methods, kpi::kSlotUCExternalMethod, method);
    set_vslot(table, kpi::kSlotDtorD0, destroy_service);
    set_vslot(table, kpi::kSlotGetMetaClass, service_class);
    set_vslot(table, kpi::kSlotNewUserClient4, open_basic);
    set_vslot(table, kpi::kSlotNewUserClient5, open);
    service = static_cast<IOService *>(kpi_IOMallocData(service_size));
    if (!service) return false;
    mem_zero(service, service_size);
    ctor(service, service_meta.as_meta());
    install_vptr(service, table);
    kpi_OSMetaClass_instanceConstructed(service_meta.as_meta());
    if (kpi_IOService_init(service, nullptr) && describe(service)) {
        kpi_IORegistryEntry_setName(service, service_name, nullptr);
        if (kpi_IOService_attach(service, provider)) {
            if (kpi_IOService_start(service, provider)) {
                kpi_IOService_registerService(service, 0);
                return true;
            }
            kpi_IOService_detach(service, provider);
        }
    }
    kpi_OSObject_release(reinterpret_cast<OSObject *>(service));
    service = nullptr;
    return false;
}
} // namespace malum::g610
