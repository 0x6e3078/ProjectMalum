/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Panthor async group workers, fences, binary/timeline syncobjs, and sync_file emulation
 * for Project Malum's RK3588 Mali-G610 DRM shim (companion to malum_drm_mali.c).
 *
 * Syncobj semantics derived from darwin-drm/drm_darwin.c of https://github.com/Ken-u/MaliMetal
 * (commit ed4d549, BSD-2-Clause-Patent) and MordorMinion/ProjectMalum, adapted to condition-variable
 * wakeup over Project Malum's IRQ-driven MALUM_MALI_SUBMIT_STREAM ioctl (zero busy-wait polling).
 */

#include "malum_drm_chain.h"
#include "malum_drm_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

struct drm_group {
    uint32_t id; /* 1..MALUM_DRM_MAX_GROUPS, 0 = unused */
    uint32_t generation;
    uint32_t queues;
    uint64_t next_seqno;
    uint64_t completed_seqno;
    uint64_t first_lost;
    uint32_t fatal;
    int active, unmap_failed;
    bool timed_out;
    int destroying, worker_done;
    uint32_t submitters;

    int mu_inited; /* q_mu and q_cv survive slot reuse */
    pthread_t thread;
    pthread_mutex_t q_mu;
    pthread_cond_t q_cv;
    struct malum_pending_job pending[MALUM_DRM_GROUP_QUEUE_CAP];
    uint32_t q_head, q_tail, q_count;
    int q_stop;
    struct malum_drm_chain chain; /* the worker's */
};

static struct drm_group g_groups[MALUM_DRM_MAX_GROUPS];
static uint32_t g_group_gen = 0u;

static struct drm_group *group_find_locked(uint32_t id) {
    if (id == 0u || id > MALUM_DRM_MAX_GROUPS) return NULL;
    struct drm_group *g = &g_groups[id - 1u];
    return (g->id == id) ? g : NULL;
}

/* Item `seqno` left the queue. After a fault nothing new gets in, and the unmaps still queued have to run
 * before anyone may reuse their addresses, so the lost group is only idle after its last item. */
static void retire_locked(struct drm_group *g, uint64_t seqno) {
    if (!g->fatal || seqno == g->next_seqno) g->completed_seqno = seqno;
    pthread_cond_broadcast(&g_malum_drm_sync_cond);
}

/* Runs what one look into the queue found. An unmap may wait for the streams behind it as well: nothing uses its
 * addresses again before its fence. */
static void run_jobs(struct drm_group *g, const struct malum_pending_job *jobs, unsigned count) {
    const struct malum_pending_job *streams[MALUM_DRM_CHAIN_MAX];
    unsigned n = 0u;
    for (unsigned i = 0u; i < count; ++i)
        if (jobs[i].cs_size) streams[n++] = &jobs[i];

    pthread_mutex_lock(&g_malum_drm_lock);
    if (g->fatal) n = 0u; /* a fault cancels the streams behind it */
    g->active = n != 0u;
    pthread_mutex_unlock(&g_malum_drm_lock);
    if (n) {
        bool timed_out = false;
        const unsigned done = malum_drm_run_streams(&g->chain, g->id, streams, n, &timed_out);
        pthread_mutex_lock(&g_malum_drm_lock);
        g->active = 0;
        if (done < n && !g->fatal) {
            /* No unmap may count as done yet, so only the jobs up to the first one end here. */
            unsigned ended = 0u;
            while (ended < count && jobs[ended].cs_size && jobs[ended].seqno < streams[done]->seqno)
                ++ended;
            if (ended) retire_locked(g, jobs[ended - 1u].seqno);
            g->timed_out = timed_out;
            g->fatal |= 1u << streams[done]->queue_index;
            g->first_lost = streams[done]->seqno;
            atomic_store(&g_submit_failed, 1);
        }
        pthread_mutex_unlock(&g_malum_drm_lock);
    }
    for (unsigned i = 0u; i < count; ++i) {
        if (jobs[i].cs_size) continue;
        pthread_mutex_lock(&g_malum_drm_lock);
        retire_locked(g, jobs[i].seqno - 1u);
        pthread_mutex_unlock(&g_malum_drm_lock);
        if (malum_drm_unmap(jobs[i].cs_va, jobs[i].unmap_size)) {
            pthread_mutex_lock(&g_malum_drm_lock);
            g->unmap_failed = 1;
            atomic_store(&g_vm_unusable, true);
            if (!g->fatal) {
                g->fatal = (1u << g->queues) - 1u;
                g->first_lost = jobs[i].seqno;
            }
            atomic_store(&g_submit_failed, 1);
            pthread_mutex_unlock(&g_malum_drm_lock);
            fprintf(stderr, "malum_drm_mali: unmap of 0x%llx failed\n", (unsigned long long)jobs[i].cs_va);
        }
    }
    pthread_mutex_lock(&g_malum_drm_lock);
    retire_locked(g, jobs[count - 1u].seqno);
    pthread_mutex_unlock(&g_malum_drm_lock);
}

