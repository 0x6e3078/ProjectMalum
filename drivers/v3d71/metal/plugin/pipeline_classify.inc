/* Diagnostic switches, and which of the compositor's shaders a WindowServer pipeline is.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* ---- rv_* diagnostics: /private/tmp/malum_composite.log (WindowServer only, capped) ---- */
extern uint64_t mach_absolute_time(void);
/* struct MalumTimebase, mach_timebase_info: declared with rv_host_seconds() */
static int gRvLogFd = -1;
static int gRvLogLines = 0;
/* Tracing: env MALUM_COMPOSITE_TRACE, or the file /private/tmp/malum_trace (looked for every 512 calls,
 * so it can be toggled while WindowServer runs). */
/* Live A/B switches in diagnostic builds, read from /private/tmp/malum_off.
 * Each word turns one feature off: its draws are skipped or its kernels do not run. */
extern long read(int, void *, unsigned long);
static int rv_contains(const char *s, const char *sub);
/* a switch file's words, read again at most every half second: counting calls instead
 * could take minutes to notice a change on a quiet system */
static const char *rv_switch_buf(const char *path, char *buf, size_t size, uint64_t *next) {
    const uint64_t now = rv_uptime_ns();
    if (now >= *next) {
        *next = now + 500000000ull;
        char b[MALUM_SWITCH_BYTES];
        memset(b, 0, sizeof(b)); /* NUL past the words: a draw reading buf mid-copy stays inside it */
        int fd = open(path, 0);
        if (fd >= 0) {
            long n = read(fd, b, sizeof(b) - 1);
            b[n > 0 ? n : 0] = 0;
            close(fd);
        }
        memcpy(buf, b, size < sizeof(b) ? size : sizeof(b));
    }
    return buf;
}
static const char *rv_off_buf(void) {
    if (!MALUM_GRAPHICS_DIAGNOSTICS) return "";
    static char sBuf[MALUM_SWITCH_BYTES];
    static uint64_t sNext = 0;
    return rv_switch_buf("/private/tmp/malum_off", sBuf, sizeof(sBuf), &sNext);
}
/* Diagnostics that cost time on every pass or draw run only when named in /private/tmp/malum_on
 * (diagnostic builds; read like malum_off). Words: "rpwbdiag" - count the chunks a skipped
 * writeback of a read-only application pass would have reverted (memcmp of its mirrors). */
static const char *rv_on_buf(void) {
    if (!MALUM_GRAPHICS_DIAGNOSTICS) return "";
    static char sBuf[MALUM_SWITCH_BYTES];
    static uint64_t sNext = 0;
    return rv_switch_buf("/private/tmp/malum_on", sBuf, sizeof(sBuf), &sNext);
}
static int rv_off(const char *word) {
    return malum_switch_word(rv_off_buf(), word) ? 1 : 0;
}
static int rv_off_word(const char *word) {
    return malum_switch_word(rv_off_buf(), word) ? 1 : 0;
}
static int rv_on_word(const char *word) {
    return malum_switch_word(rv_on_buf(), word) ? 1 : 0;
}
/* "cleanrange", "cleanread" in malum_off: cache maintenance of whole buffers, and after a job also of the buffers
 * it only reads (mfcs_set_cleaning). "cleanonce": see -copyFromBuffer:. */
static void rv_set_cleaning(void) {
    if (MALUM_GPU_HAS_IOKIT_DIAG) mfcs_set_cleaning(!rv_off_word("cleanrange"), !rv_off_word("cleanread"));
}
/* "mergestat" in malum_on: at a commit, at most once a second, what passmerge did so far. */
static void rv_merge_log(void) {
    if (!MALUM_GPU_HAS_PASS_MERGE) return;
    static double last;
    const double now = rv_host_seconds();
    if (now - last < 1.0 || !rv_on_word("mergestat")) return;
    last = now;
    struct mfrp_merge_stats s;
    mfrp_merge_stats(&s);
    char b[700];
    size_t n = (size_t)snprintf(
        b, sizeof(b),
        "mergestat %s: passes %llu kept %llu joined %llu fresh %llu missed %llu, jobs %llu, px %llu loaded "
        "%llu, copies %llu saved %llu, compute %llu; run:",
        getprogname(), (unsigned long long)s.passes, (unsigned long long)s.kept, (unsigned long long)s.joined,
        (unsigned long long)s.fresh, (unsigned long long)s.missed, (unsigned long long)s.jobs,
        (unsigned long long)s.px, (unsigned long long)s.px_loaded, (unsigned long long)s.copies,
        (unsigned long long)s.copies_saved, (unsigned long long)s.compute);
    for (unsigned i = 0; i < MFRP_RUN_REASONS && n < sizeof(b); ++i)
        n += (size_t)snprintf(b + n, sizeof(b) - n, " %s %llu", mfrp_run_reason_name(i),
                              (unsigned long long)s.run[i]);
    if (n < sizeof(b)) n += (size_t)snprintf(b + n, sizeof(b) - n, "; alone:");
    for (unsigned i = 0; i < MFRP_ALONE_REASONS && n < sizeof(b); ++i)
        n += (size_t)snprintf(b + n, sizeof(b) - n, " %s %llu", mfrp_alone_reason_name(i),
                              (unsigned long long)s.alone[i]);
    malum_public_log(b);
}
extern void mfws_submit_pending(void);
extern void mfws_flush_before_pass(void);
extern void mfws_wait_queued(const struct mf_submit_cl *next);
extern bool mf_iokit_seq_cache, mf_iokit_wait_room; /* mfv3d_iokit.h */
extern void mfws_set_pre_flush(void (*fn)(void));
extern void mf_waitstat_frame(const char *path); /* mfv3d.h: wait statistics, written once a second */
/* WindowServer's GPU work all goes through the kernel's one in-order queue (uAPI v2): the
 * compositor's jobs (mfws), the AIR render passes (mfrp) and their texture copies. A job queued
 * after another runs after it, with the kernel's cache maintenance in between, so the main thread
 * only has to wait where the CPU touches the memory, a synchronous (v1) job is next, or a job's
 * user-space cache sync could race a queued one. Words in malum_off turn this back off:
 *   wsorder    AIR passes unordered as before: their texture copies run synchronously after a
 *              wait, a pass waits for earlier passes on its resources (also airflush+wsbarrier)
 *   airflush   an AIR draw waits for all queued compositor work first (mfws_flush), instead of
 *              only submitting it
 *   wsbarrier  a hand-drawn draw or clear waits for every queued AIR pass first, as before
 *   blurtfu    (mfws) the tiled blur's copy is a synchronous v1 TFU again (also wsbarrier) */
