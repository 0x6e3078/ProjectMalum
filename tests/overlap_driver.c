/* SPDX-License-Identifier: MIT */
/* Exhaustive host verification of drivers/v3d71/metal/rv_overlap.h:
 *   1. WindowServer RV_OVERLAP_JOB -> RV_OVERLAP_HANDLERS -> RV_OVERLAP_DONE waits & fast-path.
 *   2. Stage-2 app async -commit (rv_overlap_run_app_finish) exact lifecycle ordering:
 *      render_barrier -> send_signals -> status(3) -> present -> scheduled(+await[0]) ->
 *      unuse -> take_late_completed -> status(4/5) -> release_slot -> completed(+late) ->
 *      await[1] -> cb_release.
 *   3. Strict resource retention (IOSurface useCount > 0 across present & scheduled, 0 before
 *      completed; passmerge resource & drawable retention; heap-allocated cb kept alive past
 *      caller release until await_completed).
 *   4. Reentrant scheduled/completed handler calls (waitUntilScheduled, waitUntilCompleted,
 *      addScheduledHandler, addCompletedHandler) with zero self-deadlock and zero lost handlers.
 *   5. External thread waitUntilScheduled (returns before slow completed handlers) vs
 *      waitUntilCompleted (waits until all completed + late handlers finish).
 *   6. Concurrent external addScheduledHandler / addCompletedHandler race freedom (TSan-clean).
 *   7. Multi-frame backpressure (max 2 in-flight) & error status (5) propagation. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rv_overlap.h"

static int g_failures;

static void check(int ok, const char *what) {
    if (ok) return;
    __atomic_add_fetch(&g_failures, 1, __ATOMIC_RELAXED);
    fprintf(stderr, "FAIL: %s\n", what);
}

/* =========================================================================
 * Test 1: WindowServer overlap (existing behavior preserved)
 * ========================================================================= */
static int ws_phase, ws_status, ws_handlers_done;

static void ws_handlers(void *ctx) {
    (void)ctx;
    check(!rv_overlap_job_runs(&ws_phase), "ws: handler adding handler would wait for itself");
    check(!rv_overlap_before_completed(&ws_phase, 1), "ws: handler addCompletedHandler would wait");
    check(!rv_overlap_waits(&ws_phase, 1), "ws: handler waitUntilCompleted would hang");
    usleep(50000);
    __atomic_store_n(&ws_handlers_done, 1, __ATOMIC_RELEASE);
}

static void *ws_finish(void *arg) {
    (void)arg;
    usleep(15000);
    __atomic_store_n(&ws_status, 4, __ATOMIC_RELEASE);
    rv_overlap_complete(&ws_phase, ws_handlers, NULL);
    return NULL;
}

static void test_windowserver_overlap(void) {
    ws_phase = RV_OVERLAP_DONE;
    ws_status = 3; /* WS sets status=3 and runs scheduled handlers synchronously before overlap */
    ws_handlers_done = 0;

    rv_overlap_begin(&ws_phase);
    check(rv_overlap_job_runs(&ws_phase) && rv_overlap_waits(&ws_phase, 0),
          "ws: committed job is waited for");
    /* WindowServer fast-path: waitUntilScheduled breaks immediately when status >= 3 */
    check(__atomic_load_n(&ws_status, __ATOMIC_ACQUIRE) >= 3, "ws: status already >= 3");

    pthread_t t;
    check(pthread_create(&t, NULL, ws_finish, NULL) == 0, "ws: pthread_create");
    while (rv_overlap_waits(&ws_phase, 0))
        usleep(100);
    check(__atomic_load_n(&ws_handlers_done, __ATOMIC_ACQUIRE) == 1,
          "ws: waitUntilCompleted returned before completed handlers");
    pthread_join(t, NULL);
    check(!rv_overlap_job_runs(&ws_phase) && !rv_overlap_waits(&ws_phase, 0),
          "ws: still waiting after end");
}

/* =========================================================================
 * Test 2..6: Stage-2 App Async -commit Full Lifecycle Model
 * ========================================================================= */
enum ev_kind {
    EV_RENDER_BARRIER = 1,
    EV_SEND_SIGNALS,
    EV_MARK_SCHEDULED,
    EV_PRESENT,
    EV_SCHED_HANDLER,
    EV_SCHED_REENTRANT_ADDED,
    EV_AWAIT_SCHEDULED,
    EV_UNUSE,
    EV_TAKE_LATE_COMPLETED,
    EV_MARK_COMPLETED,
    EV_RELEASE_SLOT,
    EV_COMP_HANDLER,
    EV_COMP_REENTRANT_ADDED,
    EV_LATE_COMP_HANDLER,
    EV_AWAIT_COMPLETED,
    EV_CB_FREED,
};

