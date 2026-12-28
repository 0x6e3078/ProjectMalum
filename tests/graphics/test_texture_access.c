#include "../../drivers/v3d71/air2v3d/runtime/texture_access.h"
#include <assert.h>
#include <stdio.h>

static void compute_copies(void)
{
   struct mfcs_bindings b = {0};
   b.textures[3] = (struct mfcs_texture){ .handle = 7, .levels = 3, .offset = 8192 };
   struct compute_fetches uses = {0};
   const uint32_t bit = 1u << 3;
   assert(!base_copy_only(uses, 3, &b, bit, 0));
   record_fetch(&uses, 3, true);
   record_fetch(&uses, 3, true);
   assert(base_copy_only(uses, 3, &b, bit, 0));
   b.textures[1].handle = 7;
   b.buffers[30].handle = 7;
   assert(!base_copy_only(uses, 3, &b, bit | 2, 0));
   assert(!base_copy_only(uses, 3, &b, bit, 1u << 30));
   assert(base_copy_only(uses, 3, &b, bit, 0));
   assert(b.textures[3].offset == 8192 && b.textures[3].levels == 3);
   b.textures[3].kind = MFCS_TEX_3D;
   assert(!base_copy_only(uses, 3, &b, bit, 0));
   b.textures[3].kind = MFCS_TEX_2D;
   record_fetch(&uses, 3, false);
   assert(!base_copy_only(uses, 3, &b, bit, 0));
   uses = (struct compute_fetches){0};
   record_fetch(&uses, 3, false);
   record_fetch(&uses, 3, true);
   assert(!base_copy_only(uses, 3, &b, bit, 0));
}

int main(void)
{
   compute_copies();
   struct mfcs_texture src = { .width = 1920, .height = 1080 };
   const uint32_t local[] = {32, 32, 1};
   uint32_t groups[] = {10, 10, 1};
   uint32_t grid[] = {320, 320, 1};
   assert(prefer_raster_reads(&src, groups, local, grid));
   assert(prefer_raster_reads(&src, groups, local, NULL));
   groups[0] = 60;
   groups[1] = 34;
   assert(!prefer_raster_reads(&src, groups, local, NULL));
   grid[0] = 405;
   assert(prefer_raster_reads(&src, groups, local, grid));
   grid[0]++;
   assert(!prefer_raster_reads(&src, groups, local, grid));
   grid[0] = grid[1] = 128;
   grid[2] = 2;
   assert(!prefer_raster_reads(&src, groups, local, grid));
   grid[2] = 1;
   assert(prefer_raster_reads(&src, groups, local, grid));
   src.kind = MFCS_TEX_2D_MS;
   assert(!prefer_raster_reads(&src, groups, local, grid));
   src.kind = MFCS_TEX_2D;
   src.layers = 2;
   assert(!prefer_raster_reads(&src, groups, local, grid));
   src.layers = 1;
   src.levels = 2;
   assert(!prefer_raster_reads(&src, groups, local, grid));
   src.levels = 1;
   groups[0] = groups[1] = UINT32_MAX;
   assert(!prefer_raster_reads(&src, groups, local, NULL));
   src.width = src.height = 512;
   assert(!prefer_raster_reads(&src, groups, local, grid));
   puts("PASS compute texture access for sparse, dense, layered and oversized dispatches");
}