static inline int rv_ws_ordered(void) {
    return gIsWindowServer && !rv_off_word("wsorder");
}
static inline int rv_ws_air_queue(void) {
    return rv_ws_ordered() && !rv_off_word("airflush");
}
/* foldqueue: the passes drawn in the compositor's job (airfold) are ordered like the queued ones. What they
 * use is waited for only where the CPU cleans its cache or a vertex stage reads it. "foldqueue" in
 * malum_off: they wait for every queued job that writes what they read. */
static inline int rv_ws_fold_queue(void) {
    return rv_ws_air_queue() && !rv_off_word("foldqueue");
}
static inline int rv_ws_pass_order(void) {
    return !rv_ws_ordered() ? 0 : rv_ws_fold_queue() ? 2 : 1;
}
/* mirqueue: the mirror of an application buffer is filled while queued jobs may still read it. The bytes in
 * use stay the same until their command buffer completes (Metal's rule for the application), so the upload
 * writes what is there already. "mirqueue" in malum_off: the queued passes that use it are waited for. */
static inline int rv_ws_mirror_queue(void) {
    return rv_ws_ordered() && !rv_off_word("mirqueue");
}
static inline int rv_ws_hand_queue(void) {
    return rv_ws_ordered() && !rv_off_word("wsbarrier") && !rv_off_word("blurtfu");
}
/* csqueue: a compute kernel (QuartzCore's backdrop blur) is queued behind the passes and the
 * compositor's jobs instead of after a barrier, and its texture copies are queued too
 * (mfcs_bindings.queue_behind); it still returns once its job is done. "csqueue" in malum_off:
 * barrier, synchronous copies, as before. */
static inline int rv_ws_cs_queue(void) {
    return rv_ws_hand_queue() && !rv_off_word("csqueue");
}
/* csasync: that kernel is not waited for either, if it is known to be short and writes textures only
 * (mfcs_bindings.ticket). "csasync" in malum_off: it is, and so is every pass on what it uses. */
static inline int rv_ws_cs_async(void) {
    return rv_ws_cs_queue() && rv_ws_fold_queue() && !rv_off_word("csasync");
}
/* commitqueue: the commit that shows a picture drawn by the GPU does not wait for the queued passes. The
 * conversion is queued behind them. "commitqueue" in malum_off: it waits before the conversion. */
static inline int rv_ws_commit_queue(void) {
    return rv_ws_hand_queue() && rv_ws_fold_queue() && !rv_off_word("commitqueue");
}
/* deepqueue: jobs and passes of a whole frame may wait to be retired. "deepqueue" in malum_off: 4 and 3 as
 * before (mfws.c checks the word itself). */
static void rv_ws_queue_depth(void) {
    mfrp_set_depth(rv_off_word("deepqueue") ? 3 : 9);
    if (MALUM_GPU_HAS_IOKIT_DIAG) {
        mf_iokit_seq_cache = !rv_off_word("seqcache");
        mf_iokit_wait_room = !rv_off_word("queueroom");
    }
}
/* mfws_set_pre_flush: once hand-drawn work stops draining the AIR passes, every compositor flush
 * (they all precede CPU access or untracked GPU work) drains them instead. Adapted from Jeff
 * Geerling's Pectin pre-flush hook (MIT). */
static void rv_ws_pre_flush(void) {
    if (rv_ws_hand_queue()) mfrp_desktop_barrier();
}
static void rv_ws_wait_frame(void) {
    rv_ws_queue_depth();
    if (MALUM_GPU_HAS_IOKIT_DIAG)
        mf_waitstat_frame(MALUM_GRAPHICS_DIAGNOSTICS ? "/private/tmp/malum_waits" : NULL);
}
extern void mf_waitstat_set_extra(int (*fn)(char *buf, size_t cap, double seconds, uint64_t frames));
/* The wait table's last lines (diagnostic builds): where the GPU's time goes, as the kernel measures
 * it for every process (PerformanceStatistics, refreshed once a second). Its three percentages are
 * render + compute + TFU (Device), render + compute (Renderer) and render + TFU (Tiler), so each
 * engine's share is a difference of two; per frame at WindowServer's frame rate. The display's
 * counters are totals: per second and per direct conversion since the last table. */
