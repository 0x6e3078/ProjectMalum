/* How many values a vertex function may hand to a fragment function, and which layer numbers are layers. Nothing here
 * is drawn: pipelines over the limit have to be refused before they are compiled. */
#include "mfcs.c"
#include "mfv3d_offline.h"
#include "mfv3d_layer.h"
#include "nir_options.h"
#include "broadcom/compiler/v3d_compiler.h"

static struct mf_offline gpu;

static bool check_layer(uint32_t number, uint32_t want)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &malum_v3d71_options, "layer number");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_store_ssbo(&b, mf_layer_number(&b, nir_imm_int(&b, (int)number)), zero, zero, .align_mul = 4);
   NIR_PASS(_, b.shader, nir_opt_constant_folding);
   bool ok = false;
   nir_foreach_block(block, nir_shader_get_entrypoint(b.shader))
      nir_foreach_instr(instr, block)
         if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr *op = nir_instr_as_intrinsic(instr);
            if (op->intrinsic == nir_intrinsic_store_ssbo)
               ok = nir_src_is_const(op->src[0]) && nir_src_as_uint(op->src[0]) == want;
         }
   ralloc_free(b.shader);
   if (!ok) fprintf(stderr, "layer 0x%x does not become 0x%x\n", number, want);
   return ok;
}

int main(void)
{
   static uint8_t bytes[65536];
   FILE *file = fopen("values_between.bc", "rb");
   if (!file) return 1;
   const size_t n = fread(bytes, 1, sizeof(bytes), file);
   fclose(file);
   mf_offline_init(&gpu);
   if (!n || n == sizeof(bytes) || !mfcs_init_backend(&mf_offline_ops, &gpu)) return 1;
   /* what the fragment and the geometry shader take in; 0: refused, or no geometry shader */
   static const struct { const char *vertex, *fragment; unsigned inputs, geometry; } cases[] = {
      { "v64", "f64", 64, 0 },
      { "v65", "f65", 0, 0 },
      { "v68", "f68", 0, 0 },
      { "v68", "f64", 64, 0 },
      { "v64_clip", "f64", 0, 0 },
      { "v60_clip", "f60", 64, 0 },
      { "v56_layer", "f56", 56, 61 },
      { "v60_layer", "f60", 0, 0 },
      { "v60_layer", "f56", 56, 61 },
      { "v59_layer", "f59_layer", 60, 64 },
      { "v60_layer", "f60_layer", 0, 0 } };
   for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
      char err[256] = "";
      struct mfrp_pipeline_desc d = {
         .vs_bitcode = bytes, .vs_size = n, .vs_name = cases[c].vertex,
         .fs_bitcode = bytes, .fs_size = n, .fs_name = cases[c].fragment,
         .color[0] = { .pixel_format = 81, .write_mask = 15 },
         .rasterization_enabled = 1, .sample_count = 1, .has_vertex_desc = 1,
         .layout[0] = { .stride = 16, .step_function = 1, .step_rate = 1 }, .attr[0] = { .format = 31 } };
      struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
      if (!p != !cases[c].inputs || (!p && !strstr(err, "the GPU has room for 64"))) {
         fprintf(stderr, "%s and %s: %s %s\n", cases[c].vertex, cases[c].fragment, p ? "taken" : "refused:", err);
         return 1;
      }
      if (!p) continue;
      struct rp_key key = { .layer_prim = p->vs.info.writes_layer ? 1 + MF_GS_PRIM_TRIANGLES : 0 };
      struct rp_variant *v = rp_get_variant(p, &key, err, sizeof(err));
      const struct v3d_fs_prog_data *fs = v ? (const void *)v->rp.fs.prog_data : NULL;
      const struct v3d_gs_prog_data *gs = v && v->rp.has_gs ? (const void *)v->rp.gs.prog_data : NULL;
      if (!fs || fs->num_inputs != cases[c].inputs || (gs ? gs->num_inputs : 0) != cases[c].geometry) {
         fprintf(stderr, "%s and %s: %u values, want %u, geometry shader %u, want %u %s\n", cases[c].vertex,
                 cases[c].fragment, fs ? fs->num_inputs : 0, cases[c].inputs, gs ? gs->num_inputs : 0,
                 cases[c].geometry, err);
         return 1;
      }
      mfrp_pipeline_destroy(p);
   }
   puts("PASS up to 64 values between the stages, clip distances and layers counted, more refused");
   static const uint32_t layers[][2] = { { 0, 0 }, { 1, 1 }, { 2047, 2047 }, { 0x7fffffff, 0x7fffffff },
                                         { 0x80000000, 0 }, { 0x80000002, 0 }, { 0xffffffff, 0 } };
   for (unsigned i = 0; i < sizeof(layers) / sizeof(layers[0]); i++)
      if (!check_layer(layers[i][0], layers[i][1])) return 1;
   puts("PASS layer numbers from 0 to 2^32 - 1");
   return 0;
}
