// malum_vblur_sat_window: every summed-area cell a variable blur draw reads,
// on the CPU rasteriser's pixel walk or at V3D-style interpolated texcoords
// (vertices off by up to 1/16 px), lies in the window it returns.
#include "vblur_window.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    float x, y, u0, v0, u1, v1, r, g, b, a; // RvVert
} Vert;

static uint64_t rng = 0x2545f4914f6cdd1du;

static uint32_t next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

static float frand(float lo, float hi) {
    return lo + (hi - lo) * (float)(next() & 0xffffff) / (float)0xffffff;
}

typedef struct {
    MalumSatWindow win;
    const float *U;
    int W, H;
    long lookups, misses;
    int minX, minY, maxX, maxY; // cells actually read
} Probe;

// The cells rv_vblur_box (MalumV3DMetal.m) reads for one box.
static void box(Probe *P, float u, float v, float r) {
    const int W = P->W, H = P->H;
    float x = u * (float)W, y = v * (float)H;
    float hw = malum_vblur_half_width(r);
    int x0 = (int)floorf(x - hw + 0.5f), x1 = (int)floorf(x + hw - 0.5f);
    int y0 = (int)floorf(y - hw + 0.5f), y1 = (int)floorf(y + hw - 0.5f);
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    x0 = x0 < 0 ? 0 : (x0 >= W ? W - 1 : x0);
    x1 = x1 < 0 ? 0 : (x1 >= W ? W - 1 : x1);
    y0 = y0 < 0 ? 0 : (y0 >= H ? H - 1 : y0);
    y1 = y1 < 0 ? 0 : (y1 >= H ? H - 1 : y1);
    ++P->lookups;
    if (x0 < P->minX) P->minX = x0;
    if (y0 < P->minY) P->minY = y0;
    if (x1 + 1 > P->maxX) P->maxX = x1 + 1;
    if (y1 + 1 > P->maxY) P->maxY = y1 + 1;
    if (x0 < P->win.x0 || x1 + 1 > P->win.x1 || y0 < P->win.y0 || y1 + 1 > P->win.y1) {
        if (!P->misses)
            fprintf(stderr, "miss: u=%a v=%a r=%g cells [%d,%d..%d,%d] window [%d,%d..%d,%d]\n", u, v, r, x0, y0,
                    x1 + 1, y1 + 1, P->win.x0, P->win.y0, P->win.x1, P->win.y1);
        ++P->misses;
    }
}

// Every lookup variable_blur_frag makes at one pixel, over mask values in [0, 1].
static void shade(Probe *P, float u, float v) {
    const float *U = P->U;
    static const float masks[] = {0.0f, 0.3f, 0.7f, 1.0f};
    for (int m = 0; m < 4; ++m) {
        const float r = U[0] * masks[m];
        box(P, u, v, r);
        if (U[2] == 2.0f) box(P, u, v + U[3], r);
    }
    if (U[9] > 0.0f || U[10] > 0.0f || U[11] > 0.0f) box(P, u, v, U[8]);
}

