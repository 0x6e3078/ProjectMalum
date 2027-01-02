/* Blit work done by built-in kernels: mipmaps, fills, unaligned copies.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* -[MTLBlitCommandEncoder generateMipmapsForTexture:] on the GPU. Level l is made from level
 * l - 1 by kernel pectin_generate_mip (drivers/v3d71/air2v3d/runtime/mfcs_mip.metal: each texel the bilinear
 * sample of the level above at its normalised centre, sRGB formats filtered in linear space -
 * bit-exact with what Apple's GPUs compute, tests/graphics/mfcs/mip_capture.m). Its AIR is built in
 * (mfcs_mip_air.h) and mfcs translates it like any application kernel; each level is one
 * dispatch through the compute encoder (views of the two levels, a linear clamp-to-edge
 * sampler), in order, synchronously, like the other blit commands. What cannot run - a texture
 * that is not ours, a level view or format mfcs refuses - fails the command buffer with the
 * reason (status Error), as Metal reports GPU work that did not execute. 3D textures: kernel
 * pectin_generate_mip3d, the trilinear sample at each texel's centre (a 2x2x2 box), one dispatch
 * per level from 3D views - bit-exact with Apple's on Apple's GPU (mip_capture's 3d_* cases). */
#include "mfcs_mip_air.h"
#include "mfcs_mip3d_air.h"
#include "mfcs_fill_buffer_air.h"
#include "mfcs_copy_bytes_air.h"
#include "mfcs_ycbcr_store_air.h"
#include "mfcs_ycbcr_load_air.h"
#include "ycbcr_target.h"
/* The plug-in's built-in kernels (drivers/v3d71/air2v3d/runtime/mfcs_*.metal, AIR built in): translated once
 * by mfcs and run through the compute encoder like an application kernel. */