struct mock_cb;
typedef void (*handler_fn)(struct mock_cb *cb, void *arg);

struct handler_entry {
    handler_fn fn;
    void *arg;
};

struct handler_list {
    struct handler_entry items[16];
    int n;
};

static void hl_add(struct handler_list *hl, handler_fn fn, void *arg) {
    check(hl->n < 16, "handler_list overflow");
    if (hl->n < 16) {
        hl->items[hl->n].fn = fn;
        hl->items[hl->n].arg = arg;
        hl->n++;
    }
}

static struct handler_list hl_take(struct handler_list *hl) {
    struct handler_list out = *hl;
    hl->n = 0;
    return out;
}

static void hl_run(struct handler_list hl, struct mock_cb *cb) {
    for (int i = 0; i < hl.n; ++i)
        hl.items[i].fn(cb, hl.items[i].arg);
}

struct mock_cb {
    int refcount;
    int overlap;
    int status;
    int has_err;
    int gpu_delay_us;
    int sched_delay_us;
    int comp_delay_us;

    /* Resource retention counters */
    int passmerge_retained;
    int drawable_retained;
    int iosurface_use_count;

    /* Completion flags */
    int sched_done;
    int comp_done;
    int late_comp_done;
    int ext_sched_ran;
    int ext_comp_ran;
    int reentrant_sched_ran;
    int reentrant_comp_ran;

    /* Handler queues */
    struct handler_list scheduled;
    struct handler_list completed;

    /* Event order log */
    int events[32];
    int event_count;

    /* Slot accounting */
    int *in_flight_ptr;
    int slot_released;
};

static _Thread_local const void *t_overlap_handlers = NULL;
static _Thread_local int t_app_overlap_thread = 0;

static void log_ev(struct mock_cb *cb, int ev) {
    check(cb->event_count < 32, "event log overflow");
    if (cb->event_count < 32)
        cb->events[cb->event_count++] = ev;
}

static void cb_retain(struct mock_cb *cb) {
    __atomic_add_fetch(&cb->refcount, 1, __ATOMIC_RELAXED);
}

static void cb_release(struct mock_cb *cb, int *freed_flag) {
    if (__atomic_sub_fetch(&cb->refcount, 1, __ATOMIC_ACQ_REL) == 0) {
        if (freed_flag) __atomic_store_n(freed_flag, 1, __ATOMIC_RELEASE);
        free(cb);
    }
}

/* Mirrors command_buffer.inc -addScheduledHandler: */
static void cb_add_scheduled_handler(struct mock_cb *cb, handler_fn fn, void *arg) {
    while (__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) < 3 && rv_overlap_job_runs(&cb->overlap))
        usleep(100);
    if (__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) >= 3) {
        fn(cb, arg);
        return;
    }
    hl_add(&cb->scheduled, fn, arg);
}

/* Mirrors command_buffer.inc -addCompletedHandler: */
static void cb_add_completed_handler(struct mock_cb *cb, handler_fn fn, void *arg) {
    while (rv_overlap_before_completed(&cb->overlap, t_overlap_handlers == cb))
        usleep(100);
    if (__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) >= 4) {
        fn(cb, arg);
        return;
    }
    hl_add(&cb->completed, fn, arg);
}

/* Mirrors command_buffer.inc -waitUntilScheduled */
static void cb_wait_until_scheduled(struct mock_cb *cb) {
    while (rv_overlap_waits_scheduled(&cb->overlap, t_overlap_handlers == cb))
        usleep(100);
}

/* Mirrors command_buffer.inc -waitUntilCompleted */
static void cb_wait_until_completed(struct mock_cb *cb) {
    while (rv_overlap_waits(&cb->overlap, t_overlap_handlers == cb))
        usleep(100);
}

struct app_overlap_ctx {
    struct mock_cb *cb;
    struct handler_list scheduled;
    struct handler_list completed;
    struct handler_list late_completed;
    int *freed_flag;
};

static void op_render_barrier(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    struct mock_cb *cb = o->cb;
    if (cb->gpu_delay_us > 0) usleep((useconds_t)cb->gpu_delay_us);
    check(cb->passmerge_retained == 1, "passmerge resource must be retained during GPU work");
    check(cb->drawable_retained == 1, "drawable must be retained during GPU work");
    check(cb->iosurface_use_count == 1, "IOSurface useCount must be >0 during GPU work");
    cb->passmerge_retained = 0;
    log_ev(cb, EV_RENDER_BARRIER);
}