static void *group_completion(void *arg) {
    struct drm_group *g = (struct drm_group *)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
        struct malum_pending_job jobs[MALUM_DRM_CHAIN_MAX];
        unsigned count = 0u;
        pthread_mutex_lock(&g->q_mu);
        while (g->q_count == 0u && !g->q_stop)
            pthread_cond_wait(&g->q_cv, &g->q_mu);
        while (g->q_count && count < MALUM_DRM_CHAIN_MAX) {
            jobs[count++] = g->pending[g->q_head];
            g->q_head = (g->q_head + 1u) % MALUM_DRM_GROUP_QUEUE_CAP;
            g->q_count--;
        }
        pthread_cond_broadcast(&g->q_cv);
        pthread_mutex_unlock(&g->q_mu);
        if (!count) break;
        run_jobs(g, jobs, count);
    }
    malum_drm_chain_close(&g->chain, g_malum_drm_conn);
    pthread_mutex_lock(&g_malum_drm_lock);
    g->worker_done = 1;
    pthread_cond_broadcast(&g_malum_drm_sync_cond);
    pthread_mutex_unlock(&g_malum_drm_lock);
    return NULL;
}

int malum_drm_submission_failed(void) {
    return atomic_load(&g_submit_failed);
}

int malum_drm_idle(void) {
    const int64_t deadline = now_ns() + 6000000000LL;
    int ret = 0;
    pthread_mutex_lock(&g_malum_drm_lock);
    for (unsigned i = 0; i < MALUM_DRM_MAX_GROUPS && !ret; ++i) {
        const struct drm_group *g = &g_groups[i];
        const uint32_t generation = g->generation;
        const uint64_t last = g->next_seqno;
        while (g->id && g->generation == generation && g->completed_seqno < last) {
            const int64_t left = deadline - now_ns();
            if (left <= 0) {
                ret = -ETIMEDOUT;
                break;
            }
            struct timespec rel = {left / 1000000000LL, left % 1000000000LL};
            (void)pthread_cond_timedwait_relative_np(&g_malum_drm_sync_cond, &g_malum_drm_lock, &rel);
        }
        if (!ret && g->id && g->generation == generation && g->unmap_failed) ret = -EIO;
    }
    pthread_mutex_unlock(&g_malum_drm_lock);
    return ret;
}

int malum_drm_check_submission(int fence_ok) {
    if (fence_ok && !atomic_load(&g_submit_failed)) return 0;
    atomic_store(&g_submit_failed, 1);
    /* A fence timeout does not cancel streams already accepted by the kernel. */
    const int64_t deadline = now_ns() + 6000000000LL;
    pthread_mutex_lock(&g_malum_drm_lock);
    for (unsigned i = 0; i < MALUM_DRM_MAX_GROUPS; ++i) {
        struct drm_group *g = &g_groups[i];
        if (!g->id || g->fatal) continue;
        g->fatal = (1u << g->queues) - 1u;
        g->first_lost = g->completed_seqno + 1;
    }
    pthread_cond_broadcast(&g_malum_drm_sync_cond);
    int ret = -EIO;
    for (unsigned i = 0; i < MALUM_DRM_MAX_GROUPS; ++i) {
        const struct drm_group *g = &g_groups[i];
        while (g->active || (g->id && g->completed_seqno < g->next_seqno)) {
            int64_t left = deadline - now_ns();
            if (left <= 0) {
                ret = -ETIMEDOUT;
                break;
            }
            struct timespec rel = {left / 1000000000LL, left % 1000000000LL};
            (void)pthread_cond_timedwait_relative_np(&g_malum_drm_sync_cond, &g_malum_drm_lock, &rel);
        }
    }
    pthread_mutex_unlock(&g_malum_drm_lock);
    return ret;
}

int malum_drm_clear_loss(void) {
    int groups = 0, usable = 1;
    pthread_mutex_lock(&g_malum_drm_lock);
    for (unsigned i = 0; i < MALUM_DRM_MAX_GROUPS; ++i) {
        const struct drm_group *g = &g_groups[i];
        if (!g->id) continue;
        ++groups;
        if (g->fatal || g->active || g->destroying) usable = 0;
    }
    if (atomic_load(&g_vm_unusable)) usable = 0;
    if (groups && usable) atomic_store(&g_submit_failed, 0);
    pthread_mutex_unlock(&g_malum_drm_lock);
    return groups && usable ? 0 : -EIO;
}

static int job_done_locked(const struct malum_drm_job_ref *j) {
    const struct drm_group *g = group_find_locked(j->group);
    return !g || g->generation != j->generation || g->completed_seqno >= j->seqno;
}

static int job_lost_locked(const struct malum_drm_job_ref *j) {
    const struct drm_group *g = group_find_locked(j->group);
    return g && g->generation == j->generation && g->first_lost && j->seqno >= g->first_lost;
}

static int fence_done_locked(struct malum_drm_fence *f) {
    unsigned left = 0u;
    for (unsigned i = 0u; i < f->count; ++i) {
        f->lost |= job_lost_locked(&f->job[i]);
        if (!job_done_locked(&f->job[i])) f->job[left++] = f->job[i];
    }
    f->count = left;
    return left == 0u;
}

