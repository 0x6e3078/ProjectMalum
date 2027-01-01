/* MTLBlitCommandEncoder: copies.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
static int rv_tex_region_why(MalumV3DTexture *t, NSUInteger slice, NSUInteger level, MTLOrigin o, MTLSize sz,
                             const char *side, char *why, size_t whyLen);
static MalumV3DBuffer *rv_tex_mem(MalumV3DTexture *t, int plane, NSUInteger level, NSUInteger x, NSUInteger y,
                                  NSUInteger rowBytes, NSUInteger rows, BOOL writes, NSUInteger *off,
                                  NSUInteger *pitch, int *host, char *why, size_t whyLen);
static void rv_tex_stencil_store(MalumV3DTexture *t, int plane, NSUInteger level, NSUInteger x, NSUInteger y,
                                 NSUInteger rowBytes, NSUInteger rows, MalumV3DBuffer *b, NSUInteger pitch);
static BOOL rv_blit_tex_rows(MalumV3DCommandBuffer *cb, MalumV3DTexture *src, NSUInteger sl, NSUInteger sx,
                             NSUInteger sy, MalumV3DTexture *dst, NSUInteger dl, NSUInteger dx, NSUInteger dy,
                             NSUInteger w, NSUInteger h, char *why, size_t whyLen);
static void rv_blit_tex_wrote(MalumV3DTexture *t, int host, BOOL done);
static BOOL rv_blit_copy_rows(MalumV3DCommandBuffer *cb, MalumV3DBuffer *dst, NSUInteger dOff,
                              NSUInteger dPitch, MalumV3DBuffer *src, NSUInteger sOff, NSUInteger sPitch,
                              NSUInteger rowBytes, NSUInteger rows, char *why, size_t whyLen);
static inline int rv_sync_tfu_forced(void) {
    static int sSyncTfu = -1;
    if (sSyncTfu < 0) {
        const char *e = getenv("MALUM_SYNC_TFU");
        sSyncTfu = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return sSyncTfu;
}
/* Submit a blit TFU job asynchronously via queued MALUM_SUBMIT_TFU2 when allowed (opt-out via
 * MALUM_SYNC_TFU=1), falling back cleanly to synchronous v1 MALUM_SUBMIT_TFU. */
static int rv_blit_submit_tfu(MalumV3DCommandBuffer *cb, const MalumTfuJob *tfu, uint32_t bo1, uint32_t bo2,
                              int wantAsync, int *usedAsync) {
    if (wantAsync && !rv_sync_tfu_forced()) {
        MalumQueuedTfu qtfu;
        memset(&qtfu, 0, sizeof(qtfu));
        qtfu.tfu = *tfu;
        qtfu.flags = 0;
        if (bo1) qtfu.bo_handles[qtfu.bo_count++] = bo1;
        if (bo2 && bo2 != bo1) qtfu.bo_handles[qtfu.bo_count++] = bo2;
        uint64_t seqno = 0;
        uint32_t oc = 1;
        if (IOConnectCallMethod(cb->_conn, malum_request(cb->_conn, MALUM_SUBMIT_TFU2), NULL, 0, &qtfu,
                                sizeof(qtfu), &seqno, &oc, NULL, NULL) == KERN_SUCCESS &&
            seqno != 0) {
            if (seqno > cb->_lastTfuSeqno) cb->_lastTfuSeqno = seqno;
            if (usedAsync) *usedAsync = 1;
            return 1;
        }
    }
    rv_cb_wait_tfu(cb);
    if (bo1) mfrp_wait_resource(bo1);
    if (bo2 && bo2 != bo1) mfrp_wait_resource(bo2);
    uint64_t dtUs = 0;
    uint32_t oc = 1;
    if (IOConnectCallMethod(cb->_conn, MALUM_SUBMIT_TFU, NULL, 0, tfu, sizeof(*tfu), &dtUs, &oc, NULL,
                            NULL) == KERN_SUCCESS) {
        cb->_gpuDurationSec += (double)dtUs / 1e6;
        if (usedAsync) *usedAsync = 0;
        return 1;
    }
    return 0;
}
@implementation MalumV3DBlitCommandEncoder
MALUM_COMMAND_ERRORS("blit command encoder")
- (void)rvUnsupported:(const char *)m {
    rv_blit_fail(_cb, m, "(the command buffer fails)");
}
- (void)dealloc {
    if (_label) [_label release];
    [super dealloc];
}
- (id)device {
    return _cb ? (id)_cb->_device : nil;
}
- (NSString *)label {
    return _label;
}
- (void)setLabel:(NSString *)l {
    if (l) [l retain];
    if (_label) [_label release];
    _label = l;
}
- (void)pushDebugGroup:(NSString *)s {
    (void)s;
}
- (void)popDebugGroup {
}
- (void)insertDebugSignpost:(NSString *)s {
    (void)s;
}
/* Fences and queue barriers order this encoder's work after earlier encoders'; every encoder here
 * runs to completion, in order, before the next one starts (copies and fills are synchronous, a
 * render pass runs at its -endEncoding, each compute dispatch is one CSD job waited for): nothing
 * to wait for. */
