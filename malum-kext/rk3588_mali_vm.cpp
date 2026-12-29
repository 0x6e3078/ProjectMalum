/* Radxa ROCK 5B (RK3588) ARM Mali-G610 Milestone B4a: AS1 BO/VM Manager & Validated CSF Submit.
 *
 * Manages per-client owned GPU buffer objects (allocated IOBufferMemoryDescriptors and imported
 * IOSurfaces) mapped into Mali-G610 AS1, privileged VOP2 scanout framebuffer GPU-VA mapping,
 * CPU cache maintenance, and validated CS0 command-stream submission.
 *
 * Locking contract:
 *   - g_vm_lock protects g_bos[], VA arena reservations, g_total_bytes, and AS1 page-table edits.
 *   - Memory allocation (IOBufferMemoryDescriptor::withOptions + zeroing) and CS0 hardware waits
 *     (submit_cs0_commands) run OUTSIDE g_vm_lock so BO creation and GPU waits never block VM ops.
 *   - Never nest g_vm_lock inside g_cs0_lock or rk3588_hdmi locks.
 */

#include "rk3588_mali_fw_proto.hpp"
#include "rk3588_mali_proto.hpp"
#include "rk3588_mali_uapi.h"
#include "vma2_kpi.hpp"

namespace malum::rk3588_hdmi {
bool get_fb_snapshot(uint64_t &pa, uint32_t &w, uint32_t &h, uint32_t &stride, uint32_t &size) noexcept;
} // namespace malum::rk3588_hdmi