static int fence_add_locked(struct malum_drm_fence *to, const struct malum_drm_fence *from) {
    to->lost |= from->lost;
    for (unsigned i = 0u; i < from->count; ++i) {
        const struct malum_drm_job_ref *j = &from->job[i];
        unsigned k = 0u;
        while (k < to->count && (to->job[k].group != j->group || to->job[k].generation != j->generation ||
                                 to->job[k].queue != j->queue)) {
            ++k;
        }
        if (k == to->count) {
            if (k == 16u) {
                (void)fence_done_locked(to);
                if (to->count == 16u) return -ENOMEM;
                k = to->count;
            }
            to->job[to->count++] = *j;
        } else if (to->job[k].seqno < j->seqno) {
            to->job[k].seqno = j->seqno;
        }
    }
    return 0;
}

struct sync_point {
    uint64_t value;
    struct malum_drm_fence fence;
};

struct syncobj {
    int used, has_binary;
    struct malum_drm_fence binary;
    uint64_t completed;
    /* Retain disjoint failure ranges when a timeline survives group replacement. */
    struct lost_range {
        uint64_t first, last;
    } *losses;
    unsigned loss_count, loss_capacity;
    struct sync_point *points;
    unsigned count, capacity, pending_signals;
};

static struct syncobj *g_syncobjs = NULL;
static unsigned g_syncobj_count = 0u, g_syncobj_free = 0u;

static struct syncobj *syncobj_get_locked(uint32_t handle) {
    return (handle && handle <= g_syncobj_count && g_syncobjs[handle - 1u].used) ? &g_syncobjs[handle - 1u]
                                                                                 : NULL;
}

static void syncobj_advance_locked(struct syncobj *so) {
    unsigned done = 0u;
    while (done < so->count && fence_done_locked(&so->points[done].fence)) {
        if (so->points[done].fence.lost) {
            so->losses[so->loss_count++] = (struct lost_range){so->completed + 1, so->points[done].value};
        }
        so->completed = so->points[done++].value;
    }
    if (done) {
        so->count -= done;
        memmove(so->points, so->points + done, so->count * sizeof(*so->points));
    }
}

static int syncobj_find_locked(struct syncobj *so, uint64_t point, struct malum_drm_fence *out) {
    memset(out, 0, sizeof(*out));
    syncobj_advance_locked(so);
    const uint64_t at = point ? point : so->completed;
    for (unsigned i = so->loss_count; i && at <= so->losses[i - 1].last; --i)
        if (at >= so->losses[i - 1].first) out->lost = 1;
    if (!point && so->has_binary) {
        *out = so->binary;
        return 0;
    }
    if (point ? so->completed >= point : (so->completed && !so->count)) return 0;
    if (!so->count || so->points[so->count - 1u].value < point) return -ENOENT;
    for (unsigned i = 0u; i < so->count; ++i) {
        int ret = fence_add_locked(out, &so->points[i].fence);
        if (ret) return ret;
        if (point && so->points[i].value >= point) break;
    }
    return 0;
}

static int reserve_points(struct syncobj *so, unsigned extra) {
    /* Reserve before publication. Retirement cannot fail an allocation. */
    while (extra > so->loss_capacity - so->loss_count - so->count) {
        if (so->loss_capacity >= 65536u) return -ENOMEM;
        unsigned cap = so->loss_capacity ? so->loss_capacity * 2u : 8u;
        struct lost_range *ranges = realloc(so->losses, cap * sizeof(*ranges));
        if (!ranges) return -ENOMEM;
        so->losses = ranges;
        so->loss_capacity = cap;
    }
    while (extra > so->capacity - so->count) {
        if (so->capacity >= 65536u) return -ENOMEM;
        unsigned cap = so->capacity ? so->capacity * 2u : 8u;
        struct sync_point *pts = realloc(so->points, cap * sizeof(*pts));
        if (!pts) return -ENOMEM;
        so->points = pts;
        so->capacity = cap;
    }
    return 0;
}