// rv_raster_tri's pixel walk and texcoord interpolation (MalumV3DMetal.m).
static void raster_cpu(Probe *P, const Vert *a, const Vert *b, const Vert *c, const int clip[4]) {
    float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
    if (!(area > 1e-6f || area < -1e-6f) || !isfinite(area)) return;
    if (area < 0.0f) {
        const Vert *t = b;
        b = c;
        c = t;
        area = -area;
    }
    float e1x = b->x - a->x, e1y = b->y - a->y, e2x = c->x - a->x, e2y = c->y - a->y;
    float inv = 1.0f / area;
    float du0x = ((b->u0 - a->u0) * e2y - (c->u0 - a->u0) * e1y) * inv;
    float du0y = ((c->u0 - a->u0) * e1x - (b->u0 - a->u0) * e2x) * inv;
    float dv0x = ((b->v0 - a->v0) * e2y - (c->v0 - a->v0) * e1y) * inv;
    float dv0y = ((c->v0 - a->v0) * e1x - (b->v0 - a->v0) * e2x) * inv;
    float minY = fminf(a->y, fminf(b->y, c->y)), maxY = fmaxf(a->y, fmaxf(b->y, c->y));
    int y0 = (int)ceilf(minY - 0.5f), y1 = (int)floorf(maxY - 0.5f);
    if (y0 < clip[1]) y0 = clip[1];
    if (y1 > clip[3] - 1) y1 = clip[3] - 1;
    const Vert *V[3] = {a, b, c};
    for (int py = y0; py <= y1; ++py) {
        float yc = (float)py + 0.5f;
        float xl = -1e30f, xr = 1e30f;
        int lInc = 1, rInc = 0, empty = 0;
        for (int k = 0; k < 3; ++k) {
            const Vert *p = V[k], *q = V[(k + 1) % 3];
            float dx = q->x - p->x, dy = q->y - p->y;
            float Ac = -dy, Cc = dx * (yc - p->y) + dy * p->x;
            int topLeft = (dy < 0.0f) || (dy == 0.0f && dx > 0.0f);
            if (Ac == 0.0f) {
                if (Cc < 0.0f || (Cc == 0.0f && !topLeft)) {
                    empty = 1;
                    break;
                }
            } else {
                float t = -Cc / Ac;
                if (Ac > 0.0f) {
                    if (t > xl) {
                        xl = t;
                        lInc = topLeft;
                    }
                } else if (t < xr) {
                    xr = t;
                    rInc = topLeft;
                }
            }
        }
        if (empty) continue;
        int px0, px1;
        if (xl < -1e29f)
            px0 = clip[0];
        else {
            float f = xl - 0.5f;
            px0 = lInc ? (int)ceilf(f) : (int)floorf(f) + 1;
        }
        if (xr > 1e29f)
            px1 = clip[2] - 1;
        else {
            float f = xr - 0.5f;
            px1 = rInc ? (int)floorf(f) : (int)ceilf(f) - 1;
        }
        if (px0 < clip[0]) px0 = clip[0];
        if (px1 > clip[2] - 1) px1 = clip[2] - 1;
        if (px0 > px1) continue;
        float fx = (float)px0 + 0.5f - a->x, fy = yc - a->y;
        float u0 = a->u0 + du0x * fx + du0y * fy, v0 = a->v0 + dv0x * fx + dv0y * fy;
        for (int i = 0; i <= px1 - px0; ++i) {
            shade(P, u0, v0);
            u0 += du0x;
            v0 += dv0x;
        }
    }
}

// A V3D-like rasteriser: pixel centres within 1/16 px of the triangle,
// texcoords from barycentrics (slightly outside it, extrapolated).
static void raster_gpu(Probe *P, const Vert *a, const Vert *b, const Vert *c, const int clip[4]) {
    const double area = ((double)b->x - a->x) * ((double)c->y - a->y) - ((double)c->x - a->x) * ((double)b->y - a->y);
    if (area == 0.0) return;
    const Vert *V[3] = {a, b, c};
    double len[3];
    for (int k = 0; k < 3; ++k) {
        const Vert *p = V[(k + 1) % 3], *q = V[(k + 2) % 3];
        len[k] = hypot((double)q->x - p->x, (double)q->y - p->y);
    }
    int x0 = (int)floor(fmin(a->x, fmin(b->x, c->x))) - 1, x1 = (int)ceil(fmax(a->x, fmax(b->x, c->x))) + 1;
    int y0 = (int)floor(fmin(a->y, fmin(b->y, c->y))) - 1, y1 = (int)ceil(fmax(a->y, fmax(b->y, c->y))) + 1;
    if (x0 < clip[0]) x0 = clip[0];
    if (y0 < clip[1]) y0 = clip[1];
    if (x1 > clip[2] - 1) x1 = clip[2] - 1;
    if (y1 > clip[3] - 1) y1 = clip[3] - 1;
    for (int py = y0; py <= y1; ++py)
        for (int px = x0; px <= x1; ++px) {
            const double x = px + 0.5, y = py + 0.5;
            double l[3];
            int in = 1;
            for (int k = 0; k < 3; ++k) {
                const Vert *p = V[(k + 1) % 3], *q = V[(k + 2) % 3];
                // barycentric of vertex k: signed area of (p, q, point) / area
                l[k] = (((double)q->x - p->x) * (y - p->y) - ((double)q->y - p->y) * (x - p->x)) / area;
                // distance outside edge k (in pixels) = -l[k] * 2 area / |edge| / 2 ... keep within 1/16 px
                if (l[k] * fabs(area) / len[k] < -1.0 / 16.0) in = 0;
            }
            if (!in) continue;
            const float u = (float)(l[0] * a->u0 + l[1] * b->u0 + l[2] * c->u0);
            const float v = (float)(l[0] * a->v0 + l[1] * b->v0 + l[2] * c->v0);
            shade(P, u, v);
        }
}

