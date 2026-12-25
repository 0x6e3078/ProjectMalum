/* Exercise Metal pass setup and decode V3D 7.1 transfers without a GPU. */
#include "mfcs.c"
#include "mfv3d_offline.h"

#define __gen_user_data void
#define __gen_address_type uint32_t
#define __gen_address_offset(reloc) (*(reloc))
#define __gen_emit_reloc(cl, reloc)
#define __gen_unpack_address(cl, s, e) (__gen_unpack_uint(cl, s, e) << (31 - (e - s)))
#include "broadcom/common/v3d_macros.h"
#include "broadcom/cle/v3dx_pack.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s (%s)\n", __LINE__, #x, err); exit(1); } } while (0)
static struct mf_offline gpu;
static char err[256];

/* With no draws, the generic tile list starts at the beginning of the
 * indirect buffer. Check the memory addresses, not just the pass state. */
static void transfers(struct mfrp_pass_desc pd, unsigned load, unsigned store, unsigned stencil_rows)
{
   pd.depth.load = load & 1 ? 1 : 2;
   pd.stencil.load = load & 2 ? 1 : 2;
   struct mfrp_pass *pass = mfrp_pass_begin(&pd, err, sizeof(err));
   CHECK(pass && pass->job.zs[0].surf.bo == pass->job.zs[1].surf.bo);
   CHECK(mfrp_pass_set_zs_store(pass, 0, store & 1));
   CHECK(mfrp_pass_set_zs_store(pass, 1, store & 2));
   const uint8_t *p = pass->job.indirect.base;
   CHECK(mfrp_pass_end(pass, NULL, err, sizeof(err)));
   CHECK(!mf_validate_submit(&g_dev, &gpu.cl[gpu.cl_count - 1], gpu.bos, gpu.bo_count, NULL, stderr));
   CHECK(*p == V3D71_TILE_COORDINATES_IMPLICIT_opcode);
   p += V3D71_TILE_COORDINATES_IMPLICIT_length;
   const unsigned pitch = pd.depth.pitch / 2;
   const unsigned rows = pd.depth.height * (pd.samples == 4 ? 2 : 1);
   const unsigned stencil_layout = stencil_rows % 32 ? V3D_MEMORY_FORMAT_UIF_NO_XOR : V3D_MEMORY_FORMAT_UIF_XOR;
   const unsigned base = pd.depth.va + pd.depth.offset;
   for (unsigned i = 0; i < 2; i++) {
      if (!(load & (1u << i))) continue;
      struct V3D71_LOAD_TILE_BUFFER_GENERAL op;
      CHECK(*p == V3D71_LOAD_TILE_BUFFER_GENERAL_opcode);
      V3D71_LOAD_TILE_BUFFER_GENERAL_unpack(p, &op);
      CHECK(op.buffer_to_load == (i ? STENCIL : Z));
      CHECK(op.input_image_format == (i ? V3D_OUTPUT_IMAGE_FORMAT_S8 : V3D_OUTPUT_IMAGE_FORMAT_D32F));
      CHECK(op.address == base + i * pitch * rows);
      CHECK(op.memory_format == (i ? stencil_layout : V3D_MEMORY_FORMAT_RASTER));
      CHECK(op.height_in_ub_or_stride == (i ? stencil_rows : pitch));
      CHECK(op.decimate_mode == (pd.samples == 4 ? V3D_DECIMATE_MODE_ALL_SAMPLES : V3D_DECIMATE_MODE_SAMPLE_0));
      p += V3D71_LOAD_TILE_BUFFER_GENERAL_length;
   }
   CHECK(*p == V3D71_END_OF_LOADS_opcode);
   p += V3D71_END_OF_LOADS_length;
   for (unsigned i = 0; i < 2; i++) {
      if (!(store & (1u << i))) continue;
      struct V3D71_STORE_TILE_BUFFER_GENERAL op;
      CHECK(*p == V3D71_STORE_TILE_BUFFER_GENERAL_opcode);
      V3D71_STORE_TILE_BUFFER_GENERAL_unpack(p, &op);
      CHECK(op.buffer_to_store == (i ? STENCIL : Z));
      CHECK(op.output_image_format == (i ? V3D_OUTPUT_IMAGE_FORMAT_S8 : V3D_OUTPUT_IMAGE_FORMAT_D32F));
      CHECK(op.address == base + i * pitch * rows);
      CHECK(op.memory_format == (i ? stencil_layout : V3D_MEMORY_FORMAT_RASTER));
      CHECK(op.height_in_ub_or_stride == (i ? stencil_rows : pitch));
      CHECK(op.decimate_mode == (pd.samples == 4 ? V3D_DECIMATE_MODE_ALL_SAMPLES : V3D_DECIMATE_MODE_SAMPLE_0));
      p += V3D71_STORE_TILE_BUFFER_GENERAL_length;
   }
   CHECK(*p == (load == 3 ? V3D71_END_OF_TILE_MARKER_opcode : V3D71_CLEAR_RENDER_TARGETS_opcode));
}

