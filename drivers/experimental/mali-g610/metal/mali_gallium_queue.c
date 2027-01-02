/* SPDX-License-Identifier: MIT */
/* The jobs the Mali-G610 still has, and everything that waits for them (mfrp_wait_* and the others).
 *
 * The kernel queue runs the streams of our one group strictly one after another, so a job may use what an
 * earlier one writes without a wait. A wait is needed only where the CPU takes part: to read or write the
 * memory itself, to copy a texture the GPU can't use in place, and to clean its cache over a GPU write.
 */
#include "mali_gallium_queue.h"
#include "mali_scanout_internal.h"

#include <errno.h>
#include <pthread/qos.h>
#include <string.h>
#include <stdlib.h>
#include <os/log.h>

#include "panfrost/pan_fence.h"
#include "rk3588_mali_uapi.h"
#include "xf86drm.h"

/* A process may have this many surfaces marked as written (kMaxPerOwner in rk3588_mali_sync.hpp). */
#define MALI_QUEUE_SURFACES 16u
#define MALI_FENCE_NS 6000000000ULL

static struct {
    pthread_mutex_t lock;
    pthread_cond_t work, done;
    pthread_t thread;
    bool started, stopping;
    struct mali_job *head, *tail;
    _Atomic unsigned count;
    uint64_t bytes, last_seq, done_seq;
    _Atomic unsigned depth;
    _Atomic bool async;
} g_q = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .work = PTHREAD_COND_INITIALIZER,
    .done = PTHREAD_COND_INITIALIZER,
    .depth = 3u,
};

static uint64_t job_bytes(const struct mali_job *job) {
    return job->sync.staged_bytes + job->arena_bytes;
}

/* ---- Taking jobs off the queue ---- */

static bool wait_fence(struct mali_ctx *ctx, struct mali_job *job) {
    const bool signaled =
        job->fence && ctx->screen->fence_finish(ctx->screen, NULL, job->fence, MALI_FENCE_NS);
    if (signaled && !job->lost && !malum_drm_syncobj_lost(job->fence->syncobj)) return true;
    /* Stops what is queued behind it. Those jobs see their own loss, and mali_queue_admit() starts again once
     * the last of them is off the queue. */
    if (malum_drm_check_submission(0) == -ETIMEDOUT) ctx->undrained = true;
    return false;
}

static void *queue_thread(void *arg) {
    struct mali_ctx *ctx = arg;
    /* WindowServer's main thread waits for this one. */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_mutex_lock(&g_q.lock);
    for (;;) {
        while (!g_q.head && !g_q.stopping)
            pthread_cond_wait(&g_q.work, &g_q.lock);
        if (!g_q.head) break;
        struct mali_job *job = g_q.head;
        pthread_mutex_unlock(&g_q.lock);

        bool ok = wait_fence(ctx, job);
        struct mfrp_ticket *ticket = job->ticket;
        if (ticket) {
            ok &= mali_sync_post_finish(ctx, &job->sync);
            if (job->done) job->done(job->owner, ok);
        }

        pthread_mutex_lock(&g_q.lock);
        g_q.head = job->next;
        if (!g_q.head) g_q.tail = NULL;
        g_q.bytes -= job_bytes(job);
        g_q.done_seq = job->seq;
        atomic_fetch_sub(&g_q.count, 1u);
        job->ok = ok;
        job->finished = true; /* without a ticket the job is its caller's again */
        if (ticket) {
            if (!ok) __atomic_store_n(&ticket->failed, 1u, __ATOMIC_RELEASE);
            __atomic_sub_fetch(&ticket->outstanding, 1u, __ATOMIC_RELEASE); /* its owner may free it now */
        }
        pthread_cond_broadcast(&g_q.done);
        if (!ticket) continue;
        pthread_mutex_unlock(&g_q.lock);
        ctx->screen->fence_reference(ctx->screen, &job->fence, NULL);
        job->release(job->owner);
        pthread_mutex_lock(&g_q.lock);
    }
    pthread_mutex_unlock(&g_q.lock);
    return NULL;
}