namespace malum::rk3588_mali {

const MaliHardwareInfo &hardware_info() noexcept;
bool csf_ready() noexcept;
uint64_t csf_submit_count() noexcept;
uint64_t csf_fault_count() noexcept;
bool as1_client_map_page_4k(uintptr_t owner, uint64_t va, uint64_t pa, bool wr, bool ex, bool nc) noexcept;
void as1_client_unmap_page_4k(uintptr_t owner, uint64_t va) noexcept;
uint64_t as1_client_l0_pa(uintptr_t owner) noexcept;
void *as1_client_detach_locked(uintptr_t owner, uint64_t &out_l0_pa) noexcept;
void as1_client_destroy_detached(void *opaque, uint64_t l0_pa) noexcept;
void drain_cs0() noexcept;
bool submit_cs0_commands(uint64_t client_l0_pa, const uint64_t *cmds, uint32_t cmd_count, uint32_t timeout_us,
                         uint64_t &out_seqno, uint32_t &out_elapsed_us) noexcept;

struct BoCreateResult {
    uint32_t handle;
    uint64_t gpu_va;
    uint64_t aligned_size;
};

namespace {

inline constexpr uint32_t kMaxBos = 8192u;
inline constexpr uint64_t kMaxTotalBoBytes = 2048ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kGpuFbVa = 0x20000000ULL;
inline constexpr uint32_t kGpuFbMaxBytes = 16u * 1024u * 1024u;
inline constexpr uint64_t kUserVaBase = 0x40000000ULL;
inline constexpr uint64_t kUserVaLimit = 0xFC000000ULL; /* ~3 GiB userspace VA arena (< 4 GiB for 32-bit mf_bo.offset) */
inline constexpr uint64_t kUserVaGuard = kHostPageSize; /* 16 KiB unmapped guard gap between BOs */
inline constexpr uint32_t kIOMapWriteThruCache = 0x00000200u;

enum BoKind : uint8_t {
    kBoFree = 0,
    kBoAlloc = 1,
    kBoIOSurface = 2,
};

struct BoEntry {
    bool used;
    BoKind kind;
    bool prepared;
    bool exec_cleaned;
    uint8_t flags;
    uint32_t handle;
    uint32_t pins;
    uintptr_t owner;
    uint64_t gpu_va;
    uint64_t size_bytes;
    uint64_t va_span; /* size_bytes + guard gap */
    IOBufferMemoryDescriptor *buf_md;
    IOMemoryDescriptor *ext_md;
    IOMemoryMap *iomap;
    IOSurface *iosurf;
    void *kvaddr;
};

IOLock *g_vm_lock = nullptr;
BoEntry *g_bos = nullptr;
uint32_t g_next_handle = MALUM_MALI_BO_HANDLE_BASE;
uint64_t g_total_bytes = 0ULL;
IOSurfaceRoot *g_surface_root = nullptr;

bool g_fb_mapped = false;
uintptr_t g_fb_owner = 0u;
uint64_t g_fb_pa = 0ULL;
uint32_t g_fb_size = 0u;

bool ensure_vm_ready() noexcept {
    if (!g_vm_lock) g_vm_lock = kpi_IOLockAlloc();
    if (!g_bos) {
        auto *buf = static_cast<BoEntry *>(kpi_IOMallocData(sizeof(BoEntry) * kMaxBos));
        if (!buf) return false;
        mem_zero(buf, sizeof(BoEntry) * kMaxBos);
        g_bos = buf;
    }
    return g_vm_lock != nullptr && g_bos != nullptr;
}

inline void cpu_cache_clean_range(void *vaddr, size_t len) noexcept {
#if defined(__aarch64__)
    uintptr_t p = reinterpret_cast<uintptr_t>(vaddr) & ~63ULL;
    const uintptr_t end = reinterpret_cast<uintptr_t>(vaddr) + len;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)vaddr;
    (void)len;
#endif
}

BoEntry *find_bo_locked(uint32_t handle, uintptr_t owner) noexcept {
    if (handle < MALUM_MALI_BO_HANDLE_BASE || !owner) return nullptr;
    for (uint32_t i = 0u; i < kMaxBos; ++i) {
        if (g_bos[i].used && g_bos[i].handle == handle && g_bos[i].owner == owner) return &g_bos[i];
    }
    return nullptr;
}

int alloc_slot_locked() noexcept {
    for (uint32_t i = 0u; i < kMaxBos; ++i) {
        if (!g_bos[i].used) return static_cast<int>(i);
    }
    return -1;
}

uint32_t alloc_handle_locked() noexcept {
    for (uint32_t tries = 0u; tries < kMaxBos + 4u; ++tries) {
        uint32_t h = g_next_handle++;
        if (g_next_handle < MALUM_MALI_BO_HANDLE_BASE || g_next_handle >= 0xF000u) {
            g_next_handle = MALUM_MALI_BO_HANDLE_BASE;
        }
        bool clash = false;
        for (uint32_t i = 0u; i < kMaxBos; ++i) {
            if (g_bos[i].used && g_bos[i].handle == h) {
                clash = true;
                break;
            }
        }
        if (!clash) return h;
    }
    return 0u;
}

/* Per-client first-fit VA allocator over [kUserVaBase, kUserVaLimit) with guard gap. */
uint64_t alloc_va_locked(uintptr_t owner, uint64_t span) noexcept {
    if (!owner || span == 0ULL || span > (kUserVaLimit - kUserVaBase)) return 0ULL;
    uint64_t cand = kUserVaBase;
    for (;;) {
        if (cand + span > kUserVaLimit) return 0ULL;
        uint64_t bump = 0ULL;
        for (uint32_t i = 0u; i < kMaxBos; ++i) {
            if (!g_bos[i].used || g_bos[i].owner != owner) continue;
            const uint64_t lo = g_bos[i].gpu_va;
            const uint64_t hi = lo + g_bos[i].va_span;
            if (cand < hi && (cand + span) > lo) {
                if (hi > bump) bump = hi;
            }
        }
        if (bump == 0ULL) return cand;
        cand = bump;
    }
}

void unmap_va_range_locked(uintptr_t owner, uint64_t va, uint64_t bytes) noexcept {
    for (uint64_t off = 0ULL; off < bytes; off += kMaliPageSize) {
        as1_client_unmap_page_4k(owner, va + off);
    }
}

bool map_md_into_as1_locked(uintptr_t owner, IOMemoryDescriptor *md, uint64_t va, uint64_t bytes,
                            uint32_t flags) noexcept {
    const bool ex = (flags & MALUM_MALI_BO_EXEC) != 0u;
    const bool wr = !ex; /* Strict GPU W^X: executable shader BOs are GPU read-only */
    const bool nc = (flags & MALUM_MALI_BO_UNCACHED) != 0u;

    uint64_t mapped = 0ULL;
    while (mapped < bytes) {
        IOByteCount seg_len = 0u;
        const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, mapped, &seg_len, 0u);
        if (!pa || seg_len == 0u || (pa & (kMaliPageSize - 1u)) != 0ULL) {
            unmap_va_range_locked(owner, va, mapped);
            return false;
        }
        const uint64_t rem = bytes - mapped;
        const uint64_t chunk = (seg_len < rem) ? seg_len : rem;
        const uint64_t chunk_4k = (chunk + kMaliPageSize - 1u) & ~(static_cast<uint64_t>(kMaliPageSize) - 1ULL);
        for (uint64_t off = 0ULL; off < chunk_4k && (mapped + off) < bytes; off += kMaliPageSize) {
            if (!as1_client_map_page_4k(owner, va + mapped + off, pa + off, wr, ex, nc)) {
                unmap_va_range_locked(owner, va, mapped + off);
                return false;
            }
        }
        mapped += chunk_4k;
    }
    return true;
}

