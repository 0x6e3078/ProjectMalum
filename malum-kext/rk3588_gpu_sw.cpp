/* Experimental Radxa ROCK 5B (RK3588) Software Metal IOAccelerator bring-up shim.
 *
 * macOS 27.2.1 (26B131) WindowServer requires an IOAccelerator + Metal GPUBundle to boot the
 * desktop. Until native ARM Mali-G610 MP4 (Panthor/CSF) acceleration is implemented, this
 * narrowly scoped bring-up service publishes RavynRk3588Accelerator -> RavynRk3588Metal.bundle
 * for CPU software compositing directly onto VOP2 HDMI0's 32-bit Low-DRAM framebuffer.
 *
 * Limitations & removal criteria:
 *   - Explicitly reports ver=0, iprev=0, total_qpus=0, board_rev=0x3588 (no hardware GPU).
 *   - Returns kIOReturnUnsupported for all hardware V3D job/BO/clock selectors.
 *   - To be replaced once native RK3588 Mali-G610 MP4 acceleration is ready.
 */

#include "rk3588_mali_proto.hpp"
#include "v3d_jobs.h"
#include "v3d_service_class.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::rk3588_mali {
const MaliHardwareInfo &hardware_info() noexcept;
} // namespace ravyn::rk3588_mali

namespace ravyn::rk3588_hdmi {
bool get_fb_snapshot(uint64_t &pa, uint32_t &w, uint32_t &h, uint32_t &stride, uint32_t &size) noexcept;
IOMemoryDescriptor *retain_primary_fb_md() noexcept;
void set_sw_accel_fb_mapped(bool mapped) noexcept;
} // namespace ravyn::rk3588_hdmi