void mali_queue_resolved(struct mfrp_ticket *ticket, bool ok) {
    pthread_mutex_lock(&g_q.lock);
    if (!ok) __atomic_store_n(&ticket->failed, 1u, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&ticket->outstanding, 1u, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g_q.done);
    pthread_mutex_unlock(&g_q.lock);
}

void mali_queue_shutdown(void) {
    if (!g_q.started) return;
    pthread_mutex_lock(&g_q.lock);
    g_q.stopping = true;
    pthread_cond_signal(&g_q.work);
    pthread_mutex_unlock(&g_q.lock);
    if (!pthread_equal(pthread_self(), g_q.thread)) pthread_join(g_q.thread, NULL);
}

bool mali_queue_start(struct mali_ctx *ctx) {
    g_q.started = pthread_create(&g_q.thread, NULL, queue_thread, ctx) == 0;
    return g_q.started;
}

static void wait_seq_locked(uint64_t seq) {
    while (g_q.done_seq < seq)
        pthread_cond_wait(&g_q.done, &g_q.lock);
}

static void wait_seq(uint64_t seq) {
    pthread_mutex_lock(&g_q.lock);
    wait_seq_locked(seq);
    pthread_mutex_unlock(&g_q.lock);
}

/* ---- Letting a job in ---- */

static bool lists_sid(const uint32_t *sids, unsigned count, uint32_t sid) {
    for (unsigned i = 0u; i < count; ++i)
        if (sids[i] == sid) return true;
    return false;
}

static bool queue_writes_sid_locked(uint32_t sid) {
    for (const struct mali_job *j = g_q.head; j; j = j->next)
        if (lists_sid(j->sync.write_sids, j->sync.write_sid_count, sid)) return true;
    return false;
}

/* Whether the CPU would get in the way of what `prior` still has to write. */
static bool cpu_conflicts(const struct mali_sync_set *s, const struct mali_job *prior) {
    const uint32_t cpu = MALI_USE_CPU | MALI_USE_CLEANS;
    if (prior->sync.uses_all || s->uses_all) return true;
    for (unsigned i = 0u; i < s->use_count; ++i) {
        const struct mali_bo_use *u = &s->uses[i];
        if (!(u->flags & cpu)) continue;
        if ((u->flags & MALI_USE_CPU) && mali_sync_writes_sid(&prior->sync, u->sid)) return true;
        for (unsigned k = 0u; k < prior->sync.use_count; ++k) {
            const struct mali_bo_use *p = &prior->sync.uses[k];
            if (!(p->flags & MALI_USE_WRITES)) continue;
            if (p->handle != u->handle && !(u->sid && p->sid == u->sid)) continue;
            /* Whoever writes a texture with the CPU waits for its users first (mfrp_wait_cpu). So nothing
             * has been written since that job cleaned it, and cleaning again writes nothing back. */
            if (!(u->flags & MALI_USE_CPU) && p->handle == u->handle && (p->flags & MALI_USE_CLEANS))
                continue;
            return true;
        }
    }
    return false;
}

/* The job to wait for before `job` can be encoded, 0 for none. */
static uint64_t blocking_seq(const struct mali_job *job) {
    uint64_t seq = 0u;
    pthread_mutex_lock(&g_q.lock);
    if (g_q.head) {
        const struct mali_sync_set *s = &job->sync;
        uint32_t sids[MALI_QUEUE_SURFACES];
        unsigned sid_count = 0u;
        bool full = atomic_load(&g_q.count) >= atomic_load(&g_q.depth) ||
                    g_q.bytes + job_bytes(job) > MALI_QUEUE_BYTES;
        for (const struct mali_job *j = g_q.head; j && !full; j = j->next) {
            for (unsigned i = 0u; i < j->sync.write_sid_count && !full; ++i) {
                if (lists_sid(sids, sid_count, j->sync.write_sids[i])) continue;
                if (sid_count == MALI_QUEUE_SURFACES)
                    full = true;
                else
                    sids[sid_count++] = j->sync.write_sids[i];
            }
        }
        for (unsigned i = 0u; i < s->write_sid_count && !full; ++i) {
            if (lists_sid(sids, sid_count, s->write_sids[i])) continue;
            if (sid_count == MALI_QUEUE_SURFACES)
                full = true;
            else
                sids[sid_count++] = s->write_sids[i];
        }
        if (full) {
            seq = g_q.head->seq;
        }
        /* A lost submission ends when all jobs that went down with it are off the queue. */
        if (malum_drm_submission_failed()) {
            seq = g_q.tail->seq;
        }
        for (const struct mali_job *j = g_q.head; j; j = j->next)
            if (j->seq > seq && cpu_conflicts(s, j)) {
                seq = j->seq;
            }
    }
    pthread_mutex_unlock(&g_q.lock);
    return seq;
}

