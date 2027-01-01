/* Class interfaces, and which of the CPU and the GPU wrote a texture last.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* =========================================================================
 * Buffers, Textures, Library, Functions, Pipelines, States
 * ========================================================================= */
@class MalumV3DHeap;
@interface MalumV3DBuffer : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    mach_port_t _conn;
    uint32_t _boHandle;
    uint32_t _gpuVa;
    NSUInteger _length;
    void *_contents;
    BOOL _isNoCopy;
    id _deallocator;
    NSString *_label;
    /* GPU mirror of a buffer without a BO of its own (see rv_buf_gpu) */
    uint32_t _mirHandle, _mirVa;
    void *_mirMap;
    mach_vm_size_t _mirMapLen;
    /* newBufferWithIOSurface: the surface's memory (locked while the buffer lives); _boHandle /
     * _gpuVa are its V3D import (IMPORT_IOSURFACE) when the kernel could map it */
    void *_iosurface;
    uint32_t _ioLockOpts;
    mach_vm_address_t _ownedBoMap; /* only successful IOConnectMapMemory64 of our own BO */
    /* a buffer in a heap uses a range of the heap's BO; _noMap: a BO of its own the CPU has not
     * asked for (private storage). Both get _contents from rv_buf_cpu, when something needs it: memory the
     * CPU never maps needs no cache maintenance around every GPU job. */
    MalumV3DHeap *_rvHeap;
    NSUInteger _rvHeapOff;
    BOOL _rvNoMap, _rvAliasable;
}
- (instancetype)initWithDevice:(MalumV3DMTLDevice *)dev conn:(mach_port_t)conn length:(NSUInteger)len;
- (instancetype)initWithDevice:(MalumV3DMTLDevice *)dev
                          conn:(mach_port_t)conn
                        length:(NSUInteger)len
                         noMap:(BOOL)noMap;
- (instancetype)initNoCopyWithDevice:(MalumV3DMTLDevice *)dev
                               bytes:(void *)ptr
                              length:(NSUInteger)len
                         deallocator:(id)dealloc;
- (void *)contents;
- (NSUInteger)length;
- (uint64_t)gpuAddress;
- (uint32_t)boHandle;
- (void)didModifyRange:(NSRange)range;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

#define RV_MAX_LEVELS 15 /* = MFCS_MAX_LEVELS */
@interface MalumV3DTexture : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    mach_port_t _conn;
    uint32_t _boHandle;
    uint32_t _gpuVa;
    uint32_t _uifBoHandle;
    uint32_t _uifGpuVa;
    uint32_t _uifLevel0Off;
    uint32_t _uifMaxLevel;
    int _uifDirty;
    uint32_t _resSlot;
    uint64_t _resId;
    uint32_t _ioLockOpts;
    NSUInteger _width, _height, _pitch, _pixelFormat, _bytesLen;
    NSUInteger _rvTexels; /* a texture buffer's length, 0 for other textures; stored as rows of 4096 texels */
    void *_contents;
    void *_alphaContents;
    NSUInteger _alphaPitch, _alphaLen;
    void *_iosurface;
    int _rvSurfKind; /* IOSurface name: 0 not looked up, 1 CA framebuffer, 2 known offscreen, 3 unnamed, 4 other name */
    int _rvSurfTries; /* name look-ups so far (QuartzCore may name a surface after creating it) */
    char _rvSurfName[40];
    MalumV3DBuffer *_parentBuf;
    NSUInteger _parentBufOff;
    int _srcKind;
    float _offX, _offY;
    BOOL _hasOffOrigin;
    float *_depthBuf;
    /* WindowServer: GPU copy of a host-memory texture (no BO, IOSurface or buffer) bound to an
     * AIR compute kernel - CoreImage's small intermediates (see rv_cs_tex_mirror) */
    uint32_t _csMirH, _csMirVa;
    void *_csMirMap;
    NSUInteger _csMirLen;
    /* texture view (newTextureViewWithPixelFormat:...): the texture whose storage
     * this one reads under another pixel format; retained. Storage ivars are
     * copies of the root's, never owned (see -dealloc, -rvViewWithPixelFormat:...). */
    MalumV3DTexture *_viewOf;
    NSString *_label;
    /* mipmapped texture (descriptor mipmapLevelCount > 1) or mip-range view: levels 1.._rvLevels-1
     * are raster in the same memory after level 0, at byte offset _rvLvlOff[l] from _contents,
     * _rvLvlPitch[l] bytes per row (see malum_tex_level). _rvBaseLevel / _rvViewBaseOff record a
     * view's starting mip level and byte offset within the root texture's BO. */
    NSUInteger _rvLevels, _rvBaseLevel, _rvViewBaseOff;
    NSUInteger _allocationBytes; // complete mip chain for owned textures
    NSUInteger _rvLvlOff[RV_MAX_LEVELS], _rvLvlPitch[RV_MAX_LEVELS];
    /* GPU-to-GPU dirty tracking & persistent UIF shadow cache generation (always on root) */
    float _hdrWhite; // nits of 1.0 in an HDR display's buffer (BGR10A2)
    uint8_t _cpuDirty;
    uint8_t _gpuNeedsCpuSync;
    uint32_t _lastIosurfSeed;
    uint64_t _contentGen;
    /* 8-bit Y'CbCr storage (pixel formats 240/241/501/562 and 500/502/503, see rv_ycc_describe):
     * _rvYccOrder 0 = not Y'CbCr, 1 = Cb Y'0 Cr Y'1 ('2vuy'), 2 = Y'0 Cb Y'1 Cr ('yuvs'),
     * 3 = two planes (Y' plane, then Cb Cr plane: _alphaContents / _alphaPitch / _alphaLen with
     * _rvCw x _rvCh chroma samples);
     * _rvYccRaw: GBGR422/BGRG422 sample the raw components (R = Cr, G = Y', B = Cb);
     * else RGB through the kr/kb matrix in video or full range (the YCBCR8 formats). */
    uint8_t _rvYccOrder, _rvYccRaw, _rvYccFull;
    uint8_t
        _rvTooLarge; /* for V3D: a target WindowServer must not miss (rv_target_too_large), but nothing is drawn */
    float _rvYccKr, _rvYccKb;
    NSUInteger _rvCw, _rvCh;
    /* channel swizzle (METAL-GAPS C5): the descriptor's or the view's MTLTextureSwizzleChannels,
     * packed red | green << 8 | blue << 16 | alpha << 24; 0 = none (the identity). What shader reads
     * and samples return (mfcs_texture.swizzle); writes, blits, attachments and CPU access see the
     * stored channels, as in Metal. */
    uint32_t _rvSwizzle;
    /* texture type: RV_TEX_* (the MFCS_TEX_* values; 0 = 2D); its images per mip
     * level - _rvImgs (array length, 6 per cube) or, 3D, _rvDepth at level 0 halved per level -
     * stored one after the other, each _rvLvlPitch[l] x (level height) bytes (rv_tex_image); a
     * view's first array slice in its root texture. A 4x texture (RV_TEX_2D_MS) keeps its
     * samples as V3D's tile buffer stores them: rows of 2 x width pixels, 2 x height of them,
     * sample s of pixel (x, y) at (2x + (s & 1), 2y + (s >> 1)); _pitch is such a row's */
    uint8_t _rvKind;
    NSUInteger _rvImgs, _rvDepth, _rvBaseSlice;
    NSUInteger _ioPlane;           /* retained IOSurface root owns the selected plane */
    mach_vm_address_t _ownedBoMap; /* never set on texture views, imports or scanout wrappers */
    /* wanted a BO, got host memory (the kernel refused): rv_tex_reback tries again, not before
     * _rvBoRetryNs; once it moved into a BO, _rvHostMem is the old host memory (freed in dealloc) */
    uint8_t _rvBoMissed;
    uint64_t _rvBoRetryNs;
    void *_rvHostMem;
