/* The order of merged compositor jobs, without a GPU: tests/pi/merge_sequence.h frames run on a
 * recording back end. Every draw is found again in the command lists by the clip window that applies
 * to it (a draw with the same one as the draw before doesn't set it again), and two that touch the same
 * memory (one of them writing) must be there in the order they were asked for. */
#include "../pi/merge_sequence.h"

#include "mfv3d_offline.h"
#define __gen_user_data void
#define __gen_address_type uint32_t
#define __gen_address_offset(reloc) (*(reloc))
#define __gen_emit_reloc(cl, reloc)
#define __gen_unpack_address(cl, s, e) (__gen_unpack_uint(cl, s, e) << (31 - (e - s)))
#define V3D_VERSION 71
#include "broadcom/cle/v3dx_pack.h"

int mfws_init_backend(const struct mf_backend_ops *ops, void *backend, const char *log_path,
                      const char *cache_dir);
extern int mfws_force_bin_window;

static struct mf_offline g_off;
static struct mf_device g_dev;
static struct ms_scene g_scene;
static unsigned g_ran[MS_MAX_OPS], g_nran, g_jobs, g_bad;
static bool g_done[MS_MAX_OPS];

#define FAIL(...)                                                                                            \
    do {                                                                                                     \
        if (g_bad++ < 20) {                                                                                  \
            printf("FAIL: " __VA_ARGS__);                                                                    \
            printf("\n");                                                                                    \
        }                                                                                                    \
    } while (0)

/* A model of what the jobs do to the display's picture and to its scanout copy: every pixel holds a number that
 * each draw on it changes, and the render lists say which supertiles a job loads and stores. */
#define W 1920
#define H 1080
static uint32_t g_main[2][W * H], g_twin[2][W * H];
static int g_mode;
/* tilesnap: the memory a repeated part of the picture's job is stored in, by address, and what each copy
 * of the picture's corners read */
#define SNAP_WORDS (4u << 20)
static uint32_t g_repeat[W * H], g_snap[SNAP_WORDS], g_snap_pitch;
static bool g_snap_valid[SNAP_WORDS];
static uint32_t g_read[2][MS_MAX_OPS], g_read_snap[MS_MAX_OPS];
static unsigned g_repeats, g_from_snap, g_early;
static bool g_unstored[W * H]; /* drawn on by the job at hand */
static int g_nunstored;
static struct {
    unsigned jobs;              /* on the picture */
    uint64_t load, store, twin; /* pixels */
} g_traffic[2];

static const struct mf_bo *bo_at(uint32_t va) {
    for (uint32_t i = 0; i < g_off.bo_count; i++)
        if (g_off.bos[i] && va >= g_off.bos[i]->offset && va - g_off.bos[i]->offset < g_off.bos[i]->size)
            return g_off.bos[i];
    return NULL;
}

static bool touches(const struct ms_op *op, int surface) {
    return op->dst == surface || op->reads[0] == surface || op->reads[1] == surface;
}

static bool empty(const struct ms_op *op) {
    return op->in.x0 >= op->in.x1 || op->in.y0 >= op->in.y1;
}

static bool conflict(const struct ms_op *a, const struct ms_op *b) {
    /* a corner copy may read the picture early or elsewhere: its pixels are compared instead */
    if ((a->nfrom && b->dst == MS_MAIN) || (b->nfrom && a->dst == MS_MAIN)) return false;
    /* and any copy may run before a draw on the picture that covers no pixel */
    if (a->dst == MS_MAIN && empty(a) && !touches(a, b->dst)) return false;
    if (b->dst == MS_MAIN && empty(b) && !touches(b, a->dst)) return false;
    return a->dst >= 0 && b->dst >= 0 && (touches(b, a->dst) || touches(a, b->dst));
}

