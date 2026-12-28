/* mip_level.h - which levels of a mipmapped image a flat draw reads, and how it filters them.
 *
 * The footprint of a pixel is the same everywhere in a flat quad, so it comes from the vertices, once per
 * draw. The shader then needs no derivatives, and a draw that lands on one level costs what it did before. */
#ifndef MIP_LEVEL_H
#define MIP_LEVEL_H
#include <math.h>
#include <stdint.h>

#include "mfws.h"

struct mip_pick {
    unsigned level; /* the level read, and with frac the one after it too */
    float frac;     /* MFWS_MIP_LINEAR: weight of level + 1; 0 = one level */
    float gu, gv;   /* MFWS_MIP_FOUR: spacing of the four samples in texels of the level; 0, 0 = one sample */
};

/* Level-0 texels per pixel along u and v, from the largest triangle. 0 = nothing to measure. */
static inline int mip_footprint(const struct mfws_draw *d, int stage, float *fu, float *fv) {
    const uint32_t n = d->count < 3 ? 0 : d->strip ? d->count - 2 : d->count / 3;
    const float w = (float)d->tex[stage].width, h = (float)d->tex[stage].height;
    float best = 0.0f;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t k = d->strip ? i : 3 * i;
        if (d->vok && (!d->vok[k] || !d->vok[k + 1] || !d->vok[k + 2])) continue;
        const struct mfws_vertex *a = &d->verts[k], *b = a + 1, *c = a + 2;
        const float x1 = b->x - a->x, y1 = b->y - a->y, x2 = c->x - a->x, y2 = c->y - a->y;
        const float det = x1 * y2 - x2 * y1;
        if (!(fabsf(det) > best) || !isfinite(det)) continue;
        best = fabsf(det);
        const float u1 = stage ? b->u1 - a->u1 : b->u0 - a->u0, u2 = stage ? c->u1 - a->u1 : c->u0 - a->u0;
        const float v1 = stage ? b->v1 - a->v1 : b->v0 - a->v0, v2 = stage ? c->v1 - a->v1 : c->v0 - a->v0;
        *fu = hypotf(u1 * y2 - u2 * y1, u2 * x1 - u1 * x2) / best * w;
        *fv = hypotf(v1 * y2 - v2 * y1, v2 * x1 - v1 * x2) / best * h;
    }
    return best > 0.0f && isfinite(*fu) && isfinite(*fv);
}

/* MFWS_MIP_NEAREST and _LINEAR follow the Metal specification: LOD = log2 of the larger footprint.
 * MFWS_MIP_FOUR is CoreAnimation's Lanczos setting (the Dock's icons), measured on an M1 from its pixels: it reads
 * one level, floor(LOD), with four bilinear samples sqrt((w - 1) / 3) texels apart, w being the footprint
 * in texels of that level, and half as far apart for each level down. */
static inline struct mip_pick mip_pick(int filter, unsigned levels, float fu, float fv) {
    struct mip_pick p = {0, 0.0f, 0.0f, 0.0f};
    const float most = fmaxf(fu, fv), last = (float)(levels - 1);
    const float lod = most > 1.0f ? log2f(most) : 0.0f;
    if (filter == MFWS_MIP_NEAREST) {
        p.level = (unsigned)fminf(floorf(lod + 0.5f), last);
    } else if (filter == MFWS_MIP_LINEAR) {
        const float l = fminf(lod, last);
        p.level = (unsigned)l;
        p.frac = l - (float)p.level;
        if (p.frac < 1.0f / 256.0f) {
            p.frac = 0.0f;
        } else if (p.frac > 255.0f / 256.0f) {
            p.level++;
            p.frac = 0.0f;
        }
    } else if (filter == MFWS_MIP_FOUR) {
        /* the small term keeps an exact half size on level 1 when the vertices are rounded */
        p.level = (unsigned)fminf(floorf(lod + 1.0f / 1024.0f), last);
        const float s = ldexpf(1.0f, -(int)p.level);
        p.gu = sqrtf(fmaxf(fu * s - 1.0f, 0.0f) / 3.0f) * s;
        p.gv = sqrtf(fmaxf(fv * s - 1.0f, 0.0f) / 3.0f) * s;
        if (p.gu < 1.0f / 256.0f && p.gv < 1.0f / 256.0f) p.gu = p.gv = 0.0f;
    }
    return p;
}
#endif
