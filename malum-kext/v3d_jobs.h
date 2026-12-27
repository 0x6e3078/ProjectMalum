#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, b428f5c). See THIRD_PARTY_NOTICES.md. */
#include <stdint.h>

// V3D user client requests shared by the kernel, Metal and AIR renderers.
// These are the wire records. Keep renderer-specific job state outside them.
enum MalumV3DMethod {
    MALUM_GPU_INFO = 0,
    MALUM_SET_CLOCKS = 1,
    MALUM_CREATE_BUFFER = 2,
    MALUM_RELEASE_BUFFER = 3,
    MALUM_SUBMIT_TFU = 4,
    MALUM_SUBMIT_CL = 5,
    MALUM_SUBMIT_CSD = 6,
    MALUM_SYNC_BUFFER = 7,
    MALUM_IMPORT_SURFACE = 8,
    MALUM_FRAMEBUFFER_INFO = 9,
    MALUM_FRAMEBUFFER_VA = 10,
    MALUM_SUBMIT_BATCH = 11,
    MALUM_SUBMIT_CL2 = 12,
    MALUM_SUBMIT_TFU2 = 13,
    MALUM_WAIT_SEQNO = 14,
    MALUM_QUERY_QUEUE = 15,
    MALUM_ACQUIRE_SCANOUT = 16,
    MALUM_FLIP_SCANOUT = 17,
    MALUM_ENABLE_DISPLAY_SWAPS = 19,
    MALUM_REGISTER_SCANOUT_CONVERSION = 20,
    MALUM_DIRECT_SCANOUT = 21,
    MALUM_SUBMIT_CSD2 = 22,

    // The frequent requests again, under numbers that the message filter in WebKit's GPU sandbox profile allows
    // without a report. It allows the plain ones too, but the kernel logs each call: about 500 lines a second
    // while Safari animates. Nothing else differs. Kernels without these answer kIOReturnUnsupported.
    MALUM_QUIET_SUBMIT_CL2 = 28,
    MALUM_QUIET_SUBMIT_TFU2 = 29,
    MALUM_QUIET_RELEASE_BUFFER = 30,
    MALUM_QUIET_SUBMIT_CSD2 = 31,
};

static inline uint32_t malum_quiet_method(uint32_t method) {
    switch (method) {
    case MALUM_SUBMIT_CL2:
        return MALUM_QUIET_SUBMIT_CL2;
    case MALUM_SUBMIT_TFU2:
        return MALUM_QUIET_SUBMIT_TFU2;
    case MALUM_RELEASE_BUFFER:
        return MALUM_QUIET_RELEASE_BUFFER;
    case MALUM_SUBMIT_CSD2:
        return MALUM_QUIET_SUBMIT_CSD2;
    default:
        return method;
    }
}

static inline uint32_t malum_plain_method(uint32_t method) {
    switch (method) {
    case MALUM_QUIET_SUBMIT_CL2:
        return MALUM_SUBMIT_CL2;
    case MALUM_QUIET_SUBMIT_TFU2:
        return MALUM_SUBMIT_TFU2;
    case MALUM_QUIET_RELEASE_BUFFER:
        return MALUM_RELEASE_BUFFER;
    case MALUM_QUIET_SUBMIT_CSD2:
        return MALUM_SUBMIT_CSD2;
    default:
        return method;
    }
}

// Memory types of the scanout buffers: MALUM_FB_PRIMARY + index. Buffer 0 is the framebuffer,
// buffer 1 the first driver buffer; 2 and 3 exist with malum_scanout_buffers=3 or 4.
// The second display has the same buffers from MALUM_FB_SECOND on.
enum MalumDisplayMemory {
    MALUM_FB_PRIMARY = 0xFB00,
    MALUM_FB_BACK = 0xFB01,
    MALUM_FB_SECOND = 0xFB04,
    MALUM_FB_LAST = 0xFB07,
    MALUM_DISPLAY_BUFFERS = MALUM_FB_SECOND - MALUM_FB_PRIMARY,
};

