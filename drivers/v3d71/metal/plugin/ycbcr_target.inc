/* WindowServer draws into two-plane Y'CbCr surfaces (screen recordings).
 * Part of MalumV3DMetal.m, which is compiled as a whole.
 *
 * SkyLight takes a recording's format from a fixed list. For 4:2:2 and for all 10-bit formats it then makes one
 * render target of both planes, but only on a device that answers YES to -supportsYCBCRFormats12; on others the
 * target is missing, and its own assertion ends WindowServer once something is cleared in it. V3D cannot draw into
 * such a target. The encoder draws into a picture of half floats instead, and kernels move that to and from the planes
 * (mfcs_ycbcr.metal, where the rules are). "ycbcr" in malum_off: the device answers NO, as before. */
static void rv_ws_air_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rv_ws_air_pass_end(MalumV3DRenderCommandEncoder *e);
static BOOL rv_ycc_on(void) {
    return gIsWindowServer && !rv_off_word("ycbcr");
}
static const struct malum_ycbcr_format *rv_ycc_format(MalumV3DTexture *t) {
    if (!t || t->_viewOf || !t->_iosurface || t->_ioPlane || !t->_alphaContents) return NULL;
    return malum_ycbcr_format(IOSurfaceGetPixelFormat(t->_iosurface), t->_pixelFormat);
}
/* A picture is 16 MB at 1080p, and a recording needs one per frame: keep the last for a few seconds. */
static struct {
    rv_lock_t lock;
    MalumV3DTexture *picture;
    BOOL lent;
    unsigned uses;
} gRvYcc;
static MalumV3DTexture *rv_ycc_picture(MalumV3DMTLDevice *dev, NSUInteger w, NSUInteger h) {
    os_unfair_lock_lock(&gRvYcc.lock);
    MalumV3DTexture *p = gRvYcc.lent ? nil : gRvYcc.picture;
    if (p && p->_width == w && p->_height == h) {
        gRvYcc.lent = YES;
        ++gRvYcc.uses;
        [p retain];
        os_unfair_lock_unlock(&gRvYcc.lock);
        return p;
    }
    os_unfair_lock_unlock(&gRvYcc.lock);
    id d = [[objc_getClass("MTLTextureDescriptor") alloc] init];
    [d setTextureType:2u /* MTLTextureType2D */];
    [d setPixelFormat:115u /* MTLPixelFormatRGBA16Float */];
    [d setWidth:w];
    [d setHeight:h];
    p = d ? (MalumV3DTexture *)[dev newTextureWithDescriptor:d] : nil;
    [d release];
    if (!p) return nil;
    if (!p->_boHandle) {
        /* WindowServer's textures that are small or above 40 MB (this one at 4K) start in host memory */
        p->_rvBoMissed = 1;
        p->_rvBoRetryNs = 0;
        if (!rv_tex_ensure_bo(p)) {
            [p release];
            return nil;
        }
        free(p->_rvHostMem); /* nobody has a pointer into it yet */
        p->_rvHostMem = NULL;
    }
    os_unfair_lock_lock(&gRvYcc.lock);
    if (!gRvYcc.lent) {
        [gRvYcc.picture release];
        gRvYcc.picture = [p retain];
        gRvYcc.lent = YES;
        ++gRvYcc.uses;
    }
    os_unfair_lock_unlock(&gRvYcc.lock);
    return p;
}
extern uint64_t dispatch_time(uint64_t when, int64_t delta);
extern void dispatch_after_f(uint64_t when, MalumDispatchQueue queue, void *context, void (*work)(void *));
static void rv_ycc_forget(void *uses) {
    MalumV3DTexture *old = nil;
    os_unfair_lock_lock(&gRvYcc.lock);
    if (!gRvYcc.lent && gRvYcc.uses == (unsigned)(uintptr_t)uses) {
        old = gRvYcc.picture;
        gRvYcc.picture = nil;
    }
    os_unfair_lock_unlock(&gRvYcc.lock);
    [old release];
}
static void rv_ycc_give_back(MalumV3DTexture *p) {
    os_unfair_lock_lock(&gRvYcc.lock);
    const BOOL kept = p == gRvYcc.picture;
    const unsigned uses = gRvYcc.uses;
    if (kept) gRvYcc.lent = NO;
    os_unfair_lock_unlock(&gRvYcc.lock);
    if (!kept) return;
    dispatch_after_f(dispatch_time(0, 3000000000), dispatch_get_global_queue(0, 0), (void *)(uintptr_t)uses,
                     rv_ycc_forget);
}
/* One of the kernels between the planes of 't' and 'picture'. all: load every pixel, not only the marked ones */
static BOOL rv_ycc_run(MalumV3DCommandBuffer *cb, int kernel, MalumV3DTexture *t, MalumV3DTexture *picture,
                       BOOL all) {
    char why[360] = "";
    BOOL done = NO;
    const BOOL store = kernel == RV_BUILTIN_YCC_STORE;
    const struct malum_ycbcr_format *f = rv_ycc_format(t);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(t->_iosurface);
    const NSUInteger luma = (NSUInteger)((uint8_t *)t->_contents - base),
                     chroma = (NSUInteger)((uint8_t *)t->_alphaContents - base);
    NSUInteger off = 0, pitch = 0;
    int host = 0;
    /* what drew into either so far lands first */
    mfrp_desktop_barrier();
    if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
    (void)malum_tex_ensure_gpu_va(t);
    MalumV3DComputePipelineState *pso = rv_builtin_pipeline(kernel, t->_device, why, sizeof(why));
    MalumV3DBuffer *rgb = pso ? rv_tex_mem(picture, rv_tex_plane(picture, 0), 0, 0, 0, t->_width * 8,
                                           t->_height, !store, &off, &pitch, &host, why, sizeof(why))
                              : nil;
    if (rgb && (!t->_boHandle || (!MALUM_GPU_BINDS_BY_HANDLE && !t->_gpuVa) || host))
        snprintf(why, sizeof(why), "%s has no GPU memory", host ? "the picture" : "the surface");
    else if (rgb && ((luma | chroma | off | t->_pitch | t->_alphaPitch | pitch) & 3u))
        snprintf(why, sizeof(why), "rows that do not start at a word");
    else if (rgb) {
        MalumV3DBuffer *planes =
            [[MalumV3DBuffer alloc] initNoCopyWithDevice:t->_device
                                                   bytes:(void *)base
                                                  length:IOSurfaceGetAllocSize(t->_iosurface)
                                             deallocator:nil];
        planes->_boHandle = t->_boHandle; /* not owned, as in rv_tex_mem */
        planes->_gpuVa = t->_gpuVa;
        if (MALUM_GPU_BINDS_BY_HANDLE) planes->_iosurface = t->_iosurface;
        id m = (id)IOSurfaceCopyValue(t->_iosurface, (void *)@"IOSurfaceYCbCrMatrix");
        struct malum_ycbcr_planes p =
            malum_ycbcr_planes(f, m && [m isKindOfClass:[NSString class]] ? [(NSString *)m UTF8String] : NULL,
                               (uint32_t)t->_width, (uint32_t)t->_height, (uint32_t)pitch,
                               (uint32_t)t->_pitch, (uint32_t)t->_alphaPitch);
        if (m) CFRelease((void *)m);
        if (all) p.rows[3] |= 2u;
        MalumV3DComputeCommandEncoder *ce = [[MalumV3DComputeCommandEncoder alloc] init];
        ce->_cb = cb;
        [ce setComputePipelineState:pso];
        [ce setBuffer:rgb offset:off atIndex:0];
        [ce setBuffer:planes offset:luma atIndex:1];
        [ce setBuffer:planes offset:chroma atIndex:2];
        [ce setBytes:&p length:sizeof(p) atIndex:3];
        const BOOL before = cb->_rvErr[0] != 0;
        const MTLSize threads = store
                                    ? (MTLSize){(t->_width + 3) / 4, (t->_height + f->down - 1) / f->down, 1}
                                    : (MTLSize){t->_width, t->_height, 1};
        const MTLSize group = {8, 8, 1};
        [ce dispatchThreads:threads threadsPerThreadgroup:group];
        done = before || !cb->_rvErr[0];
        if (!done) {
            /* a recording that misses a frame is no reason to fail WindowServer's command buffer */
            snprintf(why, sizeof(why), "%s", cb->_rvErr);
            cb->_rvErr[0] = 0;
        }
        for (NSUInteger i = 0; i < 3; ++i)
            [ce setBuffer:nil offset:0 atIndex:i];
        [ce release];
        [planes release];
        if (!store) rv_tex_mark_gpu_wrote(picture, 1);
    }
    [rgb release];
    if (store) rv_blit_tex_wrote(t, 0, done);
    if (!done) {
        static int logs;
        if (logs < 8) {
            ++logs;
            rv_ws_air_log("Y'CbCr %s of a %lux%lu surface (pf %lu) failed: %s", store ? "store" : "load",
                          (unsigned long)t->_width, (unsigned long)t->_height, (unsigned long)t->_pixelFormat,
                          why);
        }
    }
    return done;
}
/* The encoder's first colour attachment is such a target: it draws into a picture. */
static BOOL rv_ycc_begin(MalumV3DRenderCommandEncoder *e, NSUInteger load, MTLClearColor clear) {
    MalumV3DTexture *t = e->_colorTex;
    if (!rv_ycc_on() || !rv_ycc_format(t)) return NO;
    e->_ycc = t;
    e->_colorTex = rv_ycc_picture(t->_device, t->_width, t->_height);
    e->_planes = YES;
    e->_targets = 1;
    e->_loads[0] = 2; /* a clear, to the colour or to the mark of pixels not drawn (NOT_DRAWN) */
    e->_yccMarked = load != 2;
    const double colour[4] = {clear.red, clear.green, clear.blue, 1};
    const double mark[4] = {0, 0, 0, -65504};
    memcpy(e->_clears[0], load == 2 ? colour : mark, sizeof(e->_clears[0]));
    static int logs;
    if (logs < 12) {
        ++logs;
        rv_ws_air_log("pass on a Y'CbCr surface: %lux%lu pf=%lu surface=%u load=%lu%s",
                      (unsigned long)t->_width, (unsigned long)t->_height, (unsigned long)t->_pixelFormat,
                      (unsigned)IOSurfaceGetID(t->_iosurface), (unsigned long)load,
                      e->_colorTex ? "" : ": no memory for its picture");
    }
    return YES;
}
/* Before a draw that keeps something of what is there: a pixel not drawn yet needs its colour. */
static void rv_ycc_before_draw(MalumV3DRenderCommandEncoder *e, MalumV3DRenderPipelineState *pso) {
    if (!e->_yccMarked || !e->_colorTex || !pso) return;
    if (!pso->_rvBlend && (pso->_rvWriteMask & 15u) == 15u) return;
    rv_ws_air_pass_end(e); /* the mark, and the draws so far */
    e->_yccMarked = NO;
    (void)rv_ycc_run(e->_cb, RV_BUILTIN_YCC_LOAD, e->_ycc, e->_colorTex, NO);
}
/* The planes get what was drawn. Called once the encoder's passes have ended. */
static void rv_ycc_end(MalumV3DRenderCommandEncoder *e) {
    if (!e->_ycc) return;
    /* nothing drawn or cleared: every pixel still has the mark, or none of it was even written */
    if (e->_colorTex && e->_cb && e->_yccWrote)
        (void)rv_ycc_run(e->_cb, RV_BUILTIN_YCC_STORE, e->_ycc, e->_colorTex, NO);
    if (e->_colorTex) rv_ycc_give_back(e->_colorTex);
    [e->_colorTex release];
    e->_colorTex = nil;
    [e->_ycc release];
    e->_ycc = nil;
}
/* A Y'CbCr surface that a draw into a recording reads (SkyLight copies between such surfaces): its colours, each
 * pixel with its own chroma sample, in a picture that lives as long as the encoder. */
static MalumV3DTexture *rv_ycc_source(MalumV3DRenderCommandEncoder *e, MalumV3DTexture *t) {
    if ((!e->_planes && MALUM_GPU_HAS_COMPOSITOR) || !e->_cb || !rv_ycc_on() || !rv_ycc_format(t)) return t;
    if (e->_yccSourceOf == t) return e->_yccSource;
    if (e->_yccSource) return t; /* one is all SkyLight needs */
    MalumV3DTexture *p = rv_ycc_picture(t->_device, t->_width, t->_height);
    if (!p) return t;
    if (!rv_ycc_run(e->_cb, RV_BUILTIN_YCC_LOAD, t, p, YES)) {
        rv_ycc_give_back(p);
        [p release];
        return t;
    }
    e->_yccSource = p;
    e->_yccSourceOf = t; /* the encoder's texture table keeps it, or its last draw is recorded */
    return p;
}