#if MALUM_GPU_CLEAN_TEXTURE_ONCE
    uint64_t _cleanedGen;
    uint32_t _cleanedHandle;
#endif
}
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)depth;
- (NSUInteger)mipmapLevelCount;
- (NSUInteger)sampleCount;
- (NSUInteger)arrayLength;
- (NSUInteger)pixelFormat;
- (NSUInteger)textureType;
- (void *)contents;
- (uint32_t)gpuVa;
- (uint32_t)boHandle;
- (uint64_t)gpuResourceID;
- (void)didModifyData;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr;
- (void)getBytes:(void *)dst bytesPerRow:(NSUInteger)bpr
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level;
@end

static _Atomic uint64_t gMalumTexGen = 0;

/* stagedamage: what changed in each scanout surface since its last conversion */
typedef unsigned int rv_sd_lock_t; /* os_unfair_lock: one 32-bit word, 0 = unlocked */
extern void os_unfair_lock_lock(void *lock);
extern void os_unfair_lock_unlock(void *lock);
typedef rv_sd_lock_t rv_lock_t; /* the plug-in's other locks */
#define os_unfair_lock rv_sd_lock_t
#define OS_UNFAIR_LOCK_INIT 0u
#include "stage_damage.inc"
#undef os_unfair_lock
#undef OS_UNFAIR_LOCK_INIT
/* texture 't' is written in a way the record cannot place: its surface is converted in full next time */
static inline void rv_tex_damage_all(MalumV3DTexture *t) {
    MalumV3DTexture *r = (t && t->_viewOf) ? t->_viewOf : t;
    if (gIsWindowServer && r && r->_iosurface) rv_sd_break(IOSurfaceGetID(r->_iosurface));
}

/* MTLTextureSwizzleChannels: four MTLTextureSwizzle (0 zero, 1 one, 2..5 red..alpha) */
typedef struct {
    uint8_t red, green, blue, alpha;
} RvSwizzleChannels;
#define RV_SWIZZLE_IDENTITY 0x05040302u
/* packed (red | green << 8 | ...) -> 0 for the identity, 0xffffffff for a value above 5 */
static uint32_t rv_swz_norm(uint32_t sw) {
    if (sw == RV_SWIZZLE_IDENTITY || !sw) return 0;
    for (int c = 0; c < 4; ++c)
        if (((sw >> (8 * c)) & 0xffu) > 5u) return 0xffffffffu;
    return sw;
}
extern void objc_msgSend(void);
/* the descriptor's swizzle, packed (the identity when it has none) */
static uint32_t rv_desc_swizzle(id desc) {
    if (!desc || ![desc respondsToSelector:@selector(swizzle)]) return RV_SWIZZLE_IDENTITY;
    const RvSwizzleChannels c = ((RvSwizzleChannels(*)(id, SEL))objc_msgSend)(desc, @selector(swizzle));
    return (uint32_t)c.red | (uint32_t)c.green << 8 | (uint32_t)c.blue << 16 | (uint32_t)c.alpha << 24;
}
/* Apply the validated descriptor swizzle. */
static id rv_tex_swizzled(id tex, id desc) {
    if (!tex) return tex;
    const uint32_t sw = rv_swz_norm(rv_desc_swizzle(desc));
    ((MalumV3DTexture *)tex)->_rvSwizzle = sw == 0xffffffffu ? 0 : sw;
    return tex;
}