static int syncobj_attach_locked(struct syncobj *so, uint64_t point, const struct malum_drm_fence *fence) {
    if (!point) {
        so->binary = *fence;
        so->has_binary = 1;
        return 0;
    }
    if (point <= so->completed) return 0;
    int err = reserve_points(so, 1u);
    if (err) return err;
    unsigned at = so->count++;
    while (at > 0u && so->points[at - 1u].value > point) {
        so->points[at] = so->points[at - 1u];
        --at;
    }
    so->points[at].value = point;
    so->points[at].fence = *fence;
    syncobj_advance_locked(so);
    return 0;
}

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle) {
    (void)fd;
    if (!handle || (flags & ~DRM_SYNCOBJ_CREATE_SIGNALED)) return malum_drm_set_ret(-EINVAL);
    int ret = 0;
    pthread_mutex_lock(&g_malum_drm_lock);
    unsigned i = g_syncobj_free;
    while (i < g_syncobj_count && g_syncobjs[i].used)
        ++i;
    if (i == g_syncobj_count) {
        unsigned n = i ? i * 2u : 64u;
        struct syncobj *tbl = realloc(g_syncobjs, n * sizeof(*tbl));
        if (tbl) {
            memset(tbl + i, 0, (n - i) * sizeof(*tbl));
            g_syncobjs = tbl;
            g_syncobj_count = n;
        } else {
            ret = -ENOMEM;
        }
    }
    if (!ret) {
        g_syncobjs[i].used = 1;
        g_syncobjs[i].has_binary = (flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0;
        g_syncobj_free = i + 1u;
        *handle = i + 1u;
    }
    pthread_mutex_unlock(&g_malum_drm_lock);
    return malum_drm_set_ret(ret);
}

int drmSyncobjDestroy(int fd, uint32_t handle) {
    (void)fd;
    pthread_mutex_lock(&g_malum_drm_lock);
    struct syncobj *so = syncobj_get_locked(handle);
    if (so) {
        free(so->points);
        free(so->losses);
        pthread_cond_broadcast(&g_malum_drm_sync_cond);
        memset(so, 0, sizeof(*so));
        if (handle - 1u < g_syncobj_free) g_syncobj_free = handle - 1u;
    }
    pthread_mutex_unlock(&g_malum_drm_lock);
    return malum_drm_set_ret(so ? 0 : -EINVAL);
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count) {
    (void)fd;
    int ret = 0;
    pthread_mutex_lock(&g_malum_drm_lock);
    for (uint32_t i = 0u; i < count && !ret; ++i) {
        struct syncobj *so = syncobj_get_locked(handles[i]);
        if (so) {
            so->has_binary = 0;
            so->count = 0u;
            so->completed = 0u;
            so->loss_count = 0u;
            so->binary.count = 0u;
        } else {
            ret = -EINVAL;
        }
    }
    pthread_mutex_unlock(&g_malum_drm_lock);
    return malum_drm_set_ret(ret);
}

int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t count) {
    (void)fd;
    const struct malum_drm_fence done = {0};
    int ret = 0;
    pthread_mutex_lock(&g_malum_drm_lock);
    for (uint32_t i = 0u; i < count && !ret; ++i) {
        struct syncobj *so = syncobj_get_locked(handles[i]);
        ret = so ? syncobj_attach_locked(so, points ? points[i] : 0u, &done) : -EINVAL;
    }
    pthread_cond_broadcast(&g_malum_drm_sync_cond);
    pthread_mutex_unlock(&g_malum_drm_lock);
    return malum_drm_set_ret(ret);
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t count) {
    return drmSyncobjTimelineSignal(fd, handles, NULL, count);
}

int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t count, uint32_t flags) {
    (void)fd;
    int ret = 0;
    pthread_mutex_lock(&g_malum_drm_lock);
    for (uint32_t i = 0u; i < count && !ret; ++i) {
        struct syncobj *so = syncobj_get_locked(handles[i]);
        if (!so) {
            ret = -EINVAL;
            break;
        }
        syncobj_advance_locked(so);
        points[i] = ((flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) && so->count)
                        ? so->points[so->count - 1u].value
                        : so->completed;
    }
    pthread_mutex_unlock(&g_malum_drm_lock);
    return malum_drm_set_ret(ret);
}

int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t count) {
    return drmSyncobjQuery2(fd, handles, points, count, 0u);
}

int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
                       uint64_t src_point, uint32_t flags) {
    (void)fd, (void)flags;
    pthread_mutex_lock(&g_malum_drm_lock);
    struct syncobj *src = syncobj_get_locked(src_handle), *dst = syncobj_get_locked(dst_handle);
    struct malum_drm_fence fence;
    int ret = (src && dst) ? syncobj_find_locked(src, src_point, &fence) : -EINVAL;
    if (!ret) ret = syncobj_attach_locked(dst, dst_point, &fence);
    pthread_cond_broadcast(&g_malum_drm_sync_cond);
    pthread_mutex_unlock(&g_malum_drm_lock);
    return malum_drm_set_ret(ret);
}

int malum_drm_syncobj_lost(uint32_t handle) {
    pthread_mutex_lock(&g_malum_drm_lock);
    struct syncobj *so = syncobj_get_locked(handle);
    int lost = so && so->has_binary && fence_done_locked(&so->binary) && so->binary.lost;
    pthread_mutex_unlock(&g_malum_drm_lock);
    return lost;
}

