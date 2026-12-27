/* The device's state, its lock, logging, and mfcs_init.
 * Part of mfcs.c, which is compiled as a whole. */
/* ---- state -------------------------------------------------------------- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* Optional serialization mutex for AIR -> NIR (LLVM) frontend translation.
 * mf_air_to_nir_linked() creates/disposes a per-call LLVMContext, uses _Thread_local
 * t_int64, and builds stack-local LLVM PassManagers, so workers translate in parallel
 * across cores by default. Set MALUM_SERIAL_LLVM=1 to re-enable serialization for A/B. */
static pthread_mutex_t g_front_lock = PTHREAD_MUTEX_INITIALIZER;

static inline bool mf_serial_llvm(void) {
    static int s_serial = -1;
    int v = __atomic_load_n(&s_serial, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *e = getenv("MALUM_SERIAL_LLVM");
        v = (e && e[0] && e[0] != '0') ? 1 : 0;
        __atomic_store_n(&s_serial, v, __ATOMIC_RELAXED);
    }
    return v != 0;
}
static struct mf_iokit g_kio;
/* the IOKit backend the device submits through: g_kio (mfcs_init), or the caller's
 * (mfcs_init_backend with mf_iokit_ops); NULL for other backends. Its last_kr / last_job_us
 * describe the last submit (errors used to print g_kio's, which mfcs_init_backend never
 * touches, so a failed submit in test_mfcs --hw read "kr 0x0"). */
static struct mf_iokit *g_kio_used;
static void rp_drain_locked(void);
static void rp_run_all_kept_locked(enum mfrp_run_reason why);
struct mfrp_pass;
static void cs_wait_uses_locked(const struct mfcs_pipeline *p, const struct mfcs_bindings *b);
static struct mfrp_pass *cs_pass_new_locked(uint32_t unif_bytes, struct mf_bo **scratch, struct mf_bo **unif);
struct cs_shadow_ref;
static bool cs_pass_queued_locked(struct mfrp_pass *ps, const struct mfcs_pipeline *p,
                                  const struct mfcs_bindings *b, struct cs_shadow_ref *refs, uint32_t nrefs,
                                  uint64_t seq);
static void rp_pass_free_locked(struct mfrp_pass *ps);
static void rp_drain_queued_locked(void);
static void cs_shared_grows_locked(uint32_t bytes);
static bool g_cs_async_failed; /* a queued dispatch failed: they are waited for from then on */
static void rp_wait_handle_locked(uint32_t handle);
static void rp_wait_access_locked(uint32_t handle, uint32_t va, bool shared_read, uint32_t alias);
static bool rp_same_memory(const struct mf_bo *a, const struct mf_bo *b);
static inline uint32_t rp_last_kr(void) {
    return g_kio_used ? (uint32_t)g_kio_used->last_kr : 0u;
}
/* "; ..." about the job when the last submit failed in its wait, else "" */
static const char *rp_wait_why(char *buf, size_t size) {
    if (g_kio_used)
        mf_iokit_describe_wait(g_kio_used, buf, size);
    else if (size)
        buf[0] = 0;
    return buf;
}
static inline uint64_t rp_last_job_us(void) {
    return g_kio_used ? g_kio_used->last_job_us : 0u;
}
/* mfrp_set_async: shadow copies join the kernel's in-order job queue, and a
 * pass only waits for earlier passes where the CPU or an unordered job needs
 * their results. Off unless a caller turns it on. */
static int g_rp_async;
void mfrp_set_async(int on) {
    __atomic_store_n(&g_rp_async, on, __ATOMIC_RELAXED);
}
static inline bool rp_ordered(void) {
    return __atomic_load_n(&g_rp_async, __ATOMIC_RELAXED) && g_kio_used && g_kio_used->queued_compute;
}
/* mfrp_set_async(2): the passes the compositor takes into its jobs are ordered with the queued ones as well. */
static inline bool rp_fold_ordered(void) {
    return __atomic_load_n(&g_rp_async, __ATOMIC_RELAXED) > 1 && rp_ordered();
}
/* mfrp_set_foreign_wait: another user of the kernel queue (WindowServer's compositor) that can
 * still have jobs queued when a pass is submitted. */
