/* SPDX-License-Identifier: MIT */
/* Work of the Mali back end that the GPU still has: one ordered list for render passes and compute.
 *
 * Only the replay thread records in the Gallium pipe. Shaders are made and deleted on any thread (Mesa patch
 * 0009). The list has a lock of its own, and one thread takes jobs off it in submission order as their fences
 * signal. That thread doesn't hold ctx->lock while it waits, and nobody waits for the list with ctx->lock held.
 */
#pragma once

#include "mali_gallium_ctx.h"
#include "mali_batch.h"

struct mali_job {
    struct mali_sync_set sync;
    bool staged_attachment;
    uint64_t arena_bytes; /* memory `owner` keeps until the job is done */

    /* Of a job nobody waits for. `done` (or NULL) runs on the queue's thread before the ticket hears of the
     * job. `release` runs after it, when the ticket may be gone, and frees the job. Neither may wait for the
     * queue. */
    void *owner;
    bool (*replay)(struct mfrp_pass *, char *, size_t);
    void (*done)(void *owner, bool ok);
    void (*release)(void *owner);

    /* The queue's own. */
    struct mali_job *next;
    uint64_t seq;
    struct pipe_fence_handle *fence;
    struct mfrp_ticket *ticket;
    bool lost, finished, ok;
};

bool mali_sync_merge(struct mali_sync_set *dst, const struct mali_sync_set *src, bool *barrier);
bool mali_batch_record(struct mali_job *p, struct mfrp_ticket *ticket, bool combine);
void mali_batch_drain(void);

#define MALI_QUEUE_MAX 64u
#define MALI_QUEUE_BYTES (64ull << 20)
bool mali_queue_start(struct mali_ctx *ctx);
void mali_queue_shutdown(void);
void mali_queue_resolved(struct mfrp_ticket *ticket, bool ok);

/* call borrows arguments until return. record transfers ownership on success,
 * reserving the ticket until run hands it to submit or reports failure. */
int mali_gpu_call(int (*run)(void *), void *arg);
bool mali_gpu_record(int (*run)(void *), void *arg, const struct mali_job *job, struct mfrp_ticket *ticket);
enum mali_access {
    MALI_ACCESS_BYTES,    /* uses [lo, hi) */
    MALI_ACCESS_OWES_INV, /* the same, and owes the CPU an invalidate */
    MALI_ACCESS_NAMES, /* names the memory, even if it says that it reads no byte: replay still imports it */
};
bool mali_gpu_access(uint32_t handle, uint32_t sid, uint64_t lo, uint64_t hi, bool wait,
                     enum mali_access how);
bool mali_gpu_child(void);
bool mali_gpu_owner(void);
struct mali_disposal {
    struct mali_disposal *next;
    void (*destroy)(void *);
    void *object;
};
void mali_gpu_dispose(struct mali_disposal *d, void (*destroy)(void *), void *object);

/* Takes ctx->lock and keeps it if the job may be encoded now: its caches are clean, its surfaces are marked as
 * written, and what the CPU will copy for it isn't still being drawn. False: the lock is not held, and nothing
 * is left to undo. */
bool mali_queue_admit(struct mali_ctx *ctx, struct mali_job *job);
/* Gives back an admitted job that was not submitted. */
void mali_queue_cancel(struct mali_ctx *ctx, struct mali_job *job);

/* Hands everything recorded in the Gallium context to the GPU as `job` (ctx->lock held). With a ticket the
 * queue owns the job from here on. Without one the caller calls mali_queue_wait and mali_queue_finish. */
void mali_queue_submit(struct mali_ctx *ctx, struct mali_job *job, struct mfrp_ticket *ticket);
/* Waits without ctx->lock. False if the GPU did not do the work; the context has recovered if it can. */
bool mali_queue_wait(struct mali_ctx *ctx, struct mali_job *job);
/* Lets the CPU and other processes see the result (ctx->lock not needed), and forgets the fence. */
bool mali_queue_finish(struct mali_ctx *ctx, struct mali_job *job);

/* Waits until everything that names the memory has been encoded. The GPU may still use it. */
void mali_queue_wait_encoded(uint32_t handle);

/* Whether queued work writes the memory. */
bool mali_queue_writes(uint32_t handle);
bool mali_queue_async(void);
