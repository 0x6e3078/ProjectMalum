/* gpu_test.c - "first pixels": run libmfv3d jobs on the Pi 5's V3D through the
 * existing Malum kernel user client and check the results against a CPU
 * reference.
 *
 *   job 1  CLEAR  RCL-only clear of a private 1920x1080 BGRA8 raster buffer
 *   job 2  TFU    256x256 BGRA8 raster texture -> UIF (checked by untiling)
 *   job 3  QUAD   clear + one textured quad (NIR -> QPU shaders, binning +
 *                 rendering, TMU sampling of the UIF texture), pixel exact
 *
 * Everything renders into BOs this process allocates; the live framebuffer is
 * never referenced. Before each submit the job is decoded and validated with
 * Mesa's packet spec (all addresses must land in this process's BOs); a job
 * with any validation error is not submitted.
 *
 * Usage: malum-gpu-test [--offline] [--timeout-ms N] [--dump DIR]
 *   --offline     encode + validate only, with a fake device (runs on a Mac)
 *   --timeout-ms  watchdog per GPU submit (default 2000); on expiry the tool
 *                 prints TIMEOUT and exits; the kernel resets V3D by itself
 *   --air FILE    serialized NIR of an AIR-translated pipeline (written on the
 *                 Mac by test_air2nir; default ./air_pipeline.bin if present):
 *                 runs WindowServer's SkyLight SimpleVertex+SimpleTextureFragment
 *   --dump DIR    write each job as CLIF (Mesa's control-list dump format)
 *
 * Exit status: 0 all PASS, 1 a job FAILed, 2 setup error, 3 watchdog timeout. */
#include "mfv3d.h"
#include "mfv3d_iokit.h"
#include "mfv3d_offline.h"

#include <IOKit/IOKitLib.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "broadcom/common/v3d_device_info.h"
#include "broadcom/common/v3d_tiling.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_serialize.h"
#include "util/blob.h"
#include "pipe/p_state.h"

#define W 1920u
#define H 1080u
#define TW 256u
#define TH 256u
#define QX 832u /* quad top-left in pixels: centred, integer aligned */
#define QY 412u

static const char *g_dump_dir;
static bool g_offline;
static uint32_t g_timeout_ms = 2000;

/* ------------------------------------------------------------------------ */
/* watchdog                                                                  */
/* ------------------------------------------------------------------------ */

static _Atomic uint64_t g_deadline_ns;
static const char *_Atomic g_phase;

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void *watchdog(void *arg) {
    (void)arg;
    for (;;) {
        usleep(10000);
        uint64_t d = atomic_load(&g_deadline_ns);
        if (d && now_ns() > d) {
            fprintf(stdout,
                    "TIMEOUT  %s: no answer from the kernel within %u ms.\n"
                    "         The kernel aborts a stuck job on its own (~0.5 s per CL phase) and resets\n"
                    "         V3D; check the UART log for \"[malum:gpu] ... timeout\" and\n"
                    "         \"reset after fault: ok\". Exiting.\n",
                    atomic_load(&g_phase), g_timeout_ms);
            fflush(stdout);
            _exit(3);
        }
    }
    return NULL;
}

static void arm(const char *phase) {
    atomic_store(&g_phase, phase);
    atomic_store(&g_deadline_ns, now_ns() + (uint64_t)g_timeout_ms * 1000000ull);
}

static void disarm(void) {
    atomic_store(&g_deadline_ns, 0);
}

/* ------------------------------------------------------------------------ */
/* shaders: pos+uv passthrough VS, one-texture FS                            */
/* ------------------------------------------------------------------------ */

static nir_shader *make_vs(struct mf_device *dev) {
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
                  nir_vec4(&b, nir_channel(&b, p, 0), nir_channel(&b, p, 1), nir_imm_float(&b, 0.0f),
                           nir_imm_float(&b, 1.0f)),
                  0xf);
    nir_store_var(&b, out_uv, nir_load_var(&b, in_uv), 0x3);
    return b.shader;
}

static nir_shader *make_fs(struct mf_device *dev) {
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
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_load_var(&b, in_uv));
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_store_var(&b, out, &tex->def, 0xf);
    return b.shader;
}

static const char *g_air_path = "air_pipeline.bin";

/* Load the serialized AIR-translated VS+FS (see tests/graphics/test_air2nir.c). */
static bool load_air_pipeline(struct mf_device *dev, const char *path, nir_shader **vs, nir_shader **fs,
                              uint8_t comps[2]) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = n > 20 ? malloc((size_t)n) : NULL;
    bool ok = buf && fread(buf, 1, (size_t)n, f) == (size_t)n && !memcmp(buf, "MFAP", 4);
    fclose(f);
    uint32_t ver = 0, vsz = 0, fsz = 0;
    if (ok) {
        memcpy(&ver, buf + 4, 4);
        memcpy(&vsz, buf + 12, 4);
        memcpy(&fsz, buf + 16, 4);
        ok = ver == 1 && 20ull + vsz + fsz <= (unsigned long long)n;
    }
    if (ok) {
        comps[0] = buf[8];
        comps[1] = buf[9];
        struct blob_reader r;
        blob_reader_init(&r, buf + 20, vsz);
        *vs = nir_deserialize(NULL, mf_nir_options(dev), &r);
        blob_reader_init(&r, buf + 20 + vsz, fsz);
        *fs = nir_deserialize(NULL, mf_nir_options(dev), &r);
        ok = *vs && *fs;
    }
    free(buf);
    return ok;
}

/* constant-colour FS (no texture): isolates rasterisation from texturing */
static nir_shader *make_fs_flat(struct mf_device *dev) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "flat_fs");
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "color");
    out->data.location = FRAG_RESULT_DATA0;
    nir_store_var(&b, out, nir_imm_vec4(&b, 1.0f, 0.0f, 1.0f, 1.0f), 0xf); /* magenta */
    return b.shader;
}

/* varyings only: colour = (u, v, 0, 1) */
static nir_shader *make_fs_uv(struct mf_device *dev) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "uv_fs");
    nir_variable *in_uv = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec_type(2), "v_uv");
    in_uv->data.location = VARYING_SLOT_VAR0;
    in_uv->data.interpolation = INTERP_MODE_SMOOTH;
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "color");
    out->data.location = FRAG_RESULT_DATA0;
    nir_def *uv = nir_load_var(&b, in_uv);
    nir_store_var(&b, out,
                  nir_vec4(&b, nir_channel(&b, uv, 0), nir_channel(&b, uv, 1), nir_imm_float(&b, 0.0f),
                           nir_imm_float(&b, 1.0f)),
                  0xf);
    return b.shader;
}

/* texture only: one sample at a constant coordinate, no varyings */
static nir_shader *make_fs_texc(struct mf_device *dev) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "texc_fs");
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "color");
    out->data.location = FRAG_RESULT_DATA0;
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->op = nir_texop_tex;
    tex->dest_type = nir_type_float32;
    tex->coord_components = 2;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_imm_vec2(&b, 0.5f, 0.5f));
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_store_var(&b, out, &tex->def, 0xf);
    return b.shader;
}

/* Wave 7A 3D shaders: vec3 pos (x,y,z) + vec4 col */
static nir_shader *make_vs_3d(struct mf_device *dev) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, mf_nir_options(dev), "vs_3d");
    nir_variable *in_pos = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec_type(3), "pos");
    in_pos->data.location = VERT_ATTRIB_GENERIC0;
    nir_variable *in_col = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "col");
    in_col->data.location = VERT_ATTRIB_GENERIC1;
    nir_variable *out_pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "position");
    out_pos->data.location = VARYING_SLOT_POS;
    nir_variable *out_col = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "v_col");
    out_col->data.location = VARYING_SLOT_VAR0;
    nir_def *p = nir_load_var(&b, in_pos);
    nir_store_var(&b, out_pos,
                  nir_vec4(&b, nir_channel(&b, p, 0), nir_channel(&b, p, 1), nir_channel(&b, p, 2),
                           nir_imm_float(&b, 1.0f)),
                  0xf);
    nir_store_var(&b, out_col, nir_load_var(&b, in_col), 0xf);
    return b.shader;
}

static nir_shader *make_fs_3d(struct mf_device *dev) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "fs_3d");
    nir_variable *in_col = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "v_col");
    in_col->data.location = VARYING_SLOT_VAR0;
    in_col->data.interpolation = INTERP_MODE_SMOOTH;
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "color");
    out->data.location = FRAG_RESULT_DATA0;
    nir_store_var(&b, out, nir_load_var(&b, in_col), 0xf);
    return b.shader;
}

static nir_shader *make_fs_depth_only(struct mf_device *dev) {
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "fs_depth_only");
    return b.shader;
}

static nir_shader *make_fs_sample_depth(struct mf_device *dev) {
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "fs_sample_depth");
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
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_load_var(&b, in_uv));
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_def *d = nir_channel(&b, &tex->def, 0);
    nir_store_var(&b, out, nir_vec4(&b, d, d, d, nir_imm_float(&b, 1.0f)), 0xf);
    return b.shader;
}