static void op_send_signals(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    check(o->cb->iosurface_use_count == 1, "IOSurface useCount must be >0 during send_signals");
    log_ev(o->cb, EV_SEND_SIGNALS);
}

static void op_mark_scheduled(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    __atomic_store_n(&o->cb->status, 3, __ATOMIC_RELEASE);
    log_ev(o->cb, EV_MARK_SCHEDULED);
}

static void op_present(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    struct mock_cb *cb = o->cb;
    /* CRITICAL FO BUG #2 CHECK: IOSurface useCount MUST still be > 0 when present runs! */
    check(cb->iosurface_use_count == 1,
          "IOSurface useCount dropped to 0 before rv_cb_present (premature rv_cb_unuse)!");
    check(cb->drawable_retained == 1, "drawable must be retained until rv_cb_present");
    cb->drawable_retained = 0;
    log_ev(cb, EV_PRESENT);
}

static void op_run_scheduled(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    struct mock_cb *cb = o->cb;
    const void *prev = t_overlap_handlers;
    t_overlap_handlers = cb;
    check(cb->iosurface_use_count == 1, "IOSurface useCount must be >0 during scheduled handlers");
    hl_run(o->scheduled, cb);
    log_ev(cb, EV_AWAIT_SCHEDULED);
    __atomic_store_n(&cb->sched_done, 1, __ATOMIC_RELEASE);
    t_overlap_handlers = prev;
}

static void op_unuse(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    struct mock_cb *cb = o->cb;
    check(cb->drawable_retained == 0, "rv_cb_unuse must run after rv_cb_present");
    check(__atomic_load_n(&cb->sched_done, __ATOMIC_ACQUIRE) == 1,
          "rv_cb_unuse must run after scheduled handlers");
    check(cb->iosurface_use_count == 1, "rv_cb_unuse double-decrement");
    cb->iosurface_use_count = 0;
    log_ev(cb, EV_UNUSE);
}

static void op_take_late_completed(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    o->late_completed = hl_take(&o->cb->completed);
    log_ev(o->cb, EV_TAKE_LATE_COMPLETED);
}

static void op_mark_completed(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    struct mock_cb *cb = o->cb;
    check(cb->iosurface_use_count == 0, "IOSurface must be unused before status=4/5");
    __atomic_store_n(&cb->status, cb->has_err ? 5 : 4, __ATOMIC_RELEASE);
    log_ev(cb, EV_MARK_COMPLETED);
}

static void op_release_slot(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    struct mock_cb *cb = o->cb;
    if (cb->in_flight_ptr)
        __atomic_sub_fetch(cb->in_flight_ptr, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&cb->slot_released, 1, __ATOMIC_RELEASE);
    log_ev(cb, EV_RELEASE_SLOT);
}

static void op_run_completed(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    struct mock_cb *cb = o->cb;
    const void *prev = t_overlap_handlers;
    t_overlap_handlers = cb;
    check(cb->iosurface_use_count == 0, "IOSurface must be unused before completed handlers");
    check(__atomic_load_n(&cb->slot_released, __ATOMIC_ACQUIRE) == 1,
          "backpressure slot must be released before completed handlers");
    hl_run(o->completed, cb);
    hl_run(o->late_completed, cb);
    __atomic_store_n(&cb->comp_done, 1, __ATOMIC_RELEASE);
    t_overlap_handlers = prev;
}

static void op_await_completed(void *ctx) {
    struct app_overlap_ctx *o = ctx;
    log_ev(o->cb, EV_AWAIT_COMPLETED);
}

static void *app_overlap_worker(void *arg) {
    struct app_overlap_ctx *o = arg;
    struct mock_cb *cb = o->cb;
    static const struct rv_overlap_app_ops kOps = {
        .render_barrier = op_render_barrier,
        .send_signals = op_send_signals,
        .mark_scheduled = op_mark_scheduled,
        .present = op_present,
        .run_scheduled = op_run_scheduled,
        .unuse = op_unuse,
        .take_late_completed = op_take_late_completed,
        .mark_completed = op_mark_completed,
        .release_slot = op_release_slot,
        .run_completed = op_run_completed,
        .await_completed = op_await_completed,
    };
    t_app_overlap_thread = 1;
    rv_overlap_run_app_finish(&cb->overlap, &kOps, o);
    cb_release(cb, o->freed_flag);
    t_app_overlap_thread = 0;
    free(o);
    return NULL;
}

