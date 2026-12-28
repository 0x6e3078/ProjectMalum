/* test_mfcs.c - Metal compute pipelines from AIR (src/mfcs.c).
 *
 *   test_mfcs <air-dir>        offline: translate + compile + encode every case
 *   test_mfcs --hw <air-dir>   on the Pi: run on V3D and check the results
 *
 * <air-dir> holds mfcs_kernels.air (tests/graphics/mfcs/mfcs_kernels.metal compiled
 * with `xcrun metal -c`) and, optionally, CoreImage's stitched kernels as
 * Apple's Metal front end produces them (ci_*.bc). The hand-written kernels
 * are checked against a CPU reference of the Metal semantics; the CoreImage
 * kernels are run and summarised (the plug-in level test compares those
 * against the host's GPU and CoreImage's software renderer). */
#include <math.h>
#include <mach/mach.h>
#include "mfcs/tile_cases.h"
#include "mfcs/qcrp_pattern.h"
#include "mfcs/swz_cases.h"
#include "mfcs/tt_cases.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

#include <dirent.h>

#include "air2nir.h"
#include "air_stitch.h"
#include "mfcs.h"
#include "mfcs/qcbd_pattern.h"
#include "mfcs_mip_air.h"
#include "mfcs_mip3d_air.h"
#include "mfcs_fill_buffer_air.h"
#include "mfcs_copy_bytes_air.h"
#include "mfv3d.h"
#include "mfv3d_iokit.h"
#include "mfv3d_offline.h"

static struct mf_device g_tdev;   /* allocates the test's own BOs (same backend as mfcs) */
static int g_hw, g_fail, g_pass;

/* Offline (not --hw), with g_cl_check set: every render job submitted is validated (command_decoder.c)
 * and its statistics summed into g_cl_stats (2z: test_depth_bounds checks the packets) */
static struct mf_offline *g_off;
static int g_cl_check;
static struct mf_cl_stats g_cl_stats;
static bool
checked_submit_cl(void *ctx, const struct mf_submit_cl *s)
{
   if (g_cl_check && g_off) {
      struct mf_cl_stats st;
      const uint32_t e = mf_validate_submit(&g_tdev, s, g_off->bos, g_off->bo_count, &st, NULL);
      g_cl_stats.errors += e;
      g_cl_stats.draws += st.draws;
      g_cl_stats.depth_bounds_draws += st.depth_bounds_draws;
      if (st.depth_bounds_draws) {
         g_cl_stats.depth_bounds_min = st.depth_bounds_min;
         g_cl_stats.depth_bounds_max = st.depth_bounds_max;
      }
   }
   return mf_offline_ops.submit_cl(ctx, s);
}

#define CHECK(cond, ...)                                     \
   do {                                                      \
      if (!(cond)) {                                         \
         printf("FAIL %s:%d: ", __FILE__, __LINE__);         \
         printf(__VA_ARGS__);                                \
         printf("\n");                                       \
         g_fail++;                                           \
      }                                                      \
   } while (0)

static void *
read_file(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   void *p = malloc((size_t)n);
   if (p && fread(p, 1, (size_t)n, f) != (size_t)n) {
      free(p);
      p = NULL;
   }
   fclose(f);
   *size = (size_t)n;
   return p;
}

struct tex {
   struct mf_bo *bo;
   uint32_t w, h, pitch, fmt, bpp;
};

static uint32_t
fmt_bpp(uint32_t fmt)
{
   switch (fmt) {
   case 115: return 8;
   case 125: return 16;
   case 10: return 1;
   case 240: case 241: return 2;   /* 4:2:2, 2 pixels per 32-bit word */
   case 543: return 2;             /* 4:2:0, 10 bits, the Cb Cr plane after the last row */
   case 53: return 4;               /* R32Uint */
   default: return 4;
   }
}

static void
mktex(struct tex *t, uint32_t w, uint32_t h, uint32_t fmt)
{
   t->w = w;
   t->h = h;
   t->fmt = fmt;
   t->bpp = fmt_bpp(fmt);
   t->pitch = (w * t->bpp + 63u) & ~63u;
   const uint32_t rows = fmt == 543 ? h + h / 2 : h;
   t->bo = mf_bo_create(&g_tdev, t->pitch * rows, "test_tex");
   memset(t->bo->map, 0, t->pitch * rows);
}

static void
bind_tex(struct mfcs_bindings *b, unsigned slot, const struct tex *t)
{
   b->textures[slot] = (struct mfcs_texture){ .handle = t->bo->handle, .va = t->bo->offset, .offset = 0,
                                               .width = t->w, .height = t->h, .pitch = t->pitch,
                                               .pixel_format = t->fmt };
   if (t->fmt == 543) {
      b->textures[slot].levels = 2;
      b->textures[slot].level_offset[1] = t->pitch * t->h;
      b->textures[slot].level_pitch[1] = t->pitch;
   }
}

/* texel as float RGBA (CPU reference decode) */
static void
get_texel(const struct tex *t, int x, int y, float out[4])
{
   const uint8_t *p = (const uint8_t *)t->bo->map + (size_t)y * t->pitch + (size_t)x * t->bpp;
   switch (t->fmt) {
   case 70:
      for (int i = 0; i < 4; i++)
         out[i] = p[i] / 255.0f;
      break;
   case 80:
      out[0] = p[2] / 255.0f, out[1] = p[1] / 255.0f, out[2] = p[0] / 255.0f, out[3] = p[3] / 255.0f;
      break;
   case 115:
      for (int i = 0; i < 4; i++)
         out[i] = (float)((const _Float16 *)p)[i];
      break;
   case 125:
      memcpy(out, p, 16);
      break;
   case 240:
   case 241: {
      /* Metal's 4:2:2 read (measured on Apple GPUs, r2/host/g422_oracle): (Cr, Y', Cb, 1), chroma
       * 3/4 of the pixel's pair + 1/4 of the left (even x) / right (odd x) pair, edge pairs clamped */
      const uint8_t *row = (const uint8_t *)t->bo->map + (size_t)y * t->pitch;
      const int pr = x >> 1, odd = x & 1, last = ((int)t->w - 1) >> 1;
      const int q = odd ? (pr + 1 > last ? last : pr + 1) : (pr ? pr - 1 : 0);
      const uint8_t *w0 = row + pr * 4, *w1 = row + q * 4;
      const int g = t->fmt == 240, icb = g ? 1 : 0, icr = g ? 3 : 2, iy = g ? (odd ? 2 : 0) : (odd ? 3 : 1);
      out[0] = (0.75f * w0[icr] + 0.25f * w1[icr]) / 255.0f;
      out[1] = w0[iy] / 255.0f;
      out[2] = (0.75f * w0[icb] + 0.25f * w1[icb]) / 255.0f;
      out[3] = 1.0f;
      break;
   }
   case 543: {
      const uint8_t *chroma = (const uint8_t *)t->bo->map + (size_t)t->h * t->pitch;
      const float cx = (x + 0.5f) / 2 - 0.5f, cy = (y + 0.5f) / 2 - 0.5f;
      float sum[2] = { 0, 0 };
      for (int i = 0; i < 4; i++) {
         const int ix = (int)floorf(cx) + (i & 1), iy = (int)floorf(cy) + (i >> 1);
         const int px = ix < 0 ? 0 : ix >= (int)t->w / 2 ? (int)t->w / 2 - 1 : ix, py = iy < 0 ? 0 : iy >= (int)t->h / 2 ? (int)t->h / 2 - 1 : iy;
         const uint16_t *c = (const uint16_t *)(chroma + (size_t)py * t->pitch) + 2 * px;
         const float wgt = (1 - fabsf(cx - ix)) * (1 - fabsf(cy - iy));
         sum[0] += wgt * (c[0] >> 6), sum[1] += wgt * (c[1] >> 6);
      }
      out[0] = sum[1] / 1023, out[1] = (*(const uint16_t *)p >> 6) / 1023.0f, out[2] = sum[0] / 1023, out[3] = 1;
      break;
   }
   default:
      out[0] = out[1] = out[2] = out[3] = 0;
   }
}

static struct mfcs_pipeline *
make(const void *bc, size_t n, const char *name)
{
   char err[512];
   struct mfcs_pipeline *p = mfcs_pipeline_create(bc, n, name, NULL, err, sizeof(err));
   CHECK(p, "%s: %s", name, err);
   return p;
}

/* MFCS_DUMP_DIR: V3D's output of a --hw case as <dir>/<sec>.<case>.<what> (raw bytes, as the GPU
 * wrote them), to study a difference to Apple's output offline */
static void
dump_v3d(const char *sec, const char *name, const char *what, const void *p, size_t n)
{
   const char *dd = getenv("MFCS_DUMP_DIR");
   if (!dd || !dd[0] || !p || !n)
      return;
   char dp[1400];
   snprintf(dp, sizeof(dp), "%s/%s.%s.%s", dd, sec, name, what);
   FILE *f = fopen(dp, "wb");
   if (f) {
      fwrite(p, 1, n, f);
      fclose(f);
   }
}

static bool run(struct mfcs_pipeline *p, const char *what, struct mfcs_bindings *b, uint32_t gx, uint32_t gy,
                uint32_t tx, uint32_t ty, const uint32_t *grid) {
    char err[512];
    const uint32_t tgs[3] = {gx, gy, 1}, tpg[3] = {tx, ty, 1};
    int ok = mfcs_dispatch(p, b, tgs, tpg, grid, err, sizeof(err));
    CHECK(ok, "%s: %s", what, err);
    return ok;
}

static uint32_t g_seed = 12345;
static uint32_t
rnd(void)
{
   g_seed = g_seed * 1103515245u + 12345u;
   return g_seed >> 8;
}

/* Metal bilinear / nearest sample of 'src' (RGBA8) at (u, v) texels, pixel
 * coordinates, address mode clamp_to_zero or repeat (normalized coords
 * already scaled by the caller). */
static void
ref_sample(const struct tex *src, float u, float v, bool linear, bool repeat, float out[4])
{
   float acc[4] = { 0, 0, 0, 0 };
   int x0, y0;
   float au = 0, av = 0;
   if (linear) {
      u -= 0.5f, v -= 0.5f;
      x0 = (int)floorf(u), y0 = (int)floorf(v);
      au = u - floorf(u), av = v - floorf(v);
   } else {
      x0 = (int)floorf(u), y0 = (int)floorf(v);
   }
   for (int j = 0; j < (linear ? 2 : 1); j++)
      for (int i = 0; i < (linear ? 2 : 1); i++) {
         int x = x0 + i, y = y0 + j;
         float wgt = linear ? (i ? au : 1 - au) * (j ? av : 1 - av) : 1.0f;
         float t[4] = { 0, 0, 0, 0 };
         if (repeat) {
            x = ((x % (int)src->w) + (int)src->w) % (int)src->w;
            y = ((y % (int)src->h) + (int)src->h) % (int)src->h;
            get_texel(src, x, y, t);
         } else if (src->fmt == 240 || src->fmt == 241 || src->fmt == 543) {
            /* Apple GPUs clamp 4:2:2 formats to the edge under clamp_to_zero (measured) */
            x = x < 0 ? 0 : x >= (int)src->w ? (int)src->w - 1 : x;
            y = y < 0 ? 0 : y >= (int)src->h ? (int)src->h - 1 : y;
            get_texel(src, x, y, t);
         } else if (x >= 0 && y >= 0 && x < (int)src->w && y < (int)src->h) {
            get_texel(src, x, y, t);
         }
         for (int c = 0; c < 4; c++)
            acc[c] += wgt * t[c];
      }
   memcpy(out, acc, sizeof(acc));
}

/* function constants ([[function_constant(i)]]) specialised by air2nir: with and without the
 * optional fc_off (is_function_constant_defined) */
static void
test_constants(const void *bc, size_t n)
{
   for (int with_off = 1; with_off >= 0; with_off--) {
      struct mf_air_constants fc;
      memset(&fc, 0, sizeof(fc));
      const float scale = 2.5f;
      const uint8_t neg = 1;
      const int32_t off = 7;
      mf_air_constant_set(&fc, 0, &scale, 4);
      mf_air_constant_set(&fc, 1, &neg, 1);
      if (with_off)
         mf_air_constant_set(&fc, 2, &off, 4);
      char err[512];
      struct mfcs_pipeline *p = mfcs_pipeline_create(bc, n, "k_fc", &fc, err, sizeof(err));
      CHECK(p, "k_fc: %s", err);
      if (!p)
         continue;
      struct mf_bo *o = mf_bo_create(&g_tdev, 64 * 4, "o");
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      b.buffers[0] = (struct mfcs_buffer){ .handle = o->handle, .va = o->offset };
      if (run(p, "k_fc", &b, 4, 1, 16, 1, NULL) && g_hw) {
         const float *of = o->map;
         int bad = 0;
         for (int i = 0; i < 64; i++)
            if (of[i] != -(float)i * scale + (with_off ? (float)off : 0.0f))
               bad++;
         CHECK(bad == 0, "k_fc (fc_off %s): %d of 64 values wrong", with_off ? "set" : "unset", bad);
         if (!bad)
            g_pass++;
      }
      mfcs_pipeline_destroy(p);
   }
}

static void
test_buffers(const void *bc, size_t n)
{
   struct mfcs_pipeline *p = make(bc, n, "k_saxpy");
   if (p) {
      const uint32_t N = 1000;
      struct mf_bo *x = mf_bo_create(&g_tdev, N * 4, "x"), *y = mf_bo_create(&g_tdev, N * 4 + 256, "y");
      float *xf = x->map, *yf = y->map, ref[1000 + 64];
      for (uint32_t i = 0; i < N + 64; i++) {
         if (i < N)
            xf[i] = (float)(rnd() % 1000) / 7.0f;
         yf[i] = (float)(rnd() % 1000) / 3.0f;
         ref[i] = i < N ? 2.5f * xf[i] + yf[i] : yf[i];
      }
      float a = 2.5f;
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      b.buffers[0] = (struct mfcs_buffer){ .bytes = &a, .bytes_len = 4 };
      b.buffers[1] = (struct mfcs_buffer){ .handle = x->handle, .va = x->offset };
      b.buffers[2] = (struct mfcs_buffer){ .handle = y->handle, .va = y->offset };
      const uint32_t grid[3] = { N, 1, 1 };
      /* dispatchThreads(1000, 64): 16 groups, the last one partly outside */
      if (run(p, "k_saxpy", &b, 16, 1, 64, 1, grid) && g_hw) {
         int bad = 0;
         for (uint32_t i = 0; i < N + 64; i++)
            if (fabsf(yf[i] - ref[i]) > 1e-3f * fabsf(ref[i]) + 1e-4f)
               bad++;
         CHECK(bad == 0, "k_saxpy: %d of %u values wrong (incl. %u guard values past the grid)", bad, N + 64, 64);
         if (!bad)
            g_pass++;
      }
      mfcs_pipeline_destroy(p);
   }

   p = make(bc, n, "k_tgrev");
   if (p) {
      const uint32_t N = 256;
      struct mf_bo *in = mf_bo_create(&g_tdev, N * 4, "in"), *out = mf_bo_create(&g_tdev, N * 4, "out");
      uint32_t *iu = in->map, *ou = out->map;
      for (uint32_t i = 0; i < N; i++)
         iu[i] = rnd(), ou[i] = 0;
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      b.buffers[0] = (struct mfcs_buffer){ .handle = in->handle, .va = in->offset };
      b.buffers[1] = (struct mfcs_buffer){ .handle = out->handle, .va = out->offset };
      CHECK(mfcs_pipeline_max_threads(p) == 1024, "k_tgrev uses threadgroup memory (coarsenable): max threads %u",
            mfcs_pipeline_max_threads(p));
      if (run(p, "k_tgrev", &b, 4, 1, 64, 1, NULL) && g_hw) {
         int bad = 0;
         for (uint32_t i = 0; i < N; i++) {
            uint32_t g = i / 64, l = i % 64;
            if (ou[i] != iu[g * 64 + 63 - l] + g * 1000u)
               bad++;
         }
         CHECK(bad == 0, "k_tgrev: %d of %u values wrong", bad, N);
         if (!bad)
            g_pass++;
      }
      /* >256 up to 1024 threads is coarsened onto 256 HW threads; >1024 must be refused */
      char err[256];
      const uint32_t tg1[3] = { 1, 1, 1 }, tp1[3] = { 32, 32, 1 }, tp2[3] = { 32, 64, 1 };
      CHECK(mfcs_dispatch(p, &b, tg1, tp1, NULL, err, sizeof(err)), "k_tgrev 32x32 coarsening failed: %s", err);
      CHECK(!mfcs_dispatch(p, &b, tg1, tp2, NULL, err, sizeof(err)), "k_tgrev 32x64 (>1024) group accepted");
      mfcs_pipeline_destroy(p);
   }
}

static void
test_textures(const void *bc, size_t n)
{
   struct mfcs_pipeline *cp = make(bc, n, "k_copy");
   if (cp) {
      CHECK(mfcs_pipeline_max_threads(cp) == 1024, "k_copy should be re-tileable");
      struct tex src, mid, dst;
      mktex(&src, 37, 23, 80);
      mktex(&mid, 37, 23, 115);
      mktex(&dst, 37, 23, 70);
      for (uint32_t y = 0; y < src.h; y++)
         for (uint32_t x = 0; x < src.w * 4; x++)
            ((uint8_t *)src.bo->map)[y * src.pitch + x] = (uint8_t)rnd();
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      bind_tex(&b, 1, &src);
      bind_tex(&b, 0, &mid);
      /* 32x32 threadgroups (CoreImage's shape), re-tiled into 32x8 V3D groups */
      bool ok = run(cp, "k_copy bgra8->rgba16f", &b, 2, 1, 32, 32, NULL);
      memset(&b, 0, sizeof(b));
      bind_tex(&b, 1, &mid);
      bind_tex(&b, 0, &dst);
      ok = run(cp, "k_copy rgba16f->rgba8", &b, 2, 1, 32, 32, NULL) && ok;
      if (ok && g_hw) {
         int bad16 = 0, bad8 = 0;
         for (uint32_t y = 0; y < src.h; y++)
            for (uint32_t x = 0; x < src.w; x++) {
               float s[4], m[4], d[4];
               get_texel(&src, (int)x, (int)y, s);
               get_texel(&mid, (int)x, (int)y, m);
               get_texel(&dst, (int)x, (int)y, d);
               for (int c = 0; c < 4; c++) {
                  if (fabsf(m[c] - (float)(_Float16)s[c]) > 1e-3f)
                     bad16++;
                  if (fabsf(d[c] - s[c]) > 0.5f / 255.0f)
                     bad8++;
               }
            }
         CHECK(bad16 == 0, "k_copy bgra8->rgba16f: %d of %u channels wrong", bad16, src.w * src.h * 4);
         CHECK(bad8 == 0, "k_copy rgba16f->rgba8 round trip: %d of %u channels wrong", bad8, src.w * src.h * 4);
         /* padding bytes past the row (pitch 192 for 37 px * 4) must be untouched */
         int pad = 0;
         for (uint32_t y = 0; y < dst.h; y++)
            for (uint32_t x = dst.w * 4; x < dst.pitch; x++)
               pad += ((uint8_t *)dst.bo->map)[y * dst.pitch + x] != 0;
         CHECK(pad == 0, "k_copy wrote %d bytes outside the texture rows", pad);
         if (!bad16 && !bad8 && !pad)
            g_pass++;
      }
      mfcs_pipeline_destroy(cp);
   }

   struct mfcs_pipeline *sp = make(bc, n, "k_sample");
   if (sp) {
      struct tex src, dst;
      mktex(&src, 16, 12, 70);
      mktex(&dst, 24, 20, 115);
      for (uint32_t y = 0; y < src.h; y++)
         for (uint32_t x = 0; x < src.w * 4; x++)
            ((uint8_t *)src.bo->map)[y * src.pitch + x] = (uint8_t)rnd();
      struct { float scale[4], origin[2]; uint32_t size[2]; } prm;
      for (int mode = 0; mode < 2; mode++) {
         /* mode 0: pixel coords, bilinear, clamp_to_zero; mode 1: normalized, nearest, repeat */
         const bool linear = mode == 0, repeat = mode == 1;
         if (mode == 0) {
            float s[4] = { 0.8f, 0.7f, 0.25f, -0.4f };
            memcpy(prm.scale, s, sizeof(s));
            prm.origin[0] = -2.0f, prm.origin[1] = -1.5f;
         } else {
            float s[4] = { 0.07f, 0.09f, 0.013f, 0.02f };
            memcpy(prm.scale, s, sizeof(s));
            prm.origin[0] = -0.3f, prm.origin[1] = 0.1f;
         }
         struct mfcs_bindings b;
         memset(&b, 0, sizeof(b));
         bind_tex(&b, 1, &src);
         bind_tex(&b, 0, &dst);
         b.buffers[0] = (struct mfcs_buffer){ .bytes = &prm, .bytes_len = sizeof(prm) };
         b.samplers[0] = (struct mfcs_sampler){ .valid = 1, .min_linear = linear, .mag_linear = linear,
                                                .addr_s = repeat ? MFCS_ADDR_REPEAT : MFCS_ADDR_CLAMP_ZERO,
                                                .addr_t = repeat ? MFCS_ADDR_REPEAT : MFCS_ADDR_CLAMP_ZERO,
                                                .normalized = mode == 1 };
         if (run(sp, mode ? "k_sample nearest/repeat/normalized" : "k_sample linear/zero/pixel", &b, 3, 3, 8, 8,
                 NULL) && g_hw) {
            int bad = 0;
            float worst = 0;
            for (uint32_t y = 0; y < dst.h; y++)
               for (uint32_t x = 0; x < dst.w; x++) {
                  float cu = prm.origin[0] + x * prm.scale[0] + prm.scale[2];
                  float cv = prm.origin[1] + y * prm.scale[1] + prm.scale[3];
                  if (mode == 1)
                     cu *= src.w, cv *= src.h;
                  float r[4], g[4];
                  ref_sample(&src, cu, cv, linear, repeat, r);
                  get_texel(&dst, (int)x, (int)y, g);
                  for (int c = 0; c < 4; c++) {
                     float e = fabsf(r[c] - g[c]);
                     if (e > worst)
                        worst = e;
                     if (e > 2.0f / 255.0f)
                        bad++;
                  }
               }
            CHECK(bad == 0, "k_sample mode %d: %d channels off by > 2/255 (worst %.4f)", mode, bad, worst);
            if (!bad)
               g_pass++;
            printf("  k_sample mode %d: worst difference to the CPU reference %.5f\n", mode, worst);
         }
      }
      mfcs_pipeline_destroy(sp);
   }

   struct mfcs_pipeline *csp = make(bc, n, "k_csample");
   if (csp) {
      struct tex src, dst;
      mktex(&src, 13, 9, 80);
      mktex(&dst, 20, 14, 70);
      for (uint32_t y = 0; y < src.h; y++)
         for (uint32_t x = 0; x < src.w * 4; x++)
            ((uint8_t *)src.bo->map)[y * src.pitch + x] = (uint8_t)rnd();
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      bind_tex(&b, 1, &src);
      bind_tex(&b, 0, &dst);
      if (run(csp, "k_csample", &b, 1, 1, 20, 14, NULL) && g_hw) {
         int bad = 0;
         float worst = 0;
         for (uint32_t y = 0; y < dst.h; y++)
            for (uint32_t x = 0; x < dst.w; x++) {
               float r[4], g[4];
               ref_sample(&src, x * 0.75f + 0.3f, y * 0.75f + 0.3f, true, false, r);
               get_texel(&dst, (int)x, (int)y, g);
               for (int c = 0; c < 4; c++) {
                  float e = fabsf(r[c] - g[c]);
                  worst = e > worst ? e : worst;
                  bad += e > 2.0f / 255.0f;
               }
            }
         CHECK(bad == 0, "k_csample: %d channels off by > 2/255 (worst %.4f)", bad, worst);
         if (!bad)
            g_pass++;
      }
      mfcs_pipeline_destroy(csp);
   }
}

/* CoreImage's stitched graphic-variant kernels: run with a plausible uniform
 * block (identity transforms, full-texture rects) and summarise the output. */
static void
test_ci(const char *dir)
{
   static const char *names[3] = {
      "ci_clampRect_premul_srgb_to_linear_unpremul_swizzle_argb",
      "ci_asgDownH_affine_nearest",
      "ci_affine_clamp_to_alpha_premul_linear_to_srgb_unpremul_asgDownV_nearest",
   };
   for (int k = 0; k < 3; k++) {
      char path[1024];
      snprintf(path, sizeof(path), "%s/%s.bc", dir, names[k]);
      size_t n;
      void *bc = read_file(path, &n);
      if (!bc) {
         printf("  (skipping %s: no %s)\n", names[k], path);
         continue;
      }
      struct mfcs_pipeline *p = make(bc, n, names[k]);
      if (p) {
         struct tex src, dst;
         mktex(&src, 60, 44, k == 0 ? 80 : 115);
         mktex(&dst, 60, 44, k == 2 ? 70 : 115);
         for (uint32_t y = 0; y < src.h; y++)
            for (uint32_t x = 0; x < src.w * src.bpp; x++)
               ((uint8_t *)src.bo->map)[y * src.pitch + x] = k == 0 ? (uint8_t)rnd() : (uint8_t)((x & 1) ? 0x38 : rnd());
         float ub[64];
         memset(ub, 0, sizeof(ub));
         ub[3] = 1.0f;                                   /* dest origin + flip flag */
         ub[4] = 0, ub[5] = 0, ub[6] = 1e6f, ub[7] = 1e6f; /* 16: early-out bounds */
         ub[20] = -1e6f, ub[21] = -1e6f, ub[22] = 2e6f, ub[23] = 2e6f; /* 80: clamp rect */
         ub[24] = 1, ub[25] = 0, ub[26] = 0;            /* 96: row 0 of the transform */
         ub[28] = 0, ub[29] = 1, ub[30] = 0;            /* 112: row 1 */
         struct mfcs_bindings b;
         memset(&b, 0, sizeof(b));
         b.buffers[0] = (struct mfcs_buffer){ .bytes = ub, .bytes_len = sizeof(ub) };
         bind_tex(&b, 0, &dst);
         bind_tex(&b, 1, &src);
         b.samplers[0] = (struct mfcs_sampler){ .valid = 1, .min_linear = k == 0, .mag_linear = k == 0,
                                                .addr_s = k == 0 ? MFCS_ADDR_CLAMP_ZERO : MFCS_ADDR_CLAMP_EDGE,
                                                .addr_t = k == 0 ? MFCS_ADDR_CLAMP_ZERO : MFCS_ADDR_CLAMP_EDGE };
         if (run(p, names[k], &b, 2, 2, 32, 32, NULL) && g_hw) {
            uint32_t nz = 0, sum = 0;
            for (uint32_t y = 0; y < dst.h; y++)
               for (uint32_t x = 0; x < dst.w * dst.bpp; x++) {
                  uint8_t v = ((uint8_t *)dst.bo->map)[y * dst.pitch + x];
                  nz += v != 0;
                  sum = sum * 31u + v;
               }
            printf("  %s: %u non-zero bytes of %u, hash %08x\n", names[k], nz, dst.w * dst.h * dst.bpp, sum);
         }
         mfcs_pipeline_destroy(p);
      }
      free(bc);
   }
}

/* GBGR422 (240, 'yuvs') / BGRG422 (241, '2vuy') sources - VideoToolbox's Metal transfer session
 * reads the camera's 4:2:2 frames this way (live: "VTMTSComputeFunction: texture 0 pixel format
 * 240 is not supported"). read() through k_copy and sample() through k_sample (linear, clamp to
 * zero = edge for 4:2:2, pixel coordinates; nearest, repeat, normalized), against the measured
 * Apple model; and a write to a 4:2:2 texture must be refused (Metal cannot write them). */
static void
test_subsampled(const void *bc, size_t n)
{
   static const uint32_t formats[] = { 240, 241, 543 };
   struct mfcs_pipeline *cp = make(bc, n, "k_copy"), *sp = make(bc, n, "k_sample");
   for (unsigned i = 0; cp && sp && i < 3; i++) {
      const uint32_t pf = formats[i];
      struct tex src, dst, smp;
      mktex(&src, 38, 22, pf);
      mktex(&dst, 38, 22, 115);
      mktex(&smp, 24, 20, 115);
      for (uint32_t y = 0; y < src.bo->size / src.pitch; y++)
         for (uint32_t x = 0; x < src.w * 2; x++)
            ((uint8_t *)src.bo->map)[y * src.pitch + x] = (uint8_t)rnd();
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      bind_tex(&b, 1, &src);
      bind_tex(&b, 0, &dst);
      char what[64];
      snprintf(what, sizeof(what), "k_copy pf %u -> rgba16f", pf);
      if (run(cp, what, &b, 2, 1, 32, 32, NULL) && g_hw) {
         int bad = 0;
         for (uint32_t y = 0; y < src.h; y++)
            for (uint32_t x = 0; x < src.w; x++) {
               float r[4], g[4];
               get_texel(&src, (int)x, (int)y, r);
               get_texel(&dst, (int)x, (int)y, g);
               for (int c = 0; c < 4; c++)
                  bad += fabsf(r[c] - g[c]) > 1.0f / 255.0f;
            }
         CHECK(!bad, "%s: %d of %u channels wrong", what, bad, src.w * src.h * 4);
         if (!bad)
            g_pass++;
      }
      struct { float scale[4], origin[2]; uint32_t size[2]; } prm;
      for (int mode = 0; mode < 2; mode++) {
         const bool linear = mode == 0, repeat = mode == 1;
         const float s0[4] = { 1.7f, 1.3f, 0.25f, -0.4f }, s1[4] = { 0.07f, 0.09f, 0.013f, 0.02f };
         memcpy(prm.scale, mode ? s1 : s0, sizeof(prm.scale));
         prm.origin[0] = mode ? -0.3f : -2.0f, prm.origin[1] = mode ? 0.1f : -1.5f;
         memset(&b, 0, sizeof(b));
         bind_tex(&b, 1, &src);
         bind_tex(&b, 0, &smp);
         b.buffers[0] = (struct mfcs_buffer){ .bytes = &prm, .bytes_len = sizeof(prm) };
         b.samplers[0] = (struct mfcs_sampler){ .valid = 1, .min_linear = linear, .mag_linear = linear,
                                                .addr_s = repeat ? MFCS_ADDR_REPEAT : MFCS_ADDR_CLAMP_ZERO,
                                                .addr_t = repeat ? MFCS_ADDR_REPEAT : MFCS_ADDR_CLAMP_ZERO,
                                                .normalized = mode == 1 };
         snprintf(what, sizeof(what), "k_sample pf %u %s", pf, mode ? "nearest/repeat" : "linear/zero");
         if (run(sp, what, &b, 3, 3, 8, 8, NULL) && g_hw) {
            int bad = 0;
            for (uint32_t y = 0; y < smp.h; y++)
               for (uint32_t x = 0; x < smp.w; x++) {
                  float cu = prm.origin[0] + x * prm.scale[0] + prm.scale[2];
                  float cv = prm.origin[1] + y * prm.scale[1] + prm.scale[3];
                  if (mode == 1)
                     cu *= src.w, cv *= src.h;
                  float r[4], g[4];
                  ref_sample(&src, cu, cv, linear, repeat, r);
                  get_texel(&smp, (int)x, (int)y, g);
                  for (int c = 0; c < 4; c++)
                     bad += fabsf(r[c] - g[c]) > 2.0f / 255.0f;
               }
            CHECK(!bad, "%s: %d of %u channels wrong", what, bad, smp.w * smp.h * 4);
            if (!bad)
               g_pass++;
         }
      }
      /* writing a 4:2:2 texture: refused at dispatch */
      memset(&b, 0, sizeof(b));
      bind_tex(&b, 1, &dst);
      bind_tex(&b, 0, &src);
      char err[512] = "";
      const uint32_t tgs[3] = { 2, 1, 1 }, tpg[3] = { 32, 32, 1 };
      const int wr = mfcs_dispatch(cp, &b, tgs, tpg, NULL, err, sizeof(err));
      CHECK(!wr && strstr(err, "cannot be written"), "k_copy into pf %u: expected a refusal, got %d (%s)", pf, wr, err);
   }
   if (cp)
      mfcs_pipeline_destroy(cp);
   if (sp)
      mfcs_pipeline_destroy(sp);
}

/* VideoToolbox's Metal transfer session, 'yuvs' (GBGR422) -> '420v' at 320x180, exactly as Apple's
 * GPU ran it on the host (tests/graphics/mfcs/vt_capture.m writes DIR/vt/: the specialised
 * VTMTSComputeFunction AIR from -[MTLFunction bitcodeData], its four argument buffers, the source
 * frame and Apple's two output planes). QuickTime's live camera fails without it (live: "texture
 * 0 pixel format 240 is not supported"). The kernel samples the 4:2:2 source (half) and writes
 * the Y' plane and the CbCr plane through R32Uint views (4 Y' or 2 CbCr pairs per texel). On V3D
 * the planes must match Apple's within 1 per byte. */
static void
test_vtmts(const char *dir)
{
   static const char *files[] = { "vt_VTMTSComputeFunction_spec.bc", "vt_buf0.bin", "vt_buf1.bin", "vt_buf2.bin",
                                  "vt_buf3.bin", "vt_src.bin", "vt_dst0.bin", "vt_dst1.bin" };
   void *d[8] = { NULL };
   size_t len[8] = { 0 };
   for (int i = 0; i < 8; i++) {
      char path[1024];
      snprintf(path, sizeof(path), "%s/vt/%s", dir, files[i]);
      d[i] = read_file(path, &len[i]);
      if (!d[i]) {
         printf("  (skipping VideoToolbox transfer: no %s)\n", path);
         goto out;
      }
   }
   const uint32_t W = 320, H = 180;
   if (len[5] != W * H * 2 || len[6] != W * H || len[7] != W * H / 2) {
      CHECK(0, "VideoToolbox vectors have unexpected sizes (%zu %zu %zu)", len[5], len[6], len[7]);
      goto out;
   }
   struct mfcs_pipeline *p = make(d[0], len[0], "VTMTSComputeFunction");
   if (!p)
      goto out;
   struct tex src, ty, tc;
   mktex(&src, W, H, 240);
   mktex(&ty, W / 4, H, 53);
   mktex(&tc, W / 4, H / 2, 53);
   for (uint32_t y = 0; y < H; y++)
      memcpy((uint8_t *)src.bo->map + y * src.pitch, (const uint8_t *)d[5] + y * W * 2, W * 2);
   struct mfcs_bindings b;
   memset(&b, 0, sizeof(b));
   for (int i = 0; i < 4; i++)
      b.buffers[i] = (struct mfcs_buffer){ .bytes = d[1 + i], .bytes_len = (uint32_t)len[1 + i] };
   bind_tex(&b, 0, &src);
   bind_tex(&b, 1, &ty);
   bind_tex(&b, 2, &tc);
   /* the sampler VideoToolbox binds (captured): linear, clamp to edge, normalized */
   b.samplers[0] = (struct mfcs_sampler){ .valid = 1, .min_linear = 1, .mag_linear = 1, .addr_s = MFCS_ADDR_CLAMP_EDGE,
                                          .addr_t = MFCS_ADDR_CLAMP_EDGE, .normalized = 1 };
   /* as VideoToolbox dispatched it: 3x3 groups of 32x32 */
   if (run(p, "VTMTSComputeFunction yuvs->420v 320x180", &b, 3, 3, 32, 32, NULL) && g_hw) {
      int bad = 0, worst = 0;
      for (int pl = 0; pl < 2; pl++) {
         const struct tex *t = pl ? &tc : &ty;
         const uint32_t rows = pl ? H / 2 : H;
         for (uint32_t y = 0; y < rows; y++)
            for (uint32_t x = 0; x < W; x++) {
               const int g = ((const uint8_t *)t->bo->map)[y * t->pitch + x];
               const int r = ((const uint8_t *)d[6 + pl])[y * W + x];
               const int e = abs(g - r);
               if (e > worst)
                  worst = e;
               if (e > 1 && bad++ < 6)
                  printf("  VT %s (%u,%u): %d, Apple %d\n", pl ? "CbCr" : "Y'", x, y, g, r);
            }
      }
      CHECK(!bad, "VTMTSComputeFunction yuvs->420v: %d bytes differ from Apple's by more than 1 (worst %d)", bad, worst);
      if (!bad)
         g_pass++;
   }
   mfcs_pipeline_destroy(p);
out:
   for (int i = 0; i < 8; i++)
      free(d[i]);
}

