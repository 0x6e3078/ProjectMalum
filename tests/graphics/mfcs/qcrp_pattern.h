/* qcrp_pattern.h - contents of the targets and textures of Core Animation's render pipeline
 * replays (tests/mfcs/qcrp_capture.m writes Apple's results for them, test_mfcs test_qc_render
 * generates the same inputs). 8-bit formats get every byte value, half and float formats values
 * in [-0.25, 1.75) (extended range, negative included); each texture slot has its own pattern. */
#ifndef QCRP_PATTERN_H
#define QCRP_PATTERN_H

#include <stdint.h>
#include <string.h>
#include "qcbd_pattern.h"

#define QCRP_TARGET_SLOT 30u

/* components and bytes per component of the formats the replays use (0: not handled) */
static inline unsigned
qcrp_format(unsigned pf, unsigned *comps)
{
   switch (pf) {
   case 1: case 10: case 11: *comps = 1; return 1;          /* A8 / R8 (sRGB) */
   case 30: case 31: *comps = 2; return 1;                  /* RG8 (sRGB) */
   case 70: case 71: case 80: case 81: *comps = 4; return 1;   /* RGBA8 / BGRA8 (sRGB) */
   case 25: *comps = 1; return 2;                           /* R16Float */
   case 65: *comps = 2; return 2;                           /* RG16Float */
   case 115: *comps = 4; return 2;                          /* RGBA16Float */
   case 55: *comps = 1; return 4;                           /* R32Float */
   case 105: *comps = 2; return 4;                          /* RG32Float */
   case 125: *comps = 4; return 4;                          /* RGBA32Float */
   default: *comps = 0; return 0;
   }
}

static inline unsigned
qcrp_bpp(unsigned pf)
{
   unsigned c;
   const unsigned b = qcrp_format(pf, &c);
   return b * c;
}

static inline unsigned qcrp_dt_size(unsigned dt) { return qcbd_dt_size(dt); }

static inline void
qcrp_pattern(void *dst, unsigned w, unsigned h, unsigned pitch, unsigned pf, unsigned slot)
{
   unsigned nc;
   const unsigned b = qcrp_format(pf, &nc);
   for (unsigned y = 0; y < h; y++) {
      uint8_t *row = (uint8_t *)dst + (size_t)y * pitch;
      for (unsigned x = 0; x < w; x++) {
         for (unsigned c = 0; c < nc; c++) {
            const uint32_t r = qcbd_hash(x, y, c, slot);
            uint8_t *p = row + (x * nc + c) * b;
            if (b == 2) {
               _Float16 v = (_Float16)((float)(r & 0xffff) * (2.0f / 65536.0f) - 0.25f);
               memcpy(p, &v, 2);
            } else if (b == 4) {
               float v = (float)(r & 0xffff) * (2.0f / 65536.0f) - 0.25f;
               memcpy(p, &v, 4);
            } else {
               *p = (uint8_t)r;
            }
         }
      }
   }
}

/* uniform contents a replay generates for a buffer its carrier draw does not bind: 32-bit words
 * made of two half values in [0.25, 0.75) - finite as halves and (small) as floats */
static inline void
qcrp_uniforms(void *dst, unsigned bytes, unsigned slot)
{
   for (unsigned i = 0; i + 4 <= bytes; i += 4) {
      uint16_t h[2];
      for (unsigned k = 0; k < 2; k++) {
         const uint32_t r = qcbd_hash(i / 4, k, 7, slot);
         _Float16 v = (_Float16)(0.25f + (float)(r & 0xffff) * (0.5f / 65536.0f));
         memcpy(&h[k], &v, 2);
      }
      const uint32_t w = (uint32_t)h[0] | ((uint32_t)h[1] << 16);
      memcpy((uint8_t *)dst + i, &w, 4);
   }
}

/* Blend functions of fixed_frag_lph_cpf that unpremultiply the destination they read through
 * framebuffer fetch: dst.rgb / max(dst.a, 1e-4) in the specialised AIR (2z15: 43 = Bvcm, 56 =
 * Bcol; checked and not dividing by the destination's alpha: 26 28 29 30 32 50 51 58 61 63). */
static inline int
qcrp_blend_unpremultiplies_dst(int blend_function)
{
   return blend_function == 43 || blend_function == 56;
}

/* The target of a replay whose fragment function unpremultiplies the destination: valid
 * premultiplied contents as Core Animation's own layers hold them, not the plain pattern (whose
 * alpha can be <= 0 or far below the colour - no layer contains that, and unpremultiplying it
 * divides by the 1e-4 floor). Alpha in [1/1024, 1]; colour = alpha * u with u, the colour
 * before premultiplication, in [-0.25, 1.75) for float formats - the extended range Core
 * Animation composites on an SDR display (EDR headroom 1): Display P3 content in extended
 * linear sRGB spans -0.2247 .. 1.2249 (the P3 -> sRGB matrix), plus headroom up to 1.75 - and
 * u in [0, 1] for 8-bit formats. */
static inline void
qcrp_pattern_premul(void *dst, unsigned w, unsigned h, unsigned pitch, unsigned pf, unsigned slot)
{
   unsigned nc;
   const unsigned b = qcrp_format(pf, &nc);
   if (nc != 4) {
      qcrp_pattern(dst, w, h, pitch, pf, slot);
      return;
   }
   for (unsigned y = 0; y < h; y++) {
      uint8_t *row = (uint8_t *)dst + (size_t)y * pitch;
      for (unsigned x = 0; x < w; x++) {
         float a = (float)(qcbd_hash(x, y, 3, slot) & 0xffff) * (1.0f / 65535.0f);
         if (a < 1.0f / 1024.0f)
            a = 1.0f / 1024.0f;
         for (unsigned c = 0; c < 4; c++) {
            const uint32_t r = qcbd_hash(x, y, c, slot);
            const float u = b == 1 ? (float)(r & 0xff) * (1.0f / 255.0f) : (float)(r & 0xffff) * (2.0f / 65536.0f) - 0.25f;
            const float v = c == 3 ? a : a * u;
            uint8_t *p = row + (x * 4 + c) * b;
            if (b == 2) {
               _Float16 hv = (_Float16)v;
               memcpy(p, &hv, 2);
            } else if (b == 4) {
               memcpy(p, &v, 4);
            } else {
               *p = (uint8_t)(v * 255.0f + 0.5f);
            }
         }
      }
   }
}

#endif