static BOOL rv_dict_get_u64(id dict, NSString *key, unsigned long long *v);
static unsigned long long rv_stat_u64(id d, NSString *key) {
    unsigned long long x = 0;
    return rv_dict_get_u64(d, key, &x) ? x : 0;
}
static int rv_ws_gpu_report(char *buf, size_t cap, double seconds, uint64_t frames) {
    static mach_port_t svc;
    static int looked;
    if (!looked) {
        looked = 1;
        void *m = IOServiceMatching(MALUM_GPU_SERVICE_NAME);
        if (m) svc = IOServiceGetMatchingService(0u, m);
    }
    if (!svc || seconds <= 0 || !frames) return 0;
    void *v = IORegistryEntryCreateCFProperty(svc, (void *)@"PerformanceStatistics", NULL, 0u);
    if (!v) return 0;
    id d = [(id)v respondsToSelector:@selector(objectForKey:)] ? (id)v : nil;
#define RV_STAT(k) rv_stat_u64(d, k)
    const long long dev = (long long)RV_STAT(@"Device Utilization %"),
                    ren = (long long)RV_STAT(@"Renderer Utilization %"),
                    til = (long long)RV_STAT(@"Tiler Utilization %");
    const unsigned long long flips = RV_STAT(@"MalumPrimaryFlipsConfirmed"),
                             directs = RV_STAT(@"MalumPrimaryDirectFrames"),
                             gpuUs = RV_STAT(@"MalumPrimaryDirectGpuUs"),
                             encUs = RV_STAT(@"MalumPrimaryDirectEncodeUs");
#undef RV_STAT
    const int have = d != nil;
    CFRelease(v);
    if (!have) return 0;
    static unsigned long long lastFlips, lastDirects, lastGpuUs, lastEncUs;
    const unsigned long long dFlips = flips - lastFlips, dDirects = directs - lastDirects,
                             dGpuUs = gpuUs - lastGpuUs, dEncUs = encUs - lastEncUs;
    const int first = !lastFlips && !lastDirects;
    lastFlips = flips;
    lastDirects = directs;
    lastGpuUs = gpuUs;
    lastEncUs = encUs;
    long long render = ren + til - dev, compute = dev - til, tfu = dev - ren;
    if (render < 0) render = 0;
    if (compute < 0) compute = 0;
    if (tfu < 0) tfu = 0;
    const double msPerPct = 10.0 * seconds / (double)frames; /* 1 % of a second, per frame */
    int n = snprintf(
        buf, cap,
        "kernel (every process): GPU busy %lld%% = %.1f ms/frame: render %.1f, compute %.1f, TFU %.1f\n", dev,
        (double)dev * msPerPct, (double)render * msPerPct, (double)compute * msPerPct,
        (double)tfu * msPerPct);
    if (n < 0 || (size_t)n >= cap || first) return n;
    const int m =
        snprintf(buf + n, cap - (size_t)n,
                 "display: %.1f flips/s, %.1f direct conversions/s, each %.2f ms encode + %.2f ms GPU "
                 "(hand-over to flip armed)\n",
                 (double)dFlips / seconds, (double)dDirects / seconds,
                 dDirects ? (double)dEncUs / (double)dDirects / 1e3 : 0.0,
                 dDirects ? (double)dGpuUs / (double)dDirects / 1e3 : 0.0);
    return m > 0 ? n + m : n;
}
static int gRvCsLogs = 0, gRvCsU = 0; /* compute log caps (reset when tracing is switched on) */
static int gRvCsBackdropLogs = 0;
extern int ftruncate(int, long long);
extern long long lseek(int, long long, int);
static int traceBlur, traceShapes;
static uint64_t lastBlurTarget;
static int rv_trace_on(void) {
    static int sEnv = -1, sFile = 0;
    static unsigned sTick;
    if (sEnv < 0) sEnv = getenv("MALUM_COMPOSITE_TRACE") ? 1 : 0;
    if (sEnv) return 1;
    if (!MALUM_GRAPHICS_DIAGNOSTICS) return 0;
    if ((sTick++ & 511) == 0) {
        int fd = open("/private/tmp/malum_trace", 4 /* O_NONBLOCK */);
        int was = sFile;
        int wasBlur = traceBlur, wasShapes = traceShapes;
        sFile = fd >= 0;
        traceBlur = traceShapes = 0;
        if (fd >= 0) {
            char mode[7];
            long length = read(fd, mode, sizeof(mode));
            traceBlur = malum_blur_request(mode, length);
            traceShapes = malum_shape_request(mode, length);
            close(fd);
        }
        if (wasBlur != traceBlur) lastBlurTarget = 0;
        if (sFile && (!was || wasBlur != traceBlur || wasShapes != traceShapes) && gRvLogFd >= 0) {
            (void)ftruncate(gRvLogFd, 0);
            (void)lseek(gRvLogFd, 0, 0);
            gRvLogLines = 0;
            gRvCsLogs = 0;
            gRvCsU = 0;
            gRvCsBackdropLogs = 0;
        }
    }
    return sFile && !traceBlur && !traceShapes;
}
#define RV_LOG(fmt, ...)                                                                                     \
    do {                                                                                                     \
        if (MALUM_GRAPHICS_DIAGNOSTICS && gIsWindowServer && gRvLogLines < 2500) {                           \
            if (gRvLogFd < 0) gRvLogFd = open("/private/tmp/malum_composite.log", 0x0601, 0644);             \
            if (gRvLogFd >= 0) {                                                                             \
                char _rvb[640];                                                                              \
                int _rvn = snprintf(_rvb, sizeof(_rvb), fmt "\n", ##__VA_ARGS__);                            \
                if (_rvn > 0) {                                                                              \
                    if ((size_t)_rvn > sizeof(_rvb) - 1) _rvn = (int)(sizeof(_rvb) - 1);                     \
                    ++gRvLogLines;                                                                           \
                    (void)write(gRvLogFd, _rvb, (size_t)_rvn);                                               \
                }                                                                                            \
            }                                                                                                \
        }                                                                                                    \
    } while (0)
static int gRvForceLegacy = -1; /* -1 = not decided yet (env), 1 = legacy heuristic compositor */
/* Texture memory last written by a QuartzCore compute kernel we do not execute (keyed by contents
 * pointer, so texture views of the same storage match). */
static const void *gRvCsDirty[24];
static int rv_cs_dirty(const void *p) {
    if (!p) return 0;
    for (int i = 0; i < 24; ++i)
        if (gRvCsDirty[i] == p) return 1;
    return 0;
}
static void rv_cs_mark(const void *p, int dirty) {
    if (!p) return;
    int freeSlot = -1;
    for (int i = 0; i < 24; ++i) {
        if (gRvCsDirty[i] == p) {
            if (!dirty) gRvCsDirty[i] = NULL;
            return;
        }
        if (!gRvCsDirty[i] && freeSlot < 0) freeSlot = i;
    }
    if (dirty) {
        if (freeSlot < 0) {
            for (int i = 0; i < 23; ++i)
                gRvCsDirty[i] = gRvCsDirty[i + 1];
            freeSlot = 23;
        }
        gRvCsDirty[freeSlot] = p;
    }
}
static uint32_t gRvStatDraws = 0, gRvStatSkips = 0, gRvStatLegacy = 0, gRvStatTris = 0;
static uint64_t gRvStatPixels = 0, gRvStatTicks = 0;
/* Per-present histogram of skipped pipelines (diagnostics: which effects are missing on screen). */
typedef struct {
    const void *pso;
    char name[40];
    uint32_t n;
    uint16_t w, h;
} RvSkipEnt;
static RvSkipEnt gRvSkipTab[12];
static int gRvSkipCount = 0;
static int rv_glass_trace_on(void);
static void rv_glass_trace_cs(const char *name, const char *route, MalumV3DTexture *const *tex,
                              const uint32_t groups[3], const uint32_t threads[3]);
static void rv_glass_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rv_note_skip(const void *pso, const char *name, NSUInteger w, NSUInteger h) {
    if (rv_glass_trace_on()) rv_glass_log("S %s on %lux%lu", name ? name : "-", w, h);
    for (int i = 0; i < gRvSkipCount; ++i)
        if (gRvSkipTab[i].pso == pso) {
            ++gRvSkipTab[i].n;
            return;
        }
    if (gRvSkipCount >= 12) return;
    RvSkipEnt *e = &gRvSkipTab[gRvSkipCount++];
    e->pso = pso;
    e->n = 1;
    e->w = (uint16_t)w;
    e->h = (uint16_t)h;
    size_t k = 0;
    if (name)
        for (; name[k] && k < sizeof(e->name) - 1; ++k)
            e->name[k] = name[k];
    e->name[k] = 0;
}

static int rv_contains(const char *s, const char *sub) {
    if (!s || !sub) return 0;
    size_t n = strlen(sub);
    for (; *s; ++s) {
        size_t i = 0;
        while (i < n && s[i] && s[i] == sub[i])
            ++i;
        if (i == n) return 1;
    }
    return 0;
}
static int rv_ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

static const char *rv_vs_name(int vs) {
    switch (vs) {
    case RV_VS_QC_SPC:
        return "qc-spc";
    case RV_VS_QC_GEN:
        return "qc-gen";
    case RV_VS_SL_TEX:
        return "sl-tex";
    case RV_VS_SL_COLOR:
        return "sl-color";
    case RV_VS_VD_GENERIC:
        return "vd";
    case RV_VS_SKIP:
        return "skip";
    default:
        return "legacy";
    }
}
static const char *rv_fs_name(int fs) {
    switch (fs) {
    case RV_FS_COLOR:
        return "color";
    case RV_FS_TEX:
        return "tex";
    case RV_FS_TEX_ALPHA:
        return "tex-alpha";
    case RV_FS_TEX_MASK:
        return "tex-mask";
    case RV_FS_SHADOW_ALPHA:
        return "shadow-alpha";
    case RV_FS_GENERIC:
        return "generic";
    case RV_FS_QC:
        return "qc-stage";
    case RV_FS_GLASS:
        return "glass";
    case RV_FS_GLASS_TEX:
        return "glass-tex";
    case RV_FS_VBLUR:
        return "vblur";
    case RV_FS_BLUR:
        return "blur";
    default:
        return "skip";
    }
}

/* QuartzCore fragment names are a sequence of capitalised tokens before the first '_' (the inputs):
 *   T<op>   texture stage (must be first), A<n> / S<n> modifiers, X<flags> terminal output stage
 *   ("Xhfc", "Xhfcn", "Xhfcx", "Xghfc" = generic uber shader).
 *   B<mode> selects one framebuffer operation.
 * Returns 0 for an unknown stage, 1 for specialized and 2 for generic. */
static int rv_qc_frag_grammar(const char *fn, int *hasT, int *blend) {
    *hasT = 0;
    *blend = RV_BF_NONE;
    if (!fn || fn[0] < 'A' || fn[0] > 'Z') return 0;
    const char *q = fn;
    int first = 1, sawX = 0, generic = 0;
    while (*q && *q != '_') {
        if (*q < 'A' || *q > 'Z') return 0;
        const char *t = q + 1;
        while (*t && *t != '_' && !(*t >= 'A' && *t <= 'Z'))
            ++t;
        size_t len = (size_t)(t - q);
        if (sawX) return 0; /* nothing may follow the output stage */
        if (q[0] == 'T' && first && len == 4) {
            *hasT = 1;
        } else if ((q[0] == 'A' || q[0] == 'S') && len == 2 && q[1] >= '0' && q[1] <= '9') {
            /* modifiers */
        } else if (q[0] == 'L' && len == 3 && q[1] >= 'a' && q[1] <= 'z' && q[2] >= 'a' && q[2] <= 'z') {
            /* vertex-layout modifier (e.g. "Lln" in "TcmaLlnXhfc") */
        } else if (q[0] == 'B' && len == 4 && !*blend) {
            *blend = fragment_blend_token(q);
            if (!*blend || (first && *blend == RV_BF_SDFU)) return 0;
        } else if (q[0] == 'X' && len >= 2) {
            sawX = 1;
            if (q[1] == 'g') generic = 1;
        } else {
            return 0;
        }
        first = 0;
        q = t;
    }
    if (!sawX) return 0;
    return generic ? 2 : 1;
}

/* Classify a pipeline from its (specialised) shader names. QuartzCore fragment names encode the
 * uber-shader configuration: "T<op>" texture stage (img = image, cim = colour*image, mua = image *
 * mask alpha), "_I<in>" texture inputs ("alp" = alpha-only), "Xg..." = generic (config-buffer) shader,
 * no "T" = vertex colour only. Effects we cannot reproduce (glass, backdrop blur, rims) are skipped. */
static void malum_rv_classify(MalumV3DRenderPipelineState *pso) {
    const char *vn = pso->_vertName ? [pso->_vertName UTF8String] : NULL;
    const char *fn = pso->_fragName ? [pso->_fragName UTF8String] : NULL;
    if (!vn) vn = "";
    if (!fn) fn = "";
    static int sNoGlass = -1, sNoBvcm = -1, sVcmAsImg = -1;
    if (sNoGlass < 0) {
        sNoGlass = getenv("MALUM_NO_GLASS_TINT") ? 1 : 0;
        sNoBvcm = getenv("MALUM_NO_BVCM") ? 1 : 0;
        sVcmAsImg = getenv("MALUM_VCM_AS_IMG") ? 1 : 0;
    }
    int vs = RV_VS_UNKNOWN, fs = RV_FS_SKIP;
    int qc = 0, qcHasT = 0, qcBlend = RV_BF_NONE;
    int fragment = rv_qc_frag_grammar(fn, &qcHasT, &qcBlend);
    if (malum_has_prefix(vn, "Vfx") || malum_has_prefix(vn, "fixed_vert_")) {
        vs = pso->_rvVdValid ? RV_VS_QC_SPC : RV_VS_QC_GEN;
        qc = 1;
        pso->_rvTexMatrix = (vn[0] == 'V' && vn[3] == 'U') ? 1 : 0;
    } else if (strcmp(vn, "SimpleColorVertex") == 0) {
        vs = pso->_rvVdValid ? RV_VS_SL_COLOR : RV_VS_UNKNOWN;
    } else if ((malum_has_prefix(vn, "Simple") || malum_has_prefix(vn, "Uber") ||
                malum_has_prefix(vn, "Blur") || malum_has_prefix(vn, "StyledDebug")) &&
               rv_ends_with(vn, "Vertex")) {
        vs = pso->_rvVdValid ? RV_VS_SL_TEX : RV_VS_UNKNOWN;
    } else if (strcmp(vn, "variable_blur_vert_lph") == 0 && strcmp(fn, "variable_blur_frag_lph") == 0 &&
               pso->_rvVdValid) {
        /* material blur: tc0 = source (mip texture, slot 3), tc1 = blur-radius mask (slot 4);
         * variable_blur_vert_lph transforms BOTH tc0 and tc1 by float4 texmat[2] at buffer(3). */
        vs = RV_VS_QC_SPC;
        qc = 1;
        pso->_rvTexMatrix = 1;
    } else if ((strcmp(vn, "downsample_blur_vert_lph") == 0 || strcmp(vn, "downsample_blur_vert_lpf") == 0) &&
               pso->_rvVdValid &&
               (strcmp(fn, "downsample_4_frag_lph") == 0 || strcmp(fn, "downsample_6_frag_lph") == 0 ||
                strcmp(fn, "downsample_8_frag_lph") == 0 || strcmp(fn, "single_pass_blur_3_lph") == 0 ||
                strcmp(fn, "downsample_blur_2_frag_lph") == 0 ||
                strcmp(fn, "downsample_blur_4_frag_lph") == 0)) {
        /* multi-tap blur / downsample fragment pass: MVP @2, texmat0 @3, DownsampleBlurUniforms/NarrowBlurUniforms @1 */
        vs = RV_VS_QC_SPC;
        qc = 1;
        pso->_rvTexMatrix = 1;
        /* tap layouts of the real shaders (QuartzCore AIR): see RV_BLUR_* */
        pso->_rvBlurTaps = 1;
        if (strcmp(fn, "single_pass_blur_3_lph") == 0)
            pso->_rvBlurKind = RV_BLUR_NARROW3;
        else if (strcmp(fn, "downsample_6_frag_lph") == 0)
            pso->_rvBlurKind = RV_BLUR_DS6;
        else if (strcmp(fn, "downsample_8_frag_lph") == 0)
            pso->_rvBlurKind = RV_BLUR_DS8;
        else if (strcmp(fn, "downsample_blur_2_frag_lph") == 0)
            pso->_rvBlurKind = RV_BLUR_DSB2;
        else if (strcmp(fn, "downsample_blur_4_frag_lph") == 0)
            pso->_rvBlurKind = RV_BLUR_DSB4;
        else
            pso->_rvBlurKind = RV_BLUR_DS4;
    } else if ((strcmp(vn, "sdf_filter_vert_lph") == 0 || strcmp(vn, "variable_blur_vert_lph") == 0) &&
               malum_has_prefix(fn, "glass_background") && pso->_rvVdValid && !sNoGlass) {
        /* Liquid Glass platter (Dock, tooltips, menu bar, popovers):
         * - sdf_filter_vert_lph + glass_background_sdf_*: analytic rounded-rect SDF (tc0 = shape coords, tm=0).
         * - variable_blur_vert_lph + glass_background_*: texture-backed SDF in t1 + backdrop in t0 (tm=1). */
        int isSdfVert = (strcmp(vn, "sdf_filter_vert_lph") == 0);
        vs = RV_VS_QC_SPC;
        qc = 1;
        pso->_rvTexMatrix = isSdfVert ? 0 : 1;
        pso->_rvGlassTint = isSdfVert ? 2 : 3;
    } else if (rv_contains(vn, "_vert") || malum_has_prefix(vn, "read_surf")) {
        /* No built-in renderer. WindowServer runs the installed functions via AIR. */
        vs = RV_VS_SKIP;
        qc = 1;
    } else if (pso->_rvVdValid) {
        vs = RV_VS_VD_GENERIC;
    }
    if (vs == RV_VS_UNKNOWN || vs == RV_VS_SKIP) {
        fs = RV_FS_SKIP;
    } else if (qc) {
        if (pso->_rvBlurTaps != 0) {
            fs = RV_FS_BLUR;
        } else if (strcmp(fn, "variable_blur_frag_lph") == 0) {
            fs = RV_FS_VBLUR;
        } else if (malum_has_prefix(fn, "glass_") && rv_contains(fn, "background") && !sNoGlass) {
            /* Analytic SDF glass -> RV_FS_GLASS; texture-backed SDF glass -> RV_FS_GLASS_TEX. */
            fs = (pso->_rvGlassTint == 3)   ? RV_FS_GLASS_TEX
                 : (pso->_rvGlassTint == 2) ? RV_FS_GLASS
                                            : RV_FS_COLOR;
            if (!pso->_rvGlassTint) pso->_rvGlassTint = 1;
        } else if (malum_has_prefix(fn, "glass_") || fn[0] == 'K') {
            fs = RV_FS_SKIP;
        } else if (!malum_has_prefix(fn, "fixed_frag_") && !fragment) {
            fs = RV_FS_SKIP;
        } else if (fn[0] == 'T' && fn[1] && fn[2] && fn[3]) {
            char op[4] = {fn[1], fn[2], fn[3], 0};
            int nIn = 0, bad = 0, ins[2] = {RV_IN_NONE, RV_IN_NONE};
            for (const char *q = fn; *q; ++q) {
                if (q[0] == '_' && q[1] == 'I') {
                    const char *r = q + 2;
                    size_t k = 0;
                    while (r[k] && r[k] != '_')
                        ++k;
                    int code = RV_IN_NONE;
                    /* "<in>" or "<in><modifiers>" (e.g. "srcM1", "srcCcl" = clamp to the source rect):
                     * modifiers start upper-case; most only refine sampling and are ignored. "N3O..." is the
                     * image's colour program: _rvDraw takes it from the function constants (videocolor) */
                    int modOk = (k >= 3) && (k == 3 || (r[3] >= 'A' && r[3] <= 'Z'));
                    if (modOk) code = rv_input_for_name(r);
                    if (code == RV_IN_NONE) bad = 1;
                    if (nIn < 2) ins[nIn] = code;
                    if (nIn < 2 && k >= 6 && malum_has_prefix(r + 3, "Fmb"))
                        pso->_rvMipFour |= (uint8_t)(1u << nIn);
                    ++nIn;
                }
            }
            int qop = 0;
            if (!strcmp(op, "img")) {
                qop = RV_OP_IMG;
                pso->_rvIgnoreColor = 1;
            } else if (!strcmp(op, "cim"))
                qop = RV_OP_IMG;
            /* "vcm" = vibrant colour matrix of the source: approximated by the source itself */
            else if (!strcmp(op, "vcm"))
                qop = sVcmAsImg ? RV_OP_IMG : RV_OP_VCM;
            else if (!strcmp(op, "mua"))
                qop = RV_OP_MUA;
            else if (!strcmp(op, "m1a"))
                qop = RV_OP_M1A;
            else if (!strcmp(op, "lrp"))
                qop = RV_OP_LRP;
            else if (!strcmp(op, "add"))
                qop = RV_OP_ADD;
            else if (!strcmp(op, "mpc")) {
                /* fc_texture_function: 57, the luminance curve, in every variant recorded from macOS 27.2.1
                 * (tests/graphics/mfcs/qcrp_pi_constants.txt); 56 is the per-component mix */
                qop = RV_OP_IMG;
                pso->_rvTexFn = pso->_fc[28] == 56u ? RV_TF_MIX : RV_TF_LUMC;
            } else if (!strcmp(op, "crv")) {
                qop = RV_OP_IMG;
                pso->_rvTexFn = RV_TF_LUMC;
            } /* luminance curve */
            else if (!strcmp(op, "c4p")) {
                qop = RV_OP_IMG;
                pso->_rvTexFn = RV_TF_CM4;
                pso->_rvIgnoreColor = 1;
            } else if (!strcmp(op, "c3s")) {
                qop = RV_OP_IMG;
                pso->_rvTexFn = RV_TF_CM3;
            } /* 3x3 colour matrix + bias */
            else if (!strcmp(op, "c33")) {
                qop = RV_OP_IMG;
                pso->_rvTexFn = RV_TF_CM3NB;
                pso->_rvIgnoreColor = 1;
            } /* 3x3 colour matrix, no bias */
            else if (!strcmp(op, "sdr")) {
                qop = RV_OP_IMG;
                pso->_rvTexFn = RV_TF_GAIN;
            } /* rgb gain (IR 103) */
            else if (!strcmp(op, "pnc"))
                qop = RV_OP_PNC;
            else if (!strcmp(op, "bds"))
                qop = RV_OP_BDS;
            else if (!strcmp(op, "bvc"))
                qop = RV_OP_BVC;
            else if (!strcmp(op, "dkf")) {
                qop = RV_OP_IMG;
                pso->_rvTexFn = RV_TF_DKF;
            } /* glass rim highlight */
            else if (!strcmp(op, "dff")) {
                qop = RV_OP_IMG;
                pso->_rvTexFn = RV_TF_DFF;
            } /* sdf_fill solid fill */
            else if (!strcmp(op, "rim")) {
                qop = RV_OP_IMG;
                pso->_rvTexFn = RV_TF_RIM;
            } /* sdf_rim band */
            else if (!strcmp(op, "cma")) {
                qop = RV_OP_IMG;
                pso->_rvTexFn = RV_TF_CMA;
            } /* premultiplied colour */
            else if (!strcmp(op, "spl")) {
                qop = RV_OP_IMG;
                pso->_rvTexFn = RV_TF_SPL;
            } /* colour * in0.a */
            if (pso->_rvTexFn == RV_TF_CMA && nIn == 0 && !bad) {
                nIn = 1;
                ins[0] = RV_IN_WHT;
            }
            if (nIn == 0 || bad || !qop || nIn > 2 || (qop != RV_OP_IMG && qop != RV_OP_VCM && nIn != 2)) {
                fs = RV_FS_SKIP; /* procedural/effect stage we do not reproduce */
            } else {
                pso->_rvQcOp = qop;
                pso->_rvQcIn0 = ins[0];
                pso->_rvQcIn1 = ins[1];
                pso->_rvPlusD = qcBlend == RV_BF_PLUSD;
                pso->_rvBlendFn = pso->_rvPlusD ? RV_BF_NONE : qcBlend;
                /* "...Xhfcu": unclamped float output (SDF textures) */
                pso->_rvFloatOut = rv_contains(fn, "Xhfcu") ? 1 : 0;
                if (qcBlend)
                    fs = RV_FS_QC;
                else if (qop == RV_OP_VCM)
                    fs = RV_FS_QC;
                else if (pso->_rvTexFn)
                    fs = RV_FS_QC;
                else if (qop == RV_OP_IMG && nIn == 1 && ins[0] == RV_IN_SRC)
                    fs = RV_FS_TEX;
                else if (qop == RV_OP_IMG && nIn == 1 && ins[0] == RV_IN_ALP)
                    fs = RV_FS_TEX_ALPHA;
                else
                    fs = RV_FS_QC;
            }
        } else if (malum_has_prefix(fn, "fixed_frag_") || fragment == 2) {
            fs = RV_FS_GENERIC;
        } else if (!qcHasT && !(qcBlend == RV_BF_VCM && sNoBvcm)) {
            pso->_rvPlusD = qcBlend == RV_BF_PLUSD;
            pso->_rvBlendFn = pso->_rvPlusD ? RV_BF_NONE : qcBlend;
            fs = RV_FS_COLOR;
            if (qcBlend && qcBlend != RV_BF_VCM) {
                fs = RV_FS_QC;
                pso->_rvQcOp = RV_OP_IMG;
                pso->_rvQcIn0 = RV_IN_WHT;
            }
        } else {
            fs = RV_FS_SKIP;
        }
    } else {
        if (strcmp(fn, "SimpleColorFragment") == 0)
            fs = RV_FS_COLOR;
        else if (strcmp(fn, "AlphaTextureFragment") == 0)
            fs = RV_FS_SHADOW_ALPHA;
        else if (rv_contains(fn, "Shadow") || rv_contains(fn, "Blur") || rv_contains(fn, "Ripple") ||
                 malum_has_prefix(fn, "InPlace") || rv_contains(fn, "YCbCr") || rv_contains(fn, "Debug") ||
                 rv_contains(fn, "Lanczos") || rv_contains(fn, "Lighting"))
            fs = RV_FS_SKIP;
        else if (rv_contains(fn, "Texture") || rv_contains(fn, "Composite") || rv_contains(fn, "Grayscale"))
            fs = RV_FS_TEX;
        else
            fs = (vs == RV_VS_SL_COLOR) ? RV_FS_COLOR : RV_FS_SKIP;
    }
    pso->_rvVs = vs;
    pso->_rvFs = fs;
    /* QuartzCore specialised fragment names: the output-stage token "X<flags>" carries 'u' when the
     * pipeline was built with unbounded_range (function constant 39; every RGBA16Float WindowServer target) */
    pso->_rvUnbounded = 0;
    for (const char *q = fn; *q && *q != '_'; ++q) {
        if (q[0] != 'X' || !(q[1] >= 'a' && q[1] <= 'z')) continue;
        for (const char *t = q + 1; *t >= 'a' && *t <= 'z'; ++t)
            if (*t == 'u') pso->_rvUnbounded = 1;
        break;
    }
    /* SkyLight's plain copy does not clamp. It brings what was not redrawn from one desktop buffer to the
     * other: clamped, highlights of an HDR display blink as the buffers alternate. */
    if (strcmp(fn, "SimpleTextureFragment") == 0) pso->_rvUnbounded = 1;
}

static void malum_rv_read_pipeline(MalumV3DRenderPipelineState *pso, id desc) {
    pso->_rvWriteMask = 15u;
    pso->_rvSrcRGB = 1u;
    pso->_rvDstRGB = 0u;
    pso->_rvSrcA = 1u;
    pso->_rvDstA = 0u;
    if (!desc) {
        malum_rv_classify(pso);
        return;
    }
    if ([desc respondsToSelector:@selector(colorAttachments)]) {
        id atts = [desc colorAttachments];
        id a0 = atts ? [atts objectAtIndexedSubscript:0] : nil;
        if (a0) {
            if ([a0 respondsToSelector:@selector(isBlendingEnabled)])
                pso->_rvBlend = [a0 isBlendingEnabled] ? 1 : 0;
            if ([a0 respondsToSelector:@selector(sourceRGBBlendFactor)])
                pso->_rvSrcRGB = (uint8_t)[a0 sourceRGBBlendFactor];
            if ([a0 respondsToSelector:@selector(destinationRGBBlendFactor)])
                pso->_rvDstRGB = (uint8_t)[a0 destinationRGBBlendFactor];
            if ([a0 respondsToSelector:@selector(rgbBlendOperation)])
                pso->_rvOpRGB = (uint8_t)[a0 rgbBlendOperation];
            if ([a0 respondsToSelector:@selector(sourceAlphaBlendFactor)])
                pso->_rvSrcA = (uint8_t)[a0 sourceAlphaBlendFactor];
            if ([a0 respondsToSelector:@selector(destinationAlphaBlendFactor)])
                pso->_rvDstA = (uint8_t)[a0 destinationAlphaBlendFactor];
            if ([a0 respondsToSelector:@selector(alphaBlendOperation)])
                pso->_rvOpA = (uint8_t)[a0 alphaBlendOperation];
            if ([a0 respondsToSelector:@selector(writeMask)])
                pso->_rvWriteMask = (uint8_t)([a0 writeMask] & 15u);
            if ([a0 respondsToSelector:@selector(pixelFormat)]) pso->_rvColorPf = [a0 pixelFormat];
        }
    }
    if ([desc respondsToSelector:@selector(vertexDescriptor)]) {
        id vd = [desc vertexDescriptor];
        if (vd && [vd respondsToSelector:@selector(attributes)] &&
            [vd respondsToSelector:@selector(layouts)]) {
            id attrs = [vd attributes];
            id lays = [vd layouts];
            int any = 0;
            for (int i = 0; i < 8 && attrs; ++i) {
                id a = [attrs objectAtIndexedSubscript:(NSUInteger)i];
                if (!a || ![a respondsToSelector:@selector(format)]) continue;
                NSUInteger f = [a format];
                NSUInteger b = [a bufferIndex];
                if (!f || f > 255u || b >= 16u) continue;
                pso->_rvAttrFmt[i] = (uint8_t)f;
                pso->_rvAttrBuf[i] = (uint8_t)b;
                pso->_rvAttrOff[i] = (uint16_t)([a offset] & 0xffffu);
                any = 1;
            }
            for (int i = 0; i < 8 && lays; ++i) {
                id l = [lays objectAtIndexedSubscript:(NSUInteger)i];
                if (!l || ![l respondsToSelector:@selector(stride)]) continue;
                pso->_rvStride[i] = (uint32_t)[l stride];
                pso->_rvStep[i] = (uint8_t)[l stepFunction];
            }
            pso->_rvVdValid = any;
        }
    }
    malum_rv_classify(pso);
}

static void malum_rv_log_pso(MalumV3DRenderPipelineState *pso) {
    if (!gIsWindowServer || pso->_rvLogged) return;
    pso->_rvLogged = 1;
    char vdTxt[160];
    int o = 0;
    vdTxt[0] = 0;
    for (int i = 0; i < 8 && o < (int)sizeof(vdTxt) - 24; ++i) {
        if (!pso->_rvAttrFmt[i]) continue;
        int n = snprintf(vdTxt + o, sizeof(vdTxt) - (size_t)o, " a%d=f%u@%u+%u", i, pso->_rvAttrFmt[i],
                         pso->_rvAttrBuf[i], pso->_rvAttrOff[i]);
        if (n > 0) o += n;
    }
    for (int i = 0; i < 8 && o < (int)sizeof(vdTxt) - 16; ++i) {
        if (!pso->_rvStride[i]) continue;
        int n = snprintf(vdTxt + o, sizeof(vdTxt) - (size_t)o, " L%d=%u", i, pso->_rvStride[i]);
        if (n > 0) o += n;
    }
    RV_LOG("pso %s/%s%s vf=%.40s ff=%.48s blend=%d(%u,%u,%u|%u,%u,%u) wm=%u pf=%lu tm=%d vd=[%s ]",
           rv_vs_name(pso->_rvVs), rv_fs_name(pso->_rvFs), pso->_rvGlassTint == 1 ? "(fixed-tint)" : "",
           pso->_vertName ? [pso->_vertName UTF8String] : "-",
           pso->_fragName ? [pso->_fragName UTF8String] : "-", pso->_rvBlend, pso->_rvSrcRGB, pso->_rvDstRGB,
           pso->_rvOpRGB, pso->_rvSrcA, pso->_rvDstA, pso->_rvOpA, pso->_rvWriteMask,
           (unsigned long)pso->_rvColorPf, pso->_rvTexMatrix, vdTxt);
    if (pso->_fcSet[0] | pso->_fcSet[1]) {
        char fcTxt[600];
        int q = 0;
        fcTxt[0] = 0;
        for (int i = 0; i < 128 && q < (int)sizeof(fcTxt) - 16; ++i) {
            if (!(pso->_fcSet[i >> 6] & (1ull << (i & 63)))) continue;
            int n = snprintf(fcTxt + q, sizeof(fcTxt) - (size_t)q, " %d=%u", i, pso->_fc[i]);
            if (n > 0) q += n;
        }
        RV_LOG("  fc%s", fcTxt);
    }
}

/* Asynchronous pipeline creation. Real Metal runs completion handlers later on its own thread;
 * QuartzCore relies on that (it falls back to a generic pipeline for the current draw and must
 * not be re-entered while it is encoding). Running the handler inline in the middle of
 * QuartzCore's draw setup corrupted its vertex-buffer state for the rest of the frame
 * (offline harness: MVP region overwritten, every later draw garbage). */
typedef void *MalumDispatchQueue;
extern MalumDispatchQueue dispatch_get_global_queue(long identifier, unsigned long flags);
extern void dispatch_async_f(MalumDispatchQueue queue, void *context, void (*work)(void *));
/* Freestanding equivalents of the SDK dispatch group and semaphore ABI. */
extern void *dispatch_semaphore_create(intptr_t);
extern long dispatch_semaphore_signal(void *);
extern long dispatch_semaphore_wait(void *, uint64_t);
extern void *dispatch_group_create(void);
extern long dispatch_group_wait(void *, uint64_t);
extern void dispatch_group_enter(void *);
extern void dispatch_group_leave(void *);
extern void dispatch_release(void *);
struct MalumAsyncPso {
    id dev;
    id desc;
    id handler;
    int kind;
    NSUInteger options;
};
static void malum_rv_async_pso_work(void *ctx) {
    struct MalumAsyncPso *a = (struct MalumAsyncPso *)ctx;
    NSError *err = nil;
    id pso = [a->dev newRenderPipelineStateWithDescriptor:a->desc error:&err];
    if (a->kind == 2)
        malum_invoke_block2(a->handler, pso, err);
    else
        malum_invoke_block3(a->handler, pso, pso ? reflect_render_pipeline(a->desc, a->options) : nil, err);
    if (pso) [pso release];
    [a->handler release];
    [a->desc release];
    [a->dev release];
    free(a);
}
static int malum_rv_async_pso(id dev, id desc, id handler, int kind, NSUInteger options) {
    /* Opt-in (MALUM_ASYNC_PSO=1): the default stays synchronous, as before this change. */
    if (!gIsWindowServer || !getenv("MALUM_ASYNC_PSO")) return 0;
    struct MalumAsyncPso *a = (struct MalumAsyncPso *)malloc(sizeof(*a));
    if (!a) return 0;
    a->dev = [dev retain];
    a->desc = desc ? [desc copy] : nil; /* the caller may mutate its descriptor after returning */
    a->handler = [handler copy];
    a->kind = kind;
    a->options = options;
    dispatch_async_f(dispatch_get_global_queue(0, 0), a, malum_rv_async_pso_work);
    return 1;
}

static int rv_tex_from(RvTex *t, MalumV3DTexture *tex, MalumV3DSamplerState *samp) {
    memset(t, 0, sizeof(*t));
    if (!tex || !tex->_contents || !tex->_width || !tex->_height || !tex->_pitch || !tex->_bytesLen) return 0;
    NSUInteger bpp = malum_bpp(tex->_pixelFormat);
    if (bpp != 1 && bpp != 2 && bpp != 4 && bpp != 8) return 0;
    t->base = (const uint8_t *)tex->_contents;
    t->pitch = tex->_pitch;
    t->len = tex->_bytesLen;
    t->w = (int)tex->_width;
    t->h = (int)tex->_height;
    t->pf = tex->_pixelFormat;
    t->alpha = (const uint8_t *)tex->_alphaContents;
    t->alphaPitch = tex->_alphaPitch;
    t->alphaLen = tex->_alphaLen;
    t->normalized = (samp && samp->_rvValid) ? samp->_rvNormalized : -1; /* -1: decide from texcoord range */
    t->linear = samp ? samp->_rvLinear : 1;
    t->mip = samp && samp->_rvValid && samp->_rvMip <= 2 ? samp->_rvMip : 0;
    return 1;
}