/* Core Animation's backdrop capture kernels ("Kbds_..." / "Kbdsd_..."): QuartzCore's
 * backdrop_capture_compute_tile_lph specialised with the function constants Core Animation
 * gives -newFunctionWithDescriptor:, with the bindings of Core Animation's own dispatch, as this
 * Mac's GPU ran them (tests/graphics/mfcs/qcbd_capture.m writes DIR/qcbd/). The constants are resolved
 * against the AIR as the plug-in does (mf_air_resolve_constants); on V3D every texture must
 * match Apple's: 8-bit formats within 2 per byte, half floats within 1/128 * (1 + |Apple|)
 * (bilinear weights are 8-bit fixed point on V3D's TMU). */
static unsigned
hexbytes(const char *h, uint8_t *out, unsigned max)
{
   unsigned n = 0;
   while (h[0] && h[1] && n < max) {
      unsigned v;
      if (sscanf(h, "%2x", &v) != 1)
         break;
      out[n++] = (uint8_t)v;
      h += 2;
   }
   return n;
}

static void
qcbd_case(const char *dir, const char *variant)
{
   char path[1024], line[512], fnname[128] = "";
   snprintf(path, sizeof(path), "%s/qcbd/%s.txt", dir, variant);
   FILE *f = fopen(path, "r");
   if (!f) {
      CHECK(0, "%s: cannot read %s", variant, path);
      return;
   }
   static char names[128][64];
   static uint8_t vbytes[128][16];
   struct mf_air_fc_value vals[128];
   int nv = 0;
   struct mfcs_bindings b;
   memset(&b, 0, sizeof(b));
   void *bufdata[MFCS_MAX_BUFFERS] = { NULL };
   struct tex tx[MFCS_MAX_TEXTURES];
   int have_tex[MFCS_MAX_TEXTURES] = { 0 }, result[MFCS_MAX_TEXTURES] = { 0 };
   uint32_t g[3] = { 0 }, t[3] = { 0 };
   int threads = 0, bad_line = 0;
   while (fgets(line, sizeof(line), f)) {
      char a[128], hx[64];
      unsigned i0, i1, i2, i3, i4;
      if (sscanf(line, "function %127s", fnname) == 1) {
      } else if (sscanf(line, "const %63s %u %63s", a, &i0, hx) == 3 && nv < 128) {
         snprintf(names[nv], sizeof(names[nv]), "%s", a);
         const unsigned n = hexbytes(hx, vbytes[nv], 16);
         vals[nv] = (struct mf_air_fc_value){ names[nv], -1, i0, n, vbytes[nv] };
         nv++;
      } else if (sscanf(line, "iconst %u %u %63s", &i1, &i0, hx) == 3 && nv < 128) {
         const unsigned n = hexbytes(hx, vbytes[nv], 16);
         vals[nv] = (struct mf_air_fc_value){ NULL, (int)i1, i0, n, vbytes[nv] };
         nv++;
      } else if (sscanf(line, "buffer %u %u", &i0, &i1) == 2 && i0 < MFCS_MAX_BUFFERS) {
         char bp[1100];
         size_t len = 0;
         snprintf(bp, sizeof(bp), "%s/qcbd/%s.b%u", dir, variant, i0);
         bufdata[i0] = read_file(bp, &len);
         if (!bufdata[i0] || len != i1) {
            bad_line = 1;
            continue;
         }
         struct mf_bo *bo = mf_bo_create(&g_tdev, (uint32_t)len, "qcbd_buf");
         memcpy(bo->map, bufdata[i0], len);
         b.buffers[i0] = (struct mfcs_buffer){ .handle = bo->handle, .va = bo->offset, .size = (uint32_t)len };
      } else if (sscanf(line, "texture %u %u %u %u %u", &i0, &i1, &i2, &i3, &i4) == 5 && i0 < MFCS_MAX_TEXTURES) {
         if (!qcbd_bpp(i3)) {
            bad_line = 1;
            continue;
         }
         mktex(&tx[i0], i1, i2, i3);
         qcbd_pattern(tx[i0].bo->map, i1, i2, tx[i0].pitch, i3, i0);
         bind_tex(&b, i0, &tx[i0]);
         have_tex[i0] = 1;
      } else if (!strncmp(line, "sampler ", 8)) {
         unsigned idx = 99, mn = 0, mg = 0, mip = 0, as = 0, at = 0, norm = 0, border = 0;
         if (sscanf(line, "sampler %u %u %u %u %u %u %u %u", &idx, &mn, &mg, &mip, &as, &at, &norm, &border) < 7)
            bad_line = 1;
         else if (idx < MFCS_MAX_SAMPLERS)
            b.samplers[idx] = (struct mfcs_sampler){ .valid = 1, .min_linear = mn == 1, .mag_linear = mg == 1,
                                                     .addr_s = (uint8_t)as, .addr_t = (uint8_t)at,
                                                     .normalized = (uint8_t)norm, .border = (uint8_t)border,
                                                     .mip = (uint8_t)mip };
      } else if (sscanf(line, "imageblock %u %u", &i0, &i1) == 2) {
         b.imageblock_width = i0;
         b.imageblock_height = i1;
      } else if (sscanf(line, "dispatch_threads %u %u %u %u %u %u", &g[0], &g[1], &g[2], &t[0], &t[1], &t[2]) == 6) {
         threads = 1;
      } else if (sscanf(line, "dispatch %u %u %u %u %u %u", &g[0], &g[1], &g[2], &t[0], &t[1], &t[2]) == 6) {
         threads = 0;
      } else if (sscanf(line, "result %u", &i0) == 1 && i0 < MFCS_MAX_TEXTURES) {
         result[i0] = 1;
      }
   }
   fclose(f);
   char bcp[1100], err[512];
   snprintf(bcp, sizeof(bcp), "%s/qcbd/%s.bc", dir, fnname);
   size_t bcn = 0;
   void *bc = read_file(bcp, &bcn);
   uint64_t set[2];
   uint8_t fcb[128][16];
   struct mfcs_pipeline *p = NULL;
   CHECK(!bad_line && bc && g[0] && t[0], "%s: incomplete capture", variant);
   if (!bad_line && bc && g[0] && t[0]) {
      if (mf_air_resolve_constants(bc, bcn, vals, nv, set, fcb, err, sizeof(err)))
         CHECK(0, "%s: constants: %s", variant, err);
      else if (!(p = mfcs_pipeline_create_raw(bc, bcn, fnname, set, (const uint8_t (*)[16])fcb, err, sizeof(err))))
         CHECK(0, "%s (%s): %s", variant, fnname, err);
   }
   if (p) {
      /* dispatchThreads: the grid in threads; the threadgroup count rounds up */
      const uint32_t groups[3] = { threads ? (g[0] + t[0] - 1) / t[0] : g[0], threads ? (g[1] + t[1] - 1) / t[1] : g[1],
                                   threads ? (g[2] + t[2] - 1) / t[2] : g[2] };
      const int ok = mfcs_dispatch(p, &b, groups, t, threads ? g : NULL, err, sizeof(err));
      CHECK(ok, "%s: %s", variant, err);
      if (ok && g_hw) {
         int bad = 0;
         float worst = 0;
         for (int i = 0; i < MFCS_MAX_TEXTURES; i++) {
            if (!result[i] || !have_tex[i])
               continue;
            char rp[1100];
            size_t rl = 0;
            snprintf(rp, sizeof(rp), "%s/qcbd/%s.t%d", dir, variant, i);
            uint8_t *ref = read_file(rp, &rl);
            const struct tex *x = &tx[i];
            if (!ref || rl != (size_t)x->w * x->h * x->bpp) {
               CHECK(0, "%s: no reference for texture %d", variant, i);
               free(ref);
               continue;
            }
            for (uint32_t y = 0; y < x->h; y++)
               for (uint32_t c = 0; c < x->w * x->bpp; c += x->fmt == 115 ? 2 : 1) {
                  const uint8_t *gp = (const uint8_t *)x->bo->map + (size_t)y * x->pitch + c, *rp8 = ref + (size_t)y * x->w * x->bpp + c;
                  float e, lim;
                  if (x->fmt == 115) {
                     _Float16 gv, rv;
                     memcpy(&gv, gp, 2);
                     memcpy(&rv, rp8, 2);
                     e = fabsf((float)gv - (float)rv);
                     lim = (1.0f + fabsf((float)rv)) / 128.0f;
                     if ((float)gv != (float)gv || (float)rv != (float)rv)
                        e = ((float)gv != (float)gv) != ((float)rv != (float)rv) ? 1e9f : 0.0f;
                  } else {
                     e = fabsf((float)*gp - (float)*rp8);
                     lim = 2.0f;
                  }
                  if (e / lim > worst)
                     worst = e / lim;
                  if (e > lim && bad++ < 6)
                     printf("  %s t%d (%u,%u) byte %u: V3D vs Apple differ by %g\n", variant, i, c / x->bpp, y, c % x->bpp, e);
               }
            free(ref);
         }
         CHECK(!bad, "%s: %d values differ from Apple's GPU beyond the tolerance (worst %.2f x tolerance)", variant, bad, worst);
         if (!bad) {
            printf("  %s: matches Apple's GPU (worst %.2f x tolerance)\n", variant, worst);
            g_pass++;
         }
      }
      mfcs_pipeline_destroy(p);
   }
   free(bc);
   for (int i = 0; i < MFCS_MAX_BUFFERS; i++)
      free(bufdata[i]);
}

static void
test_qc_backdrop(const char *dir)
{
   char qd[1024];
   snprintf(qd, sizeof(qd), "%s/qcbd", dir);
   DIR *d = opendir(qd);
   if (!d) {
      printf("  (skipping backdrop capture kernels: no %s)\n", qd);
      return;
   }
   struct dirent *e;
   int n = 0;
   while ((e = readdir(d))) {
      const size_t l = strlen(e->d_name);
      if (l > 4 && !strcmp(e->d_name + l - 4, ".txt")) {
         char v[256];
         snprintf(v, sizeof(v), "%.*s", (int)(l - 4), e->d_name);
         qcbd_case(dir, v);
         n++;
      }
   }
   closedir(d);
   CHECK(n >= 4, "backdrop capture kernels: %d captures in %s", n, qd);
}

/* -[MTLBlitCommandEncoder generateMipmapsForTexture:] as the Metal plug-in runs it: the built-in
 * kernel pectin_generate_mip (drivers/v3d71/air2v3d/runtime/mfcs_mip.metal, AIR in drivers/v3d71/air2v3d/runtime/mfcs_mip_air.h), one dispatch per
 * level from a view of the level above, all levels raster in one BO like a plug-in texture.
 * DIR/mip/ holds tests/graphics/mfcs/mip_capture.m's cases: Apple's generateMipmapsForTexture: output on
 * the build Mac (12 formats x 3 sizes, odd sizes included), which the kernel matches bit for
 * bit on Apple's GPU. With --hw every level is compared. Tolerances: Apple's texture units
 * filter with fixed-point weights (1/256 steps), the V3D kernel in fp32, so odd sizes differ
 * slightly - a CPU fp32 model of the kernel differs from Apple's levels by at most 2 units at
 * 8 bits, 3 at 10 bits, 117 at 16 bits and 0.28% for half/float, chained over all levels.
 * 3D textures (2r, the 3d_* cases): kernel pectin_generate_mip3d (AIR in drivers/v3d71/air2v3d/runtime/mfcs_mip3d_air.h),
 * each level's planes one after the other as the plug-in lays them out, one dispatch per level. */
static uint32_t
mip_bpp(uint32_t pf)
{
   switch (pf) {
   case 10: return 1;
   case 25: case 30: return 2;
   case 110: case 115: return 8;
   case 125: return 16;
   case 55: case 70: case 71: case 80: case 81: case 90: return 4;
   default: return 0;
   }
}

/* worst error / tolerance of one level, component by component; prints the first misses */
static float
mip_compare(const char *name, uint32_t level, uint32_t pf, const uint8_t *g, uint32_t gpitch, const uint8_t *r,
            uint32_t w, uint32_t h, int *bad)
{
   const uint32_t bpp = mip_bpp(pf);
   float worst = 0;
   for (uint32_t y = 0; y < h; y++)
      for (uint32_t x = 0; x < w; x++) {
         const uint8_t *gp = g + (size_t)y * gpitch + (size_t)x * bpp, *rp = r + ((size_t)y * w + x) * bpp;
         float gv[4] = { 0 }, rv[4] = { 0 }, lim[4] = { 0 };
         int n = 0, isf = 0;
         if (pf == 90) {
            uint32_t a, b;
            memcpy(&a, gp, 4);
            memcpy(&b, rp, 4);
            for (int c = 0; c < 4; c++) {
               const uint32_t m = c < 3 ? 1023u : 3u;
               gv[c] = (float)((a >> (10 * c)) & m), rv[c] = (float)((b >> (10 * c)) & m), lim[c] = c < 3 ? 4.0f : 1.0f;
            }
            n = 4;
         } else if (pf == 110) {
            for (int c = 0; c < 4; c++) {
               uint16_t a, b;
               memcpy(&a, gp + 2 * c, 2);
               memcpy(&b, rp + 2 * c, 2);
               gv[c] = a, rv[c] = b, lim[c] = 160.0f;
            }
            n = 4;
         } else if (pf == 25 || pf == 115) {
            n = pf == 25 ? 1 : 4, isf = 1;
            for (int c = 0; c < n; c++) {
               _Float16 a, b;
               memcpy(&a, gp + 2 * c, 2);
               memcpy(&b, rp + 2 * c, 2);
               gv[c] = (float)a, rv[c] = (float)b;
            }
         } else if (pf == 55 || pf == 125) {
            n = pf == 55 ? 1 : 4, isf = 1;
            memcpy(gv, gp, 4 * (size_t)n);
            memcpy(rv, rp, 4 * (size_t)n);
         } else {
            n = (int)bpp;
            for (int c = 0; c < n; c++)
               gv[c] = gp[c], rv[c] = rp[c], lim[c] = 3.0f;
         }
         for (int c = 0; c < n; c++) {
            if (isf)
               lim[c] = 4e-3f * (1.0f + fabsf(rv[c]));
            const float e = gv[c] == gv[c] ? fabsf(gv[c] - rv[c]) : 1e9f;
            if (e / lim[c] > worst)
               worst = e / lim[c];
            if (e > lim[c] && (*bad)++ < 6)
               printf("  %s level %u (%u,%u).%d: V3D %g, Apple %g\n", name, level, x, y, c, gv[c], rv[c]);
         }
      }
   return worst;
}

static void
mip_case(const char *dir, const char *name, struct mfcs_pipeline *p)
{
   char path[1100];
   snprintf(path, sizeof(path), "%s/mip/%s.txt", dir, name);
   FILE *f = fopen(path, "r");
   unsigned pf = 0, W = 0, H = 0, levels = 0;
   const int got = f ? fscanf(f, "texture %u %u %u %u", &pf, &W, &H, &levels) : 0;
   if (f)
      fclose(f);
   const uint32_t bpp = mip_bpp(pf);
   CHECK(got == 4 && bpp && W && H && levels >= 2 && levels <= MFCS_MAX_LEVELS, "%s: bad case file", name);
   if (got != 4 || !bpp || !W || !H || levels < 2 || levels > MFCS_MAX_LEVELS)
      return;
   uint32_t off[MFCS_MAX_LEVELS], pitch[MFCS_MAX_LEVELS], lw[MFCS_MAX_LEVELS], lh[MFCS_MAX_LEVELS], total = 0;
   for (unsigned l = 0; l < levels; l++) {
      lw[l] = W >> l ? W >> l : 1;
      lh[l] = H >> l ? H >> l : 1;
      pitch[l] = (lw[l] * bpp + 63u) & ~63u;
      off[l] = total;
      total += (pitch[l] * lh[l] + 255u) & ~255u;
   }
   struct mf_bo *bo = mf_bo_create(&g_tdev, total, "mip_tex");
   memset(bo->map, 0, total);
   snprintf(path, sizeof(path), "%s/mip/%s.l0", dir, name);
   size_t n = 0;
   uint8_t *l0 = read_file(path, &n);
   CHECK(l0 && n == (size_t)W * H * bpp, "%s: no level 0 contents", name);
   if (!l0 || n != (size_t)W * H * bpp) {
      free(l0);
      return;
   }
   for (unsigned y = 0; y < H; y++)
      memcpy((uint8_t *)bo->map + (size_t)y * pitch[0], l0 + (size_t)y * W * bpp, (size_t)W * bpp);
   free(l0);
   struct mfcs_bindings b;
   memset(&b, 0, sizeof(b));
   b.samplers[0] = (struct mfcs_sampler){ .valid = 1, .min_linear = 1, .mag_linear = 1, .addr_s = MFCS_ADDR_CLAMP_EDGE,
                                          .addr_t = MFCS_ADDR_CLAMP_EDGE, .normalized = 1 };
   char err[512];
   int ok = 1;
   for (unsigned l = 1; l < levels && ok; l++) {
      b.textures[0] = (struct mfcs_texture){ .handle = bo->handle, .va = bo->offset, .offset = off[l - 1], .width = lw[l - 1],
                                             .height = lh[l - 1], .pitch = pitch[l - 1], .pixel_format = pf };
      b.textures[1] = (struct mfcs_texture){ .handle = bo->handle, .va = bo->offset, .offset = off[l], .width = lw[l],
                                             .height = lh[l], .pitch = pitch[l], .pixel_format = pf };
      const uint32_t tg[3] = { 8, 8, 1 }, grid[3] = { lw[l], lh[l], 1 };
      const uint32_t groups[3] = { (lw[l] + 7) / 8, (lh[l] + 7) / 8, 1 };
      ok = mfcs_dispatch(p, &b, groups, tg, grid, err, sizeof(err));
      CHECK(ok, "%s level %u: %s", name, l, err);
   }
   if (ok && g_hw) {
      int bad = 0;
      float worst = 0;
      for (unsigned l = 1; l < levels; l++) {
         snprintf(path, sizeof(path), "%s/mip/%s.l%u", dir, name, l);
         uint8_t *ref = read_file(path, &n);
         if (!ref || n != (size_t)lw[l] * lh[l] * bpp) {
            CHECK(0, "%s: no reference for level %u", name, l);
            free(ref);
            continue;
         }
         const float wl = mip_compare(name, l, pf, (const uint8_t *)bo->map + off[l], pitch[l], ref, lw[l], lh[l], &bad);
         {
            char lv[16];
            snprintf(lv, sizeof(lv), "l%u", l);   /* rows padded to pitch[l] */
            dump_v3d("mip", name, lv, (const uint8_t *)bo->map + off[l], (size_t)pitch[l] * lh[l]);
         }
         if (wl > worst)
            worst = wl;
         free(ref);
      }
      CHECK(!bad, "%s: %d values differ from Apple's generateMipmapsForTexture: beyond the tolerance (worst %.2f x)", name,
            bad, worst);
      if (!bad) {
         printf("  %s: %u levels match Apple's GPU (worst %.2f x tolerance)\n", name, levels - 1, worst);
         g_pass++;
      }
   }
}

/* a 3D case (2r): "texture3d <pf> <w> <h> <d> <levels>"; per level its planes one after the other
 * (rows 64-byte aligned, levels 256-byte aligned), each level's dispatch from a one-level 3D view
 * of the level above, like the plug-in's generateMipmapsForTexture: */
static void
mip_case3d(const char *dir, const char *name, struct mfcs_pipeline *p)
{
   char path[1100];
   snprintf(path, sizeof(path), "%s/mip/%s.txt", dir, name);
   FILE *f = fopen(path, "r");
   unsigned pf = 0, W = 0, H = 0, D = 0, levels = 0;
   const int got = f ? fscanf(f, "texture3d %u %u %u %u %u", &pf, &W, &H, &D, &levels) : 0;
   if (f)
      fclose(f);
   const uint32_t bpp = mip_bpp(pf);
   const int good = got == 5 && bpp && W && H && D && levels >= 2 && levels <= MFCS_MAX_LEVELS;
   CHECK(good, "%s: bad case file", name);
   if (!good)
      return;
   uint32_t off[MFCS_MAX_LEVELS], pitch[MFCS_MAX_LEVELS], lw[MFCS_MAX_LEVELS], lh[MFCS_MAX_LEVELS], ld[MFCS_MAX_LEVELS];
   uint32_t total = 0;
   for (unsigned l = 0; l < levels; l++) {
      lw[l] = W >> l ? W >> l : 1;
      lh[l] = H >> l ? H >> l : 1;
      ld[l] = D >> l ? D >> l : 1;
      pitch[l] = (lw[l] * bpp + 63u) & ~63u;
      off[l] = total;
      total += (pitch[l] * lh[l] * ld[l] + 255u) & ~255u;
   }
   struct mf_bo *bo = mf_bo_create(&g_tdev, total, "mip3d_tex");
   memset(bo->map, 0, total);
   snprintf(path, sizeof(path), "%s/mip/%s.l0", dir, name);
   size_t n = 0;
   uint8_t *l0 = read_file(path, &n);
   CHECK(l0 && n == (size_t)W * H * D * bpp, "%s: no level 0 contents", name);
   if (!l0 || n != (size_t)W * H * D * bpp) {
      free(l0);
      mf_bo_destroy(&g_tdev, bo);
      return;
   }
   for (unsigned r = 0; r < H * D; r++)
      memcpy((uint8_t *)bo->map + (size_t)r * pitch[0], l0 + (size_t)r * W * bpp, (size_t)W * bpp);
   free(l0);
   struct mfcs_bindings b;
   memset(&b, 0, sizeof(b));
   b.samplers[0] = (struct mfcs_sampler){ .valid = 1, .min_linear = 1, .mag_linear = 1, .addr_s = MFCS_ADDR_CLAMP_EDGE,
                                          .addr_t = MFCS_ADDR_CLAMP_EDGE, .addr_r = MFCS_ADDR_CLAMP_EDGE, .normalized = 1 };
   char err[512];
   int ok = 1;
   for (unsigned l = 1; l < levels && ok; l++) {
      b.textures[0] = (struct mfcs_texture){ .handle = bo->handle, .va = bo->offset, .offset = off[l - 1], .width = lw[l - 1],
                                             .height = lh[l - 1], .pitch = pitch[l - 1], .pixel_format = pf,
                                             .kind = MFCS_TEX_3D, .layers = ld[l - 1] };
      b.textures[1] = (struct mfcs_texture){ .handle = bo->handle, .va = bo->offset, .offset = off[l], .width = lw[l],
                                             .height = lh[l], .pitch = pitch[l], .pixel_format = pf,
                                             .kind = MFCS_TEX_3D, .layers = ld[l] };
      const uint32_t tg[3] = { 4, 4, 4 }, grid[3] = { lw[l], lh[l], ld[l] };
      const uint32_t groups[3] = { (lw[l] + 3) / 4, (lh[l] + 3) / 4, (ld[l] + 3) / 4 };
      ok = mfcs_dispatch(p, &b, groups, tg, grid, err, sizeof(err));
      CHECK(ok, "%s level %u: %s", name, l, err);
   }
   if (ok && g_hw) {
      int bad = 0;
      float worst = 0;
      for (unsigned l = 1; l < levels; l++) {
         snprintf(path, sizeof(path), "%s/mip/%s.l%u", dir, name, l);
         uint8_t *ref = read_file(path, &n);
         if (!ref || n != (size_t)lw[l] * lh[l] * ld[l] * bpp) {
            CHECK(0, "%s: no reference for level %u", name, l);
            free(ref);
            continue;
         }
         /* the planes as one image ld times as tall */
         const float wl = mip_compare(name, l, pf, (const uint8_t *)bo->map + off[l], pitch[l], ref, lw[l], lh[l] * ld[l], &bad);
         if (wl > worst)
            worst = wl;
         free(ref);
      }
      CHECK(!bad, "%s: %d values differ from Apple's generateMipmapsForTexture: beyond the tolerance (worst %.2f x)", name,
            bad, worst);
      if (!bad) {
         printf("  %s: %u levels match Apple's GPU (worst %.2f x tolerance)\n", name, levels - 1, worst);
         g_pass++;
      }
   }
   mf_bo_destroy(&g_tdev, bo);
}

static void
test_generate_mip(const char *dir)
{
   char md[1024], err[512];
   snprintf(md, sizeof(md), "%s/mip", dir);
   DIR *d = opendir(md);
   if (!d) {
      printf("  (skipping generateMipmapsForTexture: no %s)\n", md);
      return;
   }
   struct mfcs_pipeline *p = mfcs_pipeline_create(kMfcsMipAir, sizeof(kMfcsMipAir), MFCS_MIP_KERNEL, NULL, err, sizeof(err));
   CHECK(p, MFCS_MIP_KERNEL ": %s", err);
   mfcs_pipeline_set_exact_sampling(p, 1u << 0);   /* as the plug-in does (2z8): levels feed levels */
   struct mfcs_pipeline *p3 = mfcs_pipeline_create(kMfcsMip3DAir, sizeof(kMfcsMip3DAir), MFCS_MIP3D_KERNEL, NULL, err, sizeof(err));
   CHECK(p3, MFCS_MIP3D_KERNEL ": %s", err);
   struct dirent *e;
   int n = 0, n3 = 0;
   while (p && p3 && (e = readdir(d))) {
      const size_t l = strlen(e->d_name);
      if (l > 4 && !strcmp(e->d_name + l - 4, ".txt")) {
         char v[256];
         snprintf(v, sizeof(v), "%.*s", (int)(l - 4), e->d_name);
         if (!strncmp(v, "3d_", 3)) {
            mip_case3d(dir, v, p3);
            n3++;
         } else {
            mip_case(dir, v, p);
            n++;
         }
      }
   }
   closedir(d);
   if (p)
      mfcs_pipeline_destroy(p);
   if (p3)
      mfcs_pipeline_destroy(p3);
   CHECK(!p || !p3 || (n >= 12 && n3 >= 12), "generateMipmapsForTexture: %d 2D and %d 3D cases in %s", n, n3, md);
   printf("  generateMipmapsForTexture: %d 2D and %d 3D cases run%s\n", n, n3, g_hw ? "" : " (their levels are compared with --hw)");
}

/* -[MTLBlitCommandEncoder fillBuffer:range:value:] as the Metal plug-in runs it: the built-in
 * kernel pectin_fill_buffer (drivers/v3d71/air2v3d/runtime/mfcs_fill_buffer.metal, AIR in drivers/v3d71/air2v3d/runtime/mfcs_fill_buffer_air.h; on
 * Apple's GPU it writes the same bytes as Apple's fillBuffer, tests/graphics/mfcs/fill_check.m). The
 * buffer is bound at the word holding the first byte, like the plug-in does; with --hw the
 * whole BO is compared with a memset of the range (the bytes around it must be untouched). */
static void
test_fill_buffer(void)
{
   char err[512];
   struct mfcs_pipeline *p = mfcs_pipeline_create(kMfcsFillAir, sizeof(kMfcsFillAir), MFCS_FILL_KERNEL, NULL, err, sizeof(err));
   CHECK(p, MFCS_FILL_KERNEL ": %s", err);
   if (!p)
      return;
   static const uint32_t locs[] = { 0, 1, 2, 3, 4, 5, 7, 64, 4093 };
   static const uint32_t lens[] = { 1, 2, 3, 4, 5, 7, 8, 9, 63, 64, 65, 1000, 4096, 100003 };
   int cases = 0, bad_cases = 0;
   for (unsigned li = 0; li < sizeof(locs) / sizeof(locs[0]); li++)
      for (unsigned ni = 0; ni < sizeof(lens) / sizeof(lens[0]); ni++) {
         const uint32_t loc = locs[li], len = lens[ni], size = loc + len + 64;
         const uint8_t v = (uint8_t)(0xa5 ^ (li * 16 + ni));
         struct mf_bo *bo = mf_bo_create(&g_tdev, size, "fill_buf");
         uint8_t *ref = malloc(size);
         for (uint32_t i = 0; i < size; i++)
            ((uint8_t *)bo->map)[i] = ref[i] = (uint8_t)(i * 7 + 1);
         memset(ref + loc, v, len);
         const uint32_t prm[4] = { loc & 3u, len, v * 0x01010101u, 0 };
         struct mfcs_bindings b;
         memset(&b, 0, sizeof(b));
         b.buffers[0] = (struct mfcs_buffer){ .handle = bo->handle, .va = bo->offset, .offset = loc & ~3u, .size = size - (loc & ~3u) };
         b.buffers[1] = (struct mfcs_buffer){ .bytes = prm, .bytes_len = sizeof(prm) };
         const uint32_t words = ((loc & 3u) + len + 3u) / 4u, tg[3] = { 64, 1, 1 }, grid[3] = { words, 1, 1 };
         const uint32_t groups[3] = { (words + 63u) / 64u, 1, 1 };
         const int ok = mfcs_dispatch(p, &b, groups, tg, grid, err, sizeof(err));
         CHECK(ok, "fill %u+%u: %s", loc, len, err);
         cases++;
         if (ok && g_hw && memcmp(bo->map, ref, size)) {
            uint32_t i = 0;
            while (((uint8_t *)bo->map)[i] == ref[i])
               i++;
            CHECK(0, "fill %u+%u: byte %u is 0x%02x, expected 0x%02x", loc, len, i, ((uint8_t *)bo->map)[i], ref[i]);
            bad_cases++;
         }
         free(ref);
         mf_bo_destroy(&g_tdev, bo);   /* the kernel's BO table (2048) is shared with every GPU client */
      }
   mfcs_pipeline_destroy(p);
   if (g_hw && !bad_cases) {
      printf("  fillBuffer: %d ranges exact on V3D\n", cases);
      g_pass++;
   }
}

/* The Metal plug-in's blit copies (-copyFromBuffer:...toBuffer:, and texture to texture / buffer /
 * from buffer: its textures are raster memory) as it runs them: the built-in kernel
 * pectin_copy_bytes (drivers/v3d71/air2v3d/runtime/mfcs_copy_bytes.metal, AIR in drivers/v3d71/air2v3d/runtime/mfcs_copy_bytes_air.h; on Apple's GPU
 * it writes the same bytes as Apple's blits, tests/graphics/mfcs/copy_check.m) copying rows of bytes, each
 * side bound at the word of its first byte. With --hw the whole destination BO is compared with
 * the rows copied on the CPU (the bytes around them must be untouched). */
static int
copy_case(struct mfcs_pipeline *p, uint32_t d_off, uint32_t d_pitch, uint32_t s_off, uint32_t s_pitch,
          uint32_t row_bytes, uint32_t rows, int *bad)
{
   char err[512];
   const uint32_t dsize = d_off + (rows - 1) * d_pitch + row_bytes + 37, ssize = s_off + (rows - 1) * s_pitch + row_bytes + 29;
   struct mf_bo *dbo = mf_bo_create(&g_tdev, dsize, "copy_dst"), *sbo = mf_bo_create(&g_tdev, ssize, "copy_src");
   uint8_t *ref = malloc(dsize);
   for (uint32_t i = 0; i < dsize; i++)
      ((uint8_t *)dbo->map)[i] = ref[i] = (uint8_t)(i * 13 + 5);
   for (uint32_t i = 0; i < ssize; i++)
      ((uint8_t *)sbo->map)[i] = (uint8_t)(i * 7 + 1 + (i >> 8));
   for (uint32_t r = 0; r < rows; r++)
      memcpy(ref + d_off + r * d_pitch, (uint8_t *)sbo->map + s_off + r * s_pitch, row_bytes);
   const uint32_t words = (3 + row_bytes + 3) / 4;
   const uint32_t prm[8] = { d_off & 3u, s_off & 3u, row_bytes, rows, d_pitch, s_pitch, words, 0 };
   struct mfcs_bindings b;
   memset(&b, 0, sizeof(b));
   b.buffers[0] = (struct mfcs_buffer){ .handle = dbo->handle, .va = dbo->offset, .offset = d_off & ~3u, .size = dsize - (d_off & ~3u) };
   b.buffers[1] = (struct mfcs_buffer){ .handle = sbo->handle, .va = sbo->offset, .offset = s_off & ~3u, .size = ssize - (s_off & ~3u) };
   b.buffers[2] = (struct mfcs_buffer){ .bytes = prm, .bytes_len = sizeof(prm) };
   const uint32_t tg[3] = { 64, 1, 1 }, grid[3] = { words, rows, 1 }, groups[3] = { (words + 63u) / 64u, rows, 1 };
   const int ok = mfcs_dispatch(p, &b, groups, tg, grid, err, sizeof(err));
   CHECK(ok, "copy %u rows of %u bytes (%u/%u -> %u/%u): %s", rows, row_bytes, s_off, s_pitch, d_off, d_pitch, err);
   if (ok && g_hw && memcmp(dbo->map, ref, dsize)) {
      uint32_t i = 0;
      while (((uint8_t *)dbo->map)[i] == ref[i])
         i++;
      CHECK(0, "copy %u rows of %u bytes (%u/%u -> %u/%u): byte %u is 0x%02x, expected 0x%02x", rows, row_bytes, s_off,
            s_pitch, d_off, d_pitch, i, ((uint8_t *)dbo->map)[i], ref[i]);
      /* what the destination holds instead (2z11 Pi sweep: once, the first two small copies were
       * wrong - one byte read as 0, one never written): untouched, zero, or partly copied */
      uint32_t ndiff = 0, nuntouched = 0, nzero = 0;
      for (uint32_t k = 0; k < dsize; k++) {
         const uint8_t got = ((uint8_t *)dbo->map)[k];
         if (got == ref[k])
            continue;
         ndiff++;
         nuntouched += got == (uint8_t)(k * 13 + 5);
         nzero += got == 0;
      }
      printf("  copy %u bytes: %u bytes differ, %u still hold the destination's old value, %u are 0\n", row_bytes, ndiff,
             nuntouched, nzero);
      ++*bad;
   }
   free(ref);
   mf_bo_destroy(&g_tdev, dbo);   /* the kernel's BO table (2048) is shared with every GPU client */
   mf_bo_destroy(&g_tdev, sbo);
   return ok;
}