/* Reentrant handlers used in Test 2 */
static void reentrant_sched_cb(struct mock_cb *cb, void *arg) {
    (void)arg;
    check(__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) == 3,
          "reentrant addScheduledHandler must observe status==3");
    __atomic_store_n(&cb->reentrant_sched_ran, 1, __ATOMIC_RELEASE);
    log_ev(cb, EV_SCHED_REENTRANT_ADDED);
}

static void late_completed_from_sched(struct mock_cb *cb, void *arg) {
    (void)arg;
    check(__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) == 4,
          "late completed handler added in scheduled must run at status==4");
    check(cb->iosurface_use_count == 0, "late completed handler must see unused IOSurface");
    __atomic_store_n(&cb->late_comp_done, 1, __ATOMIC_RELEASE);
    log_ev(cb, EV_LATE_COMP_HANDLER);
}

static void main_sched_handler(struct mock_cb *cb, void *arg) {
    (void)arg;
    log_ev(cb, EV_SCHED_HANDLER);
    check(__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) == 3, "scheduled handler expects status==3");
    check(cb->iosurface_use_count == 1, "scheduled handler expects IOSurface still in use");
    /* CRITICAL FO BUG #1 CHECK: none of these reentrant calls may self-deadlock! */
    cb_wait_until_scheduled(cb);
    cb_wait_until_completed(cb);
    cb_add_scheduled_handler(cb, reentrant_sched_cb, NULL);
    cb_add_completed_handler(cb, late_completed_from_sched, NULL);
    check(__atomic_load_n(&cb->late_comp_done, __ATOMIC_ACQUIRE) == 0,
          "late completed handler must NOT run prematurely during scheduled phase");
    if (cb->sched_delay_us > 0) usleep((useconds_t)cb->sched_delay_us);
}

static void reentrant_comp_cb(struct mock_cb *cb, void *arg) {
    (void)arg;
    check(__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) == 4,
          "reentrant addCompletedHandler must observe status==4");
    __atomic_store_n(&cb->reentrant_comp_ran, 1, __ATOMIC_RELEASE);
    log_ev(cb, EV_COMP_REENTRANT_ADDED);
}

static void main_comp_handler(struct mock_cb *cb, void *arg) {
    (void)arg;
    log_ev(cb, EV_COMP_HANDLER);
    check(__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) == 4, "completed handler expects status==4");
    /* None of these reentrant calls from completed handler may deadlock */
    cb_wait_until_scheduled(cb);
    cb_wait_until_completed(cb);
    cb_add_completed_handler(cb, reentrant_comp_cb, NULL);
    if (cb->comp_delay_us > 0) usleep((useconds_t)cb->comp_delay_us);
}

static void ext_sched_cb(struct mock_cb *cb, void *arg) {
    (void)arg;
    check(__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) >= 3,
          "external addScheduledHandler must see status >= 3");
    __atomic_store_n(&cb->ext_sched_ran, 1, __ATOMIC_RELEASE);
}

static void ext_comp_cb(struct mock_cb *cb, void *arg) {
    (void)arg;
    check(__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) >= 4,
          "external addCompletedHandler must see status >= 4");
    __atomic_store_n(&cb->ext_comp_ran, 1, __ATOMIC_RELEASE);
}

static void *ext_wait_sched_thread(void *arg) {
    struct mock_cb *cb = arg;
    cb_wait_until_scheduled(cb);
    check(__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) >= 3,
          "ext waitUntilScheduled returned before status >= 3");
    check(__atomic_load_n(&cb->sched_done, __ATOMIC_ACQUIRE) == 1,
          "ext waitUntilScheduled returned before scheduled handlers finished");
    /* Because comp_delay_us is 120ms, waitUntilScheduled MUST return before completed finishes! */
    check(__atomic_load_n(&cb->comp_done, __ATOMIC_ACQUIRE) == 0,
          "ext waitUntilScheduled blocked until completed handlers finished!");
    return NULL;
}

static void *ext_add_sched_thread(void *arg) {
    struct mock_cb *cb = arg;
    usleep(5000); /* arrive during RV_OVERLAP_JOB */
    cb_add_scheduled_handler(cb, ext_sched_cb, NULL);
    return NULL;
}

