/* What a kernel computes, without a GPU: mfcs translates and lowers the kernels of air-unit/grid_size.ll
 * for a dispatch, and each of its threads is run through the NIR that goes to the V3D compiler. The grid
 * cases expect what tests/pi/grid_size.m measures on Apple's GPUs. The fence cases (texture_fence.ll) read a
 * texel again after writing it; the V3D code must keep every one of those reads too. The mix cases (mix.ll) are
 * taken apart as the V3D compiler does it, which stops at a mix() that nothing took apart. The neighbour cases
 * (neighbours.ll) go through the passes with which the V3D compiler joins and splits loads. */
#include "nir.h"
#include "nir_constant_expressions.h"
#include "mfv3d.h"
#include "mfv3d_offline.h"
#include "broadcom/compiler/v3d_compiler.h"
#include "broadcom/qpu/qpu_instr.h"

static nir_shader *lowered; /* the last variant, as handed to the V3D compiler */

static bool keep_and_compile(struct mf_device *dev, nir_shader *s, uint32_t tex32,
                             struct mf_compute_pipeline *out, FILE *log)
{
   ralloc_free(lowered);
   lowered = nir_shader_clone(NULL, s);
   NIR_PASS(_, lowered, nir_lower_vars_to_ssa);
   nir_index_ssa_defs(nir_shader_get_entrypoint(lowered));
   return mf_compute_compile(dev, s, tex32, out, log);
}
#define mf_compute_compile keep_and_compile
#include "mfcs.c"
#undef mf_compute_compile

typedef nir_const_value value[NIR_MAX_VEC_COMPONENTS];

struct thread {
   uint32_t group[3], groups[3], local[3];
   uint8_t *memory[64];
   uint64_t size[64]; /* 0: not checked */
   value *defs;
   const nir_block *from;
   unsigned param_loads;
};

static struct mf_offline gpu;
static unsigned mixes; /* mix() left in the last variant */
static int failed;

static void fail(const char *kernel, const char *what)
{
   fprintf(stderr, "FAIL %s: %s\n", kernel, what);
   failed = 1;
}

static uint32_t word(const struct thread *t, nir_src src, unsigned c)
{
   return t->defs[src.ssa->index][c].u32;
}

static void set3(nir_const_value *v, const uint32_t *w)
{
   for (unsigned i = 0; i < 3; ++i) v[i].u32 = w[i];
}

static void bind(struct thread *t, unsigned slot, const struct mf_bo *bo)
{
   t->memory[slot] = bo ? bo->map : NULL;
   t->size[slot] = bo ? bo->size : 0;
}

/* The address in a buffer; what the shader reads or writes there has to lie inside. */
static uint8_t *inside(const struct thread *t, uint32_t slot, uint32_t offset, unsigned bytes)
{
   if (t->size[slot] && (uint64_t)offset + bytes > t->size[slot]) {
      fprintf(stderr, "FAIL %u bytes at offset %u of buffer %u, which has %llu\n", bytes, offset, slot,
              (unsigned long long)t->size[slot]);
      exit(1);
   }
   return t->memory[slot] + offset;
}

