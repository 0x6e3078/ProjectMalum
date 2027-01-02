/* MTLComputeCommandEncoder.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* ---- QuartzCore blur compute kernels: uniforms of the GPU hand paths ---------------------------------------------------
 * (used when a kernel's AIR pipeline cannot be made). All take t0 = source, t1 = destination and buffer 0 = ComputeBlurUniforms:
 *   @0   float2 off[8]      tap offsets (source pixels)
 *   @64  float  w[8]        tap weights (each used for the +off and -off tap)
 *   @96  int4   rect        x0, y0, x1, y1 (destination pixels; outside -> see @176)
 *   @116 half   unpremul    (non-zero: blur in unpremultiplied space; not seen yet, ignored)
 *   @118 half   rgbScale    multiplies rgb of the result
 *   @120 float2 f6, @128 float2 f7, @144 float4 f8, @160 float2 f9:
 *        source position (pixels) c = (((p + 0.5) * f6 + f7) * f8.xy + f8.zw) * f9
 *   @176 int8   outside     0: pixels outside rect are cleared, else they copy the source sample
 * narrow_blur_N_compute: out = sum_k w[k] * (S(c - off[k]) + S(c + off[k])), k < (N + 1) / 4
 * downsample_N_compute:  out = mean of the N x N source block centred on c
 * compute_clear:         t0 = 0
 * S() is a bilinear fetch with zero outside the source texture. */
/* Kbds_TimgXh_Isrc / Kbds_TimgXhu_Isrc / Kbds_TimgBsovXh_Isrc (backdrop_capture_compute_tile_lph):
 * buffer(0): int32 dstOff[2] @0, int32 flags[2] @8, BackdropQuadParams @16 { float x0, y0, dx, dy;
 * float4 clamp_rc @32; int32 dst_x0, dst_y0, dst_x1, dst_y1 @48 }.
 * Kbdsd_TimgXh_Isrc (with downsample): buffer(9): BackdropDownsampleParams { float2 off[4] @0,
 * float4 w @32, int32 mode @48 } (normalized coords).
 * These kernels run from QuartzCore's AIR (rv_ws_air_cs_make, the function's library name and
 * constants); a compute kernel is never executed on the CPU. */

/* A texture an AIR compute kernel binds that has no GPU memory of its own: host memory only (no
 * BO or buffer behind it - WindowServer keeps textures under 64x64 there, which includes
 * CoreImage's small blur intermediates), or an IOSurface the kernel would not import (it logs
 * why; IOSurface buffers take the same path, rv_buf_gpu). A GPU mirror BO kept on the texture,
 * refreshed from the contents before the dispatch and copied back after it (the kernel may
 * write it). */
static BOOL rv_cs_tex_mirror(struct mfcs_texture *mt, MalumV3DTexture *t) {
    if (!t || !t->_contents || t->_parentBuf || t->_boHandle || !gDev.conn) return NO;
    if (rv_tex_imgs(t, 0) > 1) return NO; /* textures of several images always have a BO */
    const NSUInteger len = t->_pitch * malum_blocks(t->_height, malum_block_side(t->_pixelFormat));
    if (!len || len > t->_bytesLen) return NO;
    if (!t->_csMirH) {
        uint64_t out3[3] = {0, 0, 0};
        if (!rv_create_bo(gDev.conn, len, out3)) return NO;
        mach_vm_address_t addr = 0;
        mach_vm_size_t sz = 0;
        if (malum_bo_map(gDev.conn, (uint32_t)out3[0], &addr, &sz) != KERN_SUCCESS || !addr || sz < len) {
            if (addr) malum_bo_unmap(gDev.conn, (uint32_t)out3[0], addr);
            malum_bo_free(gDev.conn, out3[0]);
            return NO;
        }
        t->_csMirH = (uint32_t)out3[0];
        t->_csMirVa = (uint32_t)out3[1];
        t->_csMirMap = (void *)(uintptr_t)addr;
        t->_csMirLen = len;
        if (t->_iosurface) {
            static int sLogs = 0;
            if (sLogs < 16) {
                ++sLogs;
                char m[160];
                snprintf(m, sizeof(m),
                         "IOSurface %u (%lux%lu pf %lu) was not imported: compute uses a mirror",
                         (unsigned)IOSurfaceGetID(t->_iosurface), (unsigned long)t->_width,
                         (unsigned long)t->_height, (unsigned long)t->_pixelFormat);
                malum_public_log(m);
            }
        }
    }
    mfrp_wait_resource(t->_csMirH);
    memcpy(t->_csMirMap, t->_contents, len);
    malum_bo_sync(gDev.conn, t->_csMirH);
    mt->handle = t->_csMirH;
    mt->va = t->_csMirVa;
    mt->offset = 0;
    return YES;
}
/* Its mirror already holds the texture's bytes: nothing to upload, and nothing to wait for. */
static BOOL rv_cs_tex_mirrored(struct mfcs_texture *mt, MalumV3DTexture *t) {
    if (!t || !t->_contents || t->_parentBuf || t->_boHandle || !t->_csMirH || !t->_csMirMap ||
        rv_tex_imgs(t, 0) > 1)
        return NO;
    const NSUInteger len = t->_pitch * malum_blocks(t->_height, malum_block_side(t->_pixelFormat));
    if (!len || len > t->_bytesLen || len != t->_csMirLen || memcmp(t->_csMirMap, t->_contents, len))
        return NO;
    mt->handle = t->_csMirH;
    mt->va = t->_csMirVa;
    mt->offset = 0;
    return YES;
}
static void rv_cs_tex_writeback(MalumV3DTexture *t) {
    if (!t || !t->_csMirMap || !t->_contents) return;
    memcpy(t->_contents, t->_csMirMap, t->_csMirLen);
}

