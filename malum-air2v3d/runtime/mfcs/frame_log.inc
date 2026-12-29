/* Per-frame log for measurement runs.
 * Part of mfcs.c, which is compiled as a whole. */
/* Per-frame breakdown log for measurement runs, off unless the flag file exists: WindowServer polls
 * /private/tmp/malum_perf_frames every 16 frames; while it exists, every frame appends one line to
 * /private/tmp/malum_perf_frames.log (truncated when the flag appears, so each run starts empty;
 * at most PERF_FRAMES_MAX lines per run). Times in microseconds.
 * An application does the same at each command buffer that presents, with /private/tmp/malum_perf_app and
 * /private/tmp/malum_perf_app.<program>.log. */
#define PERF_FRAMES_FLAG "/private/tmp/malum_perf_frames"
#define PERF_FRAMES_LOG "/private/tmp/malum_perf_frames.log"
#define PERF_FRAMES_MAX 20000u
#define PERF_APP_FLAG "/private/tmp/malum_perf_app"

static bool perf_in_app(void) {
    static int app = -1;
    if (app < 0) {
        const char *p = getprogname();
        app = !p || strcmp(p, "WindowServer") != 0;
    }
    return app;
}
static const char *perf_flag_path(void) {
    return perf_in_app() ? PERF_APP_FLAG : PERF_FRAMES_FLAG;
}

/* How many frames from one traced frame to the next: the flag file's contents, else 61. Odd, so that a
 * pair of different commits cannot hide one of them. */