enum {
    RV_BUILTIN_MIP = 0,
    RV_BUILTIN_FILL = 1,
    RV_BUILTIN_COPY = 2,
    RV_BUILTIN_MIP3D = 3,
    RV_BUILTIN_YCC_STORE = 4,
    RV_BUILTIN_YCC_LOAD = 5,
    RV_BUILTIN_COUNT
};
static const struct {
    const unsigned char *air;
    size_t size;
    const char *name;
} kRvBuiltin[RV_BUILTIN_COUNT] = {
    {kMfcsMipAir, sizeof(kMfcsMipAir), MFCS_MIP_KERNEL},
    {kMfcsFillAir, sizeof(kMfcsFillAir), MFCS_FILL_KERNEL},
    {kMfcsCopyAir, sizeof(kMfcsCopyAir), MFCS_COPY_KERNEL},
    {kMfcsMip3DAir, sizeof(kMfcsMip3DAir), MFCS_MIP3D_KERNEL},
    {kMfcsYccStoreAir, sizeof(kMfcsYccStoreAir), MFCS_YCC_STORE_KERNEL},
    {kMfcsYccLoadAir, sizeof(kMfcsYccLoadAir), MFCS_YCC_LOAD_KERNEL},
};
static rv_lock_t gRvBuiltinLock; /* held while a kernel compiles */
static MalumV3DComputePipelineState *gRvBuiltinPso[RV_BUILTIN_COUNT];
static char gRvBuiltinErr[RV_BUILTIN_COUNT][256]; /* the translation failed: why (the AIR does not change) */
static MalumV3DSamplerState *gRvMipSampler;       /* linear, clamp to edge, normalised (the mip kernels') */
static MalumV3DComputePipelineState *rv_builtin_pipeline(int k, MalumV3DMTLDevice *dev, char *why,
                                                         size_t whyLen) {
    os_unfair_lock_lock(&gRvBuiltinLock);
    if (!gRvBuiltinPso[k] && !gRvBuiltinErr[k][0]) {
        char emsg[320];
        emsg[0] = 0;
        struct mfcs_pipeline *mp = NULL;
        if (!gDev.conn || !mfcs_init(gDev.conn))
            snprintf(emsg, sizeof(emsg), "V3D compute back end unavailable");
        else
            mp = mfcs_pipeline_create(kRvBuiltin[k].air, kRvBuiltin[k].size, kRvBuiltin[k].name, NULL, emsg,
                                      sizeof(emsg));
        if (MALUM_GPU_NEEDS_EXACT_SAMPLING && mp && k == RV_BUILTIN_MIP)
            /* each level is made from the one above, so the source is read at full precision
             * (RGB10A2 / 16-bit float: in the shader, not through the TMU's fp16 result) */
            mfcs_pipeline_set_exact_sampling(mp, 1u << 0);
        if (mp) {
            MalumV3DComputePipelineState *pso = [[MalumV3DComputePipelineState alloc] init];
            pso->_device = dev;
            pso->_fnName = [[NSString stringWithUTF8String:kRvBuiltin[k].name] retain];
            pso->_mfcs = mp;
            if ((k == RV_BUILTIN_MIP || k == RV_BUILTIN_MIP3D) && !gRvMipSampler) {
                MalumV3DSamplerState *s = [[MalumV3DSamplerState alloc] init];
                s->_device = dev;
                s->_rvValid = 1;
                s->_rvNormalized = 1;
                s->_rvLinear = 1;
                s->_rvMinLinear = 1;
                s->_rvMagLinear = 1;
                s->_rvAddrS = s->_rvAddrT = s->_rvAddrR = 0; /* MTLSamplerAddressModeClampToEdge */
                s->_rvMip = 0;
                gRvMipSampler = s;
            }
            __sync_synchronize();
            gRvBuiltinPso[k] = pso;
        } else {
            snprintf(gRvBuiltinErr[k], sizeof(gRvBuiltinErr[k]), "%s", emsg[0] ? emsg : "translation failed");
        }
    }
    MalumV3DComputePipelineState *pso = gRvBuiltinPso[k];
    if (!pso) snprintf(why, whyLen, "kernel %s: %s", kRvBuiltin[k].name, gRvBuiltinErr[k]);
    os_unfair_lock_unlock(&gRvBuiltinLock);
    return pso;
}

static void rv_blit_fail(MalumV3DCommandBuffer *cb, const char *what, const char *why) {
    char m[360];
    snprintf(m, sizeof(m), "%s %s", what, why);
    if (!cb->_rvErr[0]) snprintf(cb->_rvErr, sizeof(cb->_rvErr), "%s", m);
    static int sLogs = 0;
    if (sLogs < 20) {
        ++sLogs;
        malum_public_log(m);
    }
}
/* why a copy region of 't' is not one Metal allows (1, why written), else 0: an array slice / cube
 * face 'slice', or a 3D texture's depth planes o.z..o.z+sz.depth-1 */
