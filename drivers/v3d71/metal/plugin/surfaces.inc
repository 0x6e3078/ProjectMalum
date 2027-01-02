/* Device state, which surfaces are presented, and where a texture's levels and slices lie in memory.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
static struct {
    mach_port_t accelPort;
    mach_port_t conn;
    id accelService;
    uint64_t registryID;
    uint32_t ver, iprev, totalQpus;
    uint64_t allocatedBytes;
    MalumClearState clear;
    int isWindowServer;
    int displayDirectedSwaps;
    int useHwBo;
    uint64_t flips;
    MalumRenderer hwCtx;
} gDev;
static MalumDisplay gDisplay;
static MalumDisplay gSecondDisplay = {.index = 1}; /* only drawn to directly, see rv_direct_target */
/* A display shows HDR: WindowServer composites for it in Display P3 half-float, with values above white */
static inline bool rv_hdr_desktop(void) {
    return gDisplay.mode.white || gSecondDisplay.mode.white;
}

/* Present diagnostics -> /private/tmp/malum_present.log (WindowServer only, capped). */
static int gPresentLogFd = -1;
static int gPresentLogLines = 0;
#define MALUM_PRESENT_LOG(fmt, ...)                                                                          \
    do {                                                                                                     \
        if (MALUM_GRAPHICS_DIAGNOSTICS && gIsWindowServer && gPresentLogLines < 200) {                       \
            if (gPresentLogFd < 0) gPresentLogFd = open("/private/tmp/malum_present.log", 0x0601, 0644);     \
            if (gPresentLogFd >= 0) {                                                                        \
                char _plb[240];                                                                              \
                int _pn = snprintf(_plb, sizeof(_plb), fmt "\n", ##__VA_ARGS__);                             \
                if (_pn > 0) {                                                                               \
                    if ((size_t)_pn > sizeof(_plb) - 1) _pn = (int)(sizeof(_plb) - 1);                       \
                    ++gPresentLogLines;                                                                      \
                    (void)write(gPresentLogFd, _plb, (size_t)_pn);                                           \
                }                                                                                            \
            }                                                                                                \
        }                                                                                                    \
    } while (0)

/* Query active logical display size (DisplayWidth/DisplayHeight and canvas-width/canvas-height)
 * published by MalumPi5MobileFramebuffer (AppleCLCD2) so live System Settings -> Displays switches
 * (1280x720, 1440x900, 1600x900, 1024x768, 800x600, 640x480, HiDPI scaled canvases, ...) are
 * accepted immediately by malum_present_rank() and scaled onto the physical HDMI framebuffer. */
static mach_port_t gMalumMfbSvc = 0;
static uint32_t gMalumDispW = 0, gMalumDispH = 0;
static uint32_t gMalumCanvasW = 0, gMalumCanvasH = 0;
static uint32_t gMalumSwapW = 0, gMalumSwapH = 0;
static uint64_t gMalumDispLastTick = 0;
static int gMalumMfbTried = 0;

static inline uint32_t malum_ioreg_read_u32(mach_port_t svc, NSString *key) {
    if (!svc || !key) return 0u;
    void *v = IORegistryEntryCreateCFProperty(svc, (void *)key, NULL, 0u);
    if (!v) return 0u;
    uint32_t out = 0u;
    if ([(id)v respondsToSelector:@selector(unsignedIntValue)]) out = [(id)v unsignedIntValue];
    CFRelease(v);
    return out;
}

static void malum_refresh_display_size(int force) {
    if (!gIsWindowServer) return;
    uint64_t now = mach_absolute_time();
    /* Throttle: ~250ms periodic refresh, ~20ms when force-probed on an unrecognized IOSurface size. */
    uint64_t minInterval = force ? 1080000ULL : 13500000ULL;
    if (gMalumDispLastTick && (now - gMalumDispLastTick) < minInterval) return;
    gMalumDispLastTick = now;
    if (!gMalumMfbSvc) {
        if (gMalumMfbTried >= 8) return;
        ++gMalumMfbTried;
        void *m = IOServiceMatching(MALUM_MFB_SERVICE_NAME);
        if (m) gMalumMfbSvc = IOServiceGetMatchingService(0u, m);
        if (!gMalumMfbSvc) {
            m = IOServiceMatching("IOMobileFramebuffer");
            if (m) gMalumMfbSvc = IOServiceGetMatchingService(0u, m);
        }
        if (!gMalumMfbSvc) return;
    }
    uint32_t dw = malum_ioreg_read_u32(gMalumMfbSvc, @"DisplayWidth");
    uint32_t dh = malum_ioreg_read_u32(gMalumMfbSvc, @"DisplayHeight");
    uint32_t cw = malum_ioreg_read_u32(gMalumMfbSvc, @"canvas-width");
    uint32_t ch = malum_ioreg_read_u32(gMalumMfbSvc, @"canvas-height");
    uint32_t sw = malum_ioreg_read_u32(gMalumMfbSvc, @"SwapSrcWidth");
    uint32_t sh = malum_ioreg_read_u32(gMalumMfbSvc, @"SwapSrcHeight");
    if (dw != gMalumDispW || dh != gMalumDispH || cw != gMalumCanvasW || ch != gMalumCanvasH ||
        sw != gMalumSwapW || sh != gMalumSwapH) {
        gMalumDispW = dw;
        gMalumDispH = dh;
        gMalumCanvasW = cw;
        gMalumCanvasH = ch;
        gMalumSwapW = sw;
        gMalumSwapH = sh;
        MALUM_PRESENT_LOG("display mode updated: disp=%ux%u canvas=%ux%u swap=%ux%u (phys fb=%ux%u)", dw, dh,
                          cw, ch, sw, sh, gDisplay.mode.width, gDisplay.mode.height);
    }
}

static inline int malum_matches_logical_display(MalumV3DTexture *t) {
    if (gMalumSwapW && gMalumSwapH &&
        (gMalumSwapW != gDisplay.mode.width || gMalumSwapH != gDisplay.mode.height) &&
        t->_width == gMalumSwapW && t->_height == gMalumSwapH)
        return 1;
    if (gMalumCanvasW && gMalumCanvasH &&
        (gMalumCanvasW != gDisplay.mode.width || gMalumCanvasH != gDisplay.mode.height) &&
        t->_width == gMalumCanvasW && t->_height == gMalumCanvasH)
        return 1;
    if (gMalumDispW && gMalumDispH &&
        (gMalumDispW != gDisplay.mode.width || gMalumDispH != gDisplay.mode.height) &&
        t->_width == gMalumDispW && t->_height == gMalumDispH)
        return 1;
    return 0;
}

/* Known standard macOS display & scaled logical resolutions (exact 1x or 2x HiDPI).
 * macOS scaled modes keep AppleCLCD2 DisplayWidth/canvas-width at physical 1920x1080 while
 * WindowServer renders its double-buffered swapchain IOSurfaces at the scaled size (e.g. 1280x720)
 * expecting IOMFB SwapSubmit scaling. Arbitrary app window sizes (e.g. 740x625) are excluded. */
static inline int malum_is_std_display_mode(NSUInteger w, NSUInteger h) {
    static const uint16_t kModes[][2] = {
        {3840, 2160}, {3440, 1440}, {3360, 1890}, {3200, 1800}, {3008, 1692}, {2880, 1620}, {2560, 1600},
        {2560, 1440}, {2560, 1080}, {2304, 1296}, {2048, 1536}, {2048, 1152}, {1920, 1200}, {1920, 1080},
        {1680, 1050}, {1600, 1200}, {1600, 900},  {1536, 864},  {1440, 900},  {1440, 810},  {1400, 1050},
        {1366, 768},  {1360, 768},  {1344, 1008}, {1344, 756},  {1280, 1024}, {1280, 960},  {1280, 800},
        {1280, 720},  {1152, 870},  {1152, 864},  {1152, 648},  {1024, 768},  {1024, 640},  {1024, 576},
        {960, 600},   {960, 540},   {840, 525},   {800, 600},   {720, 480},   {640, 480}};
    const size_t n = sizeof(kModes) / sizeof(kModes[0]);
    for (size_t i = 0; i < n; ++i) {
        NSUInteger mw = kModes[i][0], mh = kModes[i][1];
        if ((w == mw && h == mh) || (w == (mw << 1) && h == (mh << 1))) return 1;
    }
    return 0;
}

/* Is this render/blit target the WindowServer display surface that should be scanned out?
 * Only the full-screen display surface may be presented. Window backing stores, glass/backdrop
 * and shadow intermediates and other offscreen IOSurfaces (anything that is not screen-sized)
 * are rejected.
 *   4/3: active logical/canvas/swap display size from AppleCLCD2 when != physical fb (4=BGRA8, 3=other)
 *   3/2: exact physical framebuffer size (3=BGRA8, 2=other like RGBA16F)
 *   1:   standard macOS display mode (scaled swapchain like 1280x720) or same-aspect >= fb HiDPI;
 *        only wins when no Rank >= 2 exact framebuffer target was drawn in the command buffer
 *   0:   never present */
/* QuartzCore names the IOSurfaces it allocates (kIOSurfaceName): the display swap chain that
 * WindowServer hands to IOMobileFramebuffer is "CA Framebuffer" ("CA Transient Framebuffer" while a
 * display reconfigures); full-screen intermediates have their own names ("CA Snapshot",
 * "CA Flipbook Frame", "CA Assembly Buffer", "CA Clone Surface", "CA Backdrops", ...). Only a
 * framebuffer may be scanned out: presenting a screen-sized intermediate at its commit put a frame
 * that WindowServer never swapped on the screen. */
static int gRvSeenCaFramebuffer = 0;
static int malum_surface_kind(MalumV3DTexture *t) {
    if (!t || !t->_iosurface) return 3;
    if (t->_rvSurfKind == 1 || t->_rvSurfKind == 2 || t->_rvSurfKind == 4) return t->_rvSurfKind;
    if (t->_rvSurfKind == 3 && (t->_rvSurfTries > 64 || (++t->_rvSurfTries & 7) != 0)) return 3;
    t->_rvSurfName[0] = 0;
    id v = (id)IOSurfaceCopyValue(t->_iosurface, (void *)@"IOSurfaceName");
    const char *n = (v && [v isKindOfClass:[NSString class]]) ? [(NSString *)v UTF8String] : NULL;
    if (n && n[0]) {
        size_t k = 0;
        for (; n[k] && k < sizeof(t->_rvSurfName) - 1; ++k)
            t->_rvSurfName[k] = n[k];
        t->_rvSurfName[k] = 0;
        /* "CA Framebuffer" / "CA Transient Framebuffer": scanout. Known QuartzCore intermediates
         * (deny list, names from QuartzCore): never scanout. Any other name keeps the size ranking,
         * so an unexpected swap-chain name can never turn the screen off. */
        static const char *const kIntermediates[] = {
            "CA Snapshot",
            "CA Flipbook Intermediate Clone Frame",
            "CA Assembly Buffer",
            "CA Clone Surface",
            "CA Cloning Terminator Surface",
            "CA Backdrops",
            "CA Estimate Surface",
            "CA PSE Surface",
            "CA Virtual Surface",
            "CA Virtual IOSurface",
            "CA Image Slot",
            "CA Layer",
            "CA Test Framebuffer",
        };
        int kind = 4;
        if (strcmp(n, "CA Framebuffer") == 0 || strcmp(n, "CA Transient Framebuffer") == 0) kind = 1;
        for (size_t i = 0; kind == 4 && i < sizeof(kIntermediates) / sizeof(kIntermediates[0]); ++i)
            if (strcmp(n, kIntermediates[i]) == 0) kind = 2;
        /* SkyLight names screen-capture targets with the SL.<decimal>:CaptureSurface format.
         * Their BGRA8 size rank can exceed that of the actual CA framebuffer. */
        if (kind == 4 && n[0] == 'S' && n[1] == 'L' && n[2] == '.') {
            const char *suffix = n + 3;
            while (*suffix >= '0' && *suffix <= '9')
                ++suffix;
            if (suffix != n + 3 && strcmp(suffix, ":CaptureSurface") == 0) kind = 2;
        }
        t->_rvSurfKind = kind;
        if (t->_rvSurfKind == 1) gRvSeenCaFramebuffer = 1;
        if (gIsWindowServer)
            MALUM_PRESENT_LOG("surface sid=%u %lux%lu pf=%lu name=\"%s\" -> %s",
                              (unsigned)IOSurfaceGetID(t->_iosurface), (unsigned long)t->_width,
                              (unsigned long)t->_height, (unsigned long)t->_pixelFormat, t->_rvSurfName,
                              t->_rvSurfKind == 1   ? "scanout"
                              : t->_rvSurfKind == 2 ? "intermediate"
                                                    : "unknown name, size rank kept");
    } else {
        t->_rvSurfKind = 3;
        ++t->_rvSurfTries;
    }
    if (v) CFRelease((void *)v);
    return t->_rvSurfKind;
}

static int malum_present_rank_size(MalumV3DTexture *t);
static int malum_present_rank(MalumV3DTexture *t) {
    int r = malum_present_rank_size(t);
    if (!gIsWindowServer) return r;
    if (!t || !t->_iosurface || !t->_contents || t->_width < 640 || t->_height < 400) return r;
    const int kind = malum_surface_kind(t);
    /* WindowServer's "CA Framebuffer" swapchain surfaces are accepted at scaled/HiDPI sizes, but only
     * when they have the display's (or the logical canvas') shape. A CA Framebuffer of another shape
     * (seen: 920x436 BGRA8) is not the desktop, and stretching it over the screen showed a white,
     * zoomed-in picture. */
    if (kind == 1) {
        NSUInteger bpp = malum_bpp(t->_pixelFormat);
        if (bpp == 4 || bpp == 8) {
            if (r > 0) return r;
            const uint64_t w = t->_width, h = t->_height;
            const uint64_t dw = gDisplay.mode.width, dh = gDisplay.mode.height;
            const uint64_t cw = gMalumCanvasW, ch = gMalumCanvasH;
            /* aspect within 1%: |w*dh - h*dw| * 100 <= h*dw */
            const int disp_shape =
                dw && dh && (w * dh > h * dw ? w * dh - h * dw : h * dw - w * dh) * 100u <= h * dw;
            const int canvas_shape =
                cw && ch && (w * ch > h * cw ? w * ch - h * cw : h * cw - w * ch) * 100u <= h * cw;
            if (disp_shape || canvas_shape) return 2;
            static int sShapeLogs = 0;
            if (sShapeLogs < 16) {
                ++sShapeLogs;
                MALUM_PRESENT_LOG(
                    "not presented: CA framebuffer sid=%u %lux%lu pf=%lu does not have the display's shape "
                    "(%llux%llu, canvas %llux%llu)",
                    (unsigned)IOSurfaceGetID(t->_iosurface), (unsigned long)t->_width,
                    (unsigned long)t->_height, (unsigned long)t->_pixelFormat, (unsigned long long)dw,
                    (unsigned long long)dh, (unsigned long long)cw, (unsigned long long)ch);
            }
            return 0;
        }
    }
    if (r <= 0) return r;
    /* A known offscreen surface is never the screen; once the swap chain has been identified
     * by name, unnamed screen-sized surfaces are not either */
    if (kind == 2 || (kind == 3 && gRvSeenCaFramebuffer)) {
        static int sNotFbLogs = 0;
        if (sNotFbLogs < 32) {
            ++sNotFbLogs;
            MALUM_PRESENT_LOG(
                "not presented: sid=%u %lux%lu pf=%lu name=\"%s\" (size rank %d) is not a CA framebuffer",
                (unsigned)IOSurfaceGetID(t->_iosurface), (unsigned long)t->_width, (unsigned long)t->_height,
                (unsigned long)t->_pixelFormat, kind == 2 ? t->_rvSurfName : "", r);
        }
        return 0;
    }
    return r;
}

static int malum_present_rank_size(MalumV3DTexture *t) {
    if (!t || !t->_iosurface || !t->_contents || !t->_width || !t->_height) return 0;
    NSUInteger bpp = malum_bpp(t->_pixelFormat);
    if (bpp != 4 && bpp != 8) return 0;
    if (!gDisplay.mode.width || !gDisplay.mode.height) {
        /* Live FB not mapped (non-WindowServer process): keep the old size gate; commit
         * does not present without gDisplay.cpu[0] anyway. */
        return (t->_width >= 640 && t->_height >= 400) ? 1 : 0;
    }
    malum_refresh_display_size(0);
    if (malum_matches_logical_display(t)) {
        return (t->_pixelFormat == 80u || t->_pixelFormat == 81u) ? 4 : 3;
    }
    if (t->_width == gDisplay.mode.width && t->_height == gDisplay.mode.height) {
        /* WindowServer's display surfaces are BGRA8/RGBA16F; BGRA8 wins over other formats. */
        return (t->_pixelFormat == 80u || t->_pixelFormat == 81u) ? 3 : 2;
    }
    if (t->_width >= 640 && t->_height >= 400) {
        /* Immediate probe on first frame after a live resolution switch in System Settings. */
        malum_refresh_display_size(1);
        if (malum_matches_logical_display(t)) {
            return (t->_pixelFormat == 80u || t->_pixelFormat == 81u) ? 4 : 3;
        }
    }
    if (t->_width >= gDisplay.mode.width && t->_height >= gDisplay.mode.height &&
        (uint64_t)t->_width * gDisplay.mode.height == (uint64_t)t->_height * gDisplay.mode.width)
        return 1;
    NSUInteger pf = t->_pixelFormat;
    if ((pf == 115u || pf == 80u || pf == 81u || pf == 554u || pf == 555u || pf == 70u || pf == 71u) &&
        malum_is_std_display_mode(t->_width, t->_height))
        return 1;
    return 0;
}

static int gPresentRejectLogs = 0;
static void malum_note_present_reject(MalumV3DTexture *t, const char *where) {
    if (!gIsWindowServer || !t || !t->_iosurface || t->_width < 640 || t->_height < 400) return;
    if (gPresentRejectLogs >= 48) return;
    ++gPresentRejectLogs;
    MALUM_PRESENT_LOG("reject %s target %lux%lu pf=%lu sid=%u (fb %ux%u) - not presented", where,
                      (unsigned long)t->_width, (unsigned long)t->_height, (unsigned long)t->_pixelFormat,
                      (unsigned)IOSurfaceGetID(t->_iosurface), gDisplay.mode.width, gDisplay.mode.height);
}

/* rv_tex_reback can set the handle on another thread: what it wrote before that must be visible too. */
static inline uint32_t rv_tex_handle(const MalumV3DTexture *t) {
    return MALUM_GPU_BINDS_BY_HANDLE ? __atomic_load_n(&t->_boHandle, __ATOMIC_ACQUIRE) : t->_boHandle;
}
static uint32_t rv_tex_reback(MalumV3DTexture *tex);
static inline uint32_t malum_tex_ensure_gpu_va(MalumV3DTexture *tex) {
    if (!tex) return 0u;
    if (malum_gpu_storage(rv_tex_handle(tex), tex->_gpuVa)) return tex->_gpuVa;
    if (tex->_viewOf) {
        tex->_gpuVa = malum_tex_ensure_gpu_va(tex->_viewOf);
        tex->_boHandle = rv_tex_handle(tex->_viewOf);
        return tex->_gpuVa;
    }
    if (tex->_rvTooLarge) return 0;
    if (tex->_iosurface && gDev.conn) {
        uint32_t sid = IOSurfaceGetID(tex->_iosurface);
        uint32_t h = 0, va = 0;
        if (sid && malum_import(gDev.conn, sid, &h, &va)) {
            tex->_boHandle = h;
            tex->_gpuVa = va;
            return va;
        }
    }
    /* made in host memory because the kernel refused its BO: ask again */
    if (tex->_rvBoMissed) return rv_tex_reback(tex);
    return 0u;
}

static inline BOOL rv_tex_ensure_bo(MalumV3DTexture *t) {
    const uint32_t va = malum_tex_ensure_gpu_va(t);
    return t && malum_gpu_storage(rv_tex_handle(t), va);
}

/* Raster storage of mip level 'level' of a texture (level 0: _contents/_pitch). NO for a
 * level the texture does not have. */
static BOOL malum_tex_level(MalumV3DTexture *t, NSUInteger level, uint8_t **p, NSUInteger *pitch,
                            NSUInteger *w, NSUInteger *h) {
    if (!t || !t->_contents) return NO;
    if (level == 0) {
        *p = (uint8_t *)t->_contents;
        *pitch = t->_pitch;
        *w = t->_width;
        *h = t->_height;
        return YES;
    }
    if (level >= t->_rvLevels || level >= RV_MAX_LEVELS) return NO;
    *p = (uint8_t *)t->_contents + t->_rvLvlOff[level];
    *pitch = t->_rvLvlPitch[level];
    *w = t->_width >> level ? t->_width >> level : 1;
    *h = t->_height >> level ? t->_height >> level : 1;
    return YES;
}
/* What a copy moves of a texture: its pixels, or one plane of a depth and stencil texture the driver
 * allocated. There a level's images are not rows of pixels: a stencil image is UIF S8, one of
 * Depth32Float_Stencil8 holds rows of depth (half the pitch) and then such a stencil image
 * (mfrp_s8_pitch, mfrp_zs_pitch). The values are those of MTLBlitOption. */
enum { RV_PLANE_PIXELS = 0, RV_PLANE_DEPTH = 1, RV_PLANE_STENCIL = 2 };
/* 'options' choose the plane of a combined texture: without any it is depth, as on Apple's GPU. */
static int rv_tex_plane(MalumV3DTexture *t, NSUInteger options) {
    MalumV3DTexture *root = rv_tex_root(t);
    if (root->_parentBuf || root->_iosurface) return RV_PLANE_PIXELS;
    if (root->_pixelFormat == 253) return RV_PLANE_STENCIL;
    if (root->_pixelFormat != 260) return RV_PLANE_PIXELS;
    return t->_pixelFormat == 261 || (options & RV_PLANE_STENCIL) ? RV_PLANE_STENCIL : RV_PLANE_DEPTH;
}
static NSUInteger rv_plane_bpp(MalumV3DTexture *t, int plane) {
    return plane == RV_PLANE_STENCIL ? 1 : plane == RV_PLANE_DEPTH ? 4 : malum_bpp(t->_pixelFormat);
}
/* one of the two is depth and stencil, and the other has no such plane to copy to or from */
static BOOL rv_planes_differ(MalumV3DTexture *a, MalumV3DTexture *b) {
    const int pa = rv_tex_plane(a, 0), pb = rv_tex_plane(b, 0);
    return (pa || pb) && rv_plane_bpp(a, pa) != rv_plane_bpp(b, pb);
}
/* Copy samples of such a plane to (load) or from linear rows. 'y' counts through the level's images,
 * as in rv_tex_mem. */
static void rv_tex_plane_move(MalumV3DTexture *t, int plane, NSUInteger level, NSUInteger x, NSUInteger y,
                              NSUInteger w, NSUInteger h, void *rows, NSUInteger pitch, BOOL load) {
    uint8_t *p = NULL;
    NSUInteger lp = 0, lw = 0, lh = 0;
    if (!malum_tex_level(t, level, &p, &lp, &lw, &lh)) return;
    if (t->_rvKind == 6 /* RV_TEX_2D_MS: the samples are stored as pixels */) lw *= 2, lh *= 2;
    p += y / lh * lh * lp;
    y %= lh;
    if (plane == RV_PLANE_STENCIL) {
        if (rv_tex_root(t)->_pixelFormat == 260) p += lh * lp / 2;
        mfrp_s8_move(p, (uint32_t)lw, (uint32_t)lh, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, rows,
                     (uint32_t)pitch, load);
        return;
    }
    p += y * lp / 2 + x * 4;
    for (NSUInteger r = 0; r < h; ++r) {
        uint8_t *image = p + r * lp / 2, *row = (uint8_t *)rows + r * pitch;
        memcpy(load ? row : image, load ? image : row, w * 4);
    }
}
/* texture types, the values of mfcs.h MFCS_TEX_* */
enum {
    RV_TEX_2D = 0,
    RV_TEX_1D = 1,
    RV_TEX_1D_ARRAY = 2,
    RV_TEX_2D_ARRAY = 3,
    RV_TEX_3D = 4,
    RV_TEX_CUBE = 5,
    RV_TEX_2D_MS = 6 /* 4x */,
    RV_TEX_CUBE_ARRAY = 7 /* 6 images per cube */
};
static const char *rv_kind_name(uint8_t k) {
    static const char *n[8] = {"2D", "1D",   "1D array",       "2D array",
                               "3D", "cube", "2D multisample", "cube array"};
    return k < 8 ? n[k] : "unknown";
}
static NSUInteger rv_kind_mtl(uint8_t k) {
    static const NSUInteger m[8] = {2u, 0u, 1u, 3u, 7u, 5u, 4u, 6u}; /* MTLTextureType */
    return k < 8 ? m[k] : 2u;
}
/* RV_TEX_* of a MTLTextureType; -1: multisample array, texture buffer or unknown */
static int rv_mtl_kind(NSUInteger tt) {
    switch (tt) {
    case 0:
        return RV_TEX_1D;
    case 1:
        return RV_TEX_1D_ARRAY;
    case 2:
        return RV_TEX_2D;
    case 3:
        return RV_TEX_2D_ARRAY;
    case 4:
        return RV_TEX_2D_MS;
    case 5:
        return RV_TEX_CUBE;
    case 6:
        return RV_TEX_CUBE_ARRAY;
    case 7:
        return RV_TEX_3D;
    default:
        return -1;
    }
}
/* images of mip level 'level': the array length, 6 per cube (of a cube array too: image 6 * index
 * + face, Metal's slice numbering), a 3D texture's depth at that level */
static NSUInteger rv_tex_imgs(MalumV3DTexture *t, NSUInteger level) {
    if (t->_rvKind == RV_TEX_3D) {
        const NSUInteger d = (t->_rvDepth ? t->_rvDepth : 1) >> level;
        return d ? d : 1;
    }
    return t->_rvImgs ? t->_rvImgs : 1;
}
/* image k of a copy region: the 3D texture's depth plane o.z + k, else the array slice / face */
static NSUInteger rv_img_of(MalumV3DTexture *t, NSUInteger slice, MTLOrigin o, NSUInteger k) {
    return t->_rvKind == RV_TEX_3D ? o.z + k : slice;
}
/* a copy region in the first image only (the 2D fast paths address image 0) */
static BOOL rv_img0(MalumV3DTexture *t, NSUInteger slice, MTLOrigin o, MTLSize sz) {
    return slice == 0 && o.z == 0 && sz.depth <= 1 && (void *)t != NULL;
}
/* Where the TFU finds level 0 of 't': its BO's GPU address and the offset of the texture's first
 * row in that BO. A view shares its root's BO from _rvViewBaseOff on; an IOSurface texture starts
 * where its contents sit in the surface (rv_tex_mem places blit copies the same way). NO for a
 * texture without a BO of its own (a buffer's linear texture). */
static BOOL rv_tex_tfu_image(MalumV3DTexture *t, MalumTfuImage *img) {
    if (!t || t->_parentBuf) return NO;
    (void)malum_tex_ensure_gpu_va(t);
    if (!t->_boHandle || !t->_gpuVa) return NO;
    NSUInteger base = t->_rvViewBaseOff;
    if (t->_iosurface && t->_contents && IOSurfaceGetBaseAddress(t->_iosurface))
        base = (NSUInteger)((uint8_t *)t->_contents - (uint8_t *)IOSurfaceGetBaseAddress(t->_iosurface));
    *img = (MalumTfuImage){t->_gpuVa, base, t->_pitch};
    return YES;
}
static NSUInteger rv_lvl_h(MalumV3DTexture *t, NSUInteger level) {
    return t->_height >> level ? t->_height >> level : 1;
}
static void rv_tex_io_refused(MalumV3DTexture *t, const char *what, MTLRegion r, NSUInteger level,
                              NSUInteger slice) {
    static int sLogs = 0;
    if (sLogs >= 16) return;
    ++sLogs;
    char b[300];
    snprintf(b, sizeof(b),
             "%s of a %lux%lu %s texture (%lu images): region (%lu,%lu,%lu)+%lux%lux%lu, level %lu, "
             "slice %lu has invalid bounds or strides: nothing copied",
             what, (unsigned long)t->_width, (unsigned long)t->_height, rv_kind_name(t->_rvKind),
             (unsigned long)rv_tex_imgs(t, 0), (unsigned long)r.origin.x, (unsigned long)r.origin.y,
             (unsigned long)r.origin.z, (unsigned long)r.size.width, (unsigned long)r.size.height,
             (unsigned long)r.size.depth, (unsigned long)level, (unsigned long)slice);
    malum_public_log(b);
}
/* Metal has no CPU access to multisample textures (replaceRegion / getBytes): nothing copied */
static void rv_tex_ms_cpu_refused(MalumV3DTexture *t, const char *what) {
    static int sLogs = 0;
    if (sLogs >= 8) return;
    ++sLogs;
    char b[200];
    snprintf(b, sizeof(b),
             "%s of a %lux%lu 4x texture: multisample textures have no CPU access in Metal: nothing copied",
             what, (unsigned long)t->_width, (unsigned long)t->_height);
    malum_public_log(b);
}
static inline uint32_t malum_tex_ensure_uif_va(MalumV3DTexture *tex) {
    if (!MALUM_GPU_HAS_UIF_SHADOWS) return 0;
    if (!tex || !gDev.conn || (tex->_pixelFormat != 80u && tex->_pixelFormat != 81u)) return 0u;
    if (tex->_viewOf) return 0u; /* a view's own sampling copy would miss writes through the root */
    if (tex->_width < 64 || tex->_height < 64 || (tex->_width & 15u) != 0 || (tex->_height & 7u) != 0) return 0u;
    uint32_t linVa = malum_tex_ensure_gpu_va(tex);
    if (!linVa) return 0u;
    if (!tex->_uifGpuVa) {
        uint32_t w = (uint32_t)tex->_width, h = (uint32_t)tex->_height;
        const uint32_t maxLevel = getenv("MALUM_NO_MIPS") ? 0 : malum_mip_count(w, h);
        const MalumSurface surface = malum_surface(malum_texture(w, h, maxLevel));
        uint64_t out3[3] = {0, 0, 0};
        if (malum_bo_create(gDev.conn, surface.bytes, out3) != KERN_SUCCESS) return 0u;
        tex->_uifBoHandle = (uint32_t)out3[0];
        tex->_uifGpuVa = (uint32_t)out3[1];
        tex->_uifLevel0Off = surface.base;
        tex->_uifMaxLevel = maxLevel;
        tex->_uifDirty = 1;
    }
    if (tex->_uifDirty) {
        if (tex->_boHandle) malum_bo_sync(gDev.conn, tex->_boHandle);
        const MalumTexture image =
            malum_texture((uint32_t)tex->_width, (uint32_t)tex->_height, tex->_uifMaxLevel);
        if (malum_upload_texture(gDev.conn, image, linVa, tex->_uifGpuVa + tex->_uifLevel0Off,
                                 (uint32_t)(tex->_pitch >> 2))) {
            tex->_uifDirty = 0;
        } else {
            return 0u;
        }
    }
    return tex->_uifGpuVa + tex->_uifLevel0Off;
}

@interface MalumV3DArchitecture : NSObject
- (NSString *)name;
@end

@implementation MalumV3DArchitecture
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (NSString *)name {
    return [NSString stringWithUTF8String:MALUM_GPU_ARCH_NAME];
}
@end

@interface MalumV3DMTLDevice : _MTLDevice {
    __weak id _wrapper;
    BOOL _allowLibrariesFromOtherPlatforms;
}
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (instancetype)initWithAcceleratorPort:(mach_port_t)port options:(uint64_t)opts;
- (void)_setAcceleratorService:(id)svc;
- (id)_acceleratorService;
- (mach_port_t)acceleratorPort;
- (void)_purgeDevice;
- (NSString *)name;
- (uint64_t)registryID;
- (BOOL)hasUnifiedMemory;
- (BOOL)isLowPower;
- (BOOL)isHeadless;
- (BOOL)isRemovable;
- (uint64_t)recommendedMaxWorkingSetSize;
- (NSUInteger)maxBufferLength;
- (NSUInteger)maxThreadgroupMemoryLength;
- (NSUInteger)maxArgumentBufferSamplerCount;
- (NSUInteger)currentAllocatedSize;
- (MTLSize)maxThreadsPerThreadgroup;
- (BOOL)supportsFamily:(NSInteger)family;
- (BOOL)supportsFeatureSet:(NSUInteger)fs;
- (BOOL)supportsTextureSampleCount:(NSUInteger)count;
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count;
- (id)newCommandQueue;
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCount;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithBytes:(const void *)ptr length:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithBytesNoCopy:(void *)ptr length:(NSUInteger)length options:(NSUInteger)options deallocator:(id)dealloc;
- (id)newTextureWithDescriptor:(id)desc;
- (id)newTextureWithDescriptor:(id)desc iosurface:(void *)iosurface plane:(NSUInteger)plane;
- (id)newDefaultLibrary;
- (id)newLibraryWithSource:(NSString *)src options:(id)opts error:(NSError **)err;
- (id)newLibraryWithData:(id)data error:(NSError **)err;
- (id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)err;
- (id)newRenderPipelineStateWithDescriptor:(id)desc error:(NSError **)err;
- (id)newDepthStencilStateWithDescriptor:(id)desc;
- (id)newSamplerStateWithDescriptor:(id)desc;
@end

static BOOL v3d_hw_rcl_clear_bgra(mach_port_t conn, MalumV3DTexture *tex, uint32_t bgra, double *outSec) {
    if (!MALUM_GPU_HAS_V3D_RENDERER) return NO;
    return tex && malum_clear(&gDev.clear, conn,
                              (MalumRenderTarget){
                                  .address = tex->_gpuVa,
                                  .handle = tex->_boHandle,
                                  .width = tex->_width,
                                  .height = tex->_height,
                                  .pitch = tex->_pitch,
                                  .clear = bgra,
                              },
                              outSec);
}