/* the memory the job stores repeated tiles in or reads them from */
static const struct mf_bo *snap_bo(const struct mf_submit_cl *s) {
    for (uint32_t i = 0; i < g_off.bo_count; i++)
        for (uint32_t k = 0; g_off.bos[i] && k < s->bo_handle_count; k++)
            if (g_off.bos[i]->handle == s->bo_handles[k] && !strcmp(g_off.bos[i]->name, "mfws_snap"))
                return g_off.bos[i];
    return NULL;
}

static void read_corners(unsigned tag, bool snap) {
    const struct ms_op *op = &g_scene.op[tag];
    uint32_t hash = 1;
    bool whole = true;
    for (int i = 0; i < op->nfrom; i++)
        for (int y = op->from[i].y0; y < op->from[i].y1; y++)
            for (int x = op->from[i].x0; x < op->from[i].x1; x++) {
                const uint32_t at = (uint32_t)y * (g_snap_pitch / 8) + (uint32_t)x;
                whole &= !snap || (at < SNAP_WORDS && g_snap_valid[at]);
                hash = (hash ^ (!snap ? g_main[g_mode][y * W + x] : whole ? g_snap[at] : 0)) * 0x01000193u;
            }
    if (snap) {
        g_read_snap[tag] = hash;
        g_from_snap += whole;
        return;
    }
    g_read[g_mode][tag] = g_read_snap[tag] = hash;
    for (unsigned i = 0; i < tag; i++)
        if (g_scene.op[i].dst == MS_MAIN && !g_done[i]) {
            g_early++;
            break;
        }
}

static void paint(uint32_t *v, unsigned tag) {
    *v = (*v ^ (tag + 1)) * 0x9e3779b1u + 0x7f4a7c15u;
}

static void ran(unsigned tag) {
    const struct ms_op *op = &g_scene.op[tag];
    g_done[tag] = true;
    for (int y = op->in.y0; op->dst == MS_MAIN && y < op->in.y1; y++)
        for (int x = op->in.x0; x < op->in.x1; x++) {
            paint(&g_main[g_mode][y * W + x], tag);
            g_nunstored += !g_unstored[y * W + x];
            g_unstored[y * W + x] = true;
        }
    g_ran[g_nran++] = tag;
}

/* a clear is in the render list, by the colour's first 32 bits as the tile buffer holds them */
static void find_clear(const struct mf_submit_cl *s) {
    const struct mf_bo *bo = bo_at(s->rcl_start);
    const uint8_t *p = bo ? (const uint8_t *)bo->map + (s->rcl_start - bo->offset) : NULL;
    const uint32_t n = s->rcl_end - s->rcl_start;
    for (unsigned tag = 0; p && tag < g_scene.nop; tag++) {
        const struct ms_op *op = &g_scene.op[tag];
        if (!op->clear || op->dst < 0 || g_done[tag]) continue;
        uint8_t want[4];
        for (int c = 0; c < 4; c++)
            want[c] = (uint8_t)(op->colour[c] * 255.0f + 0.5f);
        if (memmem(p, n, want, sizeof(want))) ran(tag);
    }
}

/* nothing sees a clear when the next thing drawn to its target is another clear */
static bool unseen(unsigned tag) {
    const struct ms_op *op = &g_scene.op[tag];
    if (!op->clear) return false;
    for (unsigned i = tag + 1; i < g_scene.nop; i++)
        if (g_scene.op[i].dst >= 0 && touches(&g_scene.op[i], op->dst)) return g_scene.op[i].clear;
    return false;
}