static int rv_tex_region_why(MalumV3DTexture *t, NSUInteger slice, NSUInteger level, MTLOrigin o, MTLSize sz,
                             const char *side, char *why, size_t whyLen) {
    uint8_t *p = NULL;
    NSUInteger pitch = 0, w = 0, h = 0;
    const NSUInteger imgs = rv_tex_imgs(t, level);
    if (t->_rvKind == RV_TEX_3D ? slice != 0 : slice >= imgs) {
        snprintf(why, whyLen, "%s slice %lu: the %s texture has %lu slice(s)", side, (unsigned long)slice,
                 rv_kind_name(t->_rvKind), (unsigned long)(t->_rvKind == RV_TEX_3D ? 1 : imgs));
    } else if (t->_rvKind == RV_TEX_3D ? (o.z >= imgs || sz.depth > imgs - o.z) : (o.z || sz.depth != 1)) {
        snprintf(why, whyLen, "%s depth %lu+%lu: the %s texture is %lu deep at level %lu", side,
                 (unsigned long)o.z, (unsigned long)sz.depth, rv_kind_name(t->_rvKind),
                 (unsigned long)(t->_rvKind == RV_TEX_3D ? imgs : 1), (unsigned long)level);
    } else if (t->_rvYccOrder == 3) {
        snprintf(why, whyLen, "%s: copies of two-plane Y'CbCr textures (format %lu) are not supported", side,
                 (unsigned long)t->_pixelFormat);
    } else if (!malum_tex_level(t, level, &p, &pitch, &w, &h)) {
        snprintf(why, whyLen, "the %s %lux%lu texture has no level %lu", side, (unsigned long)t->_width,
                 (unsigned long)t->_height, (unsigned long)level);
    } else if (malum_block_side(t->_pixelFormat) > 1 &&
               (!malum_block_range(o.x, sz.width, w, malum_block_side(t->_pixelFormat)) ||
                !malum_block_range(o.y, sz.height, h, malum_block_side(t->_pixelFormat)))) {
        snprintf(why, whyLen, "%s region must cover whole compressed blocks or end at the mip edge", side);
    } else if (o.x > w || sz.width > w - o.x || o.y > h || sz.height > h - o.y) {
        snprintf(why, whyLen, "%s region (%lu,%lu)+%lux%lu is outside level %lu (%lux%lu)", side,
                 (unsigned long)o.x, (unsigned long)o.y, (unsigned long)sz.width, (unsigned long)sz.height,
                 (unsigned long)level, (unsigned long)w, (unsigned long)h);
    } else {
        return 0;
    }
    return 1;
}
/* The GPU memory of 't' as a buffer for pectin_copy_bytes (retained; nil + why): the rows of level
 * 'level' from pixel (x, y), at *off, *pitch bytes apart. A texture made from a buffer is that
 * buffer; a texture in a BO (its own, an IOSurface's V3D import) a buffer over the BO; one in host
 * memory a buffer over its rows, which the dispatch runs from a GPU mirror like any host-memory
 * binding (*host = 1: what the GPU wrote is copied back into the texture's memory). A stencil plane
 * (rv_tex_plane) gives a linear copy of the region, which rv_tex_stencil_store puts back. */
