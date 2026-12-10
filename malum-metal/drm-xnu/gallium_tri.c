/* First Mesa rendering on Project Malum: Gallium v3d over libdrm-xnu.
 * Clears a 256x256 RGBA8 render target to blue, draws a red triangle with Gallium's pass-through shaders,
 * reads it back through the CPU, checks a few pixels, and writes a PPM.
 *   usage: gallium_tri [out.ppm] */
#include <execinfo.h>
#include <signal.h>
#include <mach/arm/thread_status.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cso_cache/cso_context.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/box.h"
#include "util/u_draw_quad.h"
#include "util/u_inlines.h"
#include "util/u_simple_shaders.h"
#include "v3d/drm/v3d_drm_public.h"
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include "util/macros.h"

#include "malum_drm_xnu.h"

/* The Pi has no working crash reporter during these runs, so say where it faulted ourselves. */
static void crash(int sig, siginfo_t *si, void *uc) {
    char b[200];
    int n = snprintf(b, sizeof b, "\nCRASH sig=%d addr=%p code=%d\n", sig, si->si_addr, si->si_code);
    write(1, b, (size_t)n);
    const ucontext_t *u = uc;
    const _STRUCT_ARM_THREAD_STATE64 *r = &u->uc_mcontext->__ss;
    n = snprintf(b, sizeof b, "pc=%p lr=%p fp=%p sp=%p x16=%p x17=%p x0=%p x1=%p\n", (void *)arm_thread_state64_get_pc(*r),
                 (void *)arm_thread_state64_get_lr(*r), (void *)arm_thread_state64_get_fp(*r),
                 (void *)arm_thread_state64_get_sp(*r), (void *)r->__x[16], (void *)r->__x[17],
                 (void *)r->__x[0], (void *)r->__x[1]);
    write(1, b, (size_t)n);
    void *bt[48];
    int k = backtrace(bt, 48);
    backtrace_symbols_fd(bt, k, 1);
    _exit(128 + sig);
}
#define STEP(s) do { printf("step: %s\n", s); } while (0)

enum { W = 256, H = 256 };

