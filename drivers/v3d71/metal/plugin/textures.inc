/* MTLTexture: views, CPU access.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* MTLSharedTextureHandle and the Foundation objects that describe a shared texture's surface */
@interface NSObject (MalumSharedTextureHints)
- (id)initWithIOSurface:(void *)surface label:(NSString *)label;
- (void *)ioSurface;
- (id)initWithUnsignedLongLong:(unsigned long long)v;
- (unsigned long long)unsignedLongLongValue;
- (void)setObject:(id)obj forKey:(id)key;
- (id)objectForKey:(id)key;
- (void)setTextureType:(NSUInteger)type;
- (void)setPixelFormat:(NSUInteger)format;
- (void)setWidth:(NSUInteger)width;
- (void)setHeight:(NSUInteger)height;
@end

@implementation MalumV3DTexture
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (int)setOwnerWithIdentity:(uint32_t)identity {
    return rv_set_owner(identity);
}
- (void)dealloc {
    if (_viewOf) {
        /* a view owns only its registration, label and kernel mirror; the storage is the root's */
        retire_texture(self);
        if (_csMirH && _conn) {
            if (_csMirMap)
                IOConnectUnmapMemory64(_conn, _csMirH, mach_task_self(),
                                       (mach_vm_address_t)(uintptr_t)_csMirMap);
            mfcs_invalidate_bo(_csMirH); /* its jobs, and the tiled copies kept under its handle */
            uint64_t fh = _csMirH;
            IOConnectCallScalarMethod(_conn, malum_request(_conn, MALUM_RELEASE_BUFFER), &fh, 1, NULL, NULL);
        }
        [_viewOf release];
        if (_label) [_label release];
        [super dealloc];
        return;
    }
    if (_boHandle) {
        mfrp_wait_resource(_boHandle);
        mfws_flush();
    }
    /* A new texture may get this memory: it must not inherit the mark that keeps WindowServer from drawing
     * the output of a kernel that did not run. A surface or buffer may still have other textures. */
    if (!_iosurface && !_parentBuf) rv_cs_mark(_contents, 0);
    retire_texture(self);
    if (_depthBuf) { free(_depthBuf); _depthBuf = NULL; }
    int hadBo = (_boHandle != 0);
    if (_uifBoHandle && _conn) {
        uint64_t fh = _uifBoHandle;
        IOConnectCallScalarMethod(_conn, malum_request(_conn, MALUM_RELEASE_BUFFER), &fh, 1, NULL, NULL);
        _uifBoHandle = 0;
        _uifGpuVa = 0;
    }
    if (_csMirH && _conn) {
        mfrp_wait_resource(_csMirH);
        mfcs_invalidate_bo(_csMirH);
        if (_csMirMap)
            IOConnectUnmapMemory64(_conn, _csMirH, mach_task_self(), (mach_vm_address_t)(uintptr_t)_csMirMap);
        uint64_t fh = _csMirH;
        IOConnectCallScalarMethod(_conn, malum_request(_conn, MALUM_RELEASE_BUFFER), &fh, 1, NULL, NULL);
        _csMirH = 0;
        _csMirVa = 0;
        _csMirMap = NULL;
    }
    if (_boHandle && _conn) {
        mfcs_invalidate_bo(_boHandle);
        /* mfws_flush above has retired draws using this texture. */
        if (_ownedBoMap) rv_unmap_owned_bo(_conn, _boHandle, _ownedBoMap);
        uint64_t fh = _boHandle;
        IOConnectCallScalarMethod(_conn, malum_request(_conn, MALUM_RELEASE_BUFFER), &fh, 1, NULL, NULL);
        _boHandle = 0;
        _gpuVa = 0;
    }
    /* the surface may die with its last texture and its ID be used again */
    rv_tex_damage_all(self);
    if (_iosurface) { IOSurfaceUnlock(_iosurface, _ioLockOpts, NULL); CFRelease(_iosurface); _iosurface = NULL; }
    else if (_parentBuf) { [_parentBuf release]; _parentBuf = nil; _contents = NULL; }
    else if (_contents && !hadBo) { free(_contents); _contents = NULL; }
    if (_rvHostMem) {
        free(_rvHostMem);
        _rvHostMem = NULL;
    } /* host memory before rv_tex_reback */
    if (_label) [_label release];
    [super dealloc];
}
- (uint64_t)gpuResourceID {
    return texture_resource_id(self);
}
- (void)didModifyData { }
- (void *)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane {
    return rv_tex_root(self)->_ioPlane;
}
- (NSUInteger)storageMode { return 0; /* MTLStorageModeShared */ }
- (NSUInteger)cpuCacheMode { return 0; }
- (NSUInteger)hazardTrackingMode {
    return 2; /* tracked: the default of a resource outside a heap */
}
- (NSUInteger)resourceOptions {
    return [self cpuCacheMode] | [self storageMode] << 4 | [self hazardTrackingMode] << 8;
}
- (NSUInteger)usage { return 0x1F; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable { }
- (BOOL)isShareable { return _iosurface != NULL; }
/* A handle to the texture's IOSurface. MTLSharedTextureHandle finds the handle's device from the
 * surface's creation properties (kMetalRegistryID), which only the surfaces of
 * -newSharedTextureWithDescriptor: carry here: for any other texture it gives nil, as Apple's
 * drivers do for a texture on the client's own IOSurface. */
- (id)newSharedTextureHandle {
    if (!_iosurface || _viewOf) return nil;
    id cls = objc_getClass("MTLSharedTextureHandle");
    return cls ? [[cls alloc] initWithIOSurface:_iosurface label:_label] : nil;
}
- (id)parentTexture {
    return _viewOf;
}
- (id)buffer { return _parentBuf; }
- (NSUInteger)bufferOffset { return _parentBufOff; }
- (NSUInteger)bufferBytesPerRow {
    return _rvTexels ? _rvTexels * malum_bpp(_pixelFormat) : _pitch;
}
- (id)rootResource {
    return _viewOf ? (id)_viewOf : _parentBuf;
} /* nil for a texture with memory of its own, as Apple */
- (id)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return _bytesLen; }
- (NSUInteger)bytesPerRow { return _pitch; }
- (NSUInteger)protectionOptions { return 0; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (NSUInteger)setPurgeableState:(NSUInteger)s { return s; }
- (RvSwizzleChannels)swizzle {
    const uint32_t sw = _rvSwizzle ? _rvSwizzle : RV_SWIZZLE_IDENTITY;
    const RvSwizzleChannels c = {(uint8_t)sw, (uint8_t)(sw >> 8), (uint8_t)(sw >> 16), (uint8_t)(sw >> 24)};
    return c;
}
/* Texture views. A view reads the same memory under another pixel format of the
 * same size per pixel (RenderBox samples its R8 masks through an A8Unorm view,
 * which must read (0,0,0,r) and not the R8 (r,0,0,1)), with a channel swizzle: the one it is
 * made with replaces the texture's (the forms without one keep the texture's - as on Apple's
 * GPUs, tests/graphics/mfcs/swz_capture.m). A range of its levels and of its array slices / cube faces, as
 * a texture of a type Metal allows for the texture's (2D <-> 2D array, cube / cube array / 2D
 * array -> 2D / 2D array / cube of 6 slices / cube array of 6k slices, 1D <-> 1D array,
 * 3D -> 3D); anything else is refused with a
 * log line and nil instead of handing back the texture itself. */
- (id)rvViewWithPixelFormat:(NSUInteger)pf
                textureType:(NSUInteger)tt
                     levels:(NSRange)lv
                     slices:(NSRange)sl
                    swizzle:(uint32_t)sw {
    MalumV3DTexture *root = _viewOf ? _viewOf : self;
    const NSUInteger selfLevels = _rvLevels > 1 ? _rvLevels : 1;
    const NSUInteger rootLevels = root->_rvLevels > 1 ? root->_rvLevels : 1;
    const NSUInteger absBase = _rvBaseLevel + lv.location;
    const int vk = rv_mtl_kind(tt);
    const NSUInteger selfSlices = _rvKind == RV_TEX_3D ? 1 : rv_tex_imgs(self, 0);
    const char *why = NULL;
    if (vk < 0)
        why = "texture type not supported (multisample array or texture buffer)";
    else if (!(vk == _rvKind || (_rvKind == RV_TEX_2D && vk == RV_TEX_2D_ARRAY) ||
               ((_rvKind == RV_TEX_2D_ARRAY || _rvKind == RV_TEX_CUBE || _rvKind == RV_TEX_CUBE_ARRAY) &&
                (vk == RV_TEX_2D || vk == RV_TEX_2D_ARRAY || vk == RV_TEX_CUBE || vk == RV_TEX_CUBE_ARRAY)) ||
               (_rvKind == RV_TEX_1D && vk == RV_TEX_1D_ARRAY) ||
               (_rvKind == RV_TEX_1D_ARRAY && vk == RV_TEX_1D)))
        why = "texture type the texture's type has no views of";
    else if (lv.length == 0 || lv.location + lv.length > selfLevels || absBase + lv.length > rootLevels)
        why = "mipmap level range out of bounds";
    else if (sl.length == 0 || sl.location + sl.length > selfSlices)
        why = "slice range out of bounds";
    else if ((vk == RV_TEX_2D || vk == RV_TEX_1D || vk == RV_TEX_3D) && sl.length != 1)
        why = "more than one slice for a texture type without slices";
    else if (vk == RV_TEX_CUBE && sl.length != 6)
        why = "a cube view of other than 6 slices";
    else if (vk == RV_TEX_CUBE_ARRAY && sl.length % 6u)
        why = "a cube array view of slices not a multiple of 6";
    else if (rv_swz_norm(sw) == 0xffffffffu)
        why = "swizzle channel value above 5 (not a MTLTextureSwizzle)";
    else if (malum_block_side(pf) != malum_block_side(root->_pixelFormat) ||
             (malum_block_side(pf) > 1 && (!malum_compressed_supported(pf) || vk != RV_TEX_2D)))
        why = "incompatible compressed texture view";
    else if (pf != 261u ? malum_bpp(pf) != malum_bpp(root->_pixelFormat) /* X32_Stencil8: its stencil */
                        : root->_pixelFormat != 260u)
        why = "pixel format of another size";
    if (why) {
        static int sLogs = 0;
        if (sLogs < 40) {
            ++sLogs;
            char b[256];
            snprintf(b, sizeof(b),
                     "texture view of a %lux%lu format %lu texture as format %lu (type %lu, levels %lu+%lu, "
                     "slices %lu+%lu, swizzle %08x) refused: %s",
                     (unsigned long)_width, (unsigned long)_height, (unsigned long)_pixelFormat,
                     (unsigned long)pf, (unsigned long)tt, (unsigned long)lv.location,
                     (unsigned long)lv.length, (unsigned long)sl.location, (unsigned long)sl.length, sw, why);
            malum_public_log(b);
        }
        return nil;
    }
    if (pf == _pixelFormat && lv.location == 0 && lv.length == selfLevels && rv_swz_norm(sw) == _rvSwizzle &&
        vk == _rvKind && sl.location == 0 && sl.length == selfSlices)
        return [self retain];
    uint8_t *basePtr = NULL;
    NSUInteger basePitch = 0, baseW = 0, baseH = 0;
    /* an IOSurface root is imported once, by the root; one in host memory after a refused BO moves
     * into GPU memory now or never: the view keeps pointers into the memory it sees here */
    (void)malum_tex_ensure_gpu_va(root);
    rv_heap_lock(&gRvRebackLock);
    root->_rvBoMissed = 0;
    const BOOL haveLevel = malum_tex_level(root, absBase, &basePtr, &basePitch, &baseW, &baseH);
    rv_heap_unlock(&gRvRebackLock);
    if (!haveLevel) return nil;
    /* the view's first slice in the root; its images follow on every level as in the root */
    const NSUInteger absSlice = _rvKind == RV_TEX_3D ? 0 : _rvBaseSlice + sl.location;
    basePtr += absSlice * basePitch * baseH;
    const NSUInteger baseOff = (absBase == 0 ? 0 : root->_rvLvlOff[absBase]) + absSlice * basePitch * baseH;
    MalumV3DTexture *v = [[MalumV3DTexture alloc] init];
    v->_viewOf = [root retain];
    v->_device = root->_device;
    v->_conn = root->_conn;
    v->_boHandle = root->_boHandle;
    v->_gpuVa = root->_gpuVa;
    v->_width = baseW;
    v->_height = baseH;
    v->_pitch = basePitch;
    v->_bytesLen = basePitch * malum_blocks(baseH, malum_block_side(pf));
    v->_contents = basePtr;
    v->_iosurface = root->_iosurface;
    v->_ioLockOpts = root->_ioLockOpts;
    v->_rvSurfKind = root->_rvSurfKind;
    v->_rvSurfTries = root->_rvSurfTries;
    memcpy(v->_rvSurfName, root->_rvSurfName, sizeof(v->_rvSurfName));
    v->_parentBuf = root->_parentBuf;
    v->_parentBufOff = root->_parentBufOff;
    v->_srcKind = root->_srcKind;
    v->_offX = root->_offX;
    v->_offY = root->_offY;
    v->_hasOffOrigin = root->_hasOffOrigin;
    v->_pixelFormat = pf;
    v->_rvSwizzle = rv_swz_norm(sw);
    rv_ycc_describe(v);
    if (absBase == 0 && absSlice == 0) rv_second_plane(v, root->_ioPlane);
    v->_rvBaseLevel = absBase;
    v->_rvViewBaseOff = baseOff;
    v->_rvLevels = lv.length > 1 ? lv.length : 1;
    v->_rvLvlOff[0] = 0;
    v->_rvLvlPitch[0] = basePitch;
    for (NSUInteger l = 1; l < lv.length && l < RV_MAX_LEVELS; ++l) {
        const NSUInteger rl = absBase + l, rh = root->_height >> rl ? root->_height >> rl : 1;
        v->_rvLvlOff[l] = root->_rvLvlOff[rl] + absSlice * root->_rvLvlPitch[rl] * rh - baseOff;
        v->_rvLvlPitch[l] = root->_rvLvlPitch[rl];
    }
    v->_rvKind = (uint8_t)vk;
    v->_rvImgs = vk == RV_TEX_CUBE ? 6 : vk == RV_TEX_3D ? 1 : sl.length; /* cube array: 6 per cube */
    v->_rvDepth = vk == RV_TEX_3D ? ((root->_rvDepth ? root->_rvDepth : 1) >> absBase
                                         ? (root->_rvDepth ? root->_rvDepth : 1) >> absBase
                                         : 1)
                                  : 1;
    v->_rvBaseSlice = absSlice;
    texture_resource_id(v);
    return v;
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf {
    return [self rvViewWithPixelFormat:pf
                           textureType:rv_kind_mtl(_rvKind)
                                levels:(NSRange){0, _rvLevels > 1 ? _rvLevels : 1}
                                slices:(NSRange){0, _rvKind == RV_TEX_3D ? 1 : rv_tex_imgs(self, 0)}
                               swizzle:_rvSwizzle ? _rvSwizzle : RV_SWIZZLE_IDENTITY];
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf
                        textureType:(NSUInteger)tt
                             levels:(NSRange)lv
                             slices:(NSRange)sl {
    return [self rvViewWithPixelFormat:pf
                           textureType:tt
                                levels:lv
                                slices:sl
                               swizzle:_rvSwizzle ? _rvSwizzle : RV_SWIZZLE_IDENTITY];
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf
                        textureType:(NSUInteger)tt
                             levels:(NSRange)lv
                             slices:(NSRange)sl
                            swizzle:(RvSwizzleChannels)c {
    const uint32_t sw =
        (uint32_t)c.red | (uint32_t)c.green << 8 | (uint32_t)c.blue << 16 | (uint32_t)c.alpha << 24;
    return [self rvViewWithPixelFormat:pf textureType:tt levels:lv slices:sl swizzle:sw];
}
- (NSUInteger)width {
    return _rvTexels ? _rvTexels : _width;
}
- (NSUInteger)height {
    return _rvTexels ? 1 : _height;
}
- (NSUInteger)depth {
    return _rvKind == RV_TEX_3D && _rvDepth ? _rvDepth : 1;
}
- (NSUInteger)mipmapLevelCount {
    return _rvLevels > 1 ? _rvLevels : 1;
}
/* both count from -parentTexture, which is the texture that owns the memory, also for a view of a view */
- (NSUInteger)parentRelativeLevel {
    return _rvBaseLevel;
}
- (NSUInteger)parentRelativeSlice {
    return _rvBaseSlice;
}
- (NSUInteger)sampleCount {
    return _rvKind == RV_TEX_2D_MS ? 4u : 1u;
}
- (NSUInteger)arrayLength {
    if (_rvKind == RV_TEX_CUBE_ARRAY) return _rvImgs >= 6 ? _rvImgs / 6 : 1; /* cubes */
    return (_rvKind == RV_TEX_1D_ARRAY || _rvKind == RV_TEX_2D_ARRAY) && _rvImgs ? _rvImgs : 1;
}
- (NSUInteger)pixelFormat { return _pixelFormat; }
- (NSUInteger)textureType {
    if (_rvTexels) return 9; /* MTLTextureTypeTextureBuffer */
    return rv_kind_mtl(_rvKind);
}
- (void *)contents { return _contents; }
- (uint32_t)gpuVa { return _gpuVa; }
- (uint32_t)boHandle { return _boHandle; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLTexture") == 0 || strcmp(pn, "MTLResource") == 0 || strcmp(pn, "MTLTextureSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
/* the images of 'box' in one plane of a depth and stencil texture, one 'host' plane each */
static void rv_tex_plane_transfer(MalumV3DTexture *t, int plane, NSUInteger level, MalumBox box,
                                  MalumStrides host, void *rows, BOOL load) {
    for (NSUInteger z = 0; z < box.depth; ++z)
        rv_tex_plane_move(t, plane, level, box.x, (box.z + z) * rv_lvl_h(t, level) + box.y, box.width,
                          box.height, (uint8_t *)rows + z * host.plane, host.row, load);
}
static void transfer_texture(MalumV3DTexture *t, MTLRegion region, NSUInteger level, NSUInteger slice,
                             MalumStrides stride, const void *input, void *output) {
    const char *operation = input ? "replaceRegion" : "getBytes";
    if (t->_rvKind == RV_TEX_2D_MS) {
        rv_tex_ms_cpu_refused(t, operation);
        return;
    }
    MalumV3DTexture *root = rv_tex_root(t);
    if (!root->_contents || (!input && !output)) return;
    const BOOL volume = t->_rvKind == RV_TEX_3D;
    const int plane = rv_tex_plane(t, 0);
    if (level >= RV_MAX_LEVELS || (level && level >= t->_rvLevels) ||
        (volume ? slice != 0 : (region.origin.z || region.size.depth > 1))) {
        rv_tex_io_refused(t, operation, region, level, slice);
        return;
    }

    MalumLevel layout = {
        .capacity = root->_allocationBytes ? root->_allocationBytes : root->_bytesLen,
        .pitch = level ? t->_rvLvlPitch[level] : t->_pitch,
        .pixelBytes = rv_plane_bpp(t, plane),
        .width = (t->_width >> level) ?: 1,
        .height = (t->_height >> level) ?: 1,
        .planes = rv_tex_imgs(t, level),
    };
    MalumBox box = {region.origin.x,   region.origin.y,    volume ? region.origin.z : slice,
                    region.size.width, region.size.height, volume ? region.size.depth : 1};
    MalumTransfer plan;
    const NSUInteger side = malum_block_side(t->_pixelFormat);
    if ((side > 1 && !malum_block_region(&layout, &box, side)) ||
        __builtin_add_overflow(t->_rvViewBaseOff, level ? t->_rvLvlOff[level] : 0, &layout.offset) ||
        !malum_transfer_plan(layout, box, stride, &plan)) {
        rv_tex_io_refused(t, operation, region, level, slice);
        return;
    }

    if (gIsWindowServer) mfrp_desktop_barrier();
    mfws_flush();
    uint8_t *pixels = (uint8_t *)root->_contents + plan.offset;
    if (output) {
        /* the reader takes what a queued pass draws (asyncpass also queues IOSurface targets) */
        if (root->_iosurface && rv_async_passes()) mfrp_desktop_barrier();
        mfrp_wait_cpu(rv_tex_memory(root), 1);
    }
    const uint8_t wasDirty = root->_cpuDirty;
    if (input) {
        rv_tex_sync_for_cpu(t);
        if (plane)
            rv_tex_plane_transfer(t, plane, level, box, plan.host, (void *)(uintptr_t)input, NO);
        else
            malum_copy_rows(plan, pixels, plan.texture, input, plan.host);
        if (!level && !box.z && box.depth == 1) t->_srcKind |= 1;
        rv_tex_mark_cpu_wrote(t);
    }
    // A CPU read consumes GPU writes. A CPU upload publishes its own writes.
    if (root->_boHandle && root->_conn) {
        const uint64_t start = rv_uptime_ns();
        uint64_t syncedBytes = layout.capacity;
        size_t syncOff = 0, syncLen = 0, boBase = 0, boOff = 0;
        BOOL haveRange = NO, usedRange = NO;
        if (root->_gpuVa) {
            if (root->_parentBuf)
                boBase = root->_parentBufOff;
            else if (root->_iosurface && root->_contents && IOSurfaceGetBaseAddress(root->_iosurface))
                boBase = (size_t)((uint8_t *)root->_contents -
                                  (uint8_t *)IOSurfaceGetBaseAddress(root->_iosurface));
            if (plane)
                haveRange = malum_plane_byte_span(layout.offset, layout.pitch, layout.width, layout.height,
                                                  box.z, box.depth, box.y, box.height, plane,
                                                  root->_pixelFormat == 260, &syncOff, &syncLen) != 0;
            else
                haveRange = malum_transfer_byte_span(plan, &syncOff, &syncLen) != 0;
        }
        if (haveRange && syncOff <= layout.capacity && syncLen <= layout.capacity - syncOff &&
            syncLen <= UINT32_MAX && !__builtin_add_overflow(boBase, syncOff, &boOff) &&
            boOff <= (size_t)UINT32_MAX - root->_gpuVa) {
            mfcs_clean(root->_conn, root->_boHandle, root->_gpuVa + (uint32_t)boOff, (uint32_t)syncLen, 1);
            syncedBytes = syncLen;
            usedRange = YES;
        } else {
            const uint64_t handle = root->_boHandle;
            IOConnectCallScalarMethod(root->_conn, MALUM_SYNC_BUFFER, &handle, 1, NULL, NULL);
        }
        mfcs_perf_add_sync(rv_uptime_ns() - start, syncedBytes, 0, 1, 0);
        root->_gpuNeedsCpuSync = 0;
        /* Flush completed: clear _cpuDirty when no earlier un-flushed CPU writes remain outside the
         * synced byte span so the next TFU/render job does not re-clean the entire BO. */
        if (input && (!wasDirty || !usedRange || (syncOff == 0 && syncLen == layout.capacity)))
            root->_cpuDirty = 0;
    }
    if (output && plane)
        rv_tex_plane_transfer(t, plane, level, box, plan.host, output, YES);
    else if (output)
        malum_copy_rows(plan, output, plan.host, pixels, plan.texture);
}

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)src
          bytesPerRow:(NSUInteger)row
        bytesPerImage:(NSUInteger)image {
    transfer_texture(self, region, level, slice, (MalumStrides){row, image}, src, NULL);
}
- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
            withBytes:(const void *)src
          bytesPerRow:(NSUInteger)row {
    transfer_texture(self, region, level, 0, (MalumStrides){row, 0}, src, NULL);
}
- (void)getBytes:(void *)dst
      bytesPerRow:(NSUInteger)row
    bytesPerImage:(NSUInteger)image
       fromRegion:(MTLRegion)region
      mipmapLevel:(NSUInteger)level
            slice:(NSUInteger)slice {
    transfer_texture(self, region, level, slice, (MalumStrides){row, image}, NULL, dst);
}
- (void)getBytes:(void *)dst
     bytesPerRow:(NSUInteger)row
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level {
    transfer_texture(self, region, level, 0, (MalumStrides){row, 0}, NULL, dst);
}
@end