void release_bo_entry_locked(BoEntry &bo) noexcept {
    unmap_va_range_locked(bo.owner, bo.gpu_va, bo.size_bytes);
    if (g_total_bytes >= bo.size_bytes) {
        g_total_bytes -= bo.size_bytes;
    } else {
        g_total_bytes = 0ULL;
    }

    if (bo.kind == kBoAlloc && bo.buf_md) {
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(bo.buf_md);
        if (bo.prepared) kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(bo.buf_md));
    } else if (bo.kind == kBoIOSurface) {
        if (bo.iomap) kpi_OSObject_release(reinterpret_cast<const OSObject *>(bo.iomap));
        if (bo.prepared && bo.ext_md) kpi_IOGeneralMemoryDescriptor_complete(bo.ext_md, kIODirectionInOut);
        if (bo.iosurf) kpi_OSObject_release(reinterpret_cast<const OSObject *>(bo.iosurf));
    }
    mem_zero(&bo, sizeof(bo));
}

IOSurfaceRoot *get_surface_root_locked() noexcept {
    if (g_surface_root) return g_surface_root;
    OSDictionary *match = kpi_IOService_serviceMatching("IOSurfaceRoot", nullptr);
    if (!match) return nullptr;
    IOService *svc = kpi_IOService_copyMatchingService(match);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
    if (svc) g_surface_root = reinterpret_cast<IOSurfaceRoot *>(svc);
    return g_surface_root;
}

} // namespace

void query_mali_info(MalumMaliInfo &out) noexcept {
    mem_zero(&out, sizeof(out));
    const auto &hw = hardware_info();
    out.abi_version = MALUM_MALI_ABI_VERSION;
    uint32_t flags = 0u;
    if (hw.online) flags |= MALUM_MALI_FLAG_ONLINE;
    if (hw.l2_ready) flags |= MALUM_MALI_FLAG_L2_READY;
    if (hw.fw_booted) flags |= MALUM_MALI_FLAG_FW_BOOTED;
    if (hw.fw_ping_ok) flags |= MALUM_MALI_FLAG_FW_PING_OK;
    if (hw.compute_verified) flags |= MALUM_MALI_FLAG_COMPUTE_VERIFIED;
    out.flags = flags;
    out.gpu_id = hw.gpu_id;
    out.csf_id = hw.csf_id;
    out.fw_version = hw.fw_version;
    out.l2_bytes = l2_cache_bytes(hw.l2_features);
    out.va_bits = mmu_va_bits(hw.mmu_features);
    out.pa_bits = mmu_pa_bits(hw.mmu_features);
    out.shader_cores = popcount64(hw.shader_present);
    out.shader_present = hw.shader_present;
    out.submit_count = csf_submit_count();
    out.fault_count = csf_fault_count();
}

