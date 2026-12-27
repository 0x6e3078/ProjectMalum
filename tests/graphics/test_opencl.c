/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
/* OpenCL kernels through the translator: the global offset, the number of dimensions and an image's channel order come
 * from the buffers that Apple's OpenCL binds, and the kernel's own arguments follow them (opencl.ll). Also the level a
 * sample would read. */
#include "air2nir.h"

#include <stdio.h>
#include <stdlib.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"

#define CHECK(cond)                                                \
   do {                                                            \
      if (!(cond)) {                                               \
         fprintf(stderr, "FAIL %s: %s %s\n", name, #cond, err);    \
         exit(1);                                                  \
      }                                                            \
   } while (0)

int
main(void)
{
   static char bc[65536];
   char err[256] = "";
   const char *name = "opencl.bc";
   FILE *f = fopen(name, "rb");
   CHECK(f);
   const size_t size = fread(bc, 1, sizeof(bc), f);
   fclose(f);
   CHECK(size && size < sizeof(bc));
   glsl_type_singleton_init_or_ref();

   struct mf_air_varyings v = { 0 };
   struct mf_air_info info;
   name = "__entry_words";
   nir_shader *s = mf_air_to_nir_linked(NULL, bc, size, name, NULL, NULL, 0, true, &v, &info, err, sizeof(err));
   CHECK(s);
   bool more = true;
   while (more) {
      more = nir_opt_constant_folding(s);
      more |= nir_opt_algebraic(s);
      more |= nir_opt_copy_prop(s);
   }
   static const struct { unsigned buffer, offset; } want[] = {
      { MF_AIR_CL_RANGE, 4 }, { MF_AIR_CL_RANGE, 12 }, { MF_AIR_CL_IMAGES, 4 }, { MF_AIR_CL_ARGUMENTS + 1, 0 },
   };
   unsigned stores = 0;
   nir_foreach_function_impl(impl, s)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_store_ssbo)
               continue;
            CHECK(nir_src_as_uint(in->src[1]) == MF_AIR_CL_ARGUMENTS);
            const unsigned word = nir_src_as_uint(in->src[2]) / 4;
            CHECK(word < ARRAY_SIZE(want));
            const nir_scalar from = nir_scalar_resolved(in->src[0].ssa, 0);
            CHECK(nir_def_instr(from.def)->type == nir_instr_type_intrinsic);
            nir_intrinsic_instr *load = nir_instr_as_intrinsic(nir_def_instr(from.def));
            CHECK(load->intrinsic == nir_intrinsic_load_ubo || load->intrinsic == nir_intrinsic_load_ssbo);
            CHECK(nir_src_as_uint(load->src[0]) == want[word].buffer);
            CHECK(nir_src_as_uint(load->src[1]) + 4 * from.comp == want[word].offset);
            stores++;
         }
   CHECK(stores == ARRAY_SIZE(want));
   ralloc_free(s);

   name = "lod";
   s = mf_air_to_nir(NULL, bc, size, name, NULL, &v, &info, err, sizeof(err));
   CHECK(s);
   unsigned queries = 0;
   nir_foreach_function_impl(impl, s)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block)
            queries += instr->type == nir_instr_type_tex && nir_instr_as_tex(instr)->op == nir_texop_lod;
   CHECK(queries == 1);
   ralloc_free(s);
   glsl_type_singleton_decref();
   puts("PASS OpenCL kernels read the buffers of Apple's OpenCL, and a shader can ask for its level");
   return 0;
}
