/* test_air2nir_fc.c - air2nir cases that depend on function-constant values.
 *
 * Usage: test_air2nir_fc AIRDIR
 *   AIRDIR holds NAME.bc assembled from tests/graphics/air-unit/NAME.ll (bash tests/air.sh).
 *
 * fc_null_fragment: a [[function_constant]] device buffer that is absent but still
 * referenced under a run-time condition (RenderBox's 'tables'), pointers that may be
 * null (select / phi with null) and a [[color(expr)]] output whose index is a
 * function-constant expression. Translated and QPU-compiled with the constant unset
 * (buffer absent, colour 0) and set (buffer bound, colour 1). */
#define main test_air2nir_main
#include "test_air2nir.c"
#undef main

static void
check_case(struct mf_device *dev, const char *dir, const char *name, const struct mf_air_constants *fc,
           const char *what, uint32_t want_rt_mask, uint32_t want_buffers)
{
   struct mf_air_varyings v = { 0 };
   struct mf_air_info info;
   char err[256];
   nir_shader *s = translate_fc(dev, dir, name, fc, &v, &info, err, sizeof(err));
   if (!s) {
      CHECK(0, "%s (%s): %s", name, what, err);
      return;
   }
   CHECK(info.render_target_mask == want_rt_mask, "%s (%s): render targets 0x%x, want 0x%x", name, what,
         info.render_target_mask, want_rt_mask);
   CHECK(info.buffer_mask == want_buffers, "%s (%s): buffers 0x%x, want 0x%x", name, what, info.buffer_mask,
         want_buffers);
   struct mf_render_pipeline p;
   struct mf_compute_pipeline cp;
   const bool q = compile_check(dev, s, &info, &p, &cp);
   CHECK(q, "%s (%s): QPU compile failed", name, what);
   printf("%s %s (%s): render targets 0x%x, buffers 0x%x, %u QPU instructions\n", q ? "OK  " : "FAIL", name, what,
          info.render_target_mask, info.buffer_mask, q ? p.fs.qpu_count : 0);
   if (q)
      mf_pipeline_destroy(dev, &p);
}

int
main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: %s AIRDIR\n", argv[0]);
      return 2;
   }
   struct mf_offline backend;
   mf_offline_init(&backend);
   struct mf_device dev;
   if (!mf_device_init(&dev, &mf_offline_ops, &backend))
      return 1;
   g_compile_log = fopen("/dev/null", "w");
   struct mf_air_varyings v = {0};
   struct mf_air_info info;
   char err[128];
   CHECK(!mf_air_to_nir(&dev, "BC", 2, "truncated", NULL, &v, &info, err, sizeof(err)) &&
         strstr(err, "bitcode does not parse"), "truncated AIR must report a parse failure");
   CHECK(!mf_air_to_nir(&dev, NULL, 0, "empty", NULL, &v, &info, err, sizeof(err)) &&
         strstr(err, "bitcode does not parse"), "empty AIR must report a parse failure");
   static struct mf_air_constants on;
   const uint8_t one = 1;
   mf_air_constant_set(&on, 0, &one, 1);
   check_case(&dev, argv[1], "fc_null_fragment", NULL, "has_tables unset", 0x1, 0x5);
   check_case(&dev, argv[1], "fc_null_fragment", &on, "has_tables = true", 0x2, 0x7);
   printf(failures ? "FAILED: %d failure(s)\n" : "PASSED\n", failures);
   return failures ? 1 : 0;
}
