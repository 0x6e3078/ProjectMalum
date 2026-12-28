/* SPDX-License-Identifier: MIT */
/* rv_overlap.h - how far a command buffer is that -commit did not wait for
 * (WindowServer rv_overlap_finish and application Stage-2 rv_app_overlap_finish). */
#ifndef RV_OVERLAP_H
#define RV_OVERLAP_H

enum {
    RV_OVERLAP_DONE = 0,   /* nothing left, or -commit waited */
    RV_OVERLAP_JOB,        /* committed, its GPU job still runs */
    RV_OVERLAP_SCHEDULED,  /* GPU job done, status == 3, scheduled handlers + await[0] run */
    RV_OVERLAP_COMPLETING, /* scheduled handlers done; unusing surfaces & setting status 4/5 */
    RV_OVERLAP_HANDLERS    /* status >= 4; completed handlers run */
};

static inline void rv_overlap_begin(int *phase) {
    __atomic_store_n(phase, RV_OVERLAP_JOB, __ATOMIC_RELEASE);
}

/* once the GPU job has run, status is 3 (Scheduled), and drawables are presented */
static inline void rv_overlap_schedule(int *phase, void (*run_scheduled)(void *), void *ctx) {
    __atomic_store_n(phase, RV_OVERLAP_SCHEDULED, __ATOMIC_RELEASE);
    if (run_scheduled) run_scheduled(ctx);
    __atomic_store_n(phase, RV_OVERLAP_COMPLETING, __ATOMIC_RELEASE);
}

/* once the job has run and status is 4/5 (Completed/Error) */
static inline void rv_overlap_complete(int *phase, void (*run_handlers)(void *), void *ctx) {
    __atomic_store_n(phase, RV_OVERLAP_HANDLERS, __ATOMIC_RELEASE);
    if (run_handlers) run_handlers(ctx);
    __atomic_store_n(phase, RV_OVERLAP_DONE, __ATOMIC_RELEASE);
}

/* True only while the GPU job itself is still running (before Scheduled). */
static inline int rv_overlap_job_runs(const int *phase) {
    return __atomic_load_n(phase, __ATOMIC_ACQUIRE) == RV_OVERLAP_JOB;
}

/* -waitUntilScheduled waits until the GPU job and scheduled handlers finish, without blocking on
 * completed handlers. 'own_handler': caller is inside this command buffer's own scheduled/completed
 * handler, which cannot finish before the call returns. */
static inline int rv_overlap_waits_scheduled(const int *phase, int own_handler) {
    const int p = __atomic_load_n(phase, __ATOMIC_ACQUIRE);
    return p == RV_OVERLAP_JOB || (p == RV_OVERLAP_SCHEDULED && !own_handler);
}

/* -addCompletedHandler: waits until Completed/Error (RV_OVERLAP_HANDLERS or RV_OVERLAP_DONE)
 * for external threads, so they never race with cb->_completed. If called from cb's own scheduled
 * handler ('own_handler'), returns 0 so it appends to cb->_completed without self-deadlock;
 * rv_overlap_run_app_finish drains cb->_completed during RV_OVERLAP_COMPLETING. */
static inline int rv_overlap_before_completed(const int *phase, int own_handler) {
    const int p = __atomic_load_n(phase, __ATOMIC_ACQUIRE);
    if (p == RV_OVERLAP_JOB || p == RV_OVERLAP_COMPLETING) return 1;
    if (p == RV_OVERLAP_SCHEDULED && !own_handler) return 1;
    return 0;
}

/* -waitUntilCompleted returns after the completed handlers, as Metal's does. 'own_handler': the
 * caller is inside this command buffer's own scheduled or completed handler, and they cannot end
 * before it returns. */
static inline int rv_overlap_waits(const int *phase, int own_handler) {
    const int p = __atomic_load_n(phase, __ATOMIC_ACQUIRE);
    if (p == RV_OVERLAP_DONE) return 0;
    if (own_handler && (p == RV_OVERLAP_SCHEDULED || p == RV_OVERLAP_HANDLERS)) return 0;
    return 1;
}

/* Exact application Stage-2 async -commit retirement sequence (matches synchronous -commit order):
 *   1. render_barrier -> send_signals -> mark_scheduled (status 3) -> present (while useCount > 0)
 *   2. RV_OVERLAP_SCHEDULED: run_scheduled (scheduled handlers + await[0]) -> RV_OVERLAP_COMPLETING
 *   3. unuse (IOSurfaceDecrementUseCount AFTER present & scheduled, BEFORE completed)
 *   4. take_late_completed -> mark_completed (status 4/5) -> release_slot
 *   5. RV_OVERLAP_HANDLERS: run_completed (completed + late handlers) -> RV_OVERLAP_DONE
 *   6. await_completed (await[1]) */
struct rv_overlap_app_ops {
    void (*render_barrier)(void *ctx);
    void (*send_signals)(void *ctx);
    void (*mark_scheduled)(void *ctx);
    void (*present)(void *ctx);
    void (*run_scheduled)(void *ctx);
    void (*unuse)(void *ctx);
    void (*take_late_completed)(void *ctx);
    void (*mark_completed)(void *ctx);
    void (*release_slot)(void *ctx);
    void (*run_completed)(void *ctx);
    void (*await_completed)(void *ctx);
};

static inline void rv_overlap_run_app_finish(int *phase, const struct rv_overlap_app_ops *ops, void *ctx) {
    if (ops->render_barrier) ops->render_barrier(ctx);
    if (ops->send_signals) ops->send_signals(ctx);
    if (ops->mark_scheduled) ops->mark_scheduled(ctx);
    if (ops->present) ops->present(ctx);
    rv_overlap_schedule(phase, ops->run_scheduled, ctx);
    if (ops->unuse) ops->unuse(ctx);
    if (ops->take_late_completed) ops->take_late_completed(ctx);
    if (ops->mark_completed) ops->mark_completed(ctx);
    if (ops->release_slot) ops->release_slot(ctx);
    rv_overlap_complete(phase, ops->run_completed, ctx);
    if (ops->await_completed) ops->await_completed(ctx);
}

#endif
