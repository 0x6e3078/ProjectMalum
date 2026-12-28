/* test_air2nir.c - AIR -> NIR -> V3D QPU prototype test.
 *
 * Usage: test_air2nir AIRDIR [outdir]
 *   AIRDIR holds NAME.bc files extracted with
 *     python3 drivers/v3d71/metal/tools/metallib.py extract-all <metallib> AIRDIR
 *
 *  1. coverage survey: translate every function in AIRDIR, report which
 *     ones translate and why the others don't
 *  2. WindowServer's SimpleVertex + SimpleTextureFragment: AIR -> NIR ->
 *     QPU, then a textured-quad job using them (mvp matrix in [[buffer(1)]],
 *     texture/sampler slot 0), validated like test_v3d71_cl. */
#include "air2nir.h"
#include "compiler/nir/nir_serialize.h"
#include "util/blob.h"
#include "mfv3d.h"
#include "mfv3d_offline.h"

#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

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

static void *
read_file(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   *size = (size_t)ftell(f);
   fseek(f, 0, SEEK_SET);
   void *p = malloc(*size);
   if (fread(p, 1, *size, f) != *size) {
      free(p);
      p = NULL;
   }
   fclose(f);
   return p;
}

static nir_shader *
translate_fc(struct mf_device *dev, const char *dir, const char *name,
             const struct mf_air_constants *fc, struct mf_air_varyings *v,
             struct mf_air_info *info, char *err, size_t errlen)
{
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s.bc", dir, name);
   size_t size;
   void *bc = read_file(path, &size);
   if (!bc) {
      snprintf(err, errlen, "cannot read %s", path);
      return NULL;
   }
   nir_shader *s = mf_air_to_nir(dev, bc, size, name, fc, v, info, err, errlen);
   free(bc);
   return s;
}

static nir_shader *
translate(struct mf_device *dev, const char *dir, const char *name, struct mf_air_varyings *v,
          struct mf_air_info *info, char *err, size_t errlen)
{
   return translate_fc(dev, dir, name, NULL, v, info, err, errlen);
}

/* Compile one translated stage to QPU code, paired with a trivial other stage
 * (position-only VS / constant-colour FS). Consumes 's'. */
static FILE *g_compile_log;

static bool
compile_check(struct mf_device *dev, nir_shader *s, const struct mf_air_info *info,
              struct mf_render_pipeline *out, struct mf_compute_pipeline *out_cs)
{
   if (info->stage == MESA_SHADER_COMPUTE) {
      memset(out, 0, sizeof(*out));
      return mf_compute_compile(dev, s, 0, out_cs, g_compile_log);
   }
   memset(out_cs, 0, sizeof(*out_cs));
   nir_shader *vs, *fs;
   uint8_t comps[16] = { 0 };
   uint32_t nattr = 0;
   if (info->stage == MESA_SHADER_VERTEX) {
      vs = s;
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "trivial_fs");
      nir_variable *o = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "color");
      o->data.location = FRAG_RESULT_DATA0;
      nir_store_var(&b, o, nir_imm_vec4(&b, 1, 0, 1, 1), 0xf);
      fs = b.shader;
      for (uint32_t a = 0; a < 16; a++)
         if (info->vertex_input_mask & (1u << a)) {
            comps[a] = info->vertex_input_components[a];
            nattr = a + 1;
         }
      for (uint32_t a = 0; a < nattr; a++)
         if (!comps[a])
            comps[a] = 4;
   } else {
      fs = s;
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, mf_nir_options(dev), "trivial_vs");
      nir_variable *o = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "position");
      o->data.location = VARYING_SLOT_POS;
      nir_store_var(&b, o, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
      vs = b.shader;
   }
   return mf_pipeline_compile(dev, vs, fs, nattr, comps, false, false, out, g_compile_log);
}

static int
cmp_str(const void *a, const void *b)
{
   return strcmp(*(char *const *)a, *(char *const *)b);
}

