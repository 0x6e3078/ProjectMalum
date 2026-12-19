/* Programmable blending without a GPU. Overlapping draws read their colour
 * attachment ([[color(0)]]) on BGR10_XR and RGBA16F targets, with a barrier
 * that splits the pass into two jobs, at 1 and 4 samples. Nothing runs, so
 * check what decides each draw's input: the fragment shader reads the tile
 * buffer after the scoreboard lock and before its write, and every job loads
 * the target from the address and format the job before stored it to. */
#include "mfcs.c"
#include "mfv3d_offline.h"
#include "broadcom/cle/v3d_decoder.h"
#include "broadcom/compiler/v3d_compiler.h"
#include "broadcom/qpu/qpu_disasm.h"

#define __gen_user_data void
#define __gen_address_type uint32_t
#define __gen_address_offset(reloc) (*(reloc))
#define __gen_emit_reloc(cl, reloc)
#define __gen_unpack_address(cl, s, e) (__gen_unpack_uint(cl, s, e) << (31 - (e - s)))
#include "broadcom/common/v3d_macros.h"
#include "broadcom/cle/v3dx_pack.h"

#define CHECK(x)                                                                                           \
   do {                                                                                                    \
      if (!(x)) {                                                                                          \
         fprintf(stderr, "%d: %s (%s)\n", __LINE__, #x, err);                                              \
         exit(1);                                                                                          \
      }                                                                                                    \
   } while (0)

static struct mf_offline gpu;
static struct v3d_spec *spec;
static char err[256];

/* Colour target 0 as one submitted job uses it. */
struct tile_op {
   uint32_t address, format, decimate;
};
struct job_record {
   bool msaa;
   uint32_t type, bpp, draws, nload, nstore;
   struct tile_op load, store[2];
};
static struct job_record jobs[8];
static uint32_t njobs;

static const uint8_t *va_ptr(uint32_t va, uint32_t len)
{
   for (uint32_t i = 0; i < gpu.bo_count; i++) {
      const struct mf_bo *b = gpu.bos[i];
      if (b->map && va >= b->offset && va - b->offset + (uint64_t)len <= b->size)
         return (const uint8_t *)b->map + (va - b->offset);
   }
   return NULL;
}

/* Walk a control list from start to end (or its END_OF_RENDERING), calling
 * fn on each packet. */
static void walk(uint32_t start, uint32_t end, void (*fn)(const uint8_t *, struct job_record *),
                 struct job_record *r)
{
   for (uint32_t addr = start; addr != end;) {
      const uint8_t *p = va_ptr(addr, 1);
      CHECK(p);
      struct v3d_group *grp = v3d_spec_find_instruction(spec, p);
      CHECK(grp);
      const int len = v3d_group_get_length(grp);
      CHECK(va_ptr(addr, len));
      fn(p, r);
      addr += len;
      if (*p == V3D71_END_OF_RENDERING_opcode) break;
   }
}

static uint32_t gtl_start, gtl_end;

static void tile_list_packet(const uint8_t *p, struct job_record *r)
{
   if (*p == V3D71_LOAD_TILE_BUFFER_GENERAL_opcode) {
      struct V3D71_LOAD_TILE_BUFFER_GENERAL op;
      V3D71_LOAD_TILE_BUFFER_GENERAL_unpack(p, &op);
      if (op.buffer_to_load != RENDER_TARGET_0) return;
      r->load = (struct tile_op){op.address, op.input_image_format, op.decimate_mode};
      r->nload++;
   } else if (*p == V3D71_STORE_TILE_BUFFER_GENERAL_opcode) {
      struct V3D71_STORE_TILE_BUFFER_GENERAL op;
      V3D71_STORE_TILE_BUFFER_GENERAL_unpack(p, &op);
      if (op.buffer_to_store != RENDER_TARGET_0) return;
      CHECK(r->nstore < 2);
      r->store[r->nstore++] = (struct tile_op){op.address, op.output_image_format, op.decimate_mode};
   }
}

static void render_packet(const uint8_t *p, struct job_record *r)
{
   if (*p == V3D71_START_ADDRESS_OF_GENERIC_TILE_LIST_opcode) {
      struct V3D71_START_ADDRESS_OF_GENERIC_TILE_LIST g;
      V3D71_START_ADDRESS_OF_GENERIC_TILE_LIST_unpack(p, &g);
      gtl_start = g.start;
      gtl_end = g.end;
      return;
   }
   if (*p != V3D71_TILE_RENDERING_MODE_CFG_COMMON_opcode) return;
   /* The configurations share one opcode; the sub-id tells them apart. */
   uint8_t part1[V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1_length];
   const struct V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1 header = {
      V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1_header};
   V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1_pack(NULL, part1, &header);
   uint8_t common[V3D71_TILE_RENDERING_MODE_CFG_COMMON_length];
   const struct V3D71_TILE_RENDERING_MODE_CFG_COMMON common_header = {V3D71_TILE_RENDERING_MODE_CFG_COMMON_header};
   V3D71_TILE_RENDERING_MODE_CFG_COMMON_pack(NULL, common, &common_header);
   if ((p[1] & 7) == (common[1] & 7)) {
      struct V3D71_TILE_RENDERING_MODE_CFG_COMMON c;
      V3D71_TILE_RENDERING_MODE_CFG_COMMON_unpack(p, &c);
      r->msaa = c.multisample_mode_4x;
   } else if ((p[1] & 7) == (part1[1] & 7)) {
      struct V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1 rt;
      V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1_unpack(p, &rt);
      if (rt.render_target_number) return;
      r->type = rt.internal_type_and_clamping;
      r->bpp = rt.internal_bpp;
   }
}

static bool recording_submit_cl(void *ctx, const struct mf_submit_cl *s)
{
   CHECK(njobs < 8);
   struct job_record *r = &jobs[njobs++];
   memset(r, 0, sizeof(*r));
   struct mf_cl_stats st;
   CHECK(!mf_validate_submit(&g_dev, s, gpu.bos, gpu.bo_count, &st, stderr));
   r->draws = st.draws;
   gtl_start = gtl_end = 0;
   walk(s->rcl_start, s->rcl_end, render_packet, r);
   CHECK(gtl_start && gtl_end);
   walk(gtl_start, gtl_end, tile_list_packet, r);
   return mf_offline_ops.submit_cl(ctx, s);
}

static const uint8_t *bitcode;
static size_t bitcode_size;

static struct mfrp_pipeline *pipeline(uint32_t format, const char *fs, uint32_t samples, uint8_t blend,
                                      uint8_t write_mask)
{
   struct mfrp_pipeline_desc d = {
      .vs_bitcode = bitcode, .vs_size = bitcode_size, .vs_name = "fetch_vertex",
      .fs_bitcode = bitcode, .fs_size = bitcode_size, .fs_name = fs,
      .color[0] = {.pixel_format = format, .blend = blend, .src_rgb = 1, .dst_rgb = 5, .src_a = 1, .dst_a = 5,
                   .write_mask = write_mask},
      .rasterization_enabled = 1, .sample_count = samples, .has_vertex_desc = 1,
      .layout[0] = {.stride = 16, .step_function = 1, .step_rate = 1},
      .attr[0] = {.format = 31}
   };
   err[0] = 0;
   return mfrp_pipeline_create(&d, err, sizeof(err));
}

/* The fragment shader reads the tile buffer at most after the scoreboard
 * lock and before its first write to it. Returns the words it reads. */
static uint32_t tile_reads(struct mfrp_pipeline *p)
{
   struct rp_key key = {0};
   struct rp_variant *v = rp_get_variant(p, &key, err, sizeof(err));
   CHECK(v && v->ok);
   const struct mf_shader *fs = &v->rp.fs;
   const struct v3d_fs_prog_data *pd = (const void *)fs->prog_data;
   CHECK(fs->bo && fs->bo->map && pd);
   const uint64_t *code = (const uint64_t *)((const uint8_t *)fs->bo->map + fs->code_offset);
   int first_read = -1, first_write = -1, thrsw_before = -1, thrsw_after = -1;
   uint32_t reads = 0;
   bool paired = false;
   for (uint32_t i = 0; i < fs->qpu_count; i++) {
      struct v3d_qpu_instr in;
      CHECK(v3d_qpu_instr_unpack(g_dev.devinfo, code[i], &in));
      if (in.type != V3D_QPU_INSTR_TYPE_ALU) {
         paired = false;
         continue;
      }
      /* Two in a row mark the last thread switch, which takes the lock; it
       * switches after the first one's delay slots. The program ends with
       * one in its last three instructions. */
      if (in.sig.thrsw && !paired && i + 3 < fs->qpu_count) {
         if (first_read < 0)
            thrsw_before = (int)i;
         else
            thrsw_after = (int)i;
      }
      paired = in.sig.thrsw && !paired;
      if (in.sig.ldtlb || in.sig.ldtlbu) {
         if (first_read < 0) first_read = (int)i;
         reads++;
      }
      const bool add_tlb = in.alu.add.op != V3D_QPU_A_NOP && in.alu.add.magic_write &&
                           (in.alu.add.waddr == V3D_QPU_WADDR_TLB || in.alu.add.waddr == V3D_QPU_WADDR_TLBU);
      const bool mul_tlb = in.alu.mul.op != V3D_QPU_M_NOP && in.alu.mul.magic_write &&
                           (in.alu.mul.waddr == V3D_QPU_WADDR_TLB || in.alu.mul.waddr == V3D_QPU_WADDR_TLBU);
      if ((add_tlb || mul_tlb) && first_write < 0) first_write = (int)i;
   }
   if (getenv("FB_FETCH_DUMP"))
      for (uint32_t i = 0; i < fs->qpu_count; i++)
         fprintf(stderr, "%3u %s\n", i, v3d_qpu_disasm(g_dev.devinfo, code[i]));
   CHECK(first_write >= 0);
   if (!reads) return 0;
   /* thrsw takes effect after its two delay slots */
   CHECK(thrsw_before >= 0 && first_read > thrsw_before + 2);
   CHECK(first_read < first_write);
   /* a thread switch after the read must not be the one that takes the lock */
   CHECK(thrsw_after < 0 || pd->lock_scoreboard_on_first_thrsw);
   return reads;
}

struct fetch_case {
   uint32_t format, cpp;
   const char *fs;
   uint32_t samples;
   uint8_t blend, write_mask, load;
   uint32_t tile_words; /* words of RT0 the fragment shader reads */
};

/* Three overlapping quads, a barrier after the second. */
static void run(const struct fetch_case *c)
{
   struct mfrp_pipeline *p = pipeline(c->format, c->fs, c->samples, c->blend, c->write_mask);
   CHECK(p);
   CHECK(tile_reads(p) == c->tile_words);
   const uint32_t w = 300, h = 200, f = c->samples == 4 ? 2 : 1;
   const uint32_t pitch = (w * f * c->cpp + 63) & ~63u, rpitch = (w * c->cpp + 63) & ~63u;
   struct mf_bo *bo = mf_bo_create(&g_dev, pitch * h * f, "fetch target");
   struct mf_bo *resolve = f == 2 ? mf_bo_create(&g_dev, rpitch * h, "fetch resolve") : NULL;
   CHECK(bo && (f == 1 || resolve));
   struct mfrp_pass_desc pd = {.width = w, .height = h, .samples = c->samples};
   pd.color[0] = (struct mfrp_attachment){.pixel_format = c->format, .handle = bo->handle, .va = bo->offset,
                                          .width = w, .height = h, .pitch = pitch, .load = c->load,
                                          .store = 1, .clear = {0.5, 0.25, 0.125, 1}};
   if (resolve) {
      pd.color[0].resolve_handle = resolve->handle;
      pd.color[0].resolve_va = resolve->offset;
      pd.color[0].resolve_pitch = rpitch;
      pd.color[0].resolve = 1;
   }
   struct mfrp_draw_state st = {.pipeline = p, .depth_compare = 7};
   st.viewport[2] = w;
   st.viewport[3] = h;
   st.viewport[5] = 1;
   const struct mfrp_draw quad = {.primitive = 3, .vertex_count = 6, .instance_count = 1};
   static const float x[3][2] = {{-1, 0.2f}, {-0.2f, 0.6f}, {0.4f, 1}};
   float verts[3][6][4];
   for (unsigned q = 0; q < 3; q++) {
      const float y0 = -0.9f + 0.3f * q, y1 = 0.6f + 0.1f * q;
      const float corner[6][2] = {{x[q][0], y0}, {x[q][1], y0}, {x[q][0], y1},
                                  {x[q][1], y0}, {x[q][1], y1}, {x[q][0], y1}};
      for (unsigned k = 0; k < 6; k++)
         memcpy(verts[q][k], (float[4]){corner[k][0], corner[k][1], 0, 1}, 16);
   }
   njobs = 0;
   struct mfrp_pass *pass = mfrp_pass_begin(&pd, err, sizeof(err));
   CHECK(pass);
   for (unsigned q = 0; q < 3; q++) {
      st.vs.buffers[0] = (struct mfcs_buffer){.bytes = verts[q], .bytes_len = sizeof(verts[q])};
      CHECK(mfrp_draw(pass, &st, &quad, err, sizeof(err)));
      if (q == 1) CHECK(mfrp_pass_barrier(pass, err, sizeof(err)));
   }
   CHECK(mfrp_pass_end(pass, NULL, err, sizeof(err)));
   CHECK(njobs == 2 && jobs[0].draws == 2 && jobs[1].draws == 1);
   const bool xr = c->format == 554;
   const uint32_t format = xr ? V3D_OUTPUT_IMAGE_FORMAT_R32UI : V3D_OUTPUT_IMAGE_FORMAT_RGBA16F;
   const uint32_t samples = f == 2 ? V3D_DECIMATE_MODE_ALL_SAMPLES : V3D_DECIMATE_MODE_SAMPLE_0;
   for (uint32_t j = 0; j < njobs; j++) {
      const struct job_record *r = &jobs[j];
      CHECK(r->msaa == (f == 2));
      CHECK(r->type == (xr ? V3D_RENDER_TARGET_TYPE_CLAMP_32UI : V3D_RENDER_TARGET_TYPE_CLAMP_16F));
      CHECK(r->bpp == (xr ? V3D_INTERNAL_BPP_32 : V3D_INTERNAL_BPP_64));
      /* the first job applies the pass's load action, later ones continue */
      CHECK(r->nload == (j || c->load == 1));
      if (r->nload)
         CHECK(r->load.address == bo->offset && r->load.format == format && r->load.decimate == samples);
      /* the samples, then the resolve, which only the last job stores */
      CHECK(r->nstore == 1 + (f == 2 && j == njobs - 1));
      CHECK(r->store[0].address == bo->offset && r->store[0].format == format && r->store[0].decimate == samples);
      if (r->nstore == 2)
         CHECK(r->store[1].address == resolve->offset && r->store[1].format == format &&
               r->store[1].decimate == V3D_DECIMATE_MODE_4X);
      if (j) CHECK(r->load.address == jobs[j - 1].store[0].address && r->load.format == jobs[j - 1].store[0].format);
   }
   mfrp_pipeline_destroy(p);
   mf_bo_destroy(&g_dev, bo);
   if (resolve) mf_bo_destroy(&g_dev, resolve);
}

int main(void)
{
   FILE *file = fopen("fb_fetch.bc", "rb");
   CHECK(file);
   static uint8_t bytes[16384];
   bitcode_size = fread(bytes, 1, sizeof(bytes), file);
   fclose(file);
   bitcode = bytes;
   CHECK(bitcode_size && bitcode_size < sizeof(bytes));
   static struct mf_backend_ops ops;
   ops = mf_offline_ops;
   ops.submit_cl = recording_submit_cl;
   mf_offline_init(&gpu);
   CHECK(mfcs_init_backend(&ops, &gpu));
   spec = v3d_spec_load(g_dev.devinfo);
   CHECK(spec);

   /* Combinations the tile buffer cannot do are refused, not drawn wrong. */
   CHECK(!pipeline(554, "fetch_fragment", 1, 1, 15));
   CHECK(!pipeline(554, "fetch_fragment", 4, 0, 15));
   CHECK(!pipeline(115, "fetch_fragment", 4, 0, 15));

   /* XR: one 32-bit word per pixel. RGBA16F: four halves in two words. A
    * partial XR write mask keeps the other channels from the tile buffer. */
   const struct fetch_case cases[] = {
      {554, 4, "fetch_fragment", 1, 0, 15, 2, 1}, {554, 4, "fetch_fragment", 1, 0, 15, 1, 1},
      {554, 4, "plain_fragment", 1, 0, 12, 2, 1}, {554, 4, "plain_fragment", 1, 0, 15, 2, 0},
      {115, 8, "fetch_fragment", 1, 0, 15, 2, 2}, {115, 8, "fetch_fragment", 1, 0, 15, 1, 2},
      {115, 8, "plain_fragment", 4, 1, 15, 2, 0}, {115, 8, "plain_fragment", 4, 1, 15, 1, 0},
   };
   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
      run(&cases[i]);
   mf_device_finish(&g_dev);
   puts("PASS framebuffer fetch on XR and RGBA16F reads what the previous draw and job stored, at 1 and 4 samples");
   return 0;
}
