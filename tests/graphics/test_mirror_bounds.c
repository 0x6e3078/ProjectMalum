/* The bytes a pointer buffer argument's loads can read (mfrp_buffer_reads ptr_*), from the
 * translated vertex function of air-unit/mirror_bounds.ll: each bound covers the bytes the AIR
 * reads for the draw, and slots without one (an offset loaded from memory, one that wraps) have
 * none. The plug-in copies only these bytes into WindowServer's buffer mirrors. */
#include "mfcs.c"
#include "mfv3d_offline.h"
#include "../../drivers/v3d71/metal/mirror_range.h"

static struct mf_offline gpu;
static int failed;

static void check(int ok, const char *what)
{
   if (!ok) {
      fprintf(stderr, "FAIL mirror bounds: %s\n", what);
      failed = 1;
   }
}

/* the bound's end for vertex indices up to V and instance indices up to I (0: none) */
static int end_of(const struct mfrp_buffer_reads *r, uint64_t V, uint64_t I, uint64_t *end)
{
   return r->arg_end == UINT64_MAX && r->ptr_bounded &&
          malum_affine_end(r->ptr_c, r->ptr_v, r->ptr_i, r->ptr_shift, r->ptr_limit, V, I, end);
}

int main(void)
{
   char err[256] = "";
   FILE *file = fopen("mirror_bounds.bc", "rb");
   if (!file) return 1;
   uint8_t bytes[16384];
   size_t n = fread(bytes, 1, sizeof(bytes), file);
   fclose(file);
   mf_offline_init(&gpu);
   if (!n || n == sizeof(bytes) || !mfcs_init_backend(&mf_offline_ops, &gpu)) return 1;
   const struct mfrp_pipeline_desc d = {
      .vs_bitcode = bytes, .vs_size = n, .vs_name = "bounds_vertex",
      .fs_bitcode = bytes, .fs_size = n, .fs_name = "bounds_fragment",
      .color[0] = { .pixel_format = 81, .write_mask = 15 },
      .rasterization_enabled = 1, .sample_count = 1,
   };
   struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
   if (!p) {
      fprintf(stderr, "FAIL mirror bounds: pipeline: %s\n", err);
      return 1;
   }
   struct mfrp_draw_state st = { .pipeline = p };
   struct mfrp_buffer_reads r[7];
   for (unsigned i = 1; i < 7; ++i)
      check(mfrp_buffer_reads(&st, 0, i, &r[i]) && r[i].arg_end == UINT64_MAX, "pointer arguments");
   uint64_t e = 0;
   /* verts[vid]: 16 bytes per vertex */
   for (uint64_t V = 0; V < 300; V += 7)
      check(end_of(&r[1], V, 0, &e) && e >= 16 * V + 16 && e <= 2 * (16 * V + 16), "vertex_id index");
   check(!r[1].ptr_i, "vertex_id index: no instance term");
   /* mvp[3]: 64 bytes, for any draw */
   check(end_of(&r[2], 1000, 1000, &e) && e >= 64 && e <= 128 && !r[2].ptr_v && !r[2].ptr_i, "constant index");
   /* lut[*sel]: no bound */
   check(!r[3].ptr_bounded, "loaded index");
   /* *sel: 4 bytes */
   check(end_of(&r[4], 5, 5, &e) && e >= 4 && e <= 16, "first element");
   /* rects[inst].c: instance_id (it includes the base instance) * 24 + 16 + 8 */
   for (uint64_t I = 0; I < 300; I += 11)
      check(end_of(&r[5], 0, I, &e) && e >= 24 * I + 24 && e <= 2 * (24 * I + 24) && !r[5].ptr_v, "instance_id index");
   /* a ushort index bounds offsets past 64 KiB too */
   for (uint64_t I = 300; I <= UINT16_MAX; I += 5)
      check(end_of(&r[5], 0, I, &e) && e >= 24 * I + 24 && e <= 2 * (24 * I + 24), "ushort index past 64 KiB");
   /* prev[vid - 1]: vid 0 reads 4 * 0xffffffff bytes on, wrapped; no bound holds */
   for (uint64_t V = 0; V < 300; V += 13)
      check(!end_of(&r[6], V, 0, &e), "wrapping index");
   mfrp_pipeline_destroy(p);
   if (failed) return 1;
   puts("PASS pointer argument read bounds: vertex and instance indexed, constant, loaded and wrapping offsets");
   return 0;
}