static void
survey(struct mf_device *dev, const char *dir, FILE *out)
{
   DIR *d = opendir(dir);
   if (!d) {
      perror(dir);
      failures++;
      return;
   }
   char *names[512];
   unsigned n = 0;
   struct dirent *e;
   while ((e = readdir(d)) && n < 512) {
      size_t l = strlen(e->d_name);
      if (l > 3 && !strcmp(e->d_name + l - 3, ".bc"))
         names[n++] = strndup(e->d_name, l - 3);
   }
   closedir(d);
   qsort(names, n, sizeof(names[0]), cmp_str);
   unsigned ok = 0, ok1 = 0, qok = 0, qok1 = 0;
   /* every function constant = 1 (bools true): the "all features on"
    * specialisation, which exercises the most code */
   static struct mf_air_constants ones;
   for (unsigned k = 0; k < MF_AIR_MAX_FUNCTION_CONSTANTS; k++) {
      const uint8_t one = 1;
      mf_air_constant_set(&ones, k, &one, 1);
   }
   for (unsigned i = 0; i < n; i++) {
      struct mf_air_varyings v = { 0 };
      struct mf_air_info info;
      char err[256];
      nir_shader *s = translate(dev, dir, names[i], &v, &info, err, sizeof(err));
      struct mf_air_varyings v1 = { 0 };
      struct mf_air_info info1;
      char err1[256];
      nir_shader *s1 = translate_fc(dev, dir, names[i], &ones, &v1, &info1, err1, sizeof(err1));
      struct mf_render_pipeline p1;
      struct mf_compute_pipeline cp1;
      bool q1 = false;
      if (s1) {
         ok1++;
         fprintf(g_compile_log, "== %s (all constants = 1) ==\n", names[i]);
         q1 = compile_check(dev, s1, &info1, &p1, &cp1);
         qok1 += q1;
      }
      if (s && (info.function_constants[0] | info.function_constants[1]))
         fprintf(out, "      %-40s function constants 0x%llx%016llx; all-ones variant: %s%s\n", names[i],
                 (unsigned long long)info.function_constants[1],
                 (unsigned long long)info.function_constants[0], s1 ? "OK" : err1,
                 s1 ? (q1 ? ", compiles to QPU" : ", QPU COMPILE FAILED (air_compile.txt)") : "");
      if (q1) {
         if (info1.stage == MESA_SHADER_COMPUTE)
            mf_compute_destroy(dev, &cp1);
         else
            mf_pipeline_destroy(dev, &p1);
      }
      if (s) {
         ok++;
         const struct mf_air_info si = info;
         fprintf(g_compile_log, "== %s ==\n", names[i]);
         struct mf_render_pipeline p;
         struct mf_compute_pipeline cp;
         const bool q = compile_check(dev, s, &si, &p, &cp);
         qok += q;
         char qpu[96] = "QPU COMPILE FAILED (see air_compile.txt)";
         if (q) {
            if (si.stage == MESA_SHADER_COMPUTE) {
               snprintf(qpu, sizeof(qpu), "%u QPU instructions (compute)", cp.cs.qpu_count);
               mf_compute_destroy(dev, &cp);
            } else {
               const struct mf_shader *sh = si.stage == MESA_SHADER_VERTEX ? &p.vs : &p.fs;
               snprintf(qpu, sizeof(qpu), "%u QPU instructions%s", sh->qpu_count,
                        si.stage == MESA_SHADER_VERTEX ? " (render VS)" : "");
               mf_pipeline_destroy(dev, &p);
            }
         }
         const char *sname = si.stage == MESA_SHADER_VERTEX ? "vertex"
                           : si.stage == MESA_SHADER_COMPUTE ? "kernel" : "fragment";
         fprintf(out, "OK    %-40s %s, %u LLVM instructions, %u blocks, %u phis%s -> %s\n", names[i],
                 sname, si.instructions, si.blocks,
                 si.phis, si.fb_fetch_mask ? ", framebuffer fetch" : "", qpu);
      } else {
         fprintf(out, "TODO  %-40s %s\n", names[i], err);
         fprintf(out, "      %-40s all-ones variant: %s%s\n", names[i], s1 ? "OK" : err1,
                 s1 ? (q1 ? ", compiles to QPU" : ", QPU COMPILE FAILED (air_compile.txt)") : "");
      }
      free(names[i]);
   }
   fprintf(out, "%u of %u functions translate (function constants unset), %u compile to QPU; "
           "all constants = 1: %u translate, %u compile\n", ok, n, qok, ok1, qok1);
   printf("AIR survey (%s): %u of %u functions translate to NIR and %u compile to QPU code; "
          "with all function constants = 1: %u / %u (details in air_survey.txt)\n",
          dir, ok, n, qok, ok1, qok1);
}