static MalumV3DBuffer *rv_tex_mem(MalumV3DTexture *t, int plane, NSUInteger level, NSUInteger x, NSUInteger y,
                                  NSUInteger rowBytes, NSUInteger rows, BOOL writes, NSUInteger *off,
                                  NSUInteger *pitch, int *host, char *why, size_t whyLen) {
    uint8_t *p = NULL;
    NSUInteger lp = 0, lw = 0, lh = 0;
    *host = 0;
    if (!t->_contents || !malum_tex_level(t, level, &p, &lp, &lw, &lh)) {
        snprintf(why, whyLen, "the %lux%lu texture has no memory for level %lu", (unsigned long)t->_width,
                 (unsigned long)t->_height, (unsigned long)level);
        return nil;
    }
    const NSUInteger side = malum_block_side(t->_pixelFormat);
    if (plane == RV_PLANE_STENCIL) {
        *host = 1;
        *off = 0;
        *pitch = (rowBytes + 63) & ~63UL;
        MalumV3DBuffer *b = [[MalumV3DBuffer alloc] initWithDevice:t->_device
                                                              conn:gDev.conn
                                                            length:*pitch * rows];
        if (!b || !rv_buf_cpu(b)) {
            snprintf(why, whyLen, "no memory for a %lux%lu stencil copy", (unsigned long)rowBytes,
                     (unsigned long)rows);
            [b release];
            return nil;
        }
        if (!writes) {
            if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
            rv_tex_sync_for_cpu(t);
            rv_tex_plane_move(t, plane, level, x, y, rowBytes, rows, b->_contents, *pitch, YES);
            [b didModifyRange:(NSRange){0, b->_length}];
        }
        return b;
    }
    NSUInteger image = 0; /* rows of depth: from the start of their image */
    if (plane == RV_PLANE_DEPTH) {
        if (t->_rvKind == RV_TEX_2D_MS) lh *= 2;
        image = y / lh * lh * lp;
        y %= lh;
        lp /= 2;
    }
    const NSUInteger at = (NSUInteger)(p - (uint8_t *)t->_contents) + image + (y / side) * lp +
                          (x / side) * rv_plane_bpp(t, plane);
    const NSUInteger extent = (rows - 1) * lp + rowBytes;
    *pitch = lp;
    if (t->_parentBuf) {
        *off = t->_parentBufOff + t->_rvViewBaseOff + at;
        return [t->_parentBuf retain];
    }
    (void)malum_tex_ensure_gpu_va(t); /* IOSurface: imported into the GPU address space */
    if (rv_tex_handle(t) && (MALUM_GPU_BINDS_BY_HANDLE || t->_gpuVa)) {
        NSUInteger base = t->_rvViewBaseOff; /* t->_contents in the BO */
        if (t->_iosurface && IOSurfaceGetBaseAddress(t->_iosurface))
            base = (NSUInteger)((uint8_t *)t->_contents - (uint8_t *)IOSurfaceGetBaseAddress(t->_iosurface));
        MalumV3DBuffer *b = [[MalumV3DBuffer alloc] initNoCopyWithDevice:t->_device
                                                                   bytes:(uint8_t *)t->_contents - base
                                                                  length:base + at + extent
                                                             deallocator:nil];
        b->_boHandle = t->_boHandle; /* not owned: _isNoCopy, no _conn */
        b->_gpuVa = t->_gpuVa;
        if (MALUM_GPU_BINDS_BY_HANDLE) b->_iosurface = t->_iosurface; // Borrow the alias with the handle.
        *off = base + at;
        return b;
    }
    if (writes && t->_iosurface && t->_ioLockOpts == 1u) {
        snprintf(why, whyLen, "the destination IOSurface is mapped read-only and has no V3D import");
        return nil;
    }
    *host = 1;
    *off = 0;
    return [[MalumV3DBuffer alloc] initNoCopyWithDevice:t->_device
                                                  bytes:(uint8_t *)t->_contents + at
                                                 length:extent
                                            deallocator:nil];
}
/* pectin_copy_bytes wrote the linear copy 'b' of a stencil region (rv_tex_mem): put it back */
static void rv_tex_stencil_store(MalumV3DTexture *t, int plane, NSUInteger level, NSUInteger x, NSUInteger y,
                                 NSUInteger rowBytes, NSUInteger rows, MalumV3DBuffer *b, NSUInteger pitch) {
    if (plane != RV_PLANE_STENCIL) return;
    void *linear = rv_buf_cpu(b);
    if (!linear) return;
    if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
    rv_tex_sync_for_cpu(t);
    rv_tex_plane_move(t, plane, level, x, y, rowBytes, rows, linear, pitch, NO);
    MalumV3DTexture *root = rv_tex_root(t);
    if (root->_boHandle && root->_conn) {
        uint8_t *lvlPtr = NULL;
        NSUInteger lp = 0, lw = 0, lh = 0;
        size_t syncOff = 0, syncLen = 0, boBase = 0, boOff = 0;
        BOOL usedRange = NO;
        const size_t cap = root->_allocationBytes ? root->_allocationBytes : root->_bytesLen;
        if (root->_gpuVa && root->_contents && malum_tex_level(t, level, &lvlPtr, &lp, &lw, &lh) &&
            lvlPtr >= (uint8_t *)root->_contents) {
            NSUInteger effW = lw, effH = lh;
            if (t->_rvKind == RV_TEX_2D_MS) effW *= 2, effH *= 2;
            const NSUInteger firstSlice = effH ? (y / effH) : 0;
            const NSUInteger lastSlice = (effH && rows) ? ((y + rows - 1) / effH) : firstSlice;
            const NSUInteger sliceCount = lastSlice - firstSlice + 1;
            const size_t lvlOff = (size_t)(lvlPtr - (uint8_t *)root->_contents);
            if (root->_parentBuf)
                boBase = root->_parentBufOff;
            else if (root->_iosurface && IOSurfaceGetBaseAddress(root->_iosurface))
                boBase = (size_t)((uint8_t *)root->_contents -
                                  (uint8_t *)IOSurfaceGetBaseAddress(root->_iosurface));
            if (malum_plane_byte_span(lvlOff, lp, effW, effH, firstSlice, sliceCount, 0, effH,
                                      RV_PLANE_STENCIL, root->_pixelFormat == 260, &syncOff, &syncLen) &&
                syncOff <= cap && syncLen <= cap - syncOff && syncLen <= UINT32_MAX &&
                !__builtin_add_overflow(boBase, syncOff, &boOff) &&
                boOff <= (size_t)UINT32_MAX - root->_gpuVa) {
                mfcs_clean(root->_conn, root->_boHandle, root->_gpuVa + (uint32_t)boOff, (uint32_t)syncLen,
                           0);
                usedRange = YES;
            }
        }
        if (!usedRange) malum_bo_sync(root->_conn, root->_boHandle);
    }
}
/* after pectin_copy_bytes wrote texture 't' (done) or failed to (WindowServer: its contents are stale) */
static void rv_blit_tex_wrote(MalumV3DTexture *t, int host, BOOL done) {
    if (!done) {
        if (gIsWindowServer && t->_contents) rv_cs_mark(t->_contents, 1);
        return;
    }
    if (host)
        rv_tex_mark_cpu_wrote(t);
    else
        rv_tex_mark_gpu_wrote(t, 0);
    if (gIsWindowServer && t->_contents) rv_cs_mark(t->_contents, 0);
    if (gIsWindowServer && t->_viewOf && t->_viewOf->_contents) rv_cs_mark(t->_viewOf->_contents, 0);
}
/* The bytes from the word at 'off' on that a copy of 'bytes' uses: no more than the buffer has. */
static uint32_t rv_copy_touch(MalumV3DBuffer *b, NSUInteger off, NSUInteger bytes) {
    const NSUInteger at = off & ~(NSUInteger)3u, has = b->_length > at ? b->_length - at : 0;
    if (bytes > has) bytes = has;
    return bytes <= 0xffffffffu ? (uint32_t)bytes : 0;
}
/* 'rows' rows of 'rowBytes' bytes from src+sOff (sPitch apart) to dst+dOff (dPitch apart) by
 * kernel pectin_copy_bytes (drivers/v3d71/air2v3d/runtime/mfcs_copy_bytes.metal; on Apple's GPU it writes the same
 * bytes as Apple's blits, tests/graphics/mfcs/copy_check.m): each side bound at the word of its first byte,
 * one thread per destination word, dispatches of at most 65535 threadgroups per dimension (the
 * CSD's limit) and 2 GiB of rows. YES if it ran; NO with why, or with the command buffer's error. */
