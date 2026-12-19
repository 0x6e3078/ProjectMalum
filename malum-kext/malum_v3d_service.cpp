/* IOKit IOAccelerator service (`RavynV3DAccelerator`) & Sandbox-compatible
 * `IOAccelV3DUserClient` for Broadcom VideoCore VII (V3D 7.1.7) on macOS 27.2.1.
 *
 * v3d_jobs.h defines the requests shared with Metal. Framebuffer access
 * and clock changes have separate privilege checks below.
 */

#include "malum_v3d_service.hpp"
#include "display_bcm2712.hpp"
#include "v3d_submission.hpp"
#include "v3d_service_class.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::v3d_svc {

namespace {

inline constexpr uint32_t kSgxInstanceSize = 0x180u;
inline constexpr uint32_t kSvcInstanceSize = 0x400u;
inline constexpr uint32_t kUcInstanceSize  = 0x200u;
inline constexpr uint32_t kUcTaskOffset    = 0x180u;

ServiceClass<kSgxInstanceSize> profilerNode{};
ServiceClass<kSvcInstanceSize> accelerator{};
ServiceClass<kUcInstanceSize> clients{};
Publication live{};

static_assert(kUcTaskOffset + sizeof(task_t) <= kUcInstanceSize);
inline task_t &client_task(void *self) noexcept {
    auto *storage = static_cast<uint8_t *>(self);
    return *reinterpret_cast<task_t *>(storage + kUcTaskOffset);
}

using DtorFn = void (*)(void *);
DtorFn g_uc_base_dtor = nullptr;

const OSMetaClass *sgx_getMetaClass(const void *) noexcept {
    return profilerNode.type.as_meta();
}

/* =========================================================================
 * IOAccelV3DUserClient virtual methods
 * ========================================================================= */
const OSMetaClass *uc_getMetaClass(const void *) noexcept {
    return clients.type.as_meta();
}
OSObject *uc_alloc(const OSMetaClass *) noexcept { return nullptr; }

inline uintptr_t uc_owner(const void *self) noexcept {
    return reinterpret_cast<uintptr_t>(self);
}

void uc_release_bos(void *self, const char *why) noexcept {
    display::release_dual_presentation(uc_owner(self));
    display::scanout_release(uc_owner(self));
    const uint32_t n = v3d::release_owner(uc_owner(self));
    if (n) klog("[malum:gpu] %s: freed %u BO(s) left by client %p\n", why, n, self);
}

void uc_dtor_d1(void *self) noexcept {
    uc_release_bos(self, "dtor");
    if (g_uc_base_dtor) g_uc_base_dtor(self);
}

void uc_dtor_d0(void *self) noexcept {
    uc_dtor_d1(self);
    kpi_IOFreeData(self, kUcInstanceSize);
}

bool uc_initWithTask4(void *self, task_t task, void *security, uint32_t type,
                      OSDictionary *props) noexcept {
    if (!kpi_IOUserClient_initWithTask4(self, task, security, type, props)) return false;
    client_task(self) = task;
    return true;
}

IOReturn uc_clientClose(void *self) noexcept {
    uc_release_bos(self, "clientClose");
    kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

// 26B131 uses the dedicated _windowserver account for presentation.
bool window_server() noexcept {
    if (kpi_kauth_getuid() != 88u) return false;
    char name[32]{};
    kpi_proc_selfname(name, sizeof(name));
    constexpr char expected[] = "WindowServer";
    for (size_t i = 0; i < sizeof(expected); ++i)
        if (name[i] != expected[i]) return false;
    return true;
}

IOReturn uc_clientMemoryForType(void *self, uint32_t type, IOOptionBits *options,
                                IOMemoryDescriptor **memory) noexcept {
    if (!memory || !v3d::is_online()) return kIOReturnBadArgument;
    const bool plane = type == MALUM_FB_PRIMARY || type == MALUM_FB_BACK;
    if (plane && !can_access_scanout()) return kIOReturnNotPrivileged;
    bool dram = false;
    auto *md = plane ? display::retain_scanout_memory(type == MALUM_FB_BACK, dram)
                     : v3d::retain_bo_memory(type, uc_owner(self));
    if (!md) return kIOReturnNotFound;
    *memory = md;
    /* kIOMapCopybackCache (0x300) maps V3D BOs as Normal Cacheable WB RAM (SIMD memcpy-safe + fast CPU writes,
     * flushed via dc civac in SUBMIT_CL_BATCH / CACHE_SYNC); keep default for HDMI FB (0xFB00). The second
     * scanout buffer (0xFB01, RAM the display reads directly) is mapped write-combined (kIOMapWriteCombineCache)
     * so CPU-written frames reach memory without cache maintenance. */
    if (options) {
        *options = plane ? (dram ? 0x400u : 0u) : 0x300u;
    }
    return kIOReturnSuccess;
}

// A WAIT_SEQNO that did not succeed: the job, the wait and the queue at that moment.
void log_wait_failure(uint64_t seqno, uint64_t timeout_us, uint64_t waited_us, IOReturn rc, uintptr_t owner,
                      const v3d::QueueStatus &st) noexcept {
    static uint32_t logs = 0;
    const uint32_t n = __atomic_fetch_add(&logs, 1u, __ATOMIC_RELAXED);
    if (n >= 32u && (n % 256u) != 0u) return;
    v3d::QueueStatus job;
    v3d::query_queue(job, seqno, owner);
    klog("[malum:gpu] WAIT seq=%llu -> 0x%x after %lluus of %lluus: completed=%llu submitted=%llu queued=%u "
         "last_failed=%llu failed_jobs=%llu reason=%s (%u waits failed)\n",
         static_cast<unsigned long long>(seqno), static_cast<uint32_t>(rc),
         static_cast<unsigned long long>(waited_us), static_cast<unsigned long long>(timeout_us),
         static_cast<unsigned long long>(st.completed), static_cast<unsigned long long>(st.submitted),
         st.queued, static_cast<unsigned long long>(st.last_failed),
         static_cast<unsigned long long>(st.failed_jobs),
         malum_fail_name(static_cast<unsigned>(job.detail[0] & 0xffu)), n + 1u);
}

IOReturn uc_externalMethod(void *self, uint32_t selector, IOExternalMethodArguments *args,
                           IOExternalMethodDispatch *, OSObject *, void *) noexcept {
    if (!args) return kIOReturnBadArgument;
    if ((selector == MALUM_FRAMEBUFFER_VA || selector == MALUM_ACQUIRE_SCANOUT ||
         selector == MALUM_FLIP_SCANOUT) &&
        !can_access_scanout())
        return kIOReturnNotPrivileged;
    switch (selector) {
    case MALUM_GPU_INFO: { /* GET_INFO */
        if (!args->structureOutput || args->structureOutputSize < sizeof(v3d::DeviceInfo)) {
            return kIOReturnBadArgument;
        }
        v3d::DeviceInfo info{};
        v3d::query_info(info);
        mem_copy(args->structureOutput, &info, sizeof(info));
        args->structureOutputSize = sizeof(info);
        return kIOReturnSuccess;
    }
    case MALUM_SET_CLOCKS: { /* SET_CLOCKS */
        if (kpi_kauth_getuid() != 0u) return kIOReturnNotPrivileged;
        if (args->scalarInputCount != 2u || !args->scalarInput ||
            (args->scalarInput[0] | args->scalarInput[1]) > UINT32_MAX)
            return kIOReturnBadArgument;
        uint32_t actual_arm = 0, actual_v3d = 0;
        if (!mbox::set_target_clocks(static_cast<uint32_t>(args->scalarInput[0]),
                                     static_cast<uint32_t>(args->scalarInput[1]), &actual_arm, &actual_v3d))
            return kIOReturnIOError;
        if (args->scalarOutput && args->scalarOutputCount >= 2u) {
            args->scalarOutput[0] = actual_arm;
            args->scalarOutput[1] = actual_v3d;
            args->scalarOutputCount = 2u;
        }
        return kIOReturnSuccess;
    }
    case MALUM_CREATE_BUFFER:
        if (!args->scalarInput || args->scalarInputCount != 1) return kIOReturnBadArgument;
        return publish_buffer(*args, kIOReturnNoMemory, [&](auto &buffer) {
            return v3d::create_bo(args->scalarInput[0], uc_owner(self), buffer);
        });
    case MALUM_RELEASE_BUFFER: { /* FREE_BO */
        if (args->scalarInputCount != 1u || !args->scalarInput || args->scalarInput[0] > UINT32_MAX)
            return kIOReturnBadArgument;
        return v3d::destroy_bo(static_cast<uint32_t>(args->scalarInput[0]), uc_owner(self))
                   ? kIOReturnSuccess
                   : kIOReturnNotFound;
    }
    case MALUM_SUBMIT_TFU:
        return submit(*args, uc_owner(self), v3d::submit_tfu);
    case MALUM_SUBMIT_CL:
        return submit(*args, uc_owner(self), v3d::submit_cl);
    case MALUM_SUBMIT_CSD:
        return submit(*args, uc_owner(self), v3d::submit_csd);
    case MALUM_SUBMIT_BATCH:
        return submit(*args, uc_owner(self), v3d::submit_cl_batch);
    case MALUM_SUBMIT_CL2:
        return submit(*args, uc_owner(self), v3d::submit_cl_v2);
    case MALUM_SUBMIT_CSD2:
        return submit(*args, uc_owner(self), v3d::submit_csd_v2);
    case MALUM_SUBMIT_TFU2:
        return submit(*args, uc_owner(self), v3d::submit_tfu_v2);
    case MALUM_SYNC_BUFFER: { /* CACHE_SYNC */
        if (args->scalarInputCount != 1u || !args->scalarInput || args->scalarInput[0] > UINT32_MAX)
            return kIOReturnBadArgument;
        return v3d::cache_sync_bo(static_cast<uint32_t>(args->scalarInput[0]), uc_owner(self))
                   ? kIOReturnSuccess
                   : kIOReturnNotFound;
    }
    case MALUM_IMPORT_SURFACE:
        if (!args->scalarInput || args->scalarInputCount != 1u || args->scalarInput[0] > UINT32_MAX)
            return kIOReturnBadArgument;
        return publish_buffer(*args, kIOReturnNotFound, [&](auto &buffer) {
            const auto task = client_task(self);
            return v3d::import_iosurface(static_cast<uint32_t>(args->scalarInput[0]), task, uc_owner(self),
                                         buffer);
        });
    case MALUM_FRAMEBUFFER_INFO: { /* GET_FB_INFO -> [0]=framebuffer generation (HDMI hot-plug), [1]=w, [2]=h, [3]=stride, [4]=size */
        if (!args->scalarOutput || args->scalarOutputCount < 5u) return kIOReturnBadArgument;
        display::FramebufferDesc fb{};
        /* not the physical address: a generation that changes when the framebuffer is replaced */
        args->scalarOutput[0] = display::fb_snapshot(fb);
        args->scalarOutput[1] = fb.width;
        args->scalarOutput[2] = fb.height;
        args->scalarOutput[3] = fb.stride;
        args->scalarOutput[4] = fb.size;
        args->scalarOutputCount = 5u;
        return kIOReturnSuccess;
    }
    case MALUM_FRAMEBUFFER_VA:
        return publish_buffer(*args, kIOReturnNotFound, [](auto &buffer) {
            display::FramebufferDesc fb{};
            (void)display::fb_snapshot(fb);
            return v3d::get_or_map_scanout_gpu_va(0, fb.phys_addr, fb.size, buffer);
        });
    case MALUM_WAIT_SEQNO:    /* WAIT_SEQNO: scalarIn[0] = seqno, [1] = timeout_us (0 = poll) */
    case MALUM_QUERY_QUEUE: { /* QUERY_QUEUE, optionally scalarIn[0] = own seqno for its failure detail */
        v3d::QueueStatus st;
        mem_zero(&st, sizeof(st));
        bool done = true;
        uint64_t waited_us = 0;
        const bool about_job =
            selector == MALUM_QUERY_QUEUE && args->scalarInput && args->scalarInputCount == 1u;
        if (selector == MALUM_WAIT_SEQNO) {
            if (!valid_wait_input(args->scalarInput, args->scalarInputCount)) return kIOReturnBadArgument;
            const bool release = args->scalarInputCount == 3 && args->scalarInput[2] == MALUM_WAIT_RELEASE &&
                                 args->scalarInput[1] != 0;
            const uint64_t t0 = now_usec();
            done =
                v3d::wait_seqno(args->scalarInput[0], args->scalarInput[1], st, release ? uc_owner(self) : 0);
            waited_us = now_usec() - t0;
        } else {
            v3d::query_queue(st, about_job ? args->scalarInput[0] : 0u, uc_owner(self));
        }
        /* scalarOut: [0] completed, [1] submitted, [2] last_failed, [3] failed_jobs, [4] queued, [5] paired,
         * then for QUERY_QUEUE of one seqno [6..9] why it failed (v3d_jobs.h) */
        if (args->scalarOutput) {
            static_assert(uint32_t{MALUM_QUEUE_DETAIL} == uint32_t{MALUM_QUEUE_WORDS});
            const uint64_t v[MALUM_QUEUE_DETAIL_WORDS] = {
                st.completed, st.submitted, st.last_failed, st.failed_jobs, st.queued,
                st.paired,    st.detail[0], st.detail[1],   st.detail[2],   st.detail[3]};
            const uint32_t words =
                about_job ? uint32_t{MALUM_QUEUE_DETAIL_WORDS} : uint32_t{MALUM_QUEUE_WORDS};
            const uint32_t n = args->scalarOutputCount < words ? args->scalarOutputCount : words;
            for (uint32_t i = 0; i < n; ++i)
                args->scalarOutput[i] = v[i];
            args->scalarOutputCount = n;
        }
        if (selector != MALUM_WAIT_SEQNO) return kIOReturnSuccess;
        IOReturn rc = kIOReturnSuccess;
        if (!done)
            rc = args->scalarInput[0] > st.submitted ? kIOReturnBadArgument
                                                     : static_cast<IOReturn>(0xe00002d6U);
        else if (st.outcome == v3d::JobOutcome::Cancelled)
            rc = kIOReturnAborted;
        else if (st.outcome == v3d::JobOutcome::Expired)
            rc = kIOReturnNotFound;
        else if (st.outcome != v3d::JobOutcome::Succeeded)
            rc = kIOReturnIOError;
        /* a poll (timeout 0) of a running job is not a failure */
        if (rc != kIOReturnSuccess && rc != kIOReturnBadArgument && (done || args->scalarInput[1] != 0))
            log_wait_failure(args->scalarInput[0], args->scalarInput[1], waited_us, rc, uc_owner(self), st);
        return rc;
    }
    case MALUM_ACQUIRE_SCANOUT: { /* SCANOUT_ACQUIRE */
        if (args->scalarInputCount != 1u || !args->scalarInput || !args->scalarOutput ||
            args->scalarOutputCount < 4u) {
            return kIOReturnBadArgument;
        }
        uint64_t timeout_us = args->scalarInput[0];
        if (timeout_us > 200000ULL) timeout_us = 200000ULL;
        display::ScanoutBuffer buf;
        mem_zero(&buf, sizeof(buf));
        const display::ScanoutResult r = display::scanout_acquire(uc_owner(self), timeout_us, buf);
        if (r == display::ScanoutResult::kBusy) return kIOReturnBusy;
        if (r != display::ScanoutResult::kOk) return kIOReturnUnsupported;
        v3d::BoCreateResult res{};
        if (!v3d::get_or_map_scanout_gpu_va(buf.index, buf.phys, buf.size, res)) {
            display::scanout_release(uc_owner(self));
            return kIOReturnNoMemory;
        }
        args->scalarOutput[0] = buf.index;
        args->scalarOutput[1] = res.gpu_va;
        args->scalarOutput[2] = buf.size;
        args->scalarOutput[3] = buf.front;
        if (args->scalarOutputCount >= 5u) {
            args->scalarOutput[4] = res.handle;
            args->scalarOutputCount = 5u;
        } else {
            args->scalarOutputCount = 4u;
        }
        return kIOReturnSuccess;
    }
    case MALUM_FLIP_SCANOUT: { /* SCANOUT_FLIP */
        if (args->scalarInputCount != 1u || !args->scalarInput || args->scalarInput[0] > UINT32_MAX)
            return kIOReturnBadArgument;
        uint32_t frame = 0u;
        const display::ScanoutResult r =
            display::scanout_flip(uc_owner(self), static_cast<uint32_t>(args->scalarInput[0]), &frame);
        if (args->scalarOutput && args->scalarOutputCount >= 1u) {
            args->scalarOutput[0] = frame;
            args->scalarOutputCount = 1u;
        }
        switch (r) {
        case display::ScanoutResult::kOk:
            return kIOReturnSuccess;
        case display::ScanoutResult::kBusy:
            return kIOReturnBusy;
        case display::ScanoutResult::kBadState:
            return kIOReturnBadArgument;
        default:
            return kIOReturnUnsupported;
        }
    }
    case MALUM_ENABLE_DISPLAY_SWAPS: { /* ENABLE_DISPLAY_SWAPS, version 2 */
        if (args->scalarInputCount != 1u || !args->scalarInput || args->scalarInput[0] != 2u ||
            !args->scalarOutput || args->scalarOutputCount < 1u) {
            return kIOReturnBadArgument;
        }
        // The negotiated route is owned by the WindowServer task, not by applications.
        if (!window_server()) return kIOReturnNotPrivileged;
        const auto task = client_task(self);
        const IOReturn rc = display::enable_dual_presentation(task, uc_owner(self));
        if (rc == kIOReturnSuccess) {
            args->scalarOutput[0] = 2u;
            args->scalarOutputCount = 1u;
        }
        return rc;
    }
    case MALUM_REGISTER_SCANOUT_CONVERSION: { /* REGISTER_SCANOUT_CONVERSION(surface id, BGRA BO, bytes per row) */
        if (args->scalarInputCount != 3u || !args->scalarInput) return kIOReturnBadArgument;
        const auto *input = args->scalarInput;
        if ((input[0] | input[1] | input[2]) > 0xffffffffu) return kIOReturnBadArgument;
        const auto task = client_task(self);
        const auto owner = uc_owner(self);
        if (!display::owns_dual_presentation(task, owner)) return kIOReturnUnsupported;
        display::direct_forget(static_cast<uint32_t>(input[0]));
        return v3d::register_scanout_conversion(static_cast<uint32_t>(input[0]), task, owner,
                                                static_cast<uint32_t>(input[1]),
                                                static_cast<uint32_t>(input[2]))
                   ? kIOReturnSuccess
                   : kIOReturnBadArgument;
    }
    case MALUM_DIRECT_SCANOUT: { /* DIRECT_SCANOUT: (0, surface, width, height, pitch) -> index, gpu va, size, handle
                     *                 (1, surface, index[, seqno]): drawn, or being drawn by that job.
                     *                 (2, surface, index): given up. Bit 8 requests a full redraw after history loss. */
        const auto *in = args->scalarInput;
        if (!valid_direct_input(in, args->scalarInputCount)) return kIOReturnBadArgument;
        const auto task = client_task(self);
        const auto owner = uc_owner(self);
        const auto sid = static_cast<uint32_t>(in[1]);
        if (in[0] == 1u || in[0] == 2u) {
            return display::direct_finish(task, owner, sid, static_cast<uint32_t>(in[2]), in[0] == 1u,
                                          args->scalarInputCount > 3u ? in[3] : 0ULL)
                       ? kIOReturnSuccess
                       : kIOReturnUnsupported;
        }
        if (!args->scalarOutput || args->scalarOutputCount < 4u) {
            return kIOReturnBadArgument;
        }
        display::ScanoutBuffer buf;
        mem_zero(&buf, sizeof(buf));
        bool lost = false;
        const auto r =
            display::direct_acquire(task, owner, sid, static_cast<uint32_t>(in[2]),
                                    static_cast<uint32_t>(in[3]), static_cast<uint32_t>(in[4]), buf, lost);
        if (r == display::ScanoutResult::kBusy) return kIOReturnBusy;
        if (r != display::ScanoutResult::kOk) return kIOReturnUnsupported;
        v3d::BoCreateResult res{};
        if (!v3d::get_or_map_scanout_gpu_va(buf.index, buf.phys, buf.size, res)) {
            (void)display::direct_finish(task, owner, sid, buf.index, false, 0ULL);
            return kIOReturnNoMemory;
        }
        args->scalarOutput[0] = buf.index | (lost ? 0x100u : 0u);
        args->scalarOutput[1] = res.gpu_va;
        args->scalarOutput[2] = buf.size;
        args->scalarOutput[3] = res.handle;
        args->scalarOutputCount = 4u;
        return kIOReturnSuccess;
    }
        default:
            return kIOReturnUnsupported;
    }
}

/* =========================================================================
 * RavynV3DAccelerator IOService virtual methods
 * ========================================================================= */
const OSMetaClass *svc_getMetaClass(const void *) noexcept {
    return accelerator.type.as_meta();
}
OSObject *svc_alloc(const OSMetaClass *) noexcept { return nullptr; }
void svc_dtor_noop(void *) noexcept {}

IOReturn svc_newUserClient5(void *self, task_t owning_task, void *security_id, uint32_t type,
                            OSDictionary *properties, IOUserClient **handler) noexcept {
    if (!owning_task || type != 0u) return kIOReturnBadArgument;
    return clients.open(static_cast<IOService *>(self), handler, [&](IOService *client) {
        return uc_initWithTask4(client, owning_task, security_id, type, properties);
    });
}

IOReturn svc_newUserClient4(void *self, task_t owning_task, void *security_id, uint32_t type,
                            IOUserClient **handler) noexcept {
    return svc_newUserClient5(self, owning_task, security_id, type, nullptr, handler);
}

struct AcceleratorBase {
    const OSMetaClass *meta;
    const uint64_t *table;
    uint32_t slots;
    decltype(&kpi_IOGPU_ctor) construct;
};

AcceleratorBase accelerator_base() noexcept {
    const int status = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    if (!status && *reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOGPU))
        return {&kpi_gMetaClass_IOGPU, kpi_vtable_IOGPU, kpi::kVtableSlotsIOGPU, kpi_IOGPU_ctor};
    return {&kpi_gMetaClass_IOAccelerator, kpi_vtable_IOAccelerator, kpi::kVtableSlotsIOAccelerator,
            kpi_IOAccelerator_ctor};
}

bool define_classes(const OSMetaClass *base_meta, bool &hasNode) noexcept {
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    hasNode =
        profilerNode.type.init("RavynPi5SGXNode", &kpi_gMetaClass_IOService, kSgxInstanceSize, svc_alloc);
    if (!clients.type.init("IOAccelV3DUserClient", &kpi_gMetaClass_IOUserClient, kUcInstanceSize, uc_alloc) ||
        !accelerator.type.init("RavynV3DAccelerator", base_meta, kSvcInstanceSize, svc_alloc)) {
        if (mod) kpi_OSMetaClass_postModLoad(mod);
        klog("[malum:gpu] failed to init OSMetaClass\n");
        return false;
    }
    if (mod) kpi_OSMetaClass_postModLoad(mod);

    return clients.prepare(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient, [](auto *methods) {
        g_uc_base_dtor = reinterpret_cast<DtorFn>(methods[kpi::kSlotDtorD1]);
        set_vslot(methods, kpi::kSlotDtorD1, uc_dtor_d1);
        set_vslot(methods, kpi::kSlotDtorD0, uc_dtor_d0);
        set_vslot(methods, kpi::kSlotGetMetaClass, uc_getMetaClass);
        set_vslot(methods, kpi::kSlotUCInitWithTask4, uc_initWithTask4);
        set_vslot(methods, kpi::kSlotUCClientClose, uc_clientClose);
        set_vslot(methods, kpi::kSlotUCClientMemoryForType, uc_clientMemoryForType);
        set_vslot(methods, kpi::kSlotUCExternalMethod, uc_externalMethod);
    });
}

template <class Meta> void permanent_methods(uint64_t *methods, Meta meta) noexcept {
    set_vslot(methods, kpi::kSlotDtorD1, svc_dtor_noop);
    set_vslot(methods, kpi::kSlotDtorD0, svc_dtor_noop);
    set_vslot(methods, kpi::kSlotGetMetaClass, meta);
}

void describe_gpu(IOService *svc, const v3d::DeviceInfo &gpu) noexcept {
    kpi_IORegistryEntry_setName(svc, "RavynV3DAccelerator", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "RavynV3DAccelerator");
    kpi_IORegistryEntry_setPropStr(svc, "IOMatchCategory", "IOAccelerator");
    kpi_IORegistryEntry_setPropStr(svc, "IOUserClientClass", "IOAccelV3DUserClient");
    kpi_IORegistryEntry_setPropStr(svc, "MetalPluginName", "RavynV3DMetal");
    kpi_IORegistryEntry_setPropStr(svc, "MetalPluginClassName", "RavynV3DMTLDevice");
    /* No IOGLBundleName / IOGLESBundleName: OpenGL's gfxInitializeLibrary loads the bundle a
     * service names, and Apple's GL-on-Metal renderers only run on AMD, NVIDIA, Intel or Apple
     * GPUs of family Apple5 or later (AppleMetalOpenGLRenderer GLDDeviceRec::initWithDisplayMask
     * asserts "Unknown GPU!!" otherwise - Photo Booth / ImageKit's CGLQueryRendererInfo aborted on
     * the V3D application device). V3D has no OpenGL driver, so OpenGL uses its software
     * renderer, as for any accelerator without one. */
    const char *model = "Broadcom VideoCore VII";
    if (gpu.ver == 71u && gpu.iprev == 7u) model = "Broadcom VideoCore VII (V3D 7.1.7)";
    if (gpu.ver == 71u && gpu.iprev == 10u) model = "Broadcom VideoCore VII (V3D 7.1.10)";
    kpi_IORegistryEntry_setPropStr(svc, "model", model);
    kpi_IORegistryEntry_setPropU64(svc, "IOAccelRevision", 2ULL, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "IOAcceleratorTypes", 1ULL, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "GPUCoreCount", gpu.total_qpus, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "gpu-core-count", gpu.total_qpus, 32u);
    if (gpu.v3d_max_hz) kpi_IORegistryEntry_setPropU64(svc, "V3DMaxClockHz", gpu.v3d_max_hz, 32u);
}

bool publish_node(IOService *node, IOService *parent) noexcept {
    if (!kpi_IOService_attach(node, parent)) return false;
    if (!kpi_IOService_start(node, parent)) {
        kpi_IOService_detach(node, parent);
        klog("[malum:gpu] registry node start failed\n");
        return false;
    }
    kpi_IOService_registerService(node, 0);
    return true;
}

// SPDisplaysReporter looks up an sgx parent by name and reads its child's properties.
IOService *profiler_parent(IOService *resources, uint32_t cores) noexcept {
    if (!profilerNode.prepare(kpi_vtable_IOService, kpi::kVtableSlotsIOService,
                              [](auto *m) { permanent_methods(m, sgx_getMetaClass); }))
        return resources;
    auto *sgx = profilerNode.create(kpi_IOService_ctor);
    if (!sgx || !kpi_IOService_init(sgx, nullptr)) return resources;
    kpi_IORegistryEntry_setName(sgx, "sgx", nullptr);
    kpi_IORegistryEntry_setPropStr(sgx, "IOClass", "RavynPi5SGXNode");
    kpi_IORegistryEntry_setPropStr(sgx, "device_type", "sgx");
    kpi_IORegistryEntry_setPropU64(sgx, "gpu-core-count", cores, 32u);
    const uint32_t phandle = 0x56334401u;
    if (OSData *ph = kpi_OSData_withBytes(&phandle, sizeof(phandle))) {
        kpi_IORegistryEntry_setPropObj(sgx, "AAPL,phandle", reinterpret_cast<OSObject *>(ph));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(ph));
    }
    return publish_node(sgx, resources) ? sgx : resources;
}