static int wait_for_syncobjs(const uint32_t *handles, const uint64_t *points, unsigned count,
                             int64_t deadline, unsigned flags, uint32_t *first,
                             const struct malum_drm_job_ref *same_group) {
    const int all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
    const int avail = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0;
    if (!count || !handles ||
        (flags & ~(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE |
                   DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)))
        return -EINVAL;

    const int64_t limit = now_ns() + 6000000000LL; /* kernel deadline plus scheduling margin */
    if (deadline > limit) deadline = limit;
    pthread_mutex_lock(&g_malum_drm_lock);
    for (;;) {
        unsigned ready = 0u, first_ready = 0u;
        int ret = 0;
        for (unsigned i = 0u; i < count && !ret; ++i) {
            struct syncobj *so = syncobj_get_locked(handles[i]);
            struct malum_drm_fence fence;
            ret = so ? syncobj_find_locked(so, points ? points[i] : 0u, &fence) : -EINVAL;
            if (ret == -ENOENT) {
                ret = (avail || (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)) ? 0 : -EINVAL;
                continue;
            }
            if (ret) break;
            if (same_group) {
                for (unsigned k = 0u; k < fence.count; ++k) {
                    if (fence.job[k].group == same_group->group &&
                        fence.job[k].generation == same_group->generation) {
                        fence.job[k].seqno = 0u;
                    }
                }
            }
            if (avail || fence_done_locked(&fence)) {
                /* Once malum_drm_clear_loss() has ended a loss, its fences only order later work: the
                 * next pass to use a buffer of the lost one waits for them. */
                if (same_group && fence.lost && atomic_load(&g_submit_failed)) ret = -EIO;
                if (!ready++) first_ready = i;
            }
        }
        if (ret) {
            pthread_mutex_unlock(&g_malum_drm_lock);
            return ret;
        }
        if (all ? (ready == count) : (ready > 0u)) {
            if (first) *first = first_ready;
            pthread_mutex_unlock(&g_malum_drm_lock);
            return 0;
        }
        {
            int64_t rem = deadline > 0 ? deadline - now_ns() : 0;
            if (rem <= 0) {
                pthread_mutex_unlock(&g_malum_drm_lock);
                return -ETIME;
            }
            struct timespec rel = {
                .tv_sec = (time_t)(rem / 1000000000LL),
                .tv_nsec = (long)(rem % 1000000000LL),
            };
            (void)pthread_cond_timedwait_relative_np(&g_malum_drm_sync_cond, &g_malum_drm_lock, &rel);
        }
    }
}

int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned count, int64_t deadline,
                           unsigned flags, uint32_t *first) {
    (void)fd;
    return malum_drm_set_ret(wait_for_syncobjs(handles, points, count, deadline, flags, first, NULL));
}

int drmSyncobjWait(int fd, uint32_t *handles, unsigned count, int64_t deadline, unsigned flags,
                   uint32_t *first) {
    return drmSyncobjTimelineWait(fd, handles, NULL, count, deadline, flags, first);
}

static struct sync_file {
    int fd;
    struct malum_drm_fence fence;
} *g_sync_files = NULL;
static unsigned g_sync_file_count = 0u;

int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd) {
    if (!sync_file_fd) return malum_drm_set_ret(-EINVAL);
    int file = dup(fd); /* the sandbox of Safari's GPU process refuses F_DUPFD_CLOEXEC */
    if (file < 0) return -errno;
    (void)fcntl(file, F_SETFD, FD_CLOEXEC);
    pthread_mutex_lock(&g_malum_drm_lock);
    struct syncobj *so = syncobj_get_locked(handle);
    struct malum_drm_fence fence;
    int ret = so ? syncobj_find_locked(so, 0u, &fence) : -EINVAL;
    if (!ret && (unsigned)file >= g_sync_file_count) {
        unsigned n = (unsigned)file + 64u;
        struct sync_file *files = realloc(g_sync_files, n * sizeof(*files));
        if (files) {
            memset(files + g_sync_file_count, 0, (n - g_sync_file_count) * sizeof(*files));
            g_sync_files = files;
            g_sync_file_count = n;
        } else {
            ret = -ENOMEM;
        }
    }
    if (!ret) {
        g_sync_files[file].fd = file + 1;
        g_sync_files[file].fence = fence;
        *sync_file_fd = file;
    }
    pthread_mutex_unlock(&g_malum_drm_lock);
    if (ret) close(file);
    return malum_drm_set_ret(ret);
}

int drmSyncobjImportSyncFile(int fd, uint32_t handle, int file) {
    (void)fd;
    pthread_mutex_lock(&g_malum_drm_lock);
    struct syncobj *so = syncobj_get_locked(handle);
    int known = is_drm_fd(file) && (unsigned)file < g_sync_file_count && g_sync_files[file].fd == file + 1;
    int ret = (so && known) ? syncobj_attach_locked(so, 0u, &g_sync_files[file].fence) : -EINVAL;
    pthread_cond_broadcast(&g_malum_drm_sync_cond);
    pthread_mutex_unlock(&g_malum_drm_lock);
    return malum_drm_set_ret(ret);
}

int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd) {
    (void)fd, (void)handle, (void)obj_fd;
    return malum_drm_set_ret(-ENOSYS);
}
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle) {
    (void)fd, (void)obj_fd, (void)handle;
    return malum_drm_set_ret(-ENOSYS);
}

/* ---- Sync op helpers & Panthor group handlers ---- */

static uint64_t sync_op_point(const struct drm_panthor_sync_op *op) {
    return ((op->flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK) ==
            DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ)
               ? op->timeline_value
               : 0u;
}