static void rv_ycc_describe(id texObj) {
    MalumV3DTexture *t = (MalumV3DTexture *)texObj;
    if (!t) return;
    const NSUInteger pf = t->_pixelFormat;
    t->_rvYccOrder = 0;
    t->_rvYccRaw = 0;
    t->_rvYccFull = 0;
    t->_rvYccKr = 0.299f;
    t->_rvYccKb = 0.114f;
    if (pf == 240u || pf == 501u)
        t->_rvYccOrder = 2;
    else if (pf == 241u || pf == 562u)
        t->_rvYccOrder = 1;
    else if (((pf == 505u || pf == 543u) && t->_iosurface &&
              IOSurfaceGetPixelFormat(t->_iosurface) == 0x78343230u /* x420 */) ||
             (gIsWindowServer && pf >= 505u && pf <= 507u))
        t->_rvYccOrder = 3;
    else if (pf == 500u || pf == 502u || pf == 503u)
        t->_rvYccOrder = 3;
    else
        return;
    if (pf == 240u || pf == 241u || pf == 543u) {
        t->_rvYccRaw = 1;
        return;
    }
    if (!t->_iosurface) return; /* no surface: BT.601 video range */
    const uint32_t fcc = IOSurfaceGetPixelFormat(t->_iosurface);
    /* full range: 'yuvf' and the 2-plane '420f' / '422f' / '444f' (QuartzCore makes 500 from both
     * '420v' and '420f': the range is the surface's) */
    t->_rvYccFull = (fcc == 0x79757666u /* 'yuvf' */ || fcc == 0x34323066u /* '420f' */ ||
                     fcc == 0x34323266u /* '422f' */ || fcc == 0x34343466u /* '444f' */ ||
                     fcc == 0x78663230u /* 'xf20' */ || fcc == 0x78663232u /* 'xf22' */ ||
                     fcc == 0x78663434u /* 'xf44' */)
                        ? 1
                        : 0;
    id v = (id)IOSurfaceCopyValue(t->_iosurface, (void *)@"IOSurfaceYCbCrMatrix");
    const char *m = (v && [v isKindOfClass:[NSString class]]) ? [(NSString *)v UTF8String] : NULL;
    if (m && !strcmp(m, "ITU_R_709_2")) {
        t->_rvYccKr = 0.2126f;
        t->_rvYccKb = 0.0722f;
    } else if (m && !strcmp(m, "SMPTE_240M_1995")) {
        t->_rvYccKr = 0.212f;
        t->_rvYccKb = 0.087f;
    } else if (m && !strcmp(m, "ITU_R_2020")) {
        t->_rvYccKr = 0.2627f;
        t->_rvYccKb = 0.0593f;
    } else if (m && strcmp(m, "ITU_R_601_4") != 0) {
        /* a matrix this driver does not know: draw with BT.601 (Apple's default) and say so */
        static int sLogs = 0;
        if (sLogs < 8) {
            ++sLogs;
            char b[160];
            snprintf(b, sizeof(b), "Y'CbCr surface with unknown IOSurfaceYCbCrMatrix \"%.60s\": using BT.601",
                     m);
            malum_public_log(b);
        }
    }
    if (v) CFRelease((void *)v);
}
/* The second plane of a texture over plane 0 of a 2-plane IOSurface, for the texture and for each view
 * of all of it. A format that reads one plane only (R8 over the luma) gets none. */
static void rv_second_plane(id texObj, NSUInteger plane) {
    MalumV3DTexture *t = (MalumV3DTexture *)texObj;
    if (!t || !t->_iosurface || plane != 0 || IOSurfaceGetPlaneCount(t->_iosurface) < 2) return;
    const BOOL alpha = t->_pixelFormat == 550u || t->_pixelFormat == 551u;
    if (t->_rvYccOrder != 3 && !alpha) return;
    const size_t sw = IOSurfaceGetWidthOfPlane(t->_iosurface, 0);
    const size_t sh = IOSurfaceGetHeightOfPlane(t->_iosurface, 0);
    void *base = IOSurfaceGetBaseAddressOfPlane(t->_iosurface, 1);
    const size_t w = IOSurfaceGetWidthOfPlane(t->_iosurface, 1);
    const size_t h = IOSurfaceGetHeightOfPlane(t->_iosurface, 1);
    const size_t pitch = IOSurfaceGetBytesPerRowOfPlane(t->_iosurface, 1);
    if (!base || !sw || !sh || !w || !h) return;
    if (alpha) {
        /* the 8-bit alpha of RGB10A8_2P_XR10 (pf 550/551) */
        if (w != sw || h != sh || pitch < sw) return;
    } else {
        /* 2-plane Y'CbCr (pf 500/502/503, '420v'/'420f'/'422v'/'444v'): the Cb Cr plane, 2 bytes per
         * sample (read by mfws fetch_ycc2p only). A texture smaller than the surface covers the same
         * share of the chroma plane. */
        if (w > sw || h > sh || pitch < w * (malum_bpp(t->_pixelFormat) * 2u)) return;
        t->_rvCw = (t->_width * w + sw - 1u) / sw;
        t->_rvCh = (t->_height * h + sh - 1u) / sh;
    }
    t->_alphaContents = base;
    t->_alphaPitch = pitch;
    t->_alphaLen = pitch * h;
}
static inline uint64_t rv_uptime_ns(void) {
    return clock_gettime_nsec_np(RV_CLOCK_UPTIME_RAW);
}
static inline MalumV3DTexture *rv_tex_root(MalumV3DTexture *t) {
    return (t && t->_viewOf) ? t->_viewOf : t;
}
/* A shader reads one plane of a depth and stencil texture: which one, the format it is bound with says. */
static void rv_bind_plane(struct mfcs_texture *t, NSUInteger rootFormat) {
    if (rootFormat == 260 && t->pixel_format == 260)
        mfcs_bind_depth_plane(t);
    else if (t->pixel_format == 253 || (rootFormat == 260 && t->pixel_format == 261))
        (void)mfcs_bind_stencil_plane(t);
}
/* The surface a root texture's memory is in: its own, or that of the buffer it was made from. */
static inline void *rv_tex_surface(MalumV3DTexture *root) {
    return root->_parentBuf ? root->_parentBuf->_iosurface : root->_iosurface;
}
static inline uint32_t rv_ws_surface_id(MalumV3DTexture *t) {
    if (!gIsWindowServer) return 0;
    void *surface = rv_tex_surface(rv_tex_root(t));
    return surface ? IOSurfaceGetID(surface) : 0;
}
/* The surface behind a texture's memory whatever the process: two textures of one IOSurface can have
 * different handles. */
