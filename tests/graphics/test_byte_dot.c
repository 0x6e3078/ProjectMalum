// Check selection independently of instruction scheduling and hardware timing.
#include "compiler/glsl_types.h"
#include "nir_options.h"
#include "mfv3d.h"
#include "mfv3d_offline.h"
#include "broadcom/qpu/qpu_instr.h"
#include "pectin_packed_dot.h"

enum variation { EXACT, REPEATED, WRONG_LANE, WRONG_SOURCE, WRONG_SIGN, PARTIAL, TRUNCATED };

static nir_def *byte_at(nir_builder *b, nir_def *word, unsigned i, bool sign)
{
    if (sign) {
        if (i < 3) word = nir_ishl_imm(b, word, 24 - 8*i);
        return nir_ishr_imm(b, word, 24);
    }
    nir_def *x = i ? nir_ushr_imm(b, word, 8*i) : word;
    return i == 3 ? x : nir_iand_imm(b, x, 255);
}

static bool check(enum variation variant, bool left, bool right)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE,
        &malum_v3d71_options, "byte_dot");
    nir_def *x = nir_load_local_invocation_index(&b);
    nir_def *y = nir_load_subgroup_invocation(&b);
    nir_def *other = nir_iadd_imm(&b, x, 23);
    nir_def *sum = NULL;
    for (unsigned i = 0; i < (variant == PARTIAL ? 3u : 4u); ++i) {
        unsigned lane = variant == REPEATED && i == 3 ? 0 : i;
        nir_def *a = byte_at(&b, variant == WRONG_SOURCE && i == 1 ? other : x,
                             lane, left ^ (variant == WRONG_SIGN && i == 1));
        nir_def *c = byte_at(&b, y, variant == WRONG_LANE && i == 2 ? 3 : lane, right);
        nir_def *mul = variant == TRUNCATED ? nir_umul24(&b, a, c) :
                       i & 1 ? nir_imul(&b, c, a) : nir_imul(&b, a, c);
        sum = sum ? nir_iadd(&b, sum, mul) : mul;
    }
    nir_def *use = nir_iadd_imm(&b, sum, 1);
    bool changed = nir_shader_alu_pass(b.shader, pectin_fold_byte_dot, nir_metadata_control_flow, NULL);
    bool ok = changed == (variant == EXACT || (variant == TRUNCATED && !left && !right));
    if (ok && changed) {
        nir_scalar first = nir_scalar_chase_alu_src((nir_scalar){use, 0}, 0);
        nir_op expected = left != right ? nir_op_sudot_4x8_iadd :
                          left ? nir_op_sdot_4x8_iadd : nir_op_udot_4x8_uadd;
        ok = pectin_alu(first, expected) &&
             nir_scalar_chase_alu_src(first, 0).def == (!left && right ? y : x) &&
             nir_scalar_chase_alu_src(first, 1).def == (!left && right ? x : y);
    }
    ralloc_free(b.shader);
    if (!ok) fprintf(stderr, "byte-dot case %u signed %u %u failed\n",variant,left,right);
    return ok;
}

// Exercise the real scheduler. A mode change applies immediately, so it
// cannot share an instruction with a dot that needs the previous mode.
static bool schedule(void)
{
    struct mf_offline gpu;
    struct mf_device d;
    mf_offline_init(&gpu);
    if (!mf_device_init(&d, &mf_offline_ops, &gpu)) return false;
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE,
        &malum_v3d71_options, "signedness");
    b.shader->info.workgroup_size[0] = 16;
    b.shader->info.workgroup_size[1] = b.shader->info.workgroup_size[2] = 1;
    nir_def *i = nir_load_local_invocation_index(&b);
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *words = nir_load_ssbo(&b, 2, 32, zero, nir_ishl_imm(&b, i, 3), .align_mul = 8);
    nir_def *x = nir_channel(&b, words, 0), *y = nir_channel(&b, words, 1);
    nir_def *u = nir_udot_4x8_uadd(&b, x, y, zero);
    nir_def *s = nir_sdot_4x8_iadd(&b, x, y, zero);
    nir_def *m = nir_sudot_4x8_iadd(&b, x, y, zero);
    nir_store_ssbo(&b, nir_vec4(&b, u, s, m, i), nir_imm_int(&b, 1),
                   nir_ishl_imm(&b, i, 4), .write_mask = 15, .align_mul = 16);
    struct mf_compute_pipeline pipeline;
    if (!mf_compute_compile(&d, b.shader, 0, &pipeline, stderr)) return false;
    const struct mf_shader *shader = &pipeline.cs;
    const uint64_t *code = (const uint64_t *)((uint8_t *)shader->bo->map + shader->code_offset);
    unsigned mode = 0, modes = 0, count = 0;
    for (unsigned j = 0; j < shader->qpu_count; ++j) {
        struct v3d_qpu_instr op;
        if (!v3d_qpu_instr_unpack(d.devinfo, code[j], &op)) return false;
        if (op.type != V3D_QPU_INSTR_TYPE_ALU) continue;
        switch (op.alu.add.op) {
        case V3D_QPU_A_SETNNMODE_UU: mode = 1; break;
        case V3D_QPU_A_SETNNMODE_SS: mode = 2; break;
        case V3D_QPU_A_SETNNMODE_SU: mode = 4; break;
        default: break;
        }
        if (op.alu.mul.op == V3D_QPU_M_V8DOT) {
            modes |= mode;
            count++;
        }
    }
    mf_compute_destroy(&d, &pipeline);
    mf_device_finish(&d);
    return count == 3 && modes == 7;
}

int main(void)
{
    glsl_type_singleton_init_or_ref();
    for (int v = EXACT; v <= TRUNCATED; ++v)
        for (unsigned signs = 0; signs < 4; ++signs)
            if (!check(v, signs & 1, signs & 2)) return 1;
    glsl_type_singleton_decref();
    if (!schedule()) return 1;
    puts("PASS 28 packed dot cases and all three scheduled sign modes");
    return 0;
}
