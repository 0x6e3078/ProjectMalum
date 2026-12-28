/* Ported from Pectin (github.com/Cosmo/pectin, 6932d9a9) by Cosmo; MIT license. */
/* PVRTC: the hash of what Apple's GPU makes of the same pseudo-random blocks, for images from 1 x 1 to 64 x 64. */
#include <stdint.h>
#include <stdio.h>

#include "../../drivers/v3d71/air2v3d/runtime/pvrtc.h"

int
main(void)
{
   static const struct { const char *name; uint32_t want; } formats[] = { { "4", 0x03c93f3b }, { "2", 0x8d906d45 } };
   for (uint wide = 0; wide < 2; wide++) {
      uint32_t seed = 7 + wide, hash = 2166136261u;
      for (uint side = 1; side <= 64; side *= 2) {
         static uint blocks[512];
         for (uint i = 0; i < 512; i++) {
            seed = seed * 1664525u + 1013904223u;
            blocks[i] = seed ^ seed >> 15;
         }
         const uint width = wide ? 8 : 4, columns = (side + width - 1) / width;
         const PvrtcImage image = { .columns = columns, .rows = (side + 3) / 4, .pitch = columns * 2, .wide = wide };
         for (uint y = 0; y < side; y++)
            for (uint x = 0; x < side; x++)
               hash = (hash ^ pvrtc_texel(blocks, image, x, y)) * 16777619u;
      }
      if (hash != formats[wide].want) {
         fprintf(stderr, "FAIL PVRTC, %s bits: 0x%08x, not 0x%08x\n", formats[wide].name, hash, formats[wide].want);
         return 1;
      }
   }
   puts("PASS PVRTC images decode as on Apple's GPU");
   return 0;
}