int
main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: %s AIRDIR [outdir]\n", argv[0]);
      return 2;
   }
   const char *dir = argv[1];
   const char *outdir = argc > 2 ? argv[2] : "out/test";
   mkdir(outdir, 0755);
   char path[1024];

   struct mf_offline backend;
   mf_offline_init(&backend);
   struct mf_device dev;
   if (!mf_device_init(&dev, &mf_offline_ops, &backend))
      return 1;

   snprintf(path, sizeof(path), "%s/air_survey.txt", outdir);
   FILE *sf = fopen(path, "w");
   snprintf(path, sizeof(path), "%s/air_compile.txt", outdir);
   g_compile_log = fopen(path, "w");
   survey(&dev, dir, sf);
   fclose(g_compile_log);
   fclose(sf);

   /* ---- SimpleVertex + SimpleTextureFragment ---- */
   struct mf_air_varyings vary = { 0 };
   struct mf_air_info vi, fi;
   char err[256];
   nir_shader *vs = translate(&dev, dir, "SimpleVertex", &vary, &vi, err, sizeof(err));
   CHECK(vs, "SimpleVertex: %s", err);
   nir_shader *fs = translate(&dev, dir, "SimpleTextureFragment", &vary, &fi, err, sizeof(err));
   CHECK(fs, "SimpleTextureFragment: %s", err);
   if (!vs || !fs)
      return 1;
   CHECK(vi.vertex_input_mask == 0x3 && vi.vertex_input_components[0] == 2 &&
         vi.vertex_input_components[1] == 2, "SimpleVertex inputs");
   CHECK(vi.buffer_mask == (1u << 1) && vi.buffer_size[1] == 64, "SimpleVertex mvp buffer(1)");
   CHECK(fi.texture_mask == 1 && fi.sampler_mask == 1 && fi.render_target_mask == 1,
         "SimpleTextureFragment bindings");
   CHECK(vary.count == 1, "one varying shared by name");

   snprintf(path, sizeof(path), "%s/air_simple_pipeline.txt", outdir);
   FILE *log = fopen(path, "w");
   fprintf(log, "== NIR from AIR: SimpleVertex ==\n");
   nir_print_shader(vs, log);
   fprintf(log, "\n== NIR from AIR: SimpleTextureFragment ==\n");
   nir_print_shader(fs, log);

   /* Serialized NIR of the translated pair, for running it on the Pi
    * (malum-gpu-test --air): the Pi has no LLVM, so AIR -> NIR happens here.
    * Format: "MFAP" u32 version=1, u8 comps[2], u16 pad, u32 vs_size,
    * u32 fs_size, vs blob, fs blob (nir_serialize, strip=false). */
   {
      struct blob bv, bf;
      blob_init(&bv);
      blob_init(&bf);
      nir_serialize(&bv, vs, false);
      nir_serialize(&bf, fs, false);
      snprintf(path, sizeof(path), "%s/air_pipeline.bin", outdir);
      FILE *af = fopen(path, "wb");
      CHECK(af && !bv.out_of_memory && !bf.out_of_memory, "write %s", path);
      if (af) {
         const uint32_t ver = 1, vsz = (uint32_t)bv.size, fsz = (uint32_t)bf.size;
         const uint8_t hc[4] = { vi.vertex_input_components[0], vi.vertex_input_components[1], 0, 0 };
         fwrite("MFAP", 1, 4, af);
         fwrite(&ver, 4, 1, af);
         fwrite(hc, 1, 4, af);
         fwrite(&vsz, 4, 1, af);
         fwrite(&fsz, 4, 1, af);
         fwrite(bv.data, 1, bv.size, af);
         fwrite(bf.data, 1, bf.size, af);
         fclose(af);
         printf("air_pipeline.bin: SimpleVertex %u + SimpleTextureFragment %u bytes of serialized NIR\n",
                vsz, fsz);
      }
      blob_finish(&bv);
      blob_finish(&bf);
   }

   struct mf_render_pipeline pipe;
   const uint8_t comps[2] = { vi.vertex_input_components[0], vi.vertex_input_components[1] };
   bool ok = mf_pipeline_compile(&dev, vs, fs, 2, comps, false, false, &pipe, log);
   CHECK(ok, "pipeline compile from AIR");
   if (!ok)
      return 1;
   fprintf(log, "\n== coordinate shader ==\n");
   mf_shader_disasm(&dev, &pipe.cs, log);
   fprintf(log, "\n== vertex shader ==\n");
   mf_shader_disasm(&dev, &pipe.vs, log);
   fprintf(log, "\n== fragment shader ==\n");
   mf_shader_disasm(&dev, &pipe.fs, log);
   fclose(log);
   printf("SimpleVertex+SimpleTextureFragment: cs %u, vs %u, fs %u QPU instructions\n",
          pipe.cs.qpu_count, pipe.vs.qpu_count, pipe.fs.qpu_count);

   /* resources */
   const uint32_t W = 1920, H = 1080, TW = 64, TH = 64;
   struct mf_bo *fb_bo = mf_bo_create(&dev, W * H * 4, "framebuffer");
   struct mf_surface fb;
   mf_surface_init_raster(&fb, fb_bo, 0, W, H, W * 4, MF_FORMAT_BGRA8_UNORM);
   struct mf_bo *tex_bo = mf_bo_create(&dev, mf_surface_uif_size(TW, TH), "texture");
   struct mf_surface tex;
   mf_surface_init_uif(&tex, tex_bo, 0, TW, TH, MF_FORMAT_BGRA8_UNORM);
   struct mf_bo *ubo = mf_bo_create(&dev, 4096, "mvp");
   const float mvp[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
   memcpy(ubo->map, mvp, sizeof(mvp));
   const float verts[6][4] = {
      { -1.0f,  1.0f, 0.0f, 0.0f }, {  1.0f,  1.0f, 1.0f, 0.0f }, { -1.0f, -1.0f, 0.0f, 1.0f },
      {  1.0f,  1.0f, 1.0f, 0.0f }, {  1.0f, -1.0f, 1.0f, 1.0f }, { -1.0f, -1.0f, 0.0f, 1.0f },
   };
   struct mf_bo *vb = mf_bo_create(&dev, sizeof(verts), "vertices");
   memcpy(vb->map, verts, sizeof(verts));

   struct mf_job job;
   const float clear[4] = { 0, 0, 0, 1 };
   CHECK(mf_job_begin(&dev, &job, &fb, MF_LOAD_CLEAR, clear), "begin");
   struct mf_draw d;
   memset(&d, 0, sizeof(d));
   d.pipeline = &pipe;
   d.vb.bo = vb;
   d.vb.stride = 16;
   d.attr_offsets[1] = 8;
   d.vertex_count = 6;
   d.ubo_bo[1] = ubo;          /* [[buffer(1)]] mvp_matrix */
   d.num_textures = 1;
   d.textures[0].surface = &tex;
   d.textures[0].linear_filter = true;
   d.textures[0].clamp_to_edge = true;
   d.vp_w = (float)W;
   d.vp_h = (float)H;
   CHECK(mf_job_draw(&job, &d), "draw");
   struct mf_submit_cl s;
   CHECK(mf_job_end(&job, &s), "end");
   struct mf_cl_stats st;
   snprintf(path, sizeof(path), "%s/air_validate.txt", outdir);
   FILE *vl = fopen(path, "w");
   uint32_t e = mf_validate_submit(&dev, &s, job.bos, job.bo_count, &st, vl);
   fclose(vl);
   printf("AIR quad job validate: %u error(s); BCL %u packets, RCL %u, tile list %u, %u draw(s)\n",
          e, st.bcl_packets, st.rcl_packets, st.gtl_packets, st.draws);
   CHECK(e == 0 && st.draws == 1, "AIR quad job validation (see air_validate.txt)");
   bool has_ubo = false;
   for (uint32_t i = 0; i < job.bo_count; i++)
      has_ubo |= job.bos[i] == ubo;
   CHECK(has_ubo, "the mvp constant buffer must be referenced by the job");
   snprintf(path, sizeof(path), "%s/air_quad.clif", outdir);
   FILE *cf = fopen(path, "w");
   mf_clif_dump(&dev, &s, job.bos, job.bo_count, cf, true);
   fclose(cf);

   mf_job_destroy(&job);
   mf_pipeline_destroy(&dev, &pipe);
   mf_device_finish(&dev);
   printf("%s: %d failure(s); outputs in %s/\n", failures ? "FAILED" : "PASSED", failures, outdir);
   return failures ? 1 : 0;
}