/* the length of a render list packet, 0: not one of these */
static uint32_t packet_length(uint8_t op) {
#define P(n)                                                                                                 \
    case V3D71_##n##_opcode:                                                                                 \
        return V3D71_##n##_length
    switch (op) {
        P(TILE_RENDERING_MODE_CFG_COMMON);
        P(MULTICORE_RENDERING_TILE_LIST_SET_BASE);
        P(MULTICORE_RENDERING_SUPERTILE_CFG);
        P(TILE_LIST_INITIAL_BLOCK_SIZE);
        P(START_ADDRESS_OF_GENERIC_TILE_LIST);
        P(SUPERTILE_COORDINATES);
        P(TILE_COORDINATES);
        P(TILE_COORDINATES_IMPLICIT);
        P(LOAD_TILE_BUFFER_GENERAL);
        P(STORE_TILE_BUFFER_GENERAL);
        P(CLEAR_RENDER_TARGETS);
        P(END_OF_LOADS);
        P(END_OF_TILE_MARKER);
        P(END_OF_RENDERING);
        P(FLUSH_VCD_CACHE);
        P(PRIM_LIST_FORMAT);
        P(SET_INSTANCEID);
        P(BRANCH_TO_IMPLICIT_TILE_LIST);
        P(RETURN_FROM_SUB_LIST);
    }
#undef P
    return 0;
}

/* the same for a binning list */
static uint32_t bin_packet_length(uint8_t op) {
#define P(n)                                                                                                 \
    case V3D71_##n##_opcode:                                                                                 \
        return V3D71_##n##_length
    switch (op) {
        P(START_TILE_BINNING);
        P(TILE_BINNING_MODE_CFG);
        P(NUMBER_OF_LAYERS);
        P(FLUSH);
        P(FLUSH_VCD_CACHE);
        P(VCM_CACHE_SIZE);
        P(OCCLUSION_QUERY_COUNTER);
        P(CLIP_WINDOW);
        P(VIEWPORT_OFFSET);
        P(CLIPPER_XY_SCALING);
        P(CLIPPER_Z_SCALE_AND_OFFSET);
        P(CLIPPER_Z_MIN_MAX_CLIPPING_PLANES);
        P(CFG_BITS);
        P(SAMPLE_STATE);
        P(POINT_SIZE);
        P(LINE_WIDTH);
        P(DEPTH_OFFSET);
        P(DEPTH_BOUNDS_TEST_LIMITS);
        P(STENCIL_CFG);
        P(BLEND_ENABLES);
        P(BLEND_CFG);
        P(BLEND_CONSTANT_COLOR);
        P(COLOR_WRITE_MASKS);
        P(FLAT_SHADE_FLAGS);
        P(NON_PERSPECTIVE_FLAGS);
        P(CENTROID_FLAGS);
        P(ZERO_ALL_FLAT_SHADE_FLAGS);
        P(ZERO_ALL_NON_PERSPECTIVE_FLAGS);
        P(ZERO_ALL_CENTROID_FLAGS);
        P(GL_SHADER_STATE);
        P(GL_SHADER_STATE_INCLUDING_GS);
        P(BASE_VERTEX_BASE_INSTANCE);
        P(INDEX_BUFFER_SETUP);
        P(VERTEX_ARRAY_PRIMS);
        P(VERTEX_ARRAY_INSTANCED_PRIMS);
        P(INDEXED_PRIM_LIST);
        P(INDEXED_INSTANCED_PRIM_LIST);
    }
#undef P
    return 0;
}

static bool is_draw(uint8_t op) {
    return op == V3D71_VERTEX_ARRAY_PRIMS_opcode || op == V3D71_VERTEX_ARRAY_INSTANCED_PRIMS_opcode ||
           op == V3D71_INDEXED_PRIM_LIST_opcode || op == V3D71_INDEXED_INSTANCED_PRIM_LIST_opcode;
}