/* Surfaces that another process may still be drawing to. Our own jobs come first in the kernel queue. */
static unsigned foreign_surfaces(const struct mali_sync_set *s, uint32_t sids[MALI_MAX_TRACKED_SURFS]) {
    unsigned count = 0u;
    pthread_mutex_lock(&g_q.lock);
    for (unsigned i = 0u; i < s->wait_sid_count; ++i)
        if (!queue_writes_sid_locked(s->wait_sids[i])) sids[count++] = s->wait_sids[i];
    pthread_mutex_unlock(&g_q.lock);
    return count;
}

bool mali_queue_admit(struct mali_ctx *ctx, struct mali_job *job) {
    struct mali_sync_set *s = &job->sync;
    uint64_t deadline = 0u;
    for (;;) {
        mali_ctx_lock(ctx);
        if (!ctx->initialized || ctx->failed || s->overflow) break;
        const uint64_t seq = blocking_seq(job);
        if (seq) {
            mali_ctx_unlock(ctx);
            wait_seq(seq);
            continue;
        }
        if (malum_drm_submission_failed() && !mali_recover_locked(ctx)) break;

        uint32_t sids[MALI_MAX_TRACKED_SURFS];
        const unsigned count = foreign_surfaces(s, sids);
        if (!mali_sync_wait_surfaces(sids, count, 1u)) {
            mali_ctx_unlock(ctx);
            const uint64_t now = mali_now_us();
            if (!deadline) deadline = now + MALI_SURFACE_WAIT_US;
            if (now >= deadline || !mali_sync_wait_surfaces(sids, count, (unsigned)(deadline - now)))
                return false;
            continue;
        }
        s->wait_sid_done = s->wait_sid_count;
        if (mali_sync_pre_submit(ctx, s)) {
            return true;
        }
        mali_queue_cancel(ctx, job);
        break;
    }
    mali_ctx_unlock(ctx);
    return false;
}

void mali_queue_cancel(struct mali_ctx *ctx, struct mali_job *job) {
    (void)mali_sync_post_finish(ctx, &job->sync);
}

/* ---- Submission ---- */

void mali_queue_submit(struct mali_ctx *ctx, struct mali_job *job, struct mfrp_ticket *ticket) {
    ctx->pipe->flush(ctx->pipe, &job->fence, 0);
    /* pan_job.c only logs a refused submission, and the fence may then be the one of the job before. */
    job->lost = !job->fence || malum_drm_submission_failed() ||
                (ctx->pipe->get_device_reset_status &&
                 ctx->pipe->get_device_reset_status(ctx->pipe) != PIPE_NO_RESET);
    job->ticket = ticket;
    job->next = NULL;
    pthread_mutex_lock(&g_q.lock);
    job->seq = ++g_q.last_seq;
    if (g_q.tail)
        g_q.tail->next = job;
    else
        g_q.head = job;
    g_q.tail = job;
    g_q.bytes += job_bytes(job);
    atomic_fetch_add(&g_q.count, 1u);
    pthread_cond_signal(&g_q.work);
    pthread_mutex_unlock(&g_q.lock);
}

static int recover_if_idle(void *arg) {
    struct mali_ctx *ctx = arg;
    mali_ctx_lock(ctx);
    if (!atomic_load(&g_q.count) && !ctx->failed && malum_drm_submission_failed())
        (void)mali_recover_locked(ctx);
    mali_ctx_unlock(ctx);
    return !ctx->failed;
}

bool mali_queue_wait(struct mali_ctx *ctx, struct mali_job *job) {
    pthread_mutex_lock(&g_q.lock);
    while (!job->finished)
        pthread_cond_wait(&g_q.done, &g_q.lock);
    pthread_mutex_unlock(&g_q.lock);
    if (job->ok) return true;
    /* The next job would do this too. Work that goes on without us must not find a dead group first. */
    (void)mali_gpu_call(recover_if_idle, ctx);
    return false;
}