/* Wave 7B V3D 7.1 CSD compute shaders */
static nir_shader *make_cs_vecadd(struct mf_device *dev) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, mf_nir_options(dev), "cs_vecadd");
    b.shader->info.workgroup_size[0] = 64;
    b.shader->info.workgroup_size[1] = 1;
    b.shader->info.workgroup_size[2] = 1;
    nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
    nir_def *off = nir_ishl_imm(&b, gid, 2);
    nir_def *va = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 0), off, .align_mul = 4);
    nir_def *vb = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 1), off, .align_mul = 4);
    nir_def *k = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, 1), nir_imm_int(&b, 0), .align_mul = 4, .range = 16);
    nir_def *res = nir_fadd(&b, nir_fmul(&b, va, k), vb);
    nir_store_ssbo(&b, res, nir_imm_int(&b, 2), off, .write_mask = 1, .align_mul = 4);
    return b.shader;
}

static nir_shader *make_cs_shared_barrier(struct mf_device *dev) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, mf_nir_options(dev), "cs_shared");
    b.shader->info.workgroup_size[0] = 64;
    b.shader->info.workgroup_size[1] = 1;
    b.shader->info.workgroup_size[2] = 1;
    nir_variable *sh =
        nir_variable_create(b.shader, nir_var_mem_shared, glsl_array_type(glsl_uint_type(), 64, 4), "tile");
    nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
    nir_def *lid = nir_channel(&b, nir_load_local_invocation_id(&b), 0);
    nir_def *val = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 0), nir_ishl_imm(&b, gid, 2), .align_mul = 4);
    nir_deref_instr *d_sh = nir_build_deref_var(&b, sh);
    nir_def *rev_idx = nir_isub(&b, nir_imm_int(&b, 63), lid);
    nir_store_deref(&b, nir_build_deref_array(&b, d_sh, rev_idx), val, 1);
    nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
                .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
    nir_def *v0 = nir_load_deref(&b, nir_build_deref_array(&b, d_sh, lid));
    nir_def *nidx = nir_iand_imm(&b, nir_iadd_imm(&b, lid, 1), 63);
    nir_def *v1 = nir_load_deref(&b, nir_build_deref_array(&b, d_sh, nidx));
    nir_store_ssbo(&b, nir_iadd(&b, v0, v1), nir_imm_int(&b, 1), nir_ishl_imm(&b, gid, 2), .write_mask = 1,
                   .align_mul = 4);
    return b.shader;
}

/* After a draw that produced no fragments: did the binner write tile lists? */
static void binning_report(const struct mf_job *j) {
    const struct mf_bo *bos[2] = {j->tile_alloc, j->tile_state};
    const char *names[2] = {"tile alloc", "tile state"};
    for (int k = 0; k < 2; k++) {
        const struct mf_bo *bo = bos[k];
        if (!bo || !bo->map) continue;
        const volatile uint32_t *w = bo->map;
        uint32_t nz = 0, first = UINT32_MAX;
        for (uint32_t i = 0; i < bo->size / 4; i++)
            if (w[i]) {
                nz++;
                if (first == UINT32_MAX) first = i;
            }
        printf("         diag %-10s BO 0x%08x, %u bytes: %u non-zero words", names[k], bo->offset, bo->size,
               nz);
        if (nz) {
            printf(", from +0x%x:", first * 4);
            for (uint32_t i = first; i < first + 12 && i < bo->size / 4; i++)
                printf(" %08x", w[i]);
        }
        printf("\n");
    }
}

/* ------------------------------------------------------------------------ */
/* helpers                                                                   */
/* ------------------------------------------------------------------------ */

/* BGRA8 texel with independent channels: B = x, G = y, R = x ^ y, A = 0xff.
 * A channel swap, a mirrored axis or a transpose all show up as mismatches. */
static uint32_t texel(uint32_t x, uint32_t y) {
    return 0xff000000u | (((x ^ y) & 0xff) << 16) | ((y & 0xff) << 8) | (x & 0xff);
}

static uint32_t clear_word(const float c[4]) {
    /* same rounding as the encoder (lrintf), stored as BGRA in memory */
    uint32_t r = (uint32_t)lrintf(c[0] * 255.0f), g = (uint32_t)lrintf(c[1] * 255.0f);
    uint32_t bl = (uint32_t)lrintf(c[2] * 255.0f), a = (uint32_t)lrintf(c[3] * 255.0f);
    return (a << 24) | (r << 16) | (g << 8) | bl;
}

static uint32_t max_channel_diff(uint32_t a, uint32_t b) {
    uint32_t m = 0;
    for (int s = 0; s < 32; s += 8) {
        int d = (int)((a >> s) & 0xff) - (int)((b >> s) & 0xff);
        if (d < 0) d = -d;
        if ((uint32_t)d > m) m = (uint32_t)d;
    }
    return m;
}

struct cmp {
    uint64_t checked, mismatches;
    uint32_t max_diff;
    uint32_t shown;
};

static void cmp_px(struct cmp *c, const char *what, uint32_t x, uint32_t y, uint32_t got, uint32_t exp,
                   uint32_t tol) {
    c->checked++;
    uint32_t d = max_channel_diff(got, exp);
    if (d > c->max_diff) c->max_diff = d;
    if (d > tol) {
        c->mismatches++;
        if (c->shown < 6) {
            c->shown++;
            printf("         mismatch %s (%4u,%4u): got 0x%08x expected 0x%08x\n", what, x, y, got, exp);
        }
    }
}

static void samples(const uint32_t *fb, uint32_t stride_words) {
    static const uint32_t pts[][2] = {
        {0, 0},   {W - 1, 0},        {0, H - 1},        {W - 1, H - 1},
        {QX, QY}, {QX + TW - 1, QY}, {QX, QY + TH - 1}, {QX + 100, QY + 37},
    };
    printf("         samples:");
    for (unsigned i = 0; i < sizeof(pts) / sizeof(pts[0]); i++)
        printf(" (%u,%u)=0x%08x", pts[i][0], pts[i][1], fb[pts[i][1] * stride_words + pts[i][0]]);
    printf("\n");
}

static bool check_and_dump(struct mf_device *dev, const char *name, struct mf_job *job,
                           const struct mf_submit_cl *s) {
    struct mf_cl_stats st;
    uint32_t errors = mf_validate_submit(dev, s, job->bos, job->bo_count, &st, stdout);
    printf("         %s encoded: BCL %u packets, RCL %u, tile list %u, %u draw(s), %u supertiles, "
           "%u BOs; validation %u error(s)\n",
           name, st.bcl_packets, st.rcl_packets, st.gtl_packets, st.draws, st.supertiles, job->bo_count,
           errors);
    if (g_dump_dir) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s.clif", g_dump_dir, name);
        FILE *f = fopen(path, "w");
        if (f) {
            mf_clif_dump(dev, s, job->bos, job->bo_count, f, true);
            fclose(f);
        }
    }
    return errors == 0;
}

static bool submit_cl(struct mf_device *dev, struct mf_iokit *k, const char *phase,
                      const struct mf_submit_cl *s) {
    arm(phase);
    uint64_t t0 = now_ns();
    bool ok = dev->ops->submit_cl(dev->backend, s);
    uint64_t t1 = now_ns();
    disarm();
    if (!g_offline)
        printf("         submit: %s, kernel %llu us, wall %llu us\n", ok ? "ok" : "FAILED",
               (unsigned long long)k->last_job_us, (unsigned long long)((t1 - t0) / 1000));
    if (!ok && !g_offline)
        printf("         kernel returned 0x%x (0x%x = kIOReturnIOError: GPU timeout or MMU fault; "
               "see UART log)\n",
               k->last_kr, 0xe00002ca);
    return ok;
}

/* ------------------------------------------------------------------------ */
/* BO memory probe                                                           */
/* ------------------------------------------------------------------------ */

/* Every CPU access to BO memory in this tool and in libmfv3d (memset/memcpy,
 * CL packing, shader upload, the validator's reads, Mesa's NEON tiler, the
 * readback compare) needs BOs mapped as Normal memory. If the kernel mapped
 * them as Device/uncached, those accesses take alignment faults. Probe one BO
 * the same way under SIGBUS/SIGSEGV guards and report instead of crashing. */
static sigjmp_buf g_probe_jmp;

static void probe_fault(int sig) {
    siglongjmp(g_probe_jmp, sig);
}

static bool probe_bo_memory(struct mf_device *dev) {
    struct mf_bo *bo = mf_bo_create(dev, 8192, "probe");
    if (!bo) {
        printf("FAIL     cannot allocate a probe BO\n");
        return false;
    }
    struct sigaction sa, old_bus, old_segv;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = probe_fault;
    sigaction(SIGBUS, &sa, &old_bus);
    sigaction(SIGSEGV, &sa, &old_segv);
    volatile int step = 0;
    int sig = sigsetjmp(g_probe_jmp, 1);
    bool ok = false;
    if (sig == 0) {
        uint8_t *m = bo->map;
        uint8_t tmp[300];
        step = 1;
        memset(m, 0, bo->size); /* DC ZVA path */
        step = 2;
        memset(m + 3, 0x5a, 251); /* unaligned stores */
        step = 3;
        for (int i = 0; i < 300; i++)
            tmp[i] = (uint8_t)i;
        memcpy(m + 1, tmp, sizeof(tmp)); /* unaligned SIMD copy */
        step = 4;
        memcpy(tmp, m + 5, 200); /* unaligned SIMD read */
        ok = tmp[0] == 4 && tmp[199] == 203;
        if (!ok) printf("FAIL     BO probe: read back wrong data\n");
    } else {
        static const char *what[] = {"", "memset (DC ZVA)", "unaligned store", "memcpy into BO",
                                     "memcpy from BO"};
        printf("FAIL     BO probe: %s faulted with signal %d. The kernel mapped BO memory as\n"
               "         Device/uncached instead of Normal cacheable (kIOMapCopybackCache);\n"
               "         libmfv3d cannot run on such mappings. Not submitting anything.\n",
               what[step], sig);
    }
    sigaction(SIGBUS, &old_bus, NULL);
    sigaction(SIGSEGV, &old_segv, NULL);
    if (ok)
        printf("bo map:  probe ok (memset/memcpy/unaligned access on a mapped BO), BO 0x%08x\n", bo->offset);
    if (sig == 0) mf_bo_destroy(dev, bo);
    return ok;
}

