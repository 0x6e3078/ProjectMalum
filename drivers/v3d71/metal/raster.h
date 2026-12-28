#pragma once
#include "pixels.h"
#include <math.h>

#include "encoder/mesh.h"

typedef struct {
    uint32_t *color;
    float *depth;
    int width, height, pitch;
} MalumCanvas;

typedef struct {
    float x, y, z;
    float bgr[3], alpha;
} MalumProjected;

static inline float clamp01(float v) {
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

static inline bool malum_project(MalumProjected *out, const MalumVertex *v, const MalumLighting *light,
                                 int width, int height) {
    float clip[4];
    for (unsigned row = 0; row < 4; ++row) {
        const float *m = light->mvp + row;
        clip[row] = m[0] * v->x + m[4] * v->y + m[8] * v->z + m[12];
    }
    if (!(clip[3] >= .08f)) return false;
    const float reciprocal = 1 / clip[3];
    out->x = (clip[0] * reciprocal * .5f + .5f) * width;
    out->y = (.5f - clip[1] * reciprocal * .5f) * height;
    out->z = clip[2] * reciprocal;
    const float *dir = light->lightDir;
    const float cosine = v->nx * dir[0] + v->ny * dir[1] + v->nz * dir[2];
    const float diffuse = dir[3] + (1 - dir[3]) * (cosine < 0 ? 0 : cosine);
    const float rim = cosine > .65f ? (cosine - .65f) * .55f : 0;
    const float color[] = {v->b, v->g, v->r};
    for (unsigned i = 0; i < 3; ++i)
        out->bgr[i] = clamp01(color[i] * diffuse + rim);
    out->alpha = clamp01(v->a);
    return true;
}

static inline bool malum_constant_color(const MalumProjected *p) {
    // Preserve the original four differences, including the two
    // asymmetric color differences. Alpha is taken from the first vertex.
    const float *a = p[0].bgr, *b = p[1].bgr, *c = p[2].bgr;
    return fabsf(a[2] - b[2]) + fabsf(a[2] - c[2]) + fabsf(a[1] - b[1]) + fabsf(a[0] - c[0]) < .01f;
}

static inline float malum_interpolate(const float *w, float a, float b, float c) {
    return w[0] * a + w[1] * b + w[2] * c;
}

static inline void malum_triangle(MalumCanvas canvas, const MalumVertex *v, const MalumLighting *lighting,
                                  bool cull) {
    MalumProjected p[3];
    for (unsigned i = 0; i < 3; ++i)
        if (!malum_project(&p[i], v + i, lighting, canvas.width, canvas.height)) return;
    const float area = (p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[2].x - p[0].x) * (p[1].y - p[0].y);
    if ((cull && area >= 0) || !(fabsf(area) >= .0001f)) return;
    const float scale = 1 / area;
    float left = p[0].x, right = left, top = p[0].y, bottom = top;
    float dx[3], dy[3], step[3];
    for (unsigned i = 0; i < 3; ++i) {
        left = fminf(left, p[i].x);
        right = fmaxf(right, p[i].x);
        top = fminf(top, p[i].y);
        bottom = fmaxf(bottom, p[i].y);
        const MalumProjected *a = &p[(i + 1) % 3], *b = &p[(i + 2) % 3];
        dx[i] = a->y - b->y;
        dy[i] = b->x - a->x;
        step[i] = dx[i] * scale;
    }
    if (left >= canvas.width || top >= canvas.height || right < -1 || bottom < -1) return;
    const int x0 = left > 0 ? (int)left : 0, y0 = top > 0 ? (int)top : 0;
    const int x1 = right >= canvas.width ? canvas.width : (int)right + 1;
    const int y1 = bottom >= canvas.height ? canvas.height : (int)bottom + 1;
    const bool flat = malum_constant_color(p);
    const uint32_t color =
        malum_bgra(p[0].bgr[0] * 255, p[0].bgr[1] * 255, p[0].bgr[2] * 255, p[0].alpha * 255);
    for (int y = y0; y < y1; ++y) {
        uint32_t *row = canvas.color + y * canvas.pitch;
        float *depth = canvas.depth + y * canvas.width;
        float w[3];
        for (unsigned k = 0; k < 3; ++k) {
            const MalumProjected *anchor = &p[(k + 1) % 3];
            w[k] = ((x0 + .5f - anchor->x) * dx[k] + (y + .5f - anchor->y) * dy[k]) * scale;
        }
        for (int x = x0; x < x1; ++x) {
            if (w[0] >= 0 && w[1] >= 0 && w[2] >= 0) {
                const float z = malum_interpolate(w, p[0].z, p[1].z, p[2].z);
                if (z < depth[x]) {
                    depth[x] = z;
                    uint32_t result = flat ? color : 0xff000000;
                    if (!flat) {
                        for (unsigned k = 0; k < 3; ++k) {
                            float channel = malum_interpolate(w, p[0].bgr[k], p[1].bgr[k], p[2].bgr[k]);
                            result |= (uint32_t)(channel * 255) << (8 * k);
                        }
                    }
                    row[x] = result;
                }
            }
            for (unsigned k = 0; k < 3; ++k)
                w[k] += step[k];
        }
    }
}