namespace ravyn::rk3588_gpu_sw {
namespace {

inline constexpr uint32_t kSgxInstanceSize = 0x180u;
inline constexpr uint32_t kSvcInstanceSize = 0x400u;
inline constexpr uint32_t kUcInstanceSize = 0x200u;
inline constexpr uint32_t kUcStateOffset = 0x180u;
inline constexpr uint32_t kIOMapWriteThruCache = 0x00000200u;

struct SwUcState {
    task_t owner;
    bool mapped_fb;
};
static_assert(kUcStateOffset + sizeof(SwUcState) <= kUcInstanceSize);

inline SwUcState *uc_state(void *self) noexcept {
    return reinterpret_cast<SwUcState *>(static_cast<uint8_t *>(self) + kUcStateOffset);
}

v3d_svc::ServiceClass<kSgxInstanceSize> g_sgx_node{};
v3d_svc::ServiceClass<kSvcInstanceSize> g_accel{};
v3d_svc::ServiceClass<kUcInstanceSize> g_clients{};
v3d_svc::Publication g_live{};
using DtorFn = void (*)(void *);
DtorFn g_uc_base_dtor = nullptr;
uint32_t g_fb_map_refs = 0u;

const OSMetaClass *sgx_get_meta(const void *) noexcept { return g_sgx_node.type.as_meta(); }
const OSMetaClass *svc_get_meta(const void *) noexcept { return g_accel.type.as_meta(); }
const OSMetaClass *uc_get_meta(const void *) noexcept { return g_clients.type.as_meta(); }
OSObject *alloc_null(const OSMetaClass *) noexcept { return nullptr; }
void dtor_noop(void *) noexcept {}

bool is_window_server() noexcept {
    if (kpi_kauth_getuid() != 88u) return false;
    char name[32]{};
    kpi_proc_selfname(name, sizeof(name));
    static constexpr char kExpected[] = "WindowServer";
    for (size_t i = 0u; i < sizeof(kExpected); ++i) {
        if (name[i] != kExpected[i]) return false;
    }
    return true;
}

bool can_access_scanout() noexcept {
    return kpi_kauth_getuid() == 0u || is_window_server();
}

void release_fb_map_ref(SwUcState *st) noexcept {
    if (!st || !st->mapped_fb) return;
    st->mapped_fb = false;
    const uint32_t prev = __atomic_fetch_sub(&g_fb_map_refs, 1u, __ATOMIC_ACQ_REL);
    if (prev == 1u) {
        rk3588_hdmi::set_sw_accel_fb_mapped(false);
    }
}

void uc_dtor_d1(void *self) noexcept {
    release_fb_map_ref(uc_state(self));
    if (g_uc_base_dtor) g_uc_base_dtor(self);
}

void uc_dtor_d0(void *self) noexcept {
    uc_dtor_d1(self);
    kpi_IOFreeData(self, kUcInstanceSize);
}

bool uc_initWithTask4(void *self, task_t task, void *sec, uint32_t type, OSDictionary *props) noexcept {
    if (!kpi_IOUserClient_initWithTask4(self, task, sec, type, props)) return false;
    auto *st = uc_state(self);
    st->owner = task;
    st->mapped_fb = false;
    return true;
}

IOReturn uc_clientClose(void *self) noexcept {
    release_fb_map_ref(uc_state(self));
    kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

IOReturn uc_clientMemoryForType(void *self, uint32_t type, IOOptionBits *options,
                                IOMemoryDescriptor **memory) noexcept {
    if (!memory) return kIOReturnBadArgument;
    if (type != MALUM_FB_PRIMARY) return kIOReturnUnsupported;
    if (!can_access_scanout()) return kIOReturnNotPrivileged;

    IOMemoryDescriptor *md = rk3588_hdmi::retain_primary_fb_md();
    if (!md) return kIOReturnNotFound;

    auto *st = uc_state(self);
    if (!st->mapped_fb) {
        st->mapped_fb = true;
        if (__atomic_fetch_add(&g_fb_map_refs, 1u, __ATOMIC_ACQ_REL) == 0u) {
            rk3588_hdmi::set_sw_accel_fb_mapped(true);
        }
    }
    *memory = md;
    if (options) *options = kIOMapWriteThruCache;
    return kIOReturnSuccess;
}

IOReturn uc_externalMethod(void *, uint32_t selector, IOExternalMethodArguments *args,
                           IOExternalMethodDispatch *, OSObject *, void *) noexcept {
    if (!args) return kIOReturnBadArgument;
    switch (selector) {
    case MALUM_GPU_INFO: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(MalumGpuInfo)) {
            return kIOReturnBadArgument;
        }
        MalumGpuInfo info{};
        mem_zero(&info, sizeof(info));
        /* Honest RK3588 software-only identity: ver=0, iprev=0, total_qpus=0, board_rev=0x3588. */
        info.board_rev = 0x3588u;
        mem_copy(args->structureOutput, &info, sizeof(info));
        args->structureOutputSize = sizeof(info);
        return kIOReturnSuccess;
    }
    case MALUM_QUERY_QUEUE: {
        if (args->scalarOutput) {
            const uint32_t n =
                args->scalarOutputCount < MALUM_QUEUE_WORDS ? args->scalarOutputCount : MALUM_QUEUE_WORDS;
            for (uint32_t i = 0u; i < n; ++i) args->scalarOutput[i] = 0ULL;
            args->scalarOutputCount = n;
        }
        return kIOReturnSuccess;
    }
    case MALUM_FRAMEBUFFER_INFO: {
        if (!args->scalarOutput || args->scalarOutputCount < 5u) return kIOReturnBadArgument;
        uint64_t pa = 0ULL;
        uint32_t w = 0u, h = 0u, stride = 0u, sz = 0u;
        if (!rk3588_hdmi::get_fb_snapshot(pa, w, h, stride, sz)) return kIOReturnNotReady;
        args->scalarOutput[0] = 1ULL; /* generation */
        args->scalarOutput[1] = w;
        args->scalarOutput[2] = h;
        args->scalarOutput[3] = stride;
        args->scalarOutput[4] = sz;
        args->scalarOutputCount = 5u;
        return kIOReturnSuccess;
    }
    default:
        /* All hardware V3D BO/CL/TFU/CSD/clock/swap selectors are explicitly unsupported here. */
        return kIOReturnUnsupported;
    }
}

IOReturn svc_newUserClient5(void *self, task_t owning_task, void *sec, uint32_t type, OSDictionary *props,
                            IOUserClient **handler) noexcept {
    if (!owning_task || type != 0u) return kIOReturnBadArgument;
    return g_clients.open(static_cast<IOService *>(self), handler, [&](IOService *client) {
        return uc_initWithTask4(client, owning_task, sec, type, props);
    });
}

IOReturn svc_newUserClient4(void *self, task_t owning_task, void *sec, uint32_t type,
                            IOUserClient **handler) noexcept {
    return svc_newUserClient5(self, owning_task, sec, type, nullptr, handler);
}

bool publish_node(IOService *node, IOService *parent) noexcept {
    if (!kpi_IOService_attach(node, parent)) return false;
    if (!kpi_IOService_start(node, parent)) {
        kpi_IOService_detach(node, parent);
        return false;
    }
    kpi_IOService_registerService(node, 0u);
    return true;
}

IOService *publish_accelerator() noexcept {
    const int krc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    const bool use_iogpu =
        (krc == 0) && (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOGPU) != 0ULL);
    const OSMetaClass *base_meta = use_iogpu ? &kpi_gMetaClass_IOGPU : &kpi_gMetaClass_IOAccelerator;
    const uint64_t *base_vt = use_iogpu ? kpi_vtable_IOGPU : kpi_vtable_IOAccelerator;
    const uint32_t base_slots = use_iogpu ? kpi::kVtableSlotsIOGPU : kpi::kVtableSlotsIOAccelerator;
    auto base_ctor = use_iogpu ? kpi_IOGPU_ctor : kpi_IOAccelerator_ctor;

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool has_sgx =
        g_sgx_node.type.init("RavynRk3588SGXNode", &kpi_gMetaClass_IOService, kSgxInstanceSize, alloc_null);
    const bool ok =
        g_clients.type.init("IOAccelRk3588UserClient", &kpi_gMetaClass_IOUserClient, kUcInstanceSize, alloc_null) &&
        g_accel.type.init("RavynRk3588Accelerator", base_meta, kSvcInstanceSize, alloc_null);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return nullptr;