int malum_drm_validate_syncs(const struct drm_panthor_obj_array *syncs) {
    if (!syncs->count) return 0;
    if (!syncs->array || syncs->stride < sizeof(struct drm_panthor_sync_op)) return -EINVAL;
    int ret = 0;
    pthread_mutex_lock(&g_malum_drm_lock);
    for (uint32_t i = 0; i < syncs->count && !ret; ++i) {
        struct drm_panthor_sync_op op;
        MALUM_DRM_READ_ELEM(op, *syncs, i);
        const uint32_t type = op.flags & ~DRM_PANTHOR_SYNC_OP_SIGNAL;
        if (!syncobj_get_locked(op.handle) ||
            (type != DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ &&
             (type != DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ || op.timeline_value)))
            ret = -EINVAL;
    }
    pthread_mutex_unlock(&g_malum_drm_lock);
    return ret;
}

int malum_drm_do_sync_waits(const struct drm_panthor_obj_array *syncs,
                            const struct malum_drm_job_ref *same_group) {
    if (syncs->count > 0u && !syncs->array) return -EINVAL;
    const int64_t deadline = now_ns() + 6000000000LL;
    for (uint32_t i = 0u; i < syncs->count; ++i) {
        struct drm_panthor_sync_op op;
        MALUM_DRM_READ_ELEM(op, *syncs, i);
        if (op.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) continue;
        uint64_t pt = sync_op_point(&op);
        int ret = wait_for_syncobjs(&op.handle, &pt, 1u, deadline, 0u, NULL, same_group);
        if (ret) return ret;
    }
    return 0;
}

static int signal_locked(const struct drm_panthor_obj_array *syncs, const struct malum_drm_fence *fence) {
    if (syncs->count > 0u && !syncs->array) return -EINVAL;
    /* Validate and reserve before publishing even the first signal. */
    for (uint32_t i = 0; i < syncs->count; ++i) {
        struct drm_panthor_sync_op op;
        MALUM_DRM_READ_ELEM(op, *syncs, i);
        if (!(op.flags & DRM_PANTHOR_SYNC_OP_SIGNAL)) continue;
        struct syncobj *so = syncobj_get_locked(op.handle);
        if (!so) return -EINVAL;
        so->pending_signals = 0;
    }
    for (uint32_t i = 0; i < syncs->count; ++i) {
        struct drm_panthor_sync_op op;
        MALUM_DRM_READ_ELEM(op, *syncs, i);
        if ((op.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) && sync_op_point(&op)) {
            struct syncobj *so = syncobj_get_locked(op.handle);
            int err = reserve_points(so, ++so->pending_signals);
            if (err) return err;
        }
    }
    int ret = 0;
    for (uint32_t i = 0u; i < syncs->count && !ret; ++i) {
        struct drm_panthor_sync_op op;
        MALUM_DRM_READ_ELEM(op, *syncs, i);
        if (!(op.flags & DRM_PANTHOR_SYNC_OP_SIGNAL)) continue;
        struct syncobj *so = syncobj_get_locked(op.handle);
        ret = so ? syncobj_attach_locked(so, sync_op_point(&op), fence) : -EINVAL;
    }
    pthread_cond_broadcast(&g_malum_drm_sync_cond);
    return ret;
}

int malum_drm_do_sync_signals(const struct drm_panthor_obj_array *syncs,
                              const struct malum_drm_fence *fence) {
    pthread_mutex_lock(&g_malum_drm_lock);
    int ret = signal_locked(syncs, fence);
    pthread_mutex_unlock(&g_malum_drm_lock);
    return ret;
}

int malum_drm_handle_group_create(struct drm_panthor_group_create *gc) {
    if (gc->vm_id != 1 || !gc->queues.count || gc->queues.count > 16 || !gc->queues.array ||
        gc->queues.stride < sizeof(struct drm_panthor_queue_create))
        return -EINVAL;
    for (unsigned i = 0; i < gc->queues.count; ++i) {
        struct drm_panthor_queue_create queue;
        MALUM_DRM_READ_ELEM(queue, gc->queues, i);
        if (queue.priority > 15 || queue.pad[0] || queue.pad[1] || queue.pad[2]) return -EINVAL;
    }
    if (gc->priority > PANTHOR_GROUP_PRIORITY_MEDIUM) return -EACCES; /* as handle_dev_query() says */
    pthread_mutex_lock(&g_malum_drm_lock);
    struct drm_group *g = NULL;
    uint32_t slot = 0u;
    for (uint32_t i = 0u; i < MALUM_DRM_MAX_GROUPS; ++i) {
        if (g_groups[i].id == 0u) {
            g = &g_groups[i];
            slot = i + 1u;
            break;
        }
    }
    if (!g) {
        pthread_mutex_unlock(&g_malum_drm_lock);
        return -ENOMEM;
    }
    if (!g->mu_inited) {
        pthread_mutex_init(&g->q_mu, NULL);
        pthread_cond_init(&g->q_cv, NULL);
        g->mu_inited = 1;
    }
    g->id = slot;
    g->generation = ++g_group_gen;
    g->queues = gc->queues.count;
    g->first_lost = 0u;
    g->next_seqno = 0u;
    g->completed_seqno = 0u;
    g->fatal = 0u;
    g->destroying = 0;
    g->submitters = 0u;
    g->worker_done = 0;
    g->unmap_failed = 0;
    g->timed_out = false;
    g->q_head = g->q_tail = g->q_count = 0u;
    g->q_stop = 0;
    if (pthread_create(&g->thread, NULL, group_completion, g) != 0) {
        g->id = 0u;
        pthread_mutex_unlock(&g_malum_drm_lock);
        return -ENOMEM;
    }
    gc->group_handle = slot;
    pthread_mutex_unlock(&g_malum_drm_lock);
    return 0;
}

