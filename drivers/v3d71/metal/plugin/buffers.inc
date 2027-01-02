/* MTLBuffer, and the GPU mirrors of buffers in host memory.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* =========================================================================
 * Objective-C Implementations
 * ========================================================================= */
/* FREE_BO drops the kernel handle but cannot remove the user's IOKit
 * mapping. Unmap with the original memory type and address first. */
static void rv_unmap_owned_bo(mach_port_t conn, uint32_t handle, mach_vm_address_t addr) {
    kern_return_t kr = malum_bo_unmap(conn, handle, addr);
    if (kr != KERN_SUCCESS) {
        char msg[128];
        snprintf(msg, sizeof(msg), "V3D unmap failed for BO %u (0x%x)", handle, (unsigned)kr);
        malum_public_log(msg);
    }
}
/* currentAllocatedSize: up when a buffer gets its memory, down when it gives it back */
static void rv_note_alloc(int64_t bytes) {
    __atomic_add_fetch(&gDev.allocatedBytes, (uint64_t)bytes, __ATOMIC_RELAXED);
}
extern void *memmove(void *dst, const void *src, size_t n);
static inline void rv_heap_lock(rv_lock_t *l) {
    os_unfair_lock_lock(l);
}
static inline void rv_heap_unlock(rv_lock_t *l) {
    os_unfair_lock_unlock(l);
}
static rv_lock_t gRvMapLock;
static void rv_heap_release_range(MalumV3DHeap *h, NSUInteger off);
/* MALUM_CREATE_BUFFER. When the kernel refuses, this process gives back the GPU memory it only
 * keeps for reuse (mfrp_reclaim: shadow copies, pooled scratch, idle job pools) and asks again. */
static BOOL rv_create_bo(mach_port_t conn, uint64_t bytes, uint64_t out3[3]) {
    for (int attempt = 0;; ++attempt) {
        out3[0] = out3[1] = out3[2] = 0;
        if (malum_bo_create(conn, bytes, out3) == KERN_SUCCESS && out3[0]) return YES;
        if (attempt || !mfrp_reclaim()) return NO;
    }
}
static rv_lock_t gRvRebackLock;
/* A texture made in host memory because the kernel refused its BO (a transient shortage) moves into
 * a BO the next time the GPU needs it, so one refusal does not leave it without GPU memory for good.
 * At most every 100 ms per texture while the kernel keeps refusing. The host memory stays until
 * -dealloc: a caller may still hold a pointer into it. Returns the VA where available. Check the handle on a late-binding GPU. */