static inline uint32_t rv_surface_alias(MalumV3DTexture *t) {
    void *surface = rv_tex_surface(rv_tex_root(t));
    return surface ? IOSurfaceGetID(surface) : 0;
}
static int rv_off(const char *word);
/* Another process that reads this surface on the GPU (WindowServer, the iOS Simulator's display
 * blitter, any client caching per IOSurface) only sees new contents when the seed moves; Apple's
 * driver moves it with each write, by the GPU or by replaceRegion:. IOSurfaceIncrementSeed is not
 * exported, but an (AvoidSync) write lock/unlock bumps it. WindowServer's own surfaces keep their
 * damage tracking instead. "seedbump" in malum_off: off. */
static inline void rv_tex_bump_seed(MalumV3DTexture *r) {
    void *surface = rv_tex_surface(r);
    if (surface && !gIsWindowServer && !rv_off("seedbump") &&
        IOSurfaceLock(surface, 2u /* kIOSurfaceLockAvoidSync */, NULL) == KERN_SUCCESS)
        IOSurfaceUnlock(surface, 2u, NULL);
}
static inline void rv_tex_refresh_iosurf(MalumV3DTexture *t) {
    MalumV3DTexture *r = rv_tex_root(t);
    if (!r || !r->_iosurface) return;
    uint32_t seed = IOSurfaceGetSeed(r->_iosurface);
    if (seed != r->_lastIosurfSeed) {
        r->_lastIosurfSeed = seed;
        r->_cpuDirty = 1;
        r->_gpuNeedsCpuSync = 0;
        r->_contentGen = ++gMalumTexGen;
    }
}
static inline void rv_tex_mark_cpu_wrote(MalumV3DTexture *t) {
    MalumV3DTexture *r = rv_tex_root(t);
    if (!r) return;
    r->_cpuDirty = 1;
    r->_gpuNeedsCpuSync = 0;
    r->_uifDirty = 1;
    if (t != r) t->_uifDirty = 1;
    rv_tex_bump_seed(r);
    if (r->_iosurface) r->_lastIosurfSeed = IOSurfaceGetSeed(r->_iosurface);
    r->_contentGen = ++gMalumTexGen;
    rv_tex_damage_all(r);
    /* the surface's other textures have generations of their own (WindowServer tracks damage instead) */
    if (MALUM_GPU_HAS_UIF_SHADOWS && !gIsWindowServer) mfcs_surface_written(rv_surface_alias(r));
}
/* a draw whose rectangles the caller reports to rv_sd_draw(). Without 'bump' the GPU is still
 * drawing (a queued pass): the caller moves the seed once it is done (rv_tex_seed_done). */
static inline void rv_tex_finish_gpu_draw_ex(MalumV3DTexture *t, int skippedPostSync, uint64_t gen,
                                             int bump) {
    MalumV3DTexture *r = rv_tex_root(t);
    if (!r) return;
    r->_cpuDirty = 0;
    r->_gpuNeedsCpuSync = skippedPostSync ? 1 : 0;
    r->_uifDirty = 1;
    if (t != r) t->_uifDirty = 1;
    if (bump) rv_tex_bump_seed(r);
    if (r->_iosurface) r->_lastIosurfSeed = IOSurfaceGetSeed(r->_iosurface);
#if MALUM_GPU_CLEAN_TEXTURE_ONCE
    /* The GPU leaves nothing in the CPU's caches: a texture that was clean stays clean. */
    if (r->_cleanedGen == r->_contentGen) r->_cleanedGen = gen;
#endif
    r->_contentGen = gen;
}
static inline void rv_tex_finish_gpu_draw(MalumV3DTexture *t, int skippedPostSync, uint64_t gen) {
    rv_tex_finish_gpu_draw_ex(t, skippedPostSync, gen, 1);
}
/* The seed move rv_tex_finish_gpu_draw_ex left out, after the GPU finished. A move by anyone
 * else since then still reads as their write (rv_tex_refresh_iosurf). */
static inline void rv_tex_seed_done(MalumV3DTexture *r) {
    if (!r || !r->_iosurface) return;
    const uint32_t before = IOSurfaceGetSeed(r->_iosurface);
    rv_tex_bump_seed(r);
    if (before == r->_lastIosurfSeed) r->_lastIosurfSeed = IOSurfaceGetSeed(r->_iosurface);
}
static inline void rv_tex_mark_gpu_drew(MalumV3DTexture *t, int skippedPostSync) {
    rv_tex_finish_gpu_draw(t, skippedPostSync, ++gMalumTexGen);
}
static inline void rv_tex_mark_gpu_wrote(MalumV3DTexture *t, int skippedPostSync) {
    rv_tex_mark_gpu_drew(t, skippedPostSync);
    rv_tex_damage_all(t);
    if (MALUM_GPU_HAS_UIF_SHADOWS && !gIsWindowServer) mfcs_surface_written(rv_surface_alias(t));
}
/* "asyncpass" in malum_off: an application's passes wait as before - for their mirrors'
 * writeback, and on IOSurface targets - and texture copies and dependent passes run after a
 * CPU wait (mfrp_set_async). Without it, those wait only where the CPU needs the result. */