static BOOL rv_blit_copy_rows(MalumV3DCommandBuffer *cb, MalumV3DBuffer *dst, NSUInteger dOff,
                              NSUInteger dPitch, MalumV3DBuffer *src, NSUInteger sOff, NSUInteger sPitch,
                              NSUInteger rowBytes, NSUInteger rows, char *why, size_t whyLen) {
    if (!rows || !rowBytes) return YES;
    MalumV3DComputePipelineState *pso = rv_builtin_pipeline(RV_BUILTIN_COPY, dst->_device, why, whyLen);
    if (!pso) return NO;
    MalumV3DComputeCommandEncoder *ce = [[MalumV3DComputeCommandEncoder alloc] init];
    ce->_cb = cb;
    [ce setComputePipelineState:pso];
    const int hadErr = cb->_rvErr[0] != 0;
    const NSUInteger maxBytes = (16u << 20) - 1024u; /* (3 + maxBytes + 3) / 4 words <= 65535 groups of 64 */
    const NSUInteger maxPitch = dPitch > sPitch ? dPitch : sPitch;
    NSUInteger maxRows = 65535u;
    if (maxPitch && maxRows > ((NSUInteger)1u << 31) / maxPitch) maxRows = ((NSUInteger)1u << 31) / maxPitch;
    if (!maxRows) maxRows = 1;
    BOOL ok = YES;
    for (NSUInteger r0 = 0; r0 < rows && ok; r0 += maxRows) {
        for (NSUInteger c0 = 0; c0 < rowBytes && ok; c0 += maxBytes) {
            const NSUInteger nr = rows - r0 < maxRows ? rows - r0 : maxRows;
            const NSUInteger nb = rowBytes - c0 < maxBytes ? rowBytes - c0 : maxBytes;
            const NSUInteger d = dOff + r0 * dPitch + c0, s = sOff + r0 * sPitch + c0;
            const NSUInteger words = (3u + nb + 3u) / 4u;
            const uint32_t prm[8] = {(uint32_t)(d & 3u), (uint32_t)(s & 3u), (uint32_t)nb,    (uint32_t)nr,
                                     (uint32_t)dPitch,   (uint32_t)sPitch,   (uint32_t)words, 0};
            [ce setBuffer:dst offset:d & ~(NSUInteger)3u atIndex:0];
            [ce setBuffer:src offset:s & ~(NSUInteger)3u atIndex:1];
            [ce setBytes:prm length:sizeof(prm) atIndex:2];
            /* the words of all threads; a source word that is not aligned takes the next one too */
            ce->_rvTouch[0] = rv_copy_touch(dst, d, (nr - 1) * dPitch + words * 4u);
            ce->_rvTouch[1] = rv_copy_touch(src, s, (nr - 1) * sPitch + (words + 1u) * 4u);
            const MTLSize threads = {words, nr, 1}, tg = {64, 1, 1};
            [ce dispatchThreads:threads threadsPerThreadgroup:tg];
            if (cb->_rvErr[0] && !hadErr) ok = NO; /* the dispatch failed: its reason is recorded */
        }
    }
    [ce setBuffer:nil offset:0 atIndex:0];
    [ce setBuffer:nil offset:0 atIndex:1];
    [ce release];
    return ok;
}