bool mali_queue_finish(struct mali_ctx *ctx, struct mali_job *job) {
    const bool ok = mali_sync_post_finish(ctx, &job->sync);
    if (job->fence) ctx->screen->fence_reference(ctx->screen, &job->fence, NULL);
    return ok;
}

bool mali_queue_async(void) {
    return atomic_load(&g_q.async);
}

/* A single recording slot preserves the order of independent command buffers on the shared
 * pipe. During admission and replay the slot remains visible to CPU waiters. No slot lock
 * is held while waiting for a fence, invoking a damage callback or taking the context lock. */
struct render_batch {
    struct mali_job job;
    struct mali_disposal disposal;
    struct mfrp_ticket *ticket;
    unsigned count;
    struct mali_job *passes[MALI_QUEUE_MAX];
    bool barrier[MALI_QUEUE_MAX], failed;
};
static pthread_mutex_t recording = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t published = PTHREAD_COND_INITIALIZER;
static struct render_batch *pending;
static struct mfrp_ticket *publishing;

static void batch_done(void *owner, bool ok) {
    struct render_batch *b = owner;
    for (unsigned i = 0; i < b->count; ++i)
        b->passes[i]->done(b->passes[i]->owner, ok && !b->failed);
}

static void batch_free(void *owner) {
    struct render_batch *b = owner;
    for (unsigned i = 0; i < b->count; ++i)
        b->passes[i]->release(b->passes[i]->owner);
    free(b);
}

static void retire_batch(void *owner) {
    struct render_batch *b = owner;
    mali_gpu_dispose(&b->disposal, batch_free, b);
}

static int publish(void *arg) {
    struct render_batch *b = arg;
    struct mali_ctx *ctx = mali_ctx_get();
    if (!mali_queue_admit(ctx, &b->job)) {
        batch_done(b, false);
        batch_free(b);
        return 0;
    }
    for (unsigned i = 0; i < b->count; ++i) {
        char err[256] = "attachment import failed";
        if (b->barrier[i]) ctx->pipe->memory_barrier(ctx->pipe, PIPE_BARRIER_ALL);
        if (!b->passes[i]->replay(b->passes[i]->owner, err, sizeof(err))) {
            os_log_error(OS_LOG_DEFAULT, "[malum:mali] batch pass %u: %{public}s", i, err);
            b->failed = true;
            __atomic_store_n(&b->ticket->failed, 1u, __ATOMIC_RELEASE);
            break;
        }
    }
    /* Even a failed replay can leave previously issued draws in the context. */
    mali_queue_submit(ctx, &b->job, b->ticket);
    mali_ctx_unlock(ctx);
    return 1;
}

static void lock_recording(void) {
    pthread_mutex_lock(&recording);
    while (publishing)
        pthread_cond_wait(&published, &recording);
}

static void drain_locked(void) {
    struct render_batch *b = pending;
    if (!b) return;
    pending = NULL;
    publishing = b->ticket;
    pthread_mutex_unlock(&recording);
    if (!mali_gpu_record(publish, b, &b->job, b->ticket)) {
        __atomic_store_n(&b->ticket->failed, 1u, __ATOMIC_RELEASE);
        batch_done(b, false);
        batch_free(b);
    }
    pthread_mutex_lock(&recording);
    publishing = NULL;
    pthread_cond_broadcast(&published);
}

