/* qcbd_pattern.h - texture contents for the backdrop capture replays (tests/mfcs/qcbd_capture.m
 * writes Apple's results for them, test_mfcs test_qc_backdrop generates the same inputs).
 * Half-float textures get values in [-0.25, 1.75) (extended range, negative included), 8-bit
 * textures every byte value; each texture slot has its own pattern. */
#ifndef QCBD_PATTERN_H
#define QCBD_PATTERN_H

#include <stdint.h>
#include <string.h>

static inline uint32_t
qcbd_hash(uint32_t x, uint32_t y, uint32_t c, uint32_t slot)
{
   uint32_t h = x * 73856093u ^ y * 19349663u ^ c * 83492791u ^ (slot + 1u) * 2654435761u;
   h ^= h >> 16;
   h *= 0x7feb352du;
   h ^= h >> 15;
   h *= 0x846ca68bu;
   h ^= h >> 16;
   return h;
}

/* bytes per pixel of the formats the replays use (0: not handled) */
static inline unsigned
qcbd_bpp(unsigned pf)
{
   switch (pf) {
   case 115: return 8;          /* RGBA16Float */
   case 70: case 71: case 80: case 81: return 4;   /* RGBA8 / BGRA8 (sRGB) */
   case 125: return 16;         /* RGBA32Float */
   default: return 0;
   }
}

/* bytes of a function constant value of MTLDataType dt (vectors packed) */
static inline unsigned
qcbd_dt_size(unsigned dt)
{
   static const unsigned k[][2] = { {3, 4}, {16, 2}, {29, 4}, {33, 4}, {37, 2}, {41, 2},
                                    {45, 1}, {49, 1}, {53, 1}, {81, 8}, {85, 8}, {121, 2} };
   for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++)
      if (dt >= k[i][0] && dt < k[i][0] + 4)
         return k[i][1] * (dt - k[i][0] + 1);
   return 0;
}

static inline void
qcbd_pattern(void *dst, unsigned w, unsigned h, unsigned pitch, unsigned pf, unsigned slot)
{
   for (unsigned y = 0; y < h; y++) {
      uint8_t *row = (uint8_t *)dst + (size_t)y * pitch;
      for (unsigned x = 0; x < w; x++) {
         for (unsigned c = 0; c < 4; c++) {
            const uint32_t r = qcbd_hash(x, y, c, slot);
            if (pf == 115) {
               _Float16 v = (_Float16)((float)(r & 0xffff) * (2.0f / 65536.0f) - 0.25f);
               memcpy(row + x * 8 + c * 2, &v, 2);
            } else if (pf == 125) {
               float v = (float)(r & 0xffff) * (2.0f / 65536.0f) - 0.25f;
               memcpy(row + x * 16 + c * 4, &v, 4);
            } else {
               row[x * 4 + c] = (uint8_t)r;
            }
         }
      }
   }
}

#endif