static inline int rv_async_passes(void) {
    return !rv_off("asyncpass");
}
/* The allocation a root texture's pixels are in: its buffer's, if it was made from one. */
static inline uint32_t rv_tex_memory(MalumV3DTexture *root) {
    return root->_parentBuf ? root->_parentBuf->_boHandle : root->_boHandle;
}
static inline void rv_tex_sync_for_cpu(MalumV3DTexture *t) {
    MalumV3DTexture *r = rv_tex_root(t);
    if (!r) return;
    /* any import of the surface may be queued (an application's, with asyncpass) */
    if (r->_iosurface && (gIsWindowServer || rv_async_passes())) mfrp_desktop_barrier();
    mfrp_wait_cpu(rv_tex_memory(r), 0);
    if (r->_gpuNeedsCpuSync && r->_boHandle && r->_conn) {
        uint64_t t0 = rv_uptime_ns();
        malum_bo_sync(r->_conn, r->_boHandle);
        mfcs_perf_add_sync(rv_uptime_ns() - t0, (uint64_t)r->_bytesLen, 0, 1, 0);
        r->_gpuNeedsCpuSync = 0;
    }
}
#if MALUM_GPU_CLEAN_TEXTURE_ONCE
static inline int rv_tex_cleaned(MalumV3DTexture *r) {
    if (!r->_boHandle || (!gIsWindowServer && r->_iosurface)) return 0;
    if (!r->_contentGen) r->_contentGen = ++gMalumTexGen;
    if (r->_cleanedGen == r->_contentGen && r->_cleanedHandle == r->_boHandle) return 1;
    const uint64_t gen = r->_contentGen;
    /* Not while queued work uses it. A clean texture the GPU then drew stays clean and doesn't get here. */
    mfrp_wait_queued_access(r->_boHandle, r->_iosurface ? IOSurfaceGetID(r->_iosurface) : 0u, 1);
    if (malum_bo_clean_for_gpu(r->_conn, r->_boHandle)) return 0;
    r->_cleanedGen = gen;
    r->_cleanedHandle = r->_boHandle;
    return 1;
}
#endif
static inline int rv_tex_is_gpu_clean(MalumV3DTexture *t) {
    if (!MALUM_GPU_CLEAN_TEXTURE_ONCE && !gIsWindowServer) return 0;
    if (!t) return 0;
    MalumV3DTexture *r = rv_tex_root(t);
    if (!r || r->_parentBuf) return 0;
    rv_tex_refresh_iosurf(r);
#if MALUM_GPU_CLEAN_TEXTURE_ONCE
    return (gIsWindowServer && r->_cpuDirty == 0) || rv_tex_cleaned(r);
#else
    return r->_cpuDirty == 0;
#endif
}
static inline uint64_t rv_tex_gen(MalumV3DTexture *t) {
    if (!t) return 0;
    MalumV3DTexture *r = rv_tex_root(t);
    if (!r || r->_parentBuf) return 0;
    rv_tex_refresh_iosurf(r);
    if (!r->_contentGen) r->_contentGen = ++gMalumTexGen;
    return r->_contentGen;
}

@interface MalumV3DArgumentEncoder : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    MalumV3DBuffer *_argBuf;
    NSUInteger _argOff;
    NSString *_label;
    uint8_t _scratch[256];
}
- (id)device;
- (NSUInteger)encodedLength;
- (NSUInteger)alignment;
- (void)setArgumentBuffer:(id)buf offset:(NSUInteger)off;
- (void)setArgumentBuffer:(id)buf startOffset:(NSUInteger)off arrayElement:(NSUInteger)el;
- (void)setBuffer:(id)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setBuffers:(const id *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)r;
- (void)setTexture:(id)tex atIndex:(NSUInteger)idx;
- (void)setTextures:(const id *)texs withRange:(NSRange)r;
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx;
- (void)setSamplerStates:(const id *)s withRange:(NSRange)r;
- (void *)constantDataAtIndex:(NSUInteger)idx;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

/* one MTLFunctionConstantValues entry as given: by name (name[0] != 0) or index, its
 * MTLDataType and raw bytes (vectors packed) */
struct RvFcVal {
    char name[64];
    int index;
    unsigned dt;
    unsigned size;
    uint8_t bytes[16];
};
@interface MalumV3DFunction : NSObject {
  @public
    NSString *_name;
    MalumV3DMTLDevice *_device;
    /* the indexed MTLFunctionConstantValues it was specialised with (raw first 4 bytes per value;
     * diagnostics - named ones get their index from the AIR, see _fcVals) */
    uint64_t _fcSet[2];
    uint32_t _fc[128];
    int _fcCount;
    /* the library function it was made from, when a MTLFunctionDescriptor gave it another name
     * (specializedName): Core Animation's backdrop capture kernels "Kbds*" are QuartzCore's
     * backdrop_capture_compute_tile_l* specialised with function constants */
    NSString *_airName;
    /* every constant value it was specialised with, resolved against the AIR's own
     * declarations (!air.function_constants) when a pipeline is made from it */
    struct RvFcVal *_fcVals;
    int _fcValCount;
    /* the Apple library its library was loaded from (RV_LIB_*; 0: not one of them): where
     * WindowServer's pipelines take the function's AIR from */
    int _rvSrc;
}
- (NSString *)name;
- (id)device;
- (NSUInteger)functionType;
@end

@interface MalumV3DLibrary : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    NSString *_label;
    int _rvSrc; /* RV_LIB_*: the Apple library (metallib) WindowServer loaded it from, 0: another */
}
- (id)newFunctionWithName:(NSString *)name;
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals error:(NSError **)err;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

@interface MalumV3DComputePipelineState : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    NSString *_fnName;
    void *_mfcs;              /* struct mfcs_pipeline: kernel translated from the function's AIR */
    NSString *_rvLabel;       /* the descriptor's label */
    NSUInteger _rvMaxThreads; /* the descriptor's maxTotalThreadsPerThreadgroup, 0 = none */
}
- (id)device;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
- (NSUInteger)threadExecutionWidth;
- (NSUInteger)staticThreadgroupMemoryLength;
@end