static uint32_t rv_tex_reback(MalumV3DTexture *t) {
    if (!t || malum_gpu_storage(rv_tex_handle(t), t->_gpuVa) || !t->_rvBoMissed || !t->_contents ||
        !gDev.conn)
        return t ? t->_gpuVa : 0u;
    const uint64_t now = rv_uptime_ns();
    if (now < __atomic_load_n(&t->_rvBoRetryNs, __ATOMIC_RELAXED)) return 0u;
    rv_heap_lock(&gRvRebackLock);
    if (malum_gpu_storage(t->_boHandle, t->_gpuVa) || !t->_rvBoMissed) {
        rv_heap_unlock(&gRvRebackLock);
        return t->_gpuVa;
    }
    t->_rvBoRetryNs = now + 100000000ull;
    const NSUInteger bytes = t->_allocationBytes ? t->_allocationBytes : 4096u;
    uint64_t out3[3];
    if (rv_create_bo(gDev.conn, bytes, out3)) {
        mach_vm_address_t addr = 0;
        mach_vm_size_t sz = 0;
        if (malum_bo_map(gDev.conn, (uint32_t)out3[0], &addr, &sz) == KERN_SUCCESS && addr && sz >= bytes) {
            if (t->_csMirH) {
                /* the compute mirror it ran from meanwhile is not needed any more */
                mfrp_wait_resource(t->_csMirH);
                mfcs_invalidate_bo(t->_csMirH);
                if (t->_csMirMap)
                    malum_bo_unmap(gDev.conn, t->_csMirH, (mach_vm_address_t)(uintptr_t)t->_csMirMap);
                malum_bo_free(gDev.conn, t->_csMirH);
                t->_csMirH = t->_csMirVa = 0;
                t->_csMirMap = NULL;
                t->_csMirLen = 0;
            }
            memcpy((void *)(uintptr_t)addr, t->_contents, bytes);
            rv_cs_mark(t->_contents, 0);
            t->_rvHostMem = t->_contents;
            t->_ownedBoMap = addr;
            t->_contents = (void *)(uintptr_t)addr;
            if (MALUM_GPU_BINDS_BY_HANDLE) {
                /* Other threads take the handle as ready without the lock, so it comes after everything else. */
                rv_tex_mark_cpu_wrote(t);
                __atomic_store_n(&t->_boHandle, (uint32_t)out3[0], __ATOMIC_RELEASE);
                t->_rvBoMissed = 0;
            } else {
                t->_boHandle = (uint32_t)out3[0];
                t->_rvBoMissed = 0;
                rv_tex_mark_cpu_wrote(t); /* the GPU reads it from memory first */
                __atomic_store_n(&t->_gpuVa, (uint32_t)out3[1], __ATOMIC_RELEASE);
            }
            static int sLogs = 0;
            if (sLogs < 16) {
                ++sLogs;
                char m[160];
                snprintf(m, sizeof(m),
                         "texture %lux%lu pf %lu moved into GPU memory after a refused allocation",
                         (unsigned long)t->_width, (unsigned long)t->_height, (unsigned long)t->_pixelFormat);
                malum_public_log(m);
            }
        } else {
            if (addr) malum_bo_unmap(gDev.conn, (uint32_t)out3[0], addr);
            malum_bo_free(gDev.conn, out3[0]);
        }
    }
    rv_heap_unlock(&gRvRebackLock);
    return t->_gpuVa;
}
static void *rv_buf_map(MalumV3DBuffer *b);
/* The CPU's view of a buffer, mapped when first asked for; NULL if there is none. */
static void *rv_buf_cpu(MalumV3DBuffer *b) {
    if (b && b->_iosurface && (gIsWindowServer || rv_async_passes())) mfrp_desktop_barrier();
    if (b) mfrp_wait_cpu(b->_boHandle, 1);
    return rv_buf_map(b);
}
static void *rv_buf_map(MalumV3DBuffer *b) {
    if (!b || b->_contents || (!b->_rvNoMap && !b->_rvHeap)) return b ? b->_contents : NULL;
    if (b->_rvHeap) {
        uint8_t *base = (uint8_t *)(MALUM_GPU_CLIENT_WAIT_WRITES_ONLY ? rv_buf_map(b->_rvHeap->_back)
                                                                      : rv_buf_cpu(b->_rvHeap->_back));
        if (base) b->_contents = base + b->_rvHeapOff;
        return b->_contents;
    }
    rv_heap_lock(&gRvMapLock);
    if (!b->_contents) {
        mach_vm_address_t addr = 0;
        mach_vm_size_t sz = 0;
        if (malum_bo_map(b->_conn, b->_boHandle, &addr, &sz) == KERN_SUCCESS && addr) {
            /* jobs before this one ran without cache maintenance: start from memory */
            malum_bo_sync(b->_conn, b->_boHandle);
            b->_ownedBoMap = addr;
            __atomic_store_n(&b->_contents, (void *)(uintptr_t)addr, __ATOMIC_RELEASE);
        } else {
            malum_public_log("V3D: a private buffer could not be mapped for the CPU");
        }
    }
    rv_heap_unlock(&gRvMapLock);
    return b->_contents;
}
/* The same for the client, which by Metal's rules does not change what an unfinished command buffer reads:
 * where supported, only queued GPU writes are waited for. */
#define rv_buf_client(b) (MALUM_GPU_CLIENT_WAIT_WRITES_ONLY ? rv_buf_client_read(b) : rv_buf_cpu(b))
static void *rv_buf_client_read(MalumV3DBuffer *b) {
    if (b && b->_boHandle && !b->_iosurface) {
        mfrp_wait_queued_access(b->_boHandle, 0, 0);
        return rv_buf_map(b);
    }
    return rv_buf_cpu(b);
}
extern BOOL class_addMethod(id cls, SEL name, void *imp, const char *types);
@interface NSObject (MalumResolve)
+ (BOOL)resolveInstanceMethod:(SEL)sel;
@end
/* the plug-in builds freestanding, without strstr */
static int rv_name_has(const char *n, const char *sub) {
    for (; *n; ++n) {
        const char *a = n, *b = sub;
        while (*b && *a == *b) {
            ++a;
            ++b;
        }
        if (!*b) return 1;
    }
    return 0;
}
/* an argument-less getter (no ':') whose name mentions a surface */
static int rv_is_surface_getter(const char *n) {
    if (rv_name_has(n, ":")) return 0;
    return rv_name_has(n, "IOSurface") || rv_name_has(n, "iosurface");
}
static void *rv_buf_null_getter(id self, SEL cmd) {
    (void)self;
    (void)cmd;
    return NULL;
}