static void run_intrinsic(struct thread *t, const nir_intrinsic_instr *in)
{
   const uint16_t *size = lowered->info.workgroup_size;
   nir_const_value *v = nir_intrinsic_infos[in->intrinsic].has_dest ? t->defs[in->def.index] : NULL;
   switch (in->intrinsic) {
   case nir_intrinsic_load_workgroup_id: set3(v, t->group); break;
   case nir_intrinsic_load_num_workgroups: set3(v, t->groups); break;
   case nir_intrinsic_load_workgroup_size:
      for (unsigned i = 0; i < 3; ++i) v[i].u32 = size[i];
      break;
   case nir_intrinsic_load_local_invocation_id: set3(v, t->local); break;
   case nir_intrinsic_load_local_invocation_index:
      v[0].u32 = (t->local[2] * size[1] + t->local[1]) * size[0] + t->local[0];
      break;
   case nir_intrinsic_load_global_invocation_id:
      for (unsigned i = 0; i < 3; ++i) v[i].u32 = t->group[i] * size[i] + t->local[i];
      break;
   case nir_intrinsic_load_ubo: {
      const uint32_t slot = word(t, in->src[0], 0);
      const uint8_t *from = slot == MFCS_PARAM_UBO ? g_scratch->map : t->memory[slot];
      t->param_loads += slot == MFCS_PARAM_UBO;
      for (unsigned i = 0; i < in->def.num_components; ++i)
         memcpy(&v[i].u32, from + word(t, in->src[1], 0) + 4 * i, 4);
      break;
   }
   case nir_intrinsic_load_ssbo: {
      const unsigned bytes = in->def.bit_size / 8, n = in->def.num_components;
      const uint8_t *from = inside(t, word(t, in->src[0], 0), word(t, in->src[1], 0), n * bytes);
      for (unsigned i = 0; i < n; ++i) memcpy(&v[i], from + bytes * i, bytes);
      break;
   }
   case nir_intrinsic_store_ssbo: {
      const unsigned bytes = in->src[0].ssa->bit_size / 8, n = in->src[0].ssa->num_components;
      uint8_t *to = inside(t, word(t, in->src[1], 0), word(t, in->src[2], 0), n * bytes);
      for (unsigned i = 0; i < n; ++i)
         if (nir_intrinsic_write_mask(in) >> i & 1) memcpy(to + bytes * i, &t->defs[in->src[0].ssa->index][i], bytes);
      break;
   }
   default:
      fprintf(stderr, "cannot run %s\n", nir_intrinsic_infos[in->intrinsic].name);
      exit(1);
   }
}

static void run_alu(struct thread *t, const nir_alu_instr *alu)
{
   nir_const_value from[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS], *src[NIR_ALU_MAX_INPUTS];
   unsigned bits = nir_op_infos[alu->op].output_size || nir_alu_type_get_type_size(nir_op_infos[alu->op].output_type)
                      ? 0 : alu->def.bit_size;
   for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; ++i) {
      if (!bits && !nir_alu_type_get_type_size(nir_op_infos[alu->op].input_types[i]))
         bits = alu->src[i].src.ssa->bit_size;
      for (unsigned c = 0; c < nir_ssa_alu_instr_src_components(alu, i); ++c)
         from[i][c] = t->defs[alu->src[i].src.ssa->index][alu->src[i].swizzle[c]];
      src[i] = from[i];
   }
   nir_eval_const_opcode(alu->op, t->defs[alu->def.index], NULL, alu->def.num_components, bits ? bits : 32, src, 0);
}

enum { RAN_ON = -1 };
static int run_list(struct thread *t, struct exec_list *list);

/* RAN_ON: the end was reached */
static int run_block(struct thread *t, nir_block *block)
{
   value next[16];
   unsigned n = 0;
   nir_foreach_phi(phi, block) {
      assert(n < 16);
      memcpy(next[n++], t->defs[nir_phi_get_src_from_block(phi, (nir_block *)t->from)->src.ssa->index], sizeof(value));
   }
   n = 0;
   nir_foreach_phi(phi, block) memcpy(t->defs[phi->def.index], next[n++], sizeof(value));
   t->from = block;
   nir_foreach_instr(instr, block) {
      switch (instr->type) {
      case nir_instr_type_phi: case nir_instr_type_undef: case nir_instr_type_deref: break;
      case nir_instr_type_load_const: {
         const nir_load_const_instr *k = nir_instr_as_load_const(instr);
         memcpy(t->defs[k->def.index], k->value, k->def.num_components * sizeof(k->value[0]));
         break;
      }
      case nir_instr_type_alu: run_alu(t, nir_instr_as_alu(instr)); break;
      case nir_instr_type_intrinsic: run_intrinsic(t, nir_instr_as_intrinsic(instr)); break;
      case nir_instr_type_jump: return nir_instr_as_jump(instr)->type;
      default: fprintf(stderr, "cannot run instruction type %u\n", instr->type); exit(1);
      }
   }
   return RAN_ON;
}