IOReturn create_bo(uint64_t req_size, uint32_t flags, uintptr_t owner, BoCreateResult &out) noexcept {
    if (!csf_ready()) return kIOReturnNotReady;
    if (!owner || req_size == 0ULL || req_size > MALUM_MALI_MAX_BO_BYTES) return kIOReturnBadArgument;
    if ((flags & ~static_cast<uint32_t>(MALUM_MALI_BO_VALID_FLAGS)) != 0u) return kIOReturnBadArgument;

    const uint64_t aligned = (req_size + kHostPageSize - 1ULL) & ~(static_cast<uint64_t>(kHostPageSize) - 1ULL);
    if (aligned > MALUM_MALI_MAX_BO_BYTES) return kIOReturnBadArgument;

    /* Allocate and zero outside g_vm_lock. */
    auto *bmd = kpi_IOBufferMemoryDescriptor_withOptions(
        kIOMemoryKernelUserShared | kIODirectionInOut, static_cast<size_t>(aligned), kHostPageSize);
    if (!bmd) return kIOReturnNoMemory;
    auto *md = reinterpret_cast<IOMemoryDescriptor *>(bmd);
    if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
        return kIOReturnNoMemory;
    }
    void *kv = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd);
    if (!kv) {
        kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
        return kIOReturnNoMemory;
    }
    mem_zero(kv, static_cast<size_t>(aligned));
    cpu_cache_clean_inv(kv, static_cast<size_t>(aligned));

    if (!ensure_vm_ready()) {
        kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
        return kIOReturnNoMemory;
    }
    kpi_IOLockLock(g_vm_lock);

    IOReturn rc = kIOReturnNoMemory;
    const int slot = alloc_slot_locked();
    const uint32_t handle = (slot >= 0) ? alloc_handle_locked() : 0u;
    const uint64_t va_span = aligned + kUserVaGuard;
    const uint64_t gpu_va =
        (handle != 0u && g_total_bytes + aligned <= kMaxTotalBoBytes) ? alloc_va_locked(owner, va_span) : 0ULL;

    if (gpu_va != 0ULL && map_md_into_as1_locked(owner, md, gpu_va, aligned, flags)) {
        auto &bo = g_bos[slot];
        bo.used = true;
        bo.kind = kBoAlloc;
        bo.prepared = true;
        bo.flags = static_cast<uint8_t>(flags);
        bo.handle = handle;
        bo.owner = owner;
        bo.gpu_va = gpu_va;
        bo.size_bytes = aligned;
        bo.va_span = va_span;
        bo.buf_md = bmd;
        bo.kvaddr = kv;
        g_total_bytes += aligned;
        out = {handle, gpu_va, aligned};
        rc = kIOReturnSuccess;
    }

    if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
    if (rc != kIOReturnSuccess) {
        static uint32_t s_fail_logs = 0u;
        if (++s_fail_logs <= 16u) {
            klog("[RK3588-MALI] create_bo failed: sz=%llu slot=%d h=%u va=0x%llx total=%lluMiB\n",
                 static_cast<unsigned long long>(aligned), slot, handle, static_cast<unsigned long long>(gpu_va),
                 static_cast<unsigned long long>(g_total_bytes >> 20));
        }
        kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
    }
    return rc;
}