/* -setOwnerWithIdentity: asks that a resource's memory be counted against another task: WebKit's GPU
 * process, which allocates for every page, names the page's process (ANGLE does it for each WebGL texture
 * and buffer). Nothing moves here: buffer objects are the kext's own allocations and are counted against
 * no task, so there is no charge to hand on. Answers like Apple's drivers (measured on an M1): 0, or
 * kIOReturnBadArgument without an identity. */
static int rv_set_owner(uint32_t identity) {
    return identity ? 0 : (int)0xE00002C2u;
}
@implementation MalumV3DBuffer
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (int)setOwnerWithIdentity:(uint32_t)identity {
    return rv_set_owner(identity);
}
- (instancetype)initWithDevice:(MalumV3DMTLDevice *)dev conn:(mach_port_t)conn length:(NSUInteger)len {
    return [self initWithDevice:dev conn:conn length:len noMap:NO];
}
- (instancetype)initWithDevice:(MalumV3DMTLDevice *)dev
                          conn:(mach_port_t)conn
                        length:(NSUInteger)len
                         noMap:(BOOL)noMap {
    self = [super init];
    if (!self) return nil;
    _device = dev; _conn = conn; _length = len ? len : 4096;
    const BOOL inBo = gDev.useHwBo || (MALUM_GPU_WS_BUFFERS_IN_BO && gDev.isWindowServer);
    if (inBo && _conn) {
        uint64_t out3[3] = {0, 0, 0};
        if (rv_create_bo(_conn, _length, out3)) {
            _boHandle = (uint32_t)out3[0]; _gpuVa = (uint32_t)out3[1];
            if (noMap && _boHandle && (MALUM_GPU_BINDS_BY_HANDLE || _gpuVa)) {
                _rvNoMap = YES;
                rv_note_alloc((int64_t)_length);
                return self;
            }
            mach_vm_address_t addr = 0; mach_vm_size_t sz = 0;
            if (malum_bo_map(_conn, _boHandle, &addr, &sz) == KERN_SUCCESS && addr) {
                _ownedBoMap = addr;
                _contents = (void *)(uintptr_t)addr;
                rv_note_alloc((int64_t)_length);
                return self;
            }
            malum_bo_free(_conn, _boHandle);
            _boHandle = 0; _gpuVa = 0;
        }
    }
    /* Fast cacheable host-coherent RAM (safe for unaligned SIMD/CoreAnimation access) */
    _contents = calloc(1, _length);
    if (!_contents) { [self release]; return nil; }
    rv_note_alloc((int64_t)_length);
    return self;
}
- (instancetype)initNoCopyWithDevice:(MalumV3DMTLDevice *)dev
                               bytes:(void *)ptr
                              length:(NSUInteger)len
                         deallocator:(id)dealloc {
    self = [super init];
    if (!self) return nil;
    _device = dev; _conn = 0; _length = len; _contents = ptr; _isNoCopy = YES;
    _deallocator = dealloc ? [dealloc copy] : nil;
    return self;
}
- (void)dealloc {
    if (_rvHeap) {
        if (!_rvAliasable) rv_heap_release_range(_rvHeap, _rvHeapOff);
        [_rvHeap release];
        _rvHeap = nil;
        _contents = NULL;
        _boHandle = 0;
        _gpuVa = 0;
        if (_label) [_label release];
        [super dealloc];
        return;
    }
    if (!_isNoCopy && !_iosurface && (_boHandle || _contents)) rv_note_alloc(-(int64_t)_length);
    if (_mirHandle) {
        mfrp_wait_resource(_mirHandle);
        if (MALUM_GPU_CACHES_BUFFER_BOS) mfcs_invalidate_bo(_mirHandle);
        if (_mirMap) malum_bo_unmap(gDev.conn, _mirHandle, (mach_vm_address_t)(uintptr_t)_mirMap);
        malum_bo_free(gDev.conn, _mirHandle);
        _mirHandle = 0;
        _mirVa = 0;
        _mirMap = NULL;
    }
    if (_iosurface && !(MALUM_GPU_BINDS_BY_HANDLE && _isNoCopy)) {
        /* the surface's memory: drop the V3D import, unlock, release; nothing to free */
        if (_boHandle && _conn) {
            if (MALUM_GPU_CACHES_BUFFER_BOS) mfrp_wait_resource(_boHandle);
            mfcs_invalidate_bo(_boHandle);
            malum_bo_free(_conn, _boHandle);
        }
        _boHandle = 0;
        _gpuVa = 0;
        _contents = NULL;
        IOSurfaceUnlock(_iosurface, _ioLockOpts, NULL);
        CFRelease(_iosurface);
        _iosurface = NULL;
        if (_label) [_label release];
        [super dealloc];
        return;
    }
    if (_isNoCopy) {
        if (_deallocator) {
            struct malum_block_literal *b = (struct malum_block_literal *)_deallocator;
            uintptr_t fn = (uintptr_t)b->invoke & 0x00007FFFFFFFFFFFULL;
            if (fn) ((void (*)(void *, void *, NSUInteger))fn)(b, _contents, _length);
            [_deallocator release];
            _deallocator = nil;
        }
        _contents = NULL;
    } else if (_boHandle && _conn) {
        mfrp_wait_resource(_boHandle);
        if (MALUM_GPU_CACHES_BUFFER_BOS) mfcs_invalidate_bo(_boHandle);
        if (_ownedBoMap) rv_unmap_owned_bo(_conn, _boHandle, _ownedBoMap);
        malum_bo_free(_conn, _boHandle);
    } else if (_contents) {
        free(_contents); _contents = NULL;
    }
    if (_label) [_label release];
    [super dealloc];
}
- (void *)contents {
    return rv_buf_client(self);
}
- (NSUInteger)length { return _length; }
- (uint64_t)gpuAddress {
    if (MALUM_GPU_BINDS_BY_HANDLE) return 0; // No stable GPU pointer before or across bindings.
    return _gpuVa ? (uint64_t)_gpuVa : (uint64_t)(uintptr_t)_contents;
}
/* MPSGraphTensorData asks buffers for their surface (Geekbench GPU crashed on the missing
 * selector). Only newBufferWithIOSurface: buffers have one; the rest answer NULL, like Apple's. */
