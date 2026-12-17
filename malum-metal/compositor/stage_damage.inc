/* stage_damage.inc - which parts of a scanout surface changed since it was last converted (stagedamage)
 *
 * The displays do not read WindowServer's RGBA16F surfaces: every commit converts the surface into a BGRA
 * buffer that belongs to that surface alone (malum_stage_dual_scanout). The buffer still holds the previous
 * conversion of the same surface, so only what was written to the surface since then has to be converted again.
 *
 * Writes the plug-in can place - draws through mfws and verified render stores - add their rectangles here. Every other write, known by
 * its mark (CPU, unknown pass, compute, blit, clear) or by the IOSurface seed, and every draw handed to a path
 * without marks, breaks the record: the next conversion is a full one. A surface is recorded from its first
 * full conversion on; with no record the conversion is full. Cells are 128x64 pixels, the size of a supertile
 * of the 1080p BGRA target, so the conversion needs no tile loads.
 *
 * Plain C, no Metal types: tests/graphics/test_damage.c builds it on its own. */
#define RV_SD_CW 128
#define RV_SD_CH 64
#define RV_SD_COLS 32   /* 4096 / 128 */
#define RV_SD_ROWS 34   /* 2160 / 64, rounded up */
#define RV_SD_MAX_RECTS 96
typedef struct {
    uint32_t sid, w, h, seed;
    int valid;
    uint64_t use;
    uint32_t row[RV_SD_ROWS];
} RvStageDamage;
static RvStageDamage gRvSd[12];
static uint64_t gRvSdUse;
static os_unfair_lock gRvSdLock = OS_UNFAIR_LOCK_INIT;

static RvStageDamage *rv_sd_find(uint32_t sid) {
    for (unsigned i = 0; sid && i < sizeof(gRvSd) / sizeof(gRvSd[0]); ++i)
        if (gRvSd[i].sid == sid) return &gRvSd[i];
    return NULL;
}
/* surface 'sid' was, or is about to be, written in a way that cannot be placed */
static void rv_sd_break(uint32_t sid) {
    os_unfair_lock_lock(&gRvSdLock);
    RvStageDamage *s = rv_sd_find(sid);
    if (s) s->valid = 0;
    os_unfair_lock_unlock(&gRvSdLock);
}
/* Half-open, already clipped. Valid records fit the grid by construction. */
static void rv_sd_record(RvStageDamage *s, unsigned x0, unsigned y0, unsigned x1, unsigned y1) {
    unsigned first = x0 / RV_SD_CW, last = (x1 - 1) / RV_SD_CW;
    uint32_t mask = (~0u << first) & (~0u >> (31 - last));
    for (unsigned r = y0 / RV_SD_CH; r <= (y1 - 1) / RV_SD_CH; ++r)
        s->row[r] |= mask;
}

/* Receives the tiles actually stored by a render job, including edge tiles. */
static void rv_sd_region(uint32_t sid, uint32_t w, uint32_t h,
                         uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    os_unfair_lock_lock(&gRvSdLock);
    RvStageDamage *s = rv_sd_find(sid);
    if (s && s->valid) {
        if (s->w != w || s->h != h || x0 >= x1 || y0 >= y1 || x1 > w || y1 > h)
            s->valid = 0;
        else
            rv_sd_record(s, x0, y0, x1, y1);
    }
    os_unfair_lock_unlock(&gRvSdLock);
}

/* a draw of 'cnt' vertices (x, y first, 'stride' floats apart) clipped to [cx0, cx1) x [cy0, cy1) of a
 * target of w x h pixels. One pixel of slack on every side covers any rasterisation rule. */