static MalumSatWindow window(const Vert *vs, const uint8_t *ok, size_t n, int list, const int clip[4], int W, int H,
                             const float U[13]) {
    return malum_vblur_sat_window(&vs[0].x, sizeof(Vert) / sizeof(float), ok, n, list, clip[0], clip[1], clip[2],
                                  clip[3], W, H, 1, U);
}

// Draw like the plug-in does (list or strip, skipping invalid vertices) on both rasterisers.
static void run(Probe *P, const Vert *vs, const uint8_t *ok, size_t n, int list, const int clip[4]) {
    if (clip[0] >= clip[2] || clip[1] >= clip[3]) return;
    for (size_t k = 0; k + 2 < n; k += list ? 3 : 1) {
        if (!ok[k] || !ok[k + 1] || !ok[k + 2]) continue;
        raster_cpu(P, &vs[k], &vs[k + 1], &vs[k + 2], clip);
        raster_gpu(P, &vs[k], &vs[k + 1], &vs[k + 2], clip);
    }
}

static void set(Vert *v, float x, float y, float u, float t) {
    memset(v, 0, sizeof *v);
    v->x = x;
    v->y = y;
    v->u0 = u;
    v->v0 = t;
    v->a = 1;
}

static void random_uniforms(float U[13]) {
    for (int k = 0; k < 13; ++k) U[k] = frand(-1, 1);
    U[0] = next() % 4 ? frand(0, 60) : frand(-4, 3);
    U[2] = (float)(next() % 3);
    U[3] = frand(-0.08f, 0.08f);
    U[8] = frand(-2, 90);
    for (int k = 9; k < 12; ++k) U[k] = next() % 3 ? frand(-1, 0) : frand(0, 1);
}