// Optional third WAIT_SEQNO input. Only the submitting client can cancel
// its own pending job. Active jobs must finish before scratch is reusable.
enum { MALUM_WAIT_RELEASE = 1 };

// MALUM_JOB_CACHE_SYNC: the kernel cleans and invalidates the listed buffers before the job and after it.
// MALUM_JOB_MARKS_READS (render jobs): MALUM_JOB_READS is set in the handles of buffers the job cannot write. The CPU's
// lines of those are still right after the job, so only the maintenance before it runs. Kernels that take a range in
// MALUM_SYNC_BUFFER know the flag.
enum { MALUM_JOB_BUFFERS = 64, MALUM_JOB_CACHE_SYNC = 1, MALUM_JOB_MARKS_READS = 2 };
#define MALUM_JOB_READS 0x80000000u

// MALUM_SYNC_BUFFER takes a handle, or a handle, a GPU address and a length: only the cache lines with those bytes.
// A line at either end is cleaned as well as invalidated, so what else the CPU wrote in it is kept. Buffers of a heap
// share a handle, which is why the place is an address. Older kernels answer kIOReturnBadArgument to three inputs.
enum { MALUM_CACHE_LINE = 64 };
// The bytes [*first, *first + *count) of a buffer at 'va' to maintain; 0 when the range is empty or leaves the buffer.
static inline int malum_sync_range(uint64_t va, uint64_t size, uint64_t address, uint64_t bytes,
                                   uint64_t *first, uint64_t *count) {
    if (!bytes || address < va) return 0;
    const uint64_t offset = address - va;
    if (offset > size || bytes > size - offset) return 0;
    const uint64_t line = MALUM_CACHE_LINE, start = offset & ~(line - 1);
    uint64_t end = offset + bytes;
    if (end & (line - 1)) end = (end | (line - 1)) + 1;
    *first = start;
    *count = (end < size ? end : size) - start;
    return 1;
}

// Handles uniquely identify driver allocations. Imported surfaces must first
// be excluded by the kernel, since two handles can refer to the same storage.
static inline int malum_disjoint_jobs(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb) {
    if (!na || !nb || na > MALUM_JOB_BUFFERS || nb > MALUM_JOB_BUFFERS) return 0;
    for (uint32_t i = 0; i < na; ++i)
        for (uint32_t j = 0; j < nb; ++j)
            if (a[i] == b[j]) return 0;
    return 1;
}

// True when cand can safely pre-clean its BOs while cur's RCL is about to run:
// no BO written by cur (bit clear in cur_reads) may appear in cand's BO list.
// Callers must also require private_memory on both jobs so handles uniquely identify storage.
static inline int malum_can_overlap_cache_sync(const uint32_t *cur, uint32_t ncur, uint64_t cur_reads,
                                               const uint32_t *cand, uint32_t ncand) {
    if (ncur > MALUM_JOB_BUFFERS || ncand > MALUM_JOB_BUFFERS) return 0;
    for (uint32_t i = 0; i < ncur; ++i) {
        if ((cur_reads >> i) & 1ULL) continue;
        for (uint32_t j = 0; j < ncand; ++j)
            if (cur[i] == cand[j]) return 0;
    }
    return 1;
}

// GET_INFO returns 26 words followed by four 64-bit counters.
typedef struct {
    uint32_t hub_ident0, hub_ident1, hub_ident2, hub_ident3;
    uint32_t core_ident0, core_ident1, core_ident2;
    uint32_t ver, iprev, total_qpus, va_width, pa_width, board_rev;
    uint32_t arm_cur_hz, arm_meas_hz, arm_max_hz;
    uint32_t v3d_cur_hz, v3d_meas_hz, v3d_max_hz;
    uint32_t temp_millic, throttled;
    uint32_t self_test_pass, self_test_mbps, csd_self_test_pass, csd_gflops_x10;
    uint32_t fb_blit_avg_us;
    uint64_t fb_blits, tfu_jobs, cl_jobs, csd_jobs;
} MalumGpuInfo;