/* Depth16Unorm: rows of two bytes a sample, loaded, tested and stored as 16-bit depth. */
static void depth16(struct mfrp_pass_desc pd, struct mf_bo *bo)
{
   for (unsigned f = 1; f <= 2; f++) {
      pd.samples = f * f;
      pd.depth = (struct mfrp_attachment){.pixel_format = 250,
                                          .handle = bo->handle,
                                          .va = bo->offset,
                                          .width = pd.width,
                                          .height = pd.height,
                                          .offset = 4096,
                                          .pitch = (pd.width * f * 2 + 63) & ~63u,
                                          .load = 1,
                                          .store = 1};
      struct mfrp_pass *pass = mfrp_pass_begin(&pd, err, sizeof(err));
      CHECK(pass && pass->job.zs[0].surf.bo && !pass->job.zs[1].surf.bo && pass->zs_fmt == MF_FORMAT_D16);
      const uint8_t *p = pass->job.indirect.base;
      const uint8_t *r = pass->job.rcl.base;
      CHECK(mfrp_pass_end(pass, NULL, err, sizeof(err)));
      CHECK(!mf_validate_submit(&g_dev, &gpu.cl[gpu.cl_count - 1], gpu.bos, gpu.bo_count, NULL, stderr));
      struct V3D71_TILE_RENDERING_MODE_CFG_COMMON cfg;
      CHECK(*r == V3D71_TILE_RENDERING_MODE_CFG_COMMON_opcode);
      V3D71_TILE_RENDERING_MODE_CFG_COMMON_unpack(r, &cfg);
      CHECK(cfg.internal_depth_type == V3D_INTERNAL_TYPE_DEPTH_16);
      p += V3D71_TILE_COORDINATES_IMPLICIT_length;
      struct V3D71_LOAD_TILE_BUFFER_GENERAL ld;
      CHECK(*p == V3D71_LOAD_TILE_BUFFER_GENERAL_opcode);
      V3D71_LOAD_TILE_BUFFER_GENERAL_unpack(p, &ld);
      CHECK(ld.buffer_to_load == Z && ld.input_image_format == V3D_OUTPUT_IMAGE_FORMAT_D16);
      CHECK(ld.memory_format == V3D_MEMORY_FORMAT_RASTER && ld.height_in_ub_or_stride == pd.depth.pitch);
      CHECK(ld.address == bo->offset + 4096);
      p += V3D71_LOAD_TILE_BUFFER_GENERAL_length + V3D71_END_OF_LOADS_length;
      struct V3D71_STORE_TILE_BUFFER_GENERAL st;
      CHECK(*p == V3D71_STORE_TILE_BUFFER_GENERAL_opcode);
      V3D71_STORE_TILE_BUFFER_GENERAL_unpack(p, &st);
      CHECK(st.buffer_to_store == Z && st.output_image_format == V3D_OUTPUT_IMAGE_FORMAT_D16);
      CHECK(st.memory_format == V3D_MEMORY_FORMAT_RASTER && st.height_in_ub_or_stride == pd.depth.pitch);
      CHECK(st.address == bo->offset + 4096);
      pd.depth.pitch -= 64; /* under one row */
      CHECK(!mfrp_pass_begin(&pd, err, sizeof(err)));
   }
}

/* Where sample (x, y) of a UIF S8 image is: 8 x 8 samples in a microtile, 2 x 2 microtiles in a
 * block, columns of 4 blocks. In XOR images odd columns swap their halves of the page cache. */
