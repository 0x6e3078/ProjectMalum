/* Render pass types, and the pools of jobs and buffers they reuse.
 * Part of mfcs.c, which is compiled as a whole. */
/* ---- passes ---------------------------------------------------------------- */

struct rp_chunk {
    struct rp_chunk *next;
    uint32_t used, cap;
    struct mf_bo bo[];
};

struct mfrp_pass {
    struct mfrp_output output;
    struct mfrp_ticket *ticket;
    struct mf_submit_cl submitted;
    uint64_t receipt;
    /* the last queued shadow copy (rp_ordered) not yet followed by one of the
     * pass's own jobs, which would complete after it */
    uint64_t copy_receipt;
    bool post_sync;
    uint64_t fold;      /* the compositor's job it was folded into */
    bool writes_memory; /* a draw's shader stores */
    bool compute;       /* a queued dispatch (csasync): only 'wraps', 'arena', 'shadow' and the receipt */
    bool reads_target;  /* a draw binds the target's memory */
    struct mf_job job;
    struct mf_job_pool *pool;
    struct mf_bo *arena[64]; /* upload BOs: parameter blocks, setBytes data */
    uint32_t narena, arena_used;
    struct rp_chunk *wraps; /* struct mf_bo wrappers of client BOs (the job points at them) */
    uint32_t width, height;
    bool has_depth, has_stencil;
    struct mf_bo *zero_bo; /* zeroed memory for declared-but-unbound buffers */
    uint32_t zero_off;
    /* Steady-state MFCS_PARAM_UBO cache (invalidated on rp_split and mfrp_pass_resume) */
    bool param_ubo_dirty;
    struct mf_bo *last_param_ubo_bo;
    uint32_t last_param_ubo_off;
    uint32_t last_param_bytes;
    uint32_t last_param_base_vertex;
    uint32_t last_param_stencil_bit;
    uint32_t last_param_mip_used;
    uint64_t last_param_vs_tex_gen;
    uint64_t last_param_fs_tex_gen;
    /* Per-stage setBytes arena upload cache (invalidated on rp_split and mfrp_pass_resume) */
    struct {
        struct mf_bo *bo;
        uint32_t off;
        uint64_t gen;
        const void *bytes;
        uint32_t len;
    } setbytes_cache[2][MFCS_MAX_BUFFERS];
    /* textures the TMU samples: UIF copies made by the TFU right before the job runs */
    struct rp_shadow {
        uint32_t handle, offset, pitch, width, height, mtl;
        struct mf_surface src, dst;
        /* a mipmapped texture: its raster levels (src) go into the mip chain 'mt' (dst level 0) */
        uint32_t levels;
        uint32_t level_offset[MFCS_MAX_LEVELS], level_pitch[MFCS_MAX_LEVELS];
        struct mf_miptree mt;
        struct shadow_cache_ent *cache_ent;
        bool needs_copy;
        uint64_t gen;     /* the contents it was made from, 0: unknown */
        uint32_t surface; /* its IOSurface, 0: none */
    } shadow[RP_MAX_SHADOWS];
    uint32_t nshadow;
    /* passmerge: how often the pass was resumed, and the shadows made before the last time. The
     * texture may have been written since, so those only serve the same contents. */
    uint16_t part;
    uint32_t old_shadows;
    uint32_t nshadow_copied; /* shadows the TFU has filled (before an earlier job) */
    bool failed;
    /* A pass whose draws do not fit one V3D job (MF_MAX_JOB_BOS buffers, control
    * list space) runs as several jobs in order: each one after the first loads
    * the previous job's attachments. Transient aspects need scratch only on split. */
    struct mf_rt_target rts[MFRP_MAX_RTS];
    uint32_t nrt;
    uint32_t samples; /* 1, or 4: 4x tile buffer (mf_job.msaa), attachments in V3D's sample layout */
    uint32_t layers;  /* layered pass: 1, or renderTargetArrayLength */
    struct mf_surface resolve_surf[MFRP_MAX_RTS]; /* resolve textures (bo NULL: none) */
    bool zs_on;
    enum mf_format zs_fmt;
    float zs_clear_depth;
    uint8_t zs_clear_stencil;
    struct mf_zs_target zs[2]; /* depth and stencil, independently loaded and stored */
    struct mf_bo *zs_scratch[2];
    uint32_t njobs, draws_done;
    uint32_t barriers; /* jobs ended by mfrp_pass_barrier */
    void (*prepare_split)(void *);
    void *prepare_ctx;
    /* These refer to pass-owned arena uploads or client BO wrappers, never
    * caller setBytes pointers. The mirrors themselves are resolved at submit. */
    struct rp_qc_bounds {
        const struct mf_bo *vertex, *matrix, *index;
        uint32_t voff, moff, ioff, n, index_bytes, vertex_bytes;
        struct mf_rect clip;
        bool strip;
    } qc[16];
    uint64_t gpu_us;
    /* mfrp_pass_count. The GPU adds to 32-bit counters. Every job has its own, so that a pass can
     * run as several jobs; they are added up here, per entry, when a job is done. */
    uint32_t count_entry, count_emitted; /* wanted, and in the job's list: entry + 1, 0 for none */
    struct rp_count {
        uint32_t entry, offset;
        struct mf_bo *bo;
    } *counters; /* the current job's */
    uint32_t ncounters, cap_counters;
    struct mf_bo *count_bo; /* upload memory the next counters come from */
    uint32_t count_offset, count_used;
    uint64_t *counts, *counts_out;
    uint32_t cap_counts, ncounts_out;
};