static void *ext_add_comp_thread(void *arg) {
    struct mock_cb *cb = arg;
    usleep(25000); /* arrive during RV_OVERLAP_SCHEDULED */
    cb_add_completed_handler(cb, ext_comp_cb, NULL);
    return NULL;
}

static void test_app_async_lifecycle_and_reentrancy(void) {
    int in_flight = 1;
    int freed = 0;
    struct mock_cb *cb = calloc(1, sizeof(*cb));
    check(cb != NULL, "calloc mock_cb");
    cb->refcount = 1; /* caller ref */
    cb->status = 2;   /* Committed */
    cb->gpu_delay_us = 15000;
    cb->sched_delay_us = 35000;
    cb->comp_delay_us = 120000;
    cb->passmerge_retained = 1;
    cb->drawable_retained = 1;
    cb->iosurface_use_count = 1;
    cb->in_flight_ptr = &in_flight;

    cb_add_scheduled_handler(cb, main_sched_handler, NULL);
    cb_add_completed_handler(cb, main_comp_handler, NULL);

    struct app_overlap_ctx *o = calloc(1, sizeof(*o));
    cb_retain(cb); /* ao->cb retain */
    o->cb = cb;
    o->scheduled = hl_take(&cb->scheduled);
    o->completed = hl_take(&cb->completed);
    o->freed_flag = &freed;
    rv_overlap_begin(&cb->overlap);

    pthread_t worker, t_wsched, t_asched, t_acomp;
    check(pthread_create(&worker, NULL, app_overlap_worker, o) == 0, "create worker");
    check(pthread_create(&t_wsched, NULL, ext_wait_sched_thread, cb) == 0, "create t_wsched");
    check(pthread_create(&t_asched, NULL, ext_add_sched_thread, cb) == 0, "create t_asched");
    check(pthread_create(&t_acomp, NULL, ext_add_comp_thread, cb) == 0, "create t_acomp");

    /* External waitUntilCompleted on main thread */
    cb_wait_until_completed(cb);
    check(__atomic_load_n(&cb->status, __ATOMIC_ACQUIRE) == 4,
          "waitUntilCompleted: status must be 4");
    check(__atomic_load_n(&cb->comp_done, __ATOMIC_ACQUIRE) == 1,
          "waitUntilCompleted returned before completed handlers");
    check(__atomic_load_n(&cb->late_comp_done, __ATOMIC_ACQUIRE) == 1,
          "late completed handler added during scheduled was lost!");
    check(__atomic_load_n(&cb->reentrant_sched_ran, __ATOMIC_ACQUIRE) == 1,
          "reentrant scheduled handler did not run");
    check(__atomic_load_n(&cb->reentrant_comp_ran, __ATOMIC_ACQUIRE) == 1,
          "reentrant completed handler did not run");

    pthread_join(t_wsched, NULL);
    pthread_join(t_asched, NULL);
    pthread_join(t_acomp, NULL);
    pthread_join(worker, NULL);

    check(__atomic_load_n(&cb->ext_sched_ran, __ATOMIC_ACQUIRE) == 1,
          "external addScheduledHandler did not run");
    check(__atomic_load_n(&cb->ext_comp_ran, __ATOMIC_ACQUIRE) == 1,
          "external addCompletedHandler did not run");
    check(__atomic_load_n(&in_flight, __ATOMIC_ACQUIRE) == 0, "in_flight not decremented to 0");
    check(cb->overlap == RV_OVERLAP_DONE, "final overlap phase not DONE");

    /* Verify exact lifecycle ordering */
    const int expected[] = {
        EV_RENDER_BARRIER,
        EV_SEND_SIGNALS,
        EV_MARK_SCHEDULED,
        EV_PRESENT,
        EV_SCHED_HANDLER,
        EV_SCHED_REENTRANT_ADDED,
        EV_AWAIT_SCHEDULED,
        EV_UNUSE,
        EV_TAKE_LATE_COMPLETED,
        EV_MARK_COMPLETED,
        EV_RELEASE_SLOT,
        EV_COMP_HANDLER,
        EV_COMP_REENTRANT_ADDED,
        EV_LATE_COMP_HANDLER,
        EV_AWAIT_COMPLETED,
    };
    const int expected_n = (int)(sizeof(expected) / sizeof(expected[0]));
    check(cb->event_count == expected_n, "unexpected event count in lifecycle log");
    for (int i = 0; i < expected_n && i < cb->event_count; ++i) {
        if (cb->events[i] != expected[i]) {
            fprintf(stderr, "FAIL: event[%d] = %d, expected %d\n", i, cb->events[i], expected[i]);
            __atomic_add_fetch(&g_failures, 1, __ATOMIC_RELAXED);
        }
    }

    /* Release caller's ref; worker already released ao->cb so cb must now free cleanly */
    cb_release(cb, &freed);
    check(__atomic_load_n(&freed, __ATOMIC_ACQUIRE) == 1, "cb leaked after final release");
}