static void
test_copy_bytes(void)
{
   char err[512];
   struct mfcs_pipeline *p = mfcs_pipeline_create(kMfcsCopyAir, sizeof(kMfcsCopyAir), MFCS_COPY_KERNEL, NULL, err, sizeof(err));
   CHECK(p, MFCS_COPY_KERNEL ": %s", err);
   if (!p)
      return;
   static const uint32_t soffs[] = { 0, 1, 2, 3, 5 }, doffs[] = { 0, 1, 2, 3, 6 };
   static const uint32_t sizes[] = { 1, 2, 3, 4, 5, 9, 65, 4097 };
   int cases = 0, bad = 0;
   for (unsigned si = 0; si < 5; si++)
      for (unsigned di = 0; di < 5; di++)
         for (unsigned zi = 0; zi < sizeof(sizes) / sizeof(sizes[0]); zi++)
            cases += copy_case(p, doffs[di], 0, soffs[si], 0, sizes[zi], 1, &bad);
   /* rows: a texture region (pitches 256 / 148), rows sharing words (3 bytes apart), odd pitches */
   static const uint32_t rows2d[][6] = { /* d_off, d_pitch, s_off, s_pitch, row_bytes, rows */
      { 20, 256, 0, 148, 148, 21 }, { 0, 3, 2, 3, 3, 40 }, { 3, 37, 1, 50, 33, 13 }, { 2, 7, 4, 64, 5, 9 },
      { 1, 1, 0, 2, 1, 100 }, { 6, 4, 5, 6, 4, 31 } };
   for (unsigned k = 0; k < sizeof(rows2d) / sizeof(rows2d[0]); k++)
      cases += copy_case(p, rows2d[k][0], rows2d[k][1], rows2d[k][2], rows2d[k][3], rows2d[k][4], rows2d[k][5], &bad);
   mfcs_pipeline_destroy(p);
   if (g_hw && !bad) {
      printf("  blit copies: %d copies exact on V3D\n", cases);
      g_pass++;
   }
}

/* QuartzCore's tile functions (tile_*: kernels on the render pass's tile memory, an implicit
 * imageblock) as the Metal plug-in runs them for -dispatchThreadsPerTile:: render target 0 in memory
 * at texture slot MFCS_TILE_RT_SLOT(0) = 15, one threadgroup per 32x32 tile (imageblock size = the
 * tile), 32-wide SIMD-groups emulated (tile_simd_blur_*, tile_average_luma). DIR/tile/ holds
 * tests/graphics/mfcs/tile_capture.m's AIR of all 13 and Apple's GPU's output in the cases of
 * tests/graphics/mfcs/tile_cases.h; with --hw they are compared (within Apple's half-precision rounding).
 * Apple's thread order in a tile is tile_thread()'s (tests/graphics/mfcs/tile_simdmap.m). */
static float
tile_h2f(uint16_t h)
{
   _Float16 f;
   memcpy(&f, &h, 2);
   return (float)f;
}

static void
test_tile_kernels(const char *dir)
{
   char path[1100], err[512];
   int made = 0, same = 0;
   uint16_t *att0 = malloc(TILE_W * TILE_H * 8), *src = malloc((TILE_W + 64) * (TILE_H + 64) * 8);
   tile_pattern(att0, TILE_W, TILE_H, 0);
   tile_pattern(src, TILE_W + 64, TILE_H + 64, 1);
   for (unsigned k = 0; k < TILE_NCASES; k++) {
      const struct tile_case *tc = &k_tile_cases[k];
      size_t n = 0;
      snprintf(path, sizeof(path), "%s/tile/%s.bc", dir, tc->name);
      void *bc = read_file(path, &n);
      if (!bc) {
         printf("  (skipping tile functions: no %s)\n", path);
         break;
      }
      struct mfcs_pipeline *p = mfcs_pipeline_create(bc, n, tc->name, NULL, err, sizeof(err));
      CHECK(p && mfcs_pipeline_tile_rt_mask(p) == 1u, "%s: %s", tc->name, p ? "no tile render target" : err);
      free(bc);
      if (!p)
         continue;
      made++;
      unsigned ow, oh;
      tile_out_size(tc, &ow, &oh);
      struct mf_bo *att = mf_bo_create(&g_tdev, TILE_W * TILE_H * 8, "tile_att");
      struct mf_bo *out = mf_bo_create(&g_tdev, ow * oh * 8, "tile_out");
      struct mf_bo *dst = mf_bo_create(&g_tdev, TILE_LUMA_SLOTS * 8, "tile_dst");
      memcpy(att->map, att0, TILE_W * TILE_H * 8);
      if (tc->kind == TILE_BLUR)
         memcpy(out->map, src, ow * oh * 8);
      else
         memset(out->map, 0, ow * oh * 8);
      for (unsigned i = 0; i < TILE_LUMA_SLOTS * 2; i++)
         ((float *)dst->map)[i] = -1.0f;
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      b.textures[MFCS_TILE_RT_SLOT(0)] = (struct mfcs_texture){ .handle = att->handle, .va = att->offset, .width = TILE_W,
                                                                .height = TILE_H, .pitch = TILE_W * 8, .pixel_format = 115 };
      b.imageblock_width = b.imageblock_height = TILE_SIZE;
      const _Float16 edr = (_Float16)1.5f;
      const uint16_t off[2] = { 3, 5 };
      uint8_t uni[12] = { 0 };
      _Float16 w[32];
      const uint16_t sz[4] = { TILE_W - 6, TILE_H - 4, 3, 0 };
      if (tc->kind != TILE_LUMA)
         b.textures[0] = (struct mfcs_texture){ .handle = out->handle, .va = out->offset, .width = ow, .height = oh,
                                                .pitch = ow * 8, .pixel_format = 115 };
      if (tc->kind == TILE_DOWNSAMPLE) {
         b.buffers[9] = (struct mfcs_buffer){ .bytes = off, .bytes_len = 4 };
         b.buffers[6] = (struct mfcs_buffer){ .bytes = &edr, .bytes_len = 2 };
      } else if (tc->kind == TILE_BLUR) {
         const uint16_t so[2] = { 2, 3 }, fo[2] = { tc->horizontal ? 32 : 0, tc->horizontal ? 0 : 32 };
         const uint16_t hz = (uint16_t)tc->horizontal;
         memcpy(uni, so, 4);
         memcpy(uni + 4, fo, 4);
         memcpy(uni + 8, &hz, 2);
         memcpy(uni + 10, &edr, 2);
         for (unsigned i = 0; i < tc->n; i++)
            w[i] = tile_weight(i, tc->n);
         b.buffers[0] = (struct mfcs_buffer){ .bytes = uni, .bytes_len = sizeof(uni) };
         b.buffers[1] = (struct mfcs_buffer){ .bytes = w, .bytes_len = tc->n * 2 };
      } else {
         b.buffers[0] = (struct mfcs_buffer){ .bytes = sz, .bytes_len = 8 };
         b.buffers[2] = (struct mfcs_buffer){ .handle = dst->handle, .va = dst->offset, .size = TILE_LUMA_SLOTS * 8 };
      }
      const uint32_t groups[3] = { TILE_W / TILE_SIZE, TILE_H / TILE_SIZE, 1 }, tg[3] = { tc->tx, tc->ty, 1 };
      const int ok = mfcs_dispatch(p, &b, groups, tg, NULL, err, sizeof(err));
      CHECK(ok, "%s: dispatch: %s", tc->name, err);
      if (ok && g_hw) {
         snprintf(path, sizeof(path), "%s/tile/%s.ref", dir, tc->name);
         size_t rl = 0;
         void *ref = read_file(path, &rl);
         const void *got = tc->kind == TILE_DOWNSAMPLE ? out->map : tc->kind == TILE_BLUR ? att->map : dst->map;
         const size_t want = tc->kind == TILE_DOWNSAMPLE ? (size_t)ow * oh * 8
                             : tc->kind == TILE_BLUR      ? (size_t)TILE_W * TILE_H * 8
                                                          : (size_t)TILE_LUMA_SLOTS * 8;
         const unsigned nv = (unsigned)(want / (tc->kind == TILE_LUMA ? 4 : 2));
         dump_v3d("tile", tc->name, "out", got, want);
         /* Apple's GPU computes in half precision: each of a blur's taps rounds the sum (2^-11
          * relative); the luminance sums are floats added in another order */
#define tol(r) (tc->kind == TILE_LUMA ? 1e-3f + 1e-3f * fabsf(r) \
                : tc->kind == TILE_BLUR ? 1e-3f + (float)(tc->n + 2) * 4.8828125e-4f * fmaxf(fabsf(r), 1.0f) \
                                        : 1e-3f + 2e-3f * fabsf(r))
         int bad = 0;
         float worst = 0;
         for (unsigned i = 0; ref && rl == want && i < nv; i++) {
            const float a = tc->kind == TILE_LUMA ? ((const float *)got)[i] : tile_h2f(((const uint16_t *)got)[i]);
            const float r = tc->kind == TILE_LUMA ? ((const float *)ref)[i] : tile_h2f(((const uint16_t *)ref)[i]);
            const float e = fabsf(a - r);
            if (e > worst)
               worst = e;
            if (e > tol(r) && bad++ < 4)
               printf("  %s value %u: V3D %g, Apple %g\n", tc->name, i, a, r);
         }
#undef tol
         CHECK(ref && rl == want && !bad, "%s: %d values differ from Apple's GPU", tc->name, bad);
         if (ref && rl == want && !bad) {
            printf("  %s: matches Apple's GPU (worst difference %g)\n", tc->name, worst);
            same++;
         }
         free(ref);
      }
      mf_bo_destroy(&g_tdev, att);
      mf_bo_destroy(&g_tdev, out);
      mf_bo_destroy(&g_tdev, dst);
      mfcs_pipeline_destroy(p);
   }
   free(att0);
   free(src);
   printf("  tile functions: %d of %u translated%s\n", made, (unsigned)TILE_NCASES,
          g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw && same == (int)TILE_NCASES)
      printf("  tile functions: all match Apple's GPU\n");
}

/* A render pipeline whose AIR is not specialised, with function constants - how WindowServer's
 * QuartzCore pipelines reach mfrp: each stage's values (by name or index, of every kind) are
 * resolved against that function's own declarations (mf_air_resolve_constants: undeclared ones
 * ignored, a required one missing is an error) and handed to mfrp_pipeline_create. DIR/rpfc/
 * holds tests/graphics/mfcs/rpfc_capture.m's configurations as Apple's GPU drew them (tests/graphics/mfcs/rpfc.metal);
 * with --hw the 64x64 RGBA8 target is compared (each byte within 2). */
static int
rpfc_load(const char *path, struct mf_air_fc_value *vals, char names[][64], uint8_t bytes[][16], int max)
{
   FILE *f = fopen(path, "r");
   if (!f)
      return -1;
   char line[256], a[64], hx[64];
   unsigned idx, dt;
   int n = 0;
   while (n < max && fgets(line, sizeof(line), f)) {
      if (sscanf(line, "const %63s %u %63s", a, &dt, hx) == 3) {
         snprintf(names[n], 64, "%s", a);
         vals[n] = (struct mf_air_fc_value){ names[n], -1, dt, hexbytes(hx, bytes[n], 16), bytes[n] };
         n++;
      } else if (sscanf(line, "iconst %u %u %63s", &idx, &dt, hx) == 3) {
         vals[n] = (struct mf_air_fc_value){ NULL, (int)idx, dt, hexbytes(hx, bytes[n], 16), bytes[n] };
         n++;
      }
   }
   fclose(f);
   return n;
}

static void
test_rp_fc(const char *dir)
{
   char path[1100], err[512];
   size_t vn = 0, fn = 0;
   snprintf(path, sizeof(path), "%s/rpfc/rpfc_vert.bc", dir);
   void *vbc = read_file(path, &vn);
   snprintf(path, sizeof(path), "%s/rpfc/rpfc_frag.bc", dir);
   void *fbc = read_file(path, &fn);
   if (!vbc || !fbc) {
      printf("  (skipping render pipeline function constants: no %s/rpfc)\n", dir);
      free(vbc);
      free(fbc);
      return;
   }
   static const char *cfgs[] = { "rpfc_a", "rpfc_b", "rpfc_c" };
   for (unsigned k = 0; k < sizeof(cfgs) / sizeof(cfgs[0]); k++) {
      static char names[16][64];
      static uint8_t bytes[16][16];
      struct mf_air_fc_value vals[16];
      snprintf(path, sizeof(path), "%s/rpfc/%s.txt", dir, cfgs[k]);
      const int nv = rpfc_load(path, vals, names, bytes, 16);
      CHECK(nv > 0, "%s: no constants in %s", cfgs[k], path);
      if (nv <= 0)
         continue;
      if (k == 0) {
         /* without fc_tint (required by the fragment function): an error naming it */
         struct mf_air_fc_value less[16];
         int nl = 0;
         for (int i = 0; i < nv; i++)
            if (!vals[i].name || strcmp(vals[i].name, "fc_tint"))
               less[nl++] = vals[i];
         uint64_t set[2];
         uint8_t fcb[128][16];
         err[0] = 0;
         CHECK(mf_air_resolve_constants(fbc, fn, less, nl, set, fcb, err, sizeof(err)) && strstr(err, "fc_tint"),
               "%s: a missing required constant is not reported (%s)", cfgs[k], err);
      }
      static struct mfcs_constants c[2];
      int ok = 1;
      for (int s = 0; s < 2 && ok; s++) {
         if (mf_air_resolve_constants(s ? fbc : vbc, s ? fn : vn, vals, nv, c[s].set, c[s].bytes, err, sizeof(err))) {
            CHECK(0, "%s %s: %s", cfgs[k], s ? "fragment" : "vertex", err);
            ok = 0;
         }
      }
      if (!ok)
         continue;
      /* the vertex function declares only fc_flip: the other values are not its constants */
      CHECK(c[0].set[0] == (1ull << 3) && !c[0].set[1], "%s: vertex constants %llx %llx", cfgs[k],
            (unsigned long long)c[0].set[0], (unsigned long long)c[0].set[1]);
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      d.vs_bitcode = vbc; d.vs_size = vn; d.vs_name = "rpfc_vert"; d.vs_constants = &c[0];
      d.fs_bitcode = fbc; d.fs_size = fn; d.fs_name = "rpfc_frag"; d.fs_constants = &c[1];
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = 70, .write_mask = 15 };
      struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
      CHECK(p, "%s: %s", cfgs[k], err);
      if (!p)
         continue;
      struct mf_bo *bo = mf_bo_create(&g_tdev, 64 * 256, "rpfc_rt");
      memset(bo->map, 0, 64 * 256);
      struct mfrp_pass_desc pd;
      memset(&pd, 0, sizeof(pd));
      pd.width = pd.height = 64;
      pd.color[0] = (struct mfrp_attachment){ .pixel_format = 70, .handle = bo->handle, .va = bo->offset, .width = 64,
                                              .height = 64, .pitch = 256, .load = 1, .store = 1 };
      struct mfrp_draw_state st;
      memset(&st, 0, sizeof(st));
      st.pipeline = p;
      st.viewport[2] = st.viewport[3] = 64;
      st.viewport[5] = 1;
      st.depth_compare = 7;
      struct mfrp_draw dr = { .primitive = 4, .vertex_count = 4, .instance_count = 1 };
      struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
      uint64_t us;
      if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
         mfrp_pass_abort(ps);
         ps = NULL;
      }
      const int good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
      CHECK(good, "%s: draw: %s", cfgs[k], err);
      if (good && g_hw) {
         snprintf(path, sizeof(path), "%s/rpfc/%s.ref", dir, cfgs[k]);
         size_t rl = 0;
         uint8_t *ref = read_file(path, &rl);
         int bad = 0, worst = 0;
         for (unsigned i = 0; ref && rl == 64 * 256 && i < 64 * 256; i++) {
            const int e = abs((int)((uint8_t *)bo->map)[i] - (int)ref[i]);
            if (e > worst)
               worst = e;
            if (e > 2 && bad++ < 4)
               printf("  %s (%u,%u).%u: V3D %u, Apple %u\n", cfgs[k], (i / 4) % 64, i / 256, i % 4, ((uint8_t *)bo->map)[i], ref[i]);
         }
         CHECK(ref && rl == 64 * 256 && !bad, "%s: %d bytes differ from Apple's GPU (worst %d)", cfgs[k], bad, worst);
         if (ref && !bad) {
            printf("  %s: matches Apple's GPU (worst %d)\n", cfgs[k], worst);
            g_pass++;
         }
         free(ref);
      }
      mfrp_pipeline_destroy(p);
   }
   free(vbc);
   free(fbc);
}

/* WindowServer's pipeline creation storm (2z5; DIR/wss/: a subset of the qcrp replays - cases.txt,
 * their .txt and the library AIR). Live 2z4 made 85 distinct QuartzCore pipelines at boot, each
 * translated from the AIR on WindowServer's thread inside newRenderPipelineState (seconds per
 * fixed_frag_lph_cpf specialisation on the Pi) and compiled on four threads at once, and the
 * switches did not stop the queue. The plug-in now makes WindowServer's pipelines with
 * defer_translation and one compile thread. Here every pipeline is made that way twice (Core
 * Animation making the same one again), and:
 *   - a creation returns without translating, the second returns the same pipeline;
 *   - mfrp_cancel_background drops every queued job: nothing more starts (at most the one running
 *     finishes), and the pipelines are queued again by mfrp_draw_ready;
 *   - once the queue drains, each distinct pipeline was translated once and each of its variants
 *     compiled once (draw_ready polls during and after add nothing), on one compile thread;
 *   - memory: the footprint per kept pipeline, and no growth from a second create / compile /
 *     destroy round (printed; checked against generous bounds). */
struct qcrp_air { char name[96]; void *bc; size_t size; };

static uint64_t
wss_footprint(uint64_t *peak)
{
   task_vm_info_data_t vi;
   mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
   if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n) != KERN_SUCCESS)
      return 0;
   if (peak)
      *peak = vi.ledger_phys_footprint_peak;
   return vi.phys_footprint;
}

static double
wss_now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

struct wss_case {
   char name[128];
   struct mfrp_pipeline_desc d;
   struct mfcs_constants c[2];
   char vbase[96], fbase[96];
   struct mfrp_draw_state st;
   struct mfrp_pipeline *p, *p2;
};

static int
wss_load(const char *dir, struct wss_case *k, struct qcrp_air *cache, int *ncache, char *err, size_t err_size)
{
   char path[1200], line[512], a[128], hx[64];
   snprintf(path, sizeof(path), "%s/wss/%s.txt", dir, k->name);
   FILE *f = fopen(path, "r");
   if (!f) {
      snprintf(err, err_size, "no %s", path);
      return 0;
   }
   static char names[2][80][64];
   static uint8_t bytes[2][80][16];
   struct mf_air_fc_value vals[2][80];
   int nv[2] = { 0, 0 };
   char vspec[96], fspec[96];
   memset(&k->d, 0, sizeof(k->d));
   memset(&k->st, 0, sizeof(k->st));
   k->d.rasterization_enabled = 1;
   k->d.sample_count = 1;
   k->st.depth_compare = 7;
   unsigned i0, i1, i2, i3, i4, i5, i6, i7, i8, dt, idx;
   while (fgets(line, sizeof(line), f)) {
      if ((line[0] == 'v' || line[0] == 'f') && line[1] == ' ') {
         sscanf(line + 2, "%95s %95s", line[0] == 'v' ? k->vbase : k->fbase, line[0] == 'v' ? vspec : fspec);
      } else if ((line[0] == 'v' || line[0] == 'f') && sscanf(line + 1, "const %63s %u %63s", a, &dt, hx) == 3) {
         const int s = line[0] == 'f';
         if (nv[s] < 80) {
            snprintf(names[s][nv[s]], 64, "%s", a);
            vals[s][nv[s]] = (struct mf_air_fc_value){ names[s][nv[s]], -1, dt, hexbytes(hx, bytes[s][nv[s]], 16), bytes[s][nv[s]] };
            nv[s]++;
         }
      } else if ((line[0] == 'v' || line[0] == 'f') && sscanf(line + 1, "iconst %u %u %63s", &idx, &dt, hx) == 3) {
         const int s = line[0] == 'f';
         if (nv[s] < 80) {
            vals[s][nv[s]] = (struct mf_air_fc_value){ NULL, (int)idx, dt, hexbytes(hx, bytes[s][nv[s]], 16), bytes[s][nv[s]] };
            nv[s]++;
         }
      } else if (sscanf(line, "color %u %u %u %u %u %u %u %u %u", &i0, &i1, &i2, &i3, &i4, &i5, &i6, &i7, &i8) == 9) {
         k->d.color[0] = (struct mfrp_color_desc){ .pixel_format = i0, .blend = (uint8_t)i1, .src_rgb = (uint8_t)i2,
                                                   .dst_rgb = (uint8_t)i3, .op_rgb = (uint8_t)i4, .src_a = (uint8_t)i5,
                                                   .dst_a = (uint8_t)i6, .op_a = (uint8_t)i7, .write_mask = (uint8_t)i8 };
      } else if (sscanf(line, "attr %u %u %u %u", &i0, &i1, &i2, &i3) == 4 && i0 < MFRP_MAX_ATTRS) {
         k->d.has_vertex_desc = 1;
         k->d.attr[i0] = (struct mfrp_vertex_attr){ (uint8_t)i1, (uint8_t)i3, i2 };
      } else if (sscanf(line, "layout %u %u %u %u", &i0, &i1, &i2, &i3) == 4 && i0 < MFCS_MAX_BUFFERS) {
         k->d.has_vertex_desc = 1;
         k->d.layout[i0] = (struct mfrp_vertex_layout){ i1, (uint8_t)i2, i3 };
      } else if (sscanf(line, "ftex %u %u %u %u %u %u", &i0, &i1, &i2, &i3, &i4, &i5) == 6 && i0 < MFCS_MAX_TEXTURES) {
         /* the draw's texture as its key sees it (no memory: draw_ready only) */
         k->st.fs.textures[i0] = (struct mfcs_texture){ .handle = 1, .va = 1, .width = i1, .height = i2,
                                                       .pitch = i1 * qcrp_bpp(i3), .pixel_format = i3,
                                                       .kind = (uint8_t)(i4 == 7 ? MFCS_TEX_3D : MFCS_TEX_2D),
                                                       .layers = i5 ? i5 : 1 };
      } else if (sscanf(line, "fsamp %u %u %u %u %u %u %u %u", &i0, &i1, &i2, &i3, &i4, &i5, &i6, &i7) == 8 &&
                 i0 < MFCS_MAX_SAMPLERS) {
         if (sscanf(line, "fsamp %*u %*u %*u %*u %*u %*u %*u %*u %u", &i8) != 1)
            i8 = i5;
         k->st.fs.samplers[i0] = (struct mfcs_sampler){ .valid = 1, .min_linear = (uint8_t)(i1 == 1), .mag_linear = (uint8_t)(i2 == 1),
                                                       .addr_s = (uint8_t)i4, .addr_t = (uint8_t)i5, .normalized = (uint8_t)i6,
                                                       .border = (uint8_t)i7, .mip = (uint8_t)i3, .addr_r = (uint8_t)i8 };
      }
   }
   fclose(f);
   /* the library AIR: the copies in DIR/wss */
   const struct qcrp_air *va = NULL, *fa = NULL;
   for (int pass = 0; pass < 2; pass++) {
      const char *nm = pass ? k->fbase : k->vbase;
      const struct qcrp_air *r = NULL;
      for (int i = 0; i < *ncache; i++)
         if (!strcmp(cache[i].name, nm))
            r = &cache[i];
      if (!r && *ncache < 16) {
         snprintf(path, sizeof(path), "%s/wss/%s.bc", dir, nm);
         struct qcrp_air *c = &cache[*ncache];
         c->bc = read_file(path, &c->size);
         if (c->bc) {
            snprintf(c->name, sizeof(c->name), "%s", nm);
            (*ncache)++;
            r = c;
         }
      }
      if (pass)
         fa = r;
      else
         va = r;
   }
   if (!va || !fa) {
      snprintf(err, err_size, "no AIR for %s / %s", k->vbase, k->fbase);
      return 0;
   }
   for (int s = 0; s < 2; s++) {
      const struct qcrp_air *ar = s ? fa : va;
      if (mf_air_resolve_constants(ar->bc, ar->size, vals[s], nv[s], k->c[s].set, k->c[s].bytes, err, err_size))
         return 0;
   }
   k->d.vs_bitcode = va->bc; k->d.vs_size = va->size; k->d.vs_name = k->vbase;
   k->d.fs_bitcode = fa->bc; k->d.fs_size = fa->size; k->d.fs_name = k->fbase;
   k->d.vs_constants = (k->c[0].set[0] | k->c[0].set[1]) ? &k->c[0] : NULL;
   k->d.fs_constants = (k->c[1].set[0] | k->c[1].set[1]) ? &k->c[1] : NULL;
   k->d.defer_translation = 1;
   return 1;
}

/* polls draw_ready for every pipeline until each is ready or refused (and the queue is empty);
 * returns the number ready, -1 on timeout */
static int
wss_drain(struct wss_case *k, int n, int *refused, double timeout_ms)
{
   const double t0 = wss_now_ms();
   char err[512];
   for (;;) {
      int ready = 0, bad = 0;
      for (int i = 0; i < n; i++) {
         k[i].st.pipeline = k[i].p;
         const int r = mfrp_draw_ready(&k[i].st, err, sizeof(err));
         ready += r == 1;
         bad += r < 0;
      }
      uint32_t q = 0;
      mfrp_debug_counts(NULL, NULL, &q, NULL);
      if (ready + bad == n && !q) {
         *refused = bad;
         return ready;
      }
      if (wss_now_ms() - t0 > timeout_ms)
         return -1;
      const struct timespec ts = { 0, 50 * 1000 * 1000 };
      nanosleep(&ts, NULL);
   }
}

static void
test_ws_storm(const char *dir)
{
   char path[1100], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/wss/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping WindowServer pipeline creation storm: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   static struct wss_case k[160];
   static struct qcrp_air cache[16];
   int ncache = 0, n = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn && n < 160; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      snprintf(k[n].name, sizeof(k[n].name), "%s", cn);
      if (!wss_load(dir, &k[n], cache, &ncache, err, sizeof(err))) {
         CHECK(0, "wss %s: %s", cn, err);
         continue;
      }
      n++;
   }
   free(list);
   if (!n)
      return;
   mfrp_set_compile_threads(1);   /* as the plug-in sets it in WindowServer */
   uint64_t t_0, c_0, t_1, c_1;
   uint32_t q, threads;
   mfrp_debug_counts(&t_0, &c_0, &q, &threads);
   const uint64_t f0 = wss_footprint(NULL);
   if (getenv("MF_TEST_APP_CREATE")) {
      double begin = wss_now_ms();
      int built = 0;
      for (int i = 0; i < n; i++) {
         k[i].d.defer_translation = 0;
         k[i].p = mfrp_pipeline_create(&k[i].d, err, sizeof(err));
         CHECK(k[i].p, "app %s: %s", k[i].name, err);
         if (!k[i].p)
            break;
         built++;
      }
      mfrp_debug_counts(&t_1, &c_1, &q, &threads);
      printf("app %d PSOs in %.1f ms, %.1f -> %.1f MiB, %llu compiles, %u queued\n",
             built, wss_now_ms()-begin, f0/1048576., wss_footprint(NULL)/1048576.,
             (unsigned long long)(c_1-c_0), q);
      CHECK(c_1 == c_0 && !q, "unused app variants compiled");
      if (built) {
         int bad = 0;
         begin = wss_now_ms();
         int first = wss_drain(k, 1, &bad, 60000.);
         mfrp_debug_counts(NULL, &c_1, &q, NULL);
         CHECK(first == 1 && c_1 == c_0+1, "first variant failed or compiled more than once");
         printf("first variant ready after %.1f ms (50 ms polling)\n", wss_now_ms()-begin);
      }
      for (int i = 0; i < built; i++)
         mfrp_pipeline_destroy(k[i].p);
      mfrp_set_compile_threads(0);
      return;
   }
   /* round 1: make every pipeline twice, then cancel the queue at once */
   double worst_create = 0;
   for (int i = 0; i < n; i++) {
      for (int rep = 0; rep < 2; rep++) {
         const double c0 = wss_now_ms();
         struct mfrp_pipeline *p = mfrp_pipeline_create(&k[i].d, err, sizeof(err));
         const double dt = wss_now_ms() - c0;
         if (dt > worst_create)
            worst_create = dt;
         CHECK(p, "wss %s: %s", k[i].name, err);
         if (rep)
            k[i].p2 = p;
         else
            k[i].p = p;
      }
      CHECK(k[i].p && k[i].p == k[i].p2, "wss %s: the same description made a second pipeline", k[i].name);
   }
   const unsigned dropped = mfrp_cancel_background();
   mfrp_debug_counts(&t_1, &c_1, &q, NULL);
   printf("  wss: %d pipelines made twice (slowest creation %.2f ms); cancelled at once: %u of %d translations "
          "dropped, %llu started\n", n, worst_create, dropped, n, (unsigned long long)(t_1 - t_0));
   const char *te = getenv("MFRP_COMPILE_THREADS");
   const unsigned tl = te && atoi(te) > 0 ? (unsigned)atoi(te) : 1;
   CHECK(worst_create < 50.0, "wss: a deferred creation took %.1f ms (it translated?)", worst_create);
   CHECK(q == 0 && dropped + (unsigned)(t_1 - t_0) >= (unsigned)n - tl && t_1 - t_0 <= tl,
         "wss: cancel left %u queued, dropped %u, %llu translations started", q, dropped, (unsigned long long)(t_1 - t_0));
   /* what was running finishes; nothing else starts */
   for (int w = 0; w < 600; w++) {
      int any = 0;
      uint64_t t2;
      mfrp_debug_counts(&t2, NULL, &q, NULL);
      const struct timespec ts = { 0, 100 * 1000 * 1000 };
      nanosleep(&ts, NULL);
      uint64_t t3;
      mfrp_debug_counts(&t3, NULL, NULL, NULL);
      any = t3 != t2;
      if (!any && w > 20)
         break;
   }
   uint64_t t_2, c_2;
   mfrp_debug_counts(&t_2, &c_2, &q, NULL);
   CHECK(t_2 - t_0 <= tl && q == 0, "wss: %llu translations ran after the cancel (at most the running ones may)",
         (unsigned long long)(t_2 - t_0));
   /* draw_ready queues them again; drain */
   const double d0 = wss_now_ms();
   int refused = 0;
   const int ready = wss_drain(k, n, &refused, 3600e3);
   const double drain_ms = wss_now_ms() - d0;
   uint64_t t_3, c_3;
   mfrp_debug_counts(&t_3, &c_3, &q, &threads);
   uint32_t variants = 0;
   for (int i = 0; i < n; i++)
      variants += mfrp_debug_pipeline_state(k[i].p, NULL);
   printf("  wss: drained in %.1f s: %d ready, %d refused; %llu translations, %llu compiles, %u variants compiled, "
          "%u compile thread(s)\n", drain_ms / 1e3, ready, refused, (unsigned long long)(t_3 - t_0),
          (unsigned long long)(c_3 - c_0), variants, threads);
   CHECK(ready >= 0, "wss: the queue did not drain");
   CHECK(t_3 - t_0 == (uint64_t)n, "wss: %llu translations for %d distinct pipelines", (unsigned long long)(t_3 - t_0), n);
   CHECK(c_3 - c_0 == variants, "wss: %llu compiles for %u variants (a variant compiled twice)",
         (unsigned long long)(c_3 - c_0), variants);
   CHECK(threads <= tl, "wss: %u compile threads (limit %u)", threads, tl);
   /* polls after: nothing new */
   int dummy;
   wss_drain(k, n, &dummy, 60e3);
   wss_drain(k, n, &dummy, 60e3);
   uint64_t t_4, c_4;
   mfrp_debug_counts(&t_4, &c_4, NULL, NULL);
   CHECK(t_4 == t_3 && c_4 == c_3, "wss: draw_ready polls after the drain translated / compiled again");
   uint64_t peak = 0;
   const uint64_t f1 = wss_footprint(&peak);
   for (int i = 0; i < n; i++) {
      mfrp_pipeline_destroy(k[i].p);
      mfrp_pipeline_destroy(k[i].p2);
   }
   const uint64_t f2 = wss_footprint(NULL);
   /* round 2: the same again (no cancel): memory must come back to where round 1 left it */
   for (int i = 0; i < n; i++)
      k[i].p = mfrp_pipeline_create(&k[i].d, err, sizeof(err));
   wss_drain(k, n, &refused, 3600e3);
   const uint64_t f3 = wss_footprint(NULL);
   for (int i = 0; i < n; i++)
      mfrp_pipeline_destroy(k[i].p);
   const uint64_t f4 = wss_footprint(NULL);
   const double mb = 1024.0 * 1024.0;
   printf("  wss: footprint %.1f MB before, %.1f MB with the %d pipelines compiled (%.2f MB each), %.1f MB after "
          "destroying them; round 2: %.1f MB compiled, %.1f MB destroyed; peak %.1f MB\n", f0 / mb, f1 / mb, n,
          (f1 > f0 ? (f1 - f0) / mb : 0) / n, f2 / mb, f3 / mb, f4 / mb, peak / mb);
   CHECK(f1 < f0 || (f1 - f0) / mb / n < 24.0, "wss: %.1f MB per kept pipeline", (f1 - f0) / mb / n);
   CHECK(f4 < f2 || (f4 - f2) / mb < 16.0, "wss: %.1f MB more after a second create / compile / destroy round",
         (f4 - f2) / mb);
   mfrp_set_compile_threads(0);
   for (int i = 0; i < ncache; i++)
      free(cache[i].bc);
   g_pass++;
}

