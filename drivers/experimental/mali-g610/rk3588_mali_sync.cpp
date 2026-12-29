// SPDX-License-Identifier: MIT
#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_sync.hpp"
#include "rk3588_mali_queue.hpp"
#include "rk3588_mali_uapi.h"
#include "rk3588_graphics_kpi.hpp"

namespace malum::rk3588_mali {

bool csf_ready() noexcept;

namespace {

inline constexpr uint32_t kMaxSurfaceWaitUs = 100000u; /* 100 ms bounded wait */

IOLock *g_sync_lock = nullptr;
IOSurfaceRoot *g_sync_surface_root = nullptr;
SurfaceWriteTracker g_tracker{};

IOLock *ensure_sync_lock() noexcept {
    if (IOLock *existing = __atomic_load_n(&g_sync_lock, __ATOMIC_ACQUIRE)) return existing;
    IOLock *created = kpi_IOLockAlloc();
    if (!created) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&g_sync_lock, &expected, created, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        return created;
    }
    kpi_IOLockFree(created);
    return expected;
}

} // namespace

IOSurface *lookup_surface(uint32_t surface_id, task_t task) noexcept {
    if (!surface_id || !task) return nullptr;
    IOSurfaceRoot *root = __atomic_load_n(&g_sync_surface_root, __ATOMIC_ACQUIRE);
    if (!root) {
        OSDictionary *match = kpi_IOService_serviceMatching("IOSurfaceRoot", nullptr);
        if (!match) return nullptr;
        IOService *svc = kpi_IOService_copyMatchingService(match);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
        if (!svc) return nullptr;
        IOSurfaceRoot *expected = nullptr;
        auto *cand = reinterpret_cast<IOSurfaceRoot *>(svc);
        if (!__atomic_compare_exchange_n(&g_sync_surface_root, &expected, cand, false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(svc));
            root = expected;
        } else {
            root = cand;
        }
    }
    return kpi_IOSurfaceRoot_lookupSurface(root, surface_id, task);
}

IOReturn surface_writing(uintptr_t owner, task_t task, uint32_t surface_id, uint32_t step) noexcept {
    if (!owner || !surface_id || step > MALUM_MALI_SURFACE_WRITE_BEGIN) return kIOReturnBadArgument;
    IOLock *lock = ensure_sync_lock();
    if (!lock) return kIOReturnNoMemory;
    if (step == MALUM_MALI_SURFACE_WRITE_BEGIN) {
        auto *surf = lookup_surface(surface_id, task);
        if (!surf) return kIOReturnNotFound;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(surf));
    }

    kpi_IOLockLock(lock);
    IOReturn rc = kIOReturnSuccess;
    if (step == MALUM_MALI_SURFACE_WRITE_BEGIN) {
        rc = g_tracker.begin(owner, surface_id) ? kIOReturnSuccess : kIOReturnBusy;
    } else {
        if (g_tracker.end(owner, surface_id)) {
            kpi_IOLockWakeup(lock, &g_tracker, false);
        } else {
            rc = kIOReturnNotFound;
        }
    }
    kpi_IOLockUnlock(lock);
    return rc;
}

IOReturn surface_wait(const uint32_t *surface_ids, uint32_t count, uint32_t timeout_us) noexcept {
    if (count == 0u) return kIOReturnSuccess;
    if (!surface_ids || count > MALUM_MALI_MAX_WAIT_SURFACES) return kIOReturnBadArgument;
    IOLock *lock = ensure_sync_lock();
    if (!lock) return kIOReturnNoMemory;

    const uint32_t clamped_us =
        (timeout_us == 0u || timeout_us > kMaxSurfaceWaitUs) ? kMaxSurfaceWaitUs : timeout_us;
    uint64_t delta = 0ULL;
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(clamped_us) * 1000ULL, &delta);
    const uint64_t deadline = kpi_mach_absolute_time() + delta;

    kpi_IOLockLock(lock);
    IOReturn rc = kIOReturnSuccess;
    while (g_tracker.any_busy(surface_ids, count)) {
        if (kpi_mach_absolute_time() >= deadline) {
            rc = kIOReturnTimeout;
            break;
        }
        (void)kpi_IOLockSleepDeadline(lock, &g_tracker, deadline, kThreadUnint);
    }
    kpi_IOLockUnlock(lock);
    return rc;
}

void surface_writer_gone(uintptr_t owner) noexcept {
    if (!owner) return;
    IOLock *lock = __atomic_load_n(&g_sync_lock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    kpi_IOLockLock(lock);
    if (g_tracker.drop_owner(owner) != 0u) {
        kpi_IOLockWakeup(lock, &g_tracker, false);
    }
    kpi_IOLockUnlock(lock);
}

IOReturn run_pinned_submit(uintptr_t, uint32_t, const JobPayload &, uint32_t, uint64_t &,
                           uint32_t &) noexcept;

bool valid_stream(const MalumMaliStreamSubmit &req) noexcept {
    return !(req.flags & ~static_cast<uint32_t>(MALUM_MALI_SUBMIT_VALID_FLAGS)) && req.cs_gpu_va >= 4096u &&
           req.cs_gpu_va < kPanthorUserVaRange && !(req.cs_gpu_va & 7ULL) && req.cs_size &&
           !(req.cs_size & 7u) && req.cs_size <= MALUM_MALI_MAX_CALL_BYTES &&
           req.cs_size <= kPanthorUserVaRange - req.cs_gpu_va;
}

IOReturn submit_stream(uintptr_t owner, const MalumMaliStreamSubmit &req, uint32_t priority,
                       uint64_t &out_seqno, uint32_t &out_elapsed_us) noexcept {
    if (!csf_ready()) return kIOReturnNotReady;
    if (!owner || !valid_stream(req)) return kIOReturnBadArgument;
    const uint32_t timeout =
        (req.timeout_us == 0u || req.timeout_us > MALUM_MALI_MAX_TIMEOUT_US) ? 5000000u : req.timeout_us;
    return run_pinned_submit(owner, priority, {nullptr, 0u, req.cs_gpu_va, req.cs_size, req.latest_flush},
                             timeout, out_seqno, out_elapsed_us);
}

} // namespace malum::rk3588_mali