int main(int argc, char **argv) {
    const char *out = argc > 1 ? argv[1] : "tri.ppm";
    struct sigaction sa = {0};
    sa.sa_sigaction = crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    int fd = malum_drm_open();
    if (fd < 0) {
        perror("malum_drm_open");
        return 1;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    /* Mesa 27's v3d reads its driconf options through the screen config, so NULL faults in
     * v3d_screen_create (seen on the Pi: NULL+8). Same setup as DarwinTV's rwa_device_open. */
    static const driOptionDescription v3d_driconf[] = {
#include "v3d/driinfo_v3d.h"
    };
    static driOptionCache option_info, option_cache;
    driParseOptionInfo(&option_info, v3d_driconf, ARRAY_SIZE(v3d_driconf));
    struct pipe_screen_config config = {
        .driver_name_is_inferred = false,
        .options = &option_cache,
        .options_info = &option_info,
    };
    struct pipe_screen *screen = v3d_drm_screen_create(fd, &config);
    if (!screen) {
        fprintf(stderr, "FAIL v3d_drm_screen_create\n");
        return 1;
    }
    printf("screen: %s / %s\n", screen->get_vendor(screen), screen->get_name(screen));
    STEP("context_create");
    struct pipe_context *ctx = screen->context_create(screen, NULL, 0);
    if (!ctx) {
        fprintf(stderr, "FAIL context_create\n");
        return 1;
    }

    STEP("context ok");
    struct pipe_resource templ = {0};
    templ.target = PIPE_TEXTURE_2D;
    templ.format = PIPE_FORMAT_R8G8B8A8_UNORM;
    templ.width0 = W;
    templ.height0 = H;
    templ.depth0 = 1;
    templ.array_size = 1;
    templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    templ.usage = PIPE_USAGE_DEFAULT;
    struct pipe_resource *tex = screen->resource_create(screen, &templ);
    if (!tex) {
        fprintf(stderr, "FAIL resource_create\n");
        return 1;
    }

    STEP("texture ok");
    struct cso_context *cso = cso_create_context(ctx, 0);
    struct pipe_framebuffer_state fb = {0};
    fb.width = W;
    fb.height = H;
    fb.nr_cbufs = 1;
    fb.cbufs[0].texture = tex;
    fb.cbufs[0].format = templ.format;
    cso_set_framebuffer(cso, &fb);

    STEP("cso ok");
    const union pipe_color_union blue = {.f = {0.0f, 0.0f, 1.0f, 1.0f}};
    ctx->clear(ctx, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &blue, 0.0, 0);

    STEP("clear queued");
    struct pipe_blend_state blend = {0};
    blend.rt[0].colormask = PIPE_MASK_RGBA;
    cso_set_blend(cso, &blend);
    struct pipe_rasterizer_state rast = {0};
    rast.half_pixel_center = 1;
    rast.bottom_edge_rule = 1;
    rast.cull_face = PIPE_FACE_NONE;
    rast.depth_clip_near = 1;
    rast.depth_clip_far = 1;
    cso_set_rasterizer(cso, &rast);
    struct pipe_depth_stencil_alpha_state dsa = {0};
    cso_set_depth_stencil_alpha(cso, &dsa);
    struct pipe_viewport_state vp = {0};
    vp.scale[0] = W / 2.0f;
    vp.scale[1] = H / 2.0f;
    vp.scale[2] = 0.5f;
    vp.translate[0] = W / 2.0f;
    vp.translate[1] = H / 2.0f;
    vp.translate[2] = 0.5f;
    vp.swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X;
    vp.swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y;
    vp.swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z;
    vp.swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W;
    cso_set_viewport(cso, &vp);

    STEP("state set");
    const enum tgsi_semantic sem[2] = {TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_COLOR};
    const unsigned idx[2] = {0, 0};
    void *vs = util_make_vertex_passthrough_shader(ctx, 2, sem, idx, false);
    void *fs =
        util_make_fragment_passthrough_shader(ctx, TGSI_SEMANTIC_COLOR, TGSI_INTERPOLATE_PERSPECTIVE, true);
    if (!vs || !fs) {
        fprintf(stderr, "FAIL shader creation (vs %p fs %p)\n", vs, fs);
        return 1;
    }
    STEP("shaders made");
    cso_set_vertex_shader_handle(cso, vs);
    cso_set_fragment_shader_handle(cso, fs);

    struct cso_velems_state ve = {0};
    ve.count = 2;
    for (unsigned i = 0; i < 2; i++) {
        ve.velems[i].src_offset = i * 16;
        ve.velems[i].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
        ve.velems[i].src_stride = 32;
        ve.velems[i].vertex_buffer_index = 0;
    }
    cso_set_vertex_elements(cso, &ve);

    float verts[3][2][4] = {
        {{-0.8f, -0.8f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}},
        {{0.8f, -0.8f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}},
        {{0.0f, 0.8f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}},
    };
    STEP("vertex elements set");
    util_draw_user_vertex_buffer(cso, verts, MESA_PRIM_TRIANGLES, 3, 2);

    STEP("draw queued");
    struct pipe_fence_handle *fence = NULL;
    ctx->flush(ctx, &fence, 0);
    if (fence) {
        screen->fence_finish(screen, ctx, fence, OS_TIMEOUT_INFINITE);
        screen->fence_reference(screen, &fence, NULL);
    }

    STEP("flushed + fence done");
    struct pipe_box box;
    u_box_2d(0, 0, W, H, &box);
    struct pipe_transfer *xfer = NULL;
    const uint8_t *px = ctx->texture_map(ctx, tex, 0, PIPE_MAP_READ, &box, &xfer);
    if (!px) {
        fprintf(stderr, "FAIL texture_map\n");
        return 1;
    }
    unsigned red = 0, bluec = 0, other = 0;
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            const uint8_t *p = px + y * xfer->stride + x * 4;
            if (p[0] > 200 && p[1] < 40 && p[2] < 40)
                red++;
            else if (p[0] < 40 && p[1] < 40 && p[2] > 200)
                bluec++;
            else
                other++;
        }
    const uint8_t *c = px + (H / 2) * xfer->stride + (W / 2) * 4;
    const uint8_t *k = px + 2 * xfer->stride + 2 * 4;
    printf("center rgba=%02x%02x%02x%02x corner rgba=%02x%02x%02x%02x | red=%u blue=%u other=%u\n", c[0],
           c[1], c[2], c[3], k[0], k[1], k[2], k[3], red, bluec, other);
    FILE *f = fopen(out, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", W, H);
        for (unsigned y = 0; y < H; y++)
            for (unsigned x = 0; x < W; x++)
                fwrite(px + y * xfer->stride + x * 4, 1, 3, f);
        fclose(f);
    }
    ctx->texture_unmap(ctx, xfer);

    /* expected triangle area: 0.5 * (0.8*W) * (0.8*H) = 20972 px for 256x256 */
    const int ok = c[0] > 200 && c[2] < 40 && k[2] > 200 && k[0] < 40 && red > 18000 && red < 24000;
    printf("%s: Mesa gallium v3d triangle\n", ok ? "PASS" : "FAIL");

    cso_destroy_context(cso);
    ctx->delete_vs_state(ctx, vs);
    ctx->delete_fs_state(ctx, fs);
    pipe_resource_reference(&tex, NULL);
    ctx->destroy(ctx);
    screen->destroy(screen);
    return ok ? 0 : 1;
}