/* WindowServer's QuartzCore render pipelines through mfrp, as the plug-in runs them from the
 * AIR (2m): DIR/qcrp/ holds tests/graphics/mfcs/qcrp_capture.m's replays - Core Animation's own draws on
 * this Mac (vertex data, uniforms, samplers, viewport, scissor as Core Animation encoded them),
 * each pipeline specialised as the Pi's WindowServer specialises it (the Pi's logged constants
 * and colour state, tests/graphics/mfcs/qcrp_pi_constants.txt), and the rest of the Pi's fixed_frag
 * pipelines on recorded draws of the same vertex function. The unspecialised library AIR gets
 * the constants through mf_air_resolve_constants, the target and textures generated contents
 * (qcrp_pattern). Offline: every pipeline is made and its draw encoded; a pipeline mfrp refuses
 * is listed with the reason. With --hw the target is compared with Apple's GPU: 8-bit channels
 * within 3, half-float channels within 4e-3 + 4e-3 * |Apple| (both GPUs evaluate the half
 * precision shaders in their own order). */

static const struct qcrp_air *
qcrp_air(const char *dir, const char *name, struct qcrp_air *cache, int *ncache)
{
   for (int i = 0; i < *ncache; i++)
      if (!strcmp(cache[i].name, name))
         return &cache[i];
   if (*ncache >= 16)
      return NULL;
   char path[1200];
   snprintf(path, sizeof(path), "%s/qcrp/%s.bc", dir, name);
   struct qcrp_air *a = &cache[*ncache];
   a->bc = read_file(path, &a->size);
   if (!a->bc)
      return NULL;
   snprintf(a->name, sizeof(a->name), "%s", name);
   (*ncache)++;
   return a;
}

static float
qcrp_half(const uint8_t *p)
{
   _Float16 h;
   memcpy(&h, p, 2);
   return (float)h;
}

/* Core Animation's "Color" blend (fixed_frag_lph_cpf, fc_blend_function 56: SetLum and ClipColor
 * of the destination's luminance onto the source, both unpremultiplied with a 1e-4 floor), as its
 * specialised AIR computes it, but in double precision: the exact result the shader's half
 * arithmetic approximates. Inputs are the half values the shader reads (2z15). */
static void
qcrp_color_blend_exact(const double src[4], const double dst[4], double out[4])
{
   const double w[3] = { (double)(_Float16)0.3f, (double)(_Float16)0.59f, (double)(_Float16)0.11f };
   const double sa = src[3], da = dst[3], msa = fmax(sa, (double)(_Float16)1e-4f), mda = fmax(da, (double)(_Float16)1e-4f);
   double s[3], d[3], c[3];
   for (int i = 0; i < 3; i++) {
      s[i] = src[i] / msa;
      d[i] = dst[i] / mda;
   }
   const double ld = d[0] * w[0] + d[1] * w[1] + d[2] * w[2], ls = s[0] * w[0] + s[1] * w[1] + s[2] * w[2], dl = ld - ls;
   for (int i = 0; i < 3; i++)
      c[i] = s[i] + dl;
   const double l = c[0] * w[0] + c[1] * w[1] + c[2] * w[2];
   const double n = fmin(c[0], fmin(c[1], c[2])), x = fmax(c[0], fmax(c[1], c[2]));
   if (x > 1 || n < 0) {
      const double floor = (double)(_Float16)1e-4f;
      const double k = dl < 0 ? l / fmax(l - n, floor) : (1 - l) / fmax(x - l, floor);
      for (int i = 0; i < 3; i++)
         c[i] = k * (c[i] - l) + l;
   }
   for (int i = 0; i < 4; i++)
      out[i] = (1 - sa) * dst[i] + (1 - da) * src[i];
   for (int i = 0; i < 3; i++)
      out[i] += c[i] * (sa * da);
   out[3] = fmin(fmax(out[3] + sa * da, 0), 1);
}

static void
test_qc_render(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/qcrp/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping QuartzCore render pipelines: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   static struct qcrp_air cache[16];
   int ncache = 0, ncases = 0, made = 0, same = 0, refused = 0, blank = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/qcrp/%s.txt", dir, cn);
      FILE *f = fopen(path, "r");
      CHECK(f, "%s: no %s", cn, path);
      if (!f)
         continue;
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      static char vbase[96], fbase[96], vspec[96], fspec[96];
      static char names[2][80][64];
      static uint8_t bytes[2][80][16];
      struct mf_air_fc_value vals[2][80];
      int nv[2] = { 0, 0 };
      uint32_t tw = 0, th = 0, tpf = 0;
      struct mfrp_draw_state st;
      memset(&st, 0, sizeof(st));
      st.depth_compare = 7;
      struct mfrp_draw dr;
      memset(&dr, 0, sizeof(dr));
      struct mf_bo *bos[80];
      int nbo = 0;
      struct { unsigned slot, w, h, pf, type, depth; } tex[16];
      int ntex = 0, linear8 = 0, any_linear = 0, target_premul = 0;
      long changed = -1;
      char line[512], a[128], hx[64];
      unsigned i0, i1, i2, i3, i4, i5, i6, i7, i8;
      double vp[6];
      int bad_line = 0;
      while (fgets(line, sizeof(line), f)) {
         unsigned dt, idx;
         if ((line[0] == 'v' || line[0] == 'f') && line[1] == ' ') {
            if (sscanf(line + 2, "%95s %95s", line[0] == 'v' ? vbase : fbase, line[0] == 'v' ? vspec : fspec) != 2)
               bad_line = 1;
         } else if ((line[0] == 'v' || line[0] == 'f') && sscanf(line + 1, "const %63s %u %63s", a, &dt, hx) == 3) {
            const int s = line[0] == 'f';
            if (nv[s] < 80) {
               snprintf(names[s][nv[s]], 64, "%s", a);
               vals[s][nv[s]] = (struct mf_air_fc_value){ names[s][nv[s]], -1, dt, hexbytes(hx, bytes[s][nv[s]], 16), bytes[s][nv[s]] };
               nv[s]++;
            }
         } else if ((line[0] == 'v' || line[0] == 'f') && sscanf(line + 1, "iconst %u %u %63s", &idx, &dt, hx) == 3) {
            const int s = line[0] == 'f';
            if (nv[s] < 80) {
               vals[s][nv[s]] = (struct mf_air_fc_value){ NULL, (int)idx, dt, hexbytes(hx, bytes[s][nv[s]], 16), bytes[s][nv[s]] };
               nv[s]++;
            }
         } else if (sscanf(line, "color %u %u %u %u %u %u %u %u %u", &i0, &i1, &i2, &i3, &i4, &i5, &i6, &i7, &i8) == 9) {
            d.color[0] = (struct mfrp_color_desc){ .pixel_format = i0, .blend = (uint8_t)i1, .src_rgb = (uint8_t)i2,
                                                   .dst_rgb = (uint8_t)i3, .op_rgb = (uint8_t)i4, .src_a = (uint8_t)i5,
                                                   .dst_a = (uint8_t)i6, .op_a = (uint8_t)i7, .write_mask = (uint8_t)i8 };
         } else if (sscanf(line, "attr %u %u %u %u", &i0, &i1, &i2, &i3) == 4 && i0 < MFRP_MAX_ATTRS) {
            d.has_vertex_desc = 1;
            d.attr[i0] = (struct mfrp_vertex_attr){ (uint8_t)i1, (uint8_t)i3, i2 };
         } else if (sscanf(line, "layout %u %u %u %u", &i0, &i1, &i2, &i3) == 4 && i0 < MFCS_MAX_BUFFERS) {
            d.has_vertex_desc = 1;
            d.layout[i0] = (struct mfrp_vertex_layout){ i1, (uint8_t)i2, i3 };
         } else if (!strncmp(line, "target_premul", 13)) {
            target_premul = 1;
         } else if (sscanf(line, "target %u %u %u", &tw, &th, &tpf) == 3) {
         } else if (sscanf(line, "viewport %lf %lf %lf %lf %lf %lf", &vp[0], &vp[1], &vp[2], &vp[3], &vp[4], &vp[5]) == 6) {
            memcpy(st.viewport, vp, sizeof(vp));
         } else if (sscanf(line, "scissor %u %u %u %u", &i0, &i1, &i2, &i3) == 4) {
            st.has_scissor = 1;
            st.scissor[0] = i0; st.scissor[1] = i1; st.scissor[2] = i2; st.scissor[3] = i3;
         } else if (sscanf(line, "cull %u %u", &i0, &i1) == 2) {
            st.cull_mode = (uint8_t)i0;
            st.winding = (uint8_t)i1;
         } else if ((sscanf(line, "vbuf %u %u", &i0, &i1) == 2 || sscanf(line, "fbuf %u %u", &i0, &i1) == 2) &&
                    i0 < MFCS_MAX_BUFFERS && nbo < 80) {
            const int s = line[0] == 'f';
            snprintf(path, sizeof(path), "%s/qcrp/%s.%s%u", dir, cn, s ? "fb" : "vb", i0);
            size_t n = 0;
            uint8_t *b = read_file(path, &n);
            if (!b || n != i1) { bad_line = 1; free(b); break; }
            struct mf_bo *bo = mf_bo_create(&g_tdev, (uint32_t)((n + 255) & ~(size_t)255), "qcrp_buf");
            memcpy(bo->map, b, n);
            free(b);
            bos[nbo++] = bo;
            struct mfrp_stage_bindings *sb = s ? &st.fs : &st.vs;
            sb->buffers[i0] = (struct mfcs_buffer){ .handle = bo->handle, .va = bo->offset, .size = (uint32_t)n };
         } else if (sscanf(line, "ftex %u %u %u %u %u %u", &i0, &i1, &i2, &i3, &i4, &i5) == 6 && ntex < 16) {
            tex[ntex].slot = i0; tex[ntex].w = i1; tex[ntex].h = i2; tex[ntex].pf = i3; tex[ntex].type = i4; tex[ntex].depth = i5;
            ntex++;
            if (i3 == 70 || i3 == 71 || i3 == 80 || i3 == 81)   /* RGBA8 / BGRA8 unorm (and sRGB) */
               linear8 |= 1;
         } else if (sscanf(line, "fsamp %u %u %u %u %u %u %u %u", &i0, &i1, &i2, &i3, &i4, &i5, &i6, &i7) == 8 &&
                    i0 < MFCS_MAX_SAMPLERS) {
            if (sscanf(line, "fsamp %*u %*u %*u %*u %*u %*u %*u %*u %u", &i8) != 1)
               i8 = i5;   /* r address mode (recorded with 3D textures) */
            any_linear |= i1 == 1 || i2 == 1;
            st.fs.samplers[i0] = (struct mfcs_sampler){ .valid = 1, .min_linear = (uint8_t)(i1 == 1), .mag_linear = (uint8_t)(i2 == 1),
                                                       .addr_s = (uint8_t)i4, .addr_t = (uint8_t)i5, .normalized = (uint8_t)i6,
                                                       .border = (uint8_t)i7, .mip = (uint8_t)i3, .addr_r = (uint8_t)i8 };
         } else if (sscanf(line, "draw %u %u %u %u", &i0, &i1, &i2, &i3) == 4) {
            dr = (struct mfrp_draw){ .primitive = (uint8_t)i0, .vertex_start = i1, .vertex_count = i2, .instance_count = i3 };
         } else if (sscanf(line, "drawindexed %u %u %u %u", &i0, &i1, &i2, &i3) == 4 && nbo < 80) {
            snprintf(path, sizeof(path), "%s/qcrp/%s.ix", dir, cn);
            size_t n = 0;
            uint8_t *b = read_file(path, &n);
            if (!b) { bad_line = 1; break; }
            struct mf_bo *bo = mf_bo_create(&g_tdev, (uint32_t)((n + 255) & ~(size_t)255), "qcrp_ix");
            memcpy(bo->map, b, n);
            free(b);
            bos[nbo++] = bo;
            dr = (struct mfrp_draw){ .primitive = (uint8_t)i0, .vertex_count = i1, .instance_count = i3, .indexed = 1,
                                     .index_type = (uint8_t)(i2 == 1), .index = { .handle = bo->handle, .va = bo->offset } };
         } else if (sscanf(line, "changed %ld", &changed) == 1) {
         }
      }
      fclose(f);
      CHECK(!bad_line && tw && th && qcrp_bpp(tpf), "%s: incomplete replay description", cn);
      if (bad_line || !tw || !th || !qcrp_bpp(tpf)) {
         for (int i = 0; i < nbo; i++) mf_bo_destroy(&g_tdev, bos[i]);
         continue;
      }
      const struct qcrp_air *va = qcrp_air(dir, vbase, cache, &ncache), *fa = qcrp_air(dir, fbase, cache, &ncache);
      CHECK(va && fa, "%s: no AIR for %s / %s", cn, vbase, fbase);
      static struct mfcs_constants c[2];
      int ok = va && fa;
      for (int s = 0; s < 2 && ok; s++) {
         const struct qcrp_air *ar = s ? fa : va;
         if (mf_air_resolve_constants(ar->bc, ar->size, vals[s], nv[s], c[s].set, c[s].bytes, err, sizeof(err))) {
            CHECK(0, "%s %s constants: %s", cn, s ? "fragment" : "vertex", err);
            ok = 0;
         }
      }
      struct mfrp_pipeline *p = NULL;
      if (ok) {
         d.vs_bitcode = va->bc; d.vs_size = va->size; d.vs_name = vbase;
         d.vs_constants = (c[0].set[0] | c[0].set[1]) ? &c[0] : NULL;
         d.fs_bitcode = fa->bc; d.fs_size = fa->size; d.fs_name = fbase;
         d.fs_constants = (c[1].set[0] | c[1].set[1]) ? &c[1] : NULL;
         p = mfrp_pipeline_create(&d, err, sizeof(err));
         if (!p) {
            printf("  %s: not translated: %s\n", cn, err);
            refused++;
         }
      }
      struct mf_bo *texbo[16] = { 0 };
      for (int t = 0; p && t < ntex; t++) {
         /* 2D textures and 3D ones (Core Animation's colour cubes: depth slices one after the other) */
         const int is3d = tex[t].type == 7;
         if ((tex[t].type != 2 && !is3d) || tex[t].slot >= MFCS_MAX_TEXTURES) {
            snprintf(err, sizeof(err), "texture %u of type %u (%ux%ux%u)", tex[t].slot, tex[t].type, tex[t].w, tex[t].h, tex[t].depth);
            printf("  %s: not translated: %s\n", cn, err);
            refused++;
            mfrp_pipeline_destroy(p);
            p = NULL;
            break;
         }
         const uint32_t pitch = tex[t].w * qcrp_bpp(tex[t].pf), nd = is3d && tex[t].depth ? tex[t].depth : 1;
         texbo[t] = mf_bo_create(&g_tdev, (pitch * tex[t].h * nd + 255) & ~255u, "qcrp_tex");
         qcrp_pattern(texbo[t]->map, tex[t].w, tex[t].h * nd, pitch, tex[t].pf, tex[t].slot);
         st.fs.textures[tex[t].slot] = (struct mfcs_texture){ .handle = texbo[t]->handle, .va = texbo[t]->offset,
                                                             .width = tex[t].w, .height = tex[t].h, .pitch = pitch,
                                                             .pixel_format = tex[t].pf,
                                                             .kind = (uint8_t)(is3d ? MFCS_TEX_3D : MFCS_TEX_2D),
                                                             .layers = nd };
      }
      if (p) {
         made++;
         const uint32_t bpp = qcrp_bpp(tpf), pitch = tw * bpp;
         struct mf_bo *rt = mf_bo_create(&g_tdev, (pitch * th + 255) & ~255u, "qcrp_rt");
         if (target_premul)
            qcrp_pattern_premul(rt->map, tw, th, pitch, tpf, QCRP_TARGET_SLOT);
         else
            qcrp_pattern(rt->map, tw, th, pitch, tpf, QCRP_TARGET_SLOT);
         struct mfrp_pass_desc pd;
         memset(&pd, 0, sizeof(pd));
         pd.width = tw;
         pd.height = th;
         pd.color[0] = (struct mfrp_attachment){ .pixel_format = tpf, .handle = rt->handle, .va = rt->offset, .width = tw,
                                                 .height = th, .pitch = pitch, .load = 1, .store = 1 };
         st.pipeline = p;
         /* the plug-in asks first (WindowServer does not wait for a cold compile) */
         const int ready = mfrp_draw_ready(&st, err, sizeof(err));
         CHECK(ready >= 0, "%s: mfrp_draw_ready: %s", cn, err);
         struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
         uint64_t us = 0;
         if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
            mfrp_pass_abort(ps);
            ps = NULL;
         }
         const int good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
         CHECK(good, "%s: draw: %s", cn, err);
         if (good)
            CHECK(mfrp_draw_ready(&st, err, sizeof(err)) == 1, "%s: variant not ready after its draw (%s)", cn, err);
         if (good && g_hw) {
            snprintf(path, sizeof(path), "%s/qcrp/%s.ref", dir, cn);
            size_t rl = 0;
            uint8_t *ref = read_file(path, &rl);
            dump_v3d("qcrp", cn, "out", rt->map, (size_t)pitch * th);
            unsigned nc;
            const unsigned cb = qcrp_format(tpf, &nc);
            long bad = 0, closer = 0;
            double worst = 0;
            /* Core Animation's "Color" blend on extended-range destinations (2z15): ClipColor
             * divides by max(x - l, 1e-4) / max(l - n, 1e-4) and multiplies the rounding error of
             * c - l by up to |k| ~ 20, so Apple's per-operation half arithmetic and V3D's
             * float evaluation land on different sides of the exact result, sometimes far beyond
             * the tolerance (hw-2z14: 1244 of 44088 extended-range pixels; V3D the closer one to
             * the exact result at 1241). Where the unpremultiplied destination leaves [0, 1], a
             * channel passes when V3D is at least as close to the exact (double precision)
             * result as Apple, within the tolerance: |V3D - exact| <= |Apple - exact| + tol. Not
             * a wider tolerance: a V3D result further from the exact one than Apple's still
             * fails. Only for a source colour the draw takes from a constant vertex attribute
             * (the oracle needs it) and no textures. */
            int color_oracle = 0;
            double osrc[4] = { 0 };
            for (int i = 0; i < nv[1]; i++)
               if (vals[1][i].name && !strcmp(vals[1][i].name, "fc_blend_function") && bytes[1][i][0] == 56 && ntex == 0 &&
                   d.attr[3].format == 27 && cb == 2 && nc == 4)
                  color_oracle = 1;
            if (color_oracle) {
               const struct mfrp_vertex_attr *ca = &d.attr[3];
               const uint32_t stride = d.layout[ca->buffer].stride;
               snprintf(path, sizeof(path), "%s/qcrp/%s.vb%u", dir, cn, ca->buffer);
               size_t vn = 0;
               uint8_t *vb = read_file(path, &vn);
               color_oracle = vb && stride && vn >= stride && ca->offset + 8 <= stride;
               for (size_t v = 0; color_oracle && v + stride <= vn; v += stride)
                  color_oracle = !memcmp(vb + v + ca->offset, vb + ca->offset, 8);
               for (int i = 0; color_oracle && i < 4; i++)
                  osrc[i] = qcrp_half(vb + ca->offset + 2 * i);
               free(vb);
            }
            /* the destination as the pattern made it, before the draw */
            uint8_t *before = color_oracle ? malloc((size_t)pitch * th) : NULL;
            if (before && target_premul)
               qcrp_pattern_premul(before, tw, th, pitch, tpf, QCRP_TARGET_SLOT);
            else if (before)
               qcrp_pattern(before, tw, th, pitch, tpf, QCRP_TARGET_SLOT);
            for (uint32_t y = 0; ref && rl == (size_t)pitch * th && y < th; y++) {
               for (uint32_t x = 0; x < tw; x++) {
                  int extended = 0;
                  double exact[4] = { 0 };
                  if (color_oracle && before) {
                     double dst[4];
                     for (int i = 0; i < 4; i++)
                        dst[i] = qcrp_half(before + (size_t)y * pitch + (x * 4 + i) * 2);
                     for (int i = 0; i < 3; i++) {
                        const double u = dst[i] / fmax(dst[3], (double)(_Float16)1e-4f);
                        extended |= u < 0 || u > 1;
                     }
                     qcrp_color_blend_exact(osrc, dst, exact);
                  }
                  for (unsigned k = 0; k < nc; k++) {
                     const size_t o = (size_t)y * pitch + (x * nc + k) * cb;
                     const uint8_t *g = (const uint8_t *)rt->map + o, *r = ref + o;
                     double e, tol;
                     if (cb == 1) {
                        e = abs((int)*g - (int)*r);
                        tol = 3;
                     } else {
                        const float gv = cb == 2 ? qcrp_half(g) : *(const float *)(const void *)g;
                        const float rv = cb == 2 ? qcrp_half(r) : *(const float *)(const void *)r;
                        if (gv != gv && rv != rv)
                           continue;
                        e = fabs((double)gv - (double)rv);
                        if (e != e)
                           e = 1e30;
                        tol = 4e-3 + 4e-3 * fabs((double)rv);
                        /* An 8-bit texture sampled with a linear filter: V3D's bilinear weights are
                         * not Apple's to the last bit (2z3, tmu_round_subtexel), which moves a
                         * filtered sample by up to about 1 LSB of the texture, 2 where a filtered
                         * image is multiplied by a filtered mask (Tmua). An 8-bit target hides
                         * that within its 3-LSB tolerance; a half float target shows it, so the
                         * tolerance here is at least the 8-bit one (measured worst 2.24 / 255,
                         * 2z13). */
                        if (linear8 && any_linear && tol < 3.0 / 255)
                           tol = 3.0 / 255;
                        /* the "Color" blend's extended-range rule above: V3D no further from the
                         * exact result than Apple */
                        if (extended && e > tol && fabs((double)gv - exact[k]) <= fabs((double)rv - exact[k]) + tol) {
                           closer++;
                           continue;
                        }
                        e /= tol / 4e-3;   /* in units of the tolerance at 0 */
                        tol = 4e-3;
                     }
                     if (e > worst)
                        worst = e;
                     if (e > tol && bad++ < 3)
                        printf("  %s (%u,%u).%u: V3D %s, Apple %s\n", cn, x, y, k,
                               cb == 1 ? (snprintf(a, 32, "%u", *g), a) : (snprintf(a, 32, "%g", cb == 2 ? qcrp_half(g) : *(const float *)(const void *)g), a),
                               cb == 1 ? (snprintf(hx, 32, "%u", *r), hx) : (snprintf(hx, 32, "%g", cb == 2 ? qcrp_half(r) : *(const float *)(const void *)r), hx));
                  }
               }
            }
            free(before);
            if (closer)
               printf("  %s: %ld extended-range channels differ from Apple's GPU with V3D the closer to the exact result\n", cn, closer);
            CHECK(ref && rl == (size_t)pitch * th && !bad, "%s: %ld channels differ from Apple's GPU (worst %g)", cn, bad, worst);
            if (ref && rl == (size_t)pitch * th && !bad) {
               printf("  %s: matches Apple's GPU (worst %g%s)\n", cn, worst, changed == 0 ? "; the draw changes no pixel" : "");
               same++;
               g_pass++;
            }
            free(ref);
         }
         if (changed == 0)
            blank++;
         mf_bo_destroy(&g_tdev, rt);
         mfrp_pipeline_destroy(p);
      }
      for (int t = 0; t < 16; t++)
         if (texbo[t])
            mf_bo_destroy(&g_tdev, texbo[t]);
      for (int i = 0; i < nbo; i++)
         mf_bo_destroy(&g_tdev, bos[i]);
   }
   for (int i = 0; i < ncache; i++)
      free(cache[i].bc);
   free(list);
   printf("  QuartzCore render pipelines: %d of %d made and drawn (%d draw no pixel on Apple's GPU either), %d not translated%s\n",
          made, ncases, blank, refused, g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw && same == made)
      printf("  QuartzCore render pipelines: all %d drawn match Apple's GPU\n", same);
}

/* Texture channel swizzles (METAL-GAPS C5; DIR/swz/ from tests/graphics/mfcs/swz_capture.m): a texture
 * made with MTLTextureDescriptor.swizzle (or a view made with one) read by a compute kernel,
 * sampled by a compute kernel (4 samplers, partly outside the texture: border colours are
 * swizzled too) and sampled by a fragment function, on the TMU path (V3D texture state channel
 * selects composed with the format's) and on the memory path (RGBA16Unorm, linear RGBA32F: in
 * the shader). With --hw the output is compared with Apple's. */
/* The UIF shadow cache against WindowServer's working set (2z5). Each WindowServer frame under 2m
 * sampled about 24 distinct textures from AIR (malum_perf live: sh h=2 m=22 every frame); the
 * cache held 16, so LRU evicted every shadow before the next frame needed it and each frame paid a
 * TFU copy per texture. Here: 2 frames, each sampling 32 distinct textures whose contents did not
 * change (same generation): the second frame must hit for every one; then one texture's
 * generation changes and only that one misses. */
static void
test_shadow_working_set(struct mfrp_pipeline *pf)
{
   enum { N = 32, W = 64, H = 64 };
   char err[512];
   struct mf_bo *tb[N];
   const uint32_t pitch = W * 4;
   for (int i = 0; i < N; i++) {
      tb[i] = mf_bo_create(&g_tdev, pitch * H, "shws_tex");
      memset(tb[i]->map, i, pitch * H);
   }
   struct mf_bo *ob = mf_bo_create(&g_tdev, 16 * 16 * 16, "shws_out");
   struct mfcs_perf_frame pfm;
   mfcs_perf_take(&pfm);
   uint32_t hits[3] = { 0 }, misses[3] = { 0 };
   int bad = 0;
   for (int frame = 0; frame < 3; frame++) {
      for (int i = 0; i < N; i++) {
         struct mfrp_draw_state st;
         memset(&st, 0, sizeof(st));
         st.pipeline = pf;
         st.fs.textures[0] = (struct mfcs_texture){ .handle = tb[i]->handle, .va = tb[i]->offset, .width = W, .height = H,
                                                    .pitch = pitch, .pixel_format = 80,
                                                    .gen = 1000 + i + (frame == 2 && i == 5 ? 500 : 0) };
         st.fs.samplers[0] = (struct mfcs_sampler){ .valid = 1, .normalized = 1 };
         st.viewport[2] = 16; st.viewport[3] = 16; st.viewport[5] = 1.0;
         st.depth_compare = 7;
         struct mfrp_pass_desc pd;
         memset(&pd, 0, sizeof(pd));
         pd.width = 16;
         pd.height = 16;
         pd.color[0] = (struct mfrp_attachment){ .pixel_format = 125, .handle = ob->handle, .va = ob->offset, .width = 16,
                                                 .height = 16, .pitch = 16 * 16, .load = 2, .store = 1 };
         const struct mfrp_draw dr = { .primitive = 3, .vertex_count = 3, .instance_count = 1 };
         struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
         uint64_t us = 0;
         if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
            mfrp_pass_abort(ps);
            ps = NULL;
         }
         if (!(ps && mfrp_pass_end(ps, &us, err, sizeof(err))) && bad++ < 2)
            CHECK(0, "shadow working set: draw: %s", err);
      }
      mfcs_perf_take(&pfm);
      hits[frame] = pfm.shadow_hits;
      misses[frame] = pfm.shadow_misses;
   }
   printf("  shadow cache, %d textures per frame: frame 1 h=%u m=%u, frame 2 (unchanged) h=%u m=%u, frame 3 (one "
          "changed) h=%u m=%u\n", N, hits[0], misses[0], hits[1], misses[1], hits[2], misses[2]);
   CHECK(!bad && misses[0] == N && hits[1] == N && misses[1] == 0 && hits[2] == N - 1 && misses[2] == 1,
         "shadow cache: a frame of %d unchanged textures missed (h=%u m=%u, then h=%u m=%u)", N, hits[1], misses[1],
         hits[2], misses[2]);
   if (!bad)
      g_pass++;
   for (int i = 0; i < N; i++) {
      mfcs_invalidate_bo(tb[i]->handle);
      mf_bo_destroy(&g_tdev, tb[i]);
   }
   mf_bo_destroy(&g_tdev, ob);
}

static void
test_swizzle(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/swz/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping texture swizzles: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   size_t bn[4] = { 0 };
   void *bc[4];
   static const char *fn[4] = { "swz_read", "swz_sample", "swz_vs", "swz_fs" };
   for (int i = 0; i < 4; i++) {
      snprintf(path, sizeof(path), "%s/swz/%s.bc", dir, fn[i]);
      bc[i] = read_file(path, &bn[i]);
      CHECK(bc[i], "no %s", path);
   }
   struct mfcs_pipeline *pr = bc[0] ? make(bc[0], bn[0], "swz_read") : NULL;
   struct mfcs_pipeline *psm = bc[1] ? make(bc[1], bn[1], "swz_sample") : NULL;
   struct mfrp_pipeline *pf = NULL;
   if (bc[2] && bc[3]) {
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.vs_bitcode = bc[2]; d.vs_size = bn[2]; d.vs_name = "swz_vs";
      d.fs_bitcode = bc[3]; d.fs_size = bn[3]; d.fs_name = "swz_fs";
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = 125, .write_mask = 0xf };
      pf = mfrp_pipeline_create(&d, err, sizeof(err));
      CHECK(pf, "swz_vs + swz_fs: %s", err);
   }
   int ncases = 0, ran = 0, same = 0;
   int kinds[3] = { 0 }, kinds_ok[3] = { 0 };
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/swz/%s.txt", dir, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      char kind[16] = { 0 };
      unsigned pfmt = 0, w = 0, h = 0, swz = 0, ow = 0, oh = 0;
      int smp = 0;
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%15s %u %u %u %x %d %u %u", kind, &pfmt, &w, &h, &swz, &smp, &ow, &oh) : 0;
      free(desc);
      CHECK(got == 8 && smp >= 0 && smp < (int)SWZ_NSMP, "%s: bad description", cn);
      if (got != 8 || smp < 0 || smp >= (int)SWZ_NSMP)
         continue;
      const int k = !strcmp(kind, "read") ? 0 : !strcmp(kind, "sample") ? 1 : 2;
      unsigned bpp = 0;
      for (unsigned i = 0; i < SWZ_NFMT; i++)
         if (kSwzFmt[i].pf == pfmt)
            bpp = kSwzFmt[i].bpp;
      size_t tl = 0, rl = 0;
      snprintf(path, sizeof(path), "%s/swz/%s.tex", dir, cn);
      uint8_t *texels = read_file(path, &tl);
      snprintf(path, sizeof(path), "%s/swz/%s.ref", dir, cn);
      float *ref = read_file(path, &rl);
      CHECK(bpp && texels && tl == (size_t)w * h * bpp && ref && rl == (size_t)ow * oh * 16, "%s: incomplete case", cn);
      if (!bpp || !texels || tl != (size_t)w * h * bpp || !ref || rl != (size_t)ow * oh * 16) {
         free(texels);
         free(ref);
         continue;
      }
      kinds[k]++;
      const uint32_t pitch = (w * bpp + 63u) & ~63u;
      struct mf_bo *tb = mf_bo_create(&g_tdev, pitch * h, "swz_tex");
      for (unsigned y = 0; y < h; y++)
         memcpy((uint8_t *)tb->map + (size_t)y * pitch, texels + (size_t)y * w * bpp, (size_t)w * bpp);
      const struct mfcs_texture mt = { .handle = tb->handle, .va = tb->offset, .width = w, .height = h, .pitch = pitch,
                                       .pixel_format = pfmt, .swizzle = swz };
      const struct mfcs_sampler ms = { .valid = 1, .min_linear = (uint8_t)kSwzSmp[smp].linear,
                                       .mag_linear = (uint8_t)kSwzSmp[smp].linear, .addr_s = (uint8_t)kSwzSmp[smp].addr,
                                       .addr_t = (uint8_t)kSwzSmp[smp].addr, .normalized = 1,
                                       .border = (uint8_t)kSwzSmp[smp].border };
      struct mf_bo *ob = mf_bo_create(&g_tdev, (ow * oh * 16 + 255u) & ~255u, "swz_out");
      memset(ob->map, 0, ow * oh * 16);
      int good = 0;
      if (k < 2 && (k ? psm : pr)) {
         struct mfcs_bindings b;
         memset(&b, 0, sizeof(b));
         b.textures[0] = mt;
         b.buffers[0] = (struct mfcs_buffer){ .handle = ob->handle, .va = ob->offset, .size = ow * oh * 16 };
         const uint32_t n[2] = { ow, oh };
         if (k) {
            b.buffers[1] = (struct mfcs_buffer){ .bytes = n, .bytes_len = 8 };
            b.samplers[0] = ms;
         }
         const uint32_t grid[3] = { ow, oh, 1 };
         good = run(k ? psm : pr, cn, &b, (ow + 3) / 4, (oh + 3) / 4, 4, 4, grid);
      } else if (k == 2 && pf) {
         struct mfrp_draw_state st;
         memset(&st, 0, sizeof(st));
         st.pipeline = pf;
         st.fs.textures[0] = mt;
         st.fs.samplers[0] = ms;
         st.viewport[2] = ow; st.viewport[3] = oh; st.viewport[5] = 1.0;
         st.depth_compare = 7;
         struct mfrp_pass_desc pd;
         memset(&pd, 0, sizeof(pd));
         pd.width = ow;
         pd.height = oh;
         pd.color[0] = (struct mfrp_attachment){ .pixel_format = 125, .handle = ob->handle, .va = ob->offset, .width = ow,
                                                 .height = oh, .pitch = ow * 16, .load = 2, .store = 1 };
         const struct mfrp_draw dr = { .primitive = 3, .vertex_count = 3, .instance_count = 1 };
         struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
         uint64_t us = 0;
         if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
            mfrp_pass_abort(ps);
            ps = NULL;
         }
         good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
         CHECK(good, "%s: draw: %s", cn, err);
      }
      if (good)
         ran++;
      if (good && g_hw) {
         const float *g = (const float *)ob->map;
         int bad = 0;
         double worst = 0;
         dump_v3d("swz", cn, "out", g, (size_t)ow * oh * 16);
         for (unsigned i = 0; i < ow * oh * 4; i++) {
            const double e = fabs((double)g[i] - (double)ref[i]);
            double tol = k == 0 ? 1e-3 + 1e-3 * fabs((double)ref[i]) : 4e-3 + 3e-3 * fabs((double)ref[i]);
            /* Linear samples of these 8x6 textures (2z8): V3D's TMU places the bilinear weights of a
             * texture whose size is not a power of two less exactly than Apple's GPU. On the Pi
             * (cand-2z4 and hw-2z6pre2) sample_r8_02030405_s1 (7,9) sat at a vertical weight of
             * 0.600 where Apple's is 0.5895 (its 1/256-rounded exact value); the pixels around it
             * scatter by up to 2/256 either way, the same with a 16- or a 32-bit return
             * (hw-2z6pre2 sec-swz32: no change). Hardware filter precision, at most 1.7/255 on a
             * channel with a 220/255 step between texels; invisible, not cumulative. So linear
             * samples get 1/512 more (the worst seen was 1.16x the tolerance without it). */
            if (k != 0 && kSwzSmp[smp].linear)
               tol += 1.0 / 512.0;
            if (e / tol > worst)
               worst = e / tol;
            if (!(e <= tol) && bad++ < 3)
               printf("  %s pixel (%u,%u).%u: V3D %g, Apple %g\n", cn, i / 4 % ow, i / 4 / ow, i % 4, g[i], ref[i]);
         }
         CHECK(!bad, "%s: %d channels differ from Apple's GPU (worst %.2f x tolerance)", cn, bad, worst);
         if (!bad) {
            same++;
            kinds_ok[k]++;
            g_pass++;
         }
      }
      mf_bo_destroy(&g_tdev, ob);
      mf_bo_destroy(&g_tdev, tb);
      free(texels);
      free(ref);
   }
   if (pf)
      test_shadow_working_set(pf);
   if (pr)
      mfcs_pipeline_destroy(pr);
   if (psm)
      mfcs_pipeline_destroy(psm);
   if (pf)
      mfrp_pipeline_destroy(pf);
   for (int i = 0; i < 4; i++)
      free(bc[i]);
   free(list);
   printf("  texture swizzles: %d of %d cases run (%d reads, %d compute samples, %d fragment samples)%s\n", ran, ncases,
          kinds[0], kinds[1], kinds[2], g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  texture swizzles: %d of %d match Apple's GPU (reads %d/%d, compute samples %d/%d, fragment samples %d/%d)%s\n",
             same, ran, kinds_ok[0], kinds[0], kinds_ok[1], kinds[1], kinds_ok[2], kinds[2],
             same == ran && ran == ncases ? ": all" : "");
}

