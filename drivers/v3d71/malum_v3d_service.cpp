/* IOKit IOAccelerator service (`MalumV3DAccelerator`) & Sandbox-compatible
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

namespace malum::v3d_svc {

namespace {

inline constexpr uint32_t kSgxInstanceSize = 0x180u;
inline constexpr uint32_t kSvcInstanceSize = 0x400u;
inline constexpr uint32_t kUcInstanceSize = 0x200u;
inline constexpr uint32_t kUcTaskOffset = 0x180u;

ServiceClass<kSgxInstanceSize> profilerNode{};
ServiceClass<kSgxInstanceSize> scaler{};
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
const OSMetaClass *scaler_getMetaClass(const void *) noexcept {
    return scaler.type.as_meta();
}

/* =========================================================================
 * IOAccelV3DUserClient virtual methods
 * ========================================================================= */
const OSMetaClass *uc_getMetaClass(const void *) noexcept {
    return clients.type.as_meta();
}
OSObject *uc_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}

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

bool uc_initWithTask4(void *self, task_t task, void *security, uint32_t type, OSDictionary *props) noexcept {
    if (!kpi_IOUserClient_initWithTask4(self, task, security, type, props)) return false;
    client_task(self) = task;
    return true;
}

/* GPU time per client, for its AppUsage property (Activity Monitor's GPU columns). A client is listed from
 * the moment it is open until clientClose, so a listed one always holds references of its own and may be
 * retained under usage_lock. */
struct ClientUsage {
    uintptr_t owner;
    uint64_t gpu_us, last_us;
    bool changed;
};
constexpr uint32_t kUsageClients = 64u;
ClientUsage *usage = nullptr;
IOLock *usage_lock = nullptr;

// Turns the entry of `from` (0: a free one) into one of `to`: a client that comes or goes starts at no time,
// one that stays (`to` is `from`) gets `busy_us` more. A full table loses the client.
void usage_update(uintptr_t from, uintptr_t to, uint64_t busy_us) noexcept {
    if (!usage) return;
    const uint64_t now = now_usec();
    kpi_IOLockLock(usage_lock);
    for (uint32_t i = 0; i < kUsageClients; ++i) {
        auto &u = usage[i];
        if (u.owner != from) continue;
        u = {to, from == to ? u.gpu_us + busy_us : 0ULL, now, busy_us != 0ULL};
        break;
    }
    kpi_IOLockUnlock(usage_lock);
}

void publish_usage() noexcept {
    for (uint32_t i = 0; usage && i < kUsageClients; ++i) {
        kpi_IOLockLock(usage_lock);
        const ClientUsage now = usage[i];
        auto *client = reinterpret_cast<IOService *>(now.owner);
        usage[i].changed = false;
        if (now.changed) kpi_OSObject_retain(reinterpret_cast<const OSObject *>(client));
        kpi_IOLockUnlock(usage_lock);
        if (!now.changed) continue;
        // The array, its one dictionary, and that dictionary's three values.
        OSObject *const o[5] = {kpi_OSArray_withCapacity(1u), kpi_OSDictionary_withCapacity(3u),
                                kpi_OSString_withCString("Metal"),
                                kpi_OSNumber_withNumber(now.gpu_us * 1000ULL, 64u),
                                kpi_OSNumber_withNumber(now.last_us * 1000ULL, 64u)};
        if (o[0] && o[1] && o[2] && o[3] && o[4]) {
            kpi_OSDictionary_setObject(o[1], "API", o[2]);
            kpi_OSDictionary_setObject(o[1], "accumulatedGPUTime", o[3]); // both in ns
            kpi_OSDictionary_setObject(o[1], "lastSubmittedTime", o[4]);
            kpi_OSArray_setObject(o[0], o[1]);
            kpi_IORegistryEntry_setPropObj(client, "AppUsage", o[0]);
        }
        for (const OSObject *object : o)
            if (object) kpi_OSObject_release(object);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(client));
    }
}

