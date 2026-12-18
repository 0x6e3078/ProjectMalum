/* test_air2nir_ptr.c - air2nir cases for pointers kept in thread memory, pointers converted to
 * integers and back, and large libraries.
 *
 * Usage: test_air2nir_ptr AIRDIR
 *   AIRDIR holds ptr_array.bc (tests/graphics/air-unit/ptr_array.ll), ptr_int.bc
 *   (tests/graphics/air-unit/ptr_int.ll), buffer_addrspace.bc
 *   (tests/graphics/air-unit/buffer_addrspace.ll) and many_kernels.bc (70 empty kernels, written
 *   by tests/air.sh), assembled by bash tests/air.sh.
 *
 * ptr_array_*: buffer pointers stored in thread-private arrays and loaded back at a run-time
 * index, as ggml's mul_mv kernels do with 'ax[NR0]'; with null pointers; and device and
 * threadgroup pointers in two separate arrays. Each must translate and QPU-compile.
 * ptr_array_mixed (both kinds in one array) must fail with a reason.
 * ptr_int_*: ptrtoint of a threadgroup pointer that may be null, and a threadgroup pointer
 * rounded up with integer arithmetic and converted back (ggml's mxfp4 mul_mv does this). Both
 * must translate and QPU-compile. ptrtoint of a device pointer, and inttoptr of an integer that
 * comes from no pointer, must fail with a reason.
 * bas_*: air.buffer arguments whose metadata has no air.address_space (the iOS Simulator's
 * metallib 2.4 runtime libraries): a constant buffer in a vertex function, constant and device
 * buffers in a fragment function and a compute kernel, and a threadgroup buffer. The address space
 * comes from the pointer type; each must translate and QPU-compile. A non-pointer air.buffer
 * argument with no address space must fail with a reason.
 * many_kernels: the 70th kernel of one module must be found (the stage list used to be read
 * into a 64-entry array). */
#define main test_air2nir_main
#include "test_air2nir.c"
#undef main

/* function 'name' must translate to 'want_stage' with buffers 'want_buffers' (and threadgroup
 * buffers 'want_tg', unless ~0u) and QPU-compile */
static void
check_function(struct mf_device *dev, const char *dir, const char *file, const char *name,
               int want_stage, uint32_t want_buffers, uint32_t want_tg)
{
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s.bc", dir, file);
   size_t size;
   void *bc = read_file(path, &size);
   if (!bc) {
      CHECK(0, "cannot read %s", path);
      return;
   }
   struct mf_air_varyings v = { 0 };
   struct mf_air_info info;
   char err[256] = "";
   nir_shader *s = mf_air_to_nir(dev, bc, size, name, NULL, &v, &info, err, sizeof(err));
   free(bc);
   if (!s) {
      CHECK(0, "%s: %s", name, err);
      printf("FAIL %s: %s\n", name, err);
      return;
   }
   CHECK(info.stage == want_stage, "%s: stage %d, want %d", name, info.stage, want_stage);
   CHECK(info.buffer_mask == want_buffers, "%s: buffers 0x%x, want 0x%x", name, info.buffer_mask, want_buffers);
   CHECK(want_tg == ~0u || info.tg_buffer_mask == want_tg, "%s: threadgroup buffers 0x%x, want 0x%x", name,
         info.tg_buffer_mask, want_tg);
   struct mf_render_pipeline p;
   struct mf_compute_pipeline cp;
   const bool q = compile_check(dev, s, &info, &p, &cp);
   CHECK(q, "%s: QPU compile failed", name);
   printf("%s %s: buffers 0x%x\n", q ? "OK  " : "FAIL", name, info.buffer_mask);
   if (q && info.stage != MESA_SHADER_COMPUTE)
      mf_pipeline_destroy(dev, &p);
}

static void
check_kernel(struct mf_device *dev, const char *dir, const char *file, const char *name, uint32_t want_buffers)
{
   check_function(dev, dir, file, name, MESA_SHADER_COMPUTE, want_buffers, ~0u);
}

/* kernel 'name' must fail to translate with a reason containing 'want' */
static void
check_rejected(struct mf_device *dev, const char *dir, const char *file, const char *name, const char *want)
{
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s.bc", dir, file);
   size_t size;
   void *bc = read_file(path, &size);
   struct mf_air_varyings v = { 0 };
   struct mf_air_info info;
   char err[256] = "";
   nir_shader *s = bc ? mf_air_to_nir(dev, bc, size, name, NULL, &v, &info, err, sizeof(err)) : NULL;
   const bool ok = bc && !s && strstr(err, want);
   CHECK(ok, "%s must fail with '%s' (got '%s')", name, want, err);
   printf("%s %s rejected: %s\n", ok ? "OK  " : "FAIL", name, err);
   if (s)
      ralloc_free(s);
   free(bc);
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
   check_kernel(&dev, argv[1], "ptr_array", "ptr_array_device", 0x7);
   check_kernel(&dev, argv[1], "ptr_array", "ptr_array_null", 0x7);
   check_kernel(&dev, argv[1], "ptr_array", "ptr_array_two_kinds", 0x7);

   char path[1024];
   snprintf(path, sizeof(path), "%s/ptr_array.bc", argv[1]);
   size_t size;
   void *bc = read_file(path, &size);
   struct mf_air_varyings v = { 0 };
   struct mf_air_info info;
   char err[256] = "";
   nir_shader *s = bc ? mf_air_to_nir(&dev, bc, size, "ptr_array_mixed", NULL, &v, &info, err, sizeof(err)) : NULL;
   CHECK(bc && !s && strstr(err, "one thread memory array"),
         "ptr_array_mixed must fail on device and threadgroup pointers in one array (got '%s')", err);
   printf("%s ptr_array_mixed rejected: %s\n", !s && strstr(err, "one thread memory array") ? "OK  " : "FAIL", err);
   if (s)
      ralloc_free(s);
   free(bc);

   check_kernel(&dev, argv[1], "ptr_int", "ptr_int_tg_null", 0x7);
   check_rejected(&dev, argv[1], "ptr_int", "ptr_int_device", "no buffer addresses");
   check_kernel(&dev, argv[1], "ptr_int", "ptr_int_tg_align", 0x7);
   check_rejected(&dev, argv[1], "ptr_int", "ptr_int_unrelated", "not a buffer or threadgroup address");

   check_function(&dev, argv[1], "buffer_addrspace", "bas_vertex", MESA_SHADER_VERTEX, 0x2, ~0u);
   check_function(&dev, argv[1], "buffer_addrspace", "bas_fragment", MESA_SHADER_FRAGMENT, 0x3, ~0u);
   check_kernel(&dev, argv[1], "buffer_addrspace", "bas_kernel", 0x3);
   check_function(&dev, argv[1], "buffer_addrspace", "bas_threadgroup", MESA_SHADER_COMPUTE, 0x1, 0x1);
   check_rejected(&dev, argv[1], "buffer_addrspace", "bas_not_pointer", "unsupported buffer address space -1");

   check_kernel(&dev, argv[1], "many_kernels", "k69", 0);
   printf(failures ? "FAILED: %d failure(s)\n" : "PASSED\n", failures);
   return failures ? 1 : 0;
}