IOService *publish_accelerator() noexcept {
    const auto base = accelerator_base();
    bool hasNode = false;
    if (!define_classes(base.meta, hasNode)) return nullptr;
    if (!accelerator.prepare(base.table, base.slots, [](auto *m) {
            permanent_methods(m, svc_getMetaClass);
            set_vslot(m, kpi::kSlotNewUserClient4, svc_newUserClient4);
            set_vslot(m, kpi::kSlotNewUserClient5, svc_newUserClient5);
        }))
        return nullptr;
    auto *svc = accelerator.create(base.construct);
    if (!svc || !kpi_IOService_init(svc, nullptr)) return nullptr;
    v3d::DeviceInfo gpu{};
    v3d::query_info(gpu);
    describe_gpu(svc, gpu);
    auto *resources = kpi_IOService_getResourceService();
    if (!resources) return nullptr;
    auto *parent = hasNode ? profiler_parent(resources, gpu.total_qpus) : resources;
    return publish_node(svc, parent) ? svc : nullptr;
}

} // namespace

bool can_access_scanout() noexcept {
    return kpi_kauth_getuid() == 0u || window_server();
}

bool register_service() noexcept {
    return v3d::is_online() && live.install(publish_accelerator);
}

void update_perf_stats() noexcept {
    if (!live.current()) return;
    static uint64_t prev_us = 0;
    const uint64_t now = now_usec();
    if (now <= prev_us) return;
    const uint64_t elapsed_us = prev_us ? now - prev_us : 0ULL;
    prev_us = now;
    static v3d::PerfStats s_prev{};
    v3d::PerfStats cur{};
    v3d::query_perf_stats(cur);

    const uint64_t d_cl = (cur.cl_us >= s_prev.cl_us) ? (cur.cl_us - s_prev.cl_us) : 0ULL;
    const uint64_t d_csd = (cur.csd_us >= s_prev.csd_us) ? (cur.csd_us - s_prev.csd_us) : 0ULL;
    const uint64_t d_tfu = (cur.tfu_us >= s_prev.tfu_us) ? (cur.tfu_us - s_prev.tfu_us) : 0ULL;
    s_prev = cur;

    auto pct = [elapsed_us](uint64_t busy_us) noexcept -> uint64_t {
        if (!elapsed_us) return 0ULL; // registration captures the baseline
        const uint64_t v = (busy_us * 100ULL) / elapsed_us;
        return (v > 100ULL) ? 100ULL : v;
    };
    // d_cl combines binning and rendering. Both estimates below include that time,
    // so adding renderer and tiler percentages would count it twice.
    const uint64_t dev_pct = pct(d_cl + d_csd + d_tfu);
    const uint64_t ren_pct = pct(d_cl + d_csd);
    const uint64_t til_pct = pct(d_cl + d_tfu);

    const auto display_stats = display::primary_scanout_stats();
    auto *dict = kpi_OSDictionary_withCapacity(37u);
    if (!dict) return;
    auto put_u64 = [dict](const char *key, uint64_t val) noexcept {
        if (OSObject *n = kpi_OSNumber_withNumber(val, 64u)) {
            kpi_OSDictionary_setObject(dict, key, n);
            kpi_OSObject_release(n);
        }
    };
    put_u64("Device Utilization %", dev_pct);
    put_u64("Renderer Utilization %", ren_pct);
    put_u64("Tiler Utilization %", til_pct);
    put_u64("In use system memory", cur.alloc_bytes);
    put_u64("Alloc system memory", cur.alloc_bytes);
    put_u64("In use system memory (driver)", cur.alloc_bytes);
    put_u64("MalumPrimaryFlipsArmed", display_stats.armed);
    put_u64("MalumPrimaryFlipsConfirmed", display_stats.confirmed);
    put_u64("MalumPrimaryFlipsUncertain", display_stats.uncertain);
    const auto &p = display_stats.presentation;
    put_u64("MalumPrimaryCopiesRejected", p.rejected);
    put_u64("MalumPrimaryCopiesStarted", p.copies);
    put_u64("MalumPrimaryPresentationFailures", p.failures);
    put_u64("MalumPrimaryExpired", p.expired);
    put_u64("MalumPrimarySuperseded", p.superseded);
    put_u64("MalumPrimaryEarlySwaps", p.early);
    put_u64("MalumPrimaryEarlySuperseded", p.early_superseded);
    put_u64("MalumPrimaryOtherHeld", p.other_held);
    put_u64("MalumPrimaryInvalidTarget", p.rejection.invalid);
    put_u64("MalumPrimaryMissingSurface", p.rejection.missing);
    put_u64("MalumPrimaryUnsupportedSource", p.rejection.unsupported);
    put_u64("MalumPrimaryNoConversion", p.rejection.unconverted);
    put_u64("MalumPrimaryBeforeAcquire", p.rejection.before_acquire);
    put_u64("MalumPrimaryMappingFailed", p.rejection.mapping);
    put_u64("MalumPrimaryRejectPresentUs", p.rejection.present_us);
    put_u64("MalumPrimaryRejectAcquireUs", p.rejection.acquire_us);
    put_u64("MalumPrimaryRejectHardwareUs", p.rejection.hardware_us);
    put_u64("MalumPrimaryRejectBuffersUs", p.rejection.buffers_us);
    put_u64("MalumPrimaryRejectResolveUs", p.rejection.resolve_us);
    put_u64("recoveryCount", cur.recoveries);
    put_u64("V3DFailedResetCount", cur.failed_resets);
    put_u64("V3DMmuFaultJobs", cur.mmu_fault_jobs);
    put_u64("V3DTimeoutJobs", cur.timeout_jobs);
    put_u64("V3DLastFailure", cur.last_failure); /* QUERY_QUEUE word [6] */
    put_u64("V3DSoftMmuFaults", cur.soft_faults);
    put_u64("V3DSoftMmuFaultJobs", cur.soft_fault_jobs);
    put_u64("V3DSoftMmuMutedJobs", cur.soft_muted_jobs);
    put_u64("V3DLateRclJobs", cur.late_rcl_jobs);
    kpi_IORegistryEntry_setPropObj(live.current(), "PerformanceStatistics",
                                   reinterpret_cast<OSObject *>(dict));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(dict));
}

}  // namespace ravyn::v3d_svc