IOReturn uc_clientClose(void *self) noexcept {
    usage_update(uc_owner(self), 0u, 0ULL);
    uc_release_bos(self, "clientClose");
    kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

/* Optional first input of the framebuffer queries. */
uint32_t requested_display(const IOExternalMethodArguments &args) noexcept {
    return args.scalarInput && args.scalarInputCount && args.scalarInput[0] == 1u ? 1u : 0u;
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
    const bool plane = type >= MALUM_FB_PRIMARY && type <= MALUM_FB_LAST;
    if (plane && !can_access_scanout()) return kIOReturnNotPrivileged;
    bool dram = false;
    const uint32_t which = type - MALUM_FB_PRIMARY;
    auto *md = plane ? display::retain_scanout_memory(which / MALUM_DISPLAY_BUFFERS,
                                                      which % MALUM_DISPLAY_BUFFERS, dram)
                     : v3d::retain_bo_memory(type, uc_owner(self));
    if (!md) return kIOReturnNotFound;
    *memory = md;
    /* kIOMapCopybackCache maps V3D BOs as Normal Cacheable WB RAM (SIMD memcpy-safe + fast CPU writes,
     * flushed via dc civac in SUBMIT_CL_BATCH / CACHE_SYNC); keep default for HDMI FB (0xFB00). The other
     * scanout buffers (0xFB01..0xFB07, RAM the display reads directly) are mapped write-combined
     * (kIOMapWriteCombineCache) so CPU-written frames reach memory without cache maintenance. */
    if (options) {
        *options = plane ? (dram ? kIOMapWriteCombineCache : 0u) : kIOMapCopybackCache;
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
    selector = malum_plain_method(selector);
    if ((selector == MALUM_FRAMEBUFFER_VA || selector == MALUM_ACQUIRE_SCANOUT ||
         selector == MALUM_FLIP_SCANOUT) &&
        !can_access_scanout())
        return kIOReturnNotPrivileged;
    // A synchronous job hands back how long it ran. Queued ones are charged by the queue's thread.
    const auto charged = [&](IOReturn ret) __attribute__((noinline)) noexcept {
        if (ret == kIOReturnSuccess && args->scalarOutput && args->scalarOutputCount)
            charge_client(uc_owner(self), args->scalarOutput[0]);
        return ret;
    };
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
        return charged(submit(*args, uc_owner(self), v3d::submit_tfu));
    case MALUM_SUBMIT_CL:
        return charged(submit(*args, uc_owner(self), v3d::submit_cl));
    case MALUM_SUBMIT_CSD:
        return charged(submit(*args, uc_owner(self), v3d::submit_csd));
    case MALUM_SUBMIT_BATCH:
        return charged(submit(*args, uc_owner(self), v3d::submit_cl_batch));
    case MALUM_SUBMIT_CL2:
        return submit(*args, uc_owner(self), v3d::submit_cl_v2);
    case MALUM_SUBMIT_CSD2:
        return submit(*args, uc_owner(self), v3d::submit_csd_v2);
    case MALUM_SUBMIT_TFU2:
        return submit(*args, uc_owner(self), v3d::submit_tfu_v2);
    case MALUM_SYNC_BUFFER: { /* CACHE_SYNC */
        const bool range = args->scalarInputCount == 3u;
        if ((args->scalarInputCount != 1u && !range) || !args->scalarInput ||
            args->scalarInput[0] > UINT32_MAX || (range && !args->scalarInput[2]))
            return kIOReturnBadArgument;
        return v3d::cache_sync_bo(static_cast<uint32_t>(args->scalarInput[0]), uc_owner(self),
                                  range ? args->scalarInput[1] : 0u, range ? args->scalarInput[2] : 0u)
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
    case MALUM_FRAMEBUFFER_INFO: { /* GET_FB_INFO([display]) -> [0]=framebuffer generation (HDMI hot-plug), [1]=w, [2]=h, [3]=stride, [4]=size */
        if (!args->scalarOutput || args->scalarOutputCount < 5u) return kIOReturnBadArgument;
        display::FramebufferDesc fb{};
        /* not the physical address: a generation that changes when the framebuffer is replaced */
        args->scalarOutput[0] = display::fb_snapshot(fb, requested_display(*args));
        args->scalarOutput[1] = fb.width;
        args->scalarOutput[2] = fb.height;
        args->scalarOutput[3] = fb.stride;
        args->scalarOutput[4] = fb.size;
        if (args->scalarOutputCount > 5u) args->scalarOutput[5] = fb.hdr_white;
        args->scalarOutputCount = args->scalarOutputCount > 5u ? 6u : 5u;
        return kIOReturnSuccess;
    }
    case MALUM_FRAMEBUFFER_VA:
        return publish_buffer(*args, kIOReturnNotFound, [&](auto &buffer) {
            const uint32_t which = requested_display(*args);
            display::FramebufferDesc fb{};
            (void)display::fb_snapshot(fb, which);
            return v3d::get_or_map_scanout_gpu_va(which, 0, fb.phys_addr, fb.size, buffer);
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
    case MALUM_ACQUIRE_SCANOUT: { /* SCANOUT_ACQUIRE: timeout_us[, buffers the client can map (2..4)] */
        if (args->scalarInputCount < 1u || args->scalarInputCount > 2u || !args->scalarInput ||
            !args->scalarOutput || args->scalarOutputCount < 4u) {
            return kIOReturnBadArgument;
        }
        const uint64_t buffers = args->scalarInputCount > 1u ? args->scalarInput[1] : 2u;
        if (buffers < 2u || buffers > MALUM_DISPLAY_BUFFERS) return kIOReturnBadArgument;
        uint64_t timeout_us = args->scalarInput[0];
        if (timeout_us > 200000ULL) timeout_us = 200000ULL;
        display::ScanoutBuffer buf;
        mem_zero(&buf, sizeof(buf));
        const display::ScanoutResult r =
            display::scanout_acquire(uc_owner(self), timeout_us, buf, static_cast<uint32_t>(buffers));
        if (r == display::ScanoutResult::kBusy) return kIOReturnBusy;
        if (r != display::ScanoutResult::kOk) return kIOReturnUnsupported;
        v3d::BoCreateResult res{};
        if (!v3d::get_or_map_scanout_gpu_va(0, buf.index, buf.phys, buf.size, res)) {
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
    case MALUM_DIRECT_SCANOUT: { /* DIRECT_SCANOUT: (0, surface, width, height, pitch[, display]) -> index, gpu va, size, handle
                     *                 (3, ...): as 0, for a driver that maps all MALUM_DISPLAY_BUFFERS buffers
                     *                 (1, surface, index[, seqno, display]): drawn, or being drawn by that job.
                     *                 (2, surface, index[, 0, display]): given up.
                     *                 (4, surface, 0) -> the display its next picture can be drawn to, 2: none.
                     * Bit 8 of the index requests a full redraw after history loss. */
        const auto *in = args->scalarInput;
        if (!valid_direct_input(in, args->scalarInputCount)) return kIOReturnBadArgument;
        const auto task = client_task(self);
        const auto owner = uc_owner(self);
        const auto sid = static_cast<uint32_t>(in[1]);
        if (in[0] == 1u || in[0] == 2u) {
            return display::direct_finish(
                       task, owner, args->scalarInputCount > 4u ? static_cast<uint32_t>(in[4]) : 0u, sid,
                       static_cast<uint32_t>(in[2]), in[0] == 1u, args->scalarInputCount > 3u ? in[3] : 0ULL)
                       ? kIOReturnSuccess
                       : kIOReturnUnsupported;
        }
        if (in[0] == 4u) {
            if (!args->scalarOutput || args->scalarOutputCount < 1u) return kIOReturnBadArgument;
            args->scalarOutput[0] = display::direct_display(task, owner, sid);
            args->scalarOutputCount = 1u;
            return kIOReturnSuccess;
        }
        if (!args->scalarOutput || args->scalarOutputCount < 4u) {
            return kIOReturnBadArgument;
        }
        // An older driver names no display and draws for the first one only.
        const bool named = args->scalarInputCount > 5u;
        if (!named && display::direct_display(task, owner, sid) != 0u) return kIOReturnUnsupported;
        const uint32_t which = named ? static_cast<uint32_t>(in[5]) : 0u;
        display::ScanoutBuffer buf;
        mem_zero(&buf, sizeof(buf));
        bool lost = false;
        const auto r = display::direct_acquire(task, owner, which, sid, static_cast<uint32_t>(in[2]),
                                               static_cast<uint32_t>(in[3]), static_cast<uint32_t>(in[4]),
                                               buf, lost, in[0] == 3u ? uint32_t{MALUM_DISPLAY_BUFFERS} : 2u);
        if (r == display::ScanoutResult::kBusy) return kIOReturnBusy;
        if (r != display::ScanoutResult::kOk) return kIOReturnUnsupported;
        v3d::BoCreateResult res{};
        if (!v3d::get_or_map_scanout_gpu_va(which, buf.index, buf.phys, buf.size, res)) {
            (void)display::direct_finish(task, owner, which, sid, buf.index, false, 0ULL);
            return kIOReturnNoMemory;
        }
        args->scalarOutput[0] =
            buf.index | (lost ? 0x100u : 0u) | (static_cast<uint64_t>(buf.hdr_white) << 16);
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
 * MalumV3DAccelerator IOService virtual methods
 * ========================================================================= */
const OSMetaClass *svc_getMetaClass(const void *) noexcept {
    return accelerator.type.as_meta();
}
OSObject *svc_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void svc_dtor_noop(void *) noexcept {}

IOReturn svc_newUserClient5(void *self, task_t owning_task, void *security_id, uint32_t type,
                            OSDictionary *properties, IOUserClient **handler) noexcept {
    if (!owning_task || type != 0u) return kIOReturnBadArgument;
    const IOReturn ret = clients.open(static_cast<IOService *>(self), handler, [&](IOService *client) {
        return uc_initWithTask4(client, owning_task, security_id, type, properties);
    });
    if (ret == kIOReturnSuccess) usage_update(0u, uc_owner(*handler), 0ULL);
    return ret;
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

bool define_classes(const OSMetaClass *base_meta, bool &hasNode, bool &hasScaler) noexcept {
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    hasNode =
        profilerNode.type.init("MalumPi5SGXNode", &kpi_gMetaClass_IOService, kSgxInstanceSize, svc_alloc);
    hasScaler = scaler.type.init("AppleM2ScalerParavirtDriver", &kpi_gMetaClass_IOService, kSgxInstanceSize,
                                 svc_alloc);
    if (!clients.type.init("IOAccelV3DUserClient", &kpi_gMetaClass_IOUserClient, kUcInstanceSize, uc_alloc) ||
        !accelerator.type.init("MalumV3DAccelerator", base_meta, kSvcInstanceSize, svc_alloc)) {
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
    kpi_IORegistryEntry_setName(svc, "MalumV3DAccelerator", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "MalumV3DAccelerator");
    kpi_IORegistryEntry_setPropStr(svc, "IOMatchCategory", "IOAccelerator");
    kpi_IORegistryEntry_setPropStr(svc, "IOUserClientClass", "IOAccelV3DUserClient");
    kpi_IORegistryEntry_setPropStr(svc, "MetalPluginName", "MalumV3DMetal");
    kpi_IORegistryEntry_setPropStr(svc, "MetalPluginClassName", "MalumV3DMTLDevice");
    /* No IOGLBundleName / IOGLESBundleName until MalumV3DMetal implements the full paired
     * Pectin 0235b232 OpenGL/OpenCL Metal support (supportsFamily: Apple7 for
     * AppleMetalOpenGLRenderer, wired rv_function_air, removal of dummy newFunctionWithGL*IR:
     * stubs, texture isComplete/isWriteComplete/waitUntilComplete, and OpenGL/OpenCL encoder
     * state). Publishing IOGLBundleName without that Metal-plugin support causes
     * AppleMetalOpenGLRenderer GLDDeviceRec::initWithDisplayMask to hit
     * MTLReleaseAssertionFailure ("Unknown GPU!!") -> SIGABRT during CGLQueryRendererInfo
     * (e.g. Safari/WebKit startup prewarm, Photo Booth, ImageKit). Metal, CoreAnimation, and
     * WindowServer remain hardware-accelerated via MetalPluginName="MalumV3DMetal"; ordinary 2D
     * Safari web rendering works when kern.hv_vmm_present is truthful (WebGL/WebGPU are not
     * claimed). OpenGL uses Apple's software renderer cleanly. */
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
    kpi_IORegistryEntry_setPropStr(sgx, "IOClass", "MalumPi5SGXNode");
    kpi_IORegistryEntry_setPropStr(sgx, "device_type", "sgx");
    kpi_IORegistryEntry_setPropU64(sgx, "gpu-core-count", cores, 32u);
    const uint32_t phandle = 0x56334401u;
    if (OSData *ph = kpi_OSData_withBytes(&phandle, sizeof(phandle))) {
        kpi_IORegistryEntry_setPropObj(sgx, "AAPL,phandle", reinterpret_cast<OSObject *>(ph));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(ph));
    }
    return publish_node(sgx, resources) ? sgx : resources;
}

/* QuartzCore offers HDR modes only on a Mac whose scaler processes HDR, which it looks up by this name in a
 * virtual machine. This one only says so and cannot be opened; MalumMetal keeps HDR work on the GPU.
 * Ported from Pectin (8faf196d, MIT). */
void publish_scaler(IOService *resources) noexcept {
    if (!scaler.prepare(kpi_vtable_IOService, kpi::kVtableSlotsIOService,
                        [](auto *m) { permanent_methods(m, scaler_getMetaClass); }))
        return;
    auto *node = scaler.create(kpi_IOService_ctor);
    if (!node || !kpi_IOService_init(node, nullptr)) return;
    kpi_IORegistryEntry_setName(node, "AppleM2ScalerParavirtDriver", nullptr);
    if (OSObject *can = kpi_OSDictionary_withCapacity(1u)) {
        kpi_OSDictionary_setObject(can, "IOSurfaceAcceleratorCapabilitiesHDR",
                                   kpi_OSBoolean_withBoolean(true));
        kpi_IORegistryEntry_setPropObj(node, "IOSurfaceAcceleratorCapabilitiesDict",
                                       reinterpret_cast<OSObject *>(can));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(can));
    }
    (void)publish_node(node, resources);
}

IOService *publish_accelerator() noexcept {
    usage_lock = kpi_IOLockAlloc();
    if (void *table = usage_lock ? kpi_IOMallocData(kUsageClients * sizeof(ClientUsage)) : nullptr) {
        mem_zero(table, kUsageClients * sizeof(ClientUsage));
        usage = static_cast<ClientUsage *>(table);
    }
    const auto base = accelerator_base();
    bool hasNode = false, hasScaler = false;
    if (!define_classes(base.meta, hasNode, hasScaler)) return nullptr;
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
    if (hasScaler) publish_scaler(resources);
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

    const auto display_stats = display::scanout_stats(0u), second_stats = display::scanout_stats(1u);
    auto *dict = kpi_OSDictionary_withCapacity(112u);
    if (!dict) return;
    // Kept out of line: it is called for each of the keys below, and kext code space is short.
    auto put_u64 = [dict](const char *key, uint64_t val) __attribute__((noinline)) noexcept {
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
    put_u64("V3DBuffers", cur.live_buffers);
    put_u64("V3DBufferFailures", cur.buffer_failures);
    put_u64("V3DBuffersCleared", cur.cleared_buffers);
    put_u64("V3DBuffersClearedBytes", cur.cleared_bytes);
    put_u64("V3DBuffersClearUs", cur.clear_us);
    put_u64("V3DBuffersUncached", cur.buffers_uncached);
    put_u64("V3DAddressBytes", cur.va_bytes);
    put_u64("V3DAddressHoles", cur.va_holes);
    put_u64("V3DAddressLostBytes", cur.va_lost_bytes);
    // Totals: a measurement takes the difference of two readings.
    put_u64("MalumGpuBinUs", cur.bin_us);
    put_u64("MalumGpuRenderUs", cur.render_us);
    put_u64("MalumGpuRenderJobs", cur.render_jobs);
    put_u64("MalumGpuComputeUs", cur.csd_us);
    put_u64("MalumGpuCopyUs", cur.tfu_us);
    put_u64("MalumCacheCleanUs", cur.clean_us);
    put_u64("MalumCacheCleanBytes", cur.clean_bytes);
    // Who asked (a call, a call for a range, before a job, after it), and by the size of the buffer: up to 64 KB,
    // 1 MB, 4 MB, 16 MB, 64 MB, larger.
    for (uint32_t i = 0; i < v3d::kCleanCallers; ++i) {
        char us[] = "MalumClean0Us", calls[] = "MalumClean0Calls", bytes[] = "MalumClean0Bytes0";
        us[10] = calls[10] = bytes[10] = static_cast<char>('0' + i);
        put_u64(us, cur.clean[i].us);
        put_u64(calls, cur.clean[i].calls);
        for (uint32_t s = 0; s < v3d::kCleanSizes; ++s) {
            bytes[16] = static_cast<char>('0' + s);
            put_u64(bytes, cur.clean[i].bytes[s]);
        }
    }
    put_u64("MalumPrimaryFlipsArmed", display_stats.armed);
    put_u64("MalumPrimaryFlipsConfirmed", display_stats.confirmed);
    put_u64("MalumPrimaryFlipsUncertain", display_stats.uncertain);
    // Frame pacing: how many frame starts separate consecutive flips (Gap2 dominant = 30 frames a second
    // on a 60 Hz display), flips a newer one replaced before they were shown, and acquires that had to
    // wait because every scanout buffer was busy.
    put_u64("MalumPrimaryScanoutBuffers", display_stats.buffers);
    put_u64("MalumPrimaryFlipsReplaced", display_stats.replaced);
    put_u64("MalumPrimaryFlipGap0", display_stats.gaps[0]);
    put_u64("MalumPrimaryFlipGap1", display_stats.gaps[1]);
    put_u64("MalumPrimaryFlipGap2", display_stats.gaps[2]);
    put_u64("MalumPrimaryFlipGap3", display_stats.gaps[3]);
    put_u64("MalumPrimaryAcquireWaits", display_stats.waits);
    put_u64("MalumPrimaryAcquireWaitUs", display_stats.wait_us);
    // WindowServer's direct path, per flipped picture: buffer handed out -> picture handed over, and
    // picture handed over -> flip armed (its GPU job).
    put_u64("MalumPrimaryDirectFrames", display_stats.direct.frames);
    put_u64("MalumPrimaryDirectEncodeUs", display_stats.direct.encode_us);
    put_u64("MalumPrimaryDirectGpuUs", display_stats.direct.gpu_us);
    put_u64("MalumSecondFlipsArmed", second_stats.armed);
    put_u64("MalumSecondFlipsConfirmed", second_stats.confirmed);
    put_u64("MalumSecondDirectFrames", second_stats.direct.frames);
    put_u64("MalumSecondCopiesStarted", second_stats.presentation.copies);
    put_u64("MalumSecondPresentationFailures", second_stats.presentation.failures);
    // What a swap costs WindowServer, on all displays: a pointer move (SwapBegin to the armed list), the
    // SwapSubmit call, and waiting for another swap on the same connection.
    const auto times = display::swap_times();
    auto put_times = [&put_u64](const display::CallTimes &t, const char *calls, const char *us,
                                const char *ms1, const char *ms8) noexcept {
        put_u64(calls, t.calls);
        put_u64(us, t.total_us);
        put_u64(ms1, t.over_1ms);
        put_u64(ms8, t.over_8ms);
    };
    put_times(times.cursor, "MalumCursorMoves", "MalumCursorUs", "MalumCursorOver1ms", "MalumCursorOver8ms");
    put_times(times.submit, "MalumSubmits", "MalumSubmitUs", "MalumSubmitOver1ms", "MalumSubmitOver8ms");
    put_times(times.lock, "MalumSwapLocks", "MalumSwapLockUs", "MalumSwapLockOver1ms",
              "MalumSwapLockOver8ms");
    // malum_display_off=4: all of these stay 0.
    const auto notices = display::notice_stats();
    put_u64("MalumSwapNoticesSent", notices.sent);
    put_u64("MalumSwapNoticesDropped", notices.dropped);
    put_u64("MalumSwapNoticesRough", notices.rough);
    put_u64("MalumSwapNoticeClients0", notices.clients[0]);
    put_u64("MalumSwapNoticeClients1", notices.clients[1]);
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
    put_u64("V3DLastFailureJob", cur.last_failure_job);
    put_u64("V3DLastFailureAddress", cur.last_failure_words[0]); /* words [7] to [9] */
    put_u64("V3DLastFailureBuffer", cur.last_failure_words[1]);
    put_u64("V3DLastFailureUs", cur.last_failure_words[2]);
    put_u64("V3DSoftFaultJob", cur.soft_fault_last[0]);
    put_u64("V3DSoftFaultAddress", cur.soft_fault_last[1]);
    put_u64("V3DSoftFaultBuffer", cur.soft_fault_last[2]);
    put_u64("V3DSoftFaultFlags", cur.soft_fault_last[3]);
    put_u64("V3DSoftMmuFaults", cur.soft_faults);
    put_u64("V3DSoftMmuFaultJobs", cur.soft_fault_jobs);
    put_u64("V3DSoftMmuMutedJobs", cur.soft_muted_jobs);
    put_u64("V3DLateRclJobs", cur.late_rcl_jobs);
    put_u64("V3DHubInterrupts", cur.hub_irqs);
    put_u64("V3DCoreInterrupts", cur.core_irqs);
    kpi_IORegistryEntry_setPropObj(live.current(), "PerformanceStatistics",
                                   reinterpret_cast<OSObject *>(dict));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(dict));
    publish_usage();
}

void charge_client(uintptr_t owner, uint64_t busy_us) noexcept {
    if (owner && busy_us) usage_update(owner, owner, busy_us);
}

} // namespace malum::v3d_svc