static unsigned perf_trace_interval(void) {
    char b[16] = "";
    const int fd = open(perf_flag_path(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 61;
    const ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    const int v = n > 0 ? atoi(b) : 0;
    return v >= 3 && v <= 1000 ? (unsigned)v | 1u : 61;
}

static void perf_frames_log(const struct mf_perf_counters *c) {
    static unsigned polls, lines, interval = 61;
    static int fd = -1;
    static uint64_t last_t, last_thr, last_u, last_s;
    static pthread_t last_thread;
    if ((polls++ & 15u) == 0) {
        struct stat st;
        if (stat(perf_flag_path(), &st) == 0) {
            if (fd < 0) {
                char path[160] = PERF_FRAMES_LOG;
                if (perf_in_app()) snprintf(path, sizeof(path), PERF_APP_FLAG ".%s.log", getprogname());
                fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
                lines = 0;
                last_t = 0;
                interval = perf_trace_interval();
                if (fd >= 0) {
                    Dl_info di;
                    char hdr[256];
                    int n = snprintf(
                        hdr, sizeof(hdr), "# perf_frames pid=%d image=%s base=%p (us; k: n/us(gpu us))\n",
                        (int)getpid(),
                        dladdr((void *)perf_frames_log, &di) && di.dli_fname ? di.dli_fname : "?",
                        dladdr((void *)perf_frames_log, &di) ? di.dli_fbase : NULL);
                    if (n > 0 && (size_t)n < sizeof(hdr)) (void)write(fd, hdr, (size_t)n);
                }
            }
        } else if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }
    const bool traced = mf_perf_tracing();
    if (fd < 0 || lines >= PERF_FRAMES_MAX) {
        if (traced) {
            char sink[8];
            mf_perf_set_tracing(false);
            (void)mf_perf_trace_take(sink, sizeof(sink));
        }
        return;
    }
    const uint64_t t = mf_perf_now_ns() / 1000u;
    const uint64_t thr = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000u;
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    const uint64_t u = (uint64_t)ru.ru_utime.tv_sec * 1000000u + (uint64_t)ru.ru_utime.tv_usec;
    const uint64_t sy = (uint64_t)ru.ru_stime.tv_sec * 1000000u + (uint64_t)ru.ru_stime.tv_usec;
    const bool same_thread = last_t && pthread_equal(last_thread, pthread_self());
    char top[200] = "";
    size_t tl = 0;
    for (unsigned i = 0; i < sizeof(c->flush_top) / sizeof(c->flush_top[0]) && c->flush_top[i].ra; i++) {
        Dl_info di;
        const uintptr_t off = dladdr((void *)c->flush_top[i].ra, &di) && di.dli_fbase
                                  ? c->flush_top[i].ra - (uintptr_t)di.dli_fbase
                                  : c->flush_top[i].ra;
        int n = snprintf(top + tl, sizeof(top) - tl, "%s+0x%lx:%u:%llu", i ? "," : "", (unsigned long)off,
                         c->flush_top[i].n, (unsigned long long)(c->flush_top[i].ns / 1000u));
        if (n <= 0 || (size_t)n >= sizeof(top) - tl) break;
        tl += (size_t)n;
    }
    /* cache maintenance asked for since the last line, by enum mf_clean_caller: calls/us/KB of ranges */
    static struct mf_clean_total clean_last[MF_CLEAN_CALLERS];
    struct mf_clean_total clean[MF_CLEAN_CALLERS];
    char clean_text[160] = "";
    mf_clean_totals(clean);
    for (unsigned i = 0, at = 0; i < MF_CLEAN_CALLERS && at < sizeof(clean_text); i++) {
        at += (unsigned)snprintf(clean_text + at, sizeof(clean_text) - at, "%s%u/%u/%u", i ? "/" : "",
                                 (unsigned)(clean[i].calls - clean_last[i].calls),
                                 (unsigned)((clean[i].ns - clean_last[i].ns) / 1000u),
                                 (unsigned)((clean[i].bytes - clean_last[i].bytes) / 1024u));
        clean_last[i] = clean[i];
    }
    char line[1792];
    int n = snprintf(
        line, sizeof(line),
        "t=%llu dt=%lld thr=%lld pu=%lld ps=%lld csd=%llu/%u sh=%llu/%u/%u mfrp=%llu/%u queued=%u/%u/%u "
        "mfws=%llu/%u "
        "sync=%llu/%u/%llu cl2=%u/%llu wait=%u/%llu lat=%u/%llu clsync=%u/%llu tfu=%u/%llu(%llu) "
        "kcsd=%u/%llu(%llu) busy=%u fl=%u/%u/%llu jobs=%u/%u/%u/%llu/%llu "
        "rpcl=%u/%u/%u rps=%u/%u/%u rpst=%u/%u/%u "
        "setup=%llu/%llu/%llu/%llu cache=%u/%u/%u/%u/%u scan=%llu/%u/%u/%u/%u/%u route=%u/%u/%u/%u/%u "
        "clean=%s%s "
        "top=%s\n",
        (unsigned long long)t, last_t ? (long long)(t - last_t) : -1LL,
        same_thread ? (long long)(thr - last_thr) : -1LL, last_t ? (long long)(u - last_u) : -1LL,
        last_t ? (long long)(sy - last_s) : -1LL, (unsigned long long)(c->csd_ns / 1000u), c->csd_count,
        (unsigned long long)(c->shadow_tfu_ns / 1000u), c->shadow_hits, c->shadow_misses,
        (unsigned long long)(c->mfrp_ns / 1000u), c->mfrp_passes, c->queued_passes, c->queued_surfaces,
        c->queued_behind, (unsigned long long)(c->mfws_ns / 1000u), c->mfws_flushes,
        (unsigned long long)(c->sync_ns / 1000u), c->sync_calls, (unsigned long long)c->sync_bytes,
        c->k_cl_submits, (unsigned long long)(c->k_cl_submit_ns / 1000u), c->k_waits,
        (unsigned long long)(c->k_wait_ns / 1000u), c->job_lats, (unsigned long long)(c->job_lat_ns / 1000u),
        c->k_cl_syncs, (unsigned long long)(c->k_cl_sync_ns / 1000u), c->k_tfus,
        (unsigned long long)(c->k_tfu_ns / 1000u), (unsigned long long)c->k_tfu_gpu_us, c->k_csds,
        (unsigned long long)(c->k_csd_ns / 1000u), (unsigned long long)c->k_csd_gpu_us, c->k_busy,
        c->flush_calls, c->flush_work, (unsigned long long)(c->flush_ns / 1000u), c->jobs, c->jobs_load,
        c->jobs_clear, (unsigned long long)c->jobs_target_px, (unsigned long long)c->jobs_render_px,
        c->rp_bcl_peak, c->rp_indirect_peak, c->rp_rcl_peak, c->rp_cl_splits, c->rp_resource_splits,
        c->rp_barriers, c->rp_st_emit, c->rp_st_grid, c->rp_st_full, (unsigned long long)(c->air_ns / 1000),
        (unsigned long long)(c->variant_ns / 1000), (unsigned long long)(c->compiler_ns / 1000),
        (unsigned long long)(c->cache_ns / 1000), c->mem_hits, c->disk_hits, c->builds, c->disk_attempts,
        c->stored, (unsigned long long)(c->acquire_ns / 1000), c->direct, c->staged, c->fresh, c->full,
        c->fused, c->first_slot, c->same_source, c->other_slot, c->lost, c->remapped, clean_text,
        traced ? " traced" : "", tl ? top : "-");
    if (n > 0 && (size_t)n < sizeof(line)) {
        (void)write(fd, line, (size_t)n);
        lines++;
    }
    if (traced) {
        /* the events of the traced frame, in order (tests/pi/gpu_census.py reads them):
       * J, K, W  a compositor render job, its kinds of draw, its window (mfws.c submit_batch_locked)
       * P, R, G  an AIR render pass and its last job (mfrp_pass_end_mip); X a job a pass was split at
       * C<kernel>:<us> compute, T<us> shadow TFU copies, F<us>@<caller> a wait for mfws work */
        static char tb[MF_PERF_TRACE_MAX + 16];
        size_t tn = mf_perf_trace_take(tb + 6, sizeof(tb) - 7);
        memcpy(tb, "trace ", 6);
        tb[6 + tn] = '\n';
        (void)write(fd, tb, 7 + tn);
    }
    mf_perf_set_tracing(lines % interval == interval / 2u);
    last_t = t;
    last_thr = thr;
    last_thread = pthread_self();
    last_u = u;
    last_s = sy;
}

void mfcs_perf_take(struct mfcs_perf_frame *out) {
    struct mf_perf_counters c;
    mf_perf_take_reset(&c);
    if (MALUM_GRAPHICS_DIAGNOSTICS) perf_frames_log(&c);
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->csd_us = c.csd_ns / 1000u;
    out->csd_count = c.csd_count;
    out->csd_top_us = c.csd_top_ns / 1000u;
    memcpy(out->csd_top_name, c.csd_top_name, sizeof(out->csd_top_name));
    out->shadow_tfu_us = c.shadow_tfu_ns / 1000u;
    out->shadow_hits = c.shadow_hits;
    out->shadow_misses = c.shadow_misses;
    out->mfrp_us = c.mfrp_ns / 1000u;
    out->mfrp_passes = c.mfrp_passes;
    out->mfws_us = c.mfws_ns / 1000u;
    out->mfws_flushes = c.mfws_flushes;
    out->sync_us = c.sync_ns / 1000u;
    out->sync_bytes = c.sync_bytes;
    out->sync_skipped_bytes = c.sync_skipped_bytes;
    out->sync_calls = c.sync_calls;
    out->sync_skipped = c.sync_skipped;
}

void mfcs_perf_add_sync(uint64_t ns, uint64_t synced_bytes, uint64_t skipped_bytes, uint32_t calls,
                        uint32_t skipped) {
    mf_perf_record_sync(ns, synced_bytes, skipped_bytes, calls, skipped);
}

/* The current part of the pass uses 'bo', through a texture copy only ('copied') or directly. */
static void rp_wrap_used(const struct mfrp_pass *ps, struct mf_bo *bo, bool copied) {
    if (bo->part != ps->part) {
        if (!bo->noted) bo->read_whole = true;
        bo->noted = false;
        bo->part = ps->part;
    }
    bo->copied &= copied;
}

static struct mf_bo *rp_wrap_use(struct mfrp_pass *ps, uint32_t handle, uint32_t va, uint32_t size,
                                 bool no_sync, bool no_post_sync, bool shared_read, bool copied) {
    if (!ps->wraps || ps->wraps->used == ps->wraps->cap) {
        const uint32_t cap = 128;
        struct rp_chunk *c = calloc(1, sizeof(*c) + cap * sizeof(struct mf_bo));
        if (!c) return NULL;
        c->cap = cap;
        c->next = ps->wraps;
        ps->wraps = c;
    }
    /* one wrapper per client BO: the job's BO list stays short */
    for (struct rp_chunk *c = ps->wraps; c; c = c->next)
        for (uint32_t i = 0; i < c->used; i++)
            if (c->bo[i].handle == handle &&
                c->bo[i].offset == va) { /* (buffers of a heap share its handle) */
                // A target or any unclassified binding wins in either order.
                c->bo[i].shared_read &= shared_read;
                if (!no_sync) c->bo[i].no_sync = false;
                if (!no_post_sync) c->bo[i].no_post_sync = false;
                if (size && size != ~0u && (c->bo[i].size == ~0u || size > c->bo[i].size))
                    c->bo[i].size = size;
                if (&c->bo[i] == ps->rts[0].surf.bo) ps->reads_target = true;
                rp_wrap_used(ps, &c->bo[i], copied);
                return &c->bo[i];
            }
    struct mf_bo *bo = wrap_bo_ex(&ps->wraps->bo[ps->wraps->used++], handle, va, size, no_sync, no_post_sync);
    bo->shared_read = shared_read;
    bo->copied = copied;
    bo->part = ps->part;
    return bo;
}

static struct mf_bo *rp_wrap_ex(struct mfrp_pass *ps, uint32_t handle, uint32_t va, uint32_t size,
                                bool no_sync, bool no_post_sync, bool shared_read) {
    return rp_wrap_use(ps, handle, va, size, no_sync, no_post_sync, shared_read, false);
}

static struct mf_bo *rp_wrap_buffer(struct mfrp_pass *ps, const struct mfcs_buffer *b, bool read_only) {
#ifdef MALUM_MALI_COMPUTE
    const uint32_t sz = (b->size && b->offset <= ~0u - b->size) ? (b->offset + b->size) : ~0u;
#else
    const uint32_t sz = ~0u;
#endif
    struct mf_bo *bo = rp_wrap_ex(ps, b->handle, b->va, sz, false, false, b->owned_bo && read_only);
    if (bo && b->surface_id) bo->surface_id = b->surface_id;
    if (bo && b->alias) bo->alias = b->alias;
    return bo;
}