/* job pools (control lists, tile state) reused across passes */
#define RP_MAX_POOLS 4
/* Pools are held from mfrp_pass_begin until the pass retires, so passes
 * still being encoded hold one too. A render server encodes on several
 * threads at once; with only RP_MAX_POOLS slots its open passes used up
 * every pool and new passes were refused and dropped (missing or stale
 * content in the iOS Simulator). The in-flight queue keeps its own limit. */
#define RP_POOL_SLOTS 24
/* Keep one pool available for building the next pass. Submitted passes
 * retain their job, tile memory, uploads, pinned images and BO wrappers.
 * WindowServer lets more of them wait (mfrp_set_depth): a frame of the desktop has about eight. */
#define RP_MAX_QUEUED 9
static struct mfrp_pass *in_flight[RP_MAX_QUEUED];
static unsigned g_rp_depth = RP_MAX_POOLS - 1;
void mfrp_set_depth(unsigned n) {
    __atomic_store_n(&g_rp_depth, n < 1 ? 1 : n > RP_MAX_QUEUED ? RP_MAX_QUEUED : n, __ATOMIC_RELAXED);
}
static _Atomic unsigned in_flight_count;
static void rp_retire_locked(void);
/* Passes folded into a job of the compositor (mfrp_set_fold), oldest first. They leave enough
 * pools for the passes in flight and the ones being encoded. */
#define RP_MAX_HELD 10
static struct mfrp_pass *held[RP_MAX_HELD];
static _Atomic unsigned held_count;
static struct mfrp_fold_ops g_fold;
static void rp_finish_held_locked(unsigned n);
/* passmerge: finished passes that are kept back (mfrp_pass_resume), oldest first. None depends on
 * another one, so they can be submitted in any order. */
#define RP_MAX_KEPT 8
static struct mfrp_pass *kept[RP_MAX_KEPT];
static _Atomic unsigned kept_count;
static int g_rp_merge;
static struct mfrp_merge_stats g_merge;
static struct mf_job_pool *g_rp_pools[RP_POOL_SLOTS];
static bool g_rp_pool_busy[RP_POOL_SLOTS];

/* A capacity break stores the current attachment and reloads it. Keep
 * layered, MSAA, depth/stencil and multiple-target apps on the large
 * lists to minimize intermediate stores. */
static bool rp_compact(const struct mfrp_pass_desc *d, uint32_t nrt) {
    const char *prog = getprogname();
    if (prog && !strcmp(prog, "WindowServer")) return true;
    const char *test = getenv("MFRP_COMPACT_TEST");
    if (test && !strcmp(test, "0")) return false;
    return nrt == 1 && d->samples <= 1 && d->layers <= 1 && !d->depth.pixel_format &&
           !d->stencil.pixel_format;
}

