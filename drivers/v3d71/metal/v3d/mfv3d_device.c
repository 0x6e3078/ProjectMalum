/* mfv3d_device.c - device bring-up: identify the V3D through GET_PARAM (the
 * same queries Mesa's v3d_get_device_info() makes on Linux), create the
 * compiler, and manage buffer objects through the backend. */
#include "mfv3d.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "broadcom/common/v3d_device_info.h"
#include "broadcom/compiler/v3d_compiler.h"
#include "compiler/glsl_types.h"
#include "drm-uapi/v3d_drm.h"

/* v3d_get_device_info() takes a bare ioctl function, so route it through the
 * device being initialised. Device init is single-threaded. */
static struct mf_device *g_init_dev;

static int mf_devinfo_ioctl(int fd, unsigned long request, void *arg) {
    (void)fd;
    if (request != DRM_IOCTL_V3D_GET_PARAM || !g_init_dev || !g_init_dev->ops->get_param) {
        errno = ENOTTY;
        return -1;
    }
    struct drm_v3d_get_param *p = arg;
    uint64_t v = 0;
    if (!g_init_dev->ops->get_param(g_init_dev->backend, p->param, &v)) {
        errno = EINVAL;
        return -1;
    }
    p->value = v;
    return 0;
}

/* Referenced by compat/include/xf86drm.h. The IOKit DRM shim replaces this. */
int malum_drm_ioctl(int fd, unsigned long request, void *arg) {
    return mf_devinfo_ioctl(fd, request, arg);
}

bool mf_device_init(struct mf_device *dev, const struct mf_backend_ops *ops, void *backend) {
    memset(dev, 0, sizeof(*dev));
    dev->ops = ops;
    dev->backend = backend;
    dev->devinfo = calloc(1, sizeof(*dev->devinfo));
    if (!dev->devinfo) return false;

    g_init_dev = dev;
    bool ok = v3d_get_device_info(-1, dev->devinfo, mf_devinfo_ioctl);
    g_init_dev = NULL;
    if (!ok || dev->devinfo->ver != 71) {
        free(dev->devinfo);
        dev->devinfo = NULL;
        return false;
    }
    dev->has_draw_index_record = v3d_device_has_draw_index(dev->devinfo);

    glsl_type_singleton_init_or_ref();
    /* No inline uniform buffers: Metal constant buffers are real UBOs. */
    dev->compiler = v3d_compiler_init(dev->devinfo, 0);
    return dev->compiler != NULL;
}

void mf_device_set_strategy_threads(struct mf_device *dev, unsigned n) {
    ((struct v3d_compiler *)dev->compiler)->strategy_threads = n;
}

void mf_device_finish(struct mf_device *dev) {
    if (dev->csd_shared_bo) mf_bo_destroy(dev, dev->csd_shared_bo);
    if (dev->csd_unif_bo) mf_bo_destroy(dev, dev->csd_unif_bo);
    mf_shader_cache_free(dev);
    if (dev->compiler) v3d_compiler_free(dev->compiler);
    glsl_type_singleton_decref();
    free(dev->devinfo);
    memset(dev, 0, sizeof(*dev));
}

/* Shaders are compiled (and their code uploaded) on several threads at once,
 * outside the callers' locks: the back ends' allocation bookkeeping is
 * serialised here. */
static pthread_mutex_t g_bo_lock = PTHREAD_MUTEX_INITIALIZER;

struct mf_bo *mf_bo_create_ex(struct mf_device *dev, uint32_t size, const char *name, bool need_map) {
    struct mf_bo *bo = calloc(1, sizeof(*bo));
    if (!bo) return NULL;
    size = (size + 4095u) & ~4095u;
    pthread_mutex_lock(&g_bo_lock);
    const bool ok = dev->ops->bo_alloc_ex ? dev->ops->bo_alloc_ex(dev->backend, size, name, need_map, bo)
                                          : dev->ops->bo_alloc(dev->backend, size, name, bo);
    pthread_mutex_unlock(&g_bo_lock);
    if (!ok) {
        free(bo);
        return NULL;
    }
    if (name) strlcpy(bo->name, name, sizeof(bo->name));
    return bo;
}