- (void *)iosurface {
    return _iosurface;
}
/* MPSGraph also asks for ANE-side surfaces (_aneIOSurface and friends). A V3D buffer has none, so any
 * getter with IOSurface/iosurface in its name and no arguments answers NULL; each name is logged once. */
+ (BOOL)resolveInstanceMethod:(SEL)sel {
    const char *n = sel ? sel_getName(sel) : NULL;
    if (n && rv_is_surface_getter(n)) {
        char b[160];
        snprintf(b, sizeof(b), "MTLBuffer -%s: no surface on V3D, answering NULL", n);
        malum_public_log(b);
        return class_addMethod((id)self, sel, (void *)rv_buf_null_getter, "^v@:");
    }
    return [super resolveInstanceMethod:sel];
}
- (uint32_t)boHandle { return _boHandle; }
- (void)didModifyRange:(NSRange)range {
    if (!_boHandle || !_conn) return;
    /* -synchronizeResource: comes with an empty range and means all of it, as does a range that is not one */
    const BOOL part = range.length && range.location < _length && range.length <= _length - range.location;
    rv_set_cleaning();
    mfcs_clean(_conn, _boHandle,
               MALUM_GPU_BINDS_BY_HANDLE ? 0 : _gpuVa + (uint32_t)(part ? range.location : 0),
               part ? (uint32_t)range.length : 0, 1);
}
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLBuffer") == 0 || strcmp(pn, "MTLResource") == 0 || strcmp(pn, "MTLBufferSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (id)heap {
    return _rvHeap;
}
- (NSUInteger)heapOffset {
    return _rvHeap && _rvHeap->_type ? _rvHeapOff : 0;
} /* placement heaps only, as Apple */
- (BOOL)isAliasable {
    return _rvAliasable;
}
- (void)makeAliasable {
    if (!_rvHeap || _rvAliasable || _rvHeap->_type) return;
    _rvAliasable = YES;
    rv_heap_release_range(_rvHeap, _rvHeapOff);
}
- (NSUInteger)allocatedSize { return _length; }
- (NSUInteger)storageMode { return 0; }
- (NSUInteger)cpuCacheMode { return 0; }
- (NSUInteger)hazardTrackingMode {
    return 2; /* tracked: the default of a resource outside a heap */
}
- (NSUInteger)resourceOptions {
    return [self cpuCacheMode] | [self storageMode] << 4 | [self hazardTrackingMode] << 8;
}
- (NSUInteger)protectionOptions { return 0; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (NSUInteger)setPurgeableState:(NSUInteger)s { return s; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (id)newLinearTextureWithDescriptor:(id)desc offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    (void)bpi;
    return [self newTextureWithDescriptor:desc offset:off bytesPerRow:bpr];
}
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr {
    NSUInteger w = desc ? [desc width] : 64;
    NSUInteger h = desc ? [desc height] : 64;
    NSUInteger pf = desc ? [desc pixelFormat] : 80;
    if (!w) w = 1; if (!h) h = 1;
    NSUInteger bpp = malum_bpp(pf);
    if (malum_block_side(pf) > 1) return nil; // no linear Metal buffer view
    const BOOL texel = desc && [desc textureType] == 9; // MTLTextureTypeTextureBuffer
    const NSUInteger texels = texel ? w : 0;
    if (texel) h = (w + 4095) / 4096, w = 4096, bpr = w * bpp;
    NSUInteger pitch = bpr ? bpr : ((w * bpp + 63) & ~63UL);
    rv_buf_cpu(self);
    MalumV3DTexture *tex = [[MalumV3DTexture alloc] init];
    tex->_device = _device; tex->_conn = _conn;
    tex->_width = w; tex->_height = h; tex->_pitch = pitch; tex->_pixelFormat = pf;
    tex->_rvTexels = texels;
    tex->_bytesLen = (off < _length) ? (_length - off) : 0;
    if (_contents && off < _length && (texel || pitch * h <= tex->_bytesLen)) {
        tex->_parentBuf = [self retain];
        tex->_parentBufOff = off;
        tex->_contents = (uint8_t *)_contents + off;
        tex->_bytesLen = pitch * h;
    } else {
        tex->_contents = calloc(1, pitch * h ? pitch * h : 4096);
        tex->_bytesLen = pitch * h;
    }
    texture_resource_id(tex);
    return rv_tex_swizzled(tex, desc);
}
@end

extern void mfws_flush(void);
#include "mfws.h"
extern void mfws_flush_for(const struct mfws_use *uses, unsigned n);
extern void mfws_submit_for(const struct mfws_use *uses, unsigned n);
extern int mfws_submit_async(void);
extern uint64_t mfws_submit_nowait(void);
extern int mfws_wait_job(uint64_t seq);
static BOOL rv_gpu_clear(MalumV3DTexture *dstTex, float r, float g, float b, float a);
static BOOL rv_gpu_blit_tex(MalumV3DTexture *src, NSUInteger sx, NSUInteger sy, NSUInteger w, NSUInteger h,
                            MalumV3DTexture *dst, NSUInteger dx, NSUInteger dy);
static int rv_gpu_cs_capture_ex(MalumV3DTexture *src, MalumV3DTexture *dst, const uint8_t *u, NSUInteger ul,
                                int blendOver);
static int rv_gpu_cs_capture_ds(MalumV3DTexture *src, MalumV3DTexture *dst, const uint8_t *u, NSUInteger ul,
                                const uint8_t *u9, NSUInteger ul9);
static int rv_gpu_hdr_backdrop_quarter(MalumV3DTexture *src, MalumV3DTexture *dst, const uint8_t *u,
                                       NSUInteger ul, const uint8_t *u9, NSUInteger ul9, MTLSize grid,
                                       MTLSize group);
static int rv_gpu_cs_run_blur(const char *fn, MalumV3DTexture *src, MalumV3DTexture *dst, const uint8_t *u,
                              NSUInteger ul);

/* GPU memory of a buffer. A buffer normally is a BO. One without (newBufferWithBytesNoCopy:
 * wraps memory the application owns, e.g. a constant table in a framework's binary; or a
 * host allocation when no BO could be made) gets a mirror BO: the contents are copied into it
 * before every GPU job that uses the buffer (rv_buf_upload) and what the job changed is copied
 * back after it (rv_buf_writeback). Returns NO when the buffer has no GPU memory. */
static rv_lock_t gMirLock;
static inline void rv_mir_lock(void) {
    os_unfair_lock_lock(&gMirLock);
}
static inline void rv_mir_unlock(void) {
    os_unfair_lock_unlock(&gMirLock);
}
static inline BOOL rv_buffer_bound(const MalumV3DBuffer *b) {
    return b->_boHandle && (MALUM_GPU_BINDS_BY_HANDLE || b->_gpuVa);
}

// V3D already includes the heap displacement in its VA. Gallium needs it in the BO offset.
static inline uint32_t rv_heap_base(const MalumV3DBuffer *b) {
    return MALUM_GPU_BINDS_BY_HANDLE ? (uint32_t)b->_rvHeapOff : 0;
}

// The BO offset of a binding. Past the end of a heap's buffer come its neighbours, and the sum could wrap:
// UINT32_MAX is past every BO, so the back end refuses it.
static inline uint32_t rv_bind_offset(const MalumV3DBuffer *b, NSUInteger off) {
    if (MALUM_GPU_BINDS_BY_HANDLE && b->_rvHeap && off >= b->_length) return UINT32_MAX;
    return rv_heap_base(b) + (uint32_t)off;
}

// Shared GPU reads need one stable allocation identity. Imported
// surfaces can have multiple handles and a mirror upload is a CPU write.
static BOOL rv_owned_buffer(MalumV3DBuffer *b) {
    return b && rv_buffer_bound(b) && !b->_isNoCopy && !b->_iosurface && !b->_rvHeap;
}
static BOOL rv_owned_texture(MalumV3DTexture *t) {
    MalumV3DTexture *root = rv_tex_root(t);
    return root && root->_ownedBoMap && root->_boHandle && root->_boHandle == t->_boHandle &&
           !root->_iosurface && !root->_parentBuf;
}
static BOOL rv_buf_gpu(MalumV3DBuffer *b, uint32_t *handle, uint32_t *va) {
    *handle = 0;
    *va = 0;
    if (!b) return NO;
    if (rv_buffer_bound(b)) {
        *handle = b->_boHandle;
        *va = b->_gpuVa;
        return YES;
    }
    if (!b->_contents || !b->_length) return NO;
    rv_mir_lock();
    {
        /* WindowServer's buffers live in host memory (useHwBo is off there: its compositor reads
         * them on the CPU), so a GPU job that binds one - a QuartzCore pass run from its AIR,
         * a CoreImage kernel - needs the mirror as much as an application's buffer does */
        if (!b->_mirHandle && (gDev.useHwBo || gDev.isWindowServer) && gDev.conn) {
            uint64_t out3[3] = {0, 0, 0};
            if (rv_create_bo(gDev.conn, b->_length, out3)) {
                mach_vm_address_t addr = 0;
                mach_vm_size_t sz = 0;
                if (malum_bo_map(gDev.conn, (uint32_t)out3[0], &addr, &sz) == KERN_SUCCESS && addr &&
                    sz >= b->_length) {
                    b->_mirHandle = (uint32_t)out3[0];
                    b->_mirVa = (uint32_t)out3[1];
                    b->_mirMap = (void *)(uintptr_t)addr;
                    b->_mirMapLen = sz;
                    if (gDev.isWindowServer) {
                        static int sLogs = 0;
                        if (sLogs < 24) {
                            ++sLogs;
                            char m[160];
                            snprintf(m, sizeof(m), "GPU mirror for a %lu-byte host buffer",
                                     (unsigned long)b->_length);
                            malum_public_log(m);
                        }
                    }
                } else {
                    if (addr) malum_bo_unmap(gDev.conn, (uint32_t)out3[0], addr);
                    malum_bo_free(gDev.conn, out3[0]);
                }
            }
        }
        *handle = b->_mirHandle;
        *va = b->_mirVa;
    }
    rv_mir_unlock();
    return *handle != 0;
}
static void rv_buf_upload(MalumV3DBuffer *b) {
    if (!b || !b->_mirHandle || rv_buffer_bound(b)) return;
    rv_mir_lock();
    memcpy(b->_mirMap, b->_contents, b->_length);
    rv_mir_unlock();
    malum_bo_publish_mirror(gDev.conn, b->_mirHandle);
}
/* The same for a pass that may queue behind earlier ones (asyncpass). A mirror a queued pass
 * still reads (only passes that do not write their mirrors queue) keeps its bytes when host
 * memory holds the same, and otherwise is overwritten once that pass is done. Called with the
 * render back end locked only after it drained (rp_split), when nothing is queued. */
static void rv_buf_upload_ordered(MalumV3DBuffer *b) {
    if (!b || !b->_mirHandle || rv_buffer_bound(b)) return;
    if (mfrp_resource_busy(b->_mirHandle)) {
        rv_mir_lock();
        const int same = !memcmp(b->_mirMap, b->_contents, b->_length);
        rv_mir_unlock();
        if (same) return;
        mfrp_wait_resource(b->_mirHandle);
    }
    rv_buf_upload(b);
}
static void rv_buf_writeback(MalumV3DBuffer *b) {
    if (!b || !b->_mirHandle || rv_buffer_bound(b)) return;
    /* only what differs: the application's memory may be read-only (a constant table) */
    rv_mir_lock();
    const uint8_t *g = (const uint8_t *)b->_mirMap;
    uint8_t *c = (uint8_t *)b->_contents;
    const NSUInteger n = b->_length, chunk = 4096;
    for (NSUInteger o = 0; o < n; o += chunk) {
        const NSUInteger l = n - o < chunk ? n - o : chunk;
        if (memcmp(c + o, g + o, l)) memcpy(c + o, g + o, l);
    }
    rv_mir_unlock();
}
/* How many 4 KB chunks of [r.lo, r.hi) rv_buf_writeback would copy back (diag for skipped
 * read-only writebacks; "rpwbdiag" in malum_on). */
static NSUInteger rv_buf_stale_chunks(MalumV3DBuffer *b, MalumByteRange r) {
    if (!b || !b->_mirHandle || rv_buffer_bound(b)) return 0;
    r = malum_range_clip(r.lo, r.hi, b->_length);
    if (malum_range_is_empty(r)) return 0;
    rv_mir_lock();
    const uint8_t *g = (const uint8_t *)b->_mirMap;
    const uint8_t *c = (const uint8_t *)b->_contents;
    const NSUInteger n = (NSUInteger)r.hi, chunk = 4096;
    NSUInteger k = 0;
    for (NSUInteger o = (NSUInteger)r.lo; o < n; o += chunk) {
        const NSUInteger l = n - o < chunk ? n - o : chunk;
        if (memcmp(c + o, g + o, l)) ++k;
    }
    rv_mir_unlock();
    return k;
}
/* Copies [r.lo, r.hi) of a host buffer into its mirror. The caller syncs the mirror. */
static void rv_buf_upload_range(MalumV3DBuffer *b, MalumByteRange r) {
    if (!b || !b->_mirHandle || rv_buffer_bound(b)) return;
    r = malum_range_clip(r.lo, r.hi, b->_length);
    if (malum_range_is_empty(r)) return;
    rv_mir_lock();
    memcpy((uint8_t *)b->_mirMap + r.lo, (const uint8_t *)b->_contents + r.lo, (size_t)(r.hi - r.lo));
    rv_mir_unlock();
}
/* rv_buf_upload_range for a pass that may queue behind earlier ones (rv_buf_upload_ordered, for a
 * range): bytes a queued pass may still read are kept when host memory holds the same, and
 * otherwise overwritten once that pass is done. Returns whether it wrote to the mirror (the
 * caller syncs it then). */
static int rv_buf_upload_range_ordered(MalumV3DBuffer *b, MalumByteRange r, int ordered) {
    if (!b || !b->_mirHandle || rv_buffer_bound(b)) return 0;
    r = malum_range_clip(r.lo, r.hi, b->_length);
    if (malum_range_is_empty(r)) return 0;
    if (ordered && mfrp_range_busy(b->_mirHandle, r.lo, r.hi)) {
        rv_mir_lock();
        const int same = !memcmp((const uint8_t *)b->_mirMap + r.lo, (const uint8_t *)b->_contents + r.lo,
                                 (size_t)(r.hi - r.lo));
        rv_mir_unlock();
        if (same) return 0;
        mfrp_wait_range(b->_mirHandle, r.lo, r.hi);
    }
    rv_buf_upload_range(b, r);
    return 1;
}
/* an indexed draw's vertex fetch from a mirrored buffer, or its reads through a bounded pointer
 * argument (ptr): their extent depends on the indices, which are read from the index buffer's
 * mirror once that is uploaded (rv_ws_air_upload) */
struct rv_mirror_fetch {
    NSUInteger vb, ib; /* entries of the set */
    uint64_t voff, ioff, count;
    uint32_t stride, lo, hi;
    int64_t base;
    uint8_t isz, restart;
    /* ptr: [voff, voff + malum_affine_end(pc, pv, pi, psh, plim, V, I)), V from the indices */
    uint8_t ptr, psh, plim;
    uint8_t tally,
        slot; /* diagnostics: the pipeline's gRvMirTally entry + 1 (0: none), vertex n / fragment 16 + n */
    uint64_t pc, pv, pi, I;
};
/* a set of mirrored buffers a GPU job uses */
struct rv_mirror_set {
    MalumV3DBuffer **b;
    NSUInteger n, cap, uploaded;
    /* WindowServer AIR passes (ranged): per entry, the bytes the pass's draws can read
     * (rv_ws_air_note_draw); an entry noted with rv_mirror_note reads all of its buffer */
    MalumByteRange *rng;
    struct rv_mirror_fetch *fx;
    NSUInteger nfx, capfx;
    uint8_t ranged;
    uint8_t exact; /* rng of the entries from 'exactFrom' on is what was uploaded, all the pass reads */
    NSUInteger exactFrom;
};
/* b's entry, added if new (-1: not mirrored, or out of memory) */
static NSInteger rv_mirror_slot(struct rv_mirror_set *ms, MalumV3DBuffer *b) {
    if (!b || !b->_mirHandle || rv_buffer_bound(b)) return -1;
    for (NSUInteger i = 0; i < ms->n; ++i)
        if (ms->b[i] == b) return (NSInteger)i;
    if (ms->n == ms->cap) {
        NSUInteger cap = ms->cap ? ms->cap * 2 : 8;
        MalumV3DBuffer **nb = realloc(ms->b, cap * sizeof(*nb));
        if (!nb) return -1;
        ms->b = nb;
        if (ms->ranged) {
            MalumByteRange *nr = realloc(ms->rng, cap * sizeof(*nr));
            if (!nr) return -1;
            ms->rng = nr;
        }
        ms->cap = cap;
    }
    if (ms->ranged) ms->rng[ms->n] = malum_range_empty();
    ms->b[ms->n] = [b retain];
    return (NSInteger)ms->n++;
}
/* the bytes of b's entry the job reads grow by r */
static NSInteger rv_mirror_note_range(struct rv_mirror_set *ms, MalumV3DBuffer *b, MalumByteRange r) {
    const NSInteger i = rv_mirror_slot(ms, b);
    if (i >= 0 && ms->ranged) malum_range_add(&ms->rng[i], r);
    return i;
}
static void rv_mirror_note(struct rv_mirror_set *ms, MalumV3DBuffer *b) {
    if (b) (void)rv_mirror_note_range(ms, b, malum_range_clip(0, b->_length, b->_length));
}
static void rv_mirror_upload(struct rv_mirror_set *ms) {
    /* a queued render pass may still read one of the mirrors (asyncpass) */
    const int ordered = MALUM_GPU_ORDERED_MIRRORS || (rv_async_passes() && !rv_ws_mirror_queue());
    for (NSUInteger i = 0; i < ms->n; ++i) {
        if (ordered)
            rv_buf_upload_ordered(ms->b[i]);
        else
            rv_buf_upload(ms->b[i]);
    }
}
/* Render passes can submit during a draw as well as at barriers. Prepare only
 * newly retained mirrors: uploading again could overwrite a prior GPU store.
 * Also called under the backend lock. rv_buf_upload only uses the mirror
 * lock and the kernel cache-sync selector, never the Metal backend. */
static void rv_mirror_prepare_render(void *ctx) {
    struct rv_mirror_set *ms = ctx;
    const int ordered = MALUM_GPU_ORDERED_MIRRORS || rv_async_passes();
    for (; ms->uploaded < ms->n; ++ms->uploaded) {
        if (ordered)
            rv_buf_upload_ordered(ms->b[ms->uploaded]);
        else
            rv_buf_upload(ms->b[ms->uploaded]);
    }
}
static void rv_mirror_writeback(struct rv_mirror_set *ms) {
    for (NSUInteger i = 0; i < ms->n; ++i)
        rv_buf_writeback(ms->b[i]);
}
static void rv_mirror_free(struct rv_mirror_set *ms) {
    for (NSUInteger i = 0; i < ms->n; ++i)
        [ms->b[i] release];
    free(ms->b);
    free(ms->rng);
    free(ms->fx);
    const uint8_t ranged = ms->ranged;
    memset(ms, 0, sizeof(*ms));
    ms->ranged = ranged;
}
/* ranged mirror uploads (rv_mirror_upload_ranged, rv_mirror_note_draw: with the WindowServer AIR
 * pass below) */
typedef BOOL (*rv_mirror_viewed_fn)(void *ctx, MalumV3DBuffer *b);
static void rv_mirror_upload_ranged(struct rv_mirror_set *ms, int ranged, int ordered);
static void rv_mirror_note_draw(struct rv_mirror_set *ms, unsigned t, const struct mfrp_draw_state *st,
                                const struct mfrp_draw *dr, MalumV3DBuffer *const *bufs, NSUInteger nbufs,
                                MalumV3DBuffer *const *vbufs, MalumV3DBuffer *const *fbufs, unsigned nslots,
                                rv_mirror_viewed_fn viewed, void *ctx, MalumV3DBuffer *ib);