static void rv_sd_draw(uint32_t sid, uint32_t w, uint32_t h, const float *xy, unsigned stride,
                       const uint8_t *vok, unsigned long cnt, int strip, int cx0, int cy0, int cx1, int cy1) {
    os_unfair_lock_lock(&gRvSdLock);
    RvStageDamage *s = rv_sd_find(sid);
    if (!s || !s->valid) { os_unfair_lock_unlock(&gRvSdLock); return; }
    if (s->w != w || s->h != h) { s->valid = 0; os_unfair_lock_unlock(&gRvSdLock); return; }
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > (int)w) cx1 = (int)w;
    if (cy1 > (int)h) cy1 = (int)h;
    for (unsigned long k = 0; k + 2 < cnt; k += strip ? 1u : 3u) {
        if (vok && (!vok[k] || !vok[k + 1] || !vok[k + 2])) continue;
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        int ok = 1;
        for (unsigned long i = k; i < k + 3; ++i) {
            const float x = xy[i * stride], y = xy[i * stride + 1];
            if (!(x > -1e6f && x < 1e6f && y > -1e6f && y < 1e6f)) { ok = 0; break; }
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
        if (!ok) { x0 = y0 = -2.0f; x1 = (float)w; y1 = (float)h; }   /* not a number or far off: the whole clip */
        int ix0 = (int)x0 - 2, iy0 = (int)y0 - 2, ix1 = (int)x1 + 2, iy1 = (int)y1 + 2;
        if (ix0 < cx0) ix0 = cx0;
        if (iy0 < cy0) iy0 = cy0;
        if (ix1 > cx1) ix1 = cx1;
        if (iy1 > cy1) iy1 = cy1;
        if (ix0 >= ix1 || iy0 >= iy1) continue;
        rv_sd_record(s, ix0, iy0, ix1, iy1);
    }
    os_unfair_lock_unlock(&gRvSdLock);
}
/* The surface is about to be converted. Returns the number of rectangles {x0, y0, x1, y1} that changed, or -1
 * for a full conversion ('fresh': its buffer is new). From here on the record starts again, so writes that
 * arrive during the conversion count for the next one. */
static int rv_sd_take(uint32_t sid, uint32_t w, uint32_t h, uint32_t seed, int fresh, int rects[][4]) {
    int n = -1;
    if (!sid || !w || !h || w > RV_SD_COLS * RV_SD_CW || h > RV_SD_ROWS * RV_SD_CH) return -1;
    os_unfair_lock_lock(&gRvSdLock);
    RvStageDamage *s = rv_sd_find(sid);
    if (!s) {
        s = &gRvSd[0];
        for (unsigned i = 1; i < sizeof(gRvSd) / sizeof(gRvSd[0]); ++i) if (gRvSd[i].use < s->use) s = &gRvSd[i];
        s->valid = 0;
    }
    if (s->valid && !fresh && s->w == w && s->h == h && s->seed == seed) {
        n = 0;
        const int rows = (int)((h + RV_SD_CH - 1) / RV_SD_CH);
        for (int r = 0; r < rows && n >= 0;) {
            int r1 = r + 1;
            while (r1 < rows && s->row[r1] == s->row[r]) ++r1;   /* equal rows become one band */
            uint32_t m = s->row[r];
            for (int c = 0; m && c < RV_SD_COLS;) {
                if (!(m >> c & 1u)) { ++c; continue; }
                int c1 = c;
                while (c1 < RV_SD_COLS && (m >> c1 & 1u)) m &= ~(1u << c1++);
                if (n == RV_SD_MAX_RECTS) { n = -1; break; }
                rects[n][0] = c * RV_SD_CW;
                rects[n][1] = r * RV_SD_CH;
                rects[n][2] = c1 * RV_SD_CW < (int)w ? c1 * RV_SD_CW : (int)w;
                rects[n][3] = r1 * RV_SD_CH < (int)h ? r1 * RV_SD_CH : (int)h;
                ++n;
                c = c1;
            }
            r = r1;
        }
    }
    s->sid = sid; s->w = w; s->h = h; s->seed = seed; s->valid = 1; s->use = ++gRvSdUse;
    for (int r = 0; r < RV_SD_ROWS; ++r) s->row[r] = 0;
    os_unfair_lock_unlock(&gRvSdLock);
    return n;
}