IOReturn import_iosurface(uint32_t surface_id, uint32_t flags, task_t task, uintptr_t owner,
                          BoCreateResult &out) noexcept {
    if (!csf_ready()) return kIOReturnNotReady;
    if (!owner || !task || !surface_id) return kIOReturnBadArgument;
    if ((flags & ~static_cast<uint32_t>(MALUM_MALI_BO_UNCACHED)) != 0u) return kIOReturnBadArgument;

    if (!ensure_vm_ready()) return kIOReturnNoMemory;
    kpi_IOLockLock(g_vm_lock);

    IOSurfaceRoot *root = get_surface_root_locked();
    IOSurface *surf = root ? kpi_IOSurfaceRoot_lookupSurface(root, surface_id, task) : nullptr;
    if (!surf) {
        if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
        return kIOReturnNotFound;
    }

    IOMemoryDescriptor *md = kpi_IOSurface_getMemoryDescriptor(surf);
    const uint64_t raw_len = md ? static_cast<uint64_t>(kpi_IOMemoryDescriptor_getLength(md)) : 0ULL;
    const uint64_t aligned = (raw_len + kHostPageSize - 1ULL) & ~(static_cast<uint64_t>(kHostPageSize) - 1ULL);
    if (!md || raw_len == 0ULL || aligned > MALUM_MALI_MAX_BO_BYTES) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(surf));
        if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
        return kIOReturnBadArgument;
    }

    const bool prepared = kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) == kIOReturnSuccess;
    const int slot = alloc_slot_locked();
    const uint32_t handle = (slot >= 0) ? alloc_handle_locked() : 0u;
    const uint64_t va_span = aligned + kUserVaGuard;
    const uint64_t gpu_va =
        (handle != 0u && g_total_bytes + aligned <= kMaxTotalBoBytes) ? alloc_va_locked(owner, va_span) : 0ULL;

    IOReturn rc = kIOReturnNoMemory;
    if (gpu_va != 0ULL && map_md_into_as1_locked(owner, md, gpu_va, aligned, flags)) {
        auto &bo = g_bos[slot];
        bo.used = true;
        bo.kind = kBoIOSurface;
        bo.prepared = prepared;
        bo.flags = static_cast<uint8_t>(flags);
        bo.handle = handle;
        bo.owner = owner;
        bo.gpu_va = gpu_va;
        bo.size_bytes = aligned;
        bo.va_span = va_span;
        bo.ext_md = md;
        bo.iosurf = surf;
        bo.iomap = kpi_IOMemoryDescriptor_map(md, (flags & MALUM_MALI_BO_UNCACHED) ? kIOMapWriteThruCache : 0u);
        if (bo.iomap) {
            bo.kvaddr = reinterpret_cast<void *>(kpi_IOMemoryMap_getVirtualAddress(bo.iomap));
            if (bo.kvaddr) cpu_cache_clean_inv(bo.kvaddr, static_cast<size_t>(raw_len));
        }
        g_total_bytes += aligned;
        out = {handle, gpu_va, aligned};
        rc = kIOReturnSuccess;
    }

    if (rc != kIOReturnSuccess) {
        if (prepared) kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(surf));
    }
    if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
    return rc;
}

IOReturn destroy_bo(uint32_t handle, uintptr_t owner) noexcept {
    if (!g_bos || !g_vm_lock) return kIOReturnNotFound;
    kpi_IOLockLock(g_vm_lock);
    BoEntry *bo = find_bo_locked(handle, owner);
    if (!bo) {
        if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
        return kIOReturnNotFound;
    }
    if (bo->pins != 0u) {
        if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
        return kIOReturnBusy;
    }
    release_bo_entry_locked(*bo);
    if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
    return kIOReturnSuccess;
}

uint32_t release_owner(uintptr_t owner) noexcept {
    if (!owner) return 0u;
    /* Drain any in-flight synchronous CS0 submission before unmapping this client's BOs. */
    drain_cs0();
    if (!g_bos || !g_vm_lock) return 0u;
    kpi_IOLockLock(g_vm_lock);
    uint32_t freed = 0u;
    for (uint32_t i = 0u; i < kMaxBos; ++i) {
        if (g_bos[i].used && g_bos[i].owner == owner && g_bos[i].pins == 0u) {
            release_bo_entry_locked(g_bos[i]);
            ++freed;
        }
    }
    if (g_fb_mapped && g_fb_owner == owner) {
        g_fb_mapped = false;
        g_fb_owner = 0u;
        g_fb_pa = 0ULL;
        g_fb_size = 0u;
    }
    uint64_t dead_l0_pa = 0ULL;
    void *detached = as1_client_detach_locked(owner, dead_l0_pa);
    if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
    as1_client_destroy_detached(detached, dead_l0_pa);
    return freed;
}

IOMemoryDescriptor *retain_bo_memory(uint32_t handle, uintptr_t owner, bool &out_uncached) noexcept {
    if (!g_bos || !g_vm_lock) return nullptr;
    kpi_IOLockLock(g_vm_lock);
    BoEntry *bo = find_bo_locked(handle, owner);
    IOMemoryDescriptor *md = nullptr;
    if (bo && bo->kind == kBoAlloc && bo->buf_md) {
        md = reinterpret_cast<IOMemoryDescriptor *>(bo->buf_md);
        out_uncached = (bo->flags & MALUM_MALI_BO_UNCACHED) != 0u;
        kpi_OSObject_retain(reinterpret_cast<const OSObject *>(md));
    }
    if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
    return md;
}