/* Texture types (METAL-GAPS 2o; DIR/tt/ from tests/graphics/mfcs/tt_capture.m): 1D, 1D array, 2D array, 3D
 * and cube textures and depth textures (Depth32Float, Depth16Unorm) read, sampled (every address
 * mode, r included; mipmapped levels), gathered, compared (sample_compare / gather_compare),
 * written and queried by compute kernels, and sampled by fragment functions, on the memory path.
 * The texture's images follow each other per level as the plug-in lays them out. With --hw the
 * output (or the written texture) is compared with Apple's. */
static unsigned
tt_lv(unsigned v, unsigned l)
{
   return v >> l ? v >> l : 1;
}

static void
test_texture_types(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/tt/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping texture types: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   size_t vsn = 0;
   snprintf(path, sizeof(path), "%s/tt/tt_vs.bc", dir);
   void *vsbc = read_file(path, &vsn);
   CHECK(vsbc, "no %s", path);
   int ncases = 0, ran = 0, same = 0, nfrag = 0, nwrite = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/tt/%s.txt", dir, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      char fn[64] = { 0 };
      int type = 0, pfmt = 0, smp = -1, frag = 0, write = 0;
      unsigned bpp = 0, w = 0, h = 0, n = 0, levels = 0, ow = 0, oh0 = 0, oh = 0;
      float pa = 0, pb = 0;
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%63s %d %d %u %u %u %u %u %d %f %f %u %u %u %d %d", fn, &type, &pfmt, &bpp, &w, &h,
                                    &n, &levels, &smp, &pa, &pb, &ow, &oh0, &oh, &frag, &write) : 0;
      free(desc);
      const int ok_desc = got == 16 && bpp && w && h && n && levels && levels <= MFCS_MAX_LEVELS && ow && oh &&
                          smp < (int)TT_NSMP;
      CHECK(ok_desc, "%s: bad description", cn);
      if (!ok_desc)
         continue;
      const uint8_t kind = type == 0 ? MFCS_TEX_1D : type == 1 ? MFCS_TEX_1D_ARRAY : type == 3 ? MFCS_TEX_2D_ARRAY
                         : type == 5 ? MFCS_TEX_CUBE : type == 6 ? MFCS_TEX_CUBE_ARRAY : type == 7 ? MFCS_TEX_3D
                         : MFCS_TEX_2D;
      /* images per level: 6 per cube, 6 per cube of a cube array (2r) */
      const unsigned layers = type == 5 ? 6 : type == 6 ? 6 * n : n;
      /* the plug-in's layout: per level its images one after the other, rows 64-byte aligned,
       * levels 256-byte aligned; the capture's: tight */
      uint32_t lofs[MFCS_MAX_LEVELS], lpitch[MFCS_MAX_LEVELS], limg[MFCS_MAX_LEVELS], total = 0;
      size_t tight = 0;
      for (unsigned l = 0; l < levels; l++) {
         const unsigned lw = tt_lv(w, l), lh = tt_lv(h, l);
         limg[l] = type == 7 ? tt_lv(n, l) : layers;
         lpitch[l] = (lw * bpp + 63u) & ~63u;
         lofs[l] = total;
         total = (total + lpitch[l] * lh * limg[l] + 255u) & ~255u;
         tight += (size_t)lw * bpp * lh * limg[l];
      }
      size_t tl = 0, rl = 0;
      snprintf(path, sizeof(path), "%s/tt/%s.tex", dir, cn);
      uint8_t *texels = read_file(path, &tl);
      snprintf(path, sizeof(path), "%s/tt/%s.ref", dir, cn);
      uint8_t *ref = read_file(path, &rl);
      const size_t want_ref = write ? tight : (size_t)ow * oh * 16;
      CHECK(texels && tl == tight && ref && rl == want_ref, "%s: incomplete case", cn);
      if (!texels || tl != tight || !ref || rl != want_ref) {
         free(texels);
         free(ref);
         continue;
      }
      struct mf_bo *tb = mf_bo_create(&g_tdev, total, "tt_tex");
      size_t so = 0;
      for (unsigned l = 0; l < levels; l++) {
         const unsigned lw = tt_lv(w, l), lh = tt_lv(h, l);
         for (unsigned r = 0; r < lh * limg[l]; r++, so += (size_t)lw * bpp)
            memcpy((uint8_t *)tb->map + lofs[l] + (size_t)r * lpitch[l], texels + so, (size_t)lw * bpp);
      }
      struct mfcs_texture mt = { .handle = tb->handle, .va = tb->offset, .width = w, .height = h, .pitch = lpitch[0],
                                 .pixel_format = (uint32_t)pfmt, .kind = kind, .layers = layers, .levels = levels };
      for (unsigned l = 0; l < levels; l++) {
         mt.level_offset[l] = lofs[l];
         mt.level_pitch[l] = lpitch[l];
      }
      struct mfcs_sampler ms;
      memset(&ms, 0, sizeof(ms));
      if (smp >= 0) {
         const struct tt_sampler *s = &kTtSmp[smp];
         ms = (struct mfcs_sampler){ .valid = 1, .min_linear = s->min, .mag_linear = s->mag, .addr_s = s->s, .addr_t = s->t,
                                     .addr_r = s->r, .normalized = 1, .border = s->border, .mip = s->mip,
                                     .compare = s->compare, .lod_clamp = s->lod, .lod_min = s->lmin,
                                     .lod_max = s->lmax, .max_aniso = s->aniso };
      }
      const struct { uint32_t ow, oh0; float a, b; } prm = { ow, oh0 ? oh0 : 1, pa, pb };
      struct mf_bo *ob = mf_bo_create(&g_tdev, (ow * oh * 16 + 255u) & ~255u, "tt_out");
      memset(ob->map, 0, ow * oh * 16);
      snprintf(path, sizeof(path), "%s/tt/%s.bc", dir, fn);
      size_t bn = 0;
      void *bc = read_file(path, &bn);
      CHECK(bc, "no %s", path);
      int good = 0;
      if (bc && !frag) {
         struct mfcs_pipeline *p = make(bc, bn, fn);
         if (p) {
            struct mfcs_bindings b;
            memset(&b, 0, sizeof(b));
            b.textures[0] = mt;
            b.buffers[0] = (struct mfcs_buffer){ .handle = ob->handle, .va = ob->offset, .size = ow * oh * 16 };
            b.buffers[1] = (struct mfcs_buffer){ .bytes = &prm, .bytes_len = sizeof(prm) };
            if (smp >= 0)
               b.samplers[0] = ms;
            const uint32_t grid[3] = { ow, oh, 1 };
            good = run(p, cn, &b, (ow + 3) / 4, (oh + 3) / 4, 4, 4, grid);
            mfcs_pipeline_destroy(p);
         }
      } else if (bc && vsbc) {
         nfrag++;
         struct mfrp_pipeline_desc d;
         memset(&d, 0, sizeof(d));
         d.vs_bitcode = vsbc; d.vs_size = vsn; d.vs_name = "tt_vs";
         d.fs_bitcode = bc; d.fs_size = bn; d.fs_name = fn;
         d.rasterization_enabled = 1;
         d.sample_count = 1;
         d.color[0] = (struct mfrp_color_desc){ .pixel_format = 125, .write_mask = 0xf };
         struct mfrp_pipeline *pf = mfrp_pipeline_create(&d, err, sizeof(err));
         CHECK(pf, "%s: %s", cn, err);
         struct mf_bo *pbo = mf_bo_create(&g_tdev, 256, "tt_prm");
         memcpy(pbo->map, &prm, sizeof(prm));
         if (pf) {
            struct mfrp_draw_state st;
            memset(&st, 0, sizeof(st));
            st.pipeline = pf;
            st.fs.textures[0] = mt;
            st.fs.samplers[0] = ms;
            st.fs.buffers[0] = (struct mfcs_buffer){ .handle = pbo->handle, .va = pbo->offset, .size = sizeof(prm) };
            st.viewport[2] = ow; st.viewport[3] = oh; st.viewport[5] = 1.0;
            st.depth_compare = 7;
            struct mfrp_pass_desc pd;
            memset(&pd, 0, sizeof(pd));
            pd.width = ow;
            pd.height = oh;
            pd.color[0] = (struct mfrp_attachment){ .pixel_format = 125, .handle = ob->handle, .va = ob->offset, .width = ow,
                                                    .height = oh, .pitch = ow * 16, .load = 2, .store = 1 };
            const struct mfrp_draw dr = { .primitive = 3, .vertex_count = 3, .instance_count = 1 };
            struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
            uint64_t us = 0;
            if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
               mfrp_pass_abort(ps);
               ps = NULL;
            }
            good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
            CHECK(good, "%s: draw: %s", cn, err);
            mfrp_pipeline_destroy(pf);
         }
         mf_bo_destroy(&g_tdev, pbo);
      }
      if (good)
         ran++;
      if (write)
         nwrite++;
      if (good && g_hw) {
         int bad = 0;
         double worst = 0;
         if (write) {
            /* the texture after the kernel, compared texel by texel (RGBA8: exact, float: 1e-6) */
            size_t ro = 0;
            for (unsigned l = 0; l < levels; l++) {
               const unsigned lw = tt_lv(w, l), lh = tt_lv(h, l);
               for (unsigned r = 0; r < lh * limg[l]; r++, ro += (size_t)lw * bpp) {
                  const uint8_t *g = (const uint8_t *)tb->map + lofs[l] + (size_t)r * lpitch[l];
                  for (unsigned i = 0; i < lw * bpp; i += (pfmt == 125 ? 4 : 1)) {
                     const double gv = pfmt == 125 ? *(const float *)(g + i) : g[i];
                     const double rv = pfmt == 125 ? *(const float *)(ref + ro + i) : ref[ro + i];
                     const double e = fabs(gv - rv), tol = pfmt == 125 ? 1e-6 : 0.0;
                     if (e > worst)
                        worst = e;
                     if (!(e <= tol) && bad++ < 3)
                        printf("  %s level %u row %u byte %u: V3D %g, Apple %g\n", cn, l, r, i, gv, rv);
                  }
               }
            }
         } else {
            const float *g = (const float *)ob->map, *rf = (const float *)ref;
            dump_v3d("tt", cn, "out", g, (size_t)ow * oh * 16);
            const int exact = strstr(fn, "_read_") || strstr(fn, "_size_") || !strcmp(fn, "tt_dread");
            /* anisotropic filtering (2v) differs between GPUs in its taps: V3D's result must be
             * closer to Apple's anisotropic one than to Apple's isotropic one (<case>.iso) */
            const int aniso = strstr(fn, "anisoc") || (smp >= 0 && kTtSmp[smp].aniso > 1);
            if (aniso) {
               snprintf(path, sizeof(path), "%s/tt/%s.iso", dir, cn);
               size_t il = 0;
               float *iso = read_file(path, &il);
               double ea = 0, ei = 0, eapple = 0;
               if (iso && il == (size_t)ow * oh * 16)
                  for (unsigned i = 0; i < ow * oh * 4; i++) {
                     ea += fabs((double)g[i] - (double)rf[i]);
                     ei += fabs((double)g[i] - (double)iso[i]);
                     eapple += fabs((double)rf[i] - (double)iso[i]);
                  }
               const double nv = (double)ow * oh * 4;
               printf("  %s: mean |V3D - Apple anisotropic| %.4f, |V3D - Apple isotropic| %.4f (Apple's two differ by %.4f)\n",
                      cn, ea / nv, ei / nv, eapple / nv);
               bad = !(iso && il == (size_t)ow * oh * 16 && ea < ei);
               free(iso);
            }
            /* 8-bit cube gathers: a tap off a cube corner is about the mean of the three corner
             * texels on Apple's GPU, within 0.029 of it (2r, measured: rms 0.012 over 148 taps) */
            const int cube_g8 = (type == 5 || type == 6) && pfmt == 70 && (strstr(fn, "gather") || strstr(fn, "gcube"));
            /* Mipmapped samples (2z8): two bilinear samples blended, each with V3D's weight
             * precision (see swz: up to 2/256 of a texel off Apple's), and the blend weight; an
             * explicit LOD's blend now steps where Apple's does (tmu_quantise_lod, Pi
             * hw-2z6pre3 probes-2z7/lodfrac.m: 32 of 4097 LODs off by more than 0.5/255, 3072
             * without it). Where the GPU derives the LOD itself (fragment functions sampling with
             * implicit LOD or a bias: tt_fs_imp, tt_fs_bias, tt_fs_aniso) the two GPUs' LODs
             * differ in their last bits as well. Measured on the Pi (cand-2z4, hw-2z6pre3): at most
             * 1.12x the tolerance with an explicit LOD (or a compute bias), 1.64x with a derived
             * one, 2 LSB at 8 bits, nowhere a level or texel picked wrongly. Invisible, not
             * cumulative: mipmapped cases get 1/512 more, those with a derived LOD 1/256. */
            const int mipf = smp >= 0 && kTtSmp[smp].mip != 0;
            const int derived_lod = strstr(fn, "_fs_imp") || strstr(fn, "_fs_bias") || strstr(fn, "_fs_aniso");
            for (unsigned i = 0; !aniso && i < ow * oh * 4; i++) {
               const double e = fabs((double)g[i] - (double)rf[i]);
               const double tol = exact ? 1e-5 + 1e-5 * fabs((double)rf[i])
                                  : cube_g8 ? 0.035
                                  : 4e-3 + 3e-3 * fabs((double)rf[i]) + (mipf ? (derived_lod ? 1.0 / 256.0 : 1.0 / 512.0) : 0.0);
               if (e / tol > worst)
                  worst = e / tol;
               if (!(e <= tol) && bad++ < 3)
                  printf("  %s pixel (%u,%u).%u: V3D %g, Apple %g\n", cn, i / 4 % ow, i / 4 / ow, i % 4, g[i], rf[i]);
            }
         }
         CHECK(!bad, "%s: %d values differ from Apple's GPU (worst %g)", cn, bad, worst);
         if (!bad) {
            same++;
            g_pass++;
         }
      }
      free(bc);
      mf_bo_destroy(&g_tdev, ob);
      mf_bo_destroy(&g_tdev, tb);
      free(texels);
      free(ref);
   }
   free(vsbc);
   free(list);
   printf("  texture types: %d of %d cases run (%d fragment draws, %d texture writes)%s\n", ran, ncases, nfrag, nwrite,
          g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  texture types: %d of %d match Apple's GPU%s\n", same, ran, same == ran && ran == ncases ? ": all" : "");
}

/* 4x multisampling (ms_capture: Apple's output for the same functions and draws, this Mac's GPU).
 * Each case draws four triangles into a 4x texture (RGBA8, BGRA8, RGBA16F) in V3D's
 * 4x tile buffer: plain, blended, depth-tested (Depth32Float 4x, transient), over two passes (the
 * second loads the samples), with a [[sample_mask]] output, reading [[sample_mask]] /
 * [[sample_id]] (per-sample shading), with alpha to coverage, sample-interpolated inputs. The
 * pass stores the samples and the resolve (or only the resolve); ms_read_k (texture2d_ms reads
 * in a kernel) reads every sample back, ms_fs_read (texture2d_ms reads in a fragment function)
 * draws a weighted sum of them. With --hw the samples, the resolve and ms_fs_read's output are
 * compared with Apple's: values within the format's rounding, coverage (edge samples) exact but
 * for 0.25% of the samples; alpha to coverage (Apple dithers, V3D does not) within 8% of the
 * covered samples. Then the refusals: 2 samples, a 4x pipeline in a 1x pass, a 2D texture for a
 * texture2d_ms argument, a resolve store without a resolve texture, a resolve of an integer format. */
static float
ms_half(uint16_t h)
{
   const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
   float v = e == 0 ? ldexpf((float)m, -24) : e == 31 ? (m ? NAN : INFINITY) : ldexpf((float)(m | 1024), (int)e - 25);
   return s ? -v : v;
}

/* channel c of a pixel of format pf, as float RGBA */
static float
ms_chan(uint32_t pf, const uint8_t *p, unsigned c)
{
   switch (pf) {
   case 80: return p[c == 0 ? 2 : c == 2 ? 0 : c] / 255.0f;
   case 115: return ms_half((uint16_t)(p[2 * c] | p[2 * c + 1] << 8));
   case 125: { float f; memcpy(&f, p + 4 * c, 4); return f; }
   default: return p[c] / 255.0f;
   }
}

static double
ms_tol(uint32_t pf, double ref)
{
   return pf == 125 ? 2e-4 + 1e-5 * fabs(ref) : pf == 115 ? 2e-3 * (1.0 + fabs(ref)) : 1.01 / 255.0;
}

static void
test_msaa(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/ms/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping multisampling: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   size_t vsn = 0, fvn = 0, frn = 0, rkn = 0;
   snprintf(path, sizeof(path), "%s/ms/ms_vs.bc", dir);
   void *vsbc = read_file(path, &vsn);
   snprintf(path, sizeof(path), "%s/ms/ms_full.bc", dir);
   void *fvbc = read_file(path, &fvn);
   snprintf(path, sizeof(path), "%s/ms/ms_fs_read.bc", dir);
   void *frbc = read_file(path, &frn);
   snprintf(path, sizeof(path), "%s/ms/ms_read_k.bc", dir);
   void *rkbc = read_file(path, &rkn);
   CHECK(vsbc && fvbc && frbc && rkbc, "ms: missing ms_vs / ms_full / ms_fs_read / ms_read_k AIR");
   if (!vsbc || !fvbc || !frbc || !rkbc) {
      free(vsbc), free(fvbc), free(frbc), free(rkbc), free(list);
      return;
   }
   struct mfcs_pipeline *rk = make(rkbc, rkn, "ms_read_k");
   struct mfrp_pipeline *frp = NULL;
   {
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.vs_bitcode = fvbc; d.vs_size = fvn; d.vs_name = "ms_full";
      d.fs_bitcode = frbc; d.fs_size = frn; d.fs_name = "ms_fs_read";
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = 125, .write_mask = 0xf };
      frp = mfrp_pipeline_create(&d, err, sizeof(err));
      CHECK(frp, "ms_fs_read: %s", err);
   }
   int ncases = 0, ran = 0, same = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/ms/%s.txt", dir, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      char fn[64] = { 0 };
      unsigned pf = 0, w = 0, h = 0, blend = 0, a2c = 0, depth = 0, store = 0, split = 0, nv = 0;
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%63s %u %u %u %u %u %u %u %u %u", fn, &pf, &w, &h, &blend, &a2c, &depth,
                                    &store, &split, &nv) : 0;
      free(desc);
      const unsigned bpp = pf == 125 ? 16 : pf == 115 ? 8 : 4;
      size_t vl = 0, rl = 0, ml = 0, dln = 0, bn = 0;
      snprintf(path, sizeof(path), "%s/ms/%s.vtx", dir, cn);
      void *vtx = read_file(path, &vl);
      snprintf(path, sizeof(path), "%s/ms/%s.res", dir, cn);
      uint8_t *ref_res = read_file(path, &rl);
      snprintf(path, sizeof(path), "%s/ms/%s.ms", dir, cn);
      float *ref_ms = store == 3 ? read_file(path, &ml) : NULL;
      snprintf(path, sizeof(path), "%s/ms/%s.rd", dir, cn);
      float *ref_rd = store == 3 ? read_file(path, &dln) : NULL;
      snprintf(path, sizeof(path), "%s/ms/%s.bc", dir, fn);
      void *fsbc = read_file(path, &bn);
      const int ok_case = got == 10 && w && h && nv && vtx && vl == (size_t)nv * 32 && ref_res &&
                          rl == (size_t)w * h * bpp && fsbc &&
                          (store != 3 || (ref_ms && ml == (size_t)w * h * 64 && ref_rd && dln == (size_t)w * h * 16));
      CHECK(ok_case, "%s: incomplete case", cn);
      if (!ok_case) {
         free(vtx), free(ref_res), free(ref_ms), free(ref_rd), free(fsbc);
         continue;
      }
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.vs_bitcode = vsbc; d.vs_size = vsn; d.vs_name = "ms_vs";
      d.fs_bitcode = fsbc; d.fs_size = bn; d.fs_name = fn;
      d.rasterization_enabled = 1;
      d.sample_count = 4;
      d.alpha_to_coverage = (uint8_t)a2c;
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = pf, .write_mask = 0xf, .blend = (uint8_t)blend,
                                             .src_rgb = 4, .dst_rgb = 5, .src_a = 4, .dst_a = 5 };
      if (depth)
         d.depth_format = 252;
      struct mfrp_pipeline *rp = mfrp_pipeline_create(&d, err, sizeof(err));
      CHECK(rp, "%s: %s", cn, err);
      /* the 4x texture: rows of 2W pixels, 2H of them; the resolve texture W x H */
      const uint32_t mpitch = (2 * w * bpp + 63u) & ~63u, rpitch = (w * bpp + 63u) & ~63u;
      struct mf_bo *msb = mf_bo_create(&g_tdev, mpitch * 2 * h, "ms_tex");
      struct mf_bo *rsb = mf_bo_create(&g_tdev, rpitch * h, "ms_res");
      struct mf_bo *vb = mf_bo_create(&g_tdev, (uint32_t)((vl + 255) & ~(size_t)255), "ms_vtx");
      struct mf_bo *ob = mf_bo_create(&g_tdev, w * h * 64, "ms_out");
      struct mf_bo *rdb = mf_bo_create(&g_tdev, w * h * 16, "ms_rd");
      memset(msb->map, 0, mpitch * 2 * h);
      memset(rsb->map, 0, rpitch * h);
      memset(ob->map, 0, w * h * 64);
      memset(rdb->map, 0, w * h * 16);
      memcpy(vb->map, vtx, vl);
      int good = rp != NULL;
      const unsigned passes = split ? 2 : 1;
      /* RGBA32F samples (the interpolation cases): V3D's tile buffer cannot average them - the
       * samples are compared, not the resolve (the plug-in refuses 4x 32-bit float textures,
       * supports32BitMSAA NO) */
      const int resolvable = pf != 125;
      for (unsigned p = 0; p < passes && good; p++) {
         const int last = p + 1 == passes;
         struct mfrp_pass_desc pd;
         memset(&pd, 0, sizeof(pd));
         pd.width = w;
         pd.height = h;
         pd.samples = 4;
         pd.color[0] = (struct mfrp_attachment){ .pixel_format = pf, .handle = msb->handle, .va = msb->offset, .width = w,
                                                 .height = h, .pitch = mpitch, .load = p ? 1 : 2,
                                                 .store = !last || store == 3, .clear = { 0.1, 0.2, 0.3, 1.0 } };
         if (last && resolvable) {
            pd.color[0].resolve_handle = rsb->handle;
            pd.color[0].resolve_va = rsb->offset;
            pd.color[0].resolve_pitch = rpitch;
            pd.color[0].resolve = 1;
         }
         if (depth)
            pd.depth = (struct mfrp_attachment){ .pixel_format = 252, .load = 2, .clear = { 1.0 } };
         struct mfrp_draw_state st;
         memset(&st, 0, sizeof(st));
         st.pipeline = rp;
         st.vs.buffers[0] = (struct mfcs_buffer){ .handle = vb->handle, .va = vb->offset, .size = (uint32_t)vl };
         st.viewport[2] = w; st.viewport[3] = h; st.viewport[5] = 1.0;
         st.depth_compare = depth ? 1 : 7;
         st.depth_write = (uint8_t)depth;
         const unsigned first = p ? split * 3 : 0, count = split ? (p ? nv - split * 3 : split * 3) : nv;
         const struct mfrp_draw dr = { .primitive = 3, .vertex_start = first, .vertex_count = count, .instance_count = 1 };
         struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
         uint64_t us = 0;
         if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
            mfrp_pass_abort(ps);
            ps = NULL;
         }
         good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
         CHECK(good, "%s: pass %u: %s", cn, p, err);
      }
      const struct mfcs_texture mst = { .handle = msb->handle, .va = msb->offset, .width = w, .height = h,
                                        .pitch = mpitch, .pixel_format = pf, .kind = MFCS_TEX_2D_MS };
      if (good && store == 3 && rk) {
         struct mfcs_bindings b;
         memset(&b, 0, sizeof(b));
         b.textures[0] = mst;
         b.buffers[0] = (struct mfcs_buffer){ .handle = ob->handle, .va = ob->offset, .size = w * h * 64 };
         const uint32_t grid[3] = { w, h, 1 };
         good = run(rk, cn, &b, (w + 7) / 8, (h + 7) / 8, 8, 8, grid);
      }
      if (good && store == 3 && frp) {
         struct mfrp_draw_state st;
         memset(&st, 0, sizeof(st));
         st.pipeline = frp;
         st.fs.textures[0] = mst;
         st.viewport[2] = w; st.viewport[3] = h; st.viewport[5] = 1.0;
         st.depth_compare = 7;
         struct mfrp_pass_desc pd;
         memset(&pd, 0, sizeof(pd));
         pd.width = w;
         pd.height = h;
         pd.color[0] = (struct mfrp_attachment){ .pixel_format = 125, .handle = rdb->handle, .va = rdb->offset,
                                                 .width = w, .height = h, .pitch = w * 16, .load = 2, .store = 1 };
         const struct mfrp_draw dr = { .primitive = 3, .vertex_count = 3, .instance_count = 1 };
         struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
         uint64_t us = 0;
         if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
            mfrp_pass_abort(ps);
            ps = NULL;
         }
         good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
         CHECK(good, "%s: ms_fs_read: %s", cn, err);
      }
      if (good)
         ran++;
      if (good && g_hw) {
         const size_t nsmp = (size_t)w * h * 4;
         size_t bad_ms = 0, bad_res = 0, bad_rd = 0;
         if (store == 3) {
            dump_v3d("ms", cn, "ms", ob->map, nsmp * 16);
            dump_v3d("ms", cn, "rd", rdb->map, (size_t)w * h * 16);
         }
         if (resolvable)
            dump_v3d("ms", cn, "res", rsb->map, (size_t)rpitch * h);
         double worst = 0;
         if (a2c) {
            /* coverage of the alpha-gradient triangle: samples that are not the clear colour */
            size_t cov_v = 0, cov_a = 0;
            const float *g = (const float *)ob->map;
            for (size_t i = 0; i < nsmp; i++) {
               cov_v += fabsf(g[4 * i] - 0.1f) > 0.01f || fabsf(g[4 * i + 2] - 0.3f) > 0.01f;
               cov_a += fabsf(ref_ms[4 * i] - 0.1f) > 0.01f || fabsf(ref_ms[4 * i + 2] - 0.3f) > 0.01f;
            }
            const double rel = cov_a ? fabs((double)cov_v - (double)cov_a) / (double)cov_a : 1.0;
            printf("  %s: %zu covered samples on V3D, %zu on Apple's GPU (%.1f%%)\n", cn, cov_v, cov_a, 100.0 * rel);
            CHECK(rel <= 0.08, "%s: alpha to coverage covers %zu samples, Apple's GPU %zu", cn, cov_v, cov_a);
            if (rel <= 0.08) {
               same++;
               g_pass++;
            }
         } else {
            if (store == 3) {
               const float *g = (const float *)ob->map;
               for (size_t i = 0; i < nsmp; i++) {
                  int off = 0;
                  for (unsigned c = 0; c < 4; c++) {
                     const double e = fabs((double)g[4 * i + c] - (double)ref_ms[4 * i + c]);
                     if (e / ms_tol(pf, ref_ms[4 * i + c]) > worst && e < 0.05)
                        worst = e / ms_tol(pf, ref_ms[4 * i + c]);
                     off |= !(e <= ms_tol(pf, ref_ms[4 * i + c]));
                  }
                  if (off && bad_ms++ < 3)
                     printf("  %s pixel (%zu,%zu) sample %zu: V3D %g %g %g %g, Apple %g %g %g %g\n", cn, i / 4 % w,
                            i / 4 / w, i % 4, g[4 * i], g[4 * i + 1], g[4 * i + 2], g[4 * i + 3], ref_ms[4 * i],
                            ref_ms[4 * i + 1], ref_ms[4 * i + 2], ref_ms[4 * i + 3]);
               }
               const float *r = (const float *)rdb->map;
               /* Blended 8-bit targets (2z10): V3D's TLB blends an 8-bit target at 8-bit
                * precision whatever the colour written (16- or 32-bit floats gave the same result
                * on the Pi): of the 122880 sample channels of the "blend" case, 12832 came out
                * 1/255 below Apple's and 304 above, none further off (hw-2z10). The samples are
                * compared within 1/255 above; their weighted sum (weights 0.1 .. 0.4, adding up
                * to 1) may then be 1/255 off as well. Hardware blend precision; exact results
                * would need the blending done in the fragment function. */
               const double rd_blend8 = blend && bpp == 4 ? 1.0 / 255.0 : 0.0;
               for (size_t i = 0; i < (size_t)w * h; i++) {
                  int off = 0;
                  for (unsigned c = 0; c < 4; c++)
                     off |= !(fabs((double)r[4 * i + c] - (double)ref_rd[4 * i + c]) <=
                              2e-3 + 2e-3 * fabs(ref_rd[4 * i + c]) + rd_blend8);
                  if (off && bad_rd < 3)
                     printf("  %s ms_fs_read (%zu,%zu): V3D %g %g %g %g, Apple %g %g %g %g\n", cn, i % w, i / w, r[4 * i],
                            r[4 * i + 1], r[4 * i + 2], r[4 * i + 3], ref_rd[4 * i], ref_rd[4 * i + 1], ref_rd[4 * i + 2],
                            ref_rd[4 * i + 3]);
                  bad_rd += off;
               }
            }
            for (uint32_t y = 0; y < h && resolvable; y++)
               for (uint32_t x = 0; x < w; x++) {
                  const uint8_t *gv = (const uint8_t *)rsb->map + y * rpitch + x * bpp, *av = ref_res + (y * w + x) * bpp;
                  int off = 0;
                  for (unsigned c = 0; c < 4; c++) {
                     const double a = ms_chan(pf, av, c), e = fabs(ms_chan(pf, gv, c) - a);
                     /* V3D resolves in the TLB (4x decimate), which truncates the average where
                      * Apple's GPU rounds it: kept on the hardware (user decision, 2z4), so a
                      * resolved 8-bit channel may be one LSB below the rounded mean of samples
                      * that already match within one LSB */
                     off |= !(e <= (pf == 70 || pf == 80 ? ms_tol(pf, a) + 1.0 / 255.0 : 2.0 * ms_tol(pf, a)));
                  }
                  if (off && bad_res++ < 3)
                     printf("  %s resolve (%u,%u): V3D %g %g %g %g, Apple %g %g %g %g\n", cn, x, y, ms_chan(pf, gv, 0),
                            ms_chan(pf, gv, 1), ms_chan(pf, gv, 2), ms_chan(pf, gv, 3), ms_chan(pf, av, 0),
                            ms_chan(pf, av, 1), ms_chan(pf, av, 2), ms_chan(pf, av, 3));
               }
            /* edge samples: a coverage decision exactly on a sample may go either way */
            const size_t lim_s = nsmp / 400, lim_p = (size_t)w * h / 400;
            const int ok = bad_ms <= lim_s && bad_res <= lim_p && bad_rd <= lim_p;
            printf("  %s: %zu of %zu samples, %zu of %u resolved pixels, %zu of %u ms_fs_read pixels differ%s\n", cn,
                   bad_ms, store == 3 ? nsmp : 0, bad_res, resolvable ? w * h : 0, bad_rd, store == 3 ? w * h : 0,
                   ok ? "" : " (too many)");
            CHECK(ok, "%s: differs from Apple's GPU", cn);
            if (ok) {
               same++;
               g_pass++;
            }
         }
      }
      if (rp)
         mfrp_pipeline_destroy(rp);
      mf_bo_destroy(&g_tdev, msb);
      mf_bo_destroy(&g_tdev, rsb);
      mf_bo_destroy(&g_tdev, vb);
      mf_bo_destroy(&g_tdev, ob);
      mf_bo_destroy(&g_tdev, rdb);
      free(vtx), free(ref_res), free(ref_ms), free(ref_rd), free(fsbc);
   }
   /* refusals */
   int refused = 0;
   {
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.vs_bitcode = vsbc; d.vs_size = vsn; d.vs_name = "ms_vs";
      snprintf(path, sizeof(path), "%s/ms/ms_fs.bc", dir);
      size_t bn = 0;
      void *fsbc = read_file(path, &bn);
      d.fs_bitcode = fsbc; d.fs_size = bn; d.fs_name = "ms_fs";
      d.rasterization_enabled = 1;
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = 70, .write_mask = 0xf };
      d.sample_count = 2;
      struct mfrp_pipeline *p2 = fsbc ? mfrp_pipeline_create(&d, err, sizeof(err)) : NULL;
      CHECK(fsbc && !p2 && strstr(err, "1 or 4"), "2 samples per pixel not refused (%s)", err);
      refused += fsbc && !p2;
      if (p2)
         mfrp_pipeline_destroy(p2);
      d.sample_count = 4;
      struct mfrp_pipeline *p4 = fsbc ? mfrp_pipeline_create(&d, err, sizeof(err)) : NULL;
      CHECK(p4, "ms_fs 4x: %s", err);
      struct mf_bo *tb = mf_bo_create(&g_tdev, 128 * 32, "ms_1x");
      struct mfrp_pass_desc pd;
      memset(&pd, 0, sizeof(pd));
      pd.width = 16;
      pd.height = 16;
      pd.color[0] = (struct mfrp_attachment){ .pixel_format = 70, .handle = tb->handle, .va = tb->offset, .width = 16,
                                              .height = 16, .pitch = 64, .load = 2, .store = 1 };
      struct mfrp_pass *ps = p4 ? mfrp_pass_begin(&pd, err, sizeof(err)) : NULL;
      if (ps) {
         struct mfrp_draw_state st;
         memset(&st, 0, sizeof(st));
         st.pipeline = p4;
         st.viewport[2] = 16; st.viewport[3] = 16; st.viewport[5] = 1.0;
         st.depth_compare = 7;
         const struct mfrp_draw dr = { .primitive = 3, .vertex_count = 3, .instance_count = 1 };
         const int drew = mfrp_draw(ps, &st, &dr, err, sizeof(err));
         CHECK(!drew && strstr(err, "per pixel"), "4x pipeline in a 1x pass not refused (%s)", err);
         refused += !drew;
         mfrp_pass_abort(ps);
      }
      pd.samples = 4;
      pd.color[0].pitch = 128;   /* the 4x layout: rows of 32 pixels */
      pd.color[0].resolve = 1;
      ps = mfrp_pass_begin(&pd, err, sizeof(err));
      CHECK(!ps && strstr(err, "without a resolve texture"), "resolve without a resolve texture not refused (%s)", err);
      refused += !ps;
      if (ps)
         mfrp_pass_abort(ps);
      /* an integer format: the tile buffer averages 8-bit and 16-bit float formats only */
      pd.color[0].pixel_format = 53;
      pd.color[0].resolve_handle = tb->handle;
      pd.color[0].resolve_va = tb->offset;
      pd.color[0].resolve_pitch = 64;
      ps = mfrp_pass_begin(&pd, err, sizeof(err));
      CHECK(!ps && strstr(err, "cannot be resolved"), "resolve of R32Uint not refused (%s)", err);
      refused += !ps;
      if (ps)
         mfrp_pass_abort(ps);
      /* a 2D texture for ms_read_k's texture2d_ms */
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      b.textures[0] = (struct mfcs_texture){ .handle = tb->handle, .va = tb->offset, .width = 16, .height = 16,
                                             .pitch = 64, .pixel_format = 70 };
      b.buffers[0] = (struct mfcs_buffer){ .handle = tb->handle, .va = tb->offset, .size = 64 * 16 };
      const uint32_t tgs[3] = { 2, 2, 1 }, tpg[3] = { 8, 8, 1 }, grid[3] = { 16, 16, 1 };
      const int ran2d = rk ? mfcs_dispatch(rk, &b, tgs, tpg, grid, err, sizeof(err)) : 1;
      CHECK(!ran2d && strstr(err, "2D multisample"), "2D texture for texture2d_ms not refused (%s)", err);
      refused += !ran2d;
      mf_bo_destroy(&g_tdev, tb);
      if (p4)
         mfrp_pipeline_destroy(p4);
      free(fsbc);
   }
   if (frp)
      mfrp_pipeline_destroy(frp);
   if (rk)
      mfcs_pipeline_destroy(rk);
   free(vsbc), free(fvbc), free(frbc), free(rkbc);
   free(list);
   printf("  multisampling: %d of %d 4x cases run, %d of 5 refusals%s\n", ran, ncases, refused,
          g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  multisampling: %d of %d match Apple's GPU%s\n", same, ran, same == ran && ran == ncases ? ": all" : "");
}