static void random_draws(void) {
    long lookups = 0, cells = 0, fullCells = 0;
    for (int round = 0; round < 400; ++round) {
        const int dw = round % 10 == 0 ? 1920 : 64 + (int)(next() % 400);
        const int dh = round % 10 == 0 ? 1080 : 64 + (int)(next() % 300);
        const int W = 1 + (int)(next() % (round % 3 ? 2000 : 300)), H = 1 + (int)(next() % (round % 3 ? 1200 : 300));
        float U[13];
        random_uniforms(U);
        int clip[4];
        if (next() % 4) {
            clip[0] = (int)(next() % dw);
            clip[1] = (int)(next() % dh);
            clip[2] = clip[0] + 1 + (int)(next() % (dw - clip[0]));
            clip[3] = clip[1] + 1 + (int)(next() % (dh - clip[1]));
            if (round % 10 == 0) { // keep full-HD rounds quick
                if (clip[2] - clip[0] > 300) clip[2] = clip[0] + 300;
                if (clip[3] - clip[1] > 200) clip[3] = clip[1] + 200;
            }
        } else {
            clip[0] = clip[1] = 0;
            clip[2] = round % 10 == 0 ? 400 : dw;
            clip[3] = round % 10 == 0 ? 300 : dh;
        }
        Vert vs[12];
        uint8_t ok[12];
        memset(ok, 1, sizeof ok);
        size_t n;
        int list;
        const int shape = (int)(next() % 4);
        if (shape <= 1) {
            // a quad: axis-aligned, or an affine map of one (rotation, shear, flips)
            float x0 = frand(-40, (float)dw), y0 = frand(-40, (float)dh);
            float x1 = x0 + frand(1.5f, (float)dw), y1 = y0 + frand(1.5f, (float)dh);
            float u0 = frand(-0.2f, 0.9f), v0 = frand(-0.2f, 0.9f);
            float u1 = u0 + frand(-1.2f, 1.2f), v1 = v0 + frand(-1.2f, 1.2f);
            float px[4] = {x0, x1, x0, x1}, py[4] = {y0, y0, y1, y1};
            if (shape == 1) {
                const float ang = frand(-3.2f, 3.2f), sh = frand(-0.5f, 0.5f), cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
                for (int i = 0; i < 4; ++i) {
                    float dx = px[i] - cx + sh * (py[i] - cy), dy = py[i] - cy;
                    px[i] = cx + dx * cosf(ang) - dy * sinf(ang);
                    py[i] = cy + dx * sinf(ang) + dy * cosf(ang);
                }
            }
            float tu[4] = {u0, u1, u0, u1}, tv[4] = {v0, v0, v1, v1};
            list = (int)(next() & 1);
            if (list) {
                static const int idx[6] = {0, 1, 2, 2, 1, 3};
                for (int i = 0; i < 6; ++i) set(&vs[i], px[idx[i]], py[idx[i]], tu[idx[i]], tv[idx[i]]);
                n = 6;
            } else {
                for (int i = 0; i < 4; ++i) set(&vs[i], px[i], py[i], tu[i], tv[i]);
                n = 4;
                if (next() % 3 == 0) { // a second quad joined by repeated vertices
                    vs[4] = vs[3];
                    set(&vs[5], px[0] + 30, py[0] + 20, tu[0], tv[1]);
                    vs[6] = vs[5];
                    set(&vs[7], px[1] + 30, py[0] + 20, tu[1], tv[1]);
                    set(&vs[8], px[0] + 30, py[2] + 20, tu[0], tv[0]);
                    set(&vs[9], px[1] + 30, py[2] + 20, tu[1], tv[0]);
                    n = 10;
                }
            }
        } else {
            // arbitrary triangles, texcoords independent of position
            list = 1;
            n = 3 * (1 + next() % 4);
            for (size_t i = 0; i < n; ++i)
                set(&vs[i], frand(-50, (float)dw + 50), frand(-50, (float)dh + 50), frand(-0.5f, 1.5f),
                    frand(-0.5f, 1.5f));
            if (shape == 3 && n > 3) ok[next() % n] = 0;
        }
        Probe P = {window(vs, ok, n, list, clip, W, H, U), U, W, H, 0, 0, 1 << 30, 1 << 30, -1, -1};
        run(&P, vs, ok, n, list, clip);
        if (P.misses) {
            fprintf(stderr, "round %d: %ld of %ld lookups outside the window (src %dx%d, clip [%d,%d..%d,%d))\n",
                    round, P.misses, P.lookups, W, H, clip[0], clip[1], clip[2], clip[3]);
            exit(1);
        }
        lookups += P.lookups;
        if (P.win.x0 <= P.win.x1) cells += (long)(P.win.x1 - P.win.x0 + 1) * (P.win.y1 - P.win.y0 + 1);
        fullCells += (long)(W + 1) * (H + 1);
    }
    printf("PASS %ld lookups in 400 random draws inside their windows (%.1f%% of the cells filled)\n", lookups,
           100.0 * (double)cells / (double)fullCells);
}

static float ref_uniforms[13] = {30, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0};

