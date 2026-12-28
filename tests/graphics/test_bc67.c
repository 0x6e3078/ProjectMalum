/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
/* BC6H and BC7: the hash of what Apple's GPU makes of the same 4,096 pseudo-random blocks per format, reserved modes
 * excluded. */
#include <stdint.h>
#include <stdio.h>

#include "../../drivers/v3d71/air2v3d/runtime/bc67.h"

int
main(void)
{
   static const struct { const char *name; uint32_t want; } formats[] = {
      { "BC7", 0x82a1c1bd }, { "BC6H unsigned", 0xd854ebc3 }, { "BC6H signed", 0xe6614f81 },
   };
   for (uint f = 0; f < 3; f++) {
      uint32_t seed = 7 + f, hash = 2166136261u;
      for (int i = 0; i < 4096; i++) {
         uint b[4];
         for (int w = 0; w < 4; w++) {
            seed = seed * 1664525u + 1013904223u;
            b[w] = seed ^ seed >> 15;
         }
         BcBlock block;
         if (f)
            bc6_open(b, f - 1, &block);
         else
            bc7_open(b, &block);
         if (block.kind == 3)
            continue;
         for (uint t = 0; t < 16; t++) {
            uint v[2] = { 0, 0 };
            bc_texel(b, &block, t, f, v);
            hash = ((hash ^ v[0]) * 16777619u ^ v[1]) * 16777619u;
         }
      }
      if (hash != formats[f].want) {
         fprintf(stderr, "FAIL %s: 0x%08x, not 0x%08x\n", formats[f].name, hash, formats[f].want);
         return 1;
      }
   }
   puts("PASS BC6H and BC7 blocks decode as on Apple's GPU");
   return 0;
}