    if (!g_clients.prepare(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient, [](auto *m) {
            g_uc_base_dtor = reinterpret_cast<DtorFn>(m[kpi::kSlotDtorD1]);
            set_vslot(m, kpi::kSlotDtorD1, uc_dtor_d1);
            set_vslot(m, kpi::kSlotDtorD0, uc_dtor_d0);
            set_vslot(m, kpi::kSlotGetMetaClass, uc_get_meta);
            set_vslot(m, kpi::kSlotUCInitWithTask4, uc_initWithTask4);
            set_vslot(m, kpi::kSlotUCClientClose, uc_clientClose);
            set_vslot(m, kpi::kSlotUCClientMemoryForType, uc_clientMemoryForType);
            set_vslot(m, kpi::kSlotUCExternalMethod, uc_externalMethod);
        })) {
        return nullptr;
    }

    if (!g_accel.prepare(base_vt, base_slots, [](auto *m) {
            set_vslot(m, kpi::kSlotDtorD1, dtor_noop);
            set_vslot(m, kpi::kSlotDtorD0, dtor_noop);
            set_vslot(m, kpi::kSlotGetMetaClass, svc_get_meta);
            set_vslot(m, kpi::kSlotNewUserClient4, svc_newUserClient4);
            set_vslot(m, kpi::kSlotNewUserClient5, svc_newUserClient5);
        })) {
        return nullptr;
    }

    IOService *svc = g_accel.create(base_ctor);
    IOService *resources = kpi_IOService_getResourceService();
    if (!svc || !resources || !kpi_IOService_init(svc, nullptr)) return nullptr;