- (void)updateFence:(id)f {
    (void)f;
}
- (void)waitForFence:(id)f {
    (void)f;
}
- (void)barrierAfterQueueStages:(NSUInteger)a beforeStages:(NSUInteger)b {
    (void)a;
    (void)b;
}
/* Layout hints: a texture here has one layout (raster rows in shared memory) for the CPU and the
 * GPU alike, so there is nothing to convert. */
- (void)optimizeContentsForGPUAccess:(id)t {
    (void)t;
}
- (void)optimizeContentsForGPUAccess:(id)t slice:(NSUInteger)s level:(NSUInteger)l {
    (void)t;
    (void)s;
    (void)l;
}
- (void)optimizeContentsForCPUAccess:(id)t {
    (void)t;
}
- (void)optimizeContentsForCPUAccess:(id)t slice:(NSUInteger)s level:(NSUInteger)l {
    (void)t;
    (void)s;
    (void)l;
}
/* a texture's GPU writes are in its shared memory when the job that made them has finished (the
 * caches are synchronised at the end of each job), as -synchronizeResource: */
- (void)synchronizeTexture:(id)t slice:(NSUInteger)s level:(NSUInteger)l {
    (void)t;
    (void)s;
    (void)l;
}
/* The copies run on the GPU (rv_blit_copy_rows: kernel pectin_copy_bytes on V3D, see the
 * MalumBuiltinKernels category - the plug-in's textures are raster memory, so each copy is rows
 * of bytes, a copy of the bits whatever the pixel format); WindowServer's compositor copy
 * (rv_gpu_blit_tex) and the TFU's copies of large aligned blocks stay first where they apply.
 * In order and synchronous, like the other blit commands. What Metal does not allow - a region
 * outside a texture level or buffer, another slice of a 2D texture, pixel formats of another
 * size - and what cannot run fail the command buffer with the reason; nothing is copied on the
 * CPU. */
