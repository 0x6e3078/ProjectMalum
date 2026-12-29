/* The copy of a finished desktop picture to an HDR10 display.
 *
 *   test_hdr10         offline: the copies are taken and encoded
 *   test_hdr10 --hw    on the Pi: draw into the tool's own BOs and compare every pixel with sRGB -> BT.2020 -> PQ */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mfv3d.h"
#include "mfv3d_iokit.h"
#include "mfv3d_offline.h"
#include "mfws.h"

int mfws_init_backend(const struct mf_backend_ops *ops, void *backend, const char *log_path, const char *cache_dir);

#define N 64

static struct mfws_surface surf(const struct mf_bo *bo, uint32_t bpp, int fmt) {
    struct mfws_surface s;
    memset(&s, 0, sizeof(s));
    s.handle = bo->handle;
    s.va = bo->offset;
    s.width = s.height = N;
    s.pitch = N * bpp;
    s.len = s.pitch * N;
    s.bpp = bpp;
    s.fmt = fmt;
    return s;
}

/* Greys on top, then colors */
static void color(int x, int y, int c[3]) {
    const int v = (y * N + x) & 255;
    if (y < N / 2) {
        c[0] = c[1] = c[2] = v;
    } else {
        c[0] = x * 255 / (N - 1);
        c[1] = (y - N / 2) * 255 / (N / 2 - 1);
        c[2] = (x * 7 + y * 13) & 255;
    }
}

static double pq(double nits) {
    const double y = pow(nits / 10000, 2610.0 / 16384);
    return pow((3424.0 / 4096 + 2413.0 / 128 * y) / (1 + 2392.0 / 128 * y), 2523.0 / 32);
}

static void expected(const int c[3], double white, double out[3]) {
    static const double m[3][3] = {{0.627404, 0.329283, 0.043313}, {0.069097, 0.919540, 0.011362}, {0.016391, 0.088013, 0.895595}};
    double l[3];
    for (int i = 0; i < 3; i++) {
        const double v = c[i] / 255.0;
        l[i] = v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
    }
    for (int i = 0; i < 3; i++)
        out[i] = 1023 * pq(white * (m[i][0] * l[0] + m[i][1] * l[1] + m[i][2] * l[2]));
}

int main(int argc, char **argv) {
    const int hw = argc > 1 && !strcmp(argv[1], "--hw");
    static struct mf_device dev;
    struct mf_offline off;
    struct mf_iokit kio;
    uint32_t conn = 0;
    if (hw) {
        if (!mf_iokit_open(&kio, stdout) || !mf_device_init(&dev, &mf_iokit_ops, &kio)) return 2;
        conn = kio.conn;
    } else {
        mf_offline_init(&off);
        if (!mf_device_init(&dev, &mf_offline_ops, &off) || !mfws_init_backend(&mf_offline_ops, &off, NULL, NULL)) return 2;
    }
    static const struct {
        const char *name;
        int fmt;
        uint32_t bpp;
        float white;
    } cases[] = {{"BGRA8, 200 nits", MFWS_FMT_BGRA8, 4, 200},
                 {"BGRA8, 100 nits", MFWS_FMT_BGRA8, 4, 100},
                 {"BGR10_XR, 200 nits", MFWS_FMT_XR10, 4, 200},
                 {"RGBA16F, 200 nits", MFWS_FMT_RGBA16F_RAW, 8, 200}};
    int failed = 0;
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        struct mf_bo *src = mf_bo_create(&dev, N * N * cases[k].bpp, "desktop");
        struct mf_bo *dst = mf_bo_create(&dev, N * N * 4, "display");
        if (!src || !dst) return 2;
        for (int y = 0; y < N; y++)
            for (int x = 0; x < N; x++) {
                int c[3];
                color(x, y, c);
                uint32_t *word = (uint32_t *)src->map + y * N + x;
                if (cases[k].fmt == MFWS_FMT_BGRA8) {
                    *word = 0xff000000u | (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | (uint32_t)c[2];
                } else if (cases[k].fmt == MFWS_FMT_XR10) {
                    *word = (uint32_t)(384 + 2 * c[0]) << 20 | (uint32_t)(384 + 2 * c[1]) << 10 | (uint32_t)(384 + 2 * c[2]);
                } else {
                    __fp16 *texel = (__fp16 *)src->map + 4 * (y * N + x);
                    for (int i = 0; i < 3; i++)
                        texel[i] = (__fp16)(c[i] / 255.0f);
                    texel[3] = 1;
                }
            }
        memset(dst->map, 0, N * N * 4);
        struct mfws_draw d;
        memset(&d, 0, sizeof(d));
        d.dst = surf(dst, 4, MFWS_FMT_BGR10A2);
        d.tex[0] = surf(src, cases[k].bpp, cases[k].fmt);
        float params[MFWS_CPROG_FLOATS];
        mfws_hdr10_colors(&d.tex[0], cases[k].white, params);
        d.op = MFWS_OP_COPY_CLAMP;
        d.in[0] = MFWS_IN_TEX;
        d.blend = MFWS_BLEND_NONE;
        d.write_mask = 15;
        d.copy_edge = 1;
        d.copy_rc[2] = d.copy_rc[3] = N - 1;
        d.clip_x1 = d.clip_y1 = N;
        const struct mfws_vertex v[6] = {{0, 0, 0, 0, 0, 0, 1, 1, 1, 1}, {N, 0, N, 0, 0, 0, 1, 1, 1, 1},
                                         {0, N, 0, N, 0, 0, 1, 1, 1, 1}, {N, 0, N, 0, 0, 0, 1, 1, 1, 1},
                                         {N, N, N, N, 0, 0, 1, 1, 1, 1}, {0, N, 0, N, 0, 0, 1, 1, 1, 1}};
        d.verts = v;
        d.count = 6;
        const int queued = mfws_draw(conn, &d);
        mfws_flush();
        if (!queued) {
            printf("FAIL %s: declined\n", cases[k].name);
            failed++;
            continue;
        }
        if (!hw) continue;
        int wrong = 0;
        double worst = 0;
        for (int y = 0; y < N; y++)
            for (int x = 0; x < N; x++) {
                int c[3], bad = 0;
                double want[3];
                color(x, y, c);
                expected(c, cases[k].white, want);
                const uint32_t got = ((const uint32_t *)dst->map)[y * N + x];
                for (int i = 0; i < 3; i++) {
                    const double off_by = fabs((double)(got >> (20 - 10 * i) & 1023) - want[i]);
                    if (off_by > worst) worst = off_by;
                    if (off_by > 2) bad = 1;
                }
                if (bad && !wrong++)
                    printf("  first wrong: %d %d %d gives %u %u %u, want %.0f %.0f %.0f\n", c[0], c[1], c[2], got >> 20 & 1023,
                           got >> 10 & 1023, got & 1023, want[0], want[1], want[2]);
            }
        printf("%s %s: %d of %d pixels wrong, worst %.1f of 1023 steps\n", wrong ? "FAIL" : "PASS", cases[k].name, wrong, N * N, worst);
        failed += wrong != 0;
    }
    if (!hw && !failed) puts("PASSED (offline: compile + encode)");
    return failed != 0;
}
