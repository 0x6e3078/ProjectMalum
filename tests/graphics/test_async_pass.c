/* Ordered render passes (mfrp_set_async, "asyncpass") against the offline
 * backend: texture copies and dependent jobs join the kernel queue instead
 * of waiting on the CPU for the passes before them. */
#define mf_iokit_finish_cl finish_for_test
#define mf_iokit_submit_cl_async submit_for_test
#define mf_iokit_submit_tfu_async tfu_for_test
#define mf_iokit_wait_seqno wait_for_test
#include "mfcs.c"
#undef mf_iokit_finish_cl
#undef mf_iokit_submit_cl_async
#undef mf_iokit_submit_tfu_async
#undef mf_iokit_wait_seqno
#include "mfv3d_offline.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
static struct mf_offline gpu;
static const enum mf_format fmt = MF_FORMAT_RGBA8_UNORM;
static uint64_t seq, completed;
static unsigned retired, waits, queued_tfus;

uint64_t submit_for_test(struct mf_iokit *io, const struct mf_submit_cl *cl, bool *post)
{
   CHECK(io == &g_kio);
   *post = false;
   return ++seq;
}
bool finish_for_test(struct mf_iokit *io, const struct mf_submit_cl *cl, uint64_t s, bool post)
{
   CHECK(io == &g_kio && s && s <= seq);
   if (s > completed) completed = s;
   retired++;
   return true;
}
uint64_t tfu_for_test(struct mf_iokit *io, const struct mf_submit_tfu *t)
{
   /* only a GPU-only destination is queued: nobody syncs it afterwards */
   CHECK(io == &g_kio && t->bo_handles[0] && (t->bo_post_nosync_mask & 1u));
   queued_tfus++;
   return ++seq;
}
bool wait_for_test(struct mf_iokit *io, uint64_t s)
{
   CHECK(io == &g_kio && s && s <= seq);
   if (s > completed) completed = s;
   waits++;
   return true;
}

/* a queued pass that writes the allocation */
static struct mfrp_pass *writer(struct mfrp_ticket *ticket, uint32_t handle, uint32_t va)
{
   struct mfrp_pass *p = calloc(1, sizeof(*p));
   CHECK(in_flight_count < RP_MAX_POOLS - 1 && p && rp_wrap_ex(p, handle, va, 16384, true, true, false));
   mfrp_enqueue(p, ticket);
   ticket->outstanding++;
   p->receipt = ++seq;
   in_flight[in_flight_count++] = p;
   g_kio_used->render_pending++;
   return p;
}

/* A texture the previous pass drew, sampled by the next one. */
static void copies(void)
{
   struct mfrp_ticket ticket = {0};
   char err[256];
   struct mf_bo *src = mf_bo_create(&g_dev, 16384, "async_src");
   CHECK(src);
   struct mfcs_texture tex = { .handle = src->handle, .va = src->offset, .width = 64, .height = 32,
      .pitch = 256, .pixel_format = 70, .gen = 1, .levels = 1 };
   mfrp_set_async(1);
   writer(&ticket, src->handle, src->offset);
   struct mfrp_pass *p = calloc(1, sizeof(*p));
   CHECK(p && rp_shadow(p, &tex, fmt, err, sizeof(err)));
   CHECK(rp_copy_shadows(p, err, sizeof(err)));
   CHECK(in_flight_count == 1 && !retired && queued_tfus == 1 && !gpu.tfu_count);
   CHECK(p->copy_receipt == seq);
   /* dropped before its own job: the shadow is reused only after the copy */
   rp_pass_free_locked(p);
   CHECK(waits == 1 && completed == seq && in_flight_count == 1);

   /* the same without ordering: the writer retires, then the copy runs now */
   mfrp_set_async(0);
   ++tex.gen;
   p = calloc(1, sizeof(*p));
   CHECK(p && rp_shadow(p, &tex, fmt, err, sizeof(err)));
   CHECK(!in_flight_count && retired == 1);
   CHECK(rp_copy_shadows(p, err, sizeof(err)));
   CHECK(queued_tfus == 1 && gpu.tfu_count == 1 && !p->copy_receipt);
   rp_pass_free_locked(p);
   CHECK(waits == 1 && !ticket.outstanding);
   mf_bo_destroy(&g_dev, src);
}

static struct mfrp_pass *target(struct mfrp_ticket *ticket, uint32_t handle)
{
   struct mfrp_pass *p = calloc(1, sizeof(*p));
   CHECK(p);
   struct mf_bo *bo = rp_wrap_ex(p, handle, handle * 16384, 8192, true, true, false);
   CHECK(bo);
   p->nrt = p->samples = p->layers = p->njobs = 1;
   p->width = 64;
   p->height = 32;
   p->rts[0].store = true;
   p->rts[0].load = MF_LOAD_LOAD;
   mf_surface_init_raster(&p->rts[0].surf, bo, 0, 64, 32, 256, MF_FORMAT_BGRA8_UNORM);
   p->job.rt[0] = p->rts[0];
   p->job.store_bounds = (struct mf_rect){0, 0, 64, 32};
   mfrp_enqueue(p, ticket);
   return p;
}

/* A pass that draws over the previous pass's target. */
static void submits(void)
{
   struct mfrp_ticket ticket = {0};
   struct mf_submit_cl cl = {0};
   const unsigned before = retired;
   mfrp_set_async(1);
   writer(&ticket, 50, 50 * 16384);
   CHECK(mfrp_resource_busy(50) && !mfrp_resource_busy(51) && !mfrp_resource_busy(0));
   struct mfrp_pass *p = target(&ticket, 50);
   CHECK(rp_submit_render(p, &cl) && p->receipt == seq);
   CHECK(in_flight_count == 2 && retired == before && ticket.queued == 1);
   /* a job synced from user space before it is queued still waits */
   cl.prefer_userspace_sync = true;
   CHECK(rp_submit_render(target(&ticket, 50), &cl));
   CHECK(in_flight_count == 1 && retired == before + 2 && ticket.queued == 2);
   cl.prefer_userspace_sync = false;
   mfrp_set_async(0);
   CHECK(rp_submit_render(target(&ticket, 50), &cl));
   CHECK(in_flight_count == 1 && retired == before + 3 && ticket.queued == 3);
   CHECK(mfrp_finish(&ticket) && !ticket.outstanding && !in_flight_count && !g_kio.render_pending);
   CHECK(!mfrp_resource_busy(50));
}

int main(void)
{
   mf_offline_init(&gpu);
   CHECK(mf_device_init(&g_dev, &mf_offline_ops, &gpu));
   g_ok = true;
   g_kio_used = &g_kio;
   g_kio.queued_compute = true;
   copies();
   submits();
   g_kio.queued_compute = false;
   g_kio_used = NULL;
   CHECK(!rp_ordered());
   puts("async_pass: ok");
   return 0;
}