static size_t s8_at(unsigned x, unsigned y, unsigned block_rows)
{
   const unsigned column = x / 64;
   unsigned row = y / 16;
   if (block_rows % 32 == 0 && column % 2)
      row ^= 16;
   return ((size_t)column * block_rows + row) * 1024 + x / 16 % 4 * 256 + (y / 8 % 2 * 2 + x / 8 % 2) * 64 + y % 8 * 8 + x % 8;
}

/* Linear rows go into a Stencil8 image and come back, and nothing around the region changes. */
static void s8_rows(unsigned width, unsigned height, unsigned block_rows, unsigned x0, unsigned y0, unsigned w, unsigned h)
{
   const size_t size = (size_t)mfrp_s8_pitch(width, height) * height, pitch = w + 5;
   uint8_t *image = malloc(size), *want = malloc(size), *in = malloc(pitch * h), *out = malloc(pitch * h);
   CHECK(image && want && in && out);
   memset(image, 0xa5, size);
   memset(want, 0xa5, size);
   memset(in, 0x11, pitch * h);
   memset(out, 0x11, pitch * h);
   for (unsigned y = 0; y < h; y++)
      for (unsigned x = 0; x < w; x++)
         want[s8_at(x0 + x, y0 + y, block_rows)] = in[y * pitch + x] = (uint8_t)(x * 7 + y * 13 + 1);
   mfrp_s8_move(image, width, height, x0, y0, w, h, in, (uint32_t)pitch, false);
   CHECK(!memcmp(image, want, size));
   mfrp_s8_move(image, width, height, x0, y0, w, h, out, (uint32_t)pitch, true);
   CHECK(!memcmp(out, in, pitch * h) && !memcmp(image, want, size));
   free(image);
   free(want);
   free(in);
   free(out);
}