/* ------------------------------------------------------------------------ */

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--offline"))
            g_offline = true;
        else if (!strcmp(argv[i], "--timeout-ms") && i + 1 < argc)
            g_timeout_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc)
            g_dump_dir = argv[++i];
        else if (!strcmp(argv[i], "--air") && i + 1 < argc)
            g_air_path = argv[++i];
        else {
            fprintf(stderr, "usage: %s [--offline] [--timeout-ms N] [--air FILE] [--dump DIR]\n", argv[0]);
            return 2;
        }
    }
    if (g_dump_dir) mkdir(g_dump_dir, 0755);
    printf("malum-gpu-test: V3D rendering test (%s)\n",
           g_offline ? "OFFLINE: encode + validate only" : "hardware");

    pthread_t wd;
    pthread_create(&wd, NULL, watchdog, NULL);

    struct mf_iokit kio;
    struct mf_offline off;
    struct mf_device dev;
    memset(&kio, 0, sizeof(kio));
    if (g_offline) {
        mf_offline_init(&off);
        if (!mf_device_init(&dev, &mf_offline_ops, &off)) return 2;
    } else {
        if (!mf_iokit_open(&kio, stdout)) return 2;
        printf("device:  hub_ident0=0x%08x ver=%u iprev=%u qpus=%u va_width=%u v3d=%u MHz temp=%u.%u C "
               "self_test=%u csd_self_test=%u jobs: cl=%llu tfu=%llu\n",
               kio.info.hub_ident0, kio.info.ver, kio.info.iprev, kio.info.total_qpus, kio.info.va_width,
               kio.info.v3d_cur_hz / 1000000, kio.info.temp_millic / 1000,
               (kio.info.temp_millic % 1000) / 100, kio.info.self_test_pass, kio.info.csd_self_test_pass,
               (unsigned long long)kio.info.cl_jobs, (unsigned long long)kio.info.tfu_jobs);
        if (!mf_device_init(&dev, &mf_iokit_ops, &kio)) {
            printf("FAIL     device init: not a V3D 7.1 (core_ident0=0x%08x core_ident1=0x%08x)\n",
                   kio.info.core_ident0, kio.info.core_ident1);
            mf_iokit_close(&kio);
            return 2;
        }
    }
    printf("device:  V3D %u.%u rev %u, %d QPUs, VPM %d bytes, draw-index record: %s\n", dev.devinfo->ver / 10,
           dev.devinfo->ver % 10, dev.devinfo->rev, dev.devinfo->qpu_count, dev.devinfo->vpm_size,
           dev.has_draw_index_record ? "yes" : "no");

    if (!probe_bo_memory(&dev)) {
        mf_device_finish(&dev);
        mf_iokit_close(&kio);
        return 2;
    }

    int failures = 0;
    const float clear[4] = {0.10f, 0.20f, 0.40f, 1.0f};
    const uint32_t clear_bgra = clear_word(clear);

    /* private render target, pre-filled so unwritten pixels are visible */
    struct mf_bo *fb_bo = mf_bo_create(&dev, W * H * 4, "offscreen_rt");
    if (!fb_bo) {
        printf("FAIL     cannot allocate the %ux%u offscreen render target\n", W, H);
        return 2;
    }
    uint32_t *px = fb_bo->map;
    for (uint32_t i = 0; i < W * H; i++)
        px[i] = 0xdeadbeefu;
    struct mf_surface fb;
    mf_surface_init_raster(&fb, fb_bo, 0, W, H, W * 4, MF_FORMAT_BGRA8_UNORM);

    /* ---------------- job 1: clear ---------------- */
    printf("\n[1/7] CLEAR %ux%u BGRA8 raster, colour (%.2f %.2f %.2f %.2f) -> 0x%08x\n", W, H, clear[0],
           clear[1], clear[2], clear[3], clear_bgra);
    struct mf_job ja;
    struct mf_submit_cl sa;
    bool ok = mf_job_begin(&dev, &ja, &fb, MF_LOAD_CLEAR, clear) && mf_job_end(&ja, &sa);
    ok = ok && check_and_dump(&dev, "clear", &ja, &sa);
    if (!ok) {
        printf("FAIL     CLEAR: encoding/validation failed, not submitted\n");
        failures++;
    } else if (submit_cl(&dev, &kio, "CLEAR", &sa) && !g_offline) {
        struct cmp c = {0};
        for (uint32_t y = 0; y < H; y++)
            for (uint32_t x = 0; x < W; x++)
                cmp_px(&c, "clear", x, y, px[y * W + x], clear_bgra, 0);
        samples(px, W);
        printf("%s     CLEAR: %llu of %llu pixels wrong\n", c.mismatches ? "FAIL" : "PASS",
               (unsigned long long)c.mismatches, (unsigned long long)c.checked);
        failures += c.mismatches != 0;
    } else if (!g_offline) {
        printf("FAIL     CLEAR: submit failed\n");
        failures++;
    }
    mf_job_destroy(&ja);

    /* ---------------- job 2: TFU raster -> UIF ---------------- */
    printf("\n[2/7] TFU %ux%u BGRA8 raster -> UIF\n", TW, TH);
    struct mf_bo *lin_bo = mf_bo_create(&dev, TW * TH * 4, "tex_linear");
    struct mf_bo *uif_bo = mf_bo_create(&dev, mf_surface_uif_size(TW, TH), "tex_uif");
    if (!lin_bo || !uif_bo) {
        printf("FAIL     cannot allocate texture BOs\n");
        return 2;
    }
    uint32_t *tl = lin_bo->map;
    for (uint32_t y = 0; y < TH; y++)
        for (uint32_t x = 0; x < TW; x++)
            tl[y * TW + x] = texel(x, y);
    struct mf_surface tex_lin, tex_uif;
    mf_surface_init_raster(&tex_lin, lin_bo, 0, TW, TH, TW * 4, MF_FORMAT_BGRA8_UNORM);
    mf_surface_init_uif(&tex_uif, uif_bo, 0, TW, TH, MF_FORMAT_BGRA8_UNORM);
    const enum v3d_tiling_mode tmode =
        tex_uif.tiling == MF_TILING_UIF_XOR ? V3D_TILING_UIF_XOR : V3D_TILING_UIF_NO_XOR;
    struct pipe_box box = {.x = 0, .y = 0, .z = 0, .width = TW, .height = TH, .depth = 1};
    struct mf_submit_tfu tfu;
    bool tfu_ok = false;
    if (!mf_tfu_raster_to_uif(&dev, &tex_lin, &tex_uif, &tfu)) {
        printf("FAIL     TFU: encoding failed\n");
        failures++;
    } else {
        printf("         %s, padded height %u UIF blocks: icfg=0x%08x iis=%u ios=0x%08x ioc=0x%08x\n",
               tex_uif.tiling == MF_TILING_UIF_XOR ? "UIF_XOR" : "UIF_NO_XOR", tex_uif.padded_height_ub,
               tfu.icfg, tfu.iis, tfu.ios, tfu.v71_ioc);
        arm("TFU");
        bool sub = dev.ops->submit_tfu(dev.backend, &tfu);
        disarm();
        if (g_offline) {
            tfu_ok = sub;
        } else if (!sub) {
            printf("FAIL     TFU: submit failed (kernel 0x%x; see UART log for \"TFU FAIL\")\n", kio.last_kr);
            failures++;
        } else {
            /* untile the GPU's output with Mesa's CPU tiler and compare */
            uint32_t *back = calloc(TW * TH, 4);
            v3d_load_tiled_image(back, TW * 4, uif_bo->map, tex_uif.stride, tmode, 4,
                                 tex_uif.padded_height_ub * 8, &box);
            struct cmp c = {0};
            for (uint32_t y = 0; y < TH; y++)
                for (uint32_t x = 0; x < TW; x++)
                    cmp_px(&c, "tfu", x, y, back[y * TW + x], texel(x, y), 0);
            printf("         kernel %llu us; samples: (0,0)=0x%08x (255,0)=0x%08x (0,255)=0x%08x "
                   "(100,37)=0x%08x\n",
                   (unsigned long long)kio.last_job_us, back[0], back[255], back[255 * TW],
                   back[37 * TW + 100]);
            printf("%s     TFU: %llu of %llu texels wrong after untiling\n", c.mismatches ? "FAIL" : "PASS",
                   (unsigned long long)c.mismatches, (unsigned long long)c.checked);
            failures += c.mismatches != 0;
            tfu_ok = c.mismatches == 0;
            free(back);
        }
    }
    if (!tfu_ok) {
        /* keep job 3 independent of the TFU: tile the texture on the CPU */
        printf("         (job 3 uses a CPU-tiled texture instead)\n");
        v3d_store_tiled_image(uif_bo->map, tex_uif.stride, lin_bo->map, TW * 4, tmode, 4,
                              tex_uif.padded_height_ub * 8, &box);
    }

    /* ---------------- job 3: clear + textured quad ---------------- */
    printf("\n[3/7] QUAD clear + %ux%u textured quad at (%u,%u), nearest filtering\n", TW, TH, QX, QY);
    struct mf_render_pipeline pipe;
    const uint8_t comps[2] = {2, 2};
    if (!mf_pipeline_compile(&dev, make_vs(&dev), make_fs(&dev), 2, comps, false, false, &pipe, stdout)) {
        printf("FAIL     QUAD: shader compile failed\n");
        return 2;
    }
    printf("         shaders: cs %u, vs %u, fs %u QPU instructions\n", pipe.cs.qpu_count, pipe.vs.qpu_count,
           pipe.fs.qpu_count);
    const float x0 = 2.0f * QX / W - 1.0f, x1 = 2.0f * (QX + TW) / W - 1.0f;
    const float y0 = 1.0f - 2.0f * QY / H, y1 = 1.0f - 2.0f * (QY + TH) / H; /* Metal NDC: +Y up */
    const float verts[6][4] = {
        {x0, y0, 0.0f, 0.0f}, {x1, y0, 1.0f, 0.0f}, {x0, y1, 0.0f, 1.0f},
        {x1, y0, 1.0f, 0.0f}, {x1, y1, 1.0f, 1.0f}, {x0, y1, 0.0f, 1.0f},
    };
    struct mf_bo *vb = mf_bo_create(&dev, sizeof(verts), "vertices");
    memcpy(vb->map, verts, sizeof(verts));
    for (uint32_t i = 0; i < W * H; i++)
        px[i] = 0xdeadbeefu;

    struct mf_job jb;
    struct mf_submit_cl sb;
    struct mf_draw d;
    memset(&d, 0, sizeof(d));
    d.pipeline = &pipe;
    d.vb.bo = vb;
    d.vb.stride = 16;
    d.attr_offsets[1] = 8;
    d.vertex_count = 6;
    d.num_textures = 1;
    d.textures[0].surface = &tex_uif;
    d.textures[0].linear_filter = false;
    d.textures[0].clamp_to_edge = true;
    d.vp_w = (float)W;
    d.vp_h = (float)H;
    ok = mf_job_begin(&dev, &jb, &fb, MF_LOAD_CLEAR, clear) && mf_job_draw(&jb, &d) && mf_job_end(&jb, &sb);
    ok = ok && check_and_dump(&dev, "quad", &jb, &sb);
    if (!ok) {
        printf("FAIL     QUAD: encoding/validation failed, not submitted\n");
        failures++;
    } else if (submit_cl(&dev, &kio, "QUAD", &sb) && !g_offline) {
        struct cmp cq = {0}, cc = {0};
        for (uint32_t y = 0; y < H; y++)
            for (uint32_t x = 0; x < W; x++) {
                const bool in = x >= QX && x < QX + TW && y >= QY && y < QY + TH;
                if (in)
                    cmp_px(&cq, "quad", x, y, px[y * W + x], texel(x - QX, y - QY), 1);
                else
                    cmp_px(&cc, "background", x, y, px[y * W + x], clear_bgra, 0);
            }
        samples(px, W);
        printf("         quad: %llu of %llu pixels off by more than 1 (max channel diff %u); "
               "background: %llu of %llu wrong\n",
               (unsigned long long)cq.mismatches, (unsigned long long)cq.checked, cq.max_diff,
               (unsigned long long)cc.mismatches, (unsigned long long)cc.checked);
        bool pass = cq.mismatches == 0 && cc.mismatches == 0;
        if (!pass) binning_report(&jb);
        printf("%s     QUAD\n", pass ? "PASS" : "FAIL");
        failures += !pass;
    } else if (!g_offline) {
        printf("FAIL     QUAD: submit failed\n");
        failures++;
    }
    mf_job_destroy(&jb);

    /* ---------------- jobs 4..6: isolation variants of the same quad ---------------- *
    * FLAT: constant colour (raster + TLB only); UV: varyings as colour (VPM
    * outputs + interpolation); TEXC: one texture sample at a constant
    * coordinate (TMU only). Which of these pass tells where QUAD breaks. */
    enum { V_FLAT, V_UV, V_TEXC, V_COUNT };
    static const char *vname[V_COUNT] = {"FLAT", "UV", "TEXC"};
    for (int v = 0; v < V_COUNT; v++) {
        printf("\n[%d/7] %s clear + %ux%u quad at (%u,%u): %s\n", 4 + v, vname[v], TW, TH, QX, QY,
               v == V_FLAT ? "constant magenta, no varyings, no texture"
               : v == V_UV ? "colour = (u, v, 0, 1) from varyings, no texture"
                           : "texture sampled at (0.5, 0.5), no varyings");
        nir_shader *fsv = v == V_FLAT ? make_fs_flat(&dev)
                          : v == V_UV ? make_fs_uv(&dev)
                                      : make_fs_texc(&dev);
        struct mf_render_pipeline vp;
        if (!mf_pipeline_compile(&dev, make_vs(&dev), fsv, 2, comps, false, false, &vp, stdout)) {
            printf("FAIL     %s: shader compile failed\n", vname[v]);
            failures++;
            continue;
        }
        for (uint32_t i = 0; i < W * H; i++)
            px[i] = 0xdeadbeefu;
        d.pipeline = &vp;
        d.num_textures = v == V_TEXC ? 1 : 0;
        char dname[16];
        snprintf(dname, sizeof(dname), "v%d_%s", 4 + v, vname[v]);
        ok = mf_job_begin(&dev, &jb, &fb, MF_LOAD_CLEAR, clear) && mf_job_draw(&jb, &d) &&
             mf_job_end(&jb, &sb);
        ok = ok && check_and_dump(&dev, dname, &jb, &sb);
        if (!ok) {
            printf("FAIL     %s: encoding/validation failed, not submitted\n", vname[v]);
            failures++;
        } else if (submit_cl(&dev, &kio, vname[v], &sb) && !g_offline) {
            struct cmp cq = {0}, cc = {0};
            for (uint32_t y = 0; y < H; y++)
                for (uint32_t x = 0; x < W; x++) {
                    const bool in = x >= QX && x < QX + TW && y >= QY && y < QY + TH;
                    if (!in) {
                        cmp_px(&cc, "background", x, y, px[y * W + x], clear_bgra, 0);
                        continue;
                    }
                    uint32_t want;
                    unsigned tol = 0;
                    if (v == V_FLAT) {
                        want = 0xffff00ffu; /* magenta, BGRA in memory */
                    } else if (v == V_UV) {
                        /* pixel centre (x+0.5, y+0.5): u = (x-QX+0.5)/TW, v = (y-QY+0.5)/TH */
                        uint32_t r = (uint32_t)lrintf((x - QX + 0.5f) / TW * 255.0f);
                        uint32_t g = (uint32_t)lrintf((y - QY + 0.5f) / TH * 255.0f);
                        want = 0xff000000u | (r << 16) | (g << 8);
                        tol = 2;
                    } else {
                        want = texel(TW / 2, TH / 2);
                    }
                    cmp_px(&cq, vname[v], x, y, px[y * W + x], want, tol);
                }
            samples(px, W);
            printf("         %s: %llu of %llu quad pixels wrong (max channel diff %u); background: %llu of "
                   "%llu wrong\n",
                   vname[v], (unsigned long long)cq.mismatches, (unsigned long long)cq.checked, cq.max_diff,
                   (unsigned long long)cc.mismatches, (unsigned long long)cc.checked);
            bool pass = cq.mismatches == 0 && cc.mismatches == 0;
            if (!pass) binning_report(&jb);
            printf("%s     %s\n", pass ? "PASS" : "FAIL", vname[v]);
            failures += !pass;
        } else if (!g_offline) {
            printf("FAIL     %s: submit failed\n", vname[v]);
            failures++;
        }
        mf_job_destroy(&jb);
        mf_pipeline_destroy(&dev, &vp);
    }

    /* ---------------- job 7: WindowServer's own shaders, via AIR -> NIR ---------------- *
    * SkyLight SimpleVertex (position = mvp * float4(pos, 0, 1), mvp from
    * [[buffer(1)]]) + SimpleTextureFragment (texture 0 / sampler 0), as
    * translated by air2nir on the Mac. Vertices are in pixels and the mvp is
    * the pixel->NDC orthographic matrix, so this also checks the constant
    * buffer path. Linear filtering at texel centres must give the texels. */
    nir_shader *avs = NULL, *afs = NULL;
    uint8_t acomps[2];
    if (!load_air_pipeline(&dev, g_air_path, &avs, &afs, acomps)) {
        printf("\n[7/7] AIR  skipped: %s not found or not readable (see --air)\n", g_air_path);
    } else {
        printf("\n[7/7] AIR  SkyLight SimpleVertex + SimpleTextureFragment (from %s), %ux%u quad at (%u,%u), "
               "linear filtering, mvp in buffer(1)\n",
               g_air_path, TW, TH, QX, QY);
        struct mf_render_pipeline ap;
        if (!mf_pipeline_compile(&dev, avs, afs, 2, acomps, false, false, &ap, stdout)) {
            printf("FAIL     AIR: shader compile failed\n");
            failures++;
        } else {
            const float px0 = (float)QX, px1 = (float)(QX + TW), py0 = (float)QY, py1 = (float)(QY + TH);
            const float pverts[6][4] = {
                {px0, py0, 0.0f, 0.0f}, {px1, py0, 1.0f, 0.0f}, {px0, py1, 0.0f, 1.0f},
                {px1, py0, 1.0f, 0.0f}, {px1, py1, 1.0f, 1.0f}, {px0, py1, 0.0f, 1.0f},
            };
            /* column-major float4x4: x_ndc = 2x/W - 1, y_ndc = 1 - 2y/H */
            const float mvp[16] = {2.0f / W, 0, 0, 0, 0, -2.0f / H, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1};
            struct mf_bo *avb = mf_bo_create(&dev, sizeof(pverts), "air_vertices");
            struct mf_bo *ubo = mf_bo_create(&dev, 4096, "air_mvp");
            memcpy(avb->map, pverts, sizeof(pverts));
            memcpy(ubo->map, mvp, sizeof(mvp));
            for (uint32_t i = 0; i < W * H; i++)
                px[i] = 0xdeadbeefu;
            d.pipeline = &ap;
            d.vb.bo = avb;
            d.ubo_bo[1] = ubo;
            d.num_textures = 1;
            d.textures[0].surface = &tex_uif;
            d.textures[0].linear_filter = true;
            ok = mf_job_begin(&dev, &jb, &fb, MF_LOAD_CLEAR, clear) && mf_job_draw(&jb, &d) &&
                 mf_job_end(&jb, &sb);
            ok = ok && check_and_dump(&dev, "air", &jb, &sb);
            if (!ok) {
                printf("FAIL     AIR: encoding/validation failed, not submitted\n");
                failures++;
            } else if (submit_cl(&dev, &kio, "AIR", &sb) && !g_offline) {
                struct cmp cq = {0}, cc = {0};
                for (uint32_t y = 0; y < H; y++)
                    for (uint32_t x = 0; x < W; x++) {
                        const bool in = x >= QX && x < QX + TW && y >= QY && y < QY + TH;
                        if (in)
                            cmp_px(&cq, "air", x, y, px[y * W + x], texel(x - QX, y - QY), 1);
                        else
                            cmp_px(&cc, "background", x, y, px[y * W + x], clear_bgra, 0);
                    }
                samples(px, W);
                printf("         air: %llu of %llu quad pixels off by more than 1 (max channel diff %u); "
                       "background: %llu of %llu wrong\n",
                       (unsigned long long)cq.mismatches, (unsigned long long)cq.checked, cq.max_diff,
                       (unsigned long long)cc.mismatches, (unsigned long long)cc.checked);
                bool pass = cq.mismatches == 0 && cc.mismatches == 0;
                if (!pass) binning_report(&jb);
                printf("%s     AIR\n", pass ? "PASS" : "FAIL");
                failures += !pass;
            } else if (!g_offline) {
                printf("FAIL     AIR: submit failed\n");
                failures++;
            }
            mf_job_destroy(&jb);
            mf_pipeline_destroy(&dev, &ap);
            d.ubo_bo[1] = NULL;
            mf_bo_destroy(&dev, ubo);
            mf_bo_destroy(&dev, avb);
        }
    }

    /* ---------------- jobs 8..11: Wave 7A General 3D hardware tests ---------------- *
    *  8  DEPTH3D          transient D32F depth test + sloped Z interpolation
    *  9  INDEXED_CULL     INDEXED_PRIM_LIST (u16 + u32), base_vertex, CW/CCW backface cull
    * 10  MULTIPASS_ZS     persistent UIF D24S8 store -> reload across 2 jobs + STENCIL_CFG
    * 11  DEPTH_ONLY_SHAD  depth-only UIF D32F pass -> sampled via TMU in pass 2 */
    {
        const uint32_t S = 256u;
        const float bg3d[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const uint32_t bg3d_px = 0xff000000u;
        struct mf_bo *fb3_bo = mf_bo_create(&dev, S * S * 4, "fb3d");
        struct mf_surface fb3;
        mf_surface_init_raster(&fb3, fb3_bo, 0, S, S, S * 4, MF_FORMAT_BGRA8_UNORM);
        uint32_t *px3 = fb3_bo->map;

        const uint8_t comps3d[2] = {3, 4};
        struct mf_render_pipeline p3d;
        bool p3d_ok = mf_pipeline_compile_3d(&dev, make_vs_3d(&dev), make_fs_3d(&dev), 2, comps3d, false,
                                             false, false, 0, &p3d, stdout);
        if (!p3d_ok) {
            printf("FAIL     WAVE7A: 3D pipeline compile failed\n");
            failures++;
        } else {
/* Helper: convert pixel [0..S] -> NDC [-1..1] (Metal Y up: ndc_y = 1 - 2*y/S) */
#define NX(x) (2.0f * (float)(x) / (float)S - 1.0f)
#define NY(y) (1.0f - 2.0f * (float)(y) / (float)S)
            struct v3d {
                float x, y, z, r, g, b, a;
            };
#define PUSH_QUAD_CW(arr, idx, x0, y0, x1, y1, zt, zb, r, g, b)                                              \
    do {                                                                                                     \
        (arr)[(idx) + 0] = (struct v3d){NX(x0), NY(y0), (zt), (r), (g), (b), 1.0f};                          \
        (arr)[(idx) + 1] = (struct v3d){NX(x1), NY(y0), (zt), (r), (g), (b), 1.0f};                          \
        (arr)[(idx) + 2] = (struct v3d){NX(x0), NY(y1), (zb), (r), (g), (b), 1.0f};                          \
        (arr)[(idx) + 3] = (struct v3d){NX(x1), NY(y0), (zt), (r), (g), (b), 1.0f};                          \
        (arr)[(idx) + 4] = (struct v3d){NX(x1), NY(y1), (zb), (r), (g), (b), 1.0f};                          \
        (arr)[(idx) + 5] = (struct v3d){NX(x0), NY(y1), (zb), (r), (g), (b), 1.0f};                          \
    } while (0)

            /* [8/11] DEPTH3D */
            printf("\n[8/11] DEPTH3D 256x256 transient D32F: near green (z=0.25) drawn before far red "
                   "(z=0.75) + sloped blue (z=0..1)\n");
            {
                struct v3d verts[18];
                PUSH_QUAD_CW(verts, 0, 64, 64, 192, 192, 0.25f, 0.25f, 0.0f, 1.0f, 0.0f);  /* green */
                PUSH_QUAD_CW(verts, 6, 128, 64, 256, 192, 0.75f, 0.75f, 1.0f, 0.0f, 0.0f); /* red */
                PUSH_QUAD_CW(verts, 12, 96, 64, 224, 192, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f);   /* blue sloped */
                struct mf_bo *vbo = mf_bo_create(&dev, sizeof(verts), "depth3d_vb");
                memcpy(vbo->map, verts, sizeof(verts));
                for (uint32_t i = 0; i < S * S; i++)
                    px3[i] = 0xdeadbeefu;

                struct mf_draw d3;
                memset(&d3, 0, sizeof(d3));
                d3.pipeline = &p3d;
                d3.vb.bo = vbo;
                d3.vb.stride = sizeof(struct v3d);
                d3.attr_offsets[0] = 0;
                d3.attr_offsets[1] = 12;
                d3.vp_w = (float)S;
                d3.vp_h = (float)S;
                d3.depth_enable = true;
                d3.depth_write = true;
                d3.depth_func = MF_COMPARE_LESS;
                d3.first_vertex = 0;
                d3.vertex_count = 18;

                struct mf_job j3;
                struct mf_submit_cl s3;
                ok = mf_job_begin(&dev, &j3, &fb3, MF_LOAD_CLEAR, bg3d);
                if (ok) mf_job_set_zs(&j3, NULL, MF_FORMAT_D32F, MF_LOAD_CLEAR, false, 1.0f, 0);
                ok = ok && mf_job_draw(&j3, &d3) && mf_job_end(&j3, &s3);
                ok = ok && check_and_dump(&dev, "w7a_depth3d", &j3, &s3);
                if (!ok) {
                    printf("FAIL     DEPTH3D: encode/validate failed\n");
                    failures++;
                } else if (submit_cl(&dev, &kio, "DEPTH3D", &s3) && !g_offline) {
                    struct cmp c3 = {0};
                    for (uint32_t y = 0; y < S; y++) {
                        for (uint32_t x = 0; x < S; x++) {
                            /* Skip 1-px slope crossing boundary y == 95..96 (0.25) and y == 159..160 (0.75) */
                            if ((y == 95 || y == 96 || y == 159 || y == 160) && x >= 96 && x < 224) continue;
                            float z = 1.0f;
                            uint32_t want = bg3d_px;
                            if (x >= 64 && x < 192 && y >= 64 && y < 192 && 0.25f < z) {
                                z = 0.25f;
                                want = 0xff00ff00u; /* green */
                            }
                            if (x >= 128 && x < 256 && y >= 64 && y < 192 && 0.75f < z) {
                                z = 0.75f;
                                want = 0xffff0000u; /* red */
                            }
                            if (x >= 96 && x < 224 && y >= 64 && y < 192) {
                                float zb = ((float)y + 0.5f - 64.0f) / 128.0f;
                                if (zb < z) {
                                    z = zb;
                                    want = 0xff0000ffu;
                                } /* blue */
                            }
                            cmp_px(&c3, "depth3d", x, y, px3[y * S + x], want, 0);
                        }
                    }
                    printf("         depth3d: %llu of %llu pixels wrong\n", (unsigned long long)c3.mismatches,
                           (unsigned long long)c3.checked);
                    printf("%s     DEPTH3D\n", c3.mismatches == 0 ? "PASS" : "FAIL");
                    failures += c3.mismatches != 0;
                } else if (!g_offline) {
                    printf("FAIL     DEPTH3D: submit failed\n");
                    failures++;
                }
                mf_job_destroy(&j3);
                mf_bo_destroy(&dev, vbo);
            }

            /* [9/11] INDEXED_CULL: u16 + u32 INDEXED_PRIM_LIST, base_vertex, CW & CCW backface culling */
            printf("\n[9/11] INDEXED_CULL 256x256: u16+u32 INDEXED_PRIM_LIST, base_vertex, CW & CCW backface "
                   "cull\n");
            {
                /* 12 unique vertices:
             * 0..3: red quad [32..128, 32..128]
             * 4..7: green quad [144..240, 32..128]
             * 8..11: blue quad [144..240, 144..240] */
                struct v3d verts[12] = {
                    {NX(32), NY(32), 0.5f, 1, 0, 0, 1},   {NX(128), NY(32), 0.5f, 1, 0, 0, 1},
                    {NX(128), NY(128), 0.5f, 1, 0, 0, 1}, {NX(32), NY(128), 0.5f, 1, 0, 0, 1},
                    {NX(144), NY(32), 0.5f, 0, 1, 0, 1},  {NX(240), NY(32), 0.5f, 0, 1, 0, 1},
                    {NX(240), NY(128), 0.5f, 0, 1, 0, 1}, {NX(144), NY(128), 0.5f, 0, 1, 0, 1},
                    {NX(144), NY(144), 0.5f, 0, 0, 1, 1}, {NX(240), NY(144), 0.5f, 0, 0, 1, 1},
                    {NX(240), NY(240), 0.5f, 0, 0, 1, 1}, {NX(144), NY(240), 0.5f, 0, 0, 1, 1},
                };
                /* u16: red = CW (0,1,2, 0,2,3), green = CCW (4,6,5, 4,7,6) -> green must be culled! */
                uint16_t idx16[12] = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6};
                /* u32: blue with base_vertex=8, CCW (0,2,1, 0,3,2) -> front when front_ccw=true! */
                uint32_t idx32[6] = {0, 2, 1, 0, 3, 2};

                struct mf_bo *vbo = mf_bo_create(&dev, sizeof(verts), "idx_vb");
                struct mf_bo *ib16 = mf_bo_create(&dev, 4096, "idx_u16");
                struct mf_bo *ib32 = mf_bo_create(&dev, 4096, "idx_u32");
                memcpy(vbo->map, verts, sizeof(verts));
                memcpy(ib16->map, idx16, sizeof(idx16));
                memcpy(ib32->map, idx32, sizeof(idx32));
                for (uint32_t i = 0; i < S * S; i++)
                    px3[i] = 0xdeadbeefu;

                struct mf_draw d_u16;
                memset(&d_u16, 0, sizeof(d_u16));
                d_u16.pipeline = &p3d;
                d_u16.vb.bo = vbo;
                d_u16.vb.stride = sizeof(struct v3d);
                d_u16.attr_offsets[0] = 0;
                d_u16.attr_offsets[1] = 12;
                d_u16.vp_w = (float)S;
                d_u16.vp_h = (float)S;
                d_u16.cull_mode = MF_CULL_BACK;
                d_u16.front_ccw = false;
                d_u16.index_bo = ib16;
                d_u16.index_type = MF_INDEX_U16;
                d_u16.index_buffer_size = sizeof(idx16);
                d_u16.first_vertex = 0;
                d_u16.vertex_count = 12;

                struct mf_draw d_u32 = d_u16;
                d_u32.front_ccw = true;
                d_u32.index_bo = ib32;
                d_u32.index_type = MF_INDEX_U32;
                d_u32.index_buffer_size = sizeof(idx32);
                d_u32.base_vertex = 8;
                d_u32.first_vertex = 0;
                d_u32.vertex_count = 6;

                struct mf_job j3;
                struct mf_submit_cl s3;
                ok = mf_job_begin(&dev, &j3, &fb3, MF_LOAD_CLEAR, bg3d) && mf_job_draw(&j3, &d_u16) &&
                     mf_job_draw(&j3, &d_u32) && mf_job_end(&j3, &s3);
                ok = ok && check_and_dump(&dev, "w7a_indexed", &j3, &s3);
                if (!ok) {
                    printf("FAIL     INDEXED_CULL: encode/validate failed\n");
                    failures++;
                } else if (submit_cl(&dev, &kio, "INDEXED_CULL", &s3) && !g_offline) {
                    struct cmp c3 = {0};
                    for (uint32_t y = 0; y < S; y++)
                        for (uint32_t x = 0; x < S; x++) {
                            uint32_t want = bg3d_px;
                            if (x >= 32 && x < 128 && y >= 32 && y < 128)
                                want = 0xffff0000u; /* red CW survived */
                            else if (x >= 144 && x < 240 && y >= 144 && y < 240)
                                want = 0xff0000ffu; /* blue CCW survived */
                            /* green CCW [144..240, 32..128] MUST be culled -> bg3d_px */
                            cmp_px(&c3, "indexed", x, y, px3[y * S + x], want, 0);
                        }
                    printf("         indexed_cull: %llu of %llu pixels wrong\n",
                           (unsigned long long)c3.mismatches, (unsigned long long)c3.checked);
                    printf("%s     INDEXED_CULL\n", c3.mismatches == 0 ? "PASS" : "FAIL");
                    failures += c3.mismatches != 0;
                } else if (!g_offline) {
                    printf("FAIL     INDEXED_CULL: submit failed\n");
                    failures++;
                }
                mf_job_destroy(&j3);
                mf_bo_destroy(&dev, ib32);
                mf_bo_destroy(&dev, ib16);
                mf_bo_destroy(&dev, vbo);
            }

            /* [10/11] MULTIPASS_ZS: UIF D24S8 store in pass 1 -> reload in pass 2 + STENCIL_CFG */
            printf(
                "\n[10/11] MULTIPASS_ZS 256x256: persistent UIF D24S8 store -> reload + STENCIL_CFG mask\n");
            {
                struct mf_bo *zs_bo =
                    mf_bo_create(&dev, mf_surface_uif_size_fmt(S, S, MF_FORMAT_D24S8), "zs_d24s8");
                struct mf_surface zs;
                mf_surface_init_uif(&zs, zs_bo, 0, S, S, MF_FORMAT_D24S8);

                struct v3d v1[6], v2[12];
                PUSH_QUAD_CW(v1, 0, 32, 32, 160, 160, 0.3f, 0.3f, 1, 0,
                             0); /* Pass 1 red blocker + stencil 0x55 */
                PUSH_QUAD_CW(v2, 0, 0, 0, 256, 256, 0.6f, 0.6f, 0, 0, 1); /* Pass 2 blue (blocked by z=0.3) */
                PUSH_QUAD_CW(v2, 6, 96, 96, 224, 224, 0.1f, 0.1f, 1, 1,
                             0); /* Pass 2 yellow (stencil==0x55 only) */
                struct mf_bo *vb1 = mf_bo_create(&dev, sizeof(v1), "mpzs_vb1");
                struct mf_bo *vb2 = mf_bo_create(&dev, sizeof(v2), "mpzs_vb2");
                memcpy(vb1->map, v1, sizeof(v1));
                memcpy(vb2->map, v2, sizeof(v2));
                for (uint32_t i = 0; i < S * S; i++)
                    px3[i] = 0xdeadbeefu;

                /* Pass 1 */
                struct mf_draw dp1;
                memset(&dp1, 0, sizeof(dp1));
                dp1.pipeline = &p3d;
                dp1.vb.bo = vb1;
                dp1.vb.stride = sizeof(struct v3d);
                dp1.attr_offsets[0] = 0;
                dp1.attr_offsets[1] = 12;
                dp1.vp_w = (float)S;
                dp1.vp_h = (float)S;
                dp1.depth_enable = true;
                dp1.depth_write = true;
                dp1.depth_func = MF_COMPARE_LESS;
                dp1.stencil_enable = true;
                dp1.stencil_front = (struct mf_stencil_face){.func = MF_COMPARE_ALWAYS,
                                                             .fail_op = MF_STENCIL_KEEP,
                                                             .depth_fail_op = MF_STENCIL_KEEP,
                                                             .pass_op = MF_STENCIL_REPLACE,
                                                             .compare_mask = 0xff,
                                                             .write_mask = 0xff,
                                                             .ref = 0x55};
                dp1.first_vertex = 0;
                dp1.vertex_count = 6;

                struct mf_job j1, j2;
                struct mf_submit_cl s1, s2;
                bool ok1 = mf_job_begin(&dev, &j1, &fb3, MF_LOAD_CLEAR, bg3d);
                if (ok1) mf_job_set_zs(&j1, &zs, MF_FORMAT_D24S8, MF_LOAD_CLEAR, true, 1.0f, 0);
                ok1 = ok1 && mf_job_draw(&j1, &dp1) && mf_job_end(&j1, &s1);
                ok1 = ok1 && check_and_dump(&dev, "w7a_mpzs1", &j1, &s1);

                /* Pass 2 */
                struct mf_draw dp2a;
                memset(&dp2a, 0, sizeof(dp2a));
                dp2a.pipeline = &p3d;
                dp2a.vb.bo = vb2;
                dp2a.vb.stride = sizeof(struct v3d);
                dp2a.attr_offsets[0] = 0;
                dp2a.attr_offsets[1] = 12;
                dp2a.vp_w = (float)S;
                dp2a.vp_h = (float)S;
                dp2a.depth_enable = true;
                dp2a.depth_write = false;
                dp2a.depth_func = MF_COMPARE_LESS;
                dp2a.first_vertex = 0;
                dp2a.vertex_count = 6;

                struct mf_draw dp2b = dp2a;
                dp2b.depth_func = MF_COMPARE_ALWAYS;
                dp2b.stencil_enable = true;
                dp2b.stencil_front = (struct mf_stencil_face){.func = MF_COMPARE_EQUAL,
                                                              .fail_op = MF_STENCIL_KEEP,
                                                              .depth_fail_op = MF_STENCIL_KEEP,
                                                              .pass_op = MF_STENCIL_KEEP,
                                                              .compare_mask = 0xff,
                                                              .write_mask = 0x00,
                                                              .ref = 0x55};
                dp2b.first_vertex = 6;
                dp2b.vertex_count = 6;

                bool ok2 = mf_job_begin(&dev, &j2, &fb3, MF_LOAD_LOAD, NULL);
                if (ok2) mf_job_set_zs(&j2, &zs, MF_FORMAT_D24S8, MF_LOAD_LOAD, false, 1.0f, 0);
                ok2 = ok2 && mf_job_draw(&j2, &dp2a) && mf_job_draw(&j2, &dp2b) && mf_job_end(&j2, &s2);
                ok2 = ok2 && check_and_dump(&dev, "w7a_mpzs2", &j2, &s2);

                if (!ok1 || !ok2) {
                    printf("FAIL     MULTIPASS_ZS: encode/validate failed\n");
                    failures++;
                } else if (submit_cl(&dev, &kio, "MULTIPASS_ZS_1", &s1) &&
                           submit_cl(&dev, &kio, "MULTIPASS_ZS_2", &s2) && !g_offline) {
                    struct cmp c3 = {0};
                    for (uint32_t y = 0; y < S; y++)
                        for (uint32_t x = 0; x < S; x++) {
                            bool in_p1 = x >= 32 && x < 160 && y >= 32 && y < 160;
                            bool in_st = x >= 96 && x < 224 && y >= 96 && y < 224;
                            uint32_t want = in_p1 ? (in_st ? 0xffffff00u : 0xffff0000u) : 0xff0000ffu;
                            cmp_px(&c3, "mpzs", x, y, px3[y * S + x], want, 0);
                        }
                    printf("         multipass_zs: %llu of %llu pixels wrong\n",
                           (unsigned long long)c3.mismatches, (unsigned long long)c3.checked);
                    printf("%s     MULTIPASS_ZS\n", c3.mismatches == 0 ? "PASS" : "FAIL");
                    failures += c3.mismatches != 0;
                } else if (!g_offline) {
                    printf("FAIL     MULTIPASS_ZS: submit failed\n");
                    failures++;
                }
                mf_job_destroy(&j2);
                mf_job_destroy(&j1);
                mf_bo_destroy(&dev, vb2);
                mf_bo_destroy(&dev, vb1);
                mf_bo_destroy(&dev, zs_bo);
            }

            /* [11/11] DEPTH_ONLY_SHADOW: depth-only UIF D32F pass -> TMU depth sample in pass 2 */
            printf("\n[11/11] DEPTH_ONLY_SHADOW 256x256: depth-only UIF D32F pass -> TMU DEPTH_COMP32F "
                   "sample\n");
            {
                struct mf_render_pipeline p_donly, p_dsamp;
                bool ok_d = mf_pipeline_compile_3d(&dev, make_vs_3d(&dev), make_fs_depth_only(&dev), 2,
                                                   comps3d, false, false, true, 0, &p_donly, stdout) &&
                            mf_pipeline_compile_3d(&dev, make_vs(&dev), make_fs_sample_depth(&dev), 2, comps,
                                                   false, false, false, 1u, &p_dsamp, stdout);
                if (!ok_d) {
                    printf("FAIL     DEPTH_ONLY_SHADOW: pipeline compile failed\n");
                    failures++;
                } else {
                    struct mf_bo *d_bo =
                        mf_bo_create(&dev, mf_surface_uif_size_fmt(S, S, MF_FORMAT_D32F), "shadow_d32f");
                    struct mf_surface dsurf;
                    mf_surface_init_uif(&dsurf, d_bo, 0, S, S, MF_FORMAT_D32F);

                    struct v3d vsh[6];
                    PUSH_QUAD_CW(vsh, 0, 64, 64, 192, 192, 0.25f, 0.25f, 1, 1, 1);
                    struct mf_bo *vb_sh = mf_bo_create(&dev, sizeof(vsh), "shadow_vb");
                    memcpy(vb_sh->map, vsh, sizeof(vsh));

                    const float fsq[6][4] = {
                        {-1, 1, 0, 0}, {1, 1, 1, 0},  {-1, -1, 0, 1},
                        {1, 1, 1, 0},  {1, -1, 1, 1}, {-1, -1, 0, 1},
                    };
                    struct mf_bo *vb_fsq = mf_bo_create(&dev, sizeof(fsq), "fsq_vb");
                    memcpy(vb_fsq->map, fsq, sizeof(fsq));
                    for (uint32_t i = 0; i < S * S; i++)
                        px3[i] = 0xdeadbeefu;

                    struct mf_draw dsh;
                    memset(&dsh, 0, sizeof(dsh));
                    dsh.pipeline = &p_donly;
                    dsh.vb.bo = vb_sh;
                    dsh.vb.stride = sizeof(struct v3d);
                    dsh.attr_offsets[0] = 0;
                    dsh.attr_offsets[1] = 12;
                    dsh.vp_w = (float)S;
                    dsh.vp_h = (float)S;
                    dsh.depth_enable = true;
                    dsh.depth_write = true;
                    dsh.depth_func = MF_COMPARE_LESS;
                    dsh.first_vertex = 0;
                    dsh.vertex_count = 6;

                    struct mf_job j1, j2;
                    struct mf_submit_cl s1, s2;
                    bool ok1 =
                        mf_job_begin_depth_only(&dev, &j1, NULL, &dsurf, MF_LOAD_CLEAR, true, 1.0f, 0) &&
                        mf_job_draw(&j1, &dsh) && mf_job_end(&j1, &s1);
                    ok1 = ok1 && check_and_dump(&dev, "w7a_shadow1", &j1, &s1);

                    struct mf_draw dsamp;
                    memset(&dsamp, 0, sizeof(dsamp));
                    dsamp.pipeline = &p_dsamp;
                    dsamp.vb.bo = vb_fsq;
                    dsamp.vb.stride = 16;
                    dsamp.attr_offsets[0] = 0;
                    dsamp.attr_offsets[1] = 8;
                    dsamp.vp_w = (float)S;
                    dsamp.vp_h = (float)S;
                    dsamp.num_textures = 1;
                    dsamp.textures[0].surface = &dsurf;
                    dsamp.textures[0].linear_filter = false;
                    dsamp.textures[0].clamp_to_edge = true;
                    dsamp.first_vertex = 0;
                    dsamp.vertex_count = 6;

                    bool ok2 = mf_job_begin(&dev, &j2, &fb3, MF_LOAD_CLEAR, bg3d) &&
                               mf_job_draw(&j2, &dsamp) && mf_job_end(&j2, &s2);
                    ok2 = ok2 && check_and_dump(&dev, "w7a_shadow2", &j2, &s2);

                    if (!ok1 || !ok2) {
                        printf("FAIL     DEPTH_ONLY_SHADOW: encode/validate failed\n");
                        failures++;
                    } else if (submit_cl(&dev, &kio, "SHADOW_1", &s1) &&
                               submit_cl(&dev, &kio, "SHADOW_2", &s2) && !g_offline) {
                        struct cmp c3 = {0};
                        for (uint32_t y = 0; y < S; y++)
                            for (uint32_t x = 0; x < S; x++) {
                                bool in = x >= 64 && x < 192 && y >= 64 && y < 192;
                                uint32_t want = in ? 0xff404040u : 0xffffffffu; /* 0.25*255=64, 1.0*255=255 */
                                cmp_px(&c3, "shadow", x, y, px3[y * S + x], want, 1);
                            }
                        printf("         depth_only_shadow: %llu of %llu pixels off by >1 (max diff %u)\n",
                               (unsigned long long)c3.mismatches, (unsigned long long)c3.checked,
                               c3.max_diff);
                        printf("%s     DEPTH_ONLY_SHADOW\n", c3.mismatches == 0 ? "PASS" : "FAIL");
                        failures += c3.mismatches != 0;
                    } else if (!g_offline) {
                        printf("FAIL     DEPTH_ONLY_SHADOW: submit failed\n");
                        failures++;
                    }
                    mf_job_destroy(&j2);
                    mf_job_destroy(&j1);
                    mf_bo_destroy(&dev, vb_fsq);
                    mf_bo_destroy(&dev, vb_sh);
                    mf_bo_destroy(&dev, d_bo);
                    mf_pipeline_destroy(&dev, &p_dsamp);
                    mf_pipeline_destroy(&dev, &p_donly);
                }
            }

#undef PUSH_QUAD_CW
#undef NX
#undef NY
            mf_pipeline_destroy(&dev, &p3d);
        }
        mf_bo_destroy(&dev, fb3_bo);
    }

    /* ---------------- jobs 12..13: Wave 7B V3D 7.1 Hardware Compute (CSD) ---------------- *
    * 12  CSD_VECADD          4096-thread FP32 SAXPY (SSBO0 * UBO0 + SSBO1 -> SSBO2)
    * 13  CSD_SHARED_BARRIER  1024-thread workgroup shared memory + SCOPE_WORKGROUP barrier */
    {
        printf("\n[12/13] CSD_VECADD 4096 threads (64 wg x 64): C[i] = A[i] * k + B[i] via SUBMIT_CSD\n");
        struct mf_compute_pipeline cp_add;
        if (!mf_compute_compile(&dev, make_cs_vecadd(&dev), 0, &cp_add, stdout)) {
            printf("FAIL     CSD_VECADD: compute shader compile failed\n");
            failures++;
        } else {
            const uint32_t N = 4096u;
            struct mf_bo *bo_a = mf_bo_create(&dev, N * 4, "csd_a");
            struct mf_bo *bo_b = mf_bo_create(&dev, N * 4, "csd_b");
            struct mf_bo *bo_c = mf_bo_create(&dev, N * 4, "csd_c");
            struct mf_bo *bo_u = mf_bo_create(&dev, 4096, "csd_u");
            float *fa = bo_a->map, *fb_ = bo_b->map, *fc = bo_c->map, *fu = bo_u->map;
            const float scale = 2.5f;
            fu[0] = scale;
            for (uint32_t i = 0; i < N; i++) {
                fa[i] = (float)(i % 97) * 0.25f - 10.0f;
                fb_[i] = (float)((i * 7) % 53) * 0.5f;
                fc[i] = -999.0f;
            }
            struct mf_compute_dispatch cd;
            memset(&cd, 0, sizeof(cd));
            cd.pipeline = &cp_add;
            cd.wg_x = N / 64;
            cd.wg_y = 1;
            cd.wg_z = 1;
            cd.ubo_bo[1] = bo_u;
            cd.ubo_size[1] = 16;
            cd.ssbo_bo[0] = bo_a;
            cd.ssbo_bo[1] = bo_b;
            cd.ssbo_bo[2] = bo_c;
            if (!g_offline) arm("CSD_VECADD");
            uint64_t t0 = now_ns();
            bool ok_c = mf_compute_run(&dev, &cd);
            uint64_t wall_us = (now_ns() - t0) / 1000;
            if (!g_offline) disarm();
            if (!ok_c) {
                printf("FAIL     CSD_VECADD: submit failed\n");
                failures++;
            } else if (!g_offline) {
                uint32_t wrong = 0;
                for (uint32_t i = 0; i < N; i++) {
                    float want = fa[i] * scale + fb_[i];
                    if (fabsf(fc[i] - want) > 1e-4f) {
                        if (wrong < 6) printf("         mismatch [%u]: got %f want %f\n", i, fc[i], want);
                        wrong++;
                    }
                }
                printf("         csd_vecadd: kernel %llu us, wall %llu us, %u of %u wrong\n",
                       (unsigned long long)kio.last_job_us, (unsigned long long)wall_us, wrong, N);
                printf("%s     CSD_VECADD\n", wrong == 0 ? "PASS" : "FAIL");
                failures += wrong != 0;
            } else {
                printf("         csd_vecadd encoded & submitted (offline)\n");
            }
            mf_bo_destroy(&dev, bo_u);
            mf_bo_destroy(&dev, bo_c);
            mf_bo_destroy(&dev, bo_b);
            mf_bo_destroy(&dev, bo_a);
            mf_compute_destroy(&dev, &cp_add);
        }

        printf("\n[13/13] CSD_SHARED_BARRIER 1024 threads (16 wg x 64): shared memory reverse + neighbor sum "
               "across barrier\n");
        struct mf_compute_pipeline cp_sh;
        if (!mf_compute_compile(&dev, make_cs_shared_barrier(&dev), 0, &cp_sh, stdout)) {
            printf("FAIL     CSD_SHARED_BARRIER: compute shader compile failed\n");
            failures++;
        } else {
            const uint32_t N = 1024u;
            struct mf_bo *bo_in = mf_bo_create(&dev, N * 4, "csd_sh_in");
            struct mf_bo *bo_out = mf_bo_create(&dev, N * 4, "csd_sh_out");
            uint32_t *in = bo_in->map, *out = bo_out->map;
            for (uint32_t i = 0; i < N; i++) {
                in[i] = i * 3u + 17u;
                out[i] = 0xdeadbeefu;
            }
            struct mf_compute_dispatch cd;
            memset(&cd, 0, sizeof(cd));
            cd.pipeline = &cp_sh;
            cd.wg_x = N / 64;
            cd.wg_y = 1;
            cd.wg_z = 1;
            cd.ssbo_bo[0] = bo_in;
            cd.ssbo_bo[1] = bo_out;
            if (!g_offline) arm("CSD_SHARED_BARRIER");
            uint64_t t0 = now_ns();
            bool ok_c = mf_compute_run(&dev, &cd);
            uint64_t wall_us = (now_ns() - t0) / 1000;
            if (!g_offline) disarm();
            if (!ok_c) {
                printf("FAIL     CSD_SHARED_BARRIER: submit failed\n");
                failures++;
            } else if (!g_offline) {
                uint32_t wrong = 0;
                for (uint32_t wg = 0; wg < N / 64; wg++) {
                    uint32_t base = wg * 64;
                    for (uint32_t l = 0; l < 64; l++) {
                        uint32_t v0 = in[base + (63 - l)];
                        uint32_t v1 = in[base + (63 - ((l + 1) & 63))];
                        uint32_t want = v0 + v1;
                        if (out[base + l] != want) {
                            if (wrong < 6)
                                printf("         mismatch [%u]: got %u want %u\n", base + l, out[base + l],
                                       want);
                            wrong++;
                        }
                    }
                }
                printf("         csd_shared: shared_size=%u B/wg, kernel %llu us, wall %llu us, %u of %u "
                       "wrong\n",
                       cp_sh.shared_size, (unsigned long long)kio.last_job_us, (unsigned long long)wall_us,
                       wrong, N);
                printf("%s     CSD_SHARED_BARRIER\n", wrong == 0 ? "PASS" : "FAIL");
                failures += wrong != 0;
            } else {
                printf("         csd_shared encoded & submitted (offline, shared_size=%u B/wg)\n",
                       cp_sh.shared_size);
            }
            mf_bo_destroy(&dev, bo_out);
            mf_bo_destroy(&dev, bo_in);
            mf_compute_destroy(&dev, &cp_sh);
        }
    }

    mf_pipeline_destroy(&dev, &pipe);
    mf_bo_destroy(&dev, vb);
    mf_bo_destroy(&dev, uif_bo);
    mf_bo_destroy(&dev, lin_bo);
    mf_bo_destroy(&dev, fb_bo);
    mf_device_finish(&dev);
    if (!g_offline) {
        struct mf_iokit_devinfo after;
        size_t sz = sizeof(after);
        if (IOConnectCallStructMethod(kio.conn, 0, NULL, 0, &after, &sz) == KERN_SUCCESS)
            printf("\nkernel job counters: cl %llu -> %llu, tfu %llu -> %llu; BOs still held: %u\n",
                   (unsigned long long)kio.info.cl_jobs, (unsigned long long)after.cl_jobs,
                   (unsigned long long)kio.info.tfu_jobs, (unsigned long long)after.tfu_jobs, kio.live_bos);
        mf_iokit_close(&kio);
    }
    if (g_offline)
        printf("\nOFFLINE: all jobs encoded and validated%s; nothing was executed\n",
               failures ? " WITH ERRORS" : "");
    else
        printf("\n%s: %d job(s) failed\n", failures ? "RESULT FAIL" : "RESULT PASS", failures);
    return failures ? 1 : 0;
}