IOReturn sync_bo(uint32_t handle, uintptr_t owner, uint64_t offset, uint64_t length, uint32_t sync_op) noexcept {
    if (sync_op > MALUM_MALI_SYNC_CLEAN_INV) return kIOReturnBadArgument;
    if (!g_bos || !g_vm_lock) return kIOReturnNotFound;
    kpi_IOLockLock(g_vm_lock);
    BoEntry *bo = find_bo_locked(handle, owner);
    if (!bo) {
        if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
        return kIOReturnNotFound;
    }
    const uint64_t len = (length == 0ULL) ? (bo->size_bytes - offset) : length;
    if (offset > bo->size_bytes || len > bo->size_bytes - offset) {
        if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
        return kIOReturnBadArgument;
    }
    if (bo->kvaddr && len != 0ULL && (bo->flags & MALUM_MALI_BO_UNCACHED) == 0u) {
        ++bo->pins;
        uint8_t *ptr = static_cast<uint8_t *>(bo->kvaddr) + offset;
        const bool is_exec = (bo->flags & MALUM_MALI_BO_EXEC) != 0u;
        if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
        if (sync_op == MALUM_MALI_SYNC_CLEAN_FOR_GPU) {
            cpu_cache_clean_range(ptr, static_cast<size_t>(len));
        } else {
            cpu_cache_clean_inv(ptr, static_cast<size_t>(len));
        }
        if (g_vm_lock) kpi_IOLockLock(g_vm_lock);
        if (is_exec && (sync_op == MALUM_MALI_SYNC_CLEAN_FOR_GPU || sync_op == MALUM_MALI_SYNC_CLEAN_INV)) {
            bo->exec_cleaned = true;
        }
        --bo->pins;
    }
    if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
    return kIOReturnSuccess;
}

IOReturn get_or_map_fb_va(uintptr_t owner, uint64_t &out_va, uint32_t &out_size, uint32_t &out_w, uint32_t &out_h,
                          uint32_t &out_stride) noexcept {
    if (!csf_ready()) return kIOReturnNotReady;
    if (!owner) return kIOReturnBadArgument;
    uint64_t pa = 0ULL;
    uint32_t w = 0u, h = 0u, stride = 0u, sz = 0u;
    if (!rk3588_hdmi::get_fb_snapshot(pa, w, h, stride, sz)) return kIOReturnNotReady;
    if (!pa || sz == 0u || sz > kGpuFbMaxBytes || (pa & (kMaliPageSize - 1u)) != 0ULL) return kIOReturnIOError;
    const uint32_t aligned = (sz + kMaliPageSize - 1u) & ~(kMaliPageSize - 1u);

    if (!ensure_vm_ready()) return kIOReturnNoMemory;
    kpi_IOLockLock(g_vm_lock);
    if (!g_fb_mapped || g_fb_owner != owner || g_fb_pa != pa || g_fb_size != aligned) {
        if (g_fb_mapped && g_fb_owner == owner) unmap_va_range_locked(owner, kGpuFbVa, g_fb_size);
        bool ok = true;
        for (uint32_t off = 0u; off < aligned; off += kMaliPageSize) {
            if (!as1_client_map_page_4k(owner, kGpuFbVa + off, pa + off, true, false, true)) {
                unmap_va_range_locked(owner, kGpuFbVa, off);
                ok = false;
                break;
            }
        }
        if (!ok) {
            if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
            return kIOReturnIOError;
        }
        g_fb_mapped = true;
        g_fb_owner = owner;
        g_fb_pa = pa;
        g_fb_size = aligned;
    }
    if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);

    out_va = kGpuFbVa;
    out_size = sz;
    out_w = w;
    out_h = h;
    out_stride = stride;
    return kIOReturnSuccess;
}