static struct mf_job_pool *rp_pool_get(bool compact) {
    /* Reuse a matching idle pool first. Keep the slot limit across
    * both classes. Only resize an idle slot when all slots exist. */
    unsigned empty = RP_POOL_SLOTS, idle = RP_POOL_SLOTS, pick = RP_POOL_SLOTS;
    for (unsigned i = 0; i < RP_POOL_SLOTS; i++) {
        if (g_rp_pool_busy[i]) continue;
        if (!g_rp_pools[i]) {
            if (empty == RP_POOL_SLOTS) empty = i;
        } else if ((g_rp_pools[i]->bcl_size == 0) == compact) {
            pick = i;
            break;
        } else {
            idle = i;
        }
    }
    if (pick == RP_POOL_SLOTS) {
        pick = empty != RP_POOL_SLOTS ? empty : idle;
        if (pick == RP_POOL_SLOTS) return NULL;
        if (g_rp_pools[pick]) {
            mf_job_pool_finish(&g_dev, g_rp_pools[pick]);
        } else {
            g_rp_pools[pick] = calloc(1, sizeof(struct mf_job_pool));
            if (!g_rp_pools[pick]) return NULL;
        }
        if (!compact) {
            g_rp_pools[pick]->bcl_size = 1u << 20;
            g_rp_pools[pick]->indirect_size = 8u << 20;
        }
    }
    g_rp_pool_busy[pick] = true;
    return g_rp_pools[pick];
}

static void rp_pool_put(struct mf_job_pool *pool) {
    for (unsigned i = 0; i < RP_POOL_SLOTS; i++)
        if (g_rp_pools[i] == pool) g_rp_pool_busy[i] = false;
}

/* Reusable BO pool for mfrp transient buffers (mfrp_tex shadows, mfrp_upload arenas, mfrp_zs)
 * to eliminate per-pass kernel BO alloc / zero-fill / dc civac / V3D MMU map+unmap churn.
 * Always called with g_lock held. */
#define RP_BO_POOL_MAX 48u
#define RP_BO_POOL_MAX_BYTES (64u * 1024u * 1024u)
static struct mf_bo *g_rp_bo_pool[RP_BO_POOL_MAX];
static uint32_t g_rp_bo_pool_n = 0;
static uint64_t g_rp_bo_pool_bytes = 0;
static bool rp_reclaim_locked(void);

static struct mf_bo *rp_bo_take_locked(uint32_t size, bool need_map, const char *tag) {
    uint32_t best = RP_BO_POOL_MAX;
    uint32_t best_sz = ~0u;
    for (uint32_t i = 0; i < g_rp_bo_pool_n; i++) {
        struct mf_bo *b = g_rp_bo_pool[i];
        if (!b || b->size < size) continue;
        /* Segregate CPU-mapped (mfrp_upload) and unmapped GPU-only (mfrp_tex/mfrp_zs)
       * BOs so an unmapped BO is never handed to a CPU caller and a mapped BO does
       * not defeat D4 cache-sync skipping on GPU-only paths. */
        if ((b->map != NULL) != need_map) continue;
        /* Accept exact match or up to 2x requested size to avoid memory bloat */
        if (b->size > size * 2u && b->size > 256u * 1024u) continue;
        if (b->size < best_sz) {
            best_sz = b->size;
            best = i;
            if (b->size == size) break;
        }
    }
    if (best < g_rp_bo_pool_n) {
        struct mf_bo *b = g_rp_bo_pool[best];
        g_rp_bo_pool_bytes -= b->size;
        for (uint32_t i = best + 1u; i < g_rp_bo_pool_n; i++)
            g_rp_bo_pool[i - 1u] = g_rp_bo_pool[i];
        g_rp_bo_pool[--g_rp_bo_pool_n] = NULL;
        return b;
    }
    struct mf_bo *bo = mf_bo_create_ex(&g_dev, size, tag, need_map);
    if (!bo && rp_reclaim_locked()) bo = mf_bo_create_ex(&g_dev, size, tag, need_map);
    return bo;
}

static void rp_bo_give_locked(struct mf_bo *bo) {
    if (!bo) return;
    if (bo->size > RP_BO_POOL_MAX_BYTES / 2u) {
        mf_bo_destroy(&g_dev, bo);
        return;
    }
    while (g_rp_bo_pool_n >= RP_BO_POOL_MAX ||
           (g_rp_bo_pool_n > 0 && g_rp_bo_pool_bytes + bo->size > RP_BO_POOL_MAX_BYTES)) {
        struct mf_bo *ev = g_rp_bo_pool[0];
        g_rp_bo_pool_bytes -= ev->size;
        for (uint32_t i = 1u; i < g_rp_bo_pool_n; i++)
            g_rp_bo_pool[i - 1u] = g_rp_bo_pool[i];
        g_rp_bo_pool[--g_rp_bo_pool_n] = NULL;
        mf_bo_destroy(&g_dev, ev);
    }
    g_rp_bo_pool[g_rp_bo_pool_n++] = bo;
    g_rp_bo_pool_bytes += bo->size;
}