static void fixed_cases(void) {
    const int full[4] = {0, 0, 1920, 1080};
    Vert q[4];
    uint8_t ok[6] = {1, 1, 1, 1, 1, 1};
    // A full-screen backdrop drawn over the whole screen: every cell is needed.
    set(&q[0], 0, 0, 0, 0);
    set(&q[1], 1920, 0, 1, 0);
    set(&q[2], 0, 1080, 0, 1);
    set(&q[3], 1920, 1080, 1, 1);
    MalumSatWindow w = window(q, ok, 4, 0, full, 1920, 1080, ref_uniforms);
    assert(w.x0 == 0 && w.y0 == 0 && w.x1 == 1920 && w.y1 == 1080);
    // ... and only a damaged 200x100 rectangle of it: a window around that rectangle.
    const int damage[4] = {800, 500, 1000, 600};
    w = window(q, ok, 4, 0, damage, 1920, 1080, ref_uniforms);
    printf("full-screen source, 200x100 clip: cells [%d,%d..%d,%d]\n", w.x0, w.y0, w.x1, w.y1);
    assert(w.x0 >= 800 - 50 && w.x1 <= 1000 + 50 && w.y0 >= 500 - 50 && w.y1 <= 600 + 50);
    // A 260-pixel sidebar over a full-screen backdrop.
    set(&q[0], 0, 0, 0, 0);
    set(&q[1], 260, 0, 260.0f / 1920, 0);
    set(&q[2], 0, 1080, 0, 1);
    set(&q[3], 260, 1080, 260.0f / 1920, 1);
    w = window(q, ok, 4, 0, full, 1920, 1080, ref_uniforms);
    printf("full-screen source, 260x1080 sidebar: cells [%d,%d..%d,%d]\n", w.x0, w.y0, w.x1, w.y1);
    assert(w.x0 == 0 && w.y0 == 0 && w.x1 <= 260 + 50 && w.y1 == 1080);
    // Nothing to draw.
    const int empty[4] = {10, 10, 10, 20};
    w = window(q, ok, 4, 0, empty, 1920, 1080, ref_uniforms);
    assert(w.x0 > w.x1);
    const int away[4] = {1500, 0, 1920, 1080};
    w = window(q, ok, 4, 0, away, 1920, 1080, ref_uniforms);
    assert(w.x0 > w.x1);
    ok[1] = 0;
    w = window(q, ok, 4, 0, full, 1920, 1080, ref_uniforms);
    assert(w.x0 > w.x1);
    ok[1] = 1;
    // Anything it cannot bound: the whole table.
    Vert s[4];
    memcpy(s, q, sizeof s);
    s[2].u0 = NAN;
    w = window(s, ok, 4, 0, full, 1920, 1080, ref_uniforms);
    assert(w.x0 == 0 && w.x1 == 1920 && w.y0 == 0 && w.y1 == 1080);
    memcpy(s, q, sizeof s);
    set(&s[2], 500, 100.5005f, 0.3f, 0.3f); // a sliver under one pixel of area
    set(&s[1], 900, 101, 0.31f, 0.3f);
    set(&s[0], 100, 100, 0.3f, 0.31f);
    w = window(s, ok, 3, 1, full, 1920, 1080, ref_uniforms);
    assert(w.x0 == 0 && w.x1 == 1920 && w.y0 == 0 && w.y1 == 1080);
    float bad[13];
    memcpy(bad, ref_uniforms, sizeof bad);
    bad[8] = INFINITY;
    w = window(q, ok, 4, 0, full, 1920, 1080, bad);
    assert(w.x0 == 0 && w.x1 == 1920 && w.y0 == 0 && w.y1 == 1080);
    // Repeated vertices joining strips add nothing.
    Vert j[6];
    memcpy(j, q, sizeof q);
    j[4] = j[3];
    j[5] = j[3];
    MalumSatWindow a = window(q, ok, 4, 0, full, 1920, 1080, ref_uniforms);
    uint8_t ok6[6] = {1, 1, 1, 1, 1, 1};
    w = window(j, ok6, 6, 0, full, 1920, 1080, ref_uniforms);
    assert(!memcmp(&a, &w, sizeof a));
    puts("PASS fixed windows");
}

int main(void) {
    fixed_cases();
    random_draws();
    return 0;
}