typedef struct {
    uint32_t icfg, iia, iis, ica, iua, ioa, ios, ioc;
    uint32_t coef[4];
} MalumTfuJob;

typedef struct {
    uint32_t bcl_start, bcl_end, rcl_start, rcl_end;
    uint32_t qma, qms, qts;
} MalumClJob;

typedef struct {
    uint32_t cfg[7], cfg7;
} MalumCsdJob;

typedef struct {
    MalumClJob cl;
    uint32_t pre_sync_count, post_sync_count;
    uint32_t pre_sync_handles[32], post_sync_handles[4];
} MalumClBatch;

typedef struct {
    MalumClJob cl;
    uint32_t flags, bo_count, bo_handles[MALUM_JOB_BUFFERS];
} MalumQueuedCl;

typedef struct {
    MalumTfuJob tfu;
    uint32_t flags, bo_count, bo_handles[MALUM_JOB_BUFFERS];
} MalumQueuedTfu;

typedef struct {
    MalumCsdJob csd;
    uint32_t bo_count, bo_handles[MALUM_JOB_BUFFERS];
} MalumQueuedCsd;

// The optional sixth queue statistic counts completed render/compute pairs.
enum { MALUM_QUEUE_PAIRED = 5, MALUM_QUEUE_WORDS = 6 };

// QUERY_QUEUE with one input, a seqno of the caller's own, appends four words
// about that job when it failed on the GPU (zeros otherwise, or once its record
// has aged out). A failed WAIT_SEQNO cannot carry them: MIG returns no outputs
// with an error. Kernels without this ignore the input and return six words.
//   [6] reason | faults << 8 | flags << 16 | CT0CS[15:0] << 32 | CT1CS[15:0] << 48,
//       faults: page-table faults the job ran past before it failed (255 = more)
//   [7] the faulting GPU address, or the control list address at a timeout
//   [8] buffer handle | offset into it, or bytes past its end, << 32
//   [9] microseconds the failing phase had run
enum { MALUM_QUEUE_DETAIL = 6, MALUM_QUEUE_DETAIL_WORDS = 10 };

enum MalumJobFailure {
    MALUM_FAIL_NONE,
    MALUM_FAIL_OFFLINE,      // driver offline: not run
    MALUM_FAIL_BLOCKED,      // within 1 s of a failed reset: not run
    MALUM_FAIL_FLUSH,        // the GPU MMU flush before it timed out
    MALUM_FAIL_BCL_MMU,      // MMU fault while binning
    MALUM_FAIL_BCL_OOM,      // binner out of tile memory and overflow
    MALUM_FAIL_BCL_TIMEOUT,  // binning ran past its deadline
    MALUM_FAIL_RCL_MMU,      // MMU fault while rendering
    MALUM_FAIL_RCL_TIMEOUT,  // rendering ran past its deadline
    MALUM_FAIL_CLEAN,        // the L2T clean after it timed out
    MALUM_FAIL_PIPE_MMU,     // MMU fault while it rendered beside the next job's binning
    MALUM_FAIL_PIPE_TIMEOUT, // deadline while it rendered beside the next job's binning
    MALUM_FAIL_PREV,         // binned ahead, lost with the job before it
    MALUM_FAIL_PAIR_MMU,     // MMU fault while paired with a compute job
    MALUM_FAIL_PAIR_TIMEOUT, // deadline while paired with a compute job
    MALUM_FAIL_TFU,
    MALUM_FAIL_CSD,
    MALUM_FAIL_COUNT
};