bool mali_batch_record(struct mali_job *p, struct mfrp_ticket *ticket, bool combine) {
    if (mali_gpu_child()) return false;
    const struct mali_sync_set *s = &p->sync;
    if (s->overflow || s->uses_all) return false;
    if (s->cpu_result) return false;
    if (p->staged_attachment) return false;
    if (s->write_sid_count > MALI_QUEUE_SURFACES) return false;
    if (job_bytes(p) > MALI_QUEUE_BYTES) combine = false;
    lock_recording();
    if (!combine) drain_locked();
    bool barrier = false;
    if (pending) {
        struct mali_sync_set combined;
        mali_sync_copy(&combined, &pending->job.sync);
        if (pending->ticket != ticket || pending->count == MALI_QUEUE_MAX ||
            job_bytes(&pending->job) > MALI_QUEUE_BYTES - job_bytes(p) ||
            !mali_sync_merge(&combined, s, &barrier) || combined.write_sid_count > MALI_QUEUE_SURFACES) {
            drain_locked();
            barrier = false;
        } else
            mali_sync_copy(&pending->job.sync, &combined);
    }
    if (!pending) {
        pending = calloc(1, sizeof(*pending));
        if (!pending) {
            pthread_mutex_unlock(&recording);
            return false;
        }
        pending->ticket = ticket;
        pending->job.owner = pending;
        pending->job.done = batch_done;
        pending->job.release = retire_batch;
        mali_sync_copy(&pending->job.sync, s);
    }
    pending->job.arena_bytes += p->arena_bytes;
    pending->barrier[pending->count] = barrier;
    pending->passes[pending->count++] = p;
    if (!combine) drain_locked();
    pthread_mutex_unlock(&recording);
    return true;
}

static void drain_ticket(struct mfrp_ticket *ticket) {
    if (mali_gpu_child()) return;
    pthread_mutex_lock(&recording);
    /* A full FIFO can block publication. An unrelated ticket may already finish. */
    while (publishing && (!ticket || ticket == publishing))
        pthread_cond_wait(&published, &recording);
    if (pending && (!ticket || pending->ticket == ticket)) drain_locked();
    pthread_mutex_unlock(&recording);
}

void mali_batch_commit(struct mfrp_ticket *ticket) {
    drain_ticket(ticket);
}
void mali_batch_drain(void) {
    drain_ticket(NULL);
}

static bool recorded_access(uint32_t handle, uint32_t sid, uint64_t lo, uint64_t hi, bool wait,
                            enum mali_access how) {
    bool found = false;
    lock_recording();
    if (pending) {
        const struct mali_sync_set *s = &pending->job.sync;
        for (unsigned i = 0; i < s->use_count; ++i) {
            const struct mali_bo_use *u = &s->uses[i];
            if (handle != u->handle && !(sid && sid == u->sid)) continue;
            if (how == MALI_ACCESS_OWES_INV && !(u->flags & MALI_USE_OWES_INV)) continue;
            if (how != MALI_ACCESS_NAMES && u->noted && !(u->flags & MALI_USE_WRITES) &&
                (hi <= u->lo || lo >= u->hi))
                continue;
            found = true;
            if (wait) drain_locked();
            break;
        }
    }
    pthread_mutex_unlock(&recording);
    return mali_gpu_access(handle, sid, lo, hi, wait, how) || found;
}

/* ---- Who still uses what ---- */

static bool idle(void) {
    return !atomic_load(&g_q.count);
}

static const struct mali_bo_use *find_use(const struct mali_job *job, uint32_t handle) {
    for (unsigned i = 0u; i < job->sync.use_count; ++i)
        if (job->sync.uses[i].handle == handle) return &job->sync.uses[i];
    return NULL;
}

/* The last job that uses bytes [lo, hi) of the memory, 0 for none. */
static uint64_t last_use_locked(uint32_t handle, uint64_t lo, uint64_t hi) {
    uint64_t seq = 0u;
    for (const struct mali_job *j = g_q.head; j; j = j->next) {
        const struct mali_bo_use *u = find_use(j, handle);
        const bool part = u && u->noted && !(u->flags & MALI_USE_WRITES);
        if (j->sync.uses_all || (u && (!part || (lo < u->hi && u->lo < hi)))) seq = j->seq;
    }
    return seq;
}

bool mali_queue_writes(uint32_t handle) {
    bool writes = false;
    pthread_mutex_lock(&g_q.lock);
    for (const struct mali_job *j = g_q.head; j && !writes; j = j->next) {
        const struct mali_bo_use *u = find_use(j, handle);
        writes = j->sync.uses_all || (u && (u->flags & MALI_USE_WRITES));
    }
    pthread_mutex_unlock(&g_q.lock);
    return writes;
}