static int run_list(struct thread *t, struct exec_list *list)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      int jump = RAN_ON;
      if (node->type == nir_cf_node_block) {
         jump = run_block(t, nir_cf_node_as_block(node));
      } else if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         jump = run_list(t, t->defs[nif->condition.ssa->index][0].b ? &nif->then_list : &nif->else_list);
      } else {
         do jump = run_list(t, &nir_cf_node_as_loop(node)->body);
         while (jump == RAN_ON || jump == nir_jump_continue);
         jump = jump == nir_jump_break ? RAN_ON : jump;
      }
      if (jump != RAN_ON) return jump;
   }
   return RAN_ON;
}

/* Runs every thread of the dispatch; returns the parameter block loads of one thread. */
static unsigned run_threads(const uint32_t groups[3], struct mf_bo *const buffers[3], struct mf_bo *texture)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(lowered);
   const uint16_t *size = lowered->info.workgroup_size;
   struct thread t = { .defs = calloc(impl->ssa_alloc, sizeof(value)) };
   memcpy(t.groups, groups, sizeof(t.groups));
   for (unsigned i = 0; i < 3; ++i) bind(&t, i, buffers[i]);
   bind(&t, MFCS_TEX_SSBO_BASE, texture);
   const uint32_t threads = size[0] * size[1] * size[2];
   for (uint32_t g = 0; g < groups[0] * groups[1] * groups[2]; ++g)
      for (uint32_t i = 0; i < threads; ++i) {
         const uint32_t group[3] = { g % groups[0], g / groups[0] % groups[1], g / groups[0] / groups[1] };
         const uint32_t local[3] = { i % size[0], i / size[0] % size[1], i / size[0] / size[1] };
         memcpy(t.group, group, sizeof(group));
         memcpy(t.local, local, sizeof(local));
         t.param_loads = 0;
         run_list(&t, &impl->body);
      }
   free(t.defs);
   return t.param_loads;
}

static void *read_module(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f) { perror(path); exit(1); }
   void *bytes = malloc(1 << 16);
   *size = fread(bytes, 1, 1 << 16, f);
   fclose(f);
   return bytes;
}

static struct mfcs_pipeline *pipeline(const char *module, const char *kernel)
{
   char err[512] = "";
   size_t size;
   void *bytes = read_module(module, &size);
   struct mfcs_pipeline *p = mfcs_pipeline_create(bytes, size, kernel, NULL, err, sizeof(err));
   free(bytes);
   if (!p) fail(kernel, err);
   return p;
}

enum { SIDE = 64, UNWRITTEN = 0xeeeeeeee };