int malum_drm_handle_group_destroy(uint32_t id) {
    pthread_mutex_lock(&g_malum_drm_lock);
    struct drm_group *g = group_find_locked(id);
    if (!g || g->destroying) {
        pthread_mutex_unlock(&g_malum_drm_lock);
        return -EINVAL;
    }
    g->destroying = 1;
    pthread_t th = g->thread;
    pthread_mutex_unlock(&g_malum_drm_lock);

    pthread_mutex_lock(&g->q_mu);
    g->q_stop = 1;
    pthread_cond_broadcast(&g->q_cv);
    pthread_mutex_unlock(&g->q_mu);

    pthread_mutex_lock(&g_malum_drm_lock);
    const int64_t deadline = now_ns() + 6000000000LL;
    while (g->submitters || !g->worker_done) {
        int64_t left = deadline - now_ns();
        if (left <= 0) {
            /* The slot and its mutexes must outlive an unresponsive submitter or kernel call. */
            g->fatal = (1u << g->queues) - 1u;
            g->first_lost = g->completed_seqno + 1;
            atomic_store(&g_submit_failed, 1);
            pthread_cond_broadcast(&g_malum_drm_sync_cond);
            pthread_mutex_unlock(&g_malum_drm_lock);
            pthread_detach(th);
            return -ETIMEDOUT;
        }
        struct timespec rel = {left / 1000000000LL, left % 1000000000LL};
        (void)pthread_cond_timedwait_relative_np(&g_malum_drm_sync_cond, &g_malum_drm_lock, &rel);
    }
    pthread_mutex_unlock(&g_malum_drm_lock);

    pthread_join(th, NULL);

    pthread_mutex_lock(&g_malum_drm_lock);
    for (unsigned i = 0u; i < g_syncobj_count; ++i) {
        if (!g_syncobjs[i].used) continue;
        (void)fence_done_locked(&g_syncobjs[i].binary);
        for (unsigned k = 0; k < g_syncobjs[i].count; ++k)
            (void)fence_done_locked(&g_syncobjs[i].points[k].fence);
        syncobj_advance_locked(&g_syncobjs[i]);
    }
    for (unsigned i = 0; i < g_sync_file_count; ++i)
        if (g_sync_files[i].fd) (void)fence_done_locked(&g_sync_files[i].fence);
    g->id = 0u;
    g->destroying = 0;
    g->queues = 0u;
    g->fatal = 0u;
    g->q_head = g->q_tail = g->q_count = 0u;
    g->q_stop = 0;
    pthread_cond_broadcast(&g_malum_drm_sync_cond);
    pthread_mutex_unlock(&g_malum_drm_lock);
    return 0;
}

/* The one group whose jobs the fence waits for. NULL: they are done, or it is none or not one. */
static struct drm_group *only_group_locked(struct malum_drm_fence *f) {
    if (fence_done_locked(f)) return NULL;
    for (unsigned i = 1u; i < f->count; ++i)
        if (f->job[i].group != f->job[0].group || f->job[i].generation != f->job[0].generation) return NULL;
    struct drm_group *g = group_find_locked(f->job[0].group);
    return g && !g->fatal && !g->destroying ? g : NULL;
}

static struct drm_group *unmap_group_locked(const struct drm_panthor_vm_bind_op *op,
                                            struct malum_drm_fence *f) {
    memset(f, 0, sizeof(*f));
    for (uint32_t i = 0u; i < op->syncs.count; ++i) {
        struct drm_panthor_sync_op so;
        MALUM_DRM_READ_ELEM(so, op->syncs, i);
        if (so.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) continue;
        struct syncobj *obj = syncobj_get_locked(so.handle);
        struct malum_drm_fence one;
        if (!obj || syncobj_find_locked(obj, sync_op_point(&so), &one) || fence_add_locked(f, &one))
            return NULL;
    }
    return only_group_locked(f);
}

/* Both locks held. */
static void append_locked(struct drm_group *g, struct malum_pending_job job) {
    g->next_seqno = job.seqno;
    g->pending[g->q_tail] = job;
    g->q_tail = (g->q_tail + 1u) % MALUM_DRM_GROUP_QUEUE_CAP;
    g->q_count++;
    pthread_cond_broadcast(&g->q_cv);
}