/* w x h stored pixels of a level of 'src' to a level of 'dst'; y counts through the images. A
 * combined texture's depth and stencil both move. */
static BOOL rv_blit_tex_rows(MalumV3DCommandBuffer *cb, MalumV3DTexture *src, NSUInteger sl, NSUInteger sx,
                             NSUInteger sy, MalumV3DTexture *dst, NSUInteger dl, NSUInteger dx, NSUInteger dy,
                             NSUInteger w, NSUInteger h, char *why, size_t whyLen) {
    int sp = rv_tex_plane(src, 0), dp = rv_tex_plane(dst, 0);
    const BOOL both = sp == RV_PLANE_DEPTH && dp == RV_PLANE_DEPTH;
    BOOL done = YES;
    for (int i = 0; i <= both && done; ++i) {
        if (i) sp = dp = RV_PLANE_STENCIL;
        const NSUInteger rowBytes = w * rv_plane_bpp(src, sp);
        NSUInteger sOff = 0, sPitch = 0, dOff = 0, dPitch = 0;
        int sHost = 0, dHost = 0;
        MalumV3DBuffer *sm =
            rv_tex_mem(src, sp, sl, sx, sy, rowBytes, h, NO, &sOff, &sPitch, &sHost, why, whyLen);
        MalumV3DBuffer *dm =
            sm ? rv_tex_mem(dst, dp, dl, dx, dy, rowBytes, h, YES, &dOff, &dPitch, &dHost, why, whyLen) : nil;
        done = NO;
        if (dm) {
            done = rv_blit_copy_rows(cb, dm, dOff, dPitch, sm, sOff, sPitch, rowBytes, h, why, whyLen);
            if (done) rv_tex_stencil_store(dst, dp, dl, dx, dy, rowBytes, h, dm, dPitch);
            rv_blit_tex_wrote(dst, dHost, done);
        }
        [sm release];
        [dm release];
    }
    return done;
}