    kpi_IORegistryEntry_setName(svc, "RavynRk3588Accelerator", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "RavynRk3588Accelerator");
    kpi_IORegistryEntry_setPropStr(svc, "IOMatchCategory", "IOAccelerator");
    kpi_IORegistryEntry_setPropStr(svc, "IOUserClientClass", "IOAccelRk3588UserClient");
    kpi_IORegistryEntry_setPropStr(svc, "MetalPluginName", "RavynRk3588Metal");
    kpi_IORegistryEntry_setPropStr(svc, "MetalPluginClassName", "RavynV3DMTLDevice");
    kpi_IORegistryEntry_setPropStr(svc, "model", "RK3588 Software Metal (Mali-G610 bring-up)");
    kpi_IORegistryEntry_setPropU64(svc, "IOAccelRevision", 2ULL, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "IOAcceleratorTypes", 1ULL, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "GPUCoreCount", 0ULL, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "gpu-core-count", 0ULL, 32u);
    if (const auto &mali = rk3588_mali::hardware_info(); mali.online) {
        kpi_IORegistryEntry_setPropU64(svc, "MaliGpuId", mali.gpu_id, 32u);
        kpi_IORegistryEntry_setPropU64(svc, "MaliCsfId", mali.csf_id, 32u);
        kpi_IORegistryEntry_setPropU64(svc, "MaliShaderPresent", mali.shader_present, 64u);
        kpi_IORegistryEntry_setPropU64(svc, "MaliL2Ready", mali.l2_ready ? 1ULL : 0ULL, 32u);
        kpi_IORegistryEntry_setPropU64(svc, "MaliMmuVaBits", rk3588_mali::mmu_va_bits(mali.mmu_features), 32u);
        kpi_IORegistryEntry_setPropU64(svc, "MaliMmuPaBits", rk3588_mali::mmu_pa_bits(mali.mmu_features), 32u);
        if (mali.fw_booted) {
            kpi_IORegistryEntry_setPropU64(svc, "MaliFwBooted", 1ULL, 32u);
            kpi_IORegistryEntry_setPropU64(svc, "MaliFwPingOk", mali.fw_ping_ok ? 1ULL : 0ULL, 32u);
            kpi_IORegistryEntry_setPropU64(svc, "MaliFwVersion", mali.fw_version, 32u);
            kpi_IORegistryEntry_setPropU64(svc, "MaliFwGroups", mali.fw_groups, 32u);
            kpi_IORegistryEntry_setPropU64(svc, "MaliComputeVerified", mali.compute_verified ? 1ULL : 0ULL, 32u);
        }
    }

    IOService *parent = resources;
    if (has_sgx && g_sgx_node.prepare(kpi_vtable_IOService, kpi::kVtableSlotsIOService, [](auto *m) {
            set_vslot(m, kpi::kSlotDtorD1, dtor_noop);
            set_vslot(m, kpi::kSlotDtorD0, dtor_noop);
            set_vslot(m, kpi::kSlotGetMetaClass, sgx_get_meta);
        })) {
        if (IOService *sgx = g_sgx_node.create(kpi_IOService_ctor); sgx && kpi_IOService_init(sgx, nullptr)) {
            kpi_IORegistryEntry_setName(sgx, "sgx", nullptr);
            kpi_IORegistryEntry_setPropStr(sgx, "IOClass", "RavynRk3588SGXNode");
            kpi_IORegistryEntry_setPropStr(sgx, "device_type", "sgx");
            kpi_IORegistryEntry_setPropU64(sgx, "gpu-core-count", 0ULL, 32u);
            if (publish_node(sgx, resources)) parent = sgx;
        }
    }

    if (!publish_node(svc, parent)) return nullptr;
    klog("[RK3588-GPU] ONLINE! RavynRk3588Accelerator (experimental software Metal bring-up)\n");
    return svc;
}

} // namespace

bool register_service() noexcept {
    uint64_t pa = 0ULL;
    uint32_t w = 0u, h = 0u, stride = 0u, sz = 0u;
    if (!rk3588_hdmi::get_fb_snapshot(pa, w, h, stride, sz)) return false;
    return g_live.install(publish_accelerator);
}

} // namespace ravyn::rk3588_gpu_sw
