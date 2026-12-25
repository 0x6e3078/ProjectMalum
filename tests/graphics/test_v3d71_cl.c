/* test_v3d71_cl.c - offline milestone test.
 *
 *  1. identify a V3D 7.1.7 (Pi 5) through GET_PARAM and init Mesa's compiler
 *  2. compile a textured-quad pipeline (VS: pos+uv passthrough, FS: one
 *     texture sample) from NIR to QPU code, disassemble it
 *  3. encode job A: clear a 1920x1080 BGRA8 raster framebuffer (RCL only)
 *  4. encode a TFU job: raster BGRA8 256x256 texture -> UIF
 *  5. encode job B: clear + one textured quad (BCL + RCL)
 *  6. validate both jobs structurally and dump them as CLIF
 *
 * Usage: test_v3d71_cl [outdir]   (default out/test)
 * Exit status is non-zero on any failure. */
#include "mfv3d.h"
#include "mfv3d_offline.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "broadcom/common/v3d_device_info.h"
#include "broadcom/common/v3d_tiling.h"
#include "broadcom/compiler/v3d_compiler.h"
#include "pipe/p_state.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "texel_fetch.h"
#include "attr_records.h"

static int failures;
#define CHECK(cond, ...)                                                    \
   do {                                                                     \
      if (!(cond)) {                                                        \
         failures++;                                                        \
         fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
         fprintf(stderr, __VA_ARGS__);                                      \
         fprintf(stderr, "\n");                                             \
      }                                                                     \
   } while (0)

static FILE *
open_out(const char *dir, const char *name)
{
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s", dir, name);
   FILE *f = fopen(path, "w");
   if (!f) {
      perror(path);
      exit(2);
   }
   return f;
}

/* VS: in float2 pos [[attribute(0)]], in float2 uv [[attribute(1)]]
 *     out position = float4(pos, 0, 1), out uv */
static nir_shader *
make_vs(struct mf_device *dev)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, mf_nir_options(dev), "quad_vs");
   nir_variable *in_pos = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec_type(2), "pos");
   in_pos->data.location = VERT_ATTRIB_GENERIC0;
   nir_variable *in_uv = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec_type(2), "uv");
   in_uv->data.location = VERT_ATTRIB_GENERIC1;
   nir_variable *out_pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "position");
   out_pos->data.location = VARYING_SLOT_POS;
   nir_variable *out_uv = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec_type(2), "v_uv");
   out_uv->data.location = VARYING_SLOT_VAR0;

   nir_def *p = nir_load_var(&b, in_pos);
   nir_store_var(&b, out_pos,
                 nir_vec4(&b, nir_channel(&b, p, 0), nir_channel(&b, p, 1),
                          nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f)), 0xf);
   nir_store_var(&b, out_uv, nir_load_var(&b, in_uv), 0x3);
   return b.shader;
}

/* the quad VS that also writes the layer: the instance id (layered rendering, 2r2) */
static nir_shader *
make_vs_layer(struct mf_device *dev)
{
   nir_shader *s = make_vs(dev);
   nir_builder b = nir_builder_at(nir_after_impl(nir_shader_get_entrypoint(s)));
   nir_variable *out_layer = nir_variable_create(s, nir_var_shader_out, glsl_uint_type(), "layer");
   out_layer->data.location = VARYING_SLOT_LAYER;
   out_layer->data.interpolation = INTERP_MODE_FLAT;
   nir_store_var(&b, out_layer, nir_load_instance_id(&b), 0x1);
   return s;
}

/* the quad VS that also writes [[point_size]] 7 (2t) */
static nir_shader *
make_vs_psiz(struct mf_device *dev, bool layer)
{
   nir_shader *s = layer ? make_vs_layer(dev) : make_vs(dev);
   nir_builder b = nir_builder_at(nir_after_impl(nir_shader_get_entrypoint(s)));
   nir_variable *out_ps = nir_variable_create(s, nir_var_shader_out, glsl_float_type(), "point_size");
   out_ps->data.location = VARYING_SLOT_PSIZ;
   nir_store_var(&b, out_ps, nir_imm_float(&b, 7.0f), 0x1);
   return s;
}

/* VS with count float2 attributes that reads only those in 'read'. The position is the first of them, plus the
 * built-ins asked for; the others go into the varying. */
static nir_shader *
make_vs_reads(struct mf_device *dev, unsigned count, unsigned read, bool vid, bool iid)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, mf_nir_options(dev), "reads_vs");
   nir_def *pos = nir_imm_vec2(&b, 0.25f, 0.25f), *sum = nir_imm_vec2(&b, 0.5f, 0.5f);
   bool first = true;
   for (unsigned i = 0; i < count; i++) {
      nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec_type(2), "in");
      in->data.location = VERT_ATTRIB_GENERIC0 + i;
      if (!(read & (1u << i)))
         continue;
      if (first)
         pos = nir_load_var(&b, in);
      else
         sum = nir_fadd(&b, sum, nir_load_var(&b, in));
      first = false;
   }
   nir_def *x = nir_channel(&b, pos, 0), *y = nir_channel(&b, pos, 1);
   if (vid)
      x = nir_fadd(&b, x, nir_u2f32(&b, nir_load_vertex_id(&b)));
   if (iid)
      y = nir_fadd(&b, y, nir_u2f32(&b, nir_load_instance_id(&b)));
   nir_variable *out_pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "position");
   out_pos->data.location = VARYING_SLOT_POS;
   nir_variable *out_uv = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec_type(2), "v_uv");
   out_uv->data.location = VARYING_SLOT_VAR0;
   nir_store_var(&b, out_pos, nir_vec4(&b, x, y, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f)), 0xf);
   nir_store_var(&b, out_uv, sum, 0x3);
   return b.shader;
}

/* FS: return tex.sample(samp, v_uv) */
static nir_shader *
make_fs(struct mf_device *dev)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "quad_fs");
   nir_variable *in_uv = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec_type(2), "v_uv");
   in_uv->data.location = VARYING_SLOT_VAR0;
   in_uv->data.interpolation = INTERP_MODE_SMOOTH;
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "color");
   out->data.location = FRAG_RESULT_DATA0;

   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->op = nir_texop_tex;
   tex->dest_type = nir_type_float32;
   tex->coord_components = 2;
   tex->texture_index = 0;
   tex->sampler_index = 0;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_load_var(&b, in_uv));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   nir_store_var(&b, out, &tex->def, 0xf);
   return b.shader;
}