- (void)copyFromBuffer:(MalumV3DBuffer *)src
          sourceOffset:(NSUInteger)srcOff
              toBuffer:(MalumV3DBuffer *)dst
     destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size {
    if (!_cb || !size) return;
    char why[300];
    why[0] = 0;
    if (!malum_is_cls(src, "MalumV3DBuffer") || !malum_is_cls(dst, "MalumV3DBuffer")) {
        snprintf(why, sizeof(why), "the %s is not a V3D buffer",
                 malum_is_cls(src, "MalumV3DBuffer") ? "destination" : "source");
    } else if (srcOff > src->_length || size > src->_length - srcOff) {
        snprintf(why, sizeof(why), "source range %lu+%lu is outside the %lu-byte buffer",
                 (unsigned long)srcOff, (unsigned long)size, (unsigned long)src->_length);
    } else if (dstOff > dst->_length || size > dst->_length - dstOff) {
        snprintf(why, sizeof(why), "destination range %lu+%lu is outside the %lu-byte buffer",
                 (unsigned long)dstOff, (unsigned long)size, (unsigned long)dst->_length);
    } else {
        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
        if (MALUM_GPU_HAS_TFU && src->_boHandle && dst->_boHandle && src->_gpuVa && dst->_gpuVa) {
            const uint32_t from = src->_gpuVa + (uint32_t)srcOff, to = dst->_gpuVa + (uint32_t)dstOff;
            const uint32_t pixels = (uint32_t)(size >> 2);
            const uint32_t w = (pixels >= 1024 && (pixels % 1024) == 0) ? 1024u
                               : (pixels >= 256 && (pixels % 256) == 0) ? 256u
                                                                        : 64u;
            const uint32_t h = pixels / w;
            const BOOL tfuTakes = (srcOff & 3u) == 0 && (dstOff & 3u) == 0 && (size & 3u) == 0 &&
                                  size >= 1024 && h > 0 && h <= 16384 && (uint64_t)w * h == pixels;
            /* Private buffers never mapped by CPU cannot hold dirty CPU lines and sync on first map
             * (rv_buf_cpu), so they safely skip post-TFU invalidation and queue asynchronously via TFU2. */
            const BOOL dstGpuOnly = (dst->_rvNoMap && !dst->_contents) ? YES : NO;
            rv_set_cleaning();
            const BOOL cleanSrc = (tfuTakes || rv_off_word("cleanonce")) ? YES : NO;
            const BOOL cleanDst =
                ((!tfuTakes && rv_off_word("cleanonce")) || (tfuTakes && !dstGpuOnly)) ? YES : NO;
            /* Flush passmerge-kept passes before queueing TFU2, and retire any in-flight pass on a BO
             * we are about to clean in userspace so mfcs_clean cannot race an active GPU write. */
            mfrp_wait_queued_access(src->_boHandle, 0u, cleanSrc ? 1 : 0);
            mfrp_wait_queued_access(dst->_boHandle, 0u, cleanDst ? 1 : 0);
            /* The kernel copy below cleans what it uses itself, right before its job ("cleanonce": here as well, all
             * of both buffers, as before). */
            if (cleanSrc) mfcs_clean(_cb->_conn, src->_boHandle, from, tfuTakes ? (uint32_t)size : 0, 0);
            if (cleanDst) mfcs_clean(_cb->_conn, dst->_boHandle, to, tfuTakes ? (uint32_t)size : 0, 0);
            if (tfuTakes) {
                MalumTfuJob tfu;
                memset(&tfu, 0, sizeof(tfu));
                tfu.iia = from;
                tfu.iis = w;
                tfu.ioa = to;
                tfu.ios = (h << 16) | w;
                tfu.ioc = (w << 16);
                tfu.icfg = (101u << 16);
                int usedAsync = 0;
                if (rv_blit_submit_tfu(_cb, &tfu, src->_boHandle, dst->_boHandle, dstGpuOnly ? 1 : 0,
                                       &usedAsync)) {
                    if (!dstGpuOnly) mfcs_clean(_cb->_conn, dst->_boHandle, to, (uint32_t)size, 0);
                    return;
                }
            }
        }
        if (MALUM_GPU_HAS_TFU) rv_cb_wait_tfu(_cb);
        (void)rv_blit_copy_rows(_cb, dst, dstOff, 0, src, srcOff, 0, size, 1, why, sizeof(why));
    }
    if (why[0]) rv_blit_fail(_cb, "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:", why);
}
- (void)copyFromTexture:(MalumV3DTexture *)src
            sourceSlice:(NSUInteger)ss
            sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so
             sourceSize:(MTLSize)sz
              toTexture:(MalumV3DTexture *)dst
       destinationSlice:(NSUInteger)ds
       destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)do_ {
    if (gIsWindowServer && src && dst) {
        static int sBlitLogs = 0;
        if (sBlitLogs < 40) {
            ++sBlitLogs;
            RV_LOG("blit copyTex %lux%lu/%lu (%lu,%lu)+%lux%lu -> %lux%lu/%lu (%lu,%lu) lvl %lu->%lu",
                   (unsigned long)src->_width, (unsigned long)src->_height, (unsigned long)src->_pixelFormat,
                   (unsigned long)so.x, (unsigned long)so.y, (unsigned long)sz.width,
                   (unsigned long)sz.height, (unsigned long)dst->_width, (unsigned long)dst->_height,
                   (unsigned long)dst->_pixelFormat, (unsigned long)do_.x, (unsigned long)do_.y,
                   (unsigned long)sl, (unsigned long)dl);
        }
    }
    if (!_cb) return;
    rv_cb_use(_cb, src);
    rv_cb_use(_cb, dst);
    char why[300];
    why[0] = 0;
    if (!malum_is_cls(src, "MalumV3DTexture") || !malum_is_cls(dst, "MalumV3DTexture")) {
        snprintf(why, sizeof(why), "the %s is not a V3D texture",
                 malum_is_cls(src, "MalumV3DTexture") ? "destination" : "source");
    } else if (!sz.width || !sz.height || !sz.depth) {
        return; /* an empty region: nothing to copy */
    } else if (malum_block_side(src->_pixelFormat) != malum_block_side(dst->_pixelFormat) ||
               malum_bpp(src->_pixelFormat) != malum_bpp(dst->_pixelFormat)) {
        snprintf(why, sizeof(why), "pixel formats %lu and %lu have pixels of another size",
                 (unsigned long)src->_pixelFormat, (unsigned long)dst->_pixelFormat);
    } else if (rv_planes_differ(src, dst)) {
        snprintf(why, sizeof(why), "formats %lu and %lu: one is depth and stencil, the other is not",
                 (unsigned long)src->_pixelFormat, (unsigned long)dst->_pixelFormat);
    } else if ((src->_rvKind == RV_TEX_2D_MS) != (dst->_rvKind == RV_TEX_2D_MS)) {
        snprintf(why, sizeof(why),
                 "a copy between a 4x and a single-sampled texture (Metal copies between textures of the "
                 "same sample count)");
    } else if (rv_tex_region_why(src, ss, sl, so, sz, "source", why, sizeof(why)) ||
               rv_tex_region_why(dst, ds, dl, do_, sz, "destination", why, sizeof(why))) {
        /* why says */
    } else if (src->_rvKind == RV_TEX_2D_MS) {
        /* 4x to 4x: a pixel's samples are a 2x2 block of the stored rows (_rvKind), so the
         * region's samples are the rows of the region scaled by 2 */
        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
        (void)rv_blit_tex_rows(_cb, src, 0, 2 * so.x, 2 * so.y, dst, 0, 2 * do_.x, 2 * do_.y, 2 * sz.width,
                               2 * sz.height, why, sizeof(why));
    } else if (sl == 0 && dl == 0 && rv_img0(src, ss, so, sz) && rv_img0(dst, ds, do_, sz) &&
               gIsWindowServer && rv_gpu_blit_tex(src, so.x, so.y, sz.width, sz.height, dst, do_.x, do_.y)) {
        dst->_srcKind |= 4;
        rv_cs_mark(dst->_contents, 0);
        int rank = malum_present_rank(dst);
        if (rank > _cb->_presentRank) {
            if (_cb->_presentTex) [_cb->_presentTex release];
            _cb->_presentTex = [dst retain];
            _cb->_presentRank = rank;
        } else if (rank == 0) {
            malum_note_present_reject(dst, "blit");
        }
        return;
    } else {
        const NSUInteger side = malum_block_side(dst->_pixelFormat);
        const NSUInteger w = malum_blocks(sz.width, side), h = malum_blocks(sz.height, side);
        const NSUInteger bpp = malum_bpp(dst->_pixelFormat);
        BOOL done = NO;
        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
        MalumTfuImage tsrc, tdst;
        MalumTfuCopy plan;
        if (MALUM_GPU_HAS_TFU && sl == 0 && dl == 0 && rv_img0(src, ss, so, sz) &&
            rv_img0(dst, ds, do_, sz) && so.x == 0 && so.y == 0 && do_.x == 0 && do_.y == 0 && bpp == 4 &&
            rv_tex_tfu_image(src, &tsrc) && rv_tex_tfu_image(dst, &tdst) &&
            malum_tfu_copy_plan(tsrc, tdst, w, h, &plan)) {
            uint64_t sh1 = src->_boHandle, sh2 = dst->_boHandle;
            MalumV3DTexture *srcRoot = rv_tex_root(src);
            MalumV3DTexture *dstRoot = rv_tex_root(dst);
            rv_tex_refresh_iosurf(srcRoot);
            rv_tex_refresh_iosurf(dstRoot);
            /* a render pass still in flight may write the source or the destination */
            if (src->_iosurface || dst->_iosurface) mfrp_desktop_barrier(); /* or under another handle */
            const uint64_t srcSpan64 = (h > 0) ? ((uint64_t)(h - 1) * tsrc.pitch + (uint64_t)w * 4u) : 0ULL;
            const uint64_t dstSpan64 = (h > 0) ? ((uint64_t)(h - 1) * tdst.pitch + (uint64_t)w * 4u) : 0ULL;
            const uint32_t srcSpan = (srcSpan64 > 0 && srcSpan64 <= UINT32_MAX) ? (uint32_t)srcSpan64 : 0u;
            const uint32_t dstSpan = (dstSpan64 > 0 && dstSpan64 <= UINT32_MAX) ? (uint32_t)dstSpan64 : 0u;
            const BOOL cleanSrc = (srcRoot->_cpuDirty || srcRoot->_parentBuf) ? YES : NO;
            const BOOL cleanDst = (dstRoot->_cpuDirty || dstRoot->_parentBuf) ? YES : NO;
            /* Flush passmerge-kept passes before queueing TFU2, and retire any in-flight pass on a BO
             * we are about to clean in userspace so mfcs_clean cannot race an active GPU write. */
            mfrp_wait_queued_access((uint32_t)sh1, src->_iosurface ? IOSurfaceGetID(src->_iosurface) : 0u,
                                    cleanSrc ? 1 : 0);
            mfrp_wait_queued_access((uint32_t)sh2, dst->_iosurface ? IOSurfaceGetID(dst->_iosurface) : 0u,
                                    cleanDst ? 1 : 0);
            if (cleanSrc) {
                mfcs_clean(_cb->_conn, (uint32_t)sh1, srcSpan ? plan.iia : 0u, srcSpan, 0);
                if (!srcRoot->_parentBuf && srcSpan && plan.iia == srcRoot->_gpuVa &&
                    srcSpan64 >= srcRoot->_bytesLen)
                    srcRoot->_cpuDirty = 0;
            }
            if (cleanDst) {
                mfcs_clean(_cb->_conn, (uint32_t)sh2, dstSpan ? plan.ioa : 0u, dstSpan, 0);
            }
            MalumTfuJob tfu;
            memset(&tfu, 0, sizeof(tfu));
            tfu.iia = plan.iia;
            tfu.iis = plan.iis;
            tfu.ioa = plan.ioa;
            tfu.ios = plan.ios;
            tfu.ioc = plan.ioc;
            tfu.icfg = (101u << 16);
            int usedAsync = 0;
            if (rv_blit_submit_tfu(_cb, &tfu, (uint32_t)sh1, (uint32_t)sh2, 1, &usedAsync)) {
                /* Skip dead post-TFU clean on dst: skippedPostSync=1 sets _gpuNeedsCpuSync so any
                 * subsequent CPU read invalidates on demand via rv_tex_sync_for_cpu(). */
                rv_tex_mark_gpu_wrote(dst, 1);
                return;
            }
        }
        if (MALUM_GPU_HAS_TFU) rv_cb_wait_tfu(_cb);
        /* image by image (array slice / cube face, or depth planes of 3D textures): the rows of
         * image k of a level are rows k * height.. of that level */
        done = YES;
        for (NSUInteger k = 0; k < sz.depth && done; ++k) {
            const NSUInteger si = rv_img_of(src, ss, so, k), di = rv_img_of(dst, ds, do_, k);
            done = rv_blit_tex_rows(_cb, src, sl, so.x, si * rv_lvl_h(src, sl) + so.y, dst, dl, do_.x,
                                    di * rv_lvl_h(dst, dl) + do_.y, w, h, why, sizeof(why));
        }
        if (done && dl == 0) {
            dst->_srcKind |= 4;
            int rank = malum_present_rank(dst);
            if (rank > _cb->_presentRank) {
                if (_cb->_presentTex) [_cb->_presentTex release];
                _cb->_presentTex = [dst retain];
                _cb->_presentRank = rank;
            } else if (rank == 0) {
                malum_note_present_reject(dst, "blit");
            }
            if (gIsWindowServer) {
                MALUM_TRACE("blitTex %lux%lu(pf=%lu,nz=%lu) -> %lux%lu(pf=%lu,io=%p)",
                            (unsigned long)src->_width, (unsigned long)src->_height,
                            (unsigned long)src->_pixelFormat, (unsigned long)malum_sample_nz(src),
                            (unsigned long)dst->_width, (unsigned long)dst->_height,
                            (unsigned long)dst->_pixelFormat, dst->_iosurface);
            }
        }
    }
    if (why[0]) rv_blit_fail(_cb, "copyFromTexture:...toTexture:", why);
}
- (void)copyFromBuffer:(MalumV3DBuffer *)src
           sourceOffset:(NSUInteger)srcOff
      sourceBytesPerRow:(NSUInteger)sbpr
    sourceBytesPerImage:(NSUInteger)sbpi
             sourceSize:(MTLSize)sz
              toTexture:(MalumV3DTexture *)dst
       destinationSlice:(NSUInteger)ds
       destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)do_ {
    [self copyFromBuffer:src
               sourceOffset:srcOff
          sourceBytesPerRow:sbpr
        sourceBytesPerImage:sbpi
                 sourceSize:sz
                  toTexture:dst
           destinationSlice:ds
           destinationLevel:dl
          destinationOrigin:do_
                    options:0];
}
- (void)copyFromBuffer:(MalumV3DBuffer *)src
           sourceOffset:(NSUInteger)srcOff
      sourceBytesPerRow:(NSUInteger)sbpr
    sourceBytesPerImage:(NSUInteger)sbpi
             sourceSize:(MTLSize)sz
              toTexture:(MalumV3DTexture *)dst
       destinationSlice:(NSUInteger)ds
       destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)do_
                options:(NSUInteger)opts {
    if (!_cb) return;
    rv_cb_use(_cb, dst);
    char why[300];
    why[0] = 0;
    if (!malum_is_cls(src, "MalumV3DBuffer") || !malum_is_cls(dst, "MalumV3DTexture")) {
        snprintf(why, sizeof(why), "the %s is not a V3D %s",
                 malum_is_cls(src, "MalumV3DBuffer") ? "destination" : "source",
                 malum_is_cls(src, "MalumV3DBuffer") ? "texture" : "buffer");
    } else if (!sz.width || !sz.height || !sz.depth) {
        return;
    } else if (dst->_rvKind == RV_TEX_2D_MS) {
        snprintf(why, sizeof(why), "a copy from a buffer to a 4x texture (Metal has none)");
    } else if (!rv_tex_region_why(dst, ds, dl, do_, sz, "destination", why, sizeof(why))) {
        const NSUInteger side = malum_block_side(dst->_pixelFormat);
        const int plane = rv_tex_plane(dst, opts);
        const NSUInteger rowBytes = malum_blocks(sz.width, side) * rv_plane_bpp(dst, plane);
        const NSUInteger rows = malum_blocks(sz.height, side);
        const NSUInteger pitch = sbpr ? sbpr : rowBytes;
        if (pitch < rowBytes) {
            snprintf(why, sizeof(why),
                     "source bytes per row %lu is less than a row of %lu pixels (%lu bytes)",
                     (unsigned long)pitch, (unsigned long)sz.width, (unsigned long)rowBytes);
        } else if (sz.depth > 1 && sbpi < (rows - 1) * pitch + rowBytes) {
            snprintf(why, sizeof(why),
                     "source bytes per image %lu is less than an image of %lu rows (%lu bytes apart)",
                     (unsigned long)sbpi, (unsigned long)rows, (unsigned long)pitch);
        } else if (srcOff > src->_length ||
                   (sz.depth - 1) * sbpi + (rows - 1) * pitch + rowBytes > src->_length - srcOff) {
            snprintf(why, sizeof(why),
                     "source rows %lu+%lux%lu (%lu bytes apart, %lu images) are outside the %lu-byte buffer",
                     (unsigned long)srcOff, (unsigned long)rows, (unsigned long)rowBytes,
                     (unsigned long)pitch, (unsigned long)sz.depth, (unsigned long)src->_length);
        } else {
            for (NSUInteger k = 0; k < sz.depth && !why[0]; ++k) {
                const NSUInteger di = rv_img_of(dst, ds, do_, k);
                NSUInteger dOff = 0, dPitch = 0;
                int dHost = 0;
                MalumV3DBuffer *dm =
                    rv_tex_mem(dst, plane, dl, do_.x, di * rv_lvl_h(dst, dl) + do_.y, rowBytes, rows, YES,
                               &dOff, &dPitch, &dHost, why, sizeof(why));
                if (dm) {
                    const BOOL done = rv_blit_copy_rows(_cb, dm, dOff, dPitch, src, srcOff + k * sbpi, pitch,
                                                        rowBytes, rows, why, sizeof(why));
                    if (done)
                        rv_tex_stencil_store(dst, plane, dl, do_.x, di * rv_lvl_h(dst, dl) + do_.y, rowBytes,
                                             rows, dm, dPitch);
                    rv_blit_tex_wrote(dst, dHost, done);
                    if (done && dl == 0) dst->_srcKind |= 2;
                    [dm release];
                }
            }
        }
    }
    if (why[0]) rv_blit_fail(_cb, "copyFromBuffer:...toTexture:", why);
}
- (void)copyFromTexture:(MalumV3DTexture *)src
                 sourceSlice:(NSUInteger)ss
                 sourceLevel:(NSUInteger)sl
                sourceOrigin:(MTLOrigin)so
                  sourceSize:(MTLSize)sz
                    toBuffer:(MalumV3DBuffer *)dst
           destinationOffset:(NSUInteger)dstOff
      destinationBytesPerRow:(NSUInteger)dbpr
    destinationBytesPerImage:(NSUInteger)dbpi {
    [self copyFromTexture:src
                     sourceSlice:ss
                     sourceLevel:sl
                    sourceOrigin:so
                      sourceSize:sz
                        toBuffer:dst
               destinationOffset:dstOff
          destinationBytesPerRow:dbpr
        destinationBytesPerImage:dbpi
                         options:0];
}
- (void)copyFromTexture:(MalumV3DTexture *)src
                 sourceSlice:(NSUInteger)ss
                 sourceLevel:(NSUInteger)sl
                sourceOrigin:(MTLOrigin)so
                  sourceSize:(MTLSize)sz
                    toBuffer:(MalumV3DBuffer *)dst
           destinationOffset:(NSUInteger)dstOff
      destinationBytesPerRow:(NSUInteger)dbpr
    destinationBytesPerImage:(NSUInteger)dbpi
                     options:(NSUInteger)opts {
    if (!_cb) return;
    char why[300];
    why[0] = 0;
    if (!malum_is_cls(src, "MalumV3DTexture") || !malum_is_cls(dst, "MalumV3DBuffer")) {
        snprintf(why, sizeof(why), "the %s is not a V3D %s",
                 malum_is_cls(src, "MalumV3DTexture") ? "destination" : "source",
                 malum_is_cls(src, "MalumV3DTexture") ? "buffer" : "texture");
    } else if (!sz.width || !sz.height || !sz.depth) {
        return;
    } else if (src->_rvKind == RV_TEX_2D_MS) {
        snprintf(why, sizeof(why), "a copy from a 4x texture to a buffer (Metal has none)");
    } else if (!rv_tex_region_why(src, ss, sl, so, sz, "source", why, sizeof(why))) {
        const NSUInteger side = malum_block_side(src->_pixelFormat);
        const int plane = rv_tex_plane(src, opts);
        const NSUInteger rowBytes = malum_blocks(sz.width, side) * rv_plane_bpp(src, plane);
        const NSUInteger rows = malum_blocks(sz.height, side);
        const NSUInteger pitch = dbpr ? dbpr : rowBytes;
        if (pitch < rowBytes) {
            snprintf(why, sizeof(why),
                     "destination bytes per row %lu is less than a row of %lu pixels (%lu bytes)",
                     (unsigned long)pitch, (unsigned long)sz.width, (unsigned long)rowBytes);
        } else if (sz.depth > 1 && dbpi < (rows - 1) * pitch + rowBytes) {
            snprintf(why, sizeof(why),
                     "destination bytes per image %lu is less than an image of %lu rows (%lu bytes apart)",
                     (unsigned long)dbpi, (unsigned long)rows, (unsigned long)pitch);
        } else if (dstOff > dst->_length ||
                   (sz.depth - 1) * dbpi + (rows - 1) * pitch + rowBytes > dst->_length - dstOff) {
            snprintf(
                why, sizeof(why),
                "destination rows %lu+%lux%lu (%lu bytes apart, %lu images) are outside the %lu-byte buffer",
                (unsigned long)dstOff, (unsigned long)rows, (unsigned long)rowBytes, (unsigned long)pitch,
                (unsigned long)sz.depth, (unsigned long)dst->_length);
        } else {
            for (NSUInteger k = 0; k < sz.depth && !why[0]; ++k) {
                const NSUInteger si = rv_img_of(src, ss, so, k);
                NSUInteger sOff = 0, sPitch = 0;
                int sHost = 0;
                MalumV3DBuffer *sm = rv_tex_mem(src, plane, sl, so.x, si * rv_lvl_h(src, sl) + so.y, rowBytes,
                                                rows, NO, &sOff, &sPitch, &sHost, why, sizeof(why));
                if (sm) {
                    (void)rv_blit_copy_rows(_cb, dst, dstOff + k * dbpi, pitch, sm, sOff, sPitch, rowBytes,
                                            rows, why, sizeof(why));
                    [sm release];
                }
            }
        }
    }
    if (why[0]) rv_blit_fail(_cb, "copyFromTexture:...toBuffer:", why);
}
/* Measured on Apple's GPU (tests/graphics/mfcs/blit_capture.m): every level of a run is
 * copied whole, image by image (3D: all its depth planes); -copyFromTexture:toTexture: copies the
 * slices and levels both textures have, pairing levels by size - when the destination is smaller,
 * its level 0 takes the source level of its size. */