/* Threadgroup buffer arguments ([[threadgroup(n)]]): their lengths come from
 * setThreadgroupMemoryLength:atIndex: (mfcs_bindings.threadgroup_length) and are placed after the
 * kernel's own threadgroup memory per dispatch (tg_capture: Apple's output for one buffer of 1 KB
 * up to the device's 32 KB, two pointers + a float4 reference + the kernel's own array, atomics).
 * A buffer without a length and more than maxThreadgroupMemoryLength in all are refused. With
 * --hw the output is compared with Apple's. */
static void
test_threadgroup_memory(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/tg/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping threadgroup memory: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   static const char *fns[3] = { "tg_rev", "tg_mix", "tg_hist" };
   struct mfcs_pipeline *P[3] = { NULL, NULL, NULL };
   for (int i = 0; i < 3; i++) {
      size_t n = 0;
      snprintf(path, sizeof(path), "%s/tg/%s.bc", dir, fns[i]);
      void *bc = read_file(path, &n);
      CHECK(bc, "no %s", path);
      P[i] = bc ? make(bc, n, fns[i]) : NULL;
      free(bc);
   }
   if (P[0] && P[1] && P[2]) {
      CHECK(mfcs_pipeline_tg_buffer_mask(P[0]) == 1u && mfcs_pipeline_tg_buffer_size(P[0], 0) == 0,
            "tg_rev: one threadgroup buffer, a pointer (mask %x)", mfcs_pipeline_tg_buffer_mask(P[0]));
      CHECK(mfcs_pipeline_tg_buffer_mask(P[1]) == 7u && mfcs_pipeline_tg_buffer_size(P[1], 2) == 16 &&
            mfcs_pipeline_static_shared(P[1]) == 256,
            "tg_mix: threadgroup buffers 0-2 (the float4 reference needs 16 bytes), 256 bytes of its own (%x, %u, %u)",
            mfcs_pipeline_tg_buffer_mask(P[1]), mfcs_pipeline_tg_buffer_size(P[1], 2), mfcs_pipeline_static_shared(P[1]));
      CHECK(mfcs_pipeline_max_threads(P[0]) == 1024 && mfcs_pipeline_max_threads(P[1]) == 1024,
            "tg_rev, tg_mix: threadgroups of up to 1024 threads (coarsened onto 256-invocation workgroups) (%u, %u)",
            mfcs_pipeline_max_threads(P[0]), mfcs_pipeline_max_threads(P[1]));
      /* refusals: no length; more than the device has */
      struct mf_bo *ob = mf_bo_create(&g_tdev, 65536, "tg_neg");
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      const uint32_t k = 4;
      b.buffers[0] = (struct mfcs_buffer){ .handle = ob->handle, .va = ob->offset, .size = 32768 };
      b.buffers[1] = (struct mfcs_buffer){ .handle = ob->handle, .va = ob->offset + 32768, .size = 32768 };
      b.buffers[2] = (struct mfcs_buffer){ .bytes = &k, .bytes_len = 4 };
      const uint32_t tgs[3] = { 1, 1, 1 }, tpg[3] = { 64, 1, 1 };
      int ok = mfcs_dispatch(P[0], &b, tgs, tpg, NULL, err, sizeof(err));
      CHECK(!ok && strstr(err, "has no length"), "tg_rev without setThreadgroupMemoryLength refused (%s)", err);
      b.threadgroup_length[0] = 32769;
      ok = mfcs_dispatch(P[0], &b, tgs, tpg, NULL, err, sizeof(err));
      CHECK(!ok && strstr(err, "maxThreadgroupMemoryLength"), "tg_rev with 32769 bytes refused (%s)", err);
      /* 2z6: tg_mix writes b[l] for every thread, so buffer 1 needs 4 bytes per thread (256 for
       * these 64 threads). Until 2z6 this bound 16 bytes: the kernel wrote 240 bytes past its
       * threadgroup memory, which at a 32 KB total is past the end of the dispatch's shared memory,
       * and V3D's MMU stopped the job (Pi, cand-2z4/2z5: "CSD submit failed"; it ran at 32512
       * bytes and with a larger shared buffer). Not a V3D limit: 32768 bytes run. */
      memset(&b, 0, sizeof(b));
      b.buffers[0] = (struct mfcs_buffer){ .handle = ob->handle, .va = ob->offset, .size = 65536 };
      b.threadgroup_length[0] = 32768 - 256 - 256;
      b.threadgroup_length[1] = 256;
      ok = mfcs_dispatch(P[1], &b, tgs, tpg, NULL, err, sizeof(err));
      CHECK(!ok && strstr(err, "maxThreadgroupMemoryLength"),
            "tg_mix: its own 256 bytes + 32256 + 256 + 16 refused (%s)", err);
      b.threadgroup_length[0] = 32768 - 256 - 256 - 16;
      ok = mfcs_dispatch(P[1], &b, tgs, tpg, NULL, err, sizeof(err));
      CHECK(ok, "tg_mix: its own 256 bytes + 32240 + 256 + 16 (= 32768) runs (%s)", err);
      mf_bo_destroy(&g_tdev, ob);
   }
   int ncases = 0, ran = 0, same = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/tg/%s.txt", dir, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      char fn[16] = { 0 };
      unsigned n = 0, groups = 0, k = 0, len[3] = { 0 };
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%15s %u %u %u %u %u %u", fn, &n, &groups, &k, &len[0], &len[1], &len[2]) : 0;
      free(desc);
      const int f = !strcmp(fn, "tg_rev") ? 0 : !strcmp(fn, "tg_mix") ? 1 : !strcmp(fn, "tg_hist") ? 2 : -1;
      CHECK(got == 7 && f >= 0 && n && groups, "%s: bad description", cn);
      if (got != 7 || f < 0 || !n || !groups || !P[f])
         continue;
      size_t il = 0, rl = 0;
      snprintf(path, sizeof(path), "%s/tg/%s.in", dir, cn);
      uint8_t *in = read_file(path, &il);
      snprintf(path, sizeof(path), "%s/tg/%s.ref", dir, cn);
      uint8_t *ref = read_file(path, &rl);
      const size_t nout = f == 0 ? (size_t)n * groups * k : f == 1 ? (size_t)n * groups : 256u * groups;
      CHECK(in && ref && rl == nout * 4, "%s: incomplete case", cn);
      if (!in || !ref || rl != nout * 4) {
         free(in);
         free(ref);
         continue;
      }
      struct mf_bo *ib = mf_bo_create(&g_tdev, (il + 255u) & ~255u, "tg_in");
      struct mf_bo *ob = mf_bo_create(&g_tdev, (nout * 4 + 255u) & ~255u, "tg_out");
      memcpy(ib->map, in, il);
      memset(ob->map, 0xcd, nout * 4);
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      if (f == 1) {
         b.buffers[0] = (struct mfcs_buffer){ .handle = ob->handle, .va = ob->offset, .size = (uint32_t)nout * 4 };
      } else {
         b.buffers[0] = (struct mfcs_buffer){ .handle = ib->handle, .va = ib->offset, .size = (uint32_t)il };
         b.buffers[1] = (struct mfcs_buffer){ .handle = ob->handle, .va = ob->offset, .size = (uint32_t)nout * 4 };
         b.buffers[2] = (struct mfcs_buffer){ .bytes = &k, .bytes_len = 4 };
      }
      for (unsigned t = 0; t < 3; t++)
         b.threadgroup_length[t] = len[t];
      const bool good = run(P[f], cn, &b, groups, 1, n, 1, NULL);
      if (good)
         ran++;
      if (good && g_hw) {
         int bad = 0;
         for (size_t i = 0; i < nout; i++) {
            bool eq;
            if (f == 2) {
               eq = ((const uint32_t *)ob->map)[i] == ((const uint32_t *)ref)[i];
            } else {
               const float g = ((const float *)ob->map)[i], r = ((const float *)ref)[i];
               eq = fabsf(g - r) <= 1e-5f + 1e-6f * fabsf(r);
            }
            if (!eq && bad++ < 3)
               printf("  %s word %zu: V3D %08x, Apple %08x\n", cn, i, ((const uint32_t *)ob->map)[i],
                      ((const uint32_t *)ref)[i]);
         }
         CHECK(!bad, "%s: %d words differ from Apple's GPU", cn, bad);
         if (!bad) {
            same++;
            g_pass++;
         }
      }
      mf_bo_destroy(&g_tdev, ib);
      mf_bo_destroy(&g_tdev, ob);
      free(in);
      free(ref);
   }
   free(list);
   for (int i = 0; i < 3; i++)
      if (P[i])
         mfcs_pipeline_destroy(P[i]);
   printf("  threadgroup memory: %d of %d cases run (setThreadgroupMemoryLength 16 bytes .. 32 KB)%s\n", ran, ncases,
          g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  threadgroup memory: %d of %d match Apple's GPU%s\n", same, ran, same == ran && ran == ncases ? ": all" : "");
}

/* MPSImage's integral kernels (sum_rgba_columns / sum_rgba_rows, Apple's AIR from
 * MPSImage.framework's default.metallib, copied to DIR/mps/ by the test scripts): they read
 * their source with sample(s, coord, int2(0, k)) - Metal texel offsets - which WindowServer
 * dispatches (live log: "sample with texel offset is not supported"). Checked against a CPU
 * reference on V3D: nearest and linear sampling (pixel coordinates), clamp to edge and to zero,
 * RGBA8 -> RGBA32F (columns) and RGBA32F -> RGBA32F (rows), as MPS chains them. */
static void
test_mps_integral(const char *dir)
{
   static const char *names[2] = { "sum_rgba_columns", "sum_rgba_rows" };
   struct mfcs_pipeline *p[2] = { NULL, NULL };
   void *bc[2] = { NULL, NULL };
   for (int k = 0; k < 2; k++) {
      char path[1024];
      snprintf(path, sizeof(path), "%s/mps/%s.bc", dir, names[k]);
      size_t n;
      bc[k] = read_file(path, &n);
      if (!bc[k]) {
         printf("  (skipping MPS integral kernels: no %s)\n", path);
         goto out;
      }
      p[k] = make(bc[k], n, names[k]);
      if (!p[k])
         goto out;
   }
   const uint32_t W = 37, H = 23;              /* not multiples of 4: the kernels' remainder paths */
   for (int cfg = 0; cfg < 2; cfg++) {
      const bool linear = cfg == 1;
      struct tex src, mid, dst;
      mktex(&src, W + 3, H + 2, 70);
      mktex(&mid, W + 1, H + 1, 125);
      mktex(&dst, W + 1, H + 1, 125);
      for (uint32_t y = 0; y < src.h; y++)
         for (uint32_t x = 0; x < src.w * 4; x++)
            ((uint8_t *)src.bo->map)[y * src.pitch + x] = (uint8_t)rnd();
      /* IntegralParams: source_origin, destination_origin, destination_size (ushort2 each) */
      uint16_t prm[2][6] = { { 2, 1, 1, 0, W, H }, { 1, 0, 0, 1, W, H } };
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      b.samplers[0] = (struct mfcs_sampler){ .valid = 1, .min_linear = linear, .mag_linear = linear,
                                             .addr_s = linear ? MFCS_ADDR_CLAMP_ZERO : MFCS_ADDR_CLAMP_EDGE,
                                             .addr_t = linear ? MFCS_ADDR_CLAMP_ZERO : MFCS_ADDR_CLAMP_EDGE };
      b.buffers[0] = (struct mfcs_buffer){ .bytes = prm[0], .bytes_len = 12 };
      bind_tex(&b, 0, &src);
      bind_tex(&b, 1, &mid);
      const bool ok0 = run(p[0], linear ? "sum_rgba_columns (linear)" : "sum_rgba_columns", &b, 2, 1, 32, 1, NULL);
      b.buffers[0] = (struct mfcs_buffer){ .bytes = prm[1], .bytes_len = 12 };
      bind_tex(&b, 0, &mid);
      bind_tex(&b, 1, &dst);
      const bool ok1 = run(p[1], linear ? "sum_rgba_rows (linear)" : "sum_rgba_rows", &b, 1, 1, 32, 1, NULL);
      if (g_hw && ok0 && ok1) {
         /* reference: mid(1+x, 0+y) = sum over j <= y of sample(src, 2+x, 1+j);
          *            dst(0+x, 1+y) = sum over i <= x of sample(mid, 1+i, 0+y) */
         static float rmid[64][64][4], rdst[64][64][4];
         int bad = 0;
         for (uint32_t x = 0; x < W; x++) {
            float acc[4] = { 0, 0, 0, 0 };
            for (uint32_t y = 0; y < H; y++) {
               float t[4];
               /* nearest: every coordinate is inside, so clamp to edge = clamp to zero here */
               ref_sample(&src, 2.0f + x, 1.0f + y, linear, false, t);
               for (int c = 0; c < 4; c++)
                  rmid[y][1 + x][c] = acc[c] += t[c];
            }
         }
         /* the rows pass samples 'mid' as the GPU wrote it (checked first), so compare it, then
          * build the rows reference from the GPU's 'mid' */
         for (uint32_t y = 0; y < H && bad < 8; y++)
            for (uint32_t x = 0; x < W && bad < 8; x++) {
               float g[4];
               get_texel(&mid, 1 + x, y, g);
               for (int c = 0; c < 4; c++)
                  if (fabsf(g[c] - rmid[y][1 + x][c]) > 1e-3f * (1.0f + fabsf(rmid[y][1 + x][c]))) {
                     printf("  %s cfg %d: mid(%u,%u).%d = %f, expected %f\n", names[0], cfg, 1 + x, y, c, g[c],
                            rmid[y][1 + x][c]);
                     bad++;
                     break;
                  }
            }
         for (uint32_t y = 0; y < H; y++) {
            float acc[4] = { 0, 0, 0, 0 };
            for (uint32_t x = 0; x < W; x++) {
               float t[4];
               ref_sample(&mid, 1.0f + x, (float)y, linear, false, t);   /* row 0, linear: reads row -1 (zero) */
               for (int c = 0; c < 4; c++)
                  rdst[1 + y][x][c] = acc[c] += t[c];
            }
         }
         for (uint32_t y = 0; y < H && bad < 8; y++)
            for (uint32_t x = 0; x < W && bad < 8; x++) {
               float g[4];
               get_texel(&dst, x, 1 + y, g);
               for (int c = 0; c < 4; c++)
                  if (fabsf(g[c] - rdst[1 + y][x][c]) > 1e-3f * (1.0f + fabsf(rdst[1 + y][x][c]))) {
                     printf("  %s cfg %d: dst(%u,%u).%d = %f, expected %f\n", names[1], cfg, x, 1 + y, c, g[c],
                            rdst[1 + y][x][c]);
                     bad++;
                     break;
                  }
            }
         CHECK(!bad, "MPS integral (%s): %d mismatching texel(s)", linear ? "linear, clamp to zero" : "nearest, clamp to edge", bad);
         if (!bad)
            g_pass++;
      }
   }
out:
   for (int k = 0; k < 2; k++) {
      if (p[k])
         mfcs_pipeline_destroy(p[k]);
      free(bc[k]);
   }
}

/* Layered rendering (2r2, tests/graphics/mfcs/lay_capture.m): renderTargetArrayLength passes whose vertex
 * functions write [[render_target_array_index]] (per instance, per provoking vertex, past the
 * pass's layers), with points, lines, strips, a transient depth buffer, loads, a fragment function
 * reading the layer, more tiles than one supertile and 20 layers. Every pipeline is created and
 * every pass encoded; with --hw each slice is compared with Apple's GPU, the slices outside the
 * pass with what they held before. */
/* Is pixel (x, y)'s centre within 1/64 of a pixel of an edge of one of the draw's triangles? (2z9)
 * V3D 7.1 snaps vertex positions to 1/64 of a pixel (CLIPPER_XY_SCALING in 1/64ths, as Mesa's
 * v3dv / v3d use on 7.x); Apple's GPUs to a finer grid. A centre that close to an edge can fall
 * either side of it once the vertices are snapped. On the Pi (cand-2z4) the "strip" case's
 * vertices (28.8, 25.6, ... pixels: not on either grid) put 21 pixels differently, every one with
 * its centre 1/256 pixel or less from an edge: 6 on the two lower edges in each of the 3 slices
 * (uncovered on V3D, covered on Apple's GPU) and 3 in slice 1 on the edge two triangles of
 * different layers share (the other triangle's on the other GPU). Nothing else differs: not a
 * wrong triangle or provoking vertex. Hardware sub-pixel precision; one pixel along an edge, not
 * cumulative. Triangle lists
 * (3) and strips (4) only; vertices: lay_capture's 48-byte records, clip-space xy with w = 1. */
static int
lay_on_edge(const float *vtx, unsigned nv, unsigned prim, unsigned w, unsigned h, unsigned x, unsigned y)
{
   if (prim != 3 && prim != 4)
      return 0;
   const double cx = x + 0.5, cy = y + 0.5;
   const unsigned ntri = prim == 3 ? nv / 3 : (nv >= 3 ? nv - 2 : 0);
   for (unsigned t = 0; t < ntri; t++) {
      unsigned idx[3];
      for (unsigned k = 0; k < 3; k++)
         idx[k] = prim == 3 ? 3 * t + k : t + k;
      double px[3], py[3];
      for (unsigned k = 0; k < 3; k++) {
         const float *v = vtx + idx[k] * 12;
         px[k] = (v[0] + 1.0) * 0.5 * w;
         py[k] = (1.0 - v[1]) * 0.5 * h;
      }
      for (unsigned e = 0; e < 3; e++) {
         const double ax = px[e], ay = py[e], bx = px[(e + 1) % 3], by = py[(e + 1) % 3];
         const double dx = bx - ax, dy = by - ay, len = sqrt(dx * dx + dy * dy);
         if (len <= 0)
            continue;
         const double dist = fabs((cx - ax) * dy - (cy - ay) * dx) / len;
         const double along = ((cx - ax) * dx + (cy - ay) * dy) / (len * len);
         if (dist <= 1.0 / 64.0 && along >= 0.0 && along <= 1.0)
            return 1;
      }
   }
   return 0;
}

static void
test_layered(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/lay/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping layered rendering: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   int ncases = 0, ran = 0, same = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/lay/%s.txt", dir, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      char vsn[64] = { 0 }, fsn[64] = { 0 };
      unsigned pf = 0, w = 0, h = 0, slices = 0, base = 0, length = 0, load = 0, depth = 0, prim = 0, nv = 0, ninst = 0;
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%63s %63s %u %u %u %u %u %u %u %u %u %u %u", vsn, fsn, &pf, &w, &h, &slices,
                                    &base, &length, &load, &depth, &prim, &nv, &ninst) : 0;
      free(desc);
      const unsigned bpp = pf == 115 ? 8 : 4;
      const size_t img = (size_t)w * h * bpp;
      size_t vl = 0, il = 0, ol = 0, vbn = 0, fbn = 0;
      snprintf(path, sizeof(path), "%s/lay/%s.vtx", dir, cn);
      void *vtx = read_file(path, &vl);
      snprintf(path, sizeof(path), "%s/lay/%s.init", dir, cn);
      uint8_t *init = read_file(path, &il);
      snprintf(path, sizeof(path), "%s/lay/%s.out", dir, cn);
      uint8_t *ref = read_file(path, &ol);
      snprintf(path, sizeof(path), "%s/lay/%s.bc", dir, vsn);
      void *vsbc = read_file(path, &vbn);
      snprintf(path, sizeof(path), "%s/lay/%s.bc", dir, fsn);
      void *fsbc = read_file(path, &fbn);
      const int ok_case = got == 13 && w && h && nv && slices && base + length <= slices && vtx && vl == (size_t)nv * 48 &&
                          init && il == img * slices && ref && ol == img * slices && vsbc && fsbc;
      CHECK(ok_case, "lay %s: incomplete case", cn);
      if (!ok_case) {
         free(vtx), free(init), free(ref), free(vsbc), free(fsbc);
         continue;
      }
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.vs_bitcode = vsbc; d.vs_size = vbn; d.vs_name = vsn;
      d.fs_bitcode = fsbc; d.fs_size = fbn; d.fs_name = fsn;
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = pf, .write_mask = 0xf };
      if (depth)
         d.depth_format = 252;
      struct mfrp_pipeline *rp = mfrp_pipeline_create(&d, err, sizeof(err));
      CHECK(rp, "lay %s: %s", cn, err);
      /* the 2D array texture as the plug-in lays it out: rows 64-byte aligned, slices one after the other */
      const uint32_t pitch = (w * bpp + 63u) & ~63u, lstride = (pitch * h + 255u) & ~255u;
      struct mf_bo *tb = mf_bo_create(&g_tdev, lstride * slices, "lay_tex");
      struct mf_bo *vb = mf_bo_create(&g_tdev, (uint32_t)((vl + 255) & ~(size_t)255), "lay_vtx");
      for (unsigned s = 0; s < slices; s++)
         for (unsigned y = 0; y < h; y++)
            memcpy((uint8_t *)tb->map + s * lstride + y * pitch, init + s * img + (size_t)y * w * bpp, (size_t)w * bpp);
      memcpy(vb->map, vtx, vl);
      int good = rp != NULL;
      if (good) {
         struct mfrp_pass_desc pd;
         memset(&pd, 0, sizeof(pd));
         pd.width = w;
         pd.height = h;
         pd.layers = length;
         pd.color[0] = (struct mfrp_attachment){ .pixel_format = pf, .handle = tb->handle,
                                                 .va = tb->offset + base * lstride, .width = w, .height = h,
                                                 .pitch = pitch, .load = (uint8_t)load, .store = 1,
                                                 .clear = { 0.1, 0.2, 0.3, 0.4 }, .layer_stride = lstride };
         if (depth)
            pd.depth = (struct mfrp_attachment){ .pixel_format = 252, .load = 2, .clear = { 1.0 } };
         struct mfrp_draw_state st;
         memset(&st, 0, sizeof(st));
         st.pipeline = rp;
         st.vs.buffers[0] = (struct mfcs_buffer){ .handle = vb->handle, .va = vb->offset, .size = (uint32_t)vl };
         st.viewport[2] = w; st.viewport[3] = h; st.viewport[5] = 1.0;
         st.depth_compare = depth ? 1 : 7;
         st.depth_write = (uint8_t)depth;
         const struct mfrp_draw dr = { .primitive = (uint8_t)prim, .vertex_count = nv, .instance_count = ninst };
         struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
         uint64_t us = 0;
         if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
            mfrp_pass_abort(ps);
            ps = NULL;
         }
         good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
         CHECK(good, "lay %s: %s", cn, err);
      }
      if (good)
         ran++;
      if (good && g_hw) {
         /* triangles: edge pixels may go either way (1 in 400); lines and points are rasterised
          * by rules of their own on each GPU - their pixels are matched within one pixel */
         const int lp = prim <= 2;
         size_t bad = 0, untouched_bad = 0, covered = 0, ties = 0;
         dump_v3d("lay", cn, "out", tb->map, (size_t)lstride * slices);   /* pitch, lstride as above */
         for (unsigned s = 0; s < slices; s++) {
            const int in_pass = s >= base && s < base + length;
            for (unsigned y = 0; y < h; y++)
               for (unsigned x = 0; x < w; x++) {
                  const uint8_t *gv = (const uint8_t *)tb->map + s * lstride + y * pitch + x * bpp;
                  const uint8_t *av = ref + s * img + ((size_t)y * w + x) * bpp;
                  if (!in_pass) {
                     untouched_bad += memcmp(gv, av, bpp) != 0;
                     continue;
                  }
                  int off = 0;
                  for (unsigned c = 0; c < 4; c++)
                     off |= !(fabs(ms_chan(pf, gv, c) - ms_chan(pf, av, c)) <= ms_tol(pf, ms_chan(pf, av, c)));
                  if (off && lay_on_edge((const float *)vtx, nv, prim, w, h, x, y)) {
                     ties++;   /* a centre within V3D's vertex snapping of an edge (lay_on_edge) */
                     off = 0;
                  }
                  if (off && lp) {
                     /* a pixel next to it on Apple's GPU with V3D's value */
                     int near = 0;
                     for (int dy = -1; dy <= 1 && !near; dy++)
                        for (int dx = -1; dx <= 1 && !near; dx++) {
                           const int xx = (int)x + dx, yy = (int)y + dy;
                           if (xx < 0 || yy < 0 || xx >= (int)w || yy >= (int)h)
                              continue;
                           const uint8_t *nv2 = ref + s * img + ((size_t)yy * w + xx) * bpp;
                           int o2 = 0;
                           for (unsigned c = 0; c < 4; c++)
                              o2 |= !(fabs(ms_chan(pf, gv, c) - ms_chan(pf, nv2, c)) <= ms_tol(pf, ms_chan(pf, nv2, c)));
                           near = !o2;
                        }
                     off = !near;
                  }
                  covered++;
                  if (off && bad++ < 3)
                     printf("  lay %s slice %u (%u,%u): V3D %g %g %g %g, Apple %g %g %g %g\n", cn, s, x, y,
                            ms_chan(pf, gv, 0), ms_chan(pf, gv, 1), ms_chan(pf, gv, 2), ms_chan(pf, gv, 3),
                            ms_chan(pf, av, 0), ms_chan(pf, av, 1), ms_chan(pf, av, 2), ms_chan(pf, av, 3));
               }
         }
         const int ok = untouched_bad == 0 && bad <= covered / 400;
         printf("  lay %s: %zu of %zu pixels in the pass's %u layers differ (%zu more within 1/64 pixel of an edge: vertex snapping), %zu "
                "outside it changed%s\n", cn, bad, covered, length, ties, untouched_bad, ok ? "" : " (too many)");
         CHECK(ok, "lay %s: differs from Apple's GPU", cn);
         if (ok) {
            same++;
            g_pass++;
         }
      }
      if (rp)
         mfrp_pipeline_destroy(rp);
      mf_bo_destroy(&g_tdev, tb);
      mf_bo_destroy(&g_tdev, vb);
      free(vtx), free(init), free(ref), free(vsbc), free(fsbc);
   }
   /* refusals: more layers than the binner takes, layered 4x attachments */
   int refused = 0;
   {
      struct mf_bo *tb = mf_bo_create(&g_tdev, 64 * 64 * 4 * 2, "lay_ref");
      const unsigned layers[2] = { MF_MAX_LAYERS + 1, 2 }, samples[2] = { 1, 4 };
      for (int k = 0; k < 2; k++) {
         struct mfrp_pass_desc pd;
         memset(&pd, 0, sizeof(pd));
         pd.width = pd.height = 16;
         pd.layers = layers[k];
         pd.samples = samples[k];
         pd.color[0] = (struct mfrp_attachment){ .pixel_format = 70, .handle = tb->handle, .va = tb->offset, .width = 16,
                                                 .height = 16, .pitch = 128, .load = 2, .store = 1,
                                                 .layer_stride = 4096 };
         struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
         CHECK(!ps, "lay refusal %d: pass began", k);
         if (ps)
            mfrp_pass_abort(ps);
         else
            refused++;
      }
      mf_bo_destroy(&g_tdev, tb);
   }
   free(list);
   printf("  layered rendering: %d of %d cases run, %d/2 refusals%s\n", ran, ncases, refused,
          g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  layered rendering: %d of %d match Apple's GPU\n", same, ncases);
}

/* [[point_size]] / [[point_coord]] (2t), against pt_capture (pt/): every case clears a 2D
 * texture (or a 2D array rendered layered) and draws points, or triangles from a vertex function
 * that writes [[point_size]], with the case's viewport. Points are placed so that no square edge
 * passes through a pixel centre: every pixel must match (colours within one 8-bit step;
 * [[point_coord]] in RGBA32Float within 1/100: V3D places point corners on a 1/64-pixel grid). */
static void
test_points(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/pt/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping points: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   int ncases = 0, ran = 0, same = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/pt/%s.txt", dir, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      char vsn[64] = { 0 }, fsn[64] = { 0 };
      unsigned pf = 0, w = 0, h = 0, slices = 0, prim = 0, nv = 0, vpx = 0, vpy = 0, vpw = 0, vph = 0;
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%63s %63s %u %u %u %u %u %u %u %u %u %u", vsn, fsn, &pf, &w, &h, &slices,
                                    &prim, &nv, &vpx, &vpy, &vpw, &vph) : 0;
      free(desc);
      const unsigned bpp = pf == 125 ? 16 : 4;
      const size_t img = (size_t)w * h * bpp;
      size_t vl = 0, ol = 0, vbn = 0, fbn = 0;
      snprintf(path, sizeof(path), "%s/pt/%s.vtx", dir, cn);
      void *vtx = read_file(path, &vl);
      snprintf(path, sizeof(path), "%s/pt/%s.out", dir, cn);
      uint8_t *ref = read_file(path, &ol);
      snprintf(path, sizeof(path), "%s/pt/%s.bc", dir, vsn);
      void *vsbc = read_file(path, &vbn);
      snprintf(path, sizeof(path), "%s/pt/%s.bc", dir, fsn);
      void *fsbc = read_file(path, &fbn);
      const int ok_case = got == 12 && w && h && nv && slices && vpw && vph && vtx && vl == (size_t)nv * 48 && ref &&
                          ol == img * slices && vsbc && fsbc;
      CHECK(ok_case, "pt %s: incomplete case", cn);
      if (!ok_case) {
         free(vtx), free(ref), free(vsbc), free(fsbc);
         continue;
      }
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.vs_bitcode = vsbc; d.vs_size = vbn; d.vs_name = vsn;
      d.fs_bitcode = fsbc; d.fs_size = fbn; d.fs_name = fsn;
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = pf, .write_mask = 0xf };
      d.topology_class = prim == 0 ? 1 : 0;   /* as pt_capture: the point class for points */
      struct mfrp_pipeline *rp = mfrp_pipeline_create(&d, err, sizeof(err));
      CHECK(rp, "pt %s: %s", cn, err);
      const uint32_t pitch = (w * bpp + 63u) & ~63u, lstride = (pitch * h + 255u) & ~255u;
      struct mf_bo *tb = mf_bo_create(&g_tdev, lstride * slices, "pt_tex");
      struct mf_bo *vb = mf_bo_create(&g_tdev, (uint32_t)((vl + 255) & ~(size_t)255), "pt_vtx");
      memset(tb->map, 0x5a, (size_t)lstride * slices);
      memcpy(vb->map, vtx, vl);
      int good = rp != NULL;
      if (good) {
         struct mfrp_pass_desc pd;
         memset(&pd, 0, sizeof(pd));
         pd.width = w;
         pd.height = h;
         pd.layers = slices > 1 ? slices : 0;
         pd.color[0] = (struct mfrp_attachment){ .pixel_format = pf, .handle = tb->handle, .va = tb->offset, .width = w,
                                                 .height = h, .pitch = pitch, .load = 2, .store = 1,
                                                 .clear = { 0.1, 0.2, 0.3, 0.0 },
                                                 .layer_stride = slices > 1 ? lstride : 0 };
         struct mfrp_draw_state st;
         memset(&st, 0, sizeof(st));
         st.pipeline = rp;
         st.vs.buffers[0] = (struct mfcs_buffer){ .handle = vb->handle, .va = vb->offset, .size = (uint32_t)vl };
         st.viewport[0] = vpx; st.viewport[1] = vpy; st.viewport[2] = vpw; st.viewport[3] = vph; st.viewport[5] = 1.0;
         st.depth_compare = 7;
         const struct mfrp_draw dr = { .primitive = (uint8_t)prim, .vertex_count = nv, .instance_count = 1 };
         struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
         uint64_t us = 0;
         if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
            mfrp_pass_abort(ps);
            ps = NULL;
         }
         good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
         CHECK(good, "pt %s: %s", cn, err);
      }
      if (good)
         ran++;
      if (good && g_hw) {
         size_t bad = 0, drawn_v3d = 0, drawn_apple = 0;
         for (unsigned s = 0; s < slices; s++)
            for (unsigned y = 0; y < h; y++)
               for (unsigned x = 0; x < w; x++) {
                  const uint8_t *gv = (const uint8_t *)tb->map + s * lstride + y * pitch + x * bpp;
                  const uint8_t *av = ref + s * img + ((size_t)y * w + x) * bpp;
                  drawn_v3d += ms_chan(pf, gv, 3) > 0.5;
                  drawn_apple += ms_chan(pf, av, 3) > 0.5;
                  int off = 0;
                  for (unsigned c = 0; c < 4; c++) {
                     const double tol = pf == 125 && c < 2 ? 0.01 : ms_tol(pf, ms_chan(pf, av, c));
                     off |= !(fabs(ms_chan(pf, gv, c) - ms_chan(pf, av, c)) <= tol);
                  }
                  if (off && bad++ < 3)
                     printf("  pt %s slice %u (%u,%u): V3D %g %g %g %g, Apple %g %g %g %g\n", cn, s, x, y,
                            ms_chan(pf, gv, 0), ms_chan(pf, gv, 1), ms_chan(pf, gv, 2), ms_chan(pf, gv, 3),
                            ms_chan(pf, av, 0), ms_chan(pf, av, 1), ms_chan(pf, av, 2), ms_chan(pf, av, 3));
               }
         printf("  pt %s: %zu pixels drawn on V3D, %zu on Apple's GPU, %zu of %zu differ\n", cn, drawn_v3d,
                drawn_apple, bad, (size_t)w * h * slices);
         CHECK(bad == 0, "pt %s: differs from Apple's GPU", cn);
         if (bad == 0) {
            same++;
            g_pass++;
         }
      }
      if (rp)
         mfrp_pipeline_destroy(rp);
      mf_bo_destroy(&g_tdev, tb);
      mf_bo_destroy(&g_tdev, vb);
      free(vtx), free(ref), free(vsbc), free(fsbc);
   }
   free(list);
   printf("  points: %d of %d cases run%s\n", ran, ncases, g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  points: %d of %d match Apple's GPU\n", same, ncases);
}

