#pragma once
/* Broadcom VideoCore VII (V3D 7.1.7) Hardware Abstraction Layer.
 *
 * Implements power-on/reset (PM_GRAFX_2712 + V3D_SMS), 4 GiB flat 1-level MMU,
 * Buffer Object (BO) lifecycle, TFU 2D blit engine, CLE 3D binning/rendering
 * with dynamic OOM overflow pool, and CSD 12/16-QPU SIMD16 compute engine.
 */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi.hpp"
#include "v3d_jobs.h"
#include "v3d_completion.hpp"
#include "display_transfer.hpp"

namespace ravyn::v3d {

using TfuJobReq = MalumTfuJob;
using ClJobReq = MalumClJob;
using ClBatchReq = MalumClBatch;
using CsdJobReq = MalumCsdJob;

using DeviceInfo = MalumGpuInfo;

struct BoCreateResult {
    uint32_t handle;
    uint32_t gpu_va;
    uint64_t aligned_size;
};

bool init() noexcept;
bool is_online() noexcept;

struct PerfStats {
    uint64_t cl_us;
    uint64_t csd_us;
    uint64_t tfu_us;
    uint64_t alloc_bytes;
    uint64_t recoveries;
    uint64_t failed_resets;
    uint64_t mmu_fault_jobs; /* v2 jobs lost to a GPU MMU fault */
    uint64_t timeout_jobs;   /* v2 jobs lost to a deadline */
    uint64_t last_failure;   /* QUERY_QUEUE word [6] of the most recent failure */
    uint64_t soft_faults;    /* page-table faults running control lists were let past */
    uint64_t soft_fault_jobs;
    uint64_t soft_muted_jobs; /* jobs whose later faults no longer woke the driver */
    uint64_t late_rcl_jobs;   /* render lists that ended in the grace after their deadline */
};

void query_info(DeviceInfo &out) noexcept;
void query_perf_stats(PerfStats &out) noexcept;
/* BO ownership: every user-client BO records an opaque owner id (the user client's address).
 * Free, map and cache-sync only succeed for the owner; release_owner frees everything a client
 * left behind when it closes. Driver-internal BOs (OOM overflow, scanout FB) use kKernelOwner
 * and can never be freed from user space. Note: all clients still share one GPU address space,
 * so a submitted control list can reach any mapped GPU VA; this is not a security boundary. */
inline constexpr uintptr_t kKernelOwner = 0u;
bool create_bo(size_t req_size, uintptr_t owner, BoCreateResult &out) noexcept;
bool import_iosurface(uint32_t surface_id, task_t task, uintptr_t owner, BoCreateResult &out) noexcept;
bool get_or_map_scanout_gpu_va(uint32_t index, uint64_t phys_addr, size_t size_bytes,
                               BoCreateResult &out) noexcept;
/* Associate a WindowServer-owned BGRA conversion BO with the source IOSurface.
 * Present uses the swap's IOSurface identity and the kernel's destination. */
bool register_scanout_conversion(uint32_t surface_id, task_t task, uintptr_t owner, uint32_t handle,
                                 uint32_t pitch) noexcept;
bool missing_conversion(uint32_t surface_id, task_t task, uintptr_t owner,
                        display::CopyTiming &waits) noexcept;
display::CopyResult present_iosurface_on_scanout(uint32_t surface_id, task_t task, uintptr_t owner,
                                                 uint32_t port, uint32_t buffer, uint64_t phys,
                                                 uint32_t capacity, display::Raster output,
                                                 display::Raster &layout,
                                                 display::CopyTiming &waits) noexcept;
bool destroy_bo(uint32_t handle, uintptr_t owner) noexcept;
uint32_t release_owner(uintptr_t owner) noexcept;
IOMemoryDescriptor *retain_bo_memory(uint32_t handle, uintptr_t owner) noexcept;
bool cache_sync_bo(uint32_t handle, uintptr_t owner) noexcept;
bool submit_tfu(const TfuJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;
bool submit_cl(const ClJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;
bool submit_cl_batch(const ClBatchReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;
bool submit_csd(const CsdJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;

/* ---- uAPI v2: asynchronous submission with seqnos (selectors 12-15) ----------------
 *
 * Jobs go into one kernel FIFO, run by a kernel worker thread in submission
 * order, and complete with a monotonically increasing 64-bit seqno. The v1
 * synchronous selectors keep working and are serialised with the worker
 * through the same V3D lock, so the stand-in and v2 clients can share the GPU.
 *
 * Every v2 job carries the list of BO handles it uses. They are validated
 * (caller-owned or the scanout FB) and pinned until the job retires: FREE_BO
 * of a pinned BO fails, and a closing client's queued jobs are cancelled and
 * its running job waited for before its BOs are freed. With kV2FlagCacheSync
 * the kernel does the CPU cache maintenance (clean+invalidate) of all listed
 * BOs before the job and invalidate after it, replacing one CACHE_SYNC call
 * per BO per job. */
inline constexpr uint32_t kV2MaxJobBos = MALUM_JOB_BUFFERS;
inline constexpr uint32_t kV2FlagCacheSync = MALUM_JOB_CACHE_SYNC;
using ClJobReqV2 = MalumQueuedCl;
using TfuJobReqV2 = MalumQueuedTfu;

struct QueueStatus {
    uint64_t submitted;   /* last seqno handed out */
    uint64_t completed;   /* every job <= this has retired (ok, failed or cancelled) */
    uint64_t last_failed; /* seqno of the most recent job that failed on the GPU, 0 if none */
    uint64_t failed_jobs;
    uint32_t queued;
    uint64_t paired;
    JobOutcome outcome; // For the requested sequence only. Separate from queue statistics.
    uint64_t detail[MALUM_QUEUE_DETAIL_WORDS - MALUM_QUEUE_DETAIL]; // why it failed, see v3d_jobs.h
};

enum class V2Result : uint32_t { kOk = 0, kBadArgs, kRejected, kQueueFull, kOffline };

/* Queue a job; on kOk *seqno is its completion seqno. */
V2Result submit_cl_v2(const ClJobReqV2 &req, uintptr_t owner, uint64_t *seqno) noexcept;
V2Result submit_csd_v2(const MalumQueuedCsd &req, uintptr_t owner, uint64_t *seqno) noexcept;
V2Result submit_tfu_v2(const TfuJobReqV2 &req, uintptr_t owner, uint64_t *seqno) noexcept;
/* Wait until job 'seqno' has retired, or timeout_us has passed (0 = just poll).
 * Returns true when retired; 'st' is filled either way. */
bool wait_seqno(uint64_t seqno, uint64_t timeout_us, QueueStatus &st, uintptr_t release_owner = 0) noexcept;
/* Queue statistics; with a seqno also its outcome, and its failure detail when the
 * job was owner's. */
void query_queue(QueueStatus &st, uint64_t seqno = 0, uintptr_t owner = kKernelOwner) noexcept;
/* Cancel the owner's queued v2 jobs and wait for its running one (client close). */
void quiesce_owner(uintptr_t owner) noexcept;

}  // namespace ravyn::v3d