@interface MalumV3DRenderPipelineState : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    NSString *_label;
    NSString *_vertName;
    NSString *_fragName;
    /* Exact CPU composition (rv_*): vertex layout, blend state and shader classification */
    int _rvVs, _rvFs;
    int _rvVdValid;
    BOOL _packedVertexColor;
    uint8_t _rvAttrFmt[8], _rvAttrBuf[8];
    uint16_t _rvAttrOff[8];
    uint32_t _rvStride[8];
    uint8_t _rvStep[8];
    int _rvBlend;
    uint8_t _rvSrcRGB, _rvDstRGB, _rvOpRGB, _rvSrcA, _rvDstA, _rvOpA, _rvWriteMask;
    NSUInteger _rvColorPf;
    int _rvTexMatrix; /* QuartzCore texture matrix at vertex buffer 3 */
    int _rvQcOp, _rvQcIn0, _rvQcIn1;
    uint8_t _rvMipFour; /* bit s: stage image s has the filter "Fmb" (MFWS_MIP_FOUR) */
    int _rvGlassTint;   /* 1 fixed tint, 2 analytic shape, 3 texture-backed shape */
    int _rvPlusD;       /* "Bpld" in the fragment name: plus-darker blend done in the shader */
    int _rvTexFn;       /* RV_TF_*: extra texture-stage function ("Tmpc" luminance curve, ...) */
    int _rvBlendFn;     /* RV_BF_*: in-shader blend ("Bvcm" vibrant colour matrix of the destination) */
    int _rvFloatOut;    /* "Xhfcu": raw float output (SDF passes) */
    int _rvUnbounded;   /* output stage "X...u" (UberShader unbounded_range): RGB not clamped to [0, 1] */
    int _rvIgnoreColor; /* "Timg" (tfn=1) / "Tc33" (tfn=18): stage ignores vertex colour */
    int _rvBlurTaps;    /* != 0: QuartzCore blur/downsample fragment pass (tap layout in _rvBlurKind) */
    int _rvBlurKind;    /* RV_BLUR_*: how the real shader reads DownsampleBlurUniforms / NarrowBlurUniforms */
    int _rvLogged;
    uint64_t
        _fcSet[2]; /* fragment function constants, for the log (WindowServer: resolved against the AIR) */
    uint32_t _fc[128];
    void *_mfrp;     /* struct mfrp_pipeline: application pipeline translated from AIR */
    void *_rvAir;    /* WindowServer: RvWsAir, a QuartzCore pass run from its AIR (rv_ws_air_draw) */
    int _rvAirState; /* 0 none, 1 AIR found, 2 mfrp pipeline made, -1 failed (hand path, logged) */
    /* tile render pipeline (MTLTileRenderPipelineDescriptor): its tile function as an mfcs kernel
     * (MalumV3DComputePipelineState), the render targets of its tile memory and their formats */
    id _rvTileCs;
    uint32_t _rvTileRts;
    NSUInteger _rvTilePf[8];
    BOOL _rvTileTgMatch;
}
- (id)device;
- (NSString *)label;
@end

@interface MalumV3DDepthStencilState : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    BOOL _depthWrite;
    /* MTLDepthStencilDescriptor (application render pipelines) */
    uint8_t _depthCompare; /* MTLCompareFunction */
    uint8_t _stencilEnabled;
    uint8_t _st[2][6]; /* front, back: compare, fail, depth fail, pass, read mask, write mask */
}
- (id)device;
@end

@interface MalumV3DSamplerState : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    int _rvValid, _rvNormalized, _rvLinear;
    /* full descriptor (compute kernels sample through mfcs): MTLSamplerMinMagFilter,
     * MTLSamplerAddressMode, MTLSamplerBorderColor, MTLSamplerMipFilter */
    uint8_t _rvMinLinear, _rvMagLinear, _rvAddrS, _rvAddrT, _rvBorder, _rvMip;
    /* MTLSamplerAddressMode of r (3D textures), MTLCompareFunction (sample_compare) */
    uint8_t _rvAddrR, _rvCompare;
    /* lodMinClamp, lodMaxClamp, maxAnisotropy */
    float _rvLodMin, _rvLodMax;
    uint8_t _rvAniso;
}
- (id)device;
@end

@interface MalumV3DHeap : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    NSUInteger _size;
    NSUInteger _usedSize;
    NSUInteger _storageMode;
    NSUInteger _cpuCacheMode;
    NSUInteger _hazardTrackingMode;
    NSUInteger _type; /* MTLHeapType: 0 automatic, 1 placement */
    NSString *_label;
    /* the heap's memory, made with its first buffer (applications) */
    MalumV3DBuffer *_back;
    BOOL _backTried;
    rv_lock_t _lock;
    struct rv_span {
        NSUInteger off, len;
    } *_used; /* automatic heaps: ranges in use, by offset */
    NSUInteger _nUsed, _capUsed;
}
- (id)device;
- (NSUInteger)size;
- (NSUInteger)usedSize;
- (NSUInteger)currentAllocatedSize;
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment;
- (NSUInteger)storageMode;
- (NSUInteger)cpuCacheMode;
- (NSUInteger)hazardTrackingMode;
- (NSUInteger)type;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset;
- (id)newTextureWithDescriptor:(id)desc;
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)offset;
- (NSUInteger)setPurgeableState:(NSUInteger)state;
@end

@interface MalumV3DFence : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    NSString *_label;
}
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

@interface MalumV3DEvent : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    uint64_t _signaledValue; /* the value of an MTLEvent (newEvent) */
    NSString *_label;
    /* MTLSharedEvent: the value lives in a page that a mach memory entry (_entry, the handle's
     * eventPort) shares with other processes; _val points at it (or at _signaledValue) */
    volatile uint64_t *_val;
    void *_page;
    mach_port_t _entry;
    BOOL _shared;
}
- (id)device;
- (uint64_t)signaledValue;
- (void)setSignaledValue:(uint64_t)val;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end
static void rv_event_signal(MalumV3DEvent *e, uint64_t v, BOOL onlyRaise);
static inline uint64_t rv_event_value(MalumV3DEvent *e) {
    return __atomic_load_n(e->_val ? e->_val : &e->_signaledValue, __ATOMIC_ACQUIRE);
}