enum {
    MALUM_FAILF_VA = 1,        // [7] is the faulting address
    MALUM_FAILF_IN_BO = 2,     // ... inside buffer [8]
    MALUM_FAILF_PAST_BO = 4,   // ... past the end of buffer [8]
    MALUM_FAILF_FREED = 8,     // ... inside buffer [8], released since
    MALUM_FAILF_LISTED = 16,   // buffer [8] is in the job's buffer list
    MALUM_FAILF_MOVING = 32,   // the control list was still advancing at the timeout
    MALUM_FAILF_RESET = 64,    // the GPU was reset after the failure
    MALUM_FAILF_BLOCKED = 128, // ... and that reset failed
    // bits 8..11: MALUM_FAILF_WHERE
    MALUM_FAILF_WRITE = 4096, // the MMU fault was a write to a page without write permission
    MALUM_FAILF_CAP = 8192    // ... an address past the MMU's limit. Neither: the page is not mapped,
                              // and the hardware does not say whether it was read or written
};

// A render list that stopped: (flags >> MALUM_FAILF_WHERE_SHIFT) & MALUM_FAILF_WHERE_MASK
// says where its reader was at [7], and [8] holds the buffer and the offset into the place.
enum { MALUM_FAILF_WHERE_SHIFT = 8, MALUM_FAILF_WHERE_MASK = 0xf };
enum MalumFailWhere {
    MALUM_WHERE_UNKNOWN,
    MALUM_WHERE_RCL,        // the job's render control list
    MALUM_WHERE_GENERIC,    // a generic tile list the RCL points at
    MALUM_WHERE_TILE_LISTS, // the tile lists the binner wrote
    MALUM_WHERE_OTHER,      // some other buffer
    MALUM_WHERE_COUNT
};

static inline const char *malum_fail_where(unsigned where) {
    static const char *const names[MALUM_WHERE_COUNT] = {"", "render list", "generic tile list",
                                                         "binned tile lists", "buffer"};
    return where < MALUM_WHERE_COUNT ? names[where] : "?";
}

static inline const char *malum_fail_name(unsigned reason) {
    static const char *const names[MALUM_FAIL_COUNT] = {
        "none",        "offline",  "recovery-blocked", "mmu-flush",   "bcl-mmu",  "bcl-oom",
        "bcl-timeout", "rcl-mmu",  "rcl-timeout",      "cache-clean", "pipe-mmu", "pipe-timeout",
        "prev-job",    "pair-mmu", "pair-timeout",     "tfu",         "csd"};
    return reason < MALUM_FAIL_COUNT ? names[reason] : "?";
}

#ifdef __cplusplus
#define MALUM_JOB_CHECK static_assert
#else
#define MALUM_JOB_CHECK _Static_assert
#endif
#define MALUM_JOB_LAYOUT(type, bytes, member, offset)                                                        \
    MALUM_JOB_CHECK(sizeof(type) == bytes && __builtin_offsetof(type, member) == offset, #type " ABI")

MALUM_JOB_LAYOUT(MalumGpuInfo, 136, ver, 28);
MALUM_JOB_LAYOUT(MalumGpuInfo, 136, total_qpus, 36);
MALUM_JOB_LAYOUT(MalumGpuInfo, 136, fb_blits, 104);
MALUM_JOB_LAYOUT(MalumTfuJob, 48, ioc, 28);
MALUM_JOB_LAYOUT(MalumClJob, 28, qma, 16);
MALUM_JOB_LAYOUT(MalumCsdJob, 32, cfg7, 28);
MALUM_JOB_LAYOUT(MalumClBatch, 180, pre_sync_handles, 36);
MALUM_JOB_LAYOUT(MalumClBatch, 180, post_sync_handles, 164);
MALUM_JOB_LAYOUT(MalumQueuedCl, 292, bo_handles, 36);
MALUM_JOB_LAYOUT(MalumQueuedTfu, 312, bo_handles, 56);
MALUM_JOB_LAYOUT(MalumQueuedCsd, 292, bo_handles, 36);
#undef MALUM_JOB_LAYOUT
#undef MALUM_JOB_CHECK
