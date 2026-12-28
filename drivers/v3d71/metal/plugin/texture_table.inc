/* Texture resource IDs, and small helpers to read descriptors and fill textures.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* =========================================================================
 * Metal 3 Texture ResourceID Table + Multi-Format Pixel Helpers
 * ========================================================================= */
static MalumTextureTable textures;
static rv_lock_t gTexLock;

static inline void malum_tex_lock(void) {
    os_unfair_lock_lock(&gTexLock);
}
static inline void malum_tex_unlock(void) {
    os_unfair_lock_unlock(&gTexLock);
}

static inline BOOL malum_is_cls(id obj, const char *clsName) {
    if (!obj) return NO;
    const char *cn = object_getClassName(obj);
    return cn && strcmp(cn, clsName) == 0;
}
static int rv_off_word(const char *word);
/* surfuse: WindowServer's commit can return while the GPU still has to read a window's or video's surface.
 * Such a surface counts as in use until the command buffer has completed, or its pool could give it back to the
 * producer, and the picture would show a later frame. "surfuse" in malum_off: not held. */
static void rv_cb_use(MalumV3DCommandBuffer *cb, id o) {
    if (!gIsWindowServer || !cb || !o) return;
    void *surface = NULL;
    if (malum_is_cls(o, "MalumV3DTexture")) {
        MalumV3DTexture *root = rv_tex_root((MalumV3DTexture *)o);
        surface = root->_parentBuf ? root->_parentBuf->_iosurface : root->_iosurface;
    } else if (malum_is_cls(o, "MalumV3DBuffer")) {
        surface = ((MalumV3DBuffer *)o)->_iosurface;
    }
    if (!surface) return;
    for (unsigned i = cb->_rvInUseCount; i-- > 0;)
        if (cb->_rvInUse[i] == surface) return;
    if (rv_off_word("surfuse")) return;
    if (cb->_rvInUseCount == cb->_rvInUseCap) {
        const unsigned cap = cb->_rvInUseCap ? 2 * cb->_rvInUseCap : 16;
        void **list = realloc(cb->_rvInUse, cap * sizeof(*list));
        if (!list) return;
        cb->_rvInUse = list;
        cb->_rvInUseCap = cap;
    }
    CFRetain(surface);
    IOSurfaceIncrementUseCount(surface);
    cb->_rvInUse[cb->_rvInUseCount++] = surface;
}
/* Its GPU work is done: before the completed handlers, as on other GPUs. */
static void rv_cb_unuse(MalumV3DCommandBuffer *cb) {
    for (unsigned i = 0; i < cb->_rvInUseCount; ++i) {
        IOSurfaceDecrementUseCount(cb->_rvInUse[i]);
        CFRelease(cb->_rvInUse[i]);
    }
    cb->_rvInUseCount = 0;
}

/* Typed messages to Metal descriptor objects (duck-typed: the selector may be missing) */
extern void objc_msgSend(void);
static NSUInteger rv_msg_u(id o, SEL sel, NSUInteger dflt) {
    if (!o || ![o respondsToSelector:sel]) return dflt;
    return ((NSUInteger(*)(id, SEL))objc_msgSend)(o, sel);
}
static id rv_msg_o(id o, SEL sel) {
    if (!o || ![o respondsToSelector:sel]) return nil;
    return ((id(*)(id, SEL))objc_msgSend)(o, sel);
}
static double rv_msg_d(id o, SEL sel, double dflt) {
    if (!o || ![o respondsToSelector:sel]) return dflt;
    return ((double (*)(id, SEL))objc_msgSend)(o, sel);
}
static float rv_msg_fl(id o, SEL sel, float dflt) {
    if (!o || ![o respondsToSelector:sel]) return dflt;
    return ((float (*)(id, SEL))objc_msgSend)(o, sel);
}
#define RV_FLT_MAX 3.40282347e38f                /* lodMaxClamp's default */
#define RV_NSU_MAX ((NSUInteger) ~(NSUInteger)0) /* MTLBufferLayoutStrideDynamic, MTLAttributeStrideStatic */
static MTLClearColor rv_msg_cc(id o, SEL sel) {
    MTLClearColor z = {0, 0, 0, 0};
    if (!o || ![o respondsToSelector:sel]) return z;
    return ((MTLClearColor(*)(id, SEL))objc_msgSend)(o, sel);
}

