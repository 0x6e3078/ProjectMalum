/* Compile the pair as a render pipeline. Translating each stage alone
 * misses the fragment inputs generated from vertex clip distances. */
#include "mfcs.c"
#include "mfv3d_offline.h"
#include "broadcom/compiler/v3d_compiler.h"

static struct mf_offline gpu;

int main(void)
{
   char err[256] = "";
   FILE *file = fopen("clip.bc", "rb");
   if (!file) return 1;
   static uint8_t bytes[65536];
   size_t n = fread(bytes, 1, sizeof(bytes), file);
   fclose(file);
   mf_offline_init(&gpu);
   if (!n || n == sizeof(bytes) || !mfcs_init_backend(&mf_offline_ops, &gpu)) return 1;
   struct mfrp_pipeline_desc d = {
      .vs_bitcode = bytes, .vs_size = n, .vs_name = "clip_vertex",
      .fs_bitcode = bytes, .fs_size = n, .fs_name = "clip_fragment",
      .color[0] = { .pixel_format = 81, .write_mask = 15 },
      .rasterization_enabled = 1, .sample_count = 1, .has_vertex_desc = 1,
      .layout[0] = { .stride = 20, .step_function = 1, .step_rate = 1 },
      .attr[0] = { .format = 31 }, .attr[1] = { .format = 13, .offset = 16 }
   };
   struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
   struct rp_key key = {0};
   struct rp_variant *v = p ? rp_get_variant(p, &key, err, sizeof(err)) : NULL;
   struct mf_fs_inputs inputs = { .valid = true, .n = 6 };
   for (unsigned i = 0; i < inputs.n; ++i)
      inputs.slots[i] = v3d_slot_from_slot_and_component(VARYING_SLOT_CLIP_DIST0 + i / 4, i % 4).slot_and_component;
   if (!v || p->nattrs != 2 || p->attr_type[1] != MF_ATTR_USHORT || p->attr_comps[1] != 2 ||
       !mf_pipeline_fs_inputs_equal(&v->rp, &inputs)) {
      fprintf(stderr, "clip pipeline failed: %s\n", err);
      return 1;
   }
   mfrp_pipeline_destroy(p);
   puts("PASS integer vertex fetch, bit extraction and six clip distances");

   /* Every kind of draw has a variant that takes the distances of its own vertex function in and tests depth
    * after them: colour, no fragment function, four samples, points and the shader of one draw of many. */
   static const struct { const char *name; unsigned n; } cuts[] = {
      { "one_vertex", 1 }, { "fixed_vertex", 2 }, { "clip_vertex", 6 }, { "mixed_vertex", 7 }, { "zero_vertex", 8 } };
   unsigned cut_variants = 0;
   for (unsigned c = 0; c < sizeof(cuts) / sizeof(cuts[0]); c++)
      for (unsigned shape = 0; shape < 4; shape++) {
         struct mfrp_pipeline_desc e = d;
         e.vs_name = cuts[c].name;
         if (shape) e.depth_format = 252;
         if (shape == 1) {
            e.fs_bitcode = NULL;
            e.fs_size = 0;
            e.fs_name = NULL;
         }
         if (shape == 2) e.sample_count = 4;
         if (shape == 3) e.color[1] = (struct mfrp_color_desc){ .pixel_format = 70, .write_mask = 15 };
         struct mf_fs_inputs want = { .valid = true, .n = cuts[c].n };
         for (unsigned i = 0; i < want.n; i++)
            want.slots[i] =
               v3d_slot_from_slot_and_component(VARYING_SLOT_CLIP_DIST0 + i / 4, i % 4).slot_and_component;
         p = mfrp_pipeline_create(&e, err, sizeof(err));
         for (unsigned k = 0; k < 3; k++) {
            struct rp_key vk = { .points = k == 1, .raster_fragment_mask = k == 2 };
            v = p ? rp_get_variant(p, &vk, err, sizeof(err)) : NULL;
            const struct v3d_fs_prog_data *cut = v ? (const void *)v->rp.fs.prog_data : NULL;
            if (!cut || !cut->disable_ez || !mf_pipeline_fs_inputs_equal(&v->rp, &want)) {
               fprintf(stderr, "%s, shape %u, key %u: %s\n", cuts[c].name, shape, k, err);
               return 1;
            }
            cut_variants++;
         }
         mfrp_pipeline_destroy(p);
      }
   printf("PASS one to eight distances, constants too, in every kind of draw (%u variants)\n", cut_variants);

   /* With layers the distances go through the geometry shader. It takes in only what it hands on, so each distance
    * the fragment shader reads has to be among its inputs, for points, lines, triangles and strips. */
   static const struct { const char *name; unsigned n; } layered[] = {
      { "layer_one_vertex", 1 }, { "layer_mixed_vertex", 2 }, { "layer_vertex", 6 } };
   for (unsigned c = 0; c < sizeof(layered) / sizeof(layered[0]); c++) {
      struct mfrp_pipeline_desc e = d;
      e.vs_name = layered[c].name;
      p = mfrp_pipeline_create(&e, err, sizeof(err));
      for (unsigned prim = MF_GS_PRIM_POINTS; prim <= MF_GS_PRIM_TRIANGLE_STRIP; prim++) {
         struct rp_key vk = { .points = prim == MF_GS_PRIM_POINTS, .layer_prim = 1 + prim };
         v = p ? rp_get_variant(p, &vk, err, sizeof(err)) : NULL;
         const struct v3d_gs_prog_data *gs = v ? (const void *)v->rp.gs.prog_data : NULL;
         unsigned found = 0;
         for (unsigned i = 0; i < layered[c].n; i++) {
            const uint8_t want = v3d_slot_from_slot_and_component(VARYING_SLOT_CLIP_DIST0 + i / 4, i % 4).slot_and_component;
            for (unsigned k = 0; gs && k < gs->num_inputs; k++)
               found += gs->input_slots[k].slot_and_component == want;
         }
         if (found != layered[c].n) {
            fprintf(stderr, "%s, primitive %u: %u of %u distances in the geometry shader %s\n", layered[c].name, prim,
                    found, layered[c].n, err);
            return 1;
         }
      }
      mfrp_pipeline_destroy(p);
   }
   puts("PASS distances of a layered draw go through its geometry shader");
   d.vs_name = "packed_vertex";
   d.fs_name = "depth_fragment";
   d.depth_format = 252;
   d.layout[0].stride = 4;
   d.attr[0].format = d.attr[1].format = 1;
   d.attr[1].offset = 2;
   p = mfrp_pipeline_create(&d, err, sizeof(err));
   v = p ? rp_get_variant(p, &key, err, sizeof(err)) : NULL;
   const struct v3d_fs_prog_data *fs = v ? (const void *)v->rp.fs.prog_data : NULL;
   if (!fs || !fs->writes_z || fs->writes_z_from_fep || !fs->disable_ez ||
       p->nattrs != 2 || p->attr_type[0] != MF_ATTR_UBYTE_SCALED || p->attr_type[1] != MF_ATTR_UBYTE ||
       p->attr_comps[0] != 2 || p->attr_comps[1] != 2) {
      fprintf(stderr, "packed attributes and fragment depth failed: %s\n", err);
      return 1;
   }
   mfrp_pipeline_destroy(p);
   puts("PASS UChar2 numeric and integer fetch, explicit fragment depth and late depth test");

   /* [[front_facing]] truncated to a bool (MeshGradient's colour pass did this): no b2i1 left
    * for the V3D compiler, which aborts on it, in 1 and 2 target, 4x and RGBA16F variants */
   struct mfrp_pipeline_desc ff = d;
   ff.fs_name = "facing_fragment";
   const uint32_t ff_fmts[3] = { 81, 115, 81 };
   for (unsigned i = 0; i < 3; i++) {
      ff.color[0].pixel_format = ff_fmts[i];
      ff.color[1] = i == 2 ? (struct mfrp_color_desc){ .pixel_format = 70, .write_mask = 15 }
                           : (struct mfrp_color_desc){ 0 };
      ff.sample_count = i == 2 ? 4 : 1;
      p = mfrp_pipeline_create(&ff, err, sizeof(err));
      nir_shader *t = p ? rp_clone_template(&p->fs) : NULL;
      bool b2i1 = false;
      if (t)
         nir_foreach_function_impl(impl, t)
            nir_foreach_block(block, impl)
               nir_foreach_instr(instr, block)
                  b2i1 |= instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == nir_op_b2i1;
      ralloc_free(t);
      v = p ? rp_get_variant(p, &key, err, sizeof(err)) : NULL;
      if (!t || b2i1 || !v) {
         fprintf(stderr, "front-facing fragment %u failed (b2i1 %d): %s\n", i, b2i1, err);
         return 1;
      }
      mfrp_pipeline_destroy(p);
   }
   puts("PASS a [[front_facing]] bool truncated to a bool compiles (no b2i1)");

   /* No fragment function (RenderBox's mesh gradient depth pass): depth only, the colour
    * attachment's writes and blending off, an empty fragment stage writing the rasterised Z. */
   uint8_t with_fs[32], without_fs[32];
   if (!rp_disk_key(&d, with_fs)) return 1;
   d.fs_bitcode = NULL;
   d.fs_size = 0;
   d.fs_name = NULL;
   d.color[0].blend = 1;
   if (!rp_disk_key(&d, without_fs) || !memcmp(with_fs, without_fs, sizeof(with_fs))) {
      fprintf(stderr, "depth-only pipeline disk key failed\n");
      return 1;
   }
   p = mfrp_pipeline_create(&d, err, sizeof(err));
   v = p ? rp_get_variant(p, &key, err, sizeof(err)) : NULL;
   fs = v ? (const void *)v->rp.fs.prog_data : NULL;
   struct mf_fs_inputs none = { .valid = true };
   if (!fs || strcmp(p->name, "packed_vertex+-") || p->color[0].write_mask || p->color[0].blend ||
       p->nrt != 1 || !p->fs.read_only || p->fs.tex_mask || p->fs.info.buffer_mask || p->fs.info.fb_fetch_mask ||
       p->fs.info.render_target_mask || mfrp_pipeline_writes_memory(p) || fs->num_inputs ||
       !fs->writes_z || !fs->writes_z_from_fep || !fs->disable_ez || !mf_pipeline_fs_inputs_equal(&v->rp, &none)) {
      fprintf(stderr, "depth-only pipeline failed: %s\n", err);
      return 1;
   }
   /* a draw of it into a colour + depth pass, and the job it submits */
   struct mf_bo *rt = mf_bo_create(&g_dev, 64 * 1024, "colour"), *vb = mf_bo_create(&g_dev, 4096, "vertices");
   if (!rt || !vb) return 1;
   static const uint8_t tri[12] = { 0, 0, 0, 0, 255, 0, 0, 0, 0, 255, 0, 0 };
   memcpy(vb->map, tri, sizeof(tri));
   struct mfrp_pass_desc pd = { .width = 64, .height = 64 };
   pd.color[0] = (struct mfrp_attachment){ .pixel_format = 81, .handle = rt->handle, .va = rt->offset, .width = 64,
                                           .height = 64, .pitch = 256, .load = 2, .store = 1 };
   pd.depth = (struct mfrp_attachment){ .pixel_format = 252, .load = 2, .clear = { 1.0 } };
   struct mfrp_draw_state st = { .pipeline = p, .depth_compare = 1, .depth_write = 1 };
   st.vs.buffers[0] = (struct mfcs_buffer){ .handle = vb->handle, .va = vb->offset, .size = sizeof(tri) };
   st.viewport[2] = 64;
   st.viewport[3] = 64;
   st.viewport[5] = 1;
   const struct mfrp_draw dr = { .primitive = 3, .vertex_count = 3, .instance_count = 1 };
   struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
   if (!ps || !mfrp_draw(ps, &st, &dr, err, sizeof(err)) || !mfrp_pass_end(ps, NULL, err, sizeof(err)) ||
       mf_validate_submit(&g_dev, &gpu.cl[gpu.cl_count - 1], gpu.bos, gpu.bo_count, NULL, stderr)) {
      fprintf(stderr, "depth-only draw failed: %s\n", err);
      return 1;
   }
   mfrp_pipeline_destroy(p);
   mf_bo_destroy(&g_dev, rt);
   mf_bo_destroy(&g_dev, vb);
   puts("PASS pipeline without a fragment function: depth only, no colour writes, draw validates");

   /* The same through the AIR disk cache (the empty fragment stage stored and read back) and
    * deferred translation, for 1 and 2 targets, 4x with alpha to coverage / one, depth +
    * stencil, each with several variant keys. */
   char dir[] = "/tmp/malum-clip-XXXXXX";
   if (!mkdtemp(dir) || !mfcs_set_shader_cache_dir(dir)) {
      fprintf(stderr, "no AIR disk cache for the depth-only round trip\n");
      return 1;
   }
   struct mfrp_pipeline_desc shapes[4] = { d, d, d, d };
   shapes[1].color[1] = (struct mfrp_color_desc){ .pixel_format = 70, .write_mask = 15 };
   shapes[2] = shapes[1];
   shapes[2].sample_count = 4;
   shapes[2].alpha_to_coverage = shapes[2].alpha_to_one = 1;
   shapes[3].color[0].pixel_format = 115;
   shapes[3].depth_format = shapes[3].stencil_format = 260;
   unsigned variants = 0;
   for (unsigned s = 0; s < 4; s++) {
      uint8_t digest[32];
      size_t stored = 0;
      void *entry = NULL;
      for (unsigned round = 0; round < 3; round++) {
         struct mfrp_pipeline_desc e = shapes[s];
         e.defer_translation = round == 2;
         p = mfrp_pipeline_create(&e, err, sizeof(err));
         if (!p || !rp_ensure_translated(p, err, sizeof(err))) {
            fprintf(stderr, "depth-only shape %u round %u failed: %s\n", s, round, err);
            return 1;
         }
         mf_shader_cache_flush(&g_dev);
         if (round == 0) entry = rp_disk_key(&e, digest) ? mf_air_cache_read(&g_dev, digest, &stored) : NULL;
         for (unsigned k = 0; k < 3; k++) {
            struct rp_key vk = { .points = k == 1, .raster_fragment_mask = k == 2 };
            v = rp_get_variant(p, &vk, err, sizeof(err));
            fs = v ? (const void *)v->rp.fs.prog_data : NULL;
            if (!fs || fs->num_inputs || !fs->writes_z_from_fep) {
               fprintf(stderr, "depth-only shape %u round %u key %u failed: %s\n", s, round, k, err);
               return 1;
            }
            variants++;
         }
         mfrp_pipeline_destroy(p);
      }
      free(entry);
      if (!entry || !stored) {
         fprintf(stderr, "depth-only shape %u was not stored in the AIR disk cache\n", s);
         return 1;
      }
   }
   printf("PASS pipelines without a fragment function through the AIR disk cache and deferred "
          "translation (%u variants)\n", variants);

   /* rasterization off: a vertex function that stores (transform feedback) or does nothing */
   d.rasterization_enabled = 0;
   p = mfrp_pipeline_create(&d, err, sizeof(err));
   if (!p || !rp_get_variant(p, &key, err, sizeof(err))) {
       fprintf(stderr, "vertex-only pipeline failed: %s\n", err);
       return 1;
   }
   mfrp_pipeline_destroy(p);
   d.rasterization_enabled = 1;
   d.fs_size = 16;
   if (mfrp_pipeline_create(&d, err, sizeof(err))) return 1;
   puts("PASS vertex-only pipelines, and fragment sizes without a function refused");

   /* Samplers written in a shader, as Metal's compiler on the M1 packs them. */
   static const struct { const char *name; uint64_t bits; uint8_t address, border, linear; } samplers[] = {
      { "clamp_to_edge", 34901797601017929, MFCS_ADDR_CLAMP_EDGE, 0, 0 },
      { "clamp_to_zero", 34901797601017856, MFCS_ADDR_CLAMP_ZERO, 0, 0 },
      { "opaque_black", 106959391638945792, MFCS_ADDR_CLAMP_BORDER, MFCS_BORDER_OPAQUE_BLACK, 0 },
      { "opaque_black, linear", 106959391638948352, MFCS_ADDR_CLAMP_BORDER, MFCS_BORDER_OPAQUE_BLACK, 1 },
      { "opaque_white", 179016985676873728, MFCS_ADDR_CLAMP_BORDER, MFCS_BORDER_OPAQUE_WHITE, 0 },
      { "opaque_white, linear", 179016985676876288, MFCS_ADDR_CLAMP_BORDER, MFCS_BORDER_OPAQUE_WHITE, 1 } };
   for (unsigned i = 0; i < sizeof(samplers) / sizeof(samplers[0]); i++) {
      struct sampler_key k = {0};
      decode_inline_sampler(samplers[i].bits, &k);
      if (k.addr_s != samplers[i].address || k.addr_t != k.addr_s || k.addr_r != k.addr_s ||
          k.border != samplers[i].border || k.min_linear != samplers[i].linear || k.mag_linear != k.min_linear) {
         fprintf(stderr, "sampler %s: address %u %u %u, border %u\n", samplers[i].name, k.addr_s, k.addr_t, k.addr_r,
                 k.border);
         return 1;
      }
   }
   puts("PASS border colours of samplers written in a shader");
   return 0;
}