static NSUInteger rv_lvl_w(MalumV3DTexture *t, NSUInteger level) {
    return t->_width >> level ? t->_width >> level : 1;
}
- (void)rvCopyTexture:(MalumV3DTexture *)src
                slice:(NSUInteger)ss
                level:(NSUInteger)sl
            toTexture:(MalumV3DTexture *)dst
                slice:(NSUInteger)ds
                level:(NSUInteger)dl
               slices:(NSUInteger)nsl
               levels:(NSUInteger)nlv
                 what:(const char *)what {
    if (!_cb) return;
    if (!malum_is_cls(src, "MalumV3DTexture") || !malum_is_cls(dst, "MalumV3DTexture")) {
        rv_blit_fail(_cb, what,
                     malum_is_cls(src, "MalumV3DTexture") ? "the destination is not a V3D texture"
                                                          : "the source is not a V3D texture");
        return;
    }
    const BOOL is3d = src->_rvKind == RV_TEX_3D;
    /* the whole run is checked before anything is copied: Metal does all of it or none */
    char why[200];
    why[0] = 0;
    if (nlv && (sl + nlv > src.mipmapLevelCount || dl + nlv > dst.mipmapLevelCount))
        snprintf(why, sizeof(why),
                 "levels %lu-%lu of the source (%lu levels) or %lu-%lu of the destination (%lu levels) do "
                 "not exist",
                 (unsigned long)sl, (unsigned long)(sl + nlv - 1), (unsigned long)src.mipmapLevelCount,
                 (unsigned long)dl, (unsigned long)(dl + nlv - 1), (unsigned long)dst.mipmapLevelCount);
    else if (nsl && !is3d && (ss + nsl > rv_tex_imgs(src, 0) || ds + nsl > rv_tex_imgs(dst, 0)))
        snprintf(why, sizeof(why),
                 "slices %lu-%lu of the source (%lu) or %lu-%lu of the destination (%lu) do not exist",
                 (unsigned long)ss, (unsigned long)(ss + nsl - 1), (unsigned long)rv_tex_imgs(src, 0),
                 (unsigned long)ds, (unsigned long)(ds + nsl - 1), (unsigned long)rv_tex_imgs(dst, 0));
    else if (nsl && is3d && (ss || ds || nsl != 1))
        snprintf(why, sizeof(why), "a 3D texture has one slice (slices %lu and %lu, count %lu)",
                 (unsigned long)ss, (unsigned long)ds, (unsigned long)nsl);
    if (why[0]) {
        rv_blit_fail(_cb, what, why);
        return;
    }
    if (!nsl) return;
    for (NSUInteger l = 0; l < nlv; ++l) {
        const NSUInteger a = sl + l, b = dl + l;
        const MTLSize sz = {rv_lvl_w(src, a), rv_lvl_h(src, a), is3d ? rv_tex_imgs(src, a) : 1};
        for (NSUInteger k = 0; k < (is3d ? 1 : nsl); ++k)
            [self copyFromTexture:src
                      sourceSlice:ss + k
                      sourceLevel:a
                     sourceOrigin:(MTLOrigin){0, 0, 0}
                       sourceSize:sz
                        toTexture:dst
                 destinationSlice:ds + k
                 destinationLevel:b
                destinationOrigin:(MTLOrigin){0, 0, 0}];
        if (_cb->_rvErr[0]) return;
    }
}
- (void)copyFromTexture:(id)src
            sourceSlice:(NSUInteger)ss
            sourceLevel:(NSUInteger)sl
              toTexture:(id)dst
       destinationSlice:(NSUInteger)ds
       destinationLevel:(NSUInteger)dl
             sliceCount:(NSUInteger)nsl
             levelCount:(NSUInteger)nlv {
    [self rvCopyTexture:src
                  slice:ss
                  level:sl
              toTexture:dst
                  slice:ds
                  level:dl
                 slices:nsl
                 levels:nlv
                   what:"copyFromTexture:sourceSlice:sourceLevel:toTexture:destinationSlice:destinationLevel:"
                        "sliceCount:levelCount:"];
}
- (void)copyFromTexture:(id)src toTexture:(id)dst {
    const char *what = "copyFromTexture:toTexture:";
    if (!malum_is_cls(src, "MalumV3DTexture") || !malum_is_cls(dst, "MalumV3DTexture")) {
        [self rvCopyTexture:src slice:0 level:0 toTexture:dst slice:0 level:0 slices:0 levels:0 what:what];
        return;
    }
    MalumV3DTexture *s = (MalumV3DTexture *)src, *d = (MalumV3DTexture *)dst;
    /* the levels of equal size: the larger texture's level that has the other's level-0 size */
    NSUInteger sl = 0, dl = 0;
    while (sl + 1 < s.mipmapLevelCount && rv_lvl_w(s, sl) > d->_width)
        ++sl;
    while (dl + 1 < d.mipmapLevelCount && rv_lvl_w(d, dl) > s->_width)
        ++dl;
    if (rv_lvl_w(s, sl) != rv_lvl_w(d, dl) || rv_lvl_h(s, sl) != rv_lvl_h(d, dl)) {
        char why[160];
        snprintf(why, sizeof(why), "%lux%lu and %lux%lu textures have no level of the same size",
                 (unsigned long)s->_width, (unsigned long)s->_height, (unsigned long)d->_width,
                 (unsigned long)d->_height);
        rv_blit_fail(_cb, what, why);
        return;
    }
    const NSUInteger sn = s.mipmapLevelCount - sl, dn = d.mipmapLevelCount - dl;
    const NSUInteger si = rv_tex_imgs(s, 0), di = rv_tex_imgs(d, 0);
    const NSUInteger nlv = sn < dn ? sn : dn, nsl = s->_rvKind == RV_TEX_3D ? 1 : si < di ? si : di;
    [self rvCopyTexture:s slice:0 level:sl toTexture:d slice:0 level:dl slices:nsl levels:nlv what:what];
}
- (void)synchronizeResource:(id)res {
    if ([res respondsToSelector:@selector(didModifyRange:)]) {
        NSRange r = {0, 0}; [res didModifyRange:r];
    }
}
- (void)endEncoding {
    if (MALUM_GPU_HAS_COMPOSITOR) mfws_submit_async();
}
@end