/* Vertex functions whose results are drawn as points (DIR/<sec>/ from tests/graphics/mfcs/<sec>_capture.m):
 * each case draws 256 one-pixel points carrying its results for vertex v as a flat colour into a
 * 16x16 RGBA32Float target (pa_geom: two triangles), with <sec>_fs. --hw: every pixel bit for bit
 * as on Apple's GPU.
 *   pa (2z11): private arrays and constant tables indexed at run time: zero-filled initialisers
 *      (llvm.memset), struct copies (llvm.memcpy, constant buffer -> private and private ->
 *      private), program-scope 'constant' tables, half and uchar arrays
 *   fm: non-finite arithmetic, conversion to half and half addition
 *      across the overflow threshold, checked exactly against Metal. */
static void
test_vertex_points(const char *dir, const char *sec, const char *label)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/%s/cases.txt", dir, sec);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping %s: no %s)\n", label, path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   size_t fbn = 0, qn = 0;
   snprintf(path, sizeof(path), "%s/%s/%s_fs.bc", dir, sec, sec);
   void *fsbc = read_file(path, &fbn);
   snprintf(path, sizeof(path), "%s/%s/q.bin", dir, sec);
   void *q = read_file(path, &qn);
   CHECK(fsbc && q && qn == 128, "%s: no %s_fs.bc / q.bin", sec, sec);
   int ncases = 0, ran = 0, same = 0;
   const unsigned w = 16, h = 16, pf = 125;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn && fsbc && q; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/%s/%s.txt", dir, sec, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      unsigned prim = 0, nv = 0;
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%u %u", &prim, &nv) : 0;
      free(desc);
      size_t ol = 0, vbn = 0;
      snprintf(path, sizeof(path), "%s/%s/%s.out", dir, sec, cn);
      uint8_t *ref = read_file(path, &ol);
      snprintf(path, sizeof(path), "%s/%s/%s.bc", dir, sec, cn);
      void *vsbc = read_file(path, &vbn);
      const int ok_case = got == 2 && nv && ref && ol == (size_t)w * h * 16 && vsbc;
      CHECK(ok_case, "%s %s: incomplete case", sec, cn);
      if (!ok_case) {
         free(ref), free(vsbc);
         continue;
      }
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.vs_bitcode = vsbc; d.vs_size = vbn; d.vs_name = cn;
      char fs_name[32];
      snprintf(fs_name, sizeof(fs_name), "%s_fs", sec);
      d.fs_bitcode = fsbc; d.fs_size = fbn; d.fs_name = fs_name;
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = pf, .write_mask = 0xf };
      d.topology_class = prim == 0 ? 1 : 0;   /* as the captures: the point class for points */
      struct mfrp_pipeline *rp = mfrp_pipeline_create(&d, err, sizeof(err));
      CHECK(rp, "%s %s: %s", sec, cn, err);
      const uint32_t pitch = (w * 16 + 63u) & ~63u;
      struct mf_bo *tb = mf_bo_create(&g_tdev, pitch * h, "points_tex");
      struct mf_bo *qb = mf_bo_create(&g_tdev, 256, "points_q");
      memset(tb->map, 0x5a, (size_t)pitch * h);
      memcpy(qb->map, q, qn);
      int good = rp != NULL;
      if (good) {
         struct mfrp_pass_desc pd;
         memset(&pd, 0, sizeof(pd));
         pd.width = w;
         pd.height = h;
         pd.color[0] = (struct mfrp_attachment){ .pixel_format = pf, .handle = tb->handle, .va = tb->offset, .width = w,
                                                 .height = h, .pitch = pitch, .load = 2, .store = 1,
                                                 .clear = { 0.1, 0.2, 0.3, 0.0 } };
         struct mfrp_draw_state st;
         memset(&st, 0, sizeof(st));
         st.pipeline = rp;
         st.vs.buffers[0] = (struct mfcs_buffer){ .handle = qb->handle, .va = qb->offset, .size = (uint32_t)qn };
         st.viewport[2] = w; st.viewport[3] = h; st.viewport[5] = 1.0;
         st.depth_compare = 7;
         const struct mfrp_draw dr = { .primitive = (uint8_t)prim, .vertex_count = nv, .instance_count = 1 };
         struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
         uint64_t us = 0;
         if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
            mfrp_pass_abort(ps);
            ps = NULL;
         }
         good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
         CHECK(good, "%s %s: %s", sec, cn, err);
      }
      if (good)
         ran++;
      if (good && g_hw) {
         size_t bad = 0;
         for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++) {
               const float *gv = (const float *)((const uint8_t *)tb->map + y * pitch + x * 16);
               const float *av = (const float *)(ref + ((size_t)y * w + x) * 16);
               if (!memcmp(gv, av, 16))
                  continue;
               if (bad++ < 3)
                  printf("  %s %s (%u,%u): V3D %g %g %g %g, Apple %g %g %g %g\n", sec, cn, x, y, gv[0], gv[1], gv[2], gv[3],
                         av[0], av[1], av[2], av[3]);
            }
         printf("  %s %s: %zu of %u pixels differ\n", sec, cn, bad, w * h);
         CHECK(bad == 0, "%s %s: differs from Apple's GPU", sec, cn);
         if (bad == 0) {
            same++;
            g_pass++;
         }
      }
      if (rp)
         mfrp_pipeline_destroy(rp);
      mf_bo_destroy(&g_tdev, tb);
      mf_bo_destroy(&g_tdev, qb);
      free(ref), free(vsbc);
   }
   free(list);
   free(fsbc), free(q);
   printf("  %s: %d of %d cases run%s\n", label, ran, ncases, g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  %s: %d of %d match Apple's GPU\n", label, same, ncases);
}

/* Depth state of draws (2u, tests/graphics/mfcs/dep_capture.m): a black full-target quad at depth 0.75 written
 * to a Depth32Float attachment, then eight strips at depths just in front of (behind) it with a depth
 * bias, slope scale and clamp; the strips drawn show the offset V3D applied. --hw: every pixel as on
 * Apple's GPU. */
static void
test_depth_state(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/dep/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping depth state: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   size_t vbn = 0, fbn = 0;
   snprintf(path, sizeof(path), "%s/dep/dep_vs.bc", dir);
   void *vsbc = read_file(path, &vbn);
   snprintf(path, sizeof(path), "%s/dep/dep_fs.bc", dir);
   void *fsbc = read_file(path, &fbn);
   struct mfrp_pipeline *rp = NULL;
   if (vsbc && fsbc) {
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.vs_bitcode = vsbc; d.vs_size = vbn; d.vs_name = "dep_vs";
      d.fs_bitcode = fsbc; d.fs_size = fbn; d.fs_name = "dep_fs";
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      d.depth_format = 252;
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = 70, .write_mask = 0xf };
      rp = mfrp_pipeline_create(&d, err, sizeof(err));
      CHECK(rp, "dep: %s", err);
   } else
      CHECK(0, "dep: no dep_vs.bc / dep_fs.bc");
   int ncases = 0, ran = 0, same = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn && rp; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/dep/%s.txt", dir, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      unsigned w = 0, h = 0, nref = 0, np = 0, cmp = 0;
      float bias = 0, slope = 0, clamp = 0;
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%u %u %u %u %u %g %g %g", &w, &h, &nref, &np, &cmp, &bias, &slope, &clamp) : 0;
      free(desc);
      size_t vl = 0, ol = 0;
      snprintf(path, sizeof(path), "%s/dep/%s.vtx", dir, cn);
      void *vtx = read_file(path, &vl);
      snprintf(path, sizeof(path), "%s/dep/%s.out", dir, cn);
      uint8_t *ref = read_file(path, &ol);
      const int ok_case = got == 8 && w && h && nref && np && vtx && vl == (size_t)(nref + np) * 32 && ref &&
                          ol == (size_t)w * h * 4;
      CHECK(ok_case, "dep %s: incomplete case", cn);
      if (!ok_case) {
         free(vtx), free(ref);
         continue;
      }
      const uint32_t pitch = (w * 4 + 63u) & ~63u;
      struct mf_bo *tb = mf_bo_create(&g_tdev, pitch * h, "dep_tex");
      struct mf_bo *vb = mf_bo_create(&g_tdev, (uint32_t)((vl + 255) & ~(size_t)255), "dep_vtx");
      memset(tb->map, 0x5a, (size_t)pitch * h);
      memcpy(vb->map, vtx, vl);
      struct mfrp_pass_desc pd;
      memset(&pd, 0, sizeof(pd));
      pd.width = w;
      pd.height = h;
      pd.color[0] = (struct mfrp_attachment){ .pixel_format = 70, .handle = tb->handle, .va = tb->offset, .width = w,
                                              .height = h, .pitch = pitch, .load = 2, .store = 1,
                                              .clear = { 0.1, 0.2, 0.3, 0.0 } };
      pd.depth = (struct mfrp_attachment){ .pixel_format = 252, .load = 2, .clear = { 1.0 } };
      struct mfrp_draw_state st;
      memset(&st, 0, sizeof(st));
      st.pipeline = rp;
      st.vs.buffers[0] = (struct mfcs_buffer){ .handle = vb->handle, .va = vb->offset, .size = (uint32_t)vl };
      st.viewport[2] = w; st.viewport[3] = h; st.viewport[5] = 1.0;
      st.depth_compare = 7;
      st.depth_write = 1;
      const struct mfrp_draw d0 = { .primitive = 3, .vertex_start = 0, .vertex_count = nref, .instance_count = 1 };
      const struct mfrp_draw d1 = { .primitive = 3, .vertex_start = nref, .vertex_count = np, .instance_count = 1 };
      struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
      int good = ps && mfrp_draw(ps, &st, &d0, err, sizeof(err));
      if (good) {
         st.depth_compare = (uint8_t)cmp;
         st.depth_write = 0;
         st.depth_bias = bias;
         st.depth_slope = slope;
         st.depth_bias_clamp = clamp;
         good = mfrp_draw(ps, &st, &d1, err, sizeof(err));
      }
      if (ps && !good) {
         mfrp_pass_abort(ps);
         ps = NULL;
      }
      uint64_t us = 0;
      good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
      CHECK(good, "dep %s: %s", cn, err);
      if (good)
         ran++;
      if (good && g_hw) {
         size_t bad = 0, slope_rows = 0;
         char rows_v3d[64] = "", rows_apple[64] = "";
         int row_diff[8] = { 0 };
         dump_v3d("dep", cn, "out", tb->map, (size_t)pitch * h);
         for (unsigned i = 0; i < 8 && i * 8 + 4 < w; i++) {
            unsigned rv = 0, ra = 0;
            for (unsigned y = 0; y < h; y++) {
               rv += ((const uint8_t *)tb->map)[y * pitch + (i * 8 + 4) * 4] != 0;
               ra += ref[((size_t)y * w + i * 8 + 4) * 4] != 0;
            }
            row_diff[i] = (int)rv - (int)ra;
            snprintf(rows_v3d + strlen(rows_v3d), sizeof(rows_v3d) - strlen(rows_v3d), " %u", rv);
            snprintf(rows_apple + strlen(rows_apple), sizeof(rows_apple) - strlen(rows_apple), " %u", ra);
         }
         for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++) {
               const uint8_t *gv = (const uint8_t *)tb->map + y * pitch + x * 4, *av = ref + ((size_t)y * w + x) * 4;
               int off = 0;
               for (unsigned c = 0; c < 4; c++)
                  off |= abs((int)gv[c] - (int)av[c]) > 1;
               /* The slope term (2z7): V3D's applied slope offset is a little coarser than Apple's.
                * Measured on the Pi (hw-2z6pre2: the "slope" case's pass again at slope factors 20
                * to 164; probes-2z7/depmodel.py has the row model): V3D draws as if the factor
                * kept 4 bits after the leading one (38 .. 39.5 alike, 40 .. 41.5 alike, 80 .. 82
                * alike) and the result were about 2.5% low (40 acts as 39, 80 as 78, 20 as 19.5).
                * The packet carries the factor like Mesa's v3dv (f187, 40.0 exact); units-only and
                * clamped offsets match Apple exactly. So this is the hardware's slope precision:
                * a strip edge set by the slope term may move by one row (here 1/16 of the strip's
                * depth range, 6e-5 in depth) - invisible, not cumulative. Only cases with a slope
                * factor and only pixels of a strip whose drawn rows differ by one are let through. */
               if (off && slope != 0.0f && x / 8 < 8 && abs(row_diff[x / 8]) == 1) {
                  off = 0;
                  slope_rows++;
               }
               if (off && bad++ < 3)
                  printf("  dep %s (%u,%u): V3D %u %u %u %u, Apple %u %u %u %u\n", cn, x, y, gv[0], gv[1], gv[2], gv[3],
                         av[0], av[1], av[2], av[3]);
            }
         printf("  dep %s: rows drawn per strip: V3D%s, Apple%s; %zu of %u pixels differ (%zu more in a strip one row off: "
                "V3D's slope precision)\n", cn, rows_v3d, rows_apple, bad, w * h, slope_rows);
         CHECK(bad == 0, "dep %s: differs from Apple's GPU", cn);
         if (bad == 0) {
            same++;
            g_pass++;
         }
      }
      mf_bo_destroy(&g_tdev, tb);
      mf_bo_destroy(&g_tdev, vb);
      free(vtx), free(ref);
   }
   if (rp)
      mfrp_pipeline_destroy(rp);
   free(vsbc), free(fsbc), free(list);
   printf("  depth state: %d of %d cases run%s\n", ran, ncases, g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  depth state: %d of %d match Apple's GPU\n", same, ncases);
}

/* Vertex buffer strides (2w): vst_capture's cases - fixed layout strides, and
 * MTLBufferLayoutStrideDynamic layouts with the binding's attributeStride (none: 0) - drawn on
 * V3D, compared with Apple's output with --hw. Each case also checks the attribute record's
 * stride that mfrp chose (mfrp_debug_last_vb_stride). */
static void
test_vertex_stride(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/vst/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping vertex strides: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   size_t vbn = 0, fbn = 0;
   snprintf(path, sizeof(path), "%s/vst/vst_vs.bc", dir);
   void *vsbc = read_file(path, &vbn);
   snprintf(path, sizeof(path), "%s/vst/vst_fs.bc", dir);
   void *fsbc = read_file(path, &fbn);
   CHECK(vsbc && fsbc, "vst: no vst_vs.bc / vst_fs.bc");
   int ncases = 0, ran = 0, same = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn && vsbc && fsbc; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/vst/%s.txt", dir, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      unsigned w = 0, h = 0, nv = 0, rec = 0, lay = 0, ast = 0;
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%u %u %u %u %u %u", &w, &h, &nv, &rec, &lay, &ast) : 0;
      free(desc);
      size_t vl = 0, ol = 0;
      snprintf(path, sizeof(path), "%s/vst/%s.vtx", dir, cn);
      void *vtx = read_file(path, &vl);
      snprintf(path, sizeof(path), "%s/vst/%s.out", dir, cn);
      uint8_t *ref = read_file(path, &ol);
      const int ok_case = got == 6 && w && h && nv && rec && vtx && vl == (size_t)nv * rec && ref && ol == (size_t)w * h * 4;
      CHECK(ok_case, "vst %s: incomplete case", cn);
      if (!ok_case) {
         free(vtx), free(ref);
         continue;
      }
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.vs_bitcode = vsbc; d.vs_size = vbn; d.vs_name = "vst_vs";
      d.fs_bitcode = fsbc; d.fs_size = fbn; d.fs_name = "vst_fs";
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = 70, .write_mask = 0xf };
      d.has_vertex_desc = 1;
      d.attr[0] = (struct mfrp_vertex_attr){ .format = 29, .buffer = 0, .offset = 0 };   /* MTLVertexFormatFloat2 */
      d.attr[1] = (struct mfrp_vertex_attr){ .format = 31, .buffer = 0, .offset = 8 };   /* MTLVertexFormatFloat4 */
      d.layout[0] = (struct mfrp_vertex_layout){ lay ? lay : MFRP_STRIDE_DYNAMIC, 1, 1 };
      struct mfrp_pipeline *rp = mfrp_pipeline_create(&d, err, sizeof(err));
      CHECK(rp, "vst %s: %s", cn, err);
      if (!rp) {
         free(vtx), free(ref);
         continue;
      }
      const uint32_t pitch = (w * 4 + 63u) & ~63u;
      struct mf_bo *tb = mf_bo_create(&g_tdev, pitch * h, "vst_tex");
      struct mf_bo *vb = mf_bo_create(&g_tdev, (uint32_t)((vl + 255) & ~(size_t)255), "vst_vtx");
      memset(tb->map, 0x5a, (size_t)pitch * h);
      memcpy(vb->map, vtx, vl);
      struct mfrp_pass_desc pd;
      memset(&pd, 0, sizeof(pd));
      pd.width = w;
      pd.height = h;
      pd.color[0] = (struct mfrp_attachment){ .pixel_format = 70, .handle = tb->handle, .va = tb->offset, .width = w,
                                              .height = h, .pitch = pitch, .load = 2, .store = 1,
                                              .clear = { 0.1, 0.2, 0.3, 0.0 } };
      struct mfrp_draw_state st;
      memset(&st, 0, sizeof(st));
      st.pipeline = rp;
      st.vs.buffers[0] = (struct mfcs_buffer){ .handle = vb->handle, .va = vb->offset, .size = (uint32_t)vl,
                                               .attr_stride = ast };
      st.viewport[2] = w; st.viewport[3] = h; st.viewport[5] = 1.0;
      const struct mfrp_draw d0 = { .primitive = 3, .vertex_start = 0, .vertex_count = nv, .instance_count = 1 };
      struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
      int good = ps && mfrp_draw(ps, &st, &d0, err, sizeof(err));
      const uint32_t want = lay ? lay : ast, used = mfrp_debug_last_vb_stride();
      CHECK(!good || used == want, "vst %s: attribute record stride %u (want %u)", cn, used, want);
      /* the mirror bound: attributes at 0 and 8, each at most 16 bytes, per vertex */
      struct mfrp_buffer_reads rd = { 0 };
      CHECK(!good || (mfrp_buffer_reads(&st, 0, 0, &rd) && rd.stride == want && rd.fetch_lo == 0 &&
                      rd.fetch_hi == 24 && !rd.per_instance),
            "vst %s: buffer 0 reads stride %u bytes %u..%u", cn, rd.stride, rd.fetch_lo, rd.fetch_hi);
      if (ps && !good) {
         mfrp_pass_abort(ps);
         ps = NULL;
      }
      uint64_t us = 0;
      good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
      CHECK(good, "vst %s: %s", cn, err);
      if (good)
         ran++;
      if (good && g_hw) {
         size_t bad = 0;
         for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++) {
               const uint8_t *gv = (const uint8_t *)tb->map + y * pitch + x * 4, *av = ref + ((size_t)y * w + x) * 4;
               int off = 0;
               for (unsigned c = 0; c < 4; c++)
                  off |= abs((int)gv[c] - (int)av[c]) > 1;
               if (off && bad++ < 3)
                  printf("  vst %s (%u,%u): V3D %u %u %u %u, Apple %u %u %u %u\n", cn, x, y, gv[0], gv[1], gv[2], gv[3],
                         av[0], av[1], av[2], av[3]);
            }
         printf("  vst %s: %zu of %u pixels differ\n", cn, bad, w * h);
         CHECK(bad == 0, "vst %s: differs from Apple's GPU", cn);
         if (bad == 0) {
            same++;
            g_pass++;
         }
      }
      mf_bo_destroy(&g_tdev, tb);
      mf_bo_destroy(&g_tdev, vb);
      mfrp_pipeline_destroy(rp);
      free(vtx), free(ref);
   }
   free(vsbc), free(fsbc), free(list);
   printf("  vertex strides: %d of %d cases run%s\n", ran, ncases, g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  vertex strides: %d of %d match Apple's GPU\n", same, ncases);
}

/* Render pass barriers (2y): bar_capture's cases - draw 0 writes a gradient into attachment A,
 * the barrier (mfrp_pass_barrier), draw 1 reads A as a texture and writes its inverse into
 * attachment B. Each case checks that the barrier ended the pass's job (mfrp_debug_pass_barriers);
 * with --hw B is compared with the output Metal defines (Apple's GPUs have no such barriers). */
static void
test_barrier(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/bar/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping render pass barriers: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   size_t vbn = 0, f0n = 0, f1n = 0;
   snprintf(path, sizeof(path), "%s/bar/bar_vs.bc", dir);
   void *vsbc = read_file(path, &vbn);
   snprintf(path, sizeof(path), "%s/bar/bar_fs0.bc", dir);
   void *f0bc = read_file(path, &f0n);
   snprintf(path, sizeof(path), "%s/bar/bar_fs1.bc", dir);
   void *f1bc = read_file(path, &f1n);
   CHECK(vsbc && f0bc && f1bc, "bar: no bar_vs.bc / bar_fs0.bc / bar_fs1.bc");
   int ncases = 0, ran = 0, same = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn && vsbc && f0bc && f1bc; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/bar/%s.txt", dir, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      unsigned w = 0, h = 0, kind = 0, depth = 0;
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%u %u %u %u", &w, &h, &kind, &depth) : 0;
      free(desc);
      size_t ol = 0;
      snprintf(path, sizeof(path), "%s/bar/%s.out", dir, cn);
      uint8_t *ref = read_file(path, &ol);
      const int ok_case = got == 4 && w && h && ref && ol == (size_t)w * h * 4;
      CHECK(ok_case, "bar %s: incomplete case", cn);
      if (!ok_case) {
         free(ref);
         continue;
      }
      struct mfrp_pipeline *rp[2] = { NULL, NULL };
      for (int k = 0; k < 2; k++) {
         struct mfrp_pipeline_desc d;
         memset(&d, 0, sizeof(d));
         d.vs_bitcode = vsbc; d.vs_size = vbn; d.vs_name = "bar_vs";
         d.fs_bitcode = k ? f1bc : f0bc; d.fs_size = k ? f1n : f0n; d.fs_name = k ? "bar_fs1" : "bar_fs0";
         d.rasterization_enabled = 1;
         d.sample_count = 1;
         d.depth_format = depth ? 252 : 0;
         d.color[0] = (struct mfrp_color_desc){ .pixel_format = 70, .write_mask = k ? 0 : 0xf };
         d.color[1] = (struct mfrp_color_desc){ .pixel_format = 70, .write_mask = k ? 0xf : 0 };
         rp[k] = mfrp_pipeline_create(&d, err, sizeof(err));
         CHECK(rp[k], "bar %s pipeline %d: %s", cn, k, err);
      }
      if (!rp[0] || !rp[1]) {
         for (int k = 0; k < 2; k++)
            if (rp[k])
               mfrp_pipeline_destroy(rp[k]);
         free(ref);
         continue;
      }
      const uint32_t pitch = (w * 4 + 63u) & ~63u;
      struct mf_bo *ab = mf_bo_create(&g_tdev, pitch * h, "bar_a"), *bb = mf_bo_create(&g_tdev, pitch * h, "bar_b");
      memset(ab->map, 0x5a, (size_t)pitch * h);
      memset(bb->map, 0x5a, (size_t)pitch * h);
      struct mfrp_pass_desc pd;
      memset(&pd, 0, sizeof(pd));
      pd.width = w;
      pd.height = h;
      for (int k = 0; k < 2; k++)
         pd.color[k] = (struct mfrp_attachment){ .pixel_format = 70, .handle = (k ? bb : ab)->handle,
                                                 .va = (k ? bb : ab)->offset, .width = w, .height = h, .pitch = pitch,
                                                 .load = 2, .store = 1, .clear = { 0.1, 0.2, 0.3, 1.0 } };
      if (depth)
         pd.depth = (struct mfrp_attachment){ .pixel_format = 252, .load = 2, .clear = { 1.0 } };
      struct mfrp_draw_state st;
      memset(&st, 0, sizeof(st));
      st.viewport[2] = w; st.viewport[3] = h; st.viewport[5] = 1.0;
      st.depth_compare = depth ? 1 : 7;   /* MTLCompareFunctionLess / Always */
      st.depth_write = depth ? 1 : 0;
      const struct mfrp_draw d6 = { .primitive = 3, .vertex_start = 0, .vertex_count = 6, .instance_count = 1 };
      const float q0[4] = { -1, 0.25f, 1, 0 }, q1[4] = { -1, 0.5f, 0, 0 }, q2[4] = { 0, 0.1f, 1, 0 };
      struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
      st.pipeline = rp[0];
      st.vs.buffers[0] = (struct mfcs_buffer){ .bytes = q0, .bytes_len = 16 };
      int good = ps && mfrp_draw(ps, &st, &d6, err, sizeof(err));
      good = good && mfrp_pass_barrier(ps, err, sizeof(err));
      const uint32_t nbar = good ? mfrp_debug_pass_barriers(ps) : 0;
      CHECK(!good || nbar == 1, "bar %s: the barrier ended %u jobs (want 1)", cn, nbar);
      if (good) {
         st.pipeline = rp[1];
         st.fs.textures[0] = (struct mfcs_texture){ .handle = ab->handle, .va = ab->offset, .width = w, .height = h,
                                                    .pitch = pitch, .pixel_format = 70 };
         st.vs.buffers[0] = (struct mfcs_buffer){ .bytes = depth ? q1 : q0, .bytes_len = 16 };
         good = mfrp_draw(ps, &st, &d6, err, sizeof(err));
         if (good && depth) {
            st.vs.buffers[0] = (struct mfcs_buffer){ .bytes = q2, .bytes_len = 16 };
            good = mfrp_draw(ps, &st, &d6, err, sizeof(err));
         }
      }
      /* a barrier with nothing drawn since: no further job */
      good = good && mfrp_pass_barrier(ps, err, sizeof(err)) && mfrp_pass_barrier(ps, err, sizeof(err));
      CHECK(!good || mfrp_debug_pass_barriers(ps) == 2, "bar %s: %u jobs ended by barriers (want 2: an empty one ends none)",
            cn, mfrp_debug_pass_barriers(ps));
      if (ps && !good) {
         mfrp_pass_abort(ps);
         ps = NULL;
      }
      uint64_t us = 0;
      good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
      CHECK(good, "bar %s: %s", cn, err);
      if (good)
         ran++;
      if (good && g_hw) {
         size_t bad = 0;
         for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++) {
               const uint8_t *gv = (const uint8_t *)bb->map + y * pitch + x * 4, *av = ref + ((size_t)y * w + x) * 4;
               int off = 0;
               for (unsigned c = 0; c < 4; c++)
                  off |= abs((int)gv[c] - (int)av[c]) > 1;
               if (off && bad++ < 3)
                  printf("  bar %s (%u,%u): V3D %u %u %u %u, expected %u %u %u %u\n", cn, x, y, gv[0], gv[1], gv[2], gv[3],
                         av[0], av[1], av[2], av[3]);
            }
         printf("  bar %s: %zu of %u pixels differ\n", cn, bad, w * h);
         CHECK(bad == 0, "bar %s: differs from what Metal defines", cn);
         if (bad == 0) {
            same++;
            g_pass++;
         }
      }
      mf_bo_destroy(&g_tdev, ab);
      mf_bo_destroy(&g_tdev, bb);
      for (int k = 0; k < 2; k++)
         mfrp_pipeline_destroy(rp[k]);
      free(ref);
   }
   free(vsbc), free(f0bc), free(f1bc), free(list);
   printf("  render pass barriers: %d of %d cases run%s\n", ran, ncases, g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  render pass barriers: %d of %d match Metal's definition\n", same, ncases);
}

/* The depth bounds test (2z): dbt_capture's cases - depth 0.2 / 0.8 stored in the left / right
 * half, then the case's bounds (mfrp_draw_state.depth_bounds) and two red draws. Offline each case
 * checks the jobs' packets (CFG_BITS' depth bounds test on for exactly the two bounded draws, with
 * the case's DEPTH_BOUNDS_TEST_LIMITS; none without bounds); with --hw the colour target is
 * compared with this Mac's GPU's. */
static void
test_depth_bounds(const char *dir)
{
   char path[1200], err[512];
   size_t listn = 0;
   snprintf(path, sizeof(path), "%s/dbt/cases.txt", dir);
   char *list = read_file(path, &listn);
   if (!list) {
      printf("  (skipping depth bounds: no %s)\n", path);
      return;
   }
   list = realloc(list, listn + 1);
   list[listn] = 0;
   size_t vbn = 0, fbn = 0;
   snprintf(path, sizeof(path), "%s/dbt/dbt_vs.bc", dir);
   void *vsbc = read_file(path, &vbn);
   snprintf(path, sizeof(path), "%s/dbt/dbt_fs.bc", dir);
   void *fsbc = read_file(path, &fbn);
   struct mfrp_pipeline *rp = NULL;
   if (vsbc && fsbc) {
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.vs_bitcode = vsbc; d.vs_size = vbn; d.vs_name = "dbt_vs";
      d.fs_bitcode = fsbc; d.fs_size = fbn; d.fs_name = "dbt_fs";
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      d.depth_format = 252;
      d.color[0] = (struct mfrp_color_desc){ .pixel_format = 70, .write_mask = 0xf };
      rp = mfrp_pipeline_create(&d, err, sizeof(err));
   }
   CHECK(rp, "dbt pipeline: %s", vsbc && fsbc ? err : "no dbt_vs.bc / dbt_fs.bc");
   int ncases = 0, ran = 0, same = 0;
   char *save = NULL;
   for (char *cn = strtok_r(list, "\n", &save); cn && rp; cn = strtok_r(NULL, "\n", &save)) {
      if (!cn[0])
         continue;
      ncases++;
      snprintf(path, sizeof(path), "%s/dbt/%s.txt", dir, cn);
      size_t dl = 0;
      char *desc = read_file(path, &dl);
      unsigned w = 0, h = 0, set = 0, cmp = 0, wr = 0;
      float mn = 0, mx = 0, zb = 0, zt = 0;
      if (desc)
         desc = realloc(desc, dl + 1), desc[dl] = 0;
      const int got = desc ? sscanf(desc, "%u %u %u %f %f %u %u %f %f", &w, &h, &set, &mn, &mx, &cmp, &wr, &zb, &zt) : 0;
      free(desc);
      size_t ol = 0;
      snprintf(path, sizeof(path), "%s/dbt/%s.out", dir, cn);
      uint8_t *ref = read_file(path, &ol);
      const int ok_case = got == 9 && w && h && ref && ol == (size_t)w * h * 4;
      CHECK(ok_case, "dbt %s: incomplete case", cn);
      if (!ok_case) {
         free(ref);
         continue;
      }
      const uint32_t pitch = (w * 4 + 63u) & ~63u;
      struct mf_bo *cbo = mf_bo_create(&g_tdev, pitch * h, "dbt_c");
      memset(cbo->map, 0x5a, (size_t)pitch * h);
      struct mfrp_pass_desc pd;
      memset(&pd, 0, sizeof(pd));
      pd.width = w;
      pd.height = h;
      pd.color[0] = (struct mfrp_attachment){ .pixel_format = 70, .handle = cbo->handle, .va = cbo->offset, .width = w,
                                              .height = h, .pitch = pitch, .load = 2, .store = 1, .clear = { 0, 0, 0, 1 } };
      pd.depth = (struct mfrp_attachment){ .pixel_format = 252, .load = 2, .clear = { 0.5 } };
      struct mfrp_draw_state st;
      memset(&st, 0, sizeof(st));
      st.pipeline = rp;
      st.viewport[2] = w; st.viewport[3] = h; st.viewport[5] = 1.0;
      st.depth_compare = 7;
      st.depth_write = 1;
      const struct mfrp_draw d6 = { .primitive = 3, .vertex_start = 0, .vertex_count = 6, .instance_count = 1 };
      const float black[4] = { 0, 0, 0, 1 }, red[4] = { 1, 0, 0, 1 };
      const float ql[4] = { -1, -1, 0, 1 }, qr[4] = { 0, -1, 1, 1 }, qb[4] = { -1, -1, 1, 0 }, qt[4] = { -1, 0, 1, 1 };
      const float z2 = 0.2f, z8 = 0.8f;
      memset(&g_cl_stats, 0, sizeof(g_cl_stats));
      g_cl_check = 1;
      struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
      int good = ps != NULL;
      const float *quad[4] = { ql, qr, qb, qt }, *zs[4] = { &z2, &z8, &zb, &zt };
      for (int k = 0; good && k < 4; k++) {
         if (k == 2) {
            st.depth_bounds = (uint8_t)set;
            st.depth_bounds_min = mn;
            st.depth_bounds_max = mx;
            st.depth_compare = (uint8_t)cmp;
            st.depth_write = (uint8_t)wr;
         }
         st.vs.buffers[0] = (struct mfcs_buffer){ .bytes = quad[k], .bytes_len = 16 };
         st.vs.buffers[1] = (struct mfcs_buffer){ .bytes = zs[k], .bytes_len = 4 };
         st.fs.buffers[0] = (struct mfcs_buffer){ .bytes = k < 2 ? black : red, .bytes_len = 16 };
         good = mfrp_draw(ps, &st, &d6, err, sizeof(err));
      }
      if (ps && !good) {
         mfrp_pass_abort(ps);
         ps = NULL;
      }
      uint64_t us = 0;
      good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
      g_cl_check = 0;
      CHECK(good, "dbt %s: %s", cn, err);
      if (good)
         ran++;
      if (good && !g_hw) {
         const uint32_t want = set ? 2 : 0;
         CHECK(g_cl_stats.errors == 0, "dbt %s: %u validation error(s) in the jobs", cn, g_cl_stats.errors);
         CHECK(g_cl_stats.depth_bounds_draws == want, "dbt %s: %u of %u draws with the depth bounds test (want %u)", cn,
               g_cl_stats.depth_bounds_draws, g_cl_stats.draws, want);
         CHECK(!set || (g_cl_stats.depth_bounds_min == mn && g_cl_stats.depth_bounds_max == mx),
               "dbt %s: DEPTH_BOUNDS_TEST_LIMITS [%g, %g] (want [%g, %g])", cn, g_cl_stats.depth_bounds_min,
               g_cl_stats.depth_bounds_max, mn, mx);
         printf("  dbt %s: %u of %u draws bounded [%g, %g]\n", cn, g_cl_stats.depth_bounds_draws, g_cl_stats.draws,
                g_cl_stats.depth_bounds_min, g_cl_stats.depth_bounds_max);
      }
      if (good && g_hw) {
         size_t bad = 0;
         for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++) {
               const uint8_t *gv = (const uint8_t *)cbo->map + y * pitch + x * 4, *av = ref + ((size_t)y * w + x) * 4;
               if (memcmp(gv, av, 4) && bad++ < 3)
                  printf("  dbt %s (%u,%u): V3D %u %u %u %u, Apple %u %u %u %u\n", cn, x, y, gv[0], gv[1], gv[2], gv[3],
                         av[0], av[1], av[2], av[3]);
            }
         printf("  dbt %s: %zu of %u pixels differ\n", cn, bad, w * h);
         CHECK(bad == 0, "dbt %s: differs from this Mac's GPU", cn);
         if (bad == 0) {
            same++;
            g_pass++;
         }
      }
      mf_bo_destroy(&g_tdev, cbo);
      free(ref);
   }
   if (rp)
      mfrp_pipeline_destroy(rp);
   free(vsbc), free(fsbc), free(list);
   printf("  depth bounds: %d of %d cases run%s\n", ran, ncases, g_hw ? "" : " (their output is compared with --hw)");
   if (g_hw)
      printf("  depth bounds: %d of %d match this Mac's GPU\n", same, ncases);
}