/* amount: threads (dispatchThreads:) or threadgroups */
static void check_grid(const char *kernel, bool threads, const uint32_t amount[3], const uint32_t tg[3])
{
   struct mfcs_pipeline *p = pipeline("grid_size.bc", kernel);
   if (!p) return;
   struct mf_bo *out = mf_bo_create(&g_dev, SIDE * SIDE * 4 * 16, "out");
   memset(out->map, 0xee, out->size);
   struct mfcs_bindings b = { .buffers[0] = { .handle = out->handle, .va = out->offset, .size = out->size } };
   uint32_t grid[3], groups[3], hw[3];
   for (unsigned i = 0; i < 3; ++i) {
      grid[i] = threads ? amount[i] : amount[i] * tg[i];
      groups[i] = DIV_ROUND_UP(grid[i], tg[i]);
   }
   char err[512] = "", what[160];
   gpu.csd_count = 0;
   if (!mfcs_dispatch(p, &b, groups, tg, threads ? grid : NULL, err, sizeof(err))) {
      fail(kernel, err);
      return;
   }
   /* a large group runs as one workgroup of 256 (coarsened) or as several smaller ones */
   const uint16_t *size = lowered->info.workgroup_size;
   const bool whole = tg[0] * tg[1] * tg[2] > 256 && !p->retile_ok;
   for (unsigned i = 0; i < 3; ++i) hw[i] = whole ? groups[i] : groups[i] * tg[i] / size[i];
   const unsigned loads = run_threads(hw, (struct mf_bo *[3]){ out }, NULL);
   if (!threads && strcmp(kernel, "grid") && loads) fail(kernel, "reads the dispatch's size without a need");
   unsigned bad = 0;
   uint32_t got[3] = {0}, want[3] = {0};
   for (uint32_t z = 0; z < 4; ++z) for (uint32_t y = 0; y < SIDE; ++y) for (uint32_t x = 0; x < SIDE; ++x) {
      const uint32_t at[3] = { x, y, z };
      const uint32_t *v = (const uint32_t *)out->map + ((z * SIDE + y) * SIDE + x) * 4;
      uint32_t w[3] = { UNWRITTEN, UNWRITTEN, UNWRITTEN }, last[3];
      for (unsigned i = 0; i < 3; ++i) last[i] = MIN2(tg[i], grid[i] - at[i] / tg[i] * tg[i]);
      if (x < grid[0] && y < grid[1] && z < grid[2]) {
         if (!strcmp(kernel, "index"))
            w[0] = (z % tg[2] * last[1] + y % tg[1]) * last[0] + x % tg[0];
         else
            memcpy(w, !strcmp(kernel, "grid") ? grid : !strcmp(kernel, "group") ? last : tg, sizeof(w));
      }
      if (memcmp(v, w, sizeof(w)) && !bad++) {
         memcpy(got, v, sizeof(got));
         memcpy(want, w, sizeof(want));
      }
   }
   if (bad) {
      snprintf(what, sizeof(what), "%s %ux%ux%u in %ux%ux%u: %u threads wrong, first %u %u %u, want %u %u %u",
               threads ? "threads" : "groups", amount[0], amount[1], amount[2], tg[0], tg[1], tg[2], bad,
               got[0], got[1], got[2], want[0], want[1], want[2]);
      fail(kernel, what);
   }
   mf_bo_destroy(&g_dev, out);
   mfcs_pipeline_destroy(p);
}

/* TMU accesses of the last variant's V3D code */
static unsigned tmu_accesses(const struct mfcs_pipeline *p)
{
   const struct mf_shader *cs = &p->variants->cp.cs;
   const uint64_t *code = (const uint64_t *)((const uint8_t *)cs->bo->map + cs->code_offset);
   unsigned n = 0;
   for (unsigned i = 0; i < cs->qpu_count; ++i) {
      struct v3d_qpu_instr op;
      if (!v3d_qpu_instr_unpack(g_dev.devinfo, code[i], &op)) return 0;
      if (op.type != V3D_QPU_INSTR_TYPE_ALU) continue;
      n += op.alu.add.op != V3D_QPU_A_NOP && op.alu.add.magic_write &&
           (op.alu.add.waddr == V3D_QPU_WADDR_TMUA || op.alu.add.waddr == V3D_QPU_WADDR_TMUAU);
      n += op.alu.mul.op != V3D_QPU_M_NOP && op.alu.mul.magic_write &&
           (op.alu.mul.waddr == V3D_QPU_WADDR_TMUA || op.alu.mul.waddr == V3D_QPU_WADDR_TMUAU);
   }
   return n;
}

static void check_fence(const char *kernel, uint32_t scale, uint32_t add, unsigned accesses)
{
   struct mfcs_pipeline *p = pipeline("texture_fence.bc", kernel);
   if (!p) return;
   struct mf_bo *texture = mf_bo_create(&g_dev, 4096, "texture"), *w = mf_bo_create(&g_dev, 4096, "w");
   uint32_t *texel = texture->map;
   for (uint32_t i = 0; i < 64; ++i) texel[i] = i + 1;
   memcpy(w->map, (const uint32_t[]){ 3, 5, 7, 9 }, 16);
   const uint32_t groups[3] = { 1, 1, 1 }, tg[3] = { 8, 8, 1 };
   struct mfcs_bindings b = {
      .buffers[1] = { .handle = w->handle, .va = w->offset, .size = w->size },
      .textures[0] = { .handle = texture->handle, .va = texture->offset, .width = 8, .height = 8, .pitch = 32,
                       .pixel_format = 53 /* R32Uint */ },
   };
   char err[512] = "";
   if (!mfcs_dispatch(p, &b, groups, tg, NULL, err, sizeof(err))) {
      fail(kernel, err);
      return;
   }
   run_threads(groups, (struct mf_bo *[3]){ NULL, w }, texture);
   unsigned bad = 0;
   for (uint32_t i = 0; i < 64; ++i) bad += texel[i] != (i + 1) * scale + add;
   if (bad) {
      snprintf(err, sizeof(err), "%u texels wrong, the first is %u, want %u", bad, texel[0], scale + add);
      fail(kernel, err);
   }
   const unsigned n = tmu_accesses(p);
   if (n != accesses) {
      snprintf(err, sizeof(err), "%u memory accesses in the V3D code, want %u", n, accesses);
      fail(kernel, err);
   }
   mf_bo_destroy(&g_dev, texture);
   mf_bo_destroy(&g_dev, w);
   mfcs_pipeline_destroy(p);
}