static uint32_t word(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* does the job store its tiles at this address? */
static bool stores_at(const struct mf_submit_cl *s, uint32_t address) {
    const struct mf_bo *bo = bo_at(s->rcl_start);
    const uint8_t *p = bo ? (const uint8_t *)bo->map + (s->rcl_start - bo->offset) : NULL;
    for (uint32_t i = 0, len; p && i < s->rcl_end - s->rcl_start; i += len) {
        if (!(len = packet_length(p[i]))) return false;
        if (p[i] != V3D71_START_ADDRESS_OF_GENERIC_TILE_LIST_opcode) continue;
        const struct mf_bo *g = bo_at(word(p + i + 1));
        const uint8_t *q = (const uint8_t *)g->map + (word(p + i + 1) - g->offset);
        for (uint32_t k = 0, l; (l = packet_length(q[k])) && q[k] != V3D71_RETURN_FROM_SUB_LIST_opcode;
             k += l)
            if (q[k] == V3D71_STORE_TILE_BUFFER_GENERAL_opcode && word(q + k + l - 4) == address) return true;
    }
    return false;
}

/* after its draws: the supertiles a job loads and stores */
static void render(const struct mf_submit_cl *s, const struct mf_bo *snap) {
    const struct mf_bo *bo = bo_at(s->rcl_start);
    const uint8_t *p = bo ? (const uint8_t *)bo->map + (s->rcl_start - bo->offset) : NULL;
    const uint32_t n = s->rcl_end - s->rcl_start;
    const uint32_t picture = (uint32_t)g_scene.bo[MS_MAIN]->offset,
                   twin = (uint32_t)g_scene.bo[MS_TWIN]->offset;
    bool load = false, store = false, copy = false, any = false, repeat = false;
    uint32_t sw = 0, sh = 0, tile_w = 0, tile_h = 0;
    for (uint32_t i = 0, len; p && i < n; i += len) {
        if (!(len = packet_length(p[i]))) {
            FAIL("render list: opcode %u", p[i]);
            return;
        }
        if (p[i] == V3D71_TILE_RENDERING_MODE_CFG_COMMON_opcode && (p[i + 1] & 7) == 0) {
            struct V3D71_TILE_RENDERING_MODE_CFG_COMMON c;
            V3D71_TILE_RENDERING_MODE_CFG_COMMON_unpack(p + i, &c);
            tile_w = 8u << c.log2_tile_width, tile_h = 8u << c.log2_tile_height;
        } else if (p[i] == V3D71_MULTICORE_RENDERING_SUPERTILE_CFG_opcode) {
            struct V3D71_MULTICORE_RENDERING_SUPERTILE_CFG c;
            V3D71_MULTICORE_RENDERING_SUPERTILE_CFG_unpack(p + i, &c);
            sw = c.supertile_width_in_tiles * tile_w, sh = c.supertile_height_in_tiles * tile_h;
        } else if (p[i] == V3D71_START_ADDRESS_OF_GENERIC_TILE_LIST_opcode) {
            const struct mf_bo *g = bo_at(word(p + i + 1));
            const uint8_t *q = (const uint8_t *)g->map + (word(p + i + 1) - g->offset);
            load = store = copy = repeat = false;
            for (uint32_t k = 0, l; q[k] != V3D71_RETURN_FROM_SUB_LIST_opcode; k += l) {
                if (!(l = packet_length(q[k]))) {
                    FAIL("tile list: opcode %u", q[k]);
                    return;
                }
                /* the address is the last field of both */
                const uint32_t at = l > 4 ? word(q + k + l - 4) : 0;
                load |= q[k] == V3D71_LOAD_TILE_BUFFER_GENERAL_opcode && at == picture;
                store |= q[k] == V3D71_STORE_TILE_BUFFER_GENERAL_opcode && at == picture;
                copy |= q[k] == V3D71_STORE_TILE_BUFFER_GENERAL_opcode && at == twin;
                if (snap && q[k] == V3D71_STORE_TILE_BUFFER_GENERAL_opcode && at == (uint32_t)snap->offset) {
                    struct V3D71_STORE_TILE_BUFFER_GENERAL t;
                    V3D71_STORE_TILE_BUFFER_GENERAL_unpack(q + k, &t);
                    repeat = true;
                    g_snap_pitch = t.height_in_ub_or_stride;
                }
            }
            any |= load || store;
        } else if (p[i] == V3D71_SUPERTILE_COORDINATES_opcode) {
            const uint32_t x0 = p[i + 1] * sw, y0 = p[i + 2] * sh;
            const uint32_t x1 = x0 + sw < W ? x0 + sw : W, y1 = y0 + sh < H ? y0 + sh : H;
            if (snap && !repeat) FAIL("a repeated job without a store");
            for (uint32_t y = y0; repeat && y < y1; y++)
                for (uint32_t x = x0; x < x1; x++) {
                    const uint32_t at = y * (g_snap_pitch / 8) + x;
                    if ((uint64_t)at * 8 + 8 > snap->size || at >= SNAP_WORDS || g_snap_valid[at] || !load) {
                        FAIL("pixel %u, %u repeated to a bad place", x, y);
                        return;
                    }
                    g_snap[at] = g_repeat[y * W + x];
                    g_snap_valid[at] = true;
                }
            if (!(load || store || copy)) continue;
            const uint64_t px = (uint64_t)(x1 - x0) * (y1 - y0);
            g_traffic[g_mode].load += load * px;
            g_traffic[g_mode].store += store * px;
            g_traffic[g_mode].twin += copy * px;
            for (uint32_t y = y0; store && g_nunstored && y < y1; y++)
                for (uint32_t x = x0; x < x1; x++) {
                    g_nunstored -= g_unstored[y * W + x];
                    g_unstored[y * W + x] = false;
                }
            for (uint32_t y = y0; copy && y < y1; y++)
                memcpy(&g_twin[g_mode][y * W + x0], &g_main[g_mode][y * W + x0], (x1 - x0) * 4);
        }
    }
    if (snap && (any != load || store || copy)) FAIL("a repeated job stores the picture");
    g_traffic[g_mode].jobs += any && !snap;
    if (g_nunstored) {
        FAIL("a job does not store %d pixels it draws on", g_nunstored);
        memset(g_unstored, 0, sizeof(g_unstored));
        g_nunstored = 0;
    }
}

static bool submit_cl(void *ctx, const struct mf_submit_cl *s) {
    g_jobs++;
    const struct mf_bo *snap = snap_bo(s);
    bool seen[MS_MAX_OPS] = {false};
    const bool repeats = snap && stores_at(s, (uint32_t)snap->offset);
    if (repeats) {
        g_repeats++;
        memcpy(g_repeat, g_main[g_mode], sizeof(g_repeat));
        memset(g_snap_valid, 0, sizeof(g_snap_valid));
    } else {
        find_clear(s);
    }
    const struct mf_bo *bo = bo_at(s->bcl_start);
    const uint8_t *p = bo ? (const uint8_t *)bo->map + (s->bcl_start - bo->offset) : NULL;
    const uint32_t n = s->bcl_end - s->bcl_start;
    uint16_t c[4] = {0}; /* the clip window: left, bottom, width, height */
    for (uint32_t i = 0, len; p && i < n; i += len) {
        if (!(len = bin_packet_length(p[i]))) {
            FAIL("binning list: opcode %u", p[i]);
            break;
        }
        if (p[i] == V3D71_CLIP_WINDOW_opcode) memcpy(c, p + i + 1, sizeof(c));
        if (!is_draw(p[i])) continue;
        for (unsigned tag = 0; tag < g_scene.nop; tag++) {
            const struct ms_op *op = &g_scene.op[tag];
            if (op->dst < 0 || op->clear || g_done[tag] || seen[tag] || op->x0 != c[0] || op->y0 != c[1] ||
                op->x1 - op->x0 != c[2] || op->y1 - op->y0 != c[3])
                continue;
            if (repeats) {
                seen[tag] = true;
                for (int y = op->in.y0; op->dst == MS_MAIN && y < op->in.y1; y++)
                    for (int x = op->in.x0; x < op->in.x1; x++)
                        paint(&g_repeat[y * W + x], tag);
                break;
            }
            /* a job may read the snapshot in one draw and the picture in another: one of them has to be right */
            if (op->nfrom) read_corners(tag, false);
            if (op->nfrom && snap) read_corners(tag, true);
            ran(tag);
            break;
        }
    }
    render(s, repeats ? snap : NULL);
    g_off.cl_count = 0;
    return mf_offline_ops.submit_cl(ctx, s);
}

/* everything asked for so far that writes (or, with 'write', uses) the surface must have run */
static void settled(int surface, bool write, const char *what) {
    for (unsigned i = 0; i < g_scene.nop && i < g_scene.before; i++) {
        const struct ms_op *op = &g_scene.op[i];
        if (op->dst >= 0 && !g_done[i] && !unseen(i) &&
            (op->dst == surface || (write && touches(op, surface))))
            FAIL("%s of surface %d before draw %u of %u ran", what, surface, i, g_scene.nop);
    }
}

static bool submit_tfu(void *ctx, const struct mf_submit_tfu *t) {
    for (int i = 0; i < MS_TARGETS; i++)
        if (t->iia >= g_scene.bo[i]->offset && t->iia - g_scene.bo[i]->offset < g_scene.bo[i]->size)
            settled(i, false, "copy");
    g_off.tfu_count = 0;
    return mf_offline_ops.submit_tfu(ctx, t);
}

static void wrote(struct ms_scene *sc, int surface) {
    settled(surface, true, "kernel write");
    /* the numbers gpu_cost's version takes, so that a seed is the same frame there */
    for (uint32_t i = 0; i < sc->bo[surface]->size / 4; i += 1 + ms_rnd(sc, 7))
        (void)ms_rnd(sc, 1u << 24);
}

static bool submit_pass(struct ms_scene *sc, const struct mf_submit_cl *s) {
    return sc->dev->ops->submit_cl(sc->dev->backend, s);
}

/* pixels of the scanout copy that are not the picture's */
static uint32_t stale(int mode) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < W * H; i++)
        n += g_twin[mode][i] != g_main[mode][i];
    return n;
}

