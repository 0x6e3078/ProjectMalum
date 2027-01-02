/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Calls into the kernel driver. */
#include <pthread.h>
#include <stdio.h>

#include "malum_drm_chain.h"
#include "malum_drm_internal.h"
#include "../mali_scanout_internal.h"

/* The kernel takes one call at a time per connection. The others wait here already, in turn. Streams don't take part:
 * they run beside the other calls, so that a thread can allocate while the GPU works. */
static pthread_mutex_t g_kernel_lock;

static void init_kernel_lock(void) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpolicy_np(&attr, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
    pthread_mutex_init(&g_kernel_lock, &attr);
    pthread_mutexattr_destroy(&attr);
}

void malum_drm_kernel_enter(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, init_kernel_lock);
    pthread_mutex_lock(&g_kernel_lock);
}

void malum_drm_kernel_leave(void) {
    pthread_mutex_unlock(&g_kernel_lock);
}

kern_return_t malum_drm_call_scalar(io_connect_t conn, uint32_t selector, const uint64_t *in,
                                    uint32_t in_count, uint64_t *out, uint32_t *out_count) {
    malum_drm_kernel_enter();
    kern_return_t kr = IOConnectCallScalarMethod(conn, selector, in, in_count, out, out_count);
    /* All three creation calls return a handle followed by two scalar results. */
    if (!kr && (selector == MALUM_MALI_BO_ALLOC || selector == MALUM_MALI_BO_IMPORT_IOSURFACE ||
                selector == MALUM_MALI_HEAP_CREATE)) {
        const bool heap = selector == MALUM_MALI_HEAP_CREATE;
        const bool handle =
            *out_count && out[0] && out[0] <= UINT32_MAX && (heap || out[0] >= MALUM_MALI_BO_HANDLE_BASE);
        if (*out_count != 3 || !handle || !out[2] || (heap && !out[1]) ||
            (!heap && out[2] > MALUM_MALI_MAX_BO_BYTES) ||
            (selector == MALUM_MALI_BO_ALLOC && out[2] < in[0])) {
            kr = kIOReturnIOError;
            if (handle) {
                uint32_t undo = heap ? MALUM_MALI_HEAP_DESTROY : MALUM_MALI_BO_FREE;
                kern_return_t err = IOConnectCallScalarMethod(conn, undo, out, 1, NULL, NULL);
                if (err)
                    fprintf(stderr, "malum_drm_mali: creation rollback failed (kr=0x%x)\n", (unsigned)err);
            }
        }
    }
    malum_drm_kernel_leave();
    return kr;
}

kern_return_t malum_drm_call_struct(io_connect_t conn, uint32_t selector, const void *in, size_t in_size,
                                    void *out, size_t *out_size) {
    malum_drm_kernel_enter();
    const kern_return_t kr = IOConnectCallStructMethod(conn, selector, in, in_size, out, out_size);
    malum_drm_kernel_leave();
    return kr;
}

// A group's worker stores this before its job's fence completes. Only the replay thread submits between the
// queue drain and scanout finish, and it reads this after that fence. The kernel shows nothing for any other number.
static _Atomic uint64_t stream_sequence;

uint64_t malum_drm_stream_sequence(void) {
    return atomic_load(&stream_sequence);
}

/* Whether the kernel ran it. Returns when the GPU is done with it. */
static bool run_stream(struct malum_drm_stream stream, uint32_t latest_flush, bool *timed_out) {
    const MalumMaliStreamSubmit req = {
        .timeout_us = MALUM_MALI_MAX_TIMEOUT_US,
        .cs_gpu_va = stream.va,
        .cs_size = stream.size,
        .latest_flush = latest_flush,
    };
    uint64_t out[2] = {0, 0};
    uint32_t count = 2u;
    const kern_return_t kr = IOConnectCallMethod(g_malum_drm_conn, MALUM_MALI_SUBMIT_STREAM, NULL, 0, &req,
                                                 sizeof(req), out, &count, NULL, NULL);
    atomic_store(&stream_sequence, kr == KERN_SUCCESS && count == 2 ? out[0] : 0);
    if (kr != KERN_SUCCESS)
        fprintf(stderr, "malum_drm_mali: stream submit failed (kr=0x%x va=0x%llx sz=%u)\n", (unsigned)kr,
                (unsigned long long)stream.va, stream.size);
    *timed_out = kr == kIOReturnTimeout;
    return kr == KERN_SUCCESS && count == 2;
}

unsigned malum_drm_run_streams(struct malum_drm_chain *chain, uint32_t group,
                               const struct malum_pending_job *const *jobs, unsigned count, bool *timed_out) {
    if (count > 1u && !chain->handle) (void)malum_drm_chain_open(chain, g_malum_drm_conn, group - 1u);
    unsigned done = 0u;
    while (count - done > 1u && chain->handle) {
        struct malum_drm_stream streams[MALUM_DRM_CHAIN_MAX];
        const unsigned left = count - done;
        for (unsigned i = 0u; i < left; ++i)
            streams[i] = (struct malum_drm_stream){jobs[done + i]->cs_va, jobs[done + i]->cs_size};
        const struct malum_drm_stream all = malum_drm_chain_write(chain, streams, left);
        const bool ran = run_stream(all, jobs[done]->latest_flush, timed_out);
        const unsigned ended = malum_drm_chain_finished(chain, left);
        /* The last one notes its end before the kernel's own work behind it, which may be what failed. */
        if (!ran) return done + (ended < left ? ended : left - 1u);
        if (!ended) return done;
        done += ended; /* fewer than all if they took long */
    }
    for (; done < count; ++done)
        if (!run_stream((struct malum_drm_stream){jobs[done]->cs_va, jobs[done]->cs_size},
                        jobs[done]->latest_flush, timed_out))
            break;
    return done;
}