/* =========================================================================
 * Encoders, CommandBuffer, CommandQueue
 * ========================================================================= */
struct rv_cb_op {
    int kind; /* RV_OP_ENCODER (obj: MalumV3DRecEncoder), RV_OP_WAIT, RV_OP_SIGNAL (obj: event) */
    id obj;   /* retained */
    uint64_t value;
    /* RV_OP_WAIT from -encodeWaitForEvent:value:timeout: (0: no time limit); the deadline is set
     * when the queue reaches the wait (host seconds), armed once the wake-ups are requested */
    uint32_t timeoutMs;
    BOOL armed;
    double deadline;
};
struct rv_cb_signal {
    id ev; /* retained */
    uint64_t value;
};
enum { RV_OP_ENCODER = 1, RV_OP_WAIT = 2, RV_OP_SIGNAL = 3 };
struct rv_drawable {
    id drawable; /* retained */
    double time;
    int mode; /* 0 present, 1 at time, 2 after minimum duration */
};
@class MalumV3DCommandBuffer;
@interface MalumV3DCommandBuffer : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    id _queue;
    mach_port_t _conn;
    NSUInteger _status;
    double _gpuDurationSec;
    NSString *_label;
    struct rv_handlers _scheduled, _completed;
    /* Swift's await (rv_cb_await), under gRvAwaitLock: [0] scheduled, [1] completed */
    struct rv_handlers _rvAwait[2];
    BOOL _rvAwaitOver[2];
    /* encodeSignalEvent: values become visible when the command buffer completes, not at encode */
    struct rv_cb_signal *_sig;
    int _sigCount, _sigCap;
    MalumV3DTexture *_presentTex;
    int _presentRank; /* malum_present_rank() of _presentTex: 2 = exact FB size, 1 = same-aspect >= FB */
    BOOL _cpuWrotePresent;
    id _userDict;
    struct rv_handlers _committed;
    struct mfrp_ticket _renderTicket;
    uint64_t _lastTfuSeqno;
    /* IOSurface targets of queued passes (asyncpass, applications): their seeds move once the
     * passes are done (rv_render_barrier), so other readers do not take a frame still drawn */
#define RV_CB_MAX_SEEDS 16
    MalumV3DTexture *_rvSeedTex[RV_CB_MAX_SEEDS];
    int _rvSeedCount;
    /* what the passes kept back for a later part use (rv_cb_keep_used), until they are done */
    id *_rvUsed;
    NSUInteger _rvUsedCount, _rvUsedCap;
    char _rvErr[256];          /* first GPU work failure: status Error, -error describes it */
    double _gpuStart, _gpuEnd; /* host seconds (mach_absolute_time base) */
    /* presentDrawable: (applications): presented when the command buffer is scheduled */
    struct rv_drawable *_rvDrawables;
    int _rvDrawableCount, _rvDrawableCap;
    /* deferred execution (applications): from an encodeWaitForEvent: whose value has not been
     * reached on, the command buffer records its work (rv_cb_op) and runs it after -commit, in
     * queue order, once the waits are satisfied (rv_q_run) */
    BOOL _rvDefer, _rvDeferCounted;
    BOOL _rvReady;
    void *_rvScheduledGroup, *_rvCompletedGroup;
    int _rvOverlap;  /* RV_OVERLAP_*: -commit left the last GPU job or its handlers to rv_overlap_finish */
    void **_rvInUse; /* IOSurfaces its work uses (rv_cb_use) */
    unsigned _rvInUseCount, _rvInUseCap;
    struct rv_cb_op *_rvOps;
    int _rvNops, _rvCapOps, _rvPc;
    MalumV3DCommandBuffer *_rvNext;
    NSUInteger _rvProtection, _rvErrorOptions; /* what the application set */
}
- (id)blitCommandEncoder;
- (id)computeCommandEncoder;
- (id)renderCommandEncoderWithDescriptor:(id)desc;
- (void)commit;
- (void)waitUntilCompleted;
- (void)waitUntilScheduled;
- (NSUInteger)status;
- (double)GPUStartTime;
- (double)GPUEndTime;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (NSError *)error;
@end
static inline void rv_cb_wait_tfu(MalumV3DCommandBuffer *cb) {
    if (!MALUM_GPU_HAS_TFU || !cb || !cb->_lastTfuSeqno || !cb->_conn) return;
    uint64_t in[2] = {cb->_lastTfuSeqno, 5000000ULL};
    uint64_t out[6];
    uint32_t no = 6;
    (void)IOConnectCallScalarMethod(cb->_conn, MALUM_WAIT_SEQNO, in, 2, out, &no);
    cb->_lastTfuSeqno = 0;
}
static void rv_cb_seed_later(MalumV3DCommandBuffer *cb, MalumV3DTexture *r);
static void rv_cb_keep_used(MalumV3DCommandBuffer *cb, id const *objs, NSUInteger n);

@interface MalumV3DBlitCommandEncoder : NSObject {
  @public
    MalumV3DCommandBuffer *_cb;
    NSString *_label;
}
- (void)copyFromBuffer:(MalumV3DBuffer *)src
          sourceOffset:(NSUInteger)srcOff
              toBuffer:(MalumV3DBuffer *)dst
     destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size;
- (void)copyFromTexture:(MalumV3DTexture *)src
            sourceSlice:(NSUInteger)ss
            sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so
             sourceSize:(MTLSize)sz
              toTexture:(MalumV3DTexture *)dst
       destinationSlice:(NSUInteger)ds
       destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)do_;
- (void)synchronizeResource:(id)res;
- (void)endEncoding;
@end