@implementation MalumV3DBlitCommandEncoder (MalumBuiltinKernels)
- (void)generateMipmapsForTexture:(id)texture {
    if (!_cb || !texture) return;
    char why[300];
    why[0] = 0;
    if (!malum_is_cls(texture, "MalumV3DTexture")) {
        snprintf(why, sizeof(why), "the texture is not a V3D texture");
    } else {
        MalumV3DTexture *tex = (MalumV3DTexture *)texture;
        const NSUInteger levels = tex->_rvLevels > 1 ? tex->_rvLevels : 1;
        if (levels < 2) return; /* one level: nothing to generate */
        const BOOL is3d = tex->_rvKind == RV_TEX_3D; /* one 3D view per level, kernel pectin_generate_mip3d */
        const NSUInteger slices = is3d ? 1u : rv_tex_imgs(tex, 0);
        const NSUInteger vtype = is3d                                                           ? 7u
                                 : tex->_rvKind == RV_TEX_1D || tex->_rvKind == RV_TEX_1D_ARRAY ? 0u
                                                                                                : 2u;
        MalumV3DComputePipelineState *pso =
            rv_builtin_pipeline(is3d ? RV_BUILTIN_MIP3D : RV_BUILTIN_MIP, tex->_device, why, sizeof(why));
        MalumV3DSamplerState *ss = gRvMipSampler;
        if (pso) {
            MalumV3DComputeCommandEncoder *ce = [[MalumV3DComputeCommandEncoder alloc] init];
            ce->_cb = _cb;
            [ce setComputePipelineState:pso];
            [ce setSamplerState:ss atIndex:0];
            const int hadErr = _cb->_rvErr[0] != 0;
            for (NSUInteger q = 0; q < levels * slices && !(!hadErr && _cb->_rvErr[0]); ++q) {
                const NSUInteger l = 1 + q / slices;
                if (l >= levels) break;
                const NSRange src = {l - 1, 1}, dst = {l, 1}, slice = {q % slices, 1};
                MalumV3DTexture *sv = [tex rvViewWithPixelFormat:tex->_pixelFormat
                                                     textureType:vtype
                                                          levels:src
                                                          slices:slice
                                                         swizzle:0x05040302u];
                MalumV3DTexture *dv = [tex rvViewWithPixelFormat:tex->_pixelFormat
                                                     textureType:vtype
                                                          levels:dst
                                                          slices:slice
                                                         swizzle:0x05040302u];
                if (!sv || !dv) {
                    snprintf(why, sizeof(why), "level %lu of the %lux%lu format %lu texture has no view",
                             (unsigned long)(sv ? l : l - 1), (unsigned long)tex->_width,
                             (unsigned long)tex->_height, (unsigned long)tex->_pixelFormat);
                    [sv release];
                    [dv release];
                    break;
                }
                [ce setTexture:sv atIndex:0];
                [ce setTexture:dv atIndex:1];
                const MTLSize threads = {dv->_width, dv->_height, is3d ? rv_tex_imgs(dv, 0) : 1u};
                const MTLSize tg = is3d ? (MTLSize){4, 4, 4} : (MTLSize){8, 8, 1};
                [ce dispatchThreads:threads threadsPerThreadgroup:tg];
                [sv release];
                [dv release];
                if (!hadErr && _cb->_rvErr[0]) break; /* the dispatch failed: its reason is recorded */
            }
            [ce setTexture:nil atIndex:0];
            [ce setTexture:nil atIndex:1];
            [ce release];
        }
    }
    if (why[0]) {
        char m[340];
        snprintf(m, sizeof(m), "generateMipmapsForTexture: %s", why);
        if (!_cb->_rvErr[0]) snprintf(_cb->_rvErr, sizeof(_cb->_rvErr), "%s", m);
        static int sLogs = 0;
        if (sLogs < 20) {
            ++sLogs;
            malum_public_log(m);
        }
    }
}
/* -fillBuffer:range:value: on V3D: kernel pectin_fill_buffer (drivers/v3d71/air2v3d/runtime/mfcs_fill_buffer.metal;
 * on Apple's GPU it writes the same bytes as Apple's fillBuffer, tests/graphics/mfcs/fill_check.m). The
 * buffer is bound at the word holding the range's first byte; one thread per 4-byte word, the
 * partly covered first and last words written only in the range's bytes. A host-memory buffer
 * runs through its GPU mirror like any compute binding. In order and synchronous, like the
 * other blit commands; what cannot run fails the command buffer with the reason. */