IOReturn submit_csf(uintptr_t owner, const MalumMaliCsfSubmit &req, uint64_t &out_seqno,
                    uint32_t &out_elapsed_us) noexcept {
    if (!csf_ready()) return kIOReturnNotReady;
    if (!owner || (req.flags & ~static_cast<uint32_t>(MALUM_MALI_SUBMIT_VALID_FLAGS)) != 0u ||
        req.cmd_count == 0u || req.cmd_count > MALUM_MALI_MAX_SUBMIT_CMDS ||
        req.bo_count > MALUM_MALI_MAX_SUBMIT_BOS) {
        return kIOReturnBadArgument;
    }
    for (uint32_t i = 0u; i < req.cmd_count; ++i) {
        if (!malum_mali_csf_op_allowed(req.cmds[i])) return kIOReturnBadArgument;
    }

    /* Validate ownership and pin every referenced BO under g_vm_lock; run cache ops outside lock. */
    if (!ensure_vm_ready()) return kIOReturnNoMemory;
    const bool use_masks = (req.flags & MALUM_MALI_SUBMIT_F_SYNC_MASKS) != 0u;
    struct PinnedSync {
        BoEntry *bo;
        void *kvaddr;
        size_t size;
        bool do_pre;
        bool do_post;
    };
    PinnedSync pinned[MALUM_MALI_MAX_SUBMIT_BOS]{};

    kpi_IOLockLock(g_vm_lock);
    for (uint32_t i = 0u; i < req.bo_count; ++i) {
        BoEntry *bo = find_bo_locked(req.bo_handles[i], owner);
        if (!bo) {
            for (uint32_t j = 0u; j < i; ++j) --pinned[j].bo->pins;
            if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
            return kIOReturnNotFound;
        }
        ++bo->pins;
        const bool is_exec = (bo->flags & MALUM_MALI_BO_EXEC) != 0u;
        const bool is_nc = (bo->flags & MALUM_MALI_BO_UNCACHED) != 0u;
        const uint32_t bit = 1u << i;
        const bool do_pre = (bo->kvaddr != nullptr) && !is_nc && (!is_exec || !bo->exec_cleaned) &&
                            (!use_masks || (req.bo_skip_pre_mask & bit) == 0u);
        const bool do_post = (bo->kvaddr != nullptr) && !is_nc && !is_exec &&
                             (!use_masks || (req.bo_write_mask & bit) != 0u);
        if (is_exec && do_pre) bo->exec_cleaned = true;
        pinned[i] = {bo, bo->kvaddr, static_cast<size_t>(bo->size_bytes), do_pre, do_post};
    }
    const uint64_t client_l0_pa = as1_client_l0_pa(owner);
    if (!client_l0_pa) {
        for (uint32_t j = 0u; j < req.bo_count; ++j) --pinned[j].bo->pins;
        if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
        return kIOReturnNoMemory;
    }
    if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);

    for (uint32_t i = 0u; i < req.bo_count; ++i) {
        if (pinned[i].do_pre) {
            if (pinned[i].do_post) {
                cpu_cache_clean_inv(pinned[i].kvaddr, pinned[i].size);
            } else {
                cpu_cache_clean_range(pinned[i].kvaddr, pinned[i].size);
            }
        }
    }

    const uint32_t timeout = (req.timeout_us == 0u || req.timeout_us > MALUM_MALI_MAX_TIMEOUT_US)
                                 ? 1000000u
                                 : req.timeout_us;
    const bool ok = submit_cs0_commands(client_l0_pa, req.cmds, req.cmd_count, timeout, out_seqno, out_elapsed_us);

    if (ok) {
        for (uint32_t i = 0u; i < req.bo_count; ++i) {
            if (pinned[i].do_post) {
                cpu_cache_clean_inv(pinned[i].kvaddr, pinned[i].size);
            }
        }
    }

    if (g_vm_lock) kpi_IOLockLock(g_vm_lock);
    for (uint32_t i = 0u; i < req.bo_count; ++i) {
        --pinned[i].bo->pins;
    }
    if (g_vm_lock) kpi_IOLockUnlock(g_vm_lock);
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}

} // namespace malum::rk3588_mali