@interface MalumV3DComputeCommandEncoder : NSObject {
  @public
    MalumV3DCommandBuffer *_cb;
    MalumV3DComputePipelineState *_pso;
    MalumV3DBuffer *_boundBufs[31];
    MalumV3DTexture *_boundTexs[16];
    uint8_t _inlineBytes[12][256];
    NSUInteger _inlineLens[12];
    NSUInteger _boundOffs[31];
    id _boundSamps[16];
    /* setSamplerState:lodMinClamp:lodMaxClamp:atIndex: the clamps that replace the sampler's */
    uint8_t _sampLodSet[16];
    float _sampLodMin[16], _sampLodMax[16];
    /* setBytes data of any size and slot (compute kernels from AIR) */
    uint8_t *_csBytes[31];
    NSUInteger _csBytesLen[31], _csBytesCap[31];
    /* explicit compute imageblock dimensions (setImageblockWidth:height:) */
    NSUInteger _ibWidth, _ibHeight;
    /* [[threadgroup(n)]] buffer lengths (setThreadgroupMemoryLength:atIndex:) */
    NSUInteger _tgLen[31];
    NSString *_label;
    NSUInteger _dispatchType; /* MTLDispatchType the encoder was made with */
    BOOL _usesIndirect;       /* useResource / useHeap: kernels may reach more than the bound resources */
    /* the plug-in's own copies: the bytes the dispatch uses of buffers 0 and 1, from their offsets on */
    uint32_t _rvTouch[2];
}
- (void)setComputePipelineState:(MalumV3DComputePipelineState *)pso;
- (void)setBuffer:(MalumV3DBuffer *)buf offset:(NSUInteger)offset atIndex:(NSUInteger)idx;
- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setTexture:(MalumV3DTexture *)tex atIndex:(NSUInteger)idx;
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx;
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg;
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg;
- (void)endEncoding;
@end

#include "encoder/textures.h"
#include "encoder/inline_data.h"
#include "encoder/geometry.h"

struct rv_mirror_set;
static void rv_app_tex(struct mfcs_texture *mt, id obj, struct rv_mirror_set *mir);
@interface MalumV3DRenderCommandEncoder : NSObject {
  @public
    MalumV3DCommandBuffer *_cb;
    MalumV3DTexture *_colorTex;
    MalumV3DRenderPipelineState *_pso;
    MalumV3DDepthStencilState *_dss;
    MalumV3DBuffer *_vbufs[16];
    NSUInteger _voffs[16];
    MalumV3DBuffer *_fbufs[16];
    NSUInteger _foffs[16];
    MalumEncoderTextures _textures;
    MalumInlineData _vertexData[8], _fragmentData[12];
    MTLViewport _vp;
    BOOL _hasVp;
    MTLScissorRect _scissor;
    BOOL _hasScissor;
    BOOL _cullBack;
    BOOL _hwPassActive;
    BOOL _wsHwPassActive;
    BOOL _cpuWrote;
    MalumV3DSamplerState *_fragSamp[16];
    /* tile render pipelines (-dispatchThreadsPerTile:): bound pipeline, the tile function's
     * bindings, the pass's tile size (0: 32) */
    MalumV3DRenderPipelineState *_tilePso;
    MalumV3DComputeCommandEncoder *_tileCE;
    uint32_t _tileW, _tileH;
    /* WindowServer draws from AIR: the open mfrp pass (struct mfrp_pass *), its target, the
     * buffers it reads and its draws so far (rv_ws_air_pass_end) */
    void *_airPass;
    MalumV3DTexture *_airDst;
    struct rv_mirror_set *_airMir;
    uint32_t _airDraws;
    /* a pass with more colour attachments than the first (SkyLight's 420v recording draws luma and
     * chroma at once): the others, and how all begin. Only draws from AIR fill them. */
    MalumV3DTexture *_moreTex[MFRP_MAX_RTS - 1];
    unsigned _targets; /* 0: only _colorTex */
    /* Drawing into the planes of a recording: several attachments, or one with chroma or 10-bit samples.
     * The built-in drawing knows neither, and the CPU of another process reads the result. */
    BOOL _planes;
    uint8_t _loads[MFRP_MAX_RTS]; /* MTLLoadAction, until the first pass has done it */
    double _clears[MFRP_MAX_RTS][4];
    /* A target of two Y'CbCr planes (ycbcr_target.inc): _colorTex is a picture of its colours, stored into the
     * planes when the encoder ends. _yccMarked: pixels not drawn are marked in it; _yccWrote: something was
     * drawn or cleared. The source is such a surface that a draw reads, as a picture. */
    MalumV3DTexture *_ycc, *_yccSource, *_yccSourceOf;
    BOOL _yccMarked, _yccWrote;
}
- (void)setRenderPipelineState:(id)pso;
- (void)setDepthStencilState:(id)dss;
- (void)setViewport:(MTLViewport)vp;
- (void)setScissorRect:(MTLScissorRect)rc;
- (void)setCullMode:(NSUInteger)mode;
- (void)setFrontFacingWinding:(NSUInteger)winding;
- (void)setVertexBuffer:(MalumV3DBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setFragmentBuffer:(MalumV3DBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setFragmentTexture:(id)tex atIndex:(NSUInteger)idx;
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)idx;
- (void)setFragmentTexture:(id)tex
            atTextureIndex:(NSUInteger)ti
              samplerState:(id)s
            atSamplerIndex:(NSUInteger)si;
- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount;
- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount instanceCount:(NSUInteger)icount;
- (void)endEncoding;
@end

@interface MalumV3DCommandQueue : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    mach_port_t _conn;
    NSString *_label;
    /* deferred execution: committed command buffers that recorded their work, in commit order */
    MalumV3DCommandBuffer *_rvHead, *_rvTail;
    int _rvDeferring; /* command buffers of this queue that defer and have not run yet */
    rv_lock_t _rvLock;
    int _rvRunning, _rvKick, _rvPosted;
    void *_rvSlots;
    NSUInteger _rvLimit;
}
- (id)commandBuffer;
- (id)commandBufferWithUnretainedReferences;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end