- (void)fillBuffer:(MalumV3DBuffer *)buffer range:(NSRange)range value:(uint8_t)value {
    if (!_cb || !buffer || !range.length) return;
    char why[300];
    why[0] = 0;
    if (!malum_is_cls(buffer, "MalumV3DBuffer")) {
        snprintf(why, sizeof(why), "the buffer is not a V3D buffer");
    } else {
        MalumV3DBuffer *buf = (MalumV3DBuffer *)buffer;
        if (range.location > buf->_length || range.length > buf->_length - range.location) {
            snprintf(why, sizeof(why), "range %lu+%lu is outside the %lu-byte buffer",
                     (unsigned long)range.location, (unsigned long)range.length, (unsigned long)buf->_length);
        } else {
            MalumV3DComputePipelineState *pso =
                rv_builtin_pipeline(RV_BUILTIN_FILL, buf->_device, why, sizeof(why));
            if (pso) {
                MalumV3DComputeCommandEncoder *ce = [[MalumV3DComputeCommandEncoder alloc] init];
                ce->_cb = _cb;
                [ce setComputePipelineState:pso];
                const int hadErr = _cb->_rvErr[0] != 0;
                /* at most 65535 threadgroups of 64 words per dispatch (the CSD's limit) */
                const NSUInteger chunkWords = 65535u * 64u;
                NSUInteger word = range.location & ~(NSUInteger)3u; /* byte offset of the bound word */
                NSUInteger head = range.location & 3u, left = range.length;
                while (left) {
                    const NSUInteger words = (head + left + 3u) / 4u;
                    const NSUInteger runWords = words < chunkWords ? words : chunkWords;
                    const NSUInteger runBytes = runWords * 4u - head < left ? runWords * 4u - head : left;
                    const uint32_t prm[4] = {(uint32_t)head, (uint32_t)runBytes, value * 0x01010101u, 0};
                    [ce setBuffer:buf offset:word atIndex:0];
                    [ce setBytes:prm length:sizeof(prm) atIndex:1];
                    const MTLSize threads = {runWords, 1, 1}, tg = {64, 1, 1};
                    [ce dispatchThreads:threads threadsPerThreadgroup:tg];
                    if (!hadErr && _cb->_rvErr[0]) break; /* the dispatch failed: its reason is recorded */
                    word += runWords * 4u;
                    left -= runBytes;
                    head = 0;
                }
                [ce setBuffer:nil offset:0 atIndex:0];
                [ce release];
            }
        }
    }
    if (why[0]) {
        char m[340];
        snprintf(m, sizeof(m), "fillBuffer:range:value: %s", why);
        if (!_cb->_rvErr[0]) snprintf(_cb->_rvErr, sizeof(_cb->_rvErr), "%s", m);
        static int sLogs = 0;
        if (sLogs < 20) {
            ++sLogs;
            malum_public_log(m);
        }
    }
}
@end