static void (*g_foreign_wait)(const struct mf_submit_cl *next);
void mfrp_set_foreign_wait(void (*fn)(const struct mf_submit_cl *next)) {
    __atomic_store_n(&g_foreign_wait, fn, __ATOMIC_RELEASE);
}
/* Before a synchronous job (next NULL), which overtakes the queue, or before a queued job that
 * syncs caches from user space. */
static inline void rp_foreign_wait(const struct mf_submit_cl *next) {
    void (*fn)(const struct mf_submit_cl *) = __atomic_load_n(&g_foreign_wait, __ATOMIC_ACQUIRE);
    if (fn) fn(next);
}
static struct mf_device g_dev;
static bool g_inited, g_ok;
static struct mf_bo *g_scratch;
static FILE *g_log;

static void logf_(const char *fmt, ...) {
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

/* the compile thread limit (mfrp_set_compile_threads) */
static unsigned g_rp_thread_limit;

static bool finish_init_locked(void) {
    /* A process that limits its compile threads (WindowServer) keeps the other cores for drawing. */
    mf_device_set_strategy_threads(&g_dev, g_rp_thread_limit ? g_rp_thread_limit - 1 : 3);
    g_scratch = mf_bo_create(&g_dev, SCRATCH_SIZE, "mfcs_scratch");
    if (!g_scratch || !g_scratch->map) {
        logf_("mfcs: scratch BO allocation failed");
        return false;
    }
    return true;
}

int mfcs_set_shader_cache_dir(const char *dir) {
    pthread_mutex_lock(&g_lock);
    const int ok = g_ok && mf_device_set_shader_cache_dir(&g_dev, dir);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

/* The driver log (under g_lock): MFCS_LOG names it; otherwise, if /private/tmp/mfcs_log_on
 * exists, /private/tmp/mfcs_<pid>.log. Processes launched without the caller's environment
 * (XPC services such as the iOS Simulator's SimMetalHost) can be logged only the second way.
 * Tried once per process; failures leave the log off. */
static void open_log_locked(void) {
    static bool tried;
    if (g_log || tried) return;
    tried = true;
    const char *path = getenv("MFCS_LOG");
    if (path) {
        g_log = fopen(path, "a");
        return;
    }
    if (access("/private/tmp/mfcs_log_on", F_OK) != 0) return;
    char name[64];
    snprintf(name, sizeof(name), "/private/tmp/mfcs_%d.log", (int)getpid());
    g_log = fopen(name, "a");
    if (!g_log) return;
    /* Such a process's stderr goes nowhere, and that is where Mesa reports what it cannot
     * compile just before it aborts ("Unknown NIR ALU inst: ..."): send it to the log too, and
     * keep the log line-buffered so an abort does not drop the lines before it. */
    setvbuf(g_log, NULL, _IOLBF, 0);
    fflush(stderr);
    dup2(fileno(g_log), STDERR_FILENO);
}

int mfcs_init(uint32_t conn) {
    pthread_mutex_lock(&g_lock);
    if (!g_inited) {
        g_inited = true;
        open_log_locked();
        g_kio_used = &g_kio;
        g_ok = mf_iokit_attach(&g_kio, conn, g_log) && mf_device_init(&g_dev, &mf_iokit_ops, &g_kio) &&
               finish_init_locked();
        logf_("mfcs: init conn 0x%x -> %s", conn, g_ok ? "ready" : "failed");
        if (g_ok) logf_("mfcs: disk cache %s", mf_device_use_user_cache(&g_dev) ? "chosen" : "unavailable");
    }
    int ok = g_ok;
    pthread_mutex_unlock(&g_lock);
    return ok;
}

static void shadow_cache_clear_locked(void);

int mfcs_init_backend(const struct mf_backend_ops *ops, void *backend) {
    pthread_mutex_lock(&g_lock);
    rp_drain_locked();
    shadow_cache_clear_locked();
    g_inited = true;
    open_log_locked();
    g_kio_used = ops == &mf_iokit_ops ? (struct mf_iokit *)backend : NULL;
    g_ok = mf_device_init(&g_dev, ops, backend) && finish_init_locked();
    int ok = g_ok;
    pthread_mutex_unlock(&g_lock);
    return ok;
}