int malum_drm_unmap_later(const struct drm_panthor_vm_bind_op *op) {
    if (op->syncs.count && !op->syncs.array) return -EINVAL;
    struct malum_drm_fence fence;
    pthread_mutex_lock(&g_malum_drm_lock);
    struct drm_group *g = unmap_group_locked(op, &fence);
    if (g) g->submitters++;
    pthread_mutex_unlock(&g_malum_drm_lock);
    if (!g) return 0;

    int ret = 0;
    pthread_mutex_lock(&g->q_mu);
    pthread_mutex_lock(&g_malum_drm_lock);
    if (!g->fatal && !g->q_stop && g->q_count < MALUM_DRM_GROUP_QUEUE_CAP) {
        const struct malum_drm_job_ref ref = {fence.job[0].group, g->generation, 0u, g->next_seqno + 1u};
        const struct malum_drm_fence done = {.count = 1u, .job = {ref}};
        ret = signal_locked(&op->syncs, &done);
        if (!ret) {
            append_locked(
                g, (struct malum_pending_job){.cs_va = op->va, .unmap_size = op->size, .seqno = ref.seqno});
            ret = 1;
        }
    }
    g->submitters--;
    if (g->destroying && !g->submitters) pthread_cond_broadcast(&g_malum_drm_sync_cond);
    pthread_mutex_unlock(&g_malum_drm_lock);
    pthread_mutex_unlock(&g->q_mu);
    return ret;
}

int malum_drm_handle_group_submit(struct drm_panthor_group_submit *gs) {
    if (!gs->queue_submits.count || !gs->queue_submits.array || gs->pad ||
        gs->queue_submits.stride < sizeof(struct drm_panthor_queue_submit))
        return -EINVAL;
    for (uint32_t i = 0u; i < gs->queue_submits.count; ++i) {
        struct drm_panthor_queue_submit qs;
        MALUM_DRM_READ_ELEM(qs, gs->queue_submits, i);
        /* A chained CALL bypasses the kernel's per-stream validation. */
        if (qs.pad || (!qs.stream_size && qs.stream_addr) ||
            (qs.stream_size &&
             (qs.stream_addr < 4096 || (qs.stream_addr & 63) || (qs.stream_size & 7) ||
              qs.stream_size > MALUM_MALI_MAX_CALL_BYTES || qs.stream_addr > (1ULL << 47) - qs.stream_size)))
            return -EINVAL;

        pthread_mutex_lock(&g_malum_drm_lock);
        struct drm_group *g = group_find_locked(gs->group_handle);
        int ret =
            (!g || g->destroying || qs.queue_index >= g->queues) ? -EINVAL : (g->fatal ? -ECANCELED : 0);
        struct malum_drm_job_ref ref = {gs->group_handle, g ? g->generation : 0u, qs.queue_index,
                                        ret ? 0u : g->next_seqno};
        if (!ret) g->submitters++;
        pthread_mutex_unlock(&g_malum_drm_lock);
        if (ret) return ret;

        ret = malum_drm_validate_syncs(&qs.syncs);
        if (!ret) ret = malum_drm_do_sync_waits(&qs.syncs, &ref);
        if (!ret && qs.stream_size) {
            __asm__ volatile("dsb sy" ::: "memory");
        }
        pthread_mutex_lock(&g->q_mu);
        const int64_t deadline = now_ns() + 6000000000LL;
        while (!ret && g->q_count >= MALUM_DRM_GROUP_QUEUE_CAP && !g->q_stop) {
            int64_t left = deadline - now_ns();
            if (left <= 0) {
                ret = -ETIME;
                break;
            }
            struct timespec rel = {left / 1000000000LL, left % 1000000000LL};
            (void)pthread_cond_timedwait_relative_np(&g->q_cv, &g->q_mu, &rel);
        }
        /* q_mu before the sync lock. No job may run before its signal objects exist. */
        pthread_mutex_lock(&g_malum_drm_lock);
        if (g->fatal || g->q_stop || g->destroying) ret = -ECANCELED;
        ref.seqno = g->next_seqno + (qs.stream_size != 0u);
        const struct malum_drm_fence fence = {.count = ref.seqno != 0u, .job = {ref}};
        if (!ret) ret = signal_locked(&qs.syncs, &fence);
        if (!ret && qs.stream_size) {
            append_locked(g, (struct malum_pending_job){
                                 .cs_va = qs.stream_addr,
                                 .cs_size = qs.stream_size,
                                 .latest_flush = qs.latest_flush,
                                 .queue_index = qs.queue_index,
                                 .seqno = ref.seqno,
                             });
        }
        g->submitters--;
        if (g->destroying && !g->submitters) pthread_cond_broadcast(&g_malum_drm_sync_cond);
        pthread_mutex_unlock(&g_malum_drm_lock);
        pthread_mutex_unlock(&g->q_mu);
        if (ret) return ret;
    }
    return 0;
}

int malum_drm_handle_group_get_state(struct drm_panthor_group_get_state *st) {
    pthread_mutex_lock(&g_malum_drm_lock);
    struct drm_group *g = group_find_locked(st->group_handle);
    st->fatal_queues = g ? g->fatal : 0u;
    st->state = st->fatal_queues ? DRM_PANTHOR_GROUP_STATE_FATAL_FAULT : 0u;
    if (g && g->timed_out) st->state |= DRM_PANTHOR_GROUP_STATE_TIMEDOUT;
    pthread_mutex_unlock(&g_malum_drm_lock);
    return g ? 0 : -EINVAL;
}