@implementation MalumV3DComputeCommandEncoder
MALUM_COMMAND_ERRORS("compute command encoder")
- (void)rvUnsupported:(const char *)m {
    if (!_cb->_rvErr[0]) snprintf(_cb->_rvErr, sizeof(_cb->_rvErr), "%s", m);
    static int sLogs = 0;
    if (sLogs < 20) {
        ++sLogs;
        malum_public_log(m);
    }
}
- (id)device {
    return _cb ? (id)_cb->_device : nil;
}
/* Dispatches run one after the other whatever the type (each is one CSD job, finished before the
 * next starts), which MTLDispatchTypeConcurrent allows; the type is what the encoder was made with */
- (NSUInteger)dispatchType {
    return _dispatchType;
}
/* see the blit encoder's: nothing to wait for */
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
/* residency: every buffer, texture and heap of this device is in GPU memory while it exists */
- (void)useHeaps:(const id *)h count:(NSUInteger)c {
    (void)h;
    (void)c;
    _usesIndirect = YES;
}
/* the stage-in region feeds a pipeline's stage_in inputs; pipelines with a stageInputDescriptor are
 * refused when they are made, and for any other pipeline Metal ignores the region */
- (void)setStageInRegion:(MTLRegion)r {
    (void)r;
}
- (void)setStageInRegionWithIndirectBuffer:(id)b indirectBufferOffset:(NSUInteger)o {
    (void)b;
    (void)o;
}
- (void)dealloc {
    if (_label) [_label release];
    if (_pso) [_pso release];
    for (int i = 0; i < 31; ++i) {
        if (_boundBufs[i]) [_boundBufs[i] release];
        if (_csBytes[i]) free(_csBytes[i]);
    }
    for (int i = 0; i < 16; ++i) {
        if (_boundTexs[i]) [_boundTexs[i] release];
        if (_boundSamps[i]) [_boundSamps[i] release];
    }
    [super dealloc];
}
- (void)setComputePipelineState:(MalumV3DComputePipelineState *)pso {
    malum_assign_retained((id *)&_pso, pso, "MalumV3DComputePipelineState");
}
- (void)setBuffer:(MalumV3DBuffer *)buf offset:(NSUInteger)offset atIndex:(NSUInteger)idx {
    if (idx < 31) {
        rv_cb_use(_cb, buf);
        malum_assign_retained((id *)&_boundBufs[idx], buf, "MalumV3DBuffer");
        _boundOffs[idx] = offset;
    }
    if (idx < 12) _inlineLens[idx] = 0; /* the latest binding wins */
    if (idx < 31) _csBytesLen[idx] = 0;
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)idx {
    if (idx < 31) _boundOffs[idx] = offset;
}
- (void)setBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setBuffer:(b ? b[i] : nil) offset:(o ? o[i] : 0) atIndex:r.location + i];
}
/* attributeStride: forms. The stride only matters to a kernel's [[stage_in]] read through a
 * stageInputDescriptor with a MTLBufferLayoutStrideDynamic layout; compute pipelines with stage
 * input attributes are refused when they are made, so the binding is the buffer's. */
