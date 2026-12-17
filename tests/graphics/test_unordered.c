/* Optimize while the input is unknown, then evaluate the resulting code.
 * Folding a constant input before optimization hides this regression. */
#include "air2nir.c"
#include "nir_options.h"
#include "broadcom/compiler/v3d_compiler.h"
#include <math.h>

static bool check_predicate(LLVMRealPredicate predicate, unsigned bits, float value)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE,
      &malum_v3d71_options, "unordered comparison");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *x = nir_load_ssbo(&b, 1, 32, zero, zero, .align_mul = 4);
   nir_def *a = bits == 16 ? nir_f2f16(&b, x) : x;
   nir_def *v = nir_fabs(&b, nir_fadd(&b, a, a));
   nir_def *inf = nir_imm_floatN_t(&b, INFINITY, bits);
   nir_def *r = fcmp(&b, predicate, v, inf);
   nir_store_ssbo(&b, nir_b2i32(&b, r), nir_imm_int(&b, 1), zero, .align_mul = 4);
   v3d_optimize_nir(NULL, b.shader);
   nir_foreach_block(block, nir_shader_get_entrypoint(b.shader)) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic) continue;
         nir_intrinsic_instr *op = nir_instr_as_intrinsic(instr);
         if (op->intrinsic == nir_intrinsic_load_ssbo) {
            b.cursor = nir_before_instr(instr);
            nir_def_rewrite_uses(&op->def, nir_imm_float(&b, value));
         }
      }
   }
   NIR_PASS(_, b.shader, nir_opt_constant_folding);
   bool expected = predicate == LLVMRealUEQ ? !isfinite(value) :
                   predicate == LLVMRealONE ? isfinite(value) :
                   predicate == LLVMRealUNO ? isnan(value) : !isnan(value);
   bool ok = false;
   nir_foreach_block(block, nir_shader_get_entrypoint(b.shader)) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic) continue;
         nir_intrinsic_instr *op = nir_instr_as_intrinsic(instr);
         if (op->intrinsic == nir_intrinsic_store_ssbo)
            ok = nir_src_is_const(op->src[0]) && nir_src_as_uint(op->src[0]) == expected;
      }
   }
   if (!ok) {
      fprintf(stderr, "predicate %d, f%u, input %g, expected %d\n", predicate, bits, value, expected);
      nir_print_shader(b.shader, stderr);
   }
   ralloc_free(b.shader);
   return ok;
}

int main(void)
{
   glsl_type_singleton_init_or_ref();
   const float values[] = { NAN, -NAN, INFINITY, -INFINITY, 0, -0.0f, 1, -3 };
   for (unsigned bits = 16; bits <= 32; bits *= 2) {
      for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
         if (!check_predicate(LLVMRealUEQ, bits, values[i]) ||
             !check_predicate(LLVMRealONE, bits, values[i]) ||
             !check_predicate(LLVMRealUNO, bits, values[i]) ||
             !check_predicate(LLVMRealORD, bits, values[i])) return 1;
      }
   }
   glsl_type_singleton_decref();
   puts("PASS ordered and unordered comparisons after V3D optimization");
   return 0;
}