/* host time in seconds on the mach_absolute_time clock (what CACurrentMediaTime and
 * MTLCommandBuffer GPUStartTime/GPUEndTime use) */
struct MalumTimebase {
    uint32_t numer, denom;
};
extern int mach_timebase_info(struct MalumTimebase *info);
static double rv_host_seconds(void) {
    static double scale = 0.0;
    if (scale == 0.0) {
        struct MalumTimebase tb = {0, 0};
        mach_timebase_info(&tb);
        scale = (tb.numer && tb.denom) ? (double)tb.numer / (double)tb.denom * 1e-9 : 1e-9;
    }
    return (double)mach_absolute_time() * scale;
}
static inline void malum_assign_retained(id *slot, id obj, const char *clsName) {
    id valid = (obj && (!clsName || malum_is_cls(obj, clsName))) ? [obj retain] : nil;
    id old = *slot;
    *slot = valid;
    if (old) [old release];
}

static uint64_t texture_resource_id(MalumV3DTexture *texture) {
    if (!texture) return 0;
    malum_tex_lock();
    if (!texture->_resId) {
        texture->_resId = malum_publish_texture(&textures, texture);
        texture->_resSlot = malum_texture_slot(texture->_resId);
    }
    const uint64_t result = texture->_resId;
    malum_tex_unlock();
    return result;
}

static void retire_texture(MalumV3DTexture *texture) {
    if (!texture) return;
    malum_tex_lock();
    malum_retire_texture(&textures, texture->_resId, texture);
    texture->_resId = texture->_resSlot = 0;
    malum_tex_unlock();
}

static MalumV3DTexture *retain_texture(uint64_t token) {
    // Most words in an argument buffer are not texture handles.
    if ((token >> 32) != (malum_texture_tag >> 32) || !malum_texture_slot(token)) return nil;
    malum_tex_lock();
    MalumV3DTexture *texture = malum_find_texture(&textures, token);
    MalumV3DTexture *result = texture && texture->_contents ? [texture retain] : nil;
    malum_tex_unlock();
    return result;
}

static MalumBitmap texture_bitmap(MalumV3DTexture *tex) {
    return (MalumBitmap){tex->_contents, tex->_pitch,  tex->_bytesLen,
                         tex->_width,    tex->_height, tex->_pixelFormat};
}

static MalumCoverage texture_coverage(MalumV3DTexture *tex) {
    return (MalumCoverage){tex->_alphaContents, tex->_alphaPitch, tex->_alphaLen};
}

static NSUInteger malum_sample_nz(MalumV3DTexture *tex) {
    return tex ? malum_sample_content(texture_bitmap(tex), texture_coverage(tex)) : 0;
}

static void composite_texture(MalumBitmap target, MalumV3DTexture *texture, MalumLayer layer,
                              MalumClip bounds, bool blend) {
    malum_blit(target, texture_bitmap(texture), texture_coverage(texture), layer, bounds, blend);
}

static void dump_texture_rgb(const char *path, MalumV3DTexture *texture, uint32_t width, uint32_t height) {
    if (!path || !texture || !width || !height) return;
    MalumBitmap source = texture_bitmap(texture);
    if (!malum_bitmap_bounds(&source)) return;
    const MalumCoverage alpha = texture_coverage(texture);
    if (width > 1920) width = 1920;
    if (height > 1080) height = 1080;
    const int fd = open(path, 0x0601, 0644);
    if (fd < 0) return;
    char header[48];
    int bytes = snprintf(header, sizeof header, "P6\n%u %u\n255\n", width, height);
    if (bytes > 0) (void)write(fd, header, (size_t)bytes);
    uint8_t rgb[1920 * 3];
    for (unsigned y = 0; y < height; ++y) {
        malum_rgb_row(rgb, source, alpha, width, height, y);
        (void)write(fd, rgb, 3 * width);
    }
    close(fd);
}

static void fill_texture(MalumV3DTexture *dst, NSUInteger x, NSUInteger y, NSUInteger w, NSUInteger h,
                         uint32_t bgra, BOOL blend) {
    if (!dst || dst->_ioLockOpts == 1) return;
    malum_fill(texture_bitmap(dst), (MalumLayer){x, y, w, h}, bgra, blend);
}