int mfrp_range_busy(uint32_t handle, uint64_t lo, uint64_t hi) {
    if (lo == hi) return 0;
    if (mali_gpu_child()) return 1;
    if (handle && recorded_access(handle, 0, lo, hi, false, MALI_ACCESS_BYTES)) return 1;
    if (!handle || idle()) return 0;
    pthread_mutex_lock(&g_q.lock);
    const int busy = last_use_locked(handle, lo, hi) != 0u;
    pthread_mutex_unlock(&g_q.lock);
    return busy;
}

void mfrp_wait_range(uint32_t handle, uint64_t lo, uint64_t hi) {
    if (lo == hi || mali_gpu_child()) return;
    if (handle) recorded_access(handle, 0, lo, hi, true, MALI_ACCESS_BYTES);
    if (!handle || idle()) return;
    pthread_mutex_lock(&g_q.lock);
    wait_seq_locked(last_use_locked(handle, lo, hi));
    pthread_mutex_unlock(&g_q.lock);
}

void mali_queue_wait_encoded(uint32_t handle) {
    if (mali_gpu_child() || !handle) return;
    recorded_access(handle, 0, 0, UINT64_MAX, true, MALI_ACCESS_NAMES);
}

int mfrp_resource_busy(uint32_t handle) {
    return mfrp_range_busy(handle, 0u, UINT64_MAX);
}
void mfrp_wait_resource(uint32_t handle) {
    mfrp_wait_range(handle, 0u, UINT64_MAX);
}
void mfrp_wait_draw(uint32_t handle) {
    mfrp_wait_resource(handle);
}
/* No pass is kept back here, so `reads_stay` has nothing to spare. */
void mfrp_wait_cpu(uint32_t handle, int reads_stay) {
    (void)reads_stay;
    mfrp_wait_resource(handle);
}

void mfrp_wait_queued_access(uint32_t handle, uint32_t sid, int presync) {
    if (mali_gpu_child()) return;
    recorded_access(handle, sid, 0, UINT64_MAX, true, presync ? MALI_ACCESS_BYTES : MALI_ACCESS_OWES_INV);
    if ((!handle && !sid) || idle()) return;
    uint64_t seq = 0u;
    pthread_mutex_lock(&g_q.lock);
    for (const struct mali_job *j = g_q.head; j; j = j->next) {
        if (j->sync.uses_all) seq = j->seq;
        for (unsigned i = 0u; i < j->sync.use_count; ++i) {
            const struct mali_bo_use *u = &j->sync.uses[i];
            if (((handle && u->handle == handle) || (sid && u->sid == sid)) &&
                (presync || (u->flags & MALI_USE_OWES_INV)))
                seq = j->seq;
        }
    }
    wait_seq_locked(seq);
    pthread_mutex_unlock(&g_q.lock);
}

void mfrp_desktop_barrier(void) {
    if (mali_gpu_child()) return;
    mali_batch_drain();
    mali_gpu_access(0, 0, 0, UINT64_MAX, true, MALI_ACCESS_BYTES);
    mali_queue_wait_submitted();
}

void mali_queue_wait_submitted(void) {
    if (idle()) return;
    pthread_mutex_lock(&g_q.lock);
    wait_seq_locked(g_q.last_seq);
    pthread_mutex_unlock(&g_q.lock);
}
void mfrp_draw_barrier(void) {
    mfrp_desktop_barrier();
}

int mfrp_finish(struct mfrp_ticket *ticket) {
    if (mali_gpu_child()) return 0;
    mali_batch_commit(ticket);
    if (__atomic_load_n(&ticket->outstanding, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&g_q.lock);
        while (__atomic_load_n(&ticket->outstanding, __ATOMIC_ACQUIRE))
            pthread_cond_wait(&g_q.done, &g_q.lock);
        pthread_mutex_unlock(&g_q.lock);
    }
    return !__atomic_load_n(&ticket->failed, __ATOMIC_ACQUIRE);
}

void mfrp_set_async(int on) {
    atomic_store(&g_q.async, on != 0);
}
void mfrp_set_depth(unsigned n) {
    if (mali_gpu_child()) return;
    atomic_store(&g_q.depth, n < 1u ? 1u : n > MALI_QUEUE_MAX ? MALI_QUEUE_MAX : n);
}