/* the levels of a texture the kernel only writes, for one level and for all four of an 8 x 8 texture */
static void check_written_levels(void)
{
   for (unsigned levels = 1; levels < 5; levels += 3) {
      struct mfcs_pipeline *p = pipeline("texture_fence.bc", "written_levels");
      if (!p) return;
      struct mf_bo *texture = mf_bo_create(&g_dev, 4096, "texture");
      const uint32_t *texel = texture->map, groups[3] = { 1, 1, 1 }, tg[3] = { 8, 8, 1 };
      struct mfcs_bindings b = { .textures[0] = { .handle = texture->handle, .va = texture->offset, .width = 8,
                                                  .height = 8, .pitch = 32, .pixel_format = 53 /* R32Uint */,
                                                  .levels = levels, .level_offset = { 0, 256, 320, 336 },
                                                  .level_pitch = { 32, 16, 8, 4 } } };
      char err[512] = "";
      if (!mfcs_dispatch(p, &b, groups, tg, NULL, err, sizeof(err))) {
         fail("written_levels", err);
         return;
      }
      run_threads(groups, (struct mf_bo *[3]){ NULL }, texture);
      for (uint32_t i = 0; i < 64; ++i) {
         if (texel[i] == levels * 100 + 8) continue;
         snprintf(err, sizeof(err), "texel %u is %u, want %u", i, texel[i], levels * 100 + 8);
         fail("written_levels", err);
         break;
      }
      mf_bo_destroy(&g_dev, texture);
      mfcs_pipeline_destroy(p);
   }
}

static bool count_mix(nir_builder *b, nir_alu_instr *alu, void *n)
{
   (void)b;
   *(unsigned *)n += alu->op == nir_op_flrp;
   return false;
}

/* a and b in -8..8, the factor in -0.5..1.5 with 0 and 1 among them; all of them exact as halves */
static float mix_input(unsigned thread, unsigned which, unsigned c)
{
   const unsigned n = (thread * 12 + which * 4 + c) * 2654435761u >> 16;
   return which == 2 ? (float)(n % 33) / 16 - 0.5f : (float)(n % 257) / 16 - 8;
}