struct mf_bo *mf_bo_create(struct mf_device *dev, uint32_t size, const char *name) {
    return mf_bo_create_ex(dev, size, name, true);
}

void mf_bo_destroy(struct mf_device *dev, struct mf_bo *bo) {
    if (!bo) return;
    pthread_mutex_lock(&g_bo_lock);
    dev->ops->bo_free(dev->backend, bo);
    pthread_mutex_unlock(&g_bo_lock);
    free(bo);
}

/* ------------------------------------------------------------------------ */
/* Lightweight per-frame phase timing counters                              */
/* ------------------------------------------------------------------------ */

static pthread_mutex_t g_perf_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mf_perf_counters g_perf;

uint64_t mf_perf_now_ns(void) {
#ifdef CLOCK_UPTIME_RAW
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

void mf_perf_record_setup(uint64_t air_ns, uint64_t variant_ns) {
    pthread_mutex_lock(&g_perf_lock);
    g_perf.air_ns += air_ns;
    g_perf.variant_ns += variant_ns;
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_compile(uint64_t compiler_ns, uint64_t total_ns, bool cached, bool disk_hit,
                            bool disk_attempt) {
    pthread_mutex_lock(&g_perf_lock);
    g_perf.compiler_ns += compiler_ns;
    g_perf.cache_ns += total_ns - compiler_ns;
    g_perf.mem_hits += cached && !disk_hit;
    g_perf.disk_hits += disk_hit;
    g_perf.builds += !cached;
    g_perf.disk_attempts += disk_attempt;
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_store(void) {
    pthread_mutex_lock(&g_perf_lock);
    g_perf.stored++;
    pthread_mutex_unlock(&g_perf_lock);
}

void mfcs_perf_scanout(uint64_t acquire_ns, int slot, int fresh, int full, int fused, int same_source,
                       int other_slot, int lost, int remapped) {
    pthread_mutex_lock(&g_perf_lock);
    g_perf.acquire_ns += acquire_ns;
    g_perf.direct += slot >= 0;
    g_perf.staged += slot < 0;
    g_perf.first_slot += slot == 0;
    g_perf.same_source += !!same_source;
    g_perf.other_slot += !!other_slot;
    g_perf.lost += !!lost;
    g_perf.remapped += !!remapped;
    g_perf.fresh += !!fresh;
    g_perf.full += !!full;
    g_perf.fused += !!fused;
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_csd(uint64_t ns, const char *name) {
    mf_perf_trace("C%s:%llu", name ? name : "?", (unsigned long long)(ns / 1000u));
    pthread_mutex_lock(&g_perf_lock);
    g_perf.csd_ns += ns;
    g_perf.csd_count++;
    if (ns >= g_perf.csd_top_ns) {
        g_perf.csd_top_ns = ns;
        if (name) strlcpy(g_perf.csd_top_name, name, sizeof(g_perf.csd_top_name));
    }
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_shadow_tfu(uint64_t ns) {
    mf_perf_trace("T%llu", (unsigned long long)(ns / 1000u));
    pthread_mutex_lock(&g_perf_lock);
    g_perf.shadow_tfu_ns += ns;
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_shadow_hit(void) {
    pthread_mutex_lock(&g_perf_lock);
    g_perf.shadow_hits++;
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_shadow_miss(void) {
    pthread_mutex_lock(&g_perf_lock);
    g_perf.shadow_misses++;
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_mfrp(uint64_t ns, const struct mf_job *job, enum mf_rp_end reason, unsigned pending) {
    if (job && !job->failed) {
        /* the supertiles it renders, of the target's */
        const uint64_t all = (uint64_t)job->width * job->height;
        const uint64_t px = job->perf_st_grid ? all * job->perf_st_emit / job->perf_st_grid : all;
        const enum mf_load_action load = job->general ? job->rt[0].load : job->load;
        mf_jobstat_add(MF_JOB_PASS, px, load == MF_LOAD_LOAD ? px : 0);
    }
    pthread_mutex_lock(&g_perf_lock);
    g_perf.mfrp_ns += ns;
    g_perf.mfrp_passes++;
    if (pending) {
        ++g_perf.queued_passes;
        if (pending > 1) ++g_perf.queued_behind;
        if (job && job->rt[0].surf.bo && job->rt[0].surf.bo->surface_id) ++g_perf.queued_surfaces;
    }
    if (job && !job->failed) {
        const uint32_t bcl = job->bcl.next - job->bcl.base;
        const uint32_t indirect = job->indirect.next - job->indirect.base;
        const uint32_t rcl = job->rcl.next - job->rcl.base;
        if (bcl > g_perf.rp_bcl_peak) g_perf.rp_bcl_peak = bcl;
        if (indirect > g_perf.rp_indirect_peak) g_perf.rp_indirect_peak = indirect;
        if (rcl > g_perf.rp_rcl_peak) g_perf.rp_rcl_peak = rcl;
        g_perf.rp_cl_splits += reason == MF_RP_LIST;
        g_perf.rp_resource_splits += reason == MF_RP_RESOURCE;
        g_perf.rp_barriers += reason == MF_RP_BARRIER;
        g_perf.rp_st_emit += job->perf_st_emit;
        g_perf.rp_st_grid += job->perf_st_grid;
        g_perf.rp_st_full += job->perf_st_emit == job->perf_st_grid;
    }
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_mfws(uint64_t ns) {
    pthread_mutex_lock(&g_perf_lock);
    g_perf.mfws_ns += ns;
    g_perf.mfws_flushes++;
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_sync(uint64_t ns, uint64_t synced_bytes, uint64_t skipped_bytes, uint32_t calls,
                         uint32_t skipped) {
    pthread_mutex_lock(&g_perf_lock);
    g_perf.sync_ns += ns;
    g_perf.sync_bytes += synced_bytes;
    g_perf.sync_skipped_bytes += skipped_bytes;
    g_perf.sync_calls += calls;
    g_perf.sync_skipped += skipped;
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_kcall(enum mf_perf_kcall kind, uint64_t ns, uint64_t gpu_us) {
    pthread_mutex_lock(&g_perf_lock);
    switch (kind) {
    case MF_PERF_K_CL_SUBMIT:
        g_perf.k_cl_submit_ns += ns;
        g_perf.k_cl_submits++;
        break;
    case MF_PERF_K_WAIT:
        g_perf.k_wait_ns += ns;
        g_perf.k_waits++;
        break;
    case MF_PERF_K_CL_SYNC:
        g_perf.k_cl_sync_ns += ns;
        g_perf.k_cl_sync_gpu_us += gpu_us;
        g_perf.k_cl_syncs++;
        break;
    case MF_PERF_K_TFU:
        g_perf.k_tfu_ns += ns;
        g_perf.k_tfu_gpu_us += gpu_us;
        g_perf.k_tfus++;
        break;
    case MF_PERF_K_CSD:
        g_perf.k_csd_ns += ns;
        g_perf.k_csd_gpu_us += gpu_us;
        g_perf.k_csds++;
        break;
    case MF_PERF_K_BUSY:
        g_perf.k_busy++;
        break;
    }
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_job_latency(uint64_t ns) {
    pthread_mutex_lock(&g_perf_lock);
    g_perf.job_lat_ns += ns;
    g_perf.job_lats++;
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_flush(uintptr_t caller, uint64_t ns, bool had_work) {
    const unsigned nt = sizeof(g_perf.flush_top) / sizeof(g_perf.flush_top[0]);
    pthread_mutex_lock(&g_perf_lock);
    g_perf.flush_calls++;
    g_perf.flush_ns += ns;
    if (had_work) {
        pthread_mutex_unlock(&g_perf_lock);
        mf_perf_trace("F%llu@%lx", (unsigned long long)(ns / 1000u), (unsigned long)caller);
        pthread_mutex_lock(&g_perf_lock);
        g_perf.flush_work++;
        /* per caller; a full table keeps the callers already in it (first come) */
        for (unsigned i = 0; i < nt; i++) {
            if (g_perf.flush_top[i].ra == caller || !g_perf.flush_top[i].ra) {
                g_perf.flush_top[i].ra = caller;
                g_perf.flush_top[i].n++;
                g_perf.flush_top[i].ns += ns;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_perf_lock);
}

void mf_perf_record_job(uint64_t target_px, uint64_t render_px, int load_action) {
    mf_jobstat_add(MF_JOB_HAND, render_px, load_action == MF_LOAD_LOAD ? render_px : 0);
    pthread_mutex_lock(&g_perf_lock);
    g_perf.jobs++;
    g_perf.jobs_target_px += target_px;
    g_perf.jobs_render_px += render_px;
    if (load_action == MF_LOAD_LOAD)
        g_perf.jobs_load++;
    else if (load_action == MF_LOAD_CLEAR)
        g_perf.jobs_clear++;
    pthread_mutex_unlock(&g_perf_lock);
}

static volatile bool g_trace_on;
static char g_trace_buf[MF_PERF_TRACE_MAX];
static size_t g_trace_len;

bool mf_perf_tracing(void) {
    return __atomic_load_n(&g_trace_on, __ATOMIC_RELAXED);
}

void mf_perf_set_tracing(bool on) {
    __atomic_store_n(&g_trace_on, on, __ATOMIC_RELAXED);
}

void mf_perf_trace(const char *fmt, ...) {
    if (!mf_perf_tracing()) return;
    char ev[320];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(ev, sizeof(ev), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(ev)) n = (int)sizeof(ev) - 1;
    pthread_mutex_lock(&g_perf_lock);
    if (g_trace_len + (size_t)n + 2 < sizeof(g_trace_buf)) {
        memcpy(g_trace_buf + g_trace_len, ev, (size_t)n);
        g_trace_len += (size_t)n;
        g_trace_buf[g_trace_len++] = ' ';
        g_trace_buf[g_trace_len] = 0;
    }
    pthread_mutex_unlock(&g_perf_lock);
}

size_t mf_perf_trace_take(char *out, size_t cap) {
    pthread_mutex_lock(&g_perf_lock);
    size_t n = g_trace_len < cap ? g_trace_len : (cap ? cap - 1 : 0);
    if (cap) {
        memcpy(out, g_trace_buf, n);
        out[n] = 0;
    }
    g_trace_len = 0;
    g_trace_buf[0] = 0;
    pthread_mutex_unlock(&g_perf_lock);
    return n;
}

void mf_perf_take_reset(struct mf_perf_counters *out) {
    pthread_mutex_lock(&g_perf_lock);
    if (out) *out = g_perf;
    memset(&g_perf, 0, sizeof(g_perf));
    pthread_mutex_unlock(&g_perf_lock);
}

/* ------------------------------------------------------------------------ */
/* Wait statistics                                                          */
/* ------------------------------------------------------------------------ */

static _Thread_local enum mf_wait_site t_wait_site;
static struct mf_waitstat g_waits; /* relaxed atomics only */
static pthread_mutex_t g_waits_write_lock = PTHREAD_MUTEX_INITIALIZER;

const char *mf_wait_site_name(enum mf_wait_site site) {
    static const char *const names[MF_WAIT_SITES] = {
        "other",   "ws-ring",   "ws-flush", "ws-dep",     "air-flush",  "rp-barrier", "rp-resource",
        "rp-pool", "rp-finish", "compute",  "rp-foreign", "queue-full", "sync-tfu",   "sync-cl",
    };
    return (unsigned)site < MF_WAIT_SITES ? names[site] : "?";
}

enum mf_wait_site mf_wait_site_enter(enum mf_wait_site site) {
    const enum mf_wait_site prev = t_wait_site;
    if (prev == MF_WAIT_OTHER) t_wait_site = site;
    return prev;
}

void mf_wait_site_leave(const enum mf_wait_site *saved) {
    t_wait_site = *saved;
}

/* 0: the main thread (WindowServer composites there), 1: any other */
static int waitstat_thread(void) {
#ifdef __APPLE__
    return pthread_main_np() ? 0 : 1;
#else
    return 1;
#endif
}

void mf_waitstat_add(enum mf_wait_site unnamed, uint64_t ns) {
    enum mf_wait_site site = t_wait_site != MF_WAIT_OTHER ? t_wait_site : unnamed;
    if ((unsigned)site >= MF_WAIT_SITES) site = MF_WAIT_OTHER;
    const int th = waitstat_thread();
    __atomic_fetch_add(&g_waits.n[site][th], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_waits.ns[site][th], ns, __ATOMIC_RELAXED);
}

const char *mf_job_kind_name(enum mf_job_kind kind) {
    static const char *const names[MF_JOB_KINDS] = {"hand",      "pass",    "copy-sync", "copy-queued",
                                                    "blur-copy", "compute", "convert"};
    return (unsigned)kind < MF_JOB_KINDS ? names[kind] : "?";
}

void mf_jobstat_add(enum mf_job_kind kind, uint64_t px, uint64_t px2) {
    if ((unsigned)kind >= MF_JOB_KINDS) return;
    __atomic_fetch_add(&g_waits.jobs[kind], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_waits.px[kind], px, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_waits.px2[kind], px2, __ATOMIC_RELAXED);
}

void mf_waitstat_get(struct mf_waitstat *out) {
    out->frames = __atomic_load_n(&g_waits.frames, __ATOMIC_RELAXED);
    for (unsigned s = 0; s < MF_WAIT_SITES; s++)
        for (unsigned t = 0; t < 2; t++) {
            out->n[s][t] = __atomic_load_n(&g_waits.n[s][t], __ATOMIC_RELAXED);
            out->ns[s][t] = __atomic_load_n(&g_waits.ns[s][t], __ATOMIC_RELAXED);
        }
    for (unsigned k = 0; k < MF_JOB_KINDS; k++) {
        out->jobs[k] = __atomic_load_n(&g_waits.jobs[k], __ATOMIC_RELAXED);
        out->px[k] = __atomic_load_n(&g_waits.px[k], __ATOMIC_RELAXED);
        out->px2[k] = __atomic_load_n(&g_waits.px2[k], __ATOMIC_RELAXED);
    }
}

static int (*g_waits_extra)(char *buf, size_t cap, double seconds, uint64_t frames);
void mf_waitstat_set_extra(int (*fn)(char *buf, size_t cap, double seconds, uint64_t frames)) {
    __atomic_store_n(&g_waits_extra, fn, __ATOMIC_RELEASE);
}

int mf_waitstat_format(char *buf, size_t cap, const struct mf_waitstat *now, const struct mf_waitstat *then,
                       double seconds) {
    size_t len = 0;
#define WS_APPEND(...)                                                                                       \
    do {                                                                                                     \
        const int n_ = snprintf(buf + (len < cap ? len : cap), len < cap ? cap - len : 0, __VA_ARGS__);      \
        if (n_ > 0) len += (size_t)n_;                                                                       \
    } while (0)
    const uint64_t frames = now->frames - then->frames;
    const double per = frames ? 1.0 / (double)frames : 0.0;
    WS_APPEND("GPU waits: last %.2f s, %llu frames (%.1f fps); %llu frames in total\n", seconds,
              (unsigned long long)frames, seconds > 0 ? (double)frames / seconds : 0.0,
              (unsigned long long)now->frames);
    WS_APPEND("%-12s %12s %10s %12s | %12s %10s\n", "site", "waits/frame", "us/frame", "main us/fr",
              "total waits", "total ms");
    uint64_t an = 0, ans = 0, amain = 0, tn = 0, tns = 0;
    for (unsigned s = 0; s < MF_WAIT_SITES; s++) {
        const uint64_t n = (now->n[s][0] + now->n[s][1]) - (then->n[s][0] + then->n[s][1]);
        const uint64_t ns = (now->ns[s][0] + now->ns[s][1]) - (then->ns[s][0] + then->ns[s][1]);
        const uint64_t main_ns = now->ns[s][0] - then->ns[s][0];
        const uint64_t total_n = now->n[s][0] + now->n[s][1];
        const uint64_t total_ns = now->ns[s][0] + now->ns[s][1];
        an += n;
        ans += ns;
        amain += main_ns;
        tn += total_n;
        tns += total_ns;
        if (!total_n) continue;
        WS_APPEND("%-12s %12.2f %10.1f %12.1f | %12llu %10.1f\n", mf_wait_site_name((enum mf_wait_site)s),
                  (double)n * per, (double)ns * per / 1e3, (double)main_ns * per / 1e3,
                  (unsigned long long)total_n, (double)total_ns / 1e6);
    }
    WS_APPEND("%-12s %12.2f %10.1f %12.1f | %12llu %10.1f\n", "all", (double)an * per,
              (double)ans * per / 1e3, (double)amain * per / 1e3, (unsigned long long)tn, (double)tns / 1e6);
    bool head = false;
    for (unsigned k = 0; k < MF_JOB_KINDS; k++) {
        if (!now->jobs[k]) continue;
        if (!head) {
            /* px2: loaded from memory first (hand, pass), or redone in full (convert) */
            WS_APPEND("%-12s %12s %10s %12s | %12s %10s\n", "work", "jobs/frame", "Mpx/frame", "px2 Mpx/fr",
                      "total jobs", "total Mpx");
            head = true;
        }
        WS_APPEND("%-12s %12.2f %10.3f %12.3f | %12llu %10.1f\n", mf_job_kind_name((enum mf_job_kind)k),
                  (double)(now->jobs[k] - then->jobs[k]) * per,
                  (double)(now->px[k] - then->px[k]) * per / 1e6,
                  (double)(now->px2[k] - then->px2[k]) * per / 1e6, (unsigned long long)now->jobs[k],
                  (double)now->px[k] / 1e6);
    }
#undef WS_APPEND
    return (int)len;
}

void mf_waitstat_frame(const char *path) {
    __atomic_fetch_add(&g_waits.frames, 1, __ATOMIC_RELAXED);
    if (!path) return;
    static uint64_t last_ns;
    static struct mf_waitstat last;
    const uint64_t t = mf_perf_now_ns();
    if (t - __atomic_load_n(&last_ns, __ATOMIC_RELAXED) < 1000000000ull) return;
    if (pthread_mutex_trylock(&g_waits_write_lock) != 0) return;
    if (t - last_ns >= 1000000000ull) {
        struct mf_waitstat now;
        mf_waitstat_get(&now);
        char buf[4096];
        const double secs = last_ns ? (double)(t - last_ns) / 1e9 : 0.0;
        int n = mf_waitstat_format(buf, sizeof(buf), &now, &last, secs);
        int (*extra)(char *, size_t, double, uint64_t) = __atomic_load_n(&g_waits_extra, __ATOMIC_ACQUIRE);
        if (extra && n > 0 && n < (int)sizeof(buf) - 1) {
            const int m = extra(buf + n, sizeof(buf) - (size_t)n, secs, now.frames - last.frames);
            if (m > 0) n += m;
        }
        if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
        /* written whole, then renamed: a reader never sees half a table */
        char tmp[1024];
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        FILE *f = fopen(tmp, "w");
        if (f) {
            const bool ok = n > 0 && fwrite(buf, 1, (size_t)n, f) == (size_t)n;
            if (fclose(f) == 0 && ok) rename(tmp, path);
        }
        last = now;
        __atomic_store_n(&last_ns, t, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&g_waits_write_lock);
}
