/* QuartzCore's tile functions as tests/mfcs/tile_capture.m runs them on Apple's GPU and test_mfcs
 * test_tile_kernels on V3D: a W x H RGBA16Float colour attachment in 32x32 tiles, loaded with
 * tile_pattern(), and per kind:
 *   TILE_DOWNSAMPLE (factor n): output texture (W/n+3)x(H/n+5) RGBA16Float, cleared, at slot 0;
 *     offset_ptr (3,5) at buffer 9, edr_scale 1.5 at buffer 6; the output texture is compared.
 *   TILE_BLUR (n taps): input texture (W+64)x(H+64) RGBA16Float (tile_pattern, seed 1) at slot 0;
 *     SIMDBlurUniforms { src_offset (2,3), fill_offset (32,0) / (0,32), horizontal, edr 1.5 } at
 *     buffer 0, weights tile_weight(i, n) at buffer 1; the attachment is compared.
 *   TILE_LUMA (quad: 4x4 pixels per thread, else 2x2): size (W-6, H-4, 3) at buffer 0,
 *     destination float2[TILE_LUMA_SLOTS] (all -1) at buffer 2, which is compared. */
#ifndef TILE_CASES_H
#define TILE_CASES_H
#include <stdint.h>
#include <string.h>
enum { TILE_DOWNSAMPLE, TILE_BLUR, TILE_LUMA };
struct tile_case {
   const char *name;
   int kind;
   unsigned n;          /* downsample factor / blur taps / luma: 1 = quad */
   unsigned tx, ty;     /* threads per tile */
   unsigned horizontal; /* blur */
};
#define TILE_W 96u
#define TILE_H 64u
#define TILE_SIZE 32u
#define TILE_LUMA_SLOTS 128u
static const struct tile_case k_tile_cases[] = {
   { "tile_downsample_1", TILE_DOWNSAMPLE, 1, 32, 32, 0 },
   { "tile_downsample_2", TILE_DOWNSAMPLE, 2, 16, 16, 0 },
   { "tile_downsample_4", TILE_DOWNSAMPLE, 4, 8, 8, 0 },
   { "tile_downsample_8", TILE_DOWNSAMPLE, 8, 4, 4, 0 },
   { "tile_simd_blur_5", TILE_BLUR, 5, 32, 32, 1 },
   { "tile_simd_blur_7", TILE_BLUR, 7, 32, 32, 0 },
   { "tile_simd_blur_11", TILE_BLUR, 11, 32, 32, 1 },
   { "tile_simd_blur_15", TILE_BLUR, 15, 32, 32, 0 },
   { "tile_simd_blur_19", TILE_BLUR, 19, 32, 32, 1 },
   { "tile_simd_blur_23", TILE_BLUR, 23, 32, 32, 0 },
   { "tile_simd_blur_27", TILE_BLUR, 27, 32, 32, 1 },
   { "tile_average_luma", TILE_LUMA, 0, 16, 16, 0 },
   { "tile_average_luma_quad", TILE_LUMA, 1, 8, 8, 0 },
};
#define TILE_NCASES (sizeof(k_tile_cases) / sizeof(k_tile_cases[0]))
/* halves in [0, 2) (alpha in [0, 1)), exactly representable */
static inline void
tile_pattern(uint16_t *dst, unsigned w, unsigned h, unsigned seed)
{
   for (unsigned i = 0; i < w * h * 4; i++) {
      const unsigned v = (unsigned)(((i + seed * 7919u) * 2654435761u) >> 20) & 0x3ffu;
      const _Float16 f = (_Float16)((i % 4 == 3 ? 1.0f : 2.0f) * (float)v / 1024.0f);
      memcpy(&dst[i], &f, 2);
   }
}
static inline _Float16
tile_weight(unsigned i, unsigned n)
{
   return (_Float16)((float)(i + 1) / (float)(n * (n + 1) / 2));
}
static inline void
tile_out_size(const struct tile_case *tc, unsigned *w, unsigned *h)
{
   if (tc->kind == TILE_DOWNSAMPLE) {
      *w = TILE_W / tc->n + 3;
      *h = TILE_H / tc->n + 5;
   } else {
      *w = TILE_W + 64;
      *h = TILE_H + 64;
   }
}
#endif