static void check_mix(const char *kernel, float step)
{
   enum { THREADS = 64 };
   struct mfcs_pipeline *p = pipeline("mix.bc", kernel);
   if (!p) return;
   struct mf_bo *out = mf_bo_create(&g_dev, THREADS * 64, "out"), *in = mf_bo_create(&g_dev, THREADS * 48, "in");
   float *from = in->map;
   const float *got = out->map;
   for (unsigned i = 0; i < THREADS * 12; ++i) from[i] = mix_input(i / 12, i / 4 % 3, i % 4);
   memset(out->map, 0xee, out->size);
   const uint32_t groups[3] = { 1, 1, 1 }, tg[3] = { THREADS, 1, 1 };
   struct mfcs_bindings b = { .buffers[0] = { .handle = out->handle, .va = out->offset, .size = out->size },
                              .buffers[1] = { .handle = in->handle, .va = in->offset, .size = in->size } };
   char err[512] = "";
   if (!mfcs_dispatch(p, &b, groups, tg, NULL, err, sizeof(err))) {
      fail(kernel, err);
      return;
   }
   const nir_shader_compiler_options *o = lowered->options;
   mixes = 0;
   nir_shader_alu_pass(lowered, count_mix, nir_metadata_all, &mixes);
   if (!mixes) fail(kernel, "has no mix() to take apart");
   NIR_PASS(_, lowered, nir_lower_flrp, (o->lower_flrp16 ? 16 : 0) | (o->lower_flrp32 ? 32 : 0), false);
   nir_index_ssa_defs(nir_shader_get_entrypoint(lowered));
   mixes = 0;
   nir_shader_alu_pass(lowered, count_mix, nir_metadata_all, &mixes);
   if (mixes) fail(kernel, "a mix() is left");
   run_threads(groups, (struct mf_bo *[3]){ out, in }, NULL);
   unsigned bad = 0;
   for (unsigned i = 0; i < THREADS * 16; ++i) {
      const unsigned row = i / 4 % 4, c = i % 4, at = i / 16 * 12;
      if (row == 3 && c > 1) continue;
      const float t = row == 2 || (row == 3 && c) ? 0.3125f : row == 3 ? from[at + 9] : from[at + 8 + (row ? 0 : c)];
      const float want = from[at + c] + (from[at + 4 + c] - from[at + c]) * t;
      if (!(fabsf(got[i] - want) <= step * 16) && !bad++)
         snprintf(err, sizeof(err), "mix(%g, %g, %g) is %g, want %g", from[at + c], from[at + 4 + c], t, got[i], want);
   }
   if (bad) fail(kernel, err);
   mf_bo_destroy(&g_dev, out);
   mf_bo_destroy(&g_dev, in);
   mfcs_pipeline_destroy(p);
}

static bool count_access(nir_builder *b, nir_intrinsic_instr *in, void *n)
{
   (void)b;
   *(unsigned *)n += in->intrinsic == nir_intrinsic_load_ssbo || in->intrinsic == nir_intrinsic_store_ssbo;
   return false;
}

/* The loads are joined and split in the V3D compiler, after the NIR that is kept: its passes, in its order. */
static void join_and_split(void)
{
   static const struct v3d_key key;
   struct v3d_compile *c = rzalloc(NULL, struct v3d_compile);
   c->devinfo = g_dev.devinfo;
   c->key = (struct v3d_key *)&key;
   c->s = lowered;
   v3d_optimize_nir(c, lowered);
   NIR_PASS(_, lowered, v3d_nir_lower_load_store_bitsize);
   NIR_PASS(_, lowered, nir_lower_pack);
   v3d_optimize_nir(c, lowered);
   ralloc_free(c);
   nir_index_ssa_defs(nir_shader_get_entrypoint(lowered));
}

/* Elements of bytes each, around the first ones of a buffer and around its last ones. In the word cases i is a
 * multiple of 4 and the last component holds i + 2 and i + 3. */
