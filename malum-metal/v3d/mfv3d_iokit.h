/* mfv3d_iokit.h - libmfv3d backend over the Malum kernel's IOAccelV3DUserClient
 * (drivers/v3d71/malum_v3d_service.cpp), using only the existing selectors:
 *   0 GET_INFO, 2 CREATE_BO, 3 FREE_BO, 4 SUBMIT_TFU, 5 SUBMIT_CL, 7 CACHE_SYNC
 * and clientMemoryForType(type = BO handle) for CPU mappings.
 *
 * Queued CL and compute submissions use completion sequence numbers.
 * CPU access and release are ordered after the last resource use. */
#ifndef MFV3D_IOKIT_H
#define MFV3D_IOKIT_H

#include "mfv3d.h"
#include "../../drivers/v3d71/v3d_jobs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The last WAIT_SEQNO that failed: what was waited for, how long, and what the kernel then
 * reported about the queue and the job (QUERY_QUEUE of that seqno, v3d_jobs.h). */
struct mf_wait_note {
    uint64_t seqno; /* 0: no failed wait since the last submit */
    uint32_t kr;
    uint32_t timeout_us;
    uint64_t waited_us;
    uint32_t words; /* how many of q[] the kernel filled */
    uint64_t q[MALUM_QUEUE_DETAIL_WORDS];
};

struct mf_iokit {
    uint32_t service; /* io_service_t */
    uint32_t conn;    /* io_connect_t */
    MalumGpuInfo info;
    uint64_t last_job_us; /* kernel-measured duration of the last submit */
    uint32_t last_kr;     /* kern_return_t of the last failing call */
    uint32_t live_bos;
    bool queued_compute;     /* extended queue statistics and CSD2 */
    unsigned render_pending; /* retained AIR passes on this connection */
    bool csd_queue;          /* queue compute (CSD2) behind earlier jobs even without retained passes */
    /* csasync: the next queued compute job that needs no cache maintenance after it is not waited for;
     * csd_seqno is its number, 0 if it has run */
    bool csd_async;
    uint64_t csd_seqno;
    bool borrowed; /* conn belongs to someone else (mf_iokit_attach) */
    uint64_t last_seqno;
    uint32_t wait_timeout_us; /* WAIT_SEQNO timeout for synchronous submits (default 2 s) */
    struct mf_wait_note last_wait;
    /* job census (mf_perf_tracing): the last queued job, run alone. Submit to retired, and what its
    * binning alone took when it was run a second time (the kernel's clock); 0 = no binning. */
    uint32_t census_us, census_bin_us;
};

/* "; ..." describing k->last_wait for an error message, or "" (always NUL-terminated). */
void mf_iokit_describe_wait(const struct mf_iokit *k, char *buf, size_t size);

/* seqcache: a wait for a job that an earlier wait saw retired asks the kernel only if a later or the same
 * job failed (after Pectin's completed-job cache by Cosmo, MIT). Off by default. */
extern bool mf_iokit_seq_cache;
/* a job that finds the kernel's queue full waits for room (default), whoever filled it */
extern bool mf_iokit_wait_room;

/* CPU cache maintenance. "ranges": where a job uses a known part of a buffer, only that part. "reads": none after a
 * job for buffers it cannot write. Both need a kernel that knows them, which is asked once. */
void mf_iokit_set_cleaning(bool ranges, bool reads);
bool mf_iokit_cleans_reads(void);
/* who asks, for the frame log */
enum mf_clean_caller {
    MF_CLEAN_RENDER,
    MF_CLEAN_COMPUTE_BEFORE,
    MF_CLEAN_COMPUTE_AFTER,
    MF_CLEAN_TILING, /* texture copies for sampling */
    MF_CLEAN_BLIT,   /* buffer and texture copies of the blit encoder */
    MF_CLEAN_APP,    /* didModifyRange: and buffers made from bytes */
    MF_CLEAN_CALLERS
};
struct mf_clean_total {
    uint64_t calls, ns, bytes; /* bytes: of ranges, what a whole buffer has is the kernel's to say */
};
void mf_clean_totals(struct mf_clean_total out[MF_CLEAN_CALLERS]);
/* The buffer's lines with [va, va + bytes), or all of them (0 bytes, or the range was refused). */
uint32_t mf_iokit_clean(uint32_t conn, uint32_t handle, uint32_t va, uint32_t bytes,
                        enum mf_clean_caller who);

extern const struct mf_backend_ops mf_iokit_ops;

/* Use a user client someone else opened (e.g. the Metal stand-in's), so BO
 * handles are shared with it; close does not close the connection. */
bool mf_iokit_attach(struct mf_iokit *k, uint32_t conn, FILE *log);

/* Find MalumV3DAccelerator, open a user client and read GET_INFO. */
bool mf_iokit_open(struct mf_iokit *k, FILE *log);
/* Close the user client; the kernel frees any BO this client still owns. */
void mf_iokit_close(struct mf_iokit *k);
/* CACHE_SYNC (clean + invalidate the CPU cache lines of a BO). */
bool mf_iokit_cache_sync(struct mf_iokit *k, const struct mf_bo *bo);
/* uAPI v2 async CL submit: returns seqno (> 0) on success, 0 on failure.
 * When s->bo_nosync_mask != 0, skips kernel-wide cache sync (pre-syncs only
 * non-nosync BOs) and sets *out_need_post_sync = true so the caller syncs
 * the target BO after mf_iokit_wait_seqno(). */
uint64_t mf_iokit_submit_cl_async(struct mf_iokit *k, const struct mf_submit_cl *s, bool *out_need_post_sync);
/* Complete cache maintenance after an asynchronous render receipt. */
bool mf_iokit_finish_cl(struct mf_iokit *k, const struct mf_submit_cl *s, uint64_t seqno, bool post);
/* uAPI v2 wait for a submitted seqno; false on timeout or GPU failure. */
bool mf_iokit_wait_seqno(struct mf_iokit *k, uint64_t seqno);
/* uAPI v2 TFU (SUBMIT_TFU2): queued behind this client's earlier jobs, so it
 * reads what they wrote and later jobs read what it writes, without a wait.
 * Pre-syncs the BOs outside s->bo_pre_nosync_mask now. A job that needs a
 * post-sync (a CPU-visible destination) is refused: returns 0 without
 * submitting, as on failure. Returns the seqno (> 0) otherwise. */
uint64_t mf_iokit_submit_tfu_async(struct mf_iokit *k, const struct mf_submit_tfu *s);

#ifdef __cplusplus
}
#endif

#endif
