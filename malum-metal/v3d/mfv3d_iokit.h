/* mfv3d_iokit.h - libmfv3d backend over the Malum kernel's IOAccelV3DUserClient
 * (malum-kext/malum_v3d_service.cpp), using only the existing selectors:
 *   0 GET_INFO, 2 CREATE_BO, 3 FREE_BO, 4 SUBMIT_TFU, 5 SUBMIT_CL, 7 CACHE_SYNC
 * and clientMemoryForType(type = BO handle) for CPU mappings.
 *
 * Queued CL and compute submissions use completion sequence numbers.
 * CPU access and release are ordered after the last resource use. */
#ifndef MFV3D_IOKIT_H
#define MFV3D_IOKIT_H

#include "mfv3d.h"
#include "../../malum-kext/v3d_jobs.h"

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
    bool borrowed;           /* conn belongs to someone else (mf_iokit_attach) */
    uint64_t last_seqno;
    uint32_t wait_timeout_us; /* WAIT_SEQNO timeout for synchronous submits (default 2 s) */
    struct mf_wait_note last_wait;
};

/* "; ..." describing k->last_wait for an error message, or "" (always NUL-terminated). */
void mf_iokit_describe_wait(const struct mf_iokit *k, char *buf, size_t size);

extern const struct mf_backend_ops mf_iokit_ops;

/* Use a user client someone else opened (e.g. the Metal stand-in's), so BO
 * handles are shared with it; close does not close the connection. */
bool mf_iokit_attach(struct mf_iokit *k, uint32_t conn, FILE *log);

/* Find RavynV3DAccelerator, open a user client and read GET_INFO. */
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