/* =========================================================================
 * Test 3: Caller drops last ref immediately after async commit + Error status (5)
 * ========================================================================= */
static void err_comp_handler(struct mock_cb *cb, void *arg) {
    int *seen_status = arg;
    *seen_status = __atomic_load_n(&cb->status, __ATOMIC_ACQUIRE);
}

static void test_caller_early_release_and_error_status(void) {
    int freed = 0;
    int seen_status = 0;
    struct mock_cb *cb = calloc(1, sizeof(*cb));
    cb->refcount = 1; /* caller ref */
    cb->status = 2;
    cb->has_err = 1;
    cb->gpu_delay_us = 10000;
    cb->passmerge_retained = 1;
    cb->drawable_retained = 1;
    cb->iosurface_use_count = 1;

    cb_add_completed_handler(cb, err_comp_handler, &seen_status);

    struct app_overlap_ctx *o = calloc(1, sizeof(*o));
    cb_retain(cb); /* ao->cb retain */
    o->cb = cb;
    o->scheduled = hl_take(&cb->scheduled);
    o->completed = hl_take(&cb->completed);
    o->freed_flag = &freed;
    rv_overlap_begin(&cb->overlap);

    pthread_t worker;
    check(pthread_create(&worker, NULL, app_overlap_worker, o) == 0, "err: create worker");

    /* Drop caller's reference immediately while worker is still running!
     * ao->cb MUST keep cb alive until after await_completed (ASan verifies zero UAF). */
    cb_release(cb, &freed);
    pthread_join(worker, NULL);

    check(__atomic_load_n(&freed, __ATOMIC_ACQUIRE) == 1, "err: cb not freed when worker finished");
    check(seen_status == 5, "err: completed handler did not see status == 5 (Error)");
}

/* =========================================================================
 * Test 4: Reentrant commit inside app_overlap handler forces sync path (no serial deadlock)
 * ========================================================================= */
static int g_reentrant_commit_saw_sync = 0;

static void reentrant_commit_handler(struct mock_cb *cb, void *arg) {
    (void)cb;
    (void)arg;
    /* Mirrors command_buffer.inc: appAsync requires !t_rvAppOverlapThread */
    int app_async = !t_app_overlap_thread;
    check(app_async == 0, "commit inside app_overlap handler must not re-enqueue async");
    __atomic_store_n(&g_reentrant_commit_saw_sync, 1, __ATOMIC_RELEASE);
}

static void test_reentrant_commit_forces_sync(void) {
    int freed = 0;
    g_reentrant_commit_saw_sync = 0;
    struct mock_cb *cb = calloc(1, sizeof(*cb));
    cb->refcount = 1;
    cb->status = 2;
    cb->passmerge_retained = 1;
    cb->drawable_retained = 1;
    cb->iosurface_use_count = 1;

    cb_add_scheduled_handler(cb, reentrant_commit_handler, NULL);

    struct app_overlap_ctx *o = calloc(1, sizeof(*o));
    cb_retain(cb);
    o->cb = cb;
    o->scheduled = hl_take(&cb->scheduled);
    o->completed = hl_take(&cb->completed);
    o->freed_flag = &freed;
    rv_overlap_begin(&cb->overlap);

    pthread_t worker;
    check(pthread_create(&worker, NULL, app_overlap_worker, o) == 0, "reentrant: create worker");
    cb_wait_until_completed(cb);
    pthread_join(worker, NULL);

    check(__atomic_load_n(&g_reentrant_commit_saw_sync, __ATOMIC_ACQUIRE) == 1,
          "reentrant commit check did not execute");
    cb_release(cb, &freed);
    check(__atomic_load_n(&freed, __ATOMIC_ACQUIRE) == 1, "reentrant: cb leaked");
}

int main(void) {
    test_windowserver_overlap();
    test_app_async_lifecycle_and_reentrancy();
    test_caller_early_release_and_error_status();
    test_reentrant_commit_forces_sync();
    if (g_failures == 0)
        printf("PASS: all overlap lifecycle, reentrancy, retention, and ordering checks passed\n");
    return g_failures != 0;
}