static void check_neighbours(const char *kernel, unsigned bytes, bool words, unsigned accesses)
{
   enum { THREADS = 64, BUFFER = 4096 };
   struct mfcs_pipeline *p = pipeline("neighbours.bc", kernel);
   if (!p) return;
   struct mf_bo *out = mf_bo_create(&g_dev, BUFFER, "out"), *in = mf_bo_create(&g_dev, BUFFER, "in"),
                *at = mf_bo_create(&g_dev, BUFFER, "at");
   const uint32_t count = BUFFER / bytes, step = words ? 4 : 1, last = words ? count / 4 - 1 : count - 2;
   uint32_t *index = at->map;
   for (unsigned i = 0; i < BUFFER; ++i) ((uint8_t *)in->map)[i] = i * 2654435761u >> 24;
   for (unsigned i = 0; i < THREADS; ++i) index[i] = i < THREADS / 2 ? 1 + i : last - (THREADS - 1 - i);
   memset(out->map, 0xee, out->size);
   const uint32_t groups[3] = { 1, 1, 1 }, tg[3] = { THREADS, 1, 1 };
   struct mfcs_bindings b = { .buffers[0] = { .handle = out->handle, .va = out->offset, .size = out->size },
                              .buffers[1] = { .handle = in->handle, .va = in->offset, .size = in->size },
                              .buffers[2] = { .handle = at->handle, .va = at->offset, .size = at->size } };
   char err[512] = "";
   if (!mfcs_dispatch(p, &b, groups, tg, NULL, err, sizeof(err))) {
      fail(kernel, err);
      return;
   }
   for (unsigned joined = 0; joined < 2; ++joined) {
      if (joined) join_and_split();
      memset(out->map, 0xee, out->size);
      run_threads(groups, (struct mf_bo *[3]){ out, in, at }, NULL);
      for (unsigned t = 0; t < THREADS; ++t) {
         const uint32_t i = index[t] * step, *got = (const uint32_t *)out->map + 4 * t;
         uint32_t e[5] = {0};
         for (unsigned k = 0; k < (words ? 5 : 3); ++k)
            memcpy(&e[k], (const uint8_t *)in->map + (i - 1 + k) * bytes, bytes);
         const uint32_t want[4] = { e[0], e[1], e[2], e[3] | e[4] << 16 };
         if (!memcmp(got, want, sizeof(want))) continue;
         snprintf(err, sizeof(err), "%s, around element %u of %u: %x %x %x %x, want %x %x %x %x",
                  joined ? "joined and split" : "as translated", i, count, got[0], got[1], got[2], got[3], want[0],
                  want[1], want[2], want[3]);
         fail(kernel, err);
         break;
      }
   }
   unsigned n = 0;
   nir_shader_intrinsics_pass(lowered, count_access, nir_metadata_all, &n);
   if (n != accesses || tmu_accesses(p) != n) {
      snprintf(err, sizeof(err), "%u memory accesses after the passes and %u in the V3D code, want %u", n,
               tmu_accesses(p), accesses);
      fail(kernel, err);
   }
   mf_bo_destroy(&g_dev, out);
   mf_bo_destroy(&g_dev, in);
   mf_bo_destroy(&g_dev, at);
   mfcs_pipeline_destroy(p);
}

int main(void)
{
   mf_offline_init(&gpu);
   if (!mfcs_init_backend(&mf_offline_ops, &gpu)) return 1;
   static const struct { bool threads; uint32_t amount[3], group[3]; } dispatches[] = {
      { true, { 10, 7, 1 }, { 4, 4, 1 } }, { true, { 9, 5, 3 }, { 4, 2, 2 } }, { true, { 3, 2, 1 }, { 8, 8, 1 } },
      { true, { 8, 8, 1 }, { 4, 4, 1 } }, { true, { 45, 21, 1 }, { 32, 16, 1 } },
      { false, { 3, 2, 1 }, { 4, 4, 1 } }, { false, { 2, 1, 1 }, { 32, 16, 1 } },
   };
   static const char *const kernels[] = { "grid", "group", "nominal", "index" };
   for (unsigned k = 0; k < ARRAY_SIZE(kernels); ++k)
      for (unsigned d = 0; d < ARRAY_SIZE(dispatches); ++d)
         check_grid(kernels[k], dispatches[d].threads, dispatches[d].amount, dispatches[d].group);
   check_fence("fence_twice", 3, 1, 4);
   check_fence("fence_loop", 3 * 5 * 7 * 9, 0, 8);
   check_written_levels();
   check_mix("mix_float", 0x1p-23f);
   check_mix("mix_half", 0x1p-10f);
   check_neighbours("index_byte", 1, false, 5);
   check_neighbours("index_short", 2, false, 5);
   check_neighbours("pointer_byte", 1, false, 5);
   check_neighbours("pointer_short", 2, false, 5);
   check_neighbours("word_byte", 1, true, 6); /* i and i + 1 are one load */
   check_neighbours("word_short", 2, true, 4); /* i to i + 3 are one load */
   ralloc_free(lowered);
   if (failed) return 1;
   puts("PASS kernel values: grid and threadgroup sizes and thread indices of even and uneven dispatches; "
        "reads after a texture fence; levels of a written texture; mix(); loads at i - 1, i and i + 1");
   return 0;
}