int main(void)
{
   s8_rows(131, 156, 10, 0, 0, 131, 156);
   s8_rows(131, 156, 10, 3, 5, 90, 77);
   s8_rows(131, 156, 10, 130, 155, 1, 1);
   s8_rows(200, 512, 32, 0, 0, 200, 512);
   s8_rows(200, 512, 32, 61, 250, 71, 23);
   s8_rows(1, 1, 1, 0, 0, 1, 1);
   mf_offline_init(&gpu);
   CHECK(mf_device_init(&g_dev, &mf_offline_ops, &gpu));
   g_ok = true;
   struct mf_bo *bo = mf_bo_create(&g_dev, 4 * 1024 * 1024, "depth/stencil");
   CHECK(bo);
   struct mfrp_pass_desc pd = { .width = 65, .height = 47 };
   depth16(pd, bo);
   for (unsigned f = 1; f <= 2; f++) {
      pd.samples = f * f;
      pd.depth = pd.stencil = (struct mfrp_attachment){
         .pixel_format = 260, .handle = bo->handle, .va = bo->offset, .width = pd.width, .height = pd.height,
         .offset = 4096, .pitch = mfrp_zs_pitch(pd.width * f, pd.height * f), .store = 1, .clear = {0.75, 43}
      };
      for (unsigned load = 0; load < 4; ++load)
         for (unsigned store = 1; store < 4; ++store)
            transfers(pd, load, store, 3 * f);
      pd.depth.pitch -= 64;
      CHECK(!mfrp_pass_begin(&pd, err, sizeof(err)));
      pd.depth = pd.stencil;
      pd.depth.load = 1;
      pd.stencil.store = 0;
      struct mfrp_pass *pass = mfrp_pass_begin(&pd, err, sizeof(err));
      CHECK(pass && !pass->job.zs[1].surf.bo);
      CHECK(rp_split(pass, MF_RP_BARRIER, err, sizeof(err)));
      CHECK(pass->job.zs[0].load && pass->job.zs[0].store);
      CHECK(pass->job.zs[1].load && !pass->job.zs[1].store);
      CHECK(pass->job.zs[1].surf.bo == pass->zs_scratch[1] && pass->zs_scratch[1]);
      CHECK(mfrp_pass_end(pass, NULL, err, sizeof(err)));
   }
   pd.width = pd.height = 1;
   pd.samples = 1;
   pd.depth.width = pd.stencil.width = pd.depth.height = pd.stencil.height = 1;
   pd.depth.pitch = pd.stencil.pitch = mfrp_zs_pitch(1, 1);
   CHECK(pd.depth.pitch == 2048);
   transfers(pd, 3, 3, 1);
   pd.stencil.pitch = 128;
   pd.stencil.load = 1;
   CHECK(!mfrp_pass_begin(&pd, err, sizeof(err)));
   /* Narrow last tile. 34 UIF block rows need four rows of bank
    * padding, while a full 32-row page cache uses XOR addressing. */
   pd.depth.width = pd.stencil.width = pd.width = 835;
   pd.depth.height = pd.stencil.height = pd.height = 540;
   pd.depth.pitch = pd.stencil.pitch = mfrp_zs_pitch(pd.width, pd.height);
   transfers(pd, 3, 3, 38);
   pd.depth.height = pd.stencil.height = pd.height = 512;
   transfers(pd, 3, 3, 32);
   pd.width = 65;
   pd.height = 47;
   struct mfcs_texture image = {
      .pixel_format = 260, .owned_bo = 1, .offset = 4096, .width = 65, .height = 47,
      .pitch = mfrp_zs_pitch(65, 47), .levels = 2,
      .level_pitch = { mfrp_zs_pitch(65, 47), mfrp_zs_pitch(32, 23) },
      .level_offset = { 4096, 4096 + 47 * mfrp_zs_pitch(65, 47) }
   };
   struct mfcs_texture view = image;
   mfcs_bind_depth_plane(&view);
   CHECK(view.pixel_format == 252 && view.offset == image.offset && view.pitch * 2 == image.pitch);
   CHECK(view.level_pitch[0] == view.pitch && view.level_pitch[1] * 2 == image.level_pitch[1]);
   CHECK(view.level_offset[1] == image.level_offset[1]);
   CHECK(tex_byte_span(&view) == 47 * image.pitch + 23 * view.level_pitch[1]);
   view = image; /* 4x: twice the rows, the same two planes */
   view.kind = MFCS_TEX_2D_MS;
   view.levels = 1;
   view.pitch = mfrp_zs_pitch(130, 94);
   mfcs_bind_depth_plane(&view);
   CHECK(view.pixel_format == 252 && view.offset == image.offset && view.pitch * 2 == mfrp_zs_pitch(130, 94));
   CHECK(tex_byte_span(&view) == 94 * view.pitch);
   view = image;
   view.owned_bo = 0;
   mfcs_bind_depth_plane(&view);
   CHECK(view.pixel_format == 260 && view.pitch == image.pitch);
   view = image;
   view.kind = MFCS_TEX_2D_ARRAY;
   view.layers = 2;
   mfcs_bind_depth_plane(&view);
   CHECK(view.pixel_format == 260 && view.pitch == image.pitch);

   /* Two layers with independent pitches and slice strides. */
   pd.samples = 1;
   pd.layers = 2;
   pd.depth = (struct mfrp_attachment){
      .pixel_format = 252, .handle = bo->handle, .va = bo->offset, .width = pd.width, .height = pd.height,
      .pitch = 320, .layer_stride = 16384, .load = 1, .store = 1
   };
   pd.stencil = (struct mfrp_attachment){.pixel_format = 253,
                                         .handle = bo->handle,
                                         .va = bo->offset,
                                         .width = pd.width,
                                         .height = pd.height,
                                         .offset = 32768,
                                         .pitch = mfrp_s8_pitch(65, 47),
                                         .layer_stride = 12288,
                                         .load = 1,
                                         .store = 1};
   /* Stencil8 is UIF S8: 48 padded rows of 128 bytes fit 47 rows of a wider pitch */
   CHECK(pd.stencil.pitch == 192);
   struct mfrp_pass *pass = mfrp_pass_begin(&pd, err, sizeof(err));
   CHECK(pass && pass->job.zs[0].layer_stride == 16384 && pass->job.zs[1].layer_stride == 12288);
   CHECK(pass->job.zs[1].surf.offset == 32768 && pass->job.zs[1].surf.stride == 128);
   CHECK(pass->job.zs[1].surf.tiling == MF_TILING_UIF_NO_XOR && pass->job.zs[1].surf.padded_height_ub == 3);
   CHECK(mfrp_pass_end(pass, NULL, err, sizeof(err)));
   CHECK(!mf_validate_submit(&g_dev, &gpu.cl[gpu.cl_count - 1], gpu.bos, gpu.bo_count, NULL, stderr));
   pd.stencil.layer_stride = 8192; /* under one image */
   CHECK(!mfrp_pass_begin(&pd, err, sizeof(err)));
   pd.stencil.layer_stride = 12288 + 16;
   CHECK(!mfrp_pass_begin(&pd, err, sizeof(err)));

   /* A Stencil8 alone with narrow last tiles (131 = 2 x 64 + 3, 156 = 4 x 32 + 28), the
    * pass shape whose raster S8 store stopped the render list on the Pi. */
   pd.layers = 1;
   pd.width = 131;
   pd.height = 156;
   memset(&pd.depth, 0, sizeof(pd.depth));
   pd.stencil = (struct mfrp_attachment){.pixel_format = 253,
                                         .handle = bo->handle,
                                         .va = bo->offset,
                                         .width = 131,
                                         .height = 156,
                                         .offset = 65536,
                                         .pitch = mfrp_s8_pitch(131, 156),
                                         .load = 1,
                                         .store = 1};
   CHECK(pd.stencil.pitch == 256 &&
         pd.stencil.pitch * 156 >= mf_surface_uif_size_fmt(131, 156, MF_FORMAT_S8));
   pass = mfrp_pass_begin(&pd, err, sizeof(err));
   CHECK(pass && !pass->job.zs[0].surf.bo && pass->job.zs[1].surf.bo);
   const uint8_t *p = pass->job.indirect.base;
   CHECK(mfrp_pass_end(pass, NULL, err, sizeof(err)));
   CHECK(!mf_validate_submit(&g_dev, &gpu.cl[gpu.cl_count - 1], gpu.bos, gpu.bo_count, NULL, stderr));
   CHECK(*p == V3D71_TILE_COORDINATES_IMPLICIT_opcode);
   p += V3D71_TILE_COORDINATES_IMPLICIT_length;
   struct V3D71_LOAD_TILE_BUFFER_GENERAL ld;
   CHECK(*p == V3D71_LOAD_TILE_BUFFER_GENERAL_opcode);
   V3D71_LOAD_TILE_BUFFER_GENERAL_unpack(p, &ld);
   CHECK(ld.buffer_to_load == STENCIL && ld.input_image_format == V3D_OUTPUT_IMAGE_FORMAT_S8);
   CHECK(ld.memory_format == V3D_MEMORY_FORMAT_UIF_NO_XOR && ld.height_in_ub_or_stride == 10);
   CHECK(ld.address == bo->offset + 65536);
   p += V3D71_LOAD_TILE_BUFFER_GENERAL_length;
   CHECK(*p == V3D71_END_OF_LOADS_opcode);
   p += V3D71_END_OF_LOADS_length;
   struct V3D71_STORE_TILE_BUFFER_GENERAL st;
   CHECK(*p == V3D71_STORE_TILE_BUFFER_GENERAL_opcode);
   V3D71_STORE_TILE_BUFFER_GENERAL_unpack(p, &st);
   CHECK(st.buffer_to_store == STENCIL && st.output_image_format == V3D_OUTPUT_IMAGE_FORMAT_S8);
   CHECK(st.memory_format == V3D_MEMORY_FORMAT_UIF_NO_XOR && st.height_in_ub_or_stride == 10);
   CHECK(st.address == bo->offset + 65536);
   /* a raster pitch, or a misaligned image, is refused rather than run */
   pd.stencil.pitch = 192;
   CHECK(!mfrp_pass_begin(&pd, err, sizeof(err)));
   pd.stencil.pitch = 256;
   pd.stencil.offset = 65536 + 16;
   CHECK(!mfrp_pass_begin(&pd, err, sizeof(err)));
   mf_bo_destroy(&g_dev, bo);
   mf_device_finish(&g_dev);
   puts("PASS independent depth and stencil transfers, samples, split and late stores");
   return 0;
}