static void sync_bo(struct ms_scene *sc, struct mf_bo *bo) {
    (void)sc;
    (void)bo;
}

int main(void) {
    static struct mf_backend_ops ops;
    ops = mf_offline_ops;
    ops.submit_cl = submit_cl;
    ops.submit_tfu = submit_tfu;
    mf_offline_init(&g_off);
    if (!mf_device_init(&g_dev, &ops, &g_off) || !mfws_init_backend(&ops, &g_off, NULL, NULL) ||
        !ms_init(&g_scene, &g_dev, 0)) {
        printf("FAIL setup\n");
        return 1;
    }
    g_scene.wrote = wrote;
    g_scene.sync = sync_bo;
    g_scene.submit = submit_pass;
    for (uint32_t i = 0; i < W * H; i++)
        g_main[0][i] = g_main[1][i] = i, g_twin[0][i] = g_twin[1][i] = ~i;
    mfws_force_bin_window = 0; /* the clip windows stay where the draws put them */
    unsigned jobs[2] = {0}, folded = 0, unfolded = 0, onepass[2] = {0}, draws = 0, declined = 0;
    const uint32_t sid = g_scene.sid;
    for (uint32_t seed = 1; seed <= 400; seed++) {
        unsigned nop[2];
        for (int k = 0; k < 2; k++) {
            /* everything merged, and in every fourth frame one of the ways alone */
            const int merge = !k ? MS_SEPARATE : seed % 4 ? MS_ALL : MS_AIRFOLD + (int)(seed / 4 % 5);
            memset(g_done, 0, sizeof(g_done));
            g_nran = g_jobs = 0;
            g_mode = k;
            g_scene.sid = sid + (uint32_t)k;
            const unsigned before = g_bad;
            ms_run(&g_scene, seed * 7919u, merge);
            jobs[k] += g_jobs;
            nop[k] = g_scene.nop;
            onepass[k] += g_scene.onepass;
            if (merge == MS_ALL) folded += g_scene.folded, unfolded += g_scene.unfolded;
            declined += g_scene.declined;
            draws += g_nran;
            if (g_scene.failed) FAIL("seed %u merge %d: %u passes failed", seed, merge, g_scene.failed);
            for (unsigned i = 0; i < g_scene.nop; i++)
                if (g_scene.op[i].dst >= 0 && !g_done[i] && !unseen(i))
                    FAIL("seed %u merge %d: draw %u on surface %d never ran", seed, merge, i,
                         g_scene.op[i].dst);
            for (unsigned a = 0; a < g_nran; a++)
                for (unsigned b = a + 1; b < g_nran; b++)
                    if (g_ran[a] > g_ran[b] && conflict(&g_scene.op[g_ran[a]], &g_scene.op[g_ran[b]]))
                        FAIL("seed %u merge %d: draw %u (surface %d) ran before draw %u (surface %d)", seed,
                             merge, g_ran[a], g_scene.op[g_ran[a]].dst, g_ran[b], g_scene.op[g_ran[b]].dst);
            if (g_scene.whole && stale(k))
                FAIL("seed %u merge %d: %u pixels of the scanout copy are old", seed, merge, stale(k));
            if (g_bad > before) printf("  in seed %u merge %d (%u draws)\n", seed, merge, g_scene.nop);
        }
        for (unsigned i = 0; i < nop[0] && nop[0] == nop[1]; i++)
            if (g_scene.op[i].nfrom && g_scene.op[i].dst >= 0 && g_read[0][i] != g_read[1][i] &&
                g_read[0][i] != g_read_snap[i])
                FAIL("seed %u: draw %u copied other pixels", seed, i);
        if (nop[0] != nop[1]) FAIL("seed %u: %u draws, merged %u", seed, nop[0], nop[1]);
        if (memcmp(g_main[0], g_main[1], sizeof(g_main[0]))) FAIL("seed %u: the picture differs", seed);
        if (memcmp(g_twin[0], g_twin[1], sizeof(g_twin[0]))) FAIL("seed %u: the scanout copy differs", seed);
    }
    printf("tilesnap: %u jobs repeated, %u copies read them, %u ran before the picture's job\n", g_repeats,
           g_from_snap, g_early);
    if (g_repeats < 100 || g_from_snap < g_repeats || g_early < 5) FAIL("tilesnap was not used enough");
    for (int k = 0; k < 2; k++)
        printf("%s: %u jobs, %u of them on the picture; Mpx loaded %.0f, stored %.0f, copied %.0f\n",
               k ? "merged  " : "separate", jobs[k], g_traffic[k].jobs, (double)g_traffic[k].load / 1e6,
               (double)g_traffic[k].store / 1e6, (double)g_traffic[k].twin / 1e6);
    /* the check notices passes that do not report what they drew */
    unsigned caught = 0;
    g_scene.lose_damage = true;
    for (uint32_t seed = 401; seed <= 419; seed += 2) {
        memset(g_done, 0, sizeof(g_done));
        g_nran = 0;
        ms_run(&g_scene, seed * 7919u, MS_ALL);
        caught += stale(1) != 0;
    }
    if (caught < 5) FAIL("lost damage was noticed in %u of 10 frames", caught);
    printf("merge order: %u draws (%u declined), %u jobs separate, %u merged, passes folded %u, not %u, "
           "scanout copies joined %u/%u, lost damage noticed %u/10: %s\n",
           draws, declined, jobs[0], jobs[1], folded, unfolded, onepass[0], onepass[1], caught,
           g_bad ? "FAIL" : "PASS");
    if (!g_bad && (jobs[1] * 4 > jobs[0] * 3 || folded < unfolded || onepass[0] != onepass[1])) {
        printf("FAIL: too little was merged\n");
        return 1;
    }
    return g_bad != 0;
}