/* Which threads form a quad (thread_index_in_quadgroup, quad_shuffle_xor): qmap_capture's qmap_k
 * (a kernel, 2D threadgroups: Apple's quads are 4 consecutive threads), qmap_t (a tile function:
 * 2x2 quads in tile_thread()'s order) and qmap_h (the same with half4 shuffles, as QuartzCore's
 * tile_downsample_* do) at 4x4, 8x8 and 16x16. Each thread writes its position,
 * quad lane and the positions quad_shuffle_xor 1 and 2 give it; with --hw this must equal Apple's
 * (2z2 hardware run: tile_downsample_4/8 and tile_average_luma_quad, which sum quads, differed). */
static void
test_quad_map(const char *dir)
{
   char path[1200], err[512];
   static const unsigned sizes[3][2] = { { 4, 4 }, { 8, 8 }, { 16, 16 } };
   int ran = 0, same = 0;
   for (int kind = 0; kind < 3; kind++) {
      const int tile = kind > 0;
      const char kc = "kth"[kind];
      size_t n = 0;
      snprintf(path, sizeof(path), "%s/qmap/qmap_%c.bc", dir, kc);
      void *bc = read_file(path, &n);
      if (!bc) {
         printf("  (skipping quad map: no %s)\n", path);
         return;
      }
      const char fname[7] = { 'q', 'm', 'a', 'p', '_', kc, 0 };
      struct mfcs_pipeline *p = mfcs_pipeline_create(bc, n, fname, NULL, err, sizeof(err));
      free(bc);
      CHECK(p, "qmap_%c: %s", kc, err);
      if (!p)
         continue;
      for (unsigned s = 0; s < 3; s++) {
         const unsigned w = sizes[s][0], h = sizes[s][1], nt = w * h;
         struct mf_bo *ob = mf_bo_create(&g_tdev, nt * 16, "qmap_out");
         struct mf_bo *att = mf_bo_create(&g_tdev, 32 * 32 * 8, "qmap_att");
         memset(ob->map, 0xff, nt * 16);
         memset(att->map, 0, 32 * 32 * 8);
         struct mfcs_bindings b;
         memset(&b, 0, sizeof(b));
         b.buffers[0] = (struct mfcs_buffer){ .handle = ob->handle, .va = ob->offset, .size = nt * 16 };
         if (tile) {
            b.textures[MFCS_TILE_RT_SLOT(0)] = (struct mfcs_texture){ .handle = att->handle, .va = att->offset, .width = 32,
                                                                      .height = 32, .pitch = 32 * 8, .pixel_format = 115 };
            b.imageblock_width = b.imageblock_height = 32;
         }
         const uint32_t groups[3] = { 1, 1, 1 }, tg[3] = { w, h, 1 };
         const int ok = mfcs_dispatch(p, &b, groups, tg, NULL, err, sizeof(err));
         CHECK(ok, "qmap_%c %ux%u: %s", kc, w, h, err);
         if (ok)
            ran++;
         if (ok && g_hw) {
            size_t rl = 0;
            snprintf(path, sizeof(path), "%s/qmap/qmap_%c_%ux%u.ref", dir, kc, w, h);
            uint32_t *ref = read_file(path, &rl);
            const uint32_t *g = ob->map;
            unsigned bad = 0;
            for (unsigned i = 0; ref && rl == nt * 16 && i < nt; i++)
               if (memcmp(&g[4 * i], &ref[4 * i], 16) && bad++ < 4)
                  printf("  qmap_%c %ux%u thread %u: V3D (%u,%u) q%u ^1 (%u,%u) ^2 (%u,%u), Apple (%u,%u) q%u ^1 (%u,%u) ^2 (%u,%u)\n",
                         kc, w, h, i, g[4 * i] & 255, g[4 * i] >> 8, g[4 * i + 1], g[4 * i + 2] & 255,
                         g[4 * i + 2] >> 8, g[4 * i + 3] & 255, g[4 * i + 3] >> 8, ref[4 * i] & 255, ref[4 * i] >> 8,
                         ref[4 * i + 1], ref[4 * i + 2] & 255, ref[4 * i + 2] >> 8, ref[4 * i + 3] & 255,
                         ref[4 * i + 3] >> 8);
            CHECK(ref && rl == nt * 16 && !bad, "qmap_%c %ux%u: %u threads differ from Apple's GPU", kc, w, h, bad);
            if (ref && rl == nt * 16 && !bad) {
               same++;
               g_pass++;
            }
            free(ref);
         }
         mf_bo_destroy(&g_tdev, ob);
         mf_bo_destroy(&g_tdev, att);
      }
      mfcs_pipeline_destroy(p);
   }
   printf("  quad map: %d of 9 cases run%s\n", ran, g_hw ? "" : " (compared with --hw)");
   if (g_hw)
      printf("  quad map: %d of 9 match this Mac's GPU\n", same);
}

/* A kernel's statically linked visible functions (2z2, mfcs_pipeline_create_linked): lnk_capture's
 * lnk_k calls lnk_f (linkedFunctions.functions) and lnk_g (.privateFunctions). Without them the
 * kernel is refused, as Apple refuses it; with them it is made and run (256 threads, 64 per
 * threadgroup); with --hw the output must equal Apple's bit for bit (exact float arithmetic). */
static void
test_cs_linked(const char *dir)
{
   char path[1200], err[512];
   size_t kn = 0, fn = 0, gn = 0, il = 0, rl = 0;
   snprintf(path, sizeof(path), "%s/lnk/lnk_k.bc", dir);
   void *kbc = read_file(path, &kn);
   if (!kbc) {
      printf("  (skipping linked functions: no %s)\n", path);
      return;
   }
   snprintf(path, sizeof(path), "%s/lnk/lnk_f.bc", dir);
   void *fbc = read_file(path, &fn);
   snprintf(path, sizeof(path), "%s/lnk/lnk_g.bc", dir);
   void *gbc = read_file(path, &gn);
   snprintf(path, sizeof(path), "%s/lnk/lnk.in", dir);
   uint8_t *in = read_file(path, &il);
   snprintf(path, sizeof(path), "%s/lnk/lnk.ref", dir);
   uint8_t *ref = read_file(path, &rl);
   const unsigned N = 256;
   CHECK(fbc && gbc && in && ref && il == N * 4 && rl == N * 4, "lnk: incomplete capture");
   struct mfcs_pipeline *p0 = mfcs_pipeline_create(kbc, kn, "lnk_k", NULL, err, sizeof(err));
   CHECK(!p0 && strstr(err, "lnk_f"), "lnk_k without its linked functions refused, naming lnk_f (%s)", p0 ? "made" : err);
   if (p0)
      mfcs_pipeline_destroy(p0);
   const struct mfrp_linked_function lf[2] = { { "lnk_f", fbc, fn }, { "lnk_g", gbc, gn } };
   struct mfcs_pipeline *p = fbc && gbc ? mfcs_pipeline_create_linked(kbc, kn, "lnk_k", NULL, lf, 2, err, sizeof(err)) : NULL;
   CHECK(p, "lnk_k with lnk_f and lnk_g linked: %s", p ? "made" : err);
   int ran = 0, same = 0;
   if (p && in && ref && il == N * 4 && rl == N * 4) {
      struct mf_bo *ib = mf_bo_create(&g_tdev, N * 4, "lnk_in"), *ob = mf_bo_create(&g_tdev, N * 4, "lnk_out");
      memcpy(ib->map, in, N * 4);
      memset(ob->map, 0xff, N * 4);
      struct mfcs_bindings b;
      memset(&b, 0, sizeof(b));
      b.buffers[0] = (struct mfcs_buffer){ .handle = ib->handle, .va = ib->offset, .size = N * 4 };
      b.buffers[1] = (struct mfcs_buffer){ .handle = ob->handle, .va = ob->offset, .size = N * 4 };
      const uint32_t grid[3] = { N, 1, 1 };
      if (run(p, "lnk_k", &b, N / 64, 1, 64, 1, grid)) {
         ran = 1;
         if (g_hw) {
            unsigned bad = 0;
            const float *gv = ob->map, *av = (const float *)ref;
            for (unsigned i = 0; i < N; i++)
               if (memcmp(&gv[i], &av[i], 4) && bad++ < 3)
                  printf("  lnk o[%u]: V3D %g, Apple %g\n", i, gv[i], av[i]);
            printf("  lnk: %u of %u values differ\n", bad, N);
            CHECK(bad == 0, "lnk_k: differs from this Mac's GPU");
            if (!bad) {
               same = 1;
               g_pass++;
            }
         }
      }
      mf_bo_destroy(&g_tdev, ib);
      mf_bo_destroy(&g_tdev, ob);
   }
   if (p)
      mfcs_pipeline_destroy(p);
   free(kbc), free(fbc), free(gbc), free(in), free(ref);
   printf("  linked functions: %d of 1 case run%s\n", ran, g_hw ? "" : " (its output is compared with --hw)");
   if (g_hw)
      printf("  linked functions: %d of 1 match this Mac's GPU\n", same);
}

/* --rp DIR: application render pipelines captured from a process (rbdump: pNNN.txt with the
 * descriptor, pNNN_vs_*.bc / pNNN_fs_*.bc with the specialised AIR). Each pipeline is
 * created, a variant compiled through one draw (every declared texture bound as RGBA16F, all
 * buffers unbound) and the pass encoded.
 * --rp-all DIR: all pipelines are created first, then each is drawn (as an application that
 * creates its pipelines up front): each draw requests its own variant. */
#define RP_TEST_MAX 256
static uint64_t
now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
static int
test_rp(const char *dir, int create_all)
{
   char path[1024];
   unsigned n = 0, ok = 0;
   static struct mfrp_pipeline *made[RP_TEST_MAX];
   static char made_err[RP_TEST_MAX][512];
   static struct mfrp_pipeline_desc made_desc[RP_TEST_MAX];
   static char made_names[RP_TEST_MAX][2][160];
   static void *made_bc[RP_TEST_MAX][2];
   const uint64_t t_start = now_us();
   for (int pass = create_all ? 0 : 1; pass < 2; pass++)
   for (unsigned i = 0; i < RP_TEST_MAX; i++) {
      if (pass == 1 && create_all) {
         if (i >= n)
            break;
         goto draw;
      }
      snprintf(path, sizeof(path), "%s/p%03u.txt", dir, i);
      FILE *f = fopen(path, "r");
      if (!f)
         break;
      struct mfrp_pipeline_desc d;
      memset(&d, 0, sizeof(d));
      d.rasterization_enabled = 1;
      d.sample_count = 1;
      char line[512], vname[160] = "", fname[160] = "";
      static char lnames[8][160];
      static struct mfrp_linked_function lfs[8];
      unsigned nl = 0;
      while (fgets(line, sizeof(line), f)) {
         unsigned ci, fmt, bl, s0, d0, o0, s1, d1, o1, mask, dep, sten;
         if (sscanf(line, "vertex %159s", vname) == 1 || sscanf(line, "fragment %159s", fname) == 1)
            continue;
         if (nl < 8 && sscanf(line, "linked %159s", lnames[nl]) == 1) {
            snprintf(path, sizeof(path), "%s/p%03u_link%u_%s.bc", dir, i, nl, lnames[nl]);
            lfs[nl].name = lnames[nl];
            lfs[nl].bitcode = read_file(path, &lfs[nl].size);
            nl++;
            continue;
         }
         if (sscanf(line, "color%u fmt %u blend %u rgb %u %u op %u a %u %u op %u mask %u", &ci, &fmt, &bl, &s0, &d0,
                    &o0, &s1, &d1, &o1, &mask) == 10 && ci < MFRP_MAX_RTS) {
            struct mfrp_color_desc *c = &d.color[ci];
            c->pixel_format = fmt; c->blend = bl; c->src_rgb = s0; c->dst_rgb = d0; c->op_rgb = o0;
            c->src_a = s1; c->dst_a = d1; c->op_a = o1; c->write_mask = mask;
         } else if (sscanf(line, "depth %u stencil %u", &dep, &sten) == 2) {
            d.depth_format = dep;
            d.stencil_format = sten;
         }
      }
      fclose(f);
      size_t vn = 0, fn = 0;
      snprintf(path, sizeof(path), "%s/p%03u_vs_%s.bc", dir, i, vname);
      void *vbc = read_file(path, &vn);
      snprintf(path, sizeof(path), "%s/p%03u_fs_%s.bc", dir, i, fname);
      void *fbc = read_file(path, &fn);
      d.vs_bitcode = vbc; d.vs_size = vn; d.vs_name = vname;
      d.fs_bitcode = fbc; d.fs_size = fn; d.fs_name = fname;
      d.fs_linked = nl ? lfs : NULL; d.fs_linked_count = nl;
      if (getenv("RP_NO_LINKED"))
         d.fs_linked_count = 0;
      n++;
      char err[512] = "";
      struct mfrp_pipeline *p = vbc && fbc ? mfrp_pipeline_create(&d, err, sizeof(err)) : NULL;
      if (create_all) {
         made[i] = p;
         snprintf(made_err[i], sizeof(made_err[i]), "%s", err);
         memcpy(made_names[i][0], vname, sizeof(vname));
         memcpy(made_names[i][1], fname, sizeof(fname));
         made_desc[i] = d;
         made_desc[i].vs_name = made_names[i][0];
         made_desc[i].fs_name = made_names[i][1];
         made_bc[i][0] = vbc;
         made_bc[i][1] = fbc;
         continue;
      }
      if (0) {
draw:
         p = made[i];
         d = made_desc[i];
         snprintf(vname, sizeof(vname), "%s", made_names[i][0]);
         snprintf(fname, sizeof(fname), "%s", made_names[i][1]);
         snprintf(err, sizeof(err), "%s", made_err[i]);
         vbc = made_bc[i][0];
         fbc = made_bc[i][1];
         if (i == 0)
            printf("  all %u pipelines created in %llu ms\n", n, (unsigned long long)((now_us() - t_start) / 1000));
      }
      int good = 0;
      if (p) {
         struct mfrp_pass_desc pd;
         memset(&pd, 0, sizeof(pd));
         pd.width = pd.height = 64;
         for (unsigned c = 0; c < MFRP_MAX_RTS; c++) {
            if (!d.color[c].pixel_format)
               continue;
            struct mfrp_attachment *a = &pd.color[c];
            a->pixel_format = d.color[c].pixel_format;
            a->handle = 0x7000 + c; a->va = 0x10000000u + c * 0x100000u;
            a->width = a->height = 64; a->pitch = 64 * 16; a->load = 1; a->store = 1;
         }
         if (d.depth_format) { pd.depth.pixel_format = d.depth_format; pd.depth.load = 2; }
         if (d.stencil_format) { pd.stencil.pixel_format = d.stencil_format; pd.stencil.load = 2; }
         struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
         struct mfrp_draw_state st;
         memset(&st, 0, sizeof(st));
         st.pipeline = p;
         st.viewport[2] = st.viewport[3] = 64; st.viewport[5] = 1;
         st.depth_compare = 7;
         for (unsigned t = 0; t < 4; t++) {
            struct mfcs_texture *tx = &st.fs.textures[t];
            tx->handle = 0x7100 + t; tx->va = 0x20000000u + t * 0x100000u;
            tx->width = tx->height = 32; tx->pitch = 32 * 8; tx->pixel_format = 115;
         }
         struct mfrp_draw dr = { .primitive = 4, .vertex_count = 4, .instance_count = 1 };
         uint64_t us;
         if (ps && !mfrp_draw(ps, &st, &dr, err, sizeof(err))) {
            mfrp_pass_abort(ps);
            ps = NULL;
         }
         good = ps && mfrp_pass_end(ps, &us, err, sizeof(err));
         mfrp_pipeline_destroy(p);
      }
      printf("  p%03u %s + %s: %s%s\n", i, vname, fname, good ? "ok" : "FAILED: ", good ? "" : err);
      ok += good;
      free(vbc);
      free(fbc);
   }
   printf("  %u pipelines drawn in %llu ms\n", n, (unsigned long long)((now_us() - t_start) / 1000));
   printf("%s: %u of %u render pipelines compiled and encoded\n", ok == n ? "PASSED" : "FAILED", ok, n);
   return ok == n ? 0 : 1;
}

/* --ci-replay DIR: CoreImage as QuartzCore's render server runs it inside WindowServer.
 * DIR holds what cispy3 (the host capture tool) recorded on the Mac's GPU with the device
 * answering feature queries like the plug-in does in WindowServer: pNNN_<kernel>.bc (the AIR of
 * every compute pipeline CoreImage made - stitched kernels and its blur kernels), capture.txt
 * (every dispatch with its textures, samplers, setBytes/setBuffer contents and grid), src.raw
 * (the source surface) and img_*.raw (the destination as Apple's GPU produced it). Every
 * pipeline is created and every dispatch encoded; with --hw the dispatches run on V3D in
 * order and each destination is compared with Apple's. */
#define CIR_MAX_TEX 256
#define CIR_MAX_PSO 128
static int
hexval(int c)
{
   return c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0';
}
static int
test_ci_replay(const char *dir)
{
   char path[1200], line[20000];
   snprintf(path, sizeof(path), "%s/capture.txt", dir);
   FILE *f = fopen(path, "r");
   if (!f) {
      printf("FAIL: cannot read %s\n", path);
      return 1;
   }
   static struct tex texs[CIR_MAX_TEX];
   static uint8_t tex_made[CIR_MAX_TEX];
   static struct mfcs_pipeline *psos[CIR_MAX_PSO];
   static char pso_names[CIR_MAX_PSO][160];
   static uint8_t pso_tried[CIR_MAX_PSO];
   static uint8_t bytes[MFCS_MAX_BUFFERS][4096];
   struct mfcs_bindings b;
   memset(&b, 0, sizeof(b));
   int cur = -1, dst = -1, fails = 0, dispatches = 0, ok_dispatches = 0, tests = 0, tests_ok = 0;
   char test[128] = "";
   int test_failed = 0;
   while (fgets(line, sizeof(line), f)) {
      line[strcspn(line, "\n")] = 0;
      int a, w, h, fmt;
      char role[16];
      if (sscanf(line, "tex %d %d %d %d role=%15s", &a, &w, &h, &fmt, role) == 5 && a >= 0 && a < CIR_MAX_TEX) {
         mktex(&texs[a], (uint32_t)w, (uint32_t)h, (uint32_t)fmt);
         tex_made[a] = 1;
         if (!strcmp(role, "dst"))
            dst = a;
         if (!strcmp(role, "src")) {
            snprintf(path, sizeof(path), "%s/src.raw", dir);
            size_t n;
            uint8_t *px = read_file(path, &n);
            if (px && n >= (size_t)w * h * 4)
               for (int y = 0; y < h; y++)
                  memcpy((uint8_t *)texs[a].bo->map + (size_t)y * texs[a].pitch, px + (size_t)y * w * 4, (size_t)w * 4);
            free(px);
         }
      } else if (sscanf(line, "test %127[^\n]", test) == 1) {
         test_failed = 0;
         tests++;
      } else if (sscanf(line, "pso %d", &a) == 1) {
         cur = a;
         if (a < 0 || a >= CIR_MAX_PSO) {
            printf("  %s: pipeline the capture could not identify\n", test);
            test_failed = 1;
            cur = -1;
            continue;
         }
         if (!pso_tried[a]) {
            pso_tried[a] = 1;
            /* pNNN_<name>.bc */
            char pfx[16];
            snprintf(pfx, sizeof(pfx), "p%03d_", a);
            do {
               FILE *ls;
               snprintf(path, sizeof(path), "ls '%s' | grep '^%s' | grep '\\.bc$'", dir, pfx);
               ls = popen(path, "r");
               char fn[256] = "";
               if (ls && fgets(fn, sizeof(fn), ls))
                  fn[strcspn(fn, "\n")] = 0;
               if (ls)
                  pclose(ls);
               if (!fn[0])
                  break;
               snprintf(pso_names[a], sizeof(pso_names[a]), "%.*s", (int)(strlen(fn) - strlen(pfx) - 3), fn + strlen(pfx));
               snprintf(path, sizeof(path), "%s/%s", dir, fn);
               size_t n;
               void *bc = read_file(path, &n);
               char err[512] = "";
               uint64_t t0 = now_us();
               psos[a] = bc ? mfcs_pipeline_create(bc, n, pso_names[a], NULL, err, sizeof(err)) : NULL;
               printf("  p%03d %s: %s%s (%llu ms)\n", a, pso_names[a], psos[a] ? "created" : "FAILED: ", psos[a] ? "" : err,
                      (unsigned long long)((now_us() - t0) / 1000));
               if (!psos[a])
                  fails++;
               free(bc);
            } while (0);
         }
      } else if (sscanf(line, "settex %d %d", &a, &w) == 2) {
         if (a >= 0 && a < MFCS_MAX_TEXTURES) {
            if (w >= 0 && w < CIR_MAX_TEX && tex_made[w])
               bind_tex(&b, (unsigned)a, &texs[w]);
            else
               memset(&b.textures[a], 0, sizeof(b.textures[a]));
         }
      } else if (!strncmp(line, "setsamp ", 8)) {
         int mn = 0, mg = 0, ss = 0, tt = 0, nm = 0, bd = 0;
         if (sscanf(line, "setsamp %d min=%d mag=%d s=%d t=%d norm=%d border=%d", &a, &mn, &mg, &ss, &tt, &nm, &bd) == 7 &&
             a >= 0 && a < MFCS_MAX_SAMPLERS)
            b.samplers[a] = (struct mfcs_sampler){ .valid = 1, .min_linear = (uint8_t)mn, .mag_linear = (uint8_t)mg,
                                                   .addr_s = (uint8_t)ss, .addr_t = (uint8_t)tt,
                                                   .normalized = (uint8_t)nm, .border = (uint8_t)bd };
      } else if (!strncmp(line, "setbytes ", 9) || !strncmp(line, "setbuf ", 7)) {
         int n = 0, off = 0;
         if (sscanf(line, "%*s %d %d %n", &a, &n, &off) >= 2 && a >= 0 && a < MFCS_MAX_BUFFERS && n >= 0 && n <= 4096) {
            const char *hx = line + off;
            for (int k = 0; k < n && hx[2 * k] && hx[2 * k + 1]; k++)
               bytes[a][k] = (uint8_t)(hexval(hx[2 * k]) << 4 | hexval(hx[2 * k + 1]));
            b.buffers[a] = (struct mfcs_buffer){ .bytes = bytes[a], .bytes_len = (uint32_t)n };
         }
      } else if (!strncmp(line, "dispatch", 8)) {
         unsigned g0, g1, g2, t0, t1, t2;
         const int threads = !strncmp(line, "dispatcht ", 10);
         if (sscanf(line, "%*s %u %u %u %u %u %u", &g0, &g1, &g2, &t0, &t1, &t2) != 6)
            continue;
         dispatches++;
         if (cur < 0 || !psos[cur]) {
            test_failed = 1;
            continue;
         }
         char err[512] = "";
         uint32_t tgs[3] = { g0, g1, g2 }, tpg[3] = { t0, t1, t2 }, grid[3] = { g0, g1, g2 };
         if (threads) {
            tgs[0] = (g0 + t0 - 1) / t0, tgs[1] = (g1 + t1 - 1) / t1, tgs[2] = (g2 + t2 - 1) / t2;
         }
         if (mfcs_dispatch(psos[cur], &b, tgs, tpg, threads ? grid : NULL, err, sizeof(err)))
            ok_dispatches++;
         else {
            printf("  %s: dispatch of p%03d %s FAILED: %s\n", test, cur, pso_names[cur], err);
            test_failed = 1;
            fails++;
         }
      } else if (!strcmp(line, "end")) {
         memset(&b, 0, sizeof(b));
         cur = -1;
      } else if (!strncmp(line, "result ", 7)) {
         const char *rn = strrchr(line + 7, '/');
         rn = rn ? rn + 1 : line + 7;
         if (g_hw && dst >= 0 && !test_failed) {
            snprintf(path, sizeof(path), "%s/%s", dir, rn);
            size_t n;
            uint8_t *ref = read_file(path, &n);
            const struct tex *t = &texs[dst];
            int maxd = 0;
            double sum = 0;
            uint32_t bad = 0;
            if (ref && n >= (size_t)t->w * t->h * 4) {
               for (uint32_t y = 0; y < t->h; y++)
                  for (uint32_t x = 0; x < t->w * 4; x++) {
                     int d = abs((int)((uint8_t *)t->bo->map)[y * t->pitch + x] - (int)ref[(size_t)y * t->w * 4 + x]);
                     maxd = d > maxd ? d : maxd;
                     sum += d;
                     bad += d > 3;
                  }
               printf("  %s: vs Apple max %d mean %.3f, %u bytes off by > 3\n", test, maxd, sum / (t->w * t->h * 4.0), bad);
               if (bad > t->w * t->h / 1000)
                  test_failed = 1;
            } else {
               printf("  %s: no reference %s\n", test, path);
            }
            free(ref);
         }
         printf("  %s: %s\n", test, test_failed ? "FAILED" : g_hw ? "ok" : "encoded");
         tests_ok += !test_failed;
      }
   }
   fclose(f);
   for (int i = 0; i < CIR_MAX_PSO; i++)
      if (psos[i])
         mfcs_pipeline_destroy(psos[i]);
   printf("%s: %d of %d CoreImage tests, %d of %d dispatches, %d failure(s)\n", tests_ok == tests && !fails ? "PASSED" : "FAILED",
          tests_ok, tests, ok_dispatches, dispatches, fails);
   return tests_ok == tests && !fails ? 0 : 1;
}

/* AIR from mfcs/rg16_capture.m. Match the unsigned reads and uint2
 * outputs of QuartzCore's jump flood, including high bits and Z/W. */
static int
test_rg16(void)
{
   char err[512] = {0};
   struct mfrp_pipeline_desc d = { .rasterization_enabled = 1, .sample_count = 1,
      .vs_name = "seed_vs", .fs_name = "seed_fs", .color = {{ .pixel_format = 63, .write_mask = 15 }} };
   d.vs_bitcode = read_file("seed_vs.bc", &d.vs_size);
   d.fs_bitcode = read_file("seed_fs.bc", &d.fs_size);
   if (!d.vs_bitcode || !d.fs_bitcode) {
      fprintf(stderr, "Run rg16_capture first in the current directory.\n");
      return 2;
   }
   struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
   struct mf_bo *src = mf_bo_create(&g_tdev, 16384, "seeds");
   struct mf_bo *dst = mf_bo_create(&g_tdev, 16384, "jump");
   if (!p || !src || !dst) {
      fprintf(stderr, "RG16Uint setup failed %s\n", err);
      return 1;
   }
   uint32_t *in = src->map, *out = dst->map;
   for (unsigned i = 0; i < 4096; i++)
      in[i] = i * 0x9e3779b9u;
   struct mfrp_pass_desc pd = { .width = 64, .height = 64, .color = {{
      .pixel_format = 63, .handle = dst->handle, .va = dst->offset, .width = 64,
      .height = 64, .pitch = 256, .load = 2, .store = 1 }} };
   struct mfrp_draw_state st = { .pipeline = p, .viewport = {0, 0, 64, 64, 0, 1}, .depth_compare = 7 };
   st.fs.textures[3] = (struct mfcs_texture){ .handle = src->handle, .va = src->offset,
      .width = 64, .height = 64, .pitch = 256, .pixel_format = 63 };
   struct mfrp_draw dr = { .primitive = 4, .vertex_count = 4, .instance_count = 1 };
   struct mfrp_pass *pass = mfrp_pass_begin(&pd, err, sizeof(err));
   uint64_t us = 0;
   if (pass && !mfrp_draw(pass, &st, &dr, err, sizeof(err))) {
      mfrp_pass_abort(pass);
      pass = NULL;
   }
   int ok = pass && mfrp_pass_end(pass, &us, err, sizeof(err));
   if (!ok)
      fprintf(stderr, "RG16Uint draw failed %s\n", err);
   if (ok && g_hw) {
      unsigned bad = 0;
      for (unsigned i = 0; i < 4096; i++) {
         uint32_t expected = (in[i] >> 16) | ((in[i] ^ 1u) << 16);
         if (out[i] != expected && ++bad <= 3)
            printf("pixel %u: got %08x expected %08x\n", i, out[i], expected);
      }
      printf("RG16Uint: %u of 4096 wrong (%llu us)\n", bad, (unsigned long long)us);
      ok = bad == 0;
   }
   mfrp_pipeline_destroy(p);
   mf_bo_destroy(&g_tdev, src);
   mf_bo_destroy(&g_tdev, dst);
   free((void *)d.vs_bitcode);
   free((void *)d.fs_bitcode);
   return !ok;
}

int
main(int argc, char **argv)
{
   int ai = 1;
   const char *cache_dir = NULL;
   for (;;) {
      if (argc > ai && !strcmp(argv[ai], "--hw")) {
         g_hw = 1;
         ai++;
      } else if (argc > ai + 1 && !strcmp(argv[ai], "--cache")) {
         /* keep compiled shaders in this directory (as the driver does) */
         cache_dir = argv[ai + 1];
         ai += 2;
      } else {
         break;
      }
   }
   const char *dir = argc > ai ? argv[ai] : "out/test/mfcs";
   static struct mf_offline off;
   static struct mf_iokit kio;
   const struct mf_backend_ops *ops;
   void *backend;
   if (g_hw) {
      if (!mf_iokit_open(&kio, stdout)) {
         printf("FAIL: cannot open the V3D user client\n");
         return 1;
      }
      ops = &mf_iokit_ops;
      backend = &kio;
   } else {
      mf_offline_init(&off);
      static struct mf_backend_ops checked;
      checked = mf_offline_ops;
      checked.submit_cl = checked_submit_cl;
      g_off = &off;
      ops = &checked;
      backend = &off;
   }
   if (!mf_device_init(&g_tdev, ops, backend) || !mfcs_init_backend(ops, backend)) {
      printf("FAIL: device init\n");
      return 1;
   }
   if (cache_dir && !mfcs_set_shader_cache_dir(cache_dir)) {
      printf("FAIL: cannot use shader cache directory %s\n", cache_dir);
      return 1;
   }
   if (!strcmp(dir, "--rg16"))
      return test_rg16();
   if (!strcmp(dir, "--ci-replay"))
      return argc > ai + 1 ? test_ci_replay(argv[ai + 1]) : 2;
   if (!strcmp(dir, "--rp-all"))
      return test_rp(argc > ai + 1 ? argv[ai + 1] : ".", 1);
   if (!strcmp(dir, "--rp"))
      return argc > ai + 1 ? test_rp(argv[ai + 1], 0) : 2;
   char path[1024];
   snprintf(path, sizeof(path), "%s/mfcs_kernels.air", dir);
   size_t n;
   void *bc = read_file(path, &n);
   if (!bc) {
      printf("FAIL: cannot read %s\n", path);
      return 1;
   }
   test_ws_storm(dir);   /* first: the compile thread limit applies to threads started after it */
   test_buffers(bc, n);
   test_constants(bc, n);
   test_textures(bc, n);
   test_subsampled(bc, n);
   test_ci(dir);
   test_mps_integral(dir);
   test_vtmts(dir);
   test_qc_backdrop(dir);
   test_generate_mip(dir);
   test_fill_buffer();
   test_copy_bytes();
   test_tile_kernels(dir);
   test_rp_fc(dir);
   test_qc_render(dir);
   test_swizzle(dir);
   test_texture_types(dir);
   test_threadgroup_memory(dir);
   test_msaa(dir);
   test_layered(dir);
   test_points(dir);
   test_depth_state(dir);
   test_vertex_stride(dir);
   test_vertex_points(dir, "pa", "private arrays");
   test_vertex_points(dir, "fm", "fast math infinities and NaNs");
   test_barrier(dir);
   test_depth_bounds(dir);
   test_cs_linked(dir);
   test_quad_map(dir);
   free(bc);
   if (g_hw)
      printf("%s: %d failure(s), %d checked case(s) passed on V3D\n", g_fail ? "FAILED" : "PASSED", g_fail, g_pass);
   else
      printf("%s: %d failure(s); %u CSD job(s) encoded offline (nothing executed)\n", g_fail ? "FAILED" : "PASSED",
             g_fail, off.csd_count);
   return g_fail ? 1 : 0;
}