static void
report(const char *what, uint32_t errors, const struct mf_cl_stats *st)
{
   printf("%-14s validate: %u error(s); BCL %u packets, RCL %u packets, tile list %u packets, "
          "%u draw(s), %u supertile(s), %u shader record(s)\n",
          what, errors, st->bcl_packets, st->rcl_packets, st->gtl_packets, st->draws,
          st->supertiles, st->shader_records);
}

static void
test_texel_fetch(struct mf_device *dev)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, mf_nir_options(dev), "fetch_levels");
   nir_tex_instr *t = nir_tex_instr_create(b.shader, 1);
   t->op = nir_texop_txf;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_imm_ivec2(&b, 0, 0));
   CHECK(!fetches_base_level(t), "missing level");
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
   CHECK(fetches_base_level(t), "constant base");
   t->op = nir_texop_txl;
   CHECK(!fetches_base_level(t), "sampled texture");
   t->op = nir_texop_txf;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 2));
   CHECK(!fetches_base_level(t), "constant higher level");
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_load_local_invocation_index(&b));
   CHECK(!fetches_base_level(t), "dynamic level");
   ralloc_free(b.shader);
}

int
main(int argc, char **argv)
{
   const char *outdir = argc > 1 ? argv[1] : "out/test";
   mkdir(outdir, 0755);

   struct mf_offline backend;
   mf_offline_init(&backend);
   struct mf_device dev;
   if (!mf_device_init(&dev, &mf_offline_ops, &backend)) {
      fprintf(stderr, "FAIL: device init\n");
      return 1;
   }
   test_texel_fetch(&dev);
   printf("device: V3D %u.%u rev %u, %d QPUs, VPM %d bytes, clipper granularity %.0f, "
          "CLE readahead %u, draw-index record %s\n",
          dev.devinfo->ver / 10, dev.devinfo->ver % 10, dev.devinfo->rev, dev.devinfo->qpu_count,
          dev.devinfo->vpm_size, dev.devinfo->clipper_xy_granularity, dev.devinfo->cle_readahead,
          dev.has_draw_index_record ? "yes" : "no");

   /* ---------------- shaders ---------------- */
   FILE *slog = open_out(outdir, "quad_pipeline.txt");
   struct mf_render_pipeline pipe;
   const uint8_t comps[2] = { 2, 2 };
   bool ok = mf_pipeline_compile(&dev, make_vs(&dev), make_fs(&dev), 2, comps,
                                 false /* swap_rb in store, not in FS */, false, &pipe, slog);
   CHECK(ok, "pipeline compile");
   if (!ok)
      return 1;
   fprintf(slog, "\n== coordinate shader ==\n");
   mf_shader_disasm(&dev, &pipe.cs, slog);
   fprintf(slog, "\n== vertex shader ==\n");
   mf_shader_disasm(&dev, &pipe.vs, slog);
   fprintf(slog, "\n== fragment shader ==\n");
   mf_shader_disasm(&dev, &pipe.fs, slog);
   fclose(slog);
   printf("pipeline: cs %u, vs %u, fs %u QPU instructions; VPM bin As=%u Vc=%u Ve=%u, "
          "render As=%u Vc=%u Ve=%u\n",
          pipe.cs.qpu_count, pipe.vs.qpu_count, pipe.fs.qpu_count, pipe.vpm_bin_As,
          pipe.vpm_bin_Vc, pipe.vpm_bin_Ve, pipe.vpm_As, pipe.vpm_Vc, pipe.vpm_Ve);

   /* ---------------- render target ---------------- */
   const uint32_t W = 1920, H = 1080;
   struct mf_bo *fb_bo = mf_bo_create(&dev, W * H * 4, "framebuffer");
   struct mf_surface fb;
   mf_surface_init_raster(&fb, fb_bo, 0, W, H, W * 4, MF_FORMAT_BGRA8_UNORM);

   /* ---------------- job A: clear ---------------- */
   const float clear[4] = { 0.10f, 0.20f, 0.40f, 1.0f };
   struct mf_job ja;
   CHECK(mf_job_begin(&dev, &ja, &fb, MF_LOAD_CLEAR, clear), "job A begin");
   struct mf_submit_cl sa;
   CHECK(mf_job_end(&ja, &sa), "job A end");
   CHECK(!ja.store_bounds.x1, "clear cannot preserve the previous image");
   {
      const struct mf_rt_target target = {.surf = fb, .load = MF_LOAD_LOAD, .store = true};
      struct mf_job edge;
      struct mf_submit_cl cmd;
      CHECK(mf_job_begin_targets(&dev, &edge, NULL, &target, 1, W, H, 1), "edge begin");
      edge.render_bbox_only = true;
      edge.bb_x0 = W - 1;
      edge.bb_y0 = H - 1;
      edge.bb_x1 = W;
      edge.bb_y1 = H;
      CHECK(mf_job_end(&edge, &cmd), "edge end");
      struct mf_rect r = edge.store_bounds;
      CHECK(edge.perf_st_emit == 1 && r.x0 > 0 && r.y0 > 0 &&
            r.x0 < W - 1 && r.y0 < H - 1 && r.x1 == W && r.y1 == H,
            "last stored supertile must expand the clip and end at the framebuffer edge");
      mf_job_destroy(&edge);
   }
   CHECK(sa.bcl_start == sa.bcl_end, "clear-only job must not have a binning list");
   struct mf_cl_stats st;
   FILE *vlog = open_out(outdir, "validate.txt");
   fprintf(vlog, "== job A (clear) ==\n");
   uint32_t ea = mf_validate_submit(&dev, &sa, ja.bos, ja.bo_count, &st, vlog);
   report("job A (clear)", ea, &st);
   CHECK(ea == 0, "job A has %u validation errors (see validate.txt)", ea);
   CHECK(st.draws == 0 && st.supertiles > 0, "job A shape");
   FILE *ca = open_out(outdir, "clear.clif");
   mf_clif_dump(&dev, &sa, ja.bos, ja.bo_count, ca, true);
   fclose(ca);
   CHECK(mf_offline_ops.submit_cl(&backend, &sa), "job A submit");

   /* ---------------- texture + TFU ---------------- */
   const uint32_t TW = 256, TH = 256;
   struct mf_bo *src_bo = mf_bo_create(&dev, TW * TH * 4, "tex_linear");
   uint32_t *px = src_bo->map;
   for (uint32_t y = 0; y < TH; y++)
      for (uint32_t x = 0; x < TW; x++)
         px[y * TW + x] = (((x >> 5) ^ (y >> 5)) & 1) ? 0xffff8000u : 0xff0040ffu; /* BGRA */
   struct mf_surface tex_lin, tex_uif;
   mf_surface_init_raster(&tex_lin, src_bo, 0, TW, TH, TW * 4, MF_FORMAT_BGRA8_UNORM);
   struct mf_bo *uif_bo = mf_bo_create(&dev, mf_surface_uif_size(TW, TH), "tex_uif");
   mf_surface_init_uif(&tex_uif, uif_bo, 0, TW, TH, MF_FORMAT_BGRA8_UNORM);
   struct mf_submit_tfu tfu;
   CHECK(mf_tfu_raster_to_uif(&dev, &tex_lin, &tex_uif, &tfu), "TFU encode");
   CHECK(tfu.ios == ((TH << 16) | TW), "TFU ios");
   CHECK(((tfu.icfg >> 23) & 0xf) == 0 && ((tfu.icfg >> 16) & 0x7f) == 4, "TFU icfg raster->RGBA8");
   CHECK(((tfu.v71_ioc >> 12) & 0xf) == 6 || ((tfu.v71_ioc >> 12) & 0xf) == 7, "TFU ioc UIF format");
   CHECK((tfu.v71_ioc >> 16) == tex_uif.padded_height_ub, "TFU ioc padded height");
   CHECK(tfu.iis == TW, "TFU iis = stride in pixels");
   CHECK(mf_offline_ops.submit_tfu(&backend, &tfu), "TFU submit");
   printf("TFU: %ux%u raster -> %s (padded height %u UIF blocks): icfg=0x%08x iia=0x%08x "
          "iis=%u ioa=0x%08x ios=0x%08x ioc=0x%08x\n",
          TW, TH, tex_uif.tiling == MF_TILING_UIF_XOR ? "UIF_XOR" : "UIF_NO_XOR",
          tex_uif.padded_height_ub, tfu.icfg, tfu.iia, tfu.iis, tfu.ioa, tfu.ios, tfu.v71_ioc);
   /* The offline backend does not run the TFU; tile on the CPU with Mesa's
    * tiling code so the UIF BO holds what the hardware would produce. */
   struct pipe_box box = { .x = 0, .y = 0, .z = 0, .width = TW, .height = TH, .depth = 1 };
   v3d_store_tiled_image(uif_bo->map, tex_uif.stride, src_bo->map, TW * 4,
                         tex_uif.tiling == MF_TILING_UIF_XOR ? V3D_TILING_UIF_XOR : V3D_TILING_UIF_NO_XOR,
                         4, tex_uif.padded_height_ub * 8, &box);

   /* ---------------- vertex buffer ---------------- */
   /* centered 960x540 quad: two triangles, (x, y, u, v) */
   const float verts[6][4] = {
      { -0.5f,  0.5f, 0.0f, 0.0f }, {  0.5f,  0.5f, 1.0f, 0.0f }, { -0.5f, -0.5f, 0.0f, 1.0f },
      {  0.5f,  0.5f, 1.0f, 0.0f }, {  0.5f, -0.5f, 1.0f, 1.0f }, { -0.5f, -0.5f, 0.0f, 1.0f },
   };
   struct mf_bo *vb_bo = mf_bo_create(&dev, sizeof(verts), "vertices");
   memcpy(vb_bo->map, verts, sizeof(verts));

   /* ---------------- job B: clear + textured quad ---------------- */
   struct mf_job jb;
   CHECK(mf_job_begin(&dev, &jb, &fb, MF_LOAD_CLEAR, clear), "job B begin");
   struct mf_draw d;
   memset(&d, 0, sizeof(d));
   d.pipeline = &pipe;
   d.vb.bo = vb_bo;
   d.vb.stride = 16;
   d.attr_offsets[0] = 0;
   d.attr_offsets[1] = 8;
   d.first_vertex = 0;
   d.vertex_count = 6;
   d.num_textures = 1;
   d.textures[0].surface = &tex_uif;
   d.textures[0].linear_filter = true;
   d.textures[0].clamp_to_edge = true;
   d.vp_x = 0; d.vp_y = 0; d.vp_w = (float)W; d.vp_h = (float)H;
   CHECK(mf_job_draw(&jb, &d), "job B draw");
   struct mf_submit_cl sb;
   CHECK(mf_job_end(&jb, &sb), "job B end");
   CHECK(sb.bcl_start != sb.bcl_end, "draw job needs a binning list");
   fprintf(vlog, "== job B (textured quad) ==\n");
   uint32_t eb = mf_validate_submit(&dev, &sb, jb.bos, jb.bo_count, &st, vlog);
   report("job B (quad)", eb, &st);
   CHECK(eb == 0, "job B has %u validation errors (see validate.txt)", eb);
   CHECK(st.draws == 1 && st.shader_records == 1, "job B shape");
   /* negative checks: the validator must notice broken jobs */
   {
      struct mf_bo *subset[MF_MAX_JOB_BOS];
      uint32_t n = 0;
      for (uint32_t i = 0; i < jb.bo_count; i++)
         if (jb.bos[i] != uif_bo)
            subset[n++] = jb.bos[i];
      fprintf(vlog, "== negative: job B without the texture BO ==\n");
      uint32_t e1 = mf_validate_submit(&dev, &sb, subset, n, &st, vlog);
      struct mf_submit_cl bad = sb;
      bad.rcl_end -= 1;   /* drop END_OF_RENDERING */
      fprintf(vlog, "== negative: truncated RCL ==\n");
      uint32_t e2 = mf_validate_submit(&dev, &bad, jb.bos, jb.bo_count, &st, vlog);
      printf("negative checks: missing texture BO -> %u error(s), truncated RCL -> %u error(s)\n", e1, e2);
      CHECK(e1 > 0, "validator missed a BO absent from the job");
      CHECK(e2 > 0, "validator missed a truncated RCL");
   }
   /* ---------------- job C: the quad into a 4x target + resolve (2q) ---------------- */
   {
      /* the FS compiled for 4x passes; 64x48 RGBA8 samples (128x96 rows) and resolve, transient
       * Depth32Float 4x */
      struct mf_render_pipeline mpipe;
      const enum mf_format fmts[1] = { MF_FORMAT_RGBA8_UNORM };
      const struct mf_fs_ms ms = { .msaa = true };
      bool mok = mf_pipeline_compile_fs_targets_cb(&dev, make_fs(&dev), 2, comps, fmts, 1, 0, &ms, NULL, NULL, &mpipe,
                                                   NULL) &&
                 mf_pipeline_compile_vs_stage(&dev, make_vs(&dev), &mpipe, NULL);
      CHECK(mok && mpipe.msaa && !mpipe.sample_rate, "4x pipeline compile");
      const uint32_t MW = 64, MH = 48;
      struct mf_bo *ms_bo = mf_bo_create(&dev, 2 * MW * 4 * 2 * MH, "ms_samples");
      struct mf_bo *rs_bo = mf_bo_create(&dev, MW * 4 * MH, "ms_resolve");
      struct mf_rt_target rt;
      memset(&rt, 0, sizeof(rt));
      mf_surface_init_raster(&rt.surf, ms_bo, 0, MW, MH, 2 * MW * 4, MF_FORMAT_RGBA8_UNORM);
      mf_surface_init_raster(&rt.resolve, rs_bo, 0, MW, MH, MW * 4, MF_FORMAT_RGBA8_UNORM);
      rt.load = MF_LOAD_CLEAR;
      rt.store = true;
      struct mf_job jc;
      CHECK(mok && mf_job_begin_targets(&dev, &jc, NULL, &rt, 1, MW, MH, 4), "job C begin");
      CHECK(jc.msaa && jc.tile_w * jc.tile_h < 64 * 64, "job C: 4x tile buffer (tile %ux%u)", jc.tile_w, jc.tile_h);
      mf_job_set_zs(&jc, NULL, MF_FORMAT_D32F, MF_LOAD_CLEAR, false, 1.0f, 0);
      struct mf_draw_rt drt = { .write_mask = 0xf };
      struct mf_draw dc = d;
      dc.pipeline = &mpipe;
      dc.rt = &drt;
      dc.vp_w = (float)MW; dc.vp_h = (float)MH;
      CHECK(mf_job_draw(&jc, &dc), "job C draw");
      /* a single-sampled pipeline in the 4x job is refused */
      CHECK(!mf_job_draw(&jc, &d) && jc.failed, "job C: 1x pipeline not refused");
      jc.failed = false;
      struct mf_submit_cl sc;
      CHECK(mf_job_end(&jc, &sc), "job C end");
      fprintf(vlog, "== job C (4x quad + resolve) ==\n");
      uint32_t ec = mf_validate_submit(&dev, &sc, jc.bos, jc.bo_count, &st, vlog);
      report("job C (4x)", ec, &st);
      CHECK(ec == 0, "job C has %u validation errors (see validate.txt)", ec);
      FILE *mc = open_out(outdir, "msaa.clif");
      mf_clif_dump(&dev, &sc, jc.bos, jc.bo_count, mc, true);
      fclose(mc);
      /* the packets 4x needs, as the CLIF decoder prints them */
      char cpath[1024];
      snprintf(cpath, sizeof(cpath), "%s/msaa.clif", outdir);
      FILE *ci = fopen(cpath, "rb");
      static char clif[1 << 20];
      size_t cn = ci ? fread(clif, 1, sizeof(clif) - 1, ci) : 0;
      if (ci)
         fclose(ci);
      clif[cn] = 0;
      const char *want[] = { "Multisample Mode (4x): 1", "Rasterizer Oversample Mode: 1",
                             "Decimate mode: 3 /* all samples */", "Decimate mode: 1 /* 4x */" };
      for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++)
         CHECK(strstr(clif, want[i]), "job C: no '%s' in msaa.clif", want[i]);
      printf("job C: 4x quad + resolve, tile %ux%u, %u validation error(s)\n", jc.tile_w, jc.tile_h, ec);
      mf_job_destroy(&jc);
      mf_pipeline_destroy(&dev, &mpipe);
      mf_bo_destroy(&dev, ms_bo);
      mf_bo_destroy(&dev, rs_bo);
   }
   /* ---------------- job D: the quad into 3 layers, one instance each (2r2) ---------------- */
   {
      /* the vertex stage hands its layer to a pass-through geometry shader; the binner sorts
       * each instance into its layer's tile lists, the RCL renders the layers one after another */
      struct mf_render_pipeline lpipe;
      memset(&lpipe, 0, sizeof(lpipe));
      const enum mf_format fmts[1] = { MF_FORMAT_RGBA8_UNORM };
      nir_shader *lvs = make_vs_layer(&dev);
      mf_vs_prepare(lvs);
      bool lok = mf_pipeline_compile_fs_targets_cb(&dev, make_fs(&dev), 2, comps, fmts, 1, 0, NULL, NULL, NULL, &lpipe,
                                                   NULL) &&
                 mf_pipeline_compile_layered_vertex(&dev, lvs, MF_GS_PRIM_TRIANGLES, &lpipe, stderr);
      CHECK(lok && lpipe.has_gs && lpipe.gs.qpu_count && lpipe.gs_bin.qpu_count && lpipe.vpm_Gd && lpipe.vpm_bin_Gd,
            "layered pipeline compile (GS %u/%u instructions, Gd %u/%u)", lpipe.gs_bin.qpu_count, lpipe.gs.qpu_count,
            lpipe.vpm_bin_Gd, lpipe.vpm_Gd);
      const uint32_t LW = 200, LH = 136, LL = 3, lpitch = LW * 4, lstride = (lpitch * LH + 255u) & ~255u;
      struct mf_bo *l_bo = mf_bo_create(&dev, lstride * LL, "layers");
      struct mf_rt_target rt;
      memset(&rt, 0, sizeof(rt));
      mf_surface_init_raster(&rt.surf, l_bo, 0, LW, LH, lpitch, MF_FORMAT_RGBA8_UNORM);
      rt.layer_stride = lstride;
      rt.load = MF_LOAD_CLEAR;
      rt.store = true;
      struct mf_job jd;
      CHECK(lok && mf_job_begin_targets_layers(&dev, &jd, NULL, &rt, 1, LW, LH, 1, LL), "job D begin");
      CHECK(!mf_job_begin_targets_layers(&dev, &(struct mf_job){ 0 }, NULL, &rt, 1, LW, LH, 4, LL),
            "job D: layered 4x targets not refused");
      mf_job_set_zs(&jd, NULL, MF_FORMAT_D32F, MF_LOAD_CLEAR, false, 1.0f, 0);
      struct mf_draw_rt drt = { .write_mask = 0xf };
      struct mf_draw dd = d;
      dd.pipeline = &lpipe;
      dd.rt = &drt;
      dd.vp_w = (float)LW; dd.vp_h = (float)LH;
      dd.instance_count = LL;
      CHECK(mf_job_draw(&jd, &dd), "job D draw");
      /* lines through the triangle geometry shader are refused */
      dd.prim_type = MF_PRIM_LINES;
      CHECK(!mf_job_draw(&jd, &dd) && jd.failed, "job D: lines through a triangle layer GS not refused");
      jd.failed = false;
      struct mf_submit_cl sd;
      CHECK(mf_job_end(&jd, &sd), "job D end");
      fprintf(vlog, "== job D (layered quad, 3 layers) ==\n");
      uint32_t ed = mf_validate_submit(&dev, &sd, jd.bos, jd.bo_count, &st, vlog);
      report("job D (layers)", ed, &st);
      CHECK(ed == 0, "job D has %u validation errors (see validate.txt)", ed);
      CHECK(st.gs_records == 1, "job D: %u GS shader records", st.gs_records);
      FILE *ml = open_out(outdir, "layered.clif");
      mf_clif_dump(&dev, &sd, jd.bos, jd.bo_count, ml, true);
      fclose(ml);
      char cpath[1024];
      snprintf(cpath, sizeof(cpath), "%s/layered.clif", outdir);
      FILE *ci = fopen(cpath, "rb");
      static char clif[1 << 21];
      size_t cn = ci ? fread(clif, 1, sizeof(clif) - 1, ci) : 0;
      if (ci)
         fclose(ci);
      clif[cn] = 0;
      unsigned ngtl = 0, nbase = 0;
      for (const char *q = clif; (q = strstr(q, "\nGENERIC_TILE_LIST\n")); q++)
         ngtl++;
      for (const char *q = clif; (q = strstr(q, "\nMULTICORE_RENDERING_TILE_LIST_BASE\n")); q++)
         nbase++;
      CHECK(strstr(clif, "\nGL_G_SHADER\n") && strstr(clif, "Number of Layers: 3") &&
            strstr(clif, "Geometry Render Mode Shader Code Address: [gs+") &&
            strstr(clif, "Geometry Bin Mode Shader Code Address: [gs_bin+"),
            "job D: GS shader state / 3 layers / GS code missing from layered.clif");
      CHECK(ngtl == LL && nbase == LL, "job D: %u generic tile lists, %u tile list bases for %u layers", ngtl, nbase,
            LL);
      /* the layer stores: layer k at k * lstride */
      char want[96];
      for (uint32_t k = 1; k < LL; k++) {
         snprintf(want, sizeof(want), "0x%08x", (uint32_t)(l_bo->offset + k * lstride));
         CHECK(strstr(clif, want), "job D: no store to layer %u (%s)", k, want);
      }
      printf("job D: layered quad, %u layers %ux%u, %u generic tile lists, %u validation error(s)\n", LL, LW, LH,
             ngtl, ed);
      mf_job_destroy(&jd);
      mf_pipeline_destroy(&dev, &lpipe);
      mf_bo_destroy(&dev, l_bo);
   }
   /* ---------------- job E: points sized per vertex, without and with a layer GS (2t) ---------------- */
   {
      /* the size goes into the VPM after the fixed-function outputs and the shader record says
       * so ("point size in shaded vertex data"); the POINT_SIZE packet's size is then unused */
      const enum mf_format fmts[1] = { MF_FORMAT_RGBA8_UNORM };
      struct mf_render_pipeline ppipe, plpipe;
      memset(&plpipe, 0, sizeof(plpipe));
      bool pok = mf_pipeline_compile(&dev, make_vs_psiz(&dev, false), make_fs(&dev), 2, comps, false, false, &ppipe,
                                     NULL);
      nir_shader *plvs = make_vs_psiz(&dev, true);
      mf_vs_prepare(plvs);
      const bool plok = mf_pipeline_compile_fs_targets_cb(&dev, make_fs(&dev), 2, comps, fmts, 1, 0, NULL, NULL, NULL,
                                                          &plpipe, NULL) &&
                        mf_pipeline_compile_layered_vertex(&dev, plvs, MF_GS_PRIM_POINTS, &plpipe, stderr);
      CHECK(pok, "job E: per-vertex point size pipeline compile");
      CHECK(plok, "job E: layered per-vertex point size pipeline compile");
      /* the binning and rendering stages both carry the size (mf_job_draw fails the draw if not) */
      const uint32_t PW = 64, PH = 64, PL = 2, ppitch = PW * 4, pstride = ppitch * PH;
      struct mf_bo *p_bo = mf_bo_create(&dev, pstride * PL, "points");
      struct mf_rt_target rt;
      memset(&rt, 0, sizeof(rt));
      mf_surface_init_raster(&rt.surf, p_bo, 0, PW, PH, ppitch, MF_FORMAT_RGBA8_UNORM);
      rt.layer_stride = pstride;
      rt.load = MF_LOAD_CLEAR;
      rt.store = true;
      struct mf_job je;
      CHECK(pok && plok && mf_job_begin_targets_layers(&dev, &je, NULL, &rt, 1, PW, PH, 1, PL), "job E begin");
      mf_job_set_zs(&je, NULL, MF_FORMAT_D32F, MF_LOAD_CLEAR, false, 1.0f, 0);
      struct mf_draw_rt drt = { .write_mask = 0xf };
      struct mf_draw de = d;
      de.rt = &drt;
      de.vp_w = (float)PW; de.vp_h = (float)PH;
      de.prim_type = MF_PRIM_POINTS;
      de.pipeline = &ppipe;
      CHECK(mf_job_draw(&je, &de), "job E draw (points)");
      de.pipeline = &plpipe;
      de.instance_count = PL;
      CHECK(mf_job_draw(&je, &de), "job E draw (layered points)");
      struct mf_submit_cl se;
      CHECK(mf_job_end(&je, &se), "job E end");
      fprintf(vlog, "== job E (points sized per vertex) ==\n");
      uint32_t ee = mf_validate_submit(&dev, &se, je.bos, je.bo_count, &st, vlog);
      report("job E (points)", ee, &st);
      CHECK(ee == 0, "job E has %u validation errors (see validate.txt)", ee);
      FILE *pl = open_out(outdir, "points.clif");
      mf_clif_dump(&dev, &se, je.bos, je.bo_count, pl, true);
      fclose(pl);
      char cpath[1024];
      snprintf(cpath, sizeof(cpath), "%s/points.clif", outdir);
      FILE *ci = fopen(cpath, "rb");
      static char pclif[1 << 21];
      size_t cn = ci ? fread(pclif, 1, sizeof(pclif) - 1, ci) : 0;
      if (ci)
         fclose(ci);
      pclif[cn] = 0;
      unsigned on = 0, off = 0;
      for (const char *q = pclif; (q = strstr(q, "Point size in shaded vertex data: 1")); q++)
         on++;
      for (const char *q = pclif; (q = strstr(q, "Point size in shaded vertex data: 0")); q++)
         off++;
      CHECK(on == 2 && off == 0, "job E: %u shader records with the point size in the VPM, %u without (want 2, 0)",
            on, off);
      printf("job E: points sized per vertex, %u shader records take the size from the VPM, %u validation error(s)\n",
             on, ee);
      mf_job_destroy(&je);
      if (pok)
         mf_pipeline_destroy(&dev, &ppipe);
      mf_pipeline_destroy(&dev, &plpipe);
      mf_bo_destroy(&dev, p_bo);
   }
   /* ---------------- job W: the same draw with the frame cut down to its supertiles ---------------- */
   for (unsigned cover = 0; cover < 2; cover++) {
       /* RGBA16F raster like a compositor pass, 700..860 x 500..620 drawn. The frame, the clip window
       * and the viewport must move together with the target's address. */
       struct mf_bo *h_bo = mf_bo_create(&dev, W * H * 8, "half_target");
       struct mf_surface half;
       mf_surface_init_raster(&half, h_bo, 0, W, H, W * 8, MF_FORMAT_RGBA16F);
       struct mf_render_pipeline hpipe;
       const enum mf_format fmts[1] = {MF_FORMAT_RGBA16F};
       CHECK(mf_pipeline_compile_fs_targets_cb(&dev, make_fs(&dev), 2, comps, fmts, 1, 0, NULL, NULL, NULL,
                                               &hpipe, NULL) &&
                 mf_pipeline_compile_vs_stage(&dev, make_vs(&dev), &hpipe, NULL),
             "job W pipeline");
       static char text[2][1 << 21];
       for (unsigned on = 0; on < 2; on++) {
           struct mf_job jw;
           CHECK(mf_job_begin(&dev, &jw, &half, MF_LOAD_LOAD, clear), "job W begin");
           jw.render_bbox_only = true;
           jw.tile_cover = cover;
           jw.bin_window = on;
           struct mf_draw dw = d;
           dw.pipeline = &hpipe;
           dw.has_scissor = true;
           dw.sc_x0 = 700;
           dw.sc_y0 = 500;
           dw.sc_x1 = 860;
           dw.sc_y1 = 620;
           CHECK(mf_job_draw(&jw, &dw), "job W draw");
           if (cover) {
               const struct mf_rect r = {700, 500, 860, 620};
               mf_job_cover(&jw, &r, 1, NULL, 0);
           }
           const uint32_t tw = jw.tile_w, th = jw.tile_h;
           struct mf_submit_cl sw;
           CHECK(mf_job_end(&jw, &sw), "job W end");
           fprintf(vlog, "== job W (cover %u, window %u) ==\n", cover, on);
           uint32_t ew = mf_validate_submit(&dev, &sw, jw.bos, jw.bo_count, &st, vlog);
           report(on ? "job W (window)" : "job W (frame)", ew, &st);
           CHECK(ew == 0, "job W has %u validation errors (see validate.txt)", ew);
           if (on) {
               CHECK(jw.win_x <= 700 && jw.win_x + jw.width >= 860 && jw.win_y <= 500 &&
                         jw.win_y + jw.height >= 620,
                     "job W: window %u,%u %ux%u misses the draw", jw.win_x, jw.win_y, jw.width, jw.height);
               CHECK(jw.width <= 160 + 4 * tw && jw.height <= 120 + 4 * th && jw.win_x % tw == 0 &&
                         jw.win_y % th == 0,
                     "job W: window %u,%u %ux%u too large or off the tile grid", jw.win_x, jw.win_y, jw.width,
                     jw.height);
               CHECK(jw.color.offset == half.offset + jw.win_y * half.stride + jw.win_x * 8,
                     "job W: target address");
           } else {
               CHECK(jw.width == W && jw.height == H && !jw.win_x && !jw.win_y,
                     "job W: frame changed without bin_window");
           }
           const char *name = on ? "bin_window.clif" : "bin_frame.clif";
           FILE *wc = open_out(outdir, name);
           mf_clif_dump(&dev, &sw, jw.bos, jw.bo_count, wc, true);
           fclose(wc);
           char wpath[1024];
           snprintf(wpath, sizeof(wpath), "%s/%s", outdir, name);
           wc = fopen(wpath, "rb");
           size_t wn = wc ? fread(text[on], 1, sizeof(text[on]) - 1, wc) : 0;
           if (wc) fclose(wc);
           text[on][wn] = 0;
           const uint32_t ox = jw.win_x, oy = jw.win_y;
           char want[4][96];
           snprintf(want[0], sizeof(want[0]), "Width (in pixels): %u\n", jw.width);
           snprintf(want[1], sizeof(want[1]), "Clip Window Left Pixel Coordinate: %u\n", 700 - ox);
           snprintf(want[2], sizeof(want[2]), "Clip Window Bottom Pixel Coordinate: %u\n", 500 - oy);
           snprintf(want[3], sizeof(want[3]), "Clip Window Width in pixels: %u\n", 160);
           for (unsigned i = 0; i < 4; i++)
               CHECK(strstr(text[on], want[i]), "job W: no '%s' in %s", want[i], name);
           /* the viewport's centre: coarse * 64 + fine, less the window's corner */
           float v[4] = {0};
           const char *vp = strstr(text[on], "\nVIEWPORT_OFFSET\n");
           static const char *const field[4] = {"Coarse X: ", "Fine X: ", "Coarse Y: ", "Fine Y: "};
           for (unsigned i = 0; vp && i < 4; i++) {
               const char *f = strstr(vp, field[i]);
               v[i] = f ? strtof(f + strlen(field[i]), NULL) : -1e9f;
           }
           CHECK(vp && v[0] * 64 + v[1] == W / 2.0f - ox && v[2] * 64 + v[3] == H / 2.0f - oy,
                 "job W: viewport %g*64+%g, %g*64+%g with the corner at %u,%u", v[0], v[1], v[2], v[3], ox,
                 oy);
           mf_job_destroy(&jw);
       }
       mf_pipeline_destroy(&dev, &hpipe);
       mf_bo_destroy(&dev, h_bo);
   }
   /* ---------------- job F: depth bias with a clamp (2u) ---------------- */
   {
      /* setDepthBias:slopeScale:clamp:'s clamp is DEPTH_OFFSET's Limit */
      struct mf_job jf;
      CHECK(mf_job_begin(&dev, &jf, &fb, MF_LOAD_CLEAR, clear), "job F begin");
      mf_job_set_zs(&jf, NULL, MF_FORMAT_D32F, MF_LOAD_CLEAR, false, 1.0f, 0);
      struct mf_draw df = d;
      df.depth_enable = true;
      df.depth_func = MF_COMPARE_LESS;
      df.depth_bias_enable = true;
      df.depth_bias_units = 75497.0f;
      df.depth_bias_factor = 2.0f;
      df.depth_bias_limit = 0.0045f;
      CHECK(mf_job_draw(&jf, &df), "job F draw");
      struct mf_submit_cl sf;
      CHECK(mf_job_end(&jf, &sf), "job F end");
      fprintf(vlog, "== job F (depth bias clamp) ==\n");
      uint32_t ef = mf_validate_submit(&dev, &sf, jf.bos, jf.bo_count, &st, vlog);
      report("job F (depth bias)", ef, &st);
      CHECK(ef == 0, "job F has %u validation errors (see validate.txt)", ef);
      FILE *fl = open_out(outdir, "depth_bias.clif");
      mf_clif_dump(&dev, &sf, jf.bos, jf.bo_count, fl, true);
      fclose(fl);
      char cpath[1024];
      snprintf(cpath, sizeof(cpath), "%s/depth_bias.clif", outdir);
      FILE *ci = fopen(cpath, "rb");
      static char fclif[1 << 21];
      size_t cn = ci ? fread(fclif, 1, sizeof(fclif) - 1, ci) : 0;
      if (ci)
         fclose(ci);
      fclif[cn] = 0;
      const char *lim = strstr(fclif, "Limit: ");
      char limit[32] = "";
      if (lim)
         sscanf(lim + 7, "%31s", limit);
      CHECK(lim && fabs(atof(limit) - 0.0045) < 1e-6, "job F: DEPTH_OFFSET Limit is '%s' (want 0.0045)", limit);
      printf("job F: depth bias clamp, DEPTH_OFFSET Limit %s, %u validation error(s)\n", limit, ef);
      mf_job_destroy(&jf);
   }
   /* ---------------- job G: sampler LOD clamps and anisotropy (2v) ---------------- */
   {
      /* lodMinClamp 1.5, lodMaxClamp 2.5 (u4.8) and maxAnisotropy 16 reach SAMPLER_STATE */
      struct mf_job jg;
      CHECK(mf_job_begin(&dev, &jg, &fb, MF_LOAD_CLEAR, clear), "job G begin");
      struct mf_draw dg = d;
      dg.textures[0].sampler_explicit = true;
      dg.textures[0].min_linear = dg.textures[0].mag_linear = true;
      dg.textures[0].mip_filter = 2;
      dg.textures[0].min_lod = 384;
      dg.textures[0].max_lod = 640;
      dg.textures[0].max_aniso = 16;
      CHECK(mf_job_draw(&jg, &dg), "job G draw");
      struct mf_submit_cl sg;
      CHECK(mf_job_end(&jg, &sg), "job G end");
      fprintf(vlog, "== job G (sampler LOD clamps, anisotropy) ==\n");
      struct mf_cl_stats gst;
      memset(&gst, 0, sizeof(gst));
      uint32_t eg = mf_validate_submit(&dev, &sg, jg.bos, jg.bo_count, &gst, vlog);
      report("job G (sampler)", eg, &gst);
      CHECK(eg == 0, "job G has %u validation errors (see validate.txt)", eg);
      CHECK(gst.samplers > 0 && gst.sampler_min_lod == 1.5f && gst.sampler_max_lod == 2.5f && gst.sampler_aniso &&
               gst.sampler_max_aniso == 3,
            "job G: SAMPLER_STATE has LOD %g..%g, anisotropy %d/%u (want 1.5..2.5, enabled, 3 = 16x)",
            gst.sampler_min_lod, gst.sampler_max_lod, gst.sampler_aniso, gst.sampler_max_aniso);
      printf("job G: SAMPLER_STATE Min/Max Level-of-Detail %g/%g, anisotropy %s (Maximum Anisotropy %u), "
             "%u validation error(s)\n", gst.sampler_min_lod, gst.sampler_max_lod, gst.sampler_aniso ? "on" : "off",
             gst.sampler_max_aniso, eg);
      mf_job_destroy(&jg);
   }
   /* ---------------- job H: attributes that are declared, but not read ---------------- */
   {
      /* Every record keeps the sizes its two shaders were compiled for. Where a shader reads no attribute at
       * all, one of them is read for it (GFXH-930): attribute 0 for the vertex shader, which may have built-ins.
       * With those, attribute 0 is read by the coordinate shader too (GFXH-1602, counted in nir_to_vir.c). */
      const uint8_t four[4] = { 2, 2, 2, 2 };
      const uint32_t divisor[4] = { 0, 1, 0, 2 };
      FILE *ha = open_out(outdir, "attributes.clif");
      for (unsigned c = 0; c < 64; c++) {
         const unsigned read = c & 15;
         const bool vid = c & 16, iid = c & 32;
         struct mf_render_pipeline hp;
         CHECK(mf_pipeline_compile(&dev, make_vs_reads(&dev, 4, read, vid, iid), make_fs(&dev), 4, four, false, false, &hp,
                                   NULL), "job H %u compile", c);
         const struct v3d_vs_prog_data *bin = (const void *)hp.cs.prog_data, *render = (const void *)hp.vs.prog_data;
         struct mf_job jh;
         CHECK(mf_job_begin(&dev, &jh, &fb, MF_LOAD_CLEAR, clear), "job H begin");
         struct mf_draw dh = d;
         dh.pipeline = &hp;
         dh.instance_count = 3;
         for (unsigned i = 0; i < 4; i++) {
            dh.attr_offsets[i] = 4 * i;
            dh.attr_divisor[i] = divisor[i];
         }
         CHECK(mf_job_draw(&jh, &dh), "job H draw");
         struct mf_submit_cl sh;
         CHECK(mf_job_end(&jh, &sh), "job H end");
         fprintf(vlog, "== job H (reads %x, vertex id %d, instance id %d) ==\n", read, vid, iid);
         const uint32_t eh = mf_validate_submit(&dev, &sh, jh.bos, jh.bo_count, &st, vlog);
         CHECK(eh == 0, "job H, reads %x: %u validation errors (see validate.txt)", read, eh);
         uint32_t bin_sum = 0, render_sum = 0, bin_more = 0, render_more = 0;
         CHECK(attr_records.count == 4, "job H: %u attribute records", attr_records.count);
         for (unsigned i = 0; i < 4; i++) {
            CHECK(render->vattr_sizes[i] == ((read >> i) & 1 ? 2 : 0), "job H, reads %x: attribute %u has size %u",
                  read, i, render->vattr_sizes[i]);
            bin_sum += bin->vattr_sizes[i];
            render_sum += render->vattr_sizes[i];
            bin_more += attr_records.bin[i] - bin->vattr_sizes[i];
            render_more += attr_records.render[i] - render->vattr_sizes[i];
            CHECK(attr_records.bin[i] == bin->vattr_sizes[i] || (attr_records.bin[i] == 1 && !bin->vattr_sizes[i]),
                  "job H, reads %x: attribute %u, coordinate shader reads %u", read, i, attr_records.bin[i]);
            CHECK(attr_records.render[i] == render->vattr_sizes[i] || (attr_records.render[i] == 1 && !render_sum),
                  "job H, reads %x: attribute %u, vertex shader reads %u", read, i, attr_records.render[i]);
            CHECK(attr_records.address[i] == attr_records.address[0] + 4 * i && attr_records.stride[i] == 16 &&
                     attr_records.divisor[i] == divisor[i], "job H, reads %x: attribute %u moved", read, i);
         }
         const bool builtin_first = (vid || iid) && !bin->vattr_sizes[0];
         CHECK(bin_more == (builtin_first || !bin_sum), "job H, reads %x: coordinate shader reads %u more", read,
               bin_more);
         CHECK(!builtin_first || attr_records.bin[0] == 1, "job H, reads %x: attribute 0 and a built-in", read);
         CHECK(render_more == !render_sum, "job H, reads %x: vertex shader reads %u more", read, render_more);
         CHECK(render_sum || attr_records.render[0] == 1, "job H, reads %x: not attribute 0", read);
         fprintf(ha, "\n== reads %x, vertex id %d, instance id %d ==\n", read, vid, iid);
         mf_clif_dump(&dev, &sh, jh.bos, jh.bo_count, ha, true);
         mf_job_destroy(&jh);
         mf_pipeline_destroy(&dev, &hp);
      }
      fclose(ha);
      printf("job H: 64 shaders with attributes they don't read\n");
   }
   /* ---------------- job I: every attribute from a vertex buffer slot of its own ---------------- */
   {
      uint8_t two[16];
      memset(two, 2, sizeof(two));
      struct mf_render_pipeline ip;
      CHECK(mf_pipeline_compile(&dev, make_vs_reads(&dev, MF_MAX_VBS, 0xffff, false, false), make_fs(&dev),
                                MF_MAX_VBS, two, false, false, &ip, NULL), "job I compile");
      struct mf_job ji;
      CHECK(mf_job_begin(&dev, &ji, &fb, MF_LOAD_CLEAR, clear), "job I begin");
      struct mf_draw di = d;
      di.pipeline = &ip;
      di.vertex_count = 3;
      for (unsigned i = 0; i < MF_MAX_VBS; i++) {
         struct mf_vertex_buffer *vb = i ? &di.extra_vbs[i - 1] : &di.vb;
         vb->bo = d.vb.bo;
         vb->offset = d.vb.offset + 4 * i;
         vb->stride = 8 + 4 * (i % 2);
         di.attr_vb[i] = (uint8_t)i;
         di.attr_offsets[i] = 0;
      }
      CHECK(mf_job_draw(&ji, &di), "job I draw");
      struct mf_submit_cl si;
      CHECK(mf_job_end(&ji, &si), "job I end");
      fprintf(vlog, "== job I (%u vertex buffers) ==\n", MF_MAX_VBS);
      const uint32_t ei = mf_validate_submit(&dev, &si, ji.bos, ji.bo_count, &st, vlog);
      CHECK(ei == 0, "job I: %u validation errors (see validate.txt)", ei);
      CHECK(attr_records.count == MF_MAX_VBS, "job I: %u attribute records", attr_records.count);
      for (unsigned i = 0; i < MF_MAX_VBS; i++)
         CHECK(attr_records.address[i] == attr_records.address[0] + 4 * i && attr_records.stride[i] == 8 + 4 * (i % 2),
               "job I: attribute %u at %x, stride %u", i, attr_records.address[i], attr_records.stride[i]);
      printf("job I: %u attributes from %u vertex buffers\n", attr_records.count, MF_MAX_VBS);
      mf_job_destroy(&ji);
      mf_pipeline_destroy(&dev, &ip);
   }
   fclose(vlog);
   FILE *cb = open_out(outdir, "quad.clif");
   mf_clif_dump(&dev, &sb, jb.bos, jb.bo_count, cb, true);
   fclose(cb);
   CHECK(mf_offline_ops.submit_cl(&backend, &sb), "job B submit");

   /* the job must reference every BO the hardware will touch */
   int need[] = { (int)fb_bo->handle, (int)uif_bo->handle, (int)vb_bo->handle,
                  (int)pipe.cs.bo->handle, (int)pipe.vs.bo->handle, (int)pipe.fs.bo->handle };
   for (unsigned i = 0; i < sizeof(need) / sizeof(need[0]); i++) {
      bool found = false;
      for (uint32_t j = 0; j < sb.bo_handle_count; j++)
         found |= sb.bo_handles[j] == (uint32_t)need[i];
      CHECK(found, "job B BO list misses handle %d", need[i]);
   }
   printf("job B: bcl 0x%08x..0x%08x rcl 0x%08x..0x%08x qma 0x%08x qms %u qts 0x%08x, %u BOs\n",
          sb.bcl_start, sb.bcl_end, sb.rcl_start, sb.rcl_end, sb.qma, sb.qms, sb.qts,
          sb.bo_handle_count);

   mf_job_destroy(&ja);
   mf_job_destroy(&jb);
   mf_pipeline_destroy(&dev, &pipe);
   mf_bo_destroy(&dev, vb_bo);
   mf_bo_destroy(&dev, uif_bo);
   mf_bo_destroy(&dev, src_bo);
   mf_bo_destroy(&dev, fb_bo);
   mf_device_finish(&dev);

   printf("%s: %d failure(s); outputs in %s/\n", failures ? "FAILED" : "PASSED", failures, outdir);
   return failures ? 1 : 0;
}