- (void)setBuffer:(id)buf offset:(NSUInteger)off attributeStride:(NSUInteger)st atIndex:(NSUInteger)idx {
    (void)st;
    [self setBuffer:buf offset:off atIndex:idx];
}
- (void)setBuffers:(const id *)b
             offsets:(const NSUInteger *)o
    attributeStrides:(const NSUInteger *)st
           withRange:(NSRange)r {
    (void)st;
    [self setBuffers:b offsets:o withRange:r];
}
- (void)setBufferOffset:(NSUInteger)off attributeStride:(NSUInteger)st atIndex:(NSUInteger)idx {
    (void)st;
    [self setBufferOffset:off atIndex:idx];
}
- (void)setBytes:(const void *)p length:(NSUInteger)n attributeStride:(NSUInteger)st atIndex:(NSUInteger)idx {
    (void)st;
    [self setBytes:p length:n atIndex:idx];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    if (idx < 12 && bytes && len <= 256) {
        memcpy(_inlineBytes[idx], bytes, len);
        _inlineLens[idx] = len;
    }
    if (idx < 31 && bytes && len) {
        /* any size, any slot: what an AIR kernel's constant buffer reads (in WindowServer too:
         * CoreImage's kernels run there for a layer's CIFilter) */
        if (_csBytesCap[idx] < len) {
            void *nb = malloc(len);
            if (!nb) return;
            if (_csBytes[idx]) free(_csBytes[idx]);
            _csBytes[idx] = nb;
            _csBytesCap[idx] = len;
        }
        memcpy(_csBytes[idx], bytes, len);
        _csBytesLen[idx] = len;
        /* the latest binding wins (rvDispatchAir reads _csBytes first); WindowServer's built-in
         * kernels keep the buffer they had */
        if (_boundBufs[idx] && !gIsWindowServer) {
            [_boundBufs[idx] release];
            _boundBufs[idx] = nil;
        }
    }
}
- (void)setTexture:(MalumV3DTexture *)tex atIndex:(NSUInteger)idx {
    if (idx < 16) {
        rv_cb_use(_cb, tex);
        malum_assign_retained((id *)&_boundTexs[idx], tex, "MalumV3DTexture");
    }
}
- (void)setTextures:(const id *)t withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setTexture:(t ? t[i] : nil) atIndex:r.location + i];
}
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx {
    if (idx >= 16) return;
    malum_assign_retained(&_boundSamps[idx], s, "MalumV3DSamplerState");
    _sampLodSet[idx] = 0;
}
- (void)setSamplerStates:(const id *)s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setSamplerState:(s ? s[i] : nil) atIndex:r.location + i];
}
- (void)setSamplerState:(id)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx {
    if (idx >= 16) return;
    [self setSamplerState:s atIndex:idx];
    _sampLodSet[idx] = 1;
    _sampLodMin[idx] = lo;
    _sampLodMax[idx] = hi;
}
- (void)setSamplerStates:(const id *)s
            lodMinClamps:(const float *)lo
            lodMaxClamps:(const float *)hi
               withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setSamplerState:(s ? s[i] : nil)
                  lodMinClamp:(lo ? lo[i] : 0.0f)lodMaxClamp:(hi ? hi[i] : RV_FLT_MAX)atIndex:r.location + i];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)idx {
    if (idx < 31) _tgLen[idx] = len;
}
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h {
    _ibWidth = w;
    _ibHeight = h;
}
- (void)useResource:(id)r usage:(NSUInteger)u {
    (void)r;
    (void)u;
    _usesIndirect = YES;
}
- (void)useResources:(const id *)r count:(NSUInteger)c usage:(NSUInteger)u {
    (void)r;
    (void)c;
    (void)u;
    _usesIndirect = YES;
}
- (void)useHeap:(id)h {
    (void)h;
    _usesIndirect = YES;
}
- (void)memoryBarrierWithScope:(NSUInteger)s { (void)s; }
- (void)memoryBarrierWithResources:(const id *)r count:(NSUInteger)c { (void)r; (void)c; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup { }
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
- (void)setLabel:(NSString *)l {
    if (l) [l retain];
    if (_label) [_label release];
    _label = l;
}
- (NSString *)label {
    return _label;
}
/* clearkeep: the compositor's queued GPU work lands before a kernel runs. QuartzCore clears a window's
 * layer, blurs the backdrop in compute, then draws the layer: the clear stays held for that draw when the kernel
 * provably cannot touch its target, so every bound resource must be private GPU memory known by its handle. An
 * IOSurface can be imported under a second handle, and memory without a handle is read on the CPU.
 * Returns YES when the kernel may instead queue behind that work (csqueue): every texture is in GPU
 * memory already (no host mirror to fill now) and no buffer is the application's own memory. */
- (BOOL)rvFlushForDispatch {
    BOOL queue = rv_ws_cs_queue() && !_usesIndirect;
    if (MALUM_GPU_BACKEND_ORDERS_CS_SYNC) {
        /* the CPU copies a surface that has no BO, and a queued pass may draw it through another import */
        for (int i = 0; i < 16 && queue; ++i) {
            MalumV3DTexture *t = _boundTexs[i];
            if (!t) continue;
            MalumV3DBuffer *b = t->_parentBuf;
            if (!b) (void)malum_tex_ensure_gpu_va(t);
            if (b ? b->_iosurface && !b->_boHandle : t->_iosurface && !t->_boHandle) queue = NO;
        }
        for (int i = 0; i < 31 && queue; ++i) {
            MalumV3DBuffer *b = _csBytesLen[i] ? nil : _boundBufs[i];
            if (b && b->_iosurface && !b->_boHandle) queue = NO;
        }
        if (!queue && gIsWindowServer) mfrp_desktop_barrier();
        return queue;
    }
    for (int i = 0; i < 16 && queue; ++i) {
        MalumV3DTexture *r = rv_tex_root(_boundTexs[i]);
        if (r && (r->_parentBuf || !r->_boHandle || !r->_gpuVa)) queue = NO;
    }
    for (int i = 0; i < 31 && queue; ++i) {
        MalumV3DBuffer *b = _csBytesLen[i] ? nil : _boundBufs[i];
        if (b && (b->_isNoCopy || b->_iosurface)) queue = NO;
    }
    if (queue) {
        /* the job's user-space cache sync of a texture that is not GPU-clean must not race a
         * queued pass on it (mfrp_wait_queued_access); mirrors are filled ordered (rv_mirror_upload) */
        for (int i = 0; i < 16; ++i) {
            MalumV3DTexture *r = rv_tex_root(_boundTexs[i]);
            if (!r) continue;
            mfrp_wait_queued_access(r->_boHandle, r->_iosurface ? IOSurfaceGetID(r->_iosurface) : 0u,
                                    !rv_tex_is_gpu_clean(r));
        }
    }
    if (!MALUM_GPU_HAS_COMPOSITOR) {
        if (!queue && gIsWindowServer) mfrp_desktop_barrier();
        return queue;
    }
    struct mfws_use h[47];
    unsigned n = 0;
    BOOL known = !_usesIndirect;
    /* offreorder: both sides know the IOSurface behind a handle */
    const BOOL surfaces = gIsWindowServer && !rv_off_word("offreorder");
    for (int i = 0; i < 16 && known; ++i) {
        MalumV3DTexture *t = _boundTexs[i];
        if (!t) continue;
        MalumV3DTexture *r = rv_tex_root(t);
        if (surfaces) (void)malum_tex_ensure_gpu_va(t);
        if ((r->_iosurface && !surfaces) || r->_parentBuf || !r->_boHandle)
            known = NO;
        else
            h[n++] = (struct mfws_use){r->_boHandle, rv_ws_surface_id(t)};
    }
    for (int i = 0; i < 31 && known; ++i) {
        MalumV3DBuffer *b = _csBytesLen[i] ? nil : _boundBufs[i];
        if (!b) continue;
        if (b->_isNoCopy || b->_iosurface)
            known = NO;
        else if (b->_boHandle)
            h[n++] = (struct mfws_use){b->_boHandle, 0};
    }
    if (queue && known) {
        mfws_submit_for(h, n);
    } else if (queue) {
        mfws_submit_pending();
    } else if (known) {
        if (gIsWindowServer) mfrp_draw_barrier();
        mfws_flush_for(h, n);
    } else {
        if (gIsWindowServer) mfrp_desktop_barrier();
        mfws_flush();
    }
    return queue;
}
/* Run an AIR kernel (mfcs): resolve the bound resources to GPU memory and dispatch on the
 * CSD; the job has finished and the caches are synchronised when this returns. */
- (void)rvDispatchAir:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg threads:(const MTLSize *)threads {
    struct mfcs_bindings *b = calloc(1, sizeof(*b));
    struct rv_mirror_set mir = {0};
    uint32_t texMir = 0; /* bit i: texture i runs from its host-memory mirror */
    char emsg[320];
    emsg[0] = 0;
    rv_set_cleaning();
    if (!b) {
        snprintf(emsg, sizeof(emsg), "out of memory");
        goto fail;
    }
    if (_pso->_rvMaxThreads && tg.width * tg.height * tg.depth > [_pso maxTotalThreadsPerThreadgroup]) {
        snprintf(emsg, sizeof(emsg),
                 "threadgroup %lux%lux%lu: more than the %lu threads of the pipeline's "
                 "maxTotalThreadsPerThreadgroup",
                 (unsigned long)tg.width, (unsigned long)tg.height, (unsigned long)tg.depth,
                 (unsigned long)[_pso maxTotalThreadsPerThreadgroup]);
        goto fail;
    }
    /* WindowServer: what the compositor's batched GPU work (mfws) still has to write lands
     * before the kernel reads it */
    if (gIsWindowServer) {
        mfrp_set_async(rv_ws_pass_order());
        b->queue_behind = [self rvFlushForDispatch] ? 1 : 0;
        if (b->queue_behind && _cb && rv_ws_cs_async()) b->ticket = &_cb->_renderTicket;
    }
    /* Non-queued v1 MALUM_SUBMIT_CSD overtakes the v2 FIFO queue; drain pending async TFU2 first. */
    if (!b->queue_behind) rv_cb_wait_tfu(_cb);
    for (int i = 0; i < 31; ++i) {
        if (_csBytesLen[i]) {
            b->buffers[i].bytes = _csBytes[i];
            b->buffers[i].bytes_len = (uint32_t)_csBytesLen[i];
        } else if (_boundBufs[i]) {
            MalumV3DBuffer *bb = _boundBufs[i];
            uint32_t bh = 0, bva = 0;
            if (!rv_buf_gpu(bb, &bh, &bva)) {
                snprintf(emsg, sizeof(emsg), "buffer %d (%lu bytes) has no GPU memory", i,
                         (unsigned long)bb->_length);
                goto fail;
            }
            rv_mirror_note(&mir, bb);
            b->buffers[i].handle = bh;
            b->buffers[i].owned_bo = rv_owned_buffer(bb);
            b->buffers[i].va = bva;
            b->buffers[i].offset = rv_bind_offset(bb, _boundOffs[i]);
            if (MALUM_GPU_BINDS_BY_HANDLE && bb->_iosurface)
                b->buffers[i].alias = IOSurfaceGetID(bb->_iosurface);
            if (i < 2) b->buffers[i].touch_bytes = _rvTouch[i];
            b->buffers[i].size = _boundOffs[i] < bb->_length ? (uint32_t)(bb->_length - _boundOffs[i]) : 0;
        }
    }
    for (int i = 0; i < 16; ++i) {
        MalumV3DTexture *t = _boundTexs[i];
        if (!t) continue;
        struct mfcs_texture *mt = &b->textures[i];
        if (t->_parentBuf) {
            uint32_t bh = 0, bva = 0;
            if (rv_buf_gpu(t->_parentBuf, &bh, &bva)) rv_mirror_note(&mir, t->_parentBuf);
            mt->handle = bh;
            mt->va = bva;
            mt->offset = rv_heap_base(t->_parentBuf) + (uint32_t)(t->_parentBufOff + t->_rvViewBaseOff);
        } else {
            (void)malum_tex_ensure_gpu_va(t); /* IOSurface: imported into the GPU address space */
            mt->handle = rv_tex_handle(t);
            mt->va = t->_gpuVa;
            if (t->_iosurface && IOSurfaceGetBaseAddress(t->_iosurface))
                mt->offset =
                    (uint32_t)((uint8_t *)t->_contents - (uint8_t *)IOSurfaceGetBaseAddress(t->_iosurface));
            else
                mt->offset = (uint32_t)t->_rvViewBaseOff;
        }
        if (!MALUM_GPU_BINDS_BY_HANDLE && !mt->va) mt->handle = 0;
        if (!malum_gpu_storage(mt->handle, mt->va) && rv_cs_tex_mirror(mt, t)) texMir |= 1u << i;
        if (!malum_gpu_storage(mt->handle, mt->va)) {
            /* the kernel log says why a buffer or import was refused */
            const char *why = t->_parentBuf   ? "its buffer has none"
                              : t->_iosurface ? "IOSurface not imported, no mirror"
                                              : "no buffer, no mirror";
            snprintf(emsg, sizeof(emsg), "texture %d (%lux%lu pf %lu) has no GPU memory (%s, surface %u)", i,
                     (unsigned long)t->_width, (unsigned long)t->_height, (unsigned long)t->_pixelFormat, why,
                     t->_iosurface ? (unsigned)IOSurfaceGetID(t->_iosurface) : 0u);
            goto fail;
        }
        mt->width = (uint32_t)t->_width;
        mt->height = (uint32_t)t->_height;
        mt->pitch = (uint32_t)t->_pitch;
        mt->pixel_format = (uint32_t)t->_pixelFormat;
        mt->surface_id = rv_ws_surface_id(t); /* compute and render share the tiled texture cache */
        mt->alias = rv_surface_alias(t);
        mt->swizzle = t->_rvSwizzle;          /* what the kernel's reads and samples return */
        mt->kind = t->_rvKind;                /* RV_TEX_* = MFCS_TEX_* */
        mt->layers = (uint32_t)rv_tex_imgs(t, 0);
        if (!(texMir & (1u << i)) && !t->_parentBuf) {
            mt->gen = rv_tex_gen(t);
            mt->owned_bo = rv_owned_texture(t);
            mt->gpu_clean = (uint8_t)rv_tex_is_gpu_clean(t);
            mt->no_post_sync = gIsWindowServer ? 1 : 0;
        }
        if (t->_rvLevels > 1 && !(texMir & (1u << i))) {
            mt->levels = (uint32_t)t->_rvLevels;
            mt->level_offset[0] = mt->offset;
            mt->level_pitch[0] = mt->pitch;
            for (NSUInteger l = 1; l < t->_rvLevels && l < RV_MAX_LEVELS; ++l) {
                mt->level_offset[l] = mt->offset + (uint32_t)t->_rvLvlOff[l];
                mt->level_pitch[l] = (uint32_t)t->_rvLvlPitch[l];
            }
        }
        if (t->_pixelFormat == 543u) {
            if (!t->_alphaContents) {
                snprintf(emsg, sizeof(emsg), "texture %d (pf 543) is not over an x420 surface", i);
                goto fail;
            }
            mt->levels = 2;
            mt->level_offset[1] =
                mt->offset + (uint32_t)((const uint8_t *)t->_alphaContents - (const uint8_t *)t->_contents);
            mt->level_pitch[1] = (uint32_t)t->_alphaPitch;
        }
        rv_bind_plane(mt, rv_tex_root(t)->_pixelFormat);
    }
    b->imageblock_width = (uint32_t)_ibWidth;
    b->imageblock_height = (uint32_t)_ibHeight;
    for (int i = 0; i < MFCS_MAX_TG_BUFFERS; ++i)
        b->threadgroup_length[i] = _tgLen[i] > 0xffffffffu ? 0xffffffffu : (uint32_t)_tgLen[i];
    for (int i = 0; i < 16; ++i) {
        if (_sampLodSet[i])
            rv_app_sampler_lod(&b->samplers[i], _boundSamps[i], _sampLodMin[i], _sampLodMax[i]);
        else
            rv_app_sampler(&b->samplers[i], _boundSamps[i]);
    }
    {
        const uint32_t tgs[3] = {(uint32_t)grid.width, (uint32_t)grid.height, (uint32_t)grid.depth};
        const uint32_t tpg[3] = {(uint32_t)(tg.width ? tg.width : 1), (uint32_t)(tg.height ? tg.height : 1),
                                 (uint32_t)(tg.depth ? tg.depth : 1)};
        uint32_t gthreads[3] = {0, 0, 0};
        if (threads) {
            gthreads[0] = (uint32_t)threads->width;
            gthreads[1] = (uint32_t)threads->height;
            gthreads[2] = (uint32_t)threads->depth;
        }
        if (MALUM_GPU_BACKEND_ORDERS_CS_SYNC && texMir) b->ticket = NULL;
        if (MALUM_GPU_CS_QUEUE_GPU_BUFFERS && b->ticket && !mir.n)
            b->queue_behind = MALUM_GPU_CS_QUEUE_GPU_BUFFERS;
        rv_mirror_upload(&mir);
        const double t0 = rv_host_seconds();
        int ok = mfcs_dispatch((struct mfcs_pipeline *)_pso->_mfcs, b, tgs, tpg, threads ? gthreads : NULL,
                               emsg, sizeof(emsg));
        const double t1 = rv_host_seconds();
        if (rv_glass_trace_on())
            rv_glass_trace_cs([_pso->_fnName UTF8String], ok ? "air" : emsg, _boundTexs, tgs, tpg);
        if (ok) {
            static int firstCompute;
            if (!gIsWindowServer && tgs[0] && tgs[1] && tgs[2] &&
                !__atomic_exchange_n(&firstCompute, 1, __ATOMIC_RELAXED))
                malum_public_log("V3D app compute dispatch completed");
            if (!b->queued) rv_mirror_writeback(&mir); /* (a queued one writes no buffers) */
            rv_mirror_free(&mir);
            const uint32_t wmask = mfcs_pipeline_tex_write_mask((struct mfcs_pipeline *)_pso->_mfcs);
            for (int i = 0; i < 16; ++i) {
                MalumV3DTexture *t = _boundTexs[i];
                if (!t) continue;
                if (wmask & (1u << i)) {
                    if (texMir & (1u << i)) {
                        rv_cs_tex_writeback(t);
                        rv_tex_mark_cpu_wrote(t);
                    } else {
                        rv_tex_mark_gpu_wrote(t, gIsWindowServer ? 1 : 0);
                    }
                    if (gIsWindowServer && t->_contents) rv_cs_mark(t->_contents, 0);
                    if (gIsWindowServer && t->_viewOf && t->_viewOf->_contents)
                        rv_cs_mark(t->_viewOf->_contents, 0);
                } else if (gIsWindowServer && !(texMir & (1u << i)) && !t->_parentBuf) {
                    /* Synchronous dispatch pre-synced this read-only texture; mark CPU-clean if seed unchanged. */
                    MalumV3DTexture *r = rv_tex_root(t);
                    if (r && (!r->_iosurface || IOSurfaceGetSeed(r->_iosurface) == r->_lastIosurfSeed))
                        r->_cpuDirty = 0;
                }
            }
            if (_cb->_gpuStart == 0.0) _cb->_gpuStart = t0;
            _cb->_gpuEnd = t1;
            _cb->_gpuDurationSec += t1 - t0;
            free(b);
            return;
        }
    }
fail:
    rv_mirror_free(&mir);
    free(b);
    mfcs_log_failure(emsg);
    if (!_cb->_rvErr[0]) snprintf(_cb->_rvErr, sizeof(_cb->_rvErr), "%s", emsg);
    if (gIsWindowServer) {
        /* the kernel did not run: its outputs hold stale data, so mark them as a kernel we
         * cannot run does (draws that sample them are skipped instead of showing stale data) */
        const uint32_t wmask = mfcs_pipeline_tex_write_mask((struct mfcs_pipeline *)_pso->_mfcs);
        for (int i = 0; i < 16; ++i) {
            MalumV3DTexture *t = _boundTexs[i];
            if (t && (wmask & (1u << i)) && t->_contents) rv_cs_mark(t->_contents, 1);
        }
    }
    {
        static int sLogs = 0;
        if (sLogs < 20) {
            ++sLogs;
            char m[360];
            snprintf(m, sizeof(m), "compute dispatch failed: %s", emsg);
            malum_public_log(m);
        }
    }
}
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg {
    if (!_cb || !_pso) return;
    if (_pso->_mfcs) {
        [self rvDispatchAir:grid threadsPerThreadgroup:tg threads:NULL];
        return;
    }
    for (int i = 0; i < 31; ++i)
        if (_boundBufs[i]) rv_buf_cpu(_boundBufs[i]);
    if (gIsWindowServer) {
        if (gRvCsLogs < 40) {
            ++gRvCsLogs;
            char tb[160];
            int tl = 0;
            tb[0] = 0;
            for (int i = 0; i < 8 && tl < 140; ++i) {
                MalumV3DTexture *t = _boundTexs[i];
                if (t)
                    tl += snprintf(tb + tl, sizeof(tb) - (size_t)tl, " t%d=%lux%lu/%lu", i,
                                   (unsigned long)t->_width, (unsigned long)t->_height,
                                   (unsigned long)t->_pixelFormat);
            }
            RV_LOG("compute fn=%.40s grid=%lux%lu tg=%lux%lu%s",
                   _pso->_fnName ? [_pso->_fnName UTF8String] : "-", (unsigned long)grid.width,
                   (unsigned long)grid.height, (unsigned long)tg.width, (unsigned long)tg.height, tb);
        }
    }
    if (gIsWindowServer && rv_trace_on()) {
        const char *traceFn = _pso->_fnName ? [_pso->_fnName UTF8String] : NULL;
        if (gRvCsBackdropLogs < 12 && traceFn &&
            (!strcmp(traceFn, "Kbdsd_TimgXhu_Isrc") || !strcmp(traceFn, "Kbdsd_TimgBsovXhu_Isrc"))) {
            const int capture = ++gRvCsBackdropLogs;
            RV_LOG("HDR backdrop %d %s grid=%lux%lu tg=%lux%lu", capture, traceFn, (unsigned long)grid.width,
                   (unsigned long)grid.height, (unsigned long)tg.width, (unsigned long)tg.height);
            /* Buffer 0's header and first quad, and buffer 9's offsets, weights and mode.
             * Preserve the exact float bits and leave out padding. */
            static const char digits[] = "0123456789abcdef";
            for (int bi = 0; bi <= 9; bi += 9) {
                const uint8_t *u = _csBytes[bi];
                NSUInteger ul = _csBytesLen[bi];
                if (!ul && _boundBufs[bi] && _boundBufs[bi]->_contents &&
                    _boundOffs[bi] < _boundBufs[bi]->_length) {
                    u = (const uint8_t *)_boundBufs[bi]->_contents + _boundOffs[bi];
                    ul = _boundBufs[bi]->_length - _boundOffs[bi];
                }
                const NSUInteger limit = bi == 0 ? 84 : 52;
                const NSUInteger count = ul < limit ? ul : limit;
                char hex[84 * 2 + 1];
                for (NSUInteger i = 0; i < count; ++i) {
                    hex[i * 2] = digits[u[i] >> 4];
                    hex[i * 2 + 1] = digits[u[i] & 15];
                }
                hex[count * 2] = '\0';
                RV_LOG("  HDR backdrop %d b%d len=%lu hex=%s", capture, bi, (unsigned long)ul, hex);
            }
        }
        for (int bi = 0; bi < 3 && gRvCsU < 60; ++bi) {
            const uint8_t *u = NULL;
            NSUInteger ul = 0;
            if (_inlineLens[bi]) {
                u = _inlineBytes[bi];
                ul = _inlineLens[bi];
            } else if (_boundBufs[bi] && _boundBufs[bi]->_contents &&
                       _boundOffs[bi] < _boundBufs[bi]->_length) {
                u = (const uint8_t *)_boundBufs[bi]->_contents + _boundOffs[bi];
                ul = _boundBufs[bi]->_length - _boundOffs[bi];
            }
            if (!u) continue;
            ++gRvCsU;
            for (NSUInteger o = 0; o < ul && o < 192; o += 32) {
                const float *f = (const float *)(u + o);
                const int32_t *iv = (const int32_t *)(u + o);
                RV_LOG("  csu b%d+%lu f=[%g %g %g %g %g %g %g %g] i=[%d %d %d %d %d %d %d %d]", bi,
                       (unsigned long)o, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], iv[0], iv[1], iv[2],
                       iv[3], iv[4], iv[5], iv[6], iv[7]);
            }
        }
    }
    /* Real V3D 7.1.7 16-QPU Hardware Compute Dispatch (CSD Selector 6) for Mesa-compiled CS kernels! */
    if (MALUM_GPU_HAS_V3D_RENDERER && gDev.hwCtx.initialized && _pso->_fnName) {
        const char *fn = [_pso->_fnName UTF8String];
        int isSaxpy =
            fn && (!strcmp(fn, "cs_saxpy_f32") || !strcmp(fn, "malum_cs_saxpy") || !strcmp(fn, "saxpy"));
        int isFill =
            fn && (!strcmp(fn, "cs_fill_u32") || !strcmp(fn, "malum_cs_fill") || !strcmp(fn, "fill_u32"));
        if (isSaxpy || isFill) {
            MalumV3DBuffer *b0 = _boundBufs[0];
            MalumV3DBuffer *b1 = _boundBufs[1];
            MalumV3DBuffer *b2 = _boundBufs[2];
            if (b0 && b0->_gpuVa && (!isSaxpy || (b1 && b1->_gpuVa && b2 && b2->_gpuVa))) {
                uint32_t ubo[4] = {0, 0, 0, 0};
                if (_inlineLens[3] >= 8) memcpy(ubo, _inlineBytes[3], _inlineLens[3] < 16 ? _inlineLens[3] : 16);
                else if (_inlineLens[1] >= 8 && !isSaxpy) memcpy(ubo, _inlineBytes[1], _inlineLens[1] < 16 ? _inlineLens[1] : 16);
                else if (_inlineLens[0] >= 8) memcpy(ubo, _inlineBytes[0], _inlineLens[0] < 16 ? _inlineLens[0] : 16);
                uint32_t numWgs = (uint32_t)(grid.width ? grid.width : 1);
                if (ubo[0] > 0) {
                    uint32_t needWgs = (ubo[0] + 63u) / 64u;
                    if (needWgs > numWgs) numWgs = needWgs;
                }
                uint32_t pre[3] = { b0->_boHandle, isSaxpy ? b1->_boHandle : 0u, isSaxpy ? b2->_boHandle : 0u };
                uint64_t dtUs = 0;
                const MalumBindings bindings = {
                    ubo,
                    {b0->_gpuVa, isSaxpy ? b1->_gpuVa : 0u, isSaxpy ? b2->_gpuVa : 0u},
                };
                if (malum_compute(&gDev.hwCtx, isSaxpy, bindings, numWgs, pre, &dtUs)) {
                    _cb->_gpuDurationSec += (double)dtUs / 1e6;
                    return;
                }
            }
        }
    }
    /* WindowServer: QuartzCore's compute kernels without an AIR pipeline (backdrop capture,
     * downsample, blur) are not executed. Their outputs are marked so draws that sample them are
     * skipped - the unblurred backdrop then shows through the material's tint instead of garbage. */
    if (gIsWindowServer) {
        const char *cfn = _pso->_fnName ? [_pso->_fnName UTF8String] : NULL;
        if (cfn && !getenv("MALUM_NO_CS_CPU") && !rv_off("cscpu")) {
            const uint8_t *u = NULL;
            NSUInteger ul = 0;
            if (_inlineLens[0]) {
                u = _inlineBytes[0];
                ul = _inlineLens[0];
            } else if (_boundBufs[0] && _boundBufs[0]->_contents && _boundOffs[0] < _boundBufs[0]->_length) {
                u = (const uint8_t *)_boundBufs[0]->_contents + _boundOffs[0];
                ul = _boundBufs[0]->_length - _boundOffs[0];
            }
            MalumV3DTexture *t0 = _boundTexs[0], *t1 = _boundTexs[1];
            int done = 0;
            if (!strcmp(cfn, "compute_clear") && t0 && t0->_contents) {
                /* no GPU clear: t0 holds stale data, marked like the output of any kernel not run */
                rv_cs_mark(t0->_contents, rv_gpu_clear(t0, 0.0f, 0.0f, 0.0f, 0.0f) ? 0 : 1);
                return;
            }
            /* a dirty source (from a kernel we could not run) keeps the output dirty; the hand
             * kernels read stored channels, so a swizzled source is not run by them (logged) */
            if (t0 && (t0->_rvSwizzle || t0->_rvKind != RV_TEX_2D || (t1 && t1->_rvKind != RV_TEX_2D))) {
                static int sSwzCs = 0;
                if (sSwzCs++ < 4)
                    malum_public_log(
                        "WindowServer compute kernel on a swizzled or not 2D texture without its "
                        "AIR pipeline: not run (the hand kernels read 2D stored channels)");
            } else if (t0 && !rv_cs_dirty(t0->_contents)) {
                if (malum_has_prefix(cfn, "variable_blur_downsample_compute") ||
                    !strcmp(cfn, "variable_blur_copy_base_mip_compute")) {
                    /* Variable-blur pyramid kernels run natively on V3D via _pso->_mfcs above;
                     * never silently no-op or fall back to CPU blur if AIR compute is disabled. */
                    done = 0;
                } else if (!strcmp(cfn, "Kbds_TimgXh_Isrc") || !strcmp(cfn, "Kbds_TimgXhu_Isrc")) {
                    done = rv_gpu_cs_capture_ex(t0, t1, u, ul, 0);
                } else if (!strcmp(cfn, "Kbds_TimgBsovXh_Isrc")) {
                    done = rv_gpu_cs_capture_ex(t0, t1, u, ul, 1);
                } else if (!strcmp(cfn, "Kbdsd_TimgXhu_Isrc") || malum_has_prefix(cfn, "Kbdsd_TimgXh_Isrc")) {
                    const uint8_t *u9 = NULL;
                    NSUInteger ul9 = 0;
                    if (_inlineLens[9]) {
                        u9 = _inlineBytes[9];
                        ul9 = _inlineLens[9];
                    } else if (_boundBufs[9] && _boundBufs[9]->_contents &&
                               _boundOffs[9] < _boundBufs[9]->_length) {
                        u9 = (const uint8_t *)_boundBufs[9]->_contents + _boundOffs[9];
                        ul9 = _boundBufs[9]->_length - _boundOffs[9];
                    }
                    if (!strcmp(cfn, "Kbdsd_TimgXhu_Isrc")) {
                        done = rv_gpu_hdr_backdrop_quarter(t0, t1, u, ul, u9, ul9, grid, tg);
                    } else {
                        done = rv_gpu_cs_capture_ds(t0, t1, u, ul, u9, ul9);
                    }
                } else {
                    done = rv_gpu_cs_run_blur(cfn, t0, t1, u, ul);
                }
            }
            if (done) {
                rv_cs_mark(t1->_contents, 0);
                return;
            }
        }
        int first = 1;
        for (int i = 0; i < 16; ++i) {
            MalumV3DTexture *t = _boundTexs[i];
            if (!t) continue;
            if (first && !rv_cs_dirty(t->_contents)) {
                first = 0;
                continue;
            } /* the kernel's source */
            first = 0;
            rv_cs_mark(t->_contents, 1);
            rv_tex_mark_cpu_wrote(t);
        }
        return;
    }
    /* No V3D implementation of this kernel (a built-in-library function other than the
     * self-test kernels above, or those without the hardware context): it is not run and the
     * command buffer fails with the reason, as Metal reports GPU work that did not execute. */
    {
        char m[256];
        snprintf(m, sizeof(m), "compute kernel %s has no V3D implementation: not run",
                 _pso->_fnName ? [_pso->_fnName UTF8String] : "(unnamed)");
        if (!_cb->_rvErr[0]) snprintf(_cb->_rvErr, sizeof(_cb->_rvErr), "%s", m);
        static int sLogs = 0;
        if (sLogs < 20) {
            ++sLogs;
            malum_public_log(m);
        }
    }
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg {
    MTLSize grid = {
        (threads.width  + (tg.width  ? tg.width  : 1) - 1) / (tg.width  ? tg.width  : 1),
        (threads.height + (tg.height ? tg.height : 1) - 1) / (tg.height ? tg.height : 1),
        (threads.depth  + (tg.depth  ? tg.depth  : 1) - 1) / (tg.depth  ? tg.depth  : 1)
    };
    /* non-uniform threadgroups: the threads past the grid do not run */
    if (_cb && _pso && _pso->_mfcs) {
        [self rvDispatchAir:grid threadsPerThreadgroup:tg threads:&threads];
        return;
    }
    [self dispatchThreadgroups:grid threadsPerThreadgroup:tg];
}
/* MTLDispatchThreadgroupsIndirectArguments (3 x uint32): V3D's CSD takes the threadgroup counts
 * from its registers, so they are read when the dispatch runs (after the work before it), as
 * Mesa's v3dv does for vkCmdDispatchIndirect */
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)b
                          indirectBufferOffset:(NSUInteger)o
                         threadsPerThreadgroup:(MTLSize)tg {
    if (!_cb) return;
    MalumV3DBuffer *buf = (b && malum_is_cls(b, "MalumV3DBuffer")) ? (MalumV3DBuffer *)b : nil;
    if (!buf || (o & 3u) || o + 12u > buf->_length || !rv_buf_cpu(buf)) {
        char m[160];
        snprintf(m, sizeof(m), "indirect dispatch: no 12-byte arguments at offset %lu of the buffer",
                 (unsigned long)o);
        if (!_cb->_rvErr[0]) snprintf(_cb->_rvErr, sizeof(_cb->_rvErr), "%s", m);
        malum_public_log(m);
        return;
    }
    const uint32_t *a = (const uint32_t *)((const uint8_t *)buf->_contents + o);
    MTLSize grid = {a[0], a[1], a[2]};
    if (!grid.width || !grid.height || !grid.depth) return; /* an empty grid does nothing */
    [self dispatchThreadgroups:grid threadsPerThreadgroup:tg];
}
- (void)endEncoding {
    if (MALUM_GPU_HAS_COMPOSITOR) mfws_submit_async();
}
@end
