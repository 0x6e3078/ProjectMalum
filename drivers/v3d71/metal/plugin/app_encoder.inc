/* Applications' MTLRenderCommandEncoder.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* ------------------------------------------------------------------------------------------
 * Application render encoder: draws with AIR render pipelines (mfrp). The pass is one V3D
 * render job unless a barrier or capacity limit splits it. Draws are encoded
 * as they come and the job runs at endEncoding, in encoding order with the command buffer's
 * compute and blit work (which also runs as it is encoded).
 * ------------------------------------------------------------------------------------------ */
@interface MalumV3DAppRenderEncoder : NSObject {
  @public
    MalumV3DCommandBuffer *_cb;
    MalumV3DMTLDevice *_device;
    struct mfrp_pass *_pass;
    struct mfrp_draw_state _st;
    uint8_t *_bytes[2][MFCS_MAX_BUFFERS];
    NSUInteger _bytesCap[2][MFCS_MAX_BUFFERS];
    uint64_t _bytesGen;
    id *_keep;
    NSUInteger _nkeep, _capKeep;
    uint32_t _rtW, _rtH;
    NSUInteger _visMode;
    uint32_t _draws;
    BOOL _failed, _ended;
    BOOL _passWrites; /* a draw of this pass used a pipeline that stores to memory */
    NSString *_label;
    struct rv_mirror_set _mir; /* mirrored buffers the pass uses */
    /* the buffer bound at each vertex (0) and fragment (1) buffer index (kept by rvKeep:), for the
     * bytes each draw reads of a mirrored one (apprange) */
    MalumV3DBuffer *_bufObj[2][MFCS_MAX_BUFFERS];
    MalumV3DTexture *_colorTexs[MFRP_MAX_RTS];
    MalumV3DTexture *_zsTexs[2];
    MalumV3DTexture *_resolveTexs[MFRP_MAX_RTS]; /* 4x: the resolve textures (kept by rvKeep:) */
    /* tile render pipelines: the pass (continued after -dispatchThreadsPerTile:), its colour
     * attachments' mipmap levels, tile size (0: 32), bound tile pipeline (kept by rvKeep:) and
     * the tile function's bindings */
    struct mfrp_pass_desc _pd;
    NSUInteger _colorLvl[MFRP_MAX_RTS];
    NSUInteger _colorImg[MFRP_MAX_RTS]; /* attachment slice / depth plane */
    uint32_t _tileW, _tileH;
    MalumV3DRenderPipelineState *_tilePso;
    MalumV3DComputeCommandEncoder *_tileCE;
    /* visibilityResultBuffer (kept by rvKeep:), and the places in it the pass names: what
     * mfrp_pass_count calls an entry is the place's number here. _visMode is the current mode,
     * _visEntry its entry. */
    MalumV3DBuffer *_visBuf;
    BOOL _visAdd; /* MTLVisibilityResultTypeAccumulate */
    struct rv_visibility {
        NSUInteger offset;
        uint64_t samples;
        BOOL any; /* MTLVisibilityResultModeBoolean */
    } *_vis;
    uint32_t _nvis, _capVis, _visEntry;
}
- (void)rvResetDrawState;
@end

static void rv_app_tex(struct mfcs_texture *mt, id obj, struct rv_mirror_set *mir) {
    memset(mt, 0, sizeof(*mt));
    if (!obj || !malum_is_cls(obj, "MalumV3DTexture")) return;
    MalumV3DTexture *t = (MalumV3DTexture *)obj;
    if (t->_parentBuf) {
        uint32_t bh = 0, bva = 0;
        if (rv_buf_gpu(t->_parentBuf, &bh, &bva)) rv_mirror_note(mir, t->_parentBuf);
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
    mt->width = (uint32_t)t->_width;
    mt->height = (uint32_t)t->_height;
    mt->pitch = (uint32_t)t->_pitch;
    mt->pixel_format = (uint32_t)t->_pixelFormat;
    mt->surface_id = rv_ws_surface_id(t);
    mt->alias = rv_surface_alias(t);
    mt->swizzle = t->_rvSwizzle; /* reads and samples only (mfcs); attachments ignore it */
    mt->kind = t->_rvKind;       /* RV_TEX_* = MFCS_TEX_* */
    mt->layers = (uint32_t)rv_tex_imgs(t, 0);
    if (!t->_parentBuf) {
        mt->gen = rv_tex_gen(t);
        mt->owned_bo = rv_owned_texture(t);
        mt->gpu_clean = (uint8_t)rv_tex_is_gpu_clean(t);
        mt->no_post_sync = gIsWindowServer ? 1 : 0;
    }
    /* a mipmapped texture's levels live in its own BO after level 0 */
    if (t->_rvLevels > 1 && !t->_parentBuf && !t->_iosurface && t->_boHandle) {
        mt->levels = (uint32_t)t->_rvLevels;
        mt->level_offset[0] = mt->offset;
        mt->level_pitch[0] = mt->pitch;
        for (NSUInteger l = 1; l < t->_rvLevels && l < RV_MAX_LEVELS; ++l) {
            mt->level_offset[l] = mt->offset + (uint32_t)t->_rvLvlOff[l];
            mt->level_pitch[l] = (uint32_t)t->_rvLvlPitch[l];
        }
    }
}

/* Attachment setup needs the full image pitch for locating stencil. */
static void rv_app_shader_tex(struct mfcs_texture *mt, id obj, struct rv_mirror_set *mir) {
    rv_app_tex(mt, obj, mir);
    if (!obj || !malum_is_cls(obj, "MalumV3DTexture")) return; /* the slot is empty now */
    rv_bind_plane(mt, rv_tex_root(obj)->_pixelFormat);
}

/* Only an owned 2D allocation has a complete write history. Both Metal
 * encoders snapshot its previous layout before the store and publish the
 * reserved version only after submission succeeds. The pass checks that
 * a single level was actually stored before retaining other levels. */
static int rv_end_color_pass(struct mfrp_pass *pass, MalumV3DTexture *root, uint64_t *stored, uint64_t *us,
                             char *err, size_t errSize) {
    struct mfcs_texture chain;
    const BOOL mip = root && root->_rvLevels > 1 && root->_rvKind == RV_TEX_2D && !root->_iosurface &&
                     !root->_parentBuf && root->_boHandle;
    if (mip) rv_app_tex(&chain, root, NULL);
    *stored = root ? ++gMalumTexGen : 0;
    return mfrp_pass_end_mip(pass, mip ? &chain : NULL, *stored, us, err, errSize);
}

/* The MTLBuffers holding attachments a render pass stores to (malum_stored_parents): the pass
 * writes them even when no pipeline writes memory, and only a writeback of the buffer's mirror
 * brings that to host memory. Without it the next pass that uses the buffer uploads the stale host
 * bytes over the GPU's result (RenderBox's icon layers: stripes and noise in Dock icons). */
#define RV_ATT_SLOTS (2 * MFRP_MAX_RTS + 2)
static unsigned rv_stored_attachment_buffers(MalumV3DTexture *const colors[MFRP_MAX_RTS],
                                             MalumV3DTexture *const resolves[MFRP_MAX_RTS],
                                             MalumV3DTexture *const zs[2], const struct mfrp_pass_desc *pd,
                                             const void *out[RV_ATT_SLOTS]) {
    const void *parent[RV_ATT_SLOTS];
    uint8_t stored[RV_ATT_SLOTS];
    unsigned n = 0;
    for (unsigned i = 0; i < MFRP_MAX_RTS; ++i) {
        parent[n] = colors[i] ? (__bridge const void *)colors[i]->_parentBuf : NULL;
        stored[n++] = pd->color[i].store;
        parent[n] = resolves[i] ? (__bridge const void *)resolves[i]->_parentBuf : NULL;
        stored[n++] = pd->color[i].resolve;
    }
    parent[n] = zs[0] ? (__bridge const void *)zs[0]->_parentBuf : NULL;
    stored[n++] = pd->depth.store;
    parent[n] = zs[1] ? (__bridge const void *)zs[1]->_parentBuf : NULL;
    stored[n++] = pd->stencil.store;
    return malum_stored_parents(parent, stored, n, out);
}

static void rv_app_sampler(struct mfcs_sampler *ms, id so) {
    memset(ms, 0, sizeof(*ms));
    if (!so || !malum_is_cls(so, "MalumV3DSamplerState")) return;
    MalumV3DSamplerState *ss = (MalumV3DSamplerState *)so;
    ms->valid = 1;
    ms->min_linear = ss->_rvMinLinear;
    ms->mag_linear = ss->_rvMagLinear;
    ms->addr_s = ss->_rvAddrS;
    ms->addr_t = ss->_rvAddrT;
    ms->normalized = (uint8_t)ss->_rvNormalized;
    ms->border = ss->_rvBorder;
    ms->mip = ss->_rvMip;
    ms->addr_r = ss->_rvAddrR;
    ms->compare = ss->_rvCompare;
    ms->lod_clamp = 1;
    ms->lod_min = ss->_rvLodMin;
    ms->lod_max = ss->_rvLodMax;
    ms->max_aniso = ss->_rvAniso;
}
/* the encoders' lodMinClamp:lodMaxClamp: setters replace the sampler's clamps (Apple's GPU,
 * r2u/lod.m: a 1.5-2.5 sampler bound with 0.25-1.25 samples LODs 0.25-1.25) */
static void rv_app_sampler_lod(struct mfcs_sampler *ms, id so, float lo, float hi) {
    rv_app_sampler(ms, so);
    if (!ms->valid) return;
    ms->lod_min = lo;
    ms->lod_max = hi;
}

/* the memory of image 'aimg' (array slice / cube face / 3D depth plane) of level 'lvl' of 't' as
 * an attachment: mt (rv_app_tex) with that image's offset, size and pitch. NULL, else why not */
static const char *rv_app_att_image(struct mfcs_texture *mt, MalumV3DTexture *t, NSUInteger lvl,
                                    NSUInteger aslice, NSUInteger aplane, const char *what,
                                    struct rv_mirror_set *mir) {
    static char sWhy[120];
    /* an array slice / cube face, or a 3D texture's depth plane: that image of the level */
    if (t->_rvKind == RV_TEX_3D ? aslice != 0 : aplane != 0) {
        snprintf(sWhy, sizeof(sWhy), "%s %s", what,
                 t->_rvKind == RV_TEX_3D ? "slice of a 3D texture"
                                         : "depth plane of a texture that is not 3D");
        return sWhy;
    }
    const NSUInteger aimg = t->_rvKind == RV_TEX_3D ? aplane : aslice;
    if (aimg >= rv_tex_imgs(t, lvl)) {
        snprintf(sWhy, sizeof(sWhy), "%s slice/depth plane out of range", what);
        return sWhy;
    }
    rv_app_tex(mt, t, mir);
    if (lvl > 0) {
        uint8_t *lp = NULL;
        NSUInteger lpitch = 0, lw = 0, lh = 0;
        if (!malum_tex_level(t, lvl, &lp, &lpitch, &lw, &lh)) {
            snprintf(sWhy, sizeof(sWhy), "%s mipmap level out of range", what);
            return sWhy;
        }
        mt->offset += (uint32_t)t->_rvLvlOff[lvl];
        mt->width = (uint32_t)lw;
        mt->height = (uint32_t)lh;
        mt->pitch = (uint32_t)lpitch;
    }
    mt->offset += (uint32_t)(aimg * mt->pitch * mt->height);
    return NULL;
}
/* colour / depth / stencil attachment of a render pass descriptor; *samples: its texture's
 * sample count (0: no texture). layers > 1: a layered pass (renderTargetArrayLength) - the
 * attachment's slices (cube faces, 3D depth planes) from its slice on, one per layer */
static const char *rv_app_attachment(struct mfrp_attachment *ma, id att, BOOL color,
                                     struct rv_mirror_set *mir, uint32_t *samples, NSUInteger layers) {
    memset(ma, 0, sizeof(*ma));
    *samples = 0;
    id tex = rv_msg_o(att, @selector(texture));
    if (!tex) return NULL;
    if (!malum_is_cls(tex, "MalumV3DTexture")) return "attachment texture is not a V3D texture";
    const NSUInteger lvl = rv_msg_u(att, @selector(level), 0);
    const NSUInteger aslice = rv_msg_u(att, @selector(slice), 0),
                     aplane = rv_msg_u(att, @selector(depthPlane), 0);
    MalumV3DTexture *t = (MalumV3DTexture *)tex;
    const BOOL ms = t->_rvKind == RV_TEX_2D_MS;
    *samples = ms ? 4u : 1u;
    id rtex = rv_msg_o(att, @selector(resolveTexture));
    const NSUInteger store = rv_msg_u(att, @selector(storeAction), 1);
    if (rtex && !color) return "depth/stencil multisample resolve is unsupported";
    if (rtex && !ms) return "a resolve texture for a single-sampled attachment";
    if (rtex) {
        /* MTLStoreActionMultisampleResolve / StoreAndMultisampleResolve, or Unknown (set later) */
        if (!malum_is_cls(rtex, "MalumV3DTexture")) return "resolve texture is not a V3D texture";
        MalumV3DTexture *r = (MalumV3DTexture *)rtex;
        if (r->_rvKind == RV_TEX_2D_MS) return "a 4x resolve texture";
        if (r->_pixelFormat != t->_pixelFormat) return "a resolve texture of another pixel format";
        struct mfcs_texture rt;
        const char *why = rv_app_att_image(&rt, r, rv_msg_u(att, @selector(resolveLevel), 0),
                                           rv_msg_u(att, @selector(resolveSlice), 0),
                                           rv_msg_u(att, @selector(resolveDepthPlane), 0), "resolve", mir);
        if (why) return why;
        if (rt.width < t->_width || rt.height < t->_height)
            return "resolve texture level smaller than the attachment";
        ma->resolve_handle = rt.handle;
        ma->resolve_alias = rt.alias;
        ma->resolve_va = rt.va;
        ma->resolve_offset = rt.offset;
        ma->resolve_pitch = rt.pitch;
        ma->resolve_gpu_clean = rt.gpu_clean;
        ma->resolve_no_post_sync = rt.no_post_sync;
        ma->resolve = (store == 2 || store == 3 || store == 4) ? 1 : 0;
    } else if (store == 2 || store == 3) {
        return "multisample resolve store action without a resolve texture";
    }
    struct mfcs_texture mt;
    const char *why = rv_app_att_image(&mt, t, lvl, aslice, aplane, "attachment", mir);
    if (why) return why;
    if (layers > 1) {
        /* the level's images follow each other (rv_app_att_image) */
        const NSUInteger aimg = t->_rvKind == RV_TEX_3D ? aplane : aslice;
        if (aimg + layers > rv_tex_imgs(t, lvl))
            return "renderTargetArrayLength runs past the attachment texture's slices";
        ma->layer_stride = mt.pitch * mt.height;
    }
    ma->pixel_format = (uint32_t)t->_pixelFormat;
    ma->handle = mt.handle;
    ma->va = mt.va;
    ma->offset = mt.offset;
    ma->width = mt.width;
    ma->height = mt.height;
    ma->pitch = mt.pitch;
    ma->gpu_clean = mt.gpu_clean;
    ma->no_post_sync = mt.no_post_sync;
    ma->alias = mt.alias;
    ma->load = (uint8_t)rv_msg_u(att, @selector(loadAction), 0);
    if (color) {
        /* storing is a valid "don't care"; only memoryless targets have nowhere to go. 4x: the
         * samples are stored for Store / StoreAndMultisampleResolve / Unknown (until
         * setColorStoreAction:atIndex: says) - not for a resolve only or don't care, four times
         * the memory traffic of the pixels */
        ma->store = ms ? (store == 1 || store == 3 || store == 4 ? 1 : 0) : (store != 0 ? 1 : 0);
        MTLClearColor cc = rv_msg_cc(att, @selector(clearColor));
        ma->clear[0] = cc.red;
        ma->clear[1] = cc.green;
        ma->clear[2] = cc.blue;
        ma->clear[3] = cc.alpha;
    } else {
        /* Unknown reserves backing now so the encoder can request Store later. */
        ma->store = store == 1 || store == 4;
        /* their stencil is UIF S8, which only a native allocation lays out */
        if ((ma->pixel_format == 260 || ma->pixel_format == 253) && (ma->load == 1 || ma->store)) {
            MalumV3DTexture *root = rv_tex_root(t);
            if (root->_parentBuf || root->_iosurface || root->_pixelFormat != ma->pixel_format)
                return ma->pixel_format == 260 ? "combined depth/stencil requires a native texture allocation"
                                               : "a loaded or stored Stencil8 attachment requires a native "
                                                 "texture allocation";
        }
        ma->clear[0] = rv_msg_d(att, @selector(clearDepth), 1.0);
        ma->clear[1] = (double)rv_msg_u(att, @selector(clearStencil), 0);
    }
    return NULL;
}

/* Diagnosis (diagnostic builds, the word "dumprt" in /private/tmp/malum_off): once a pass has run,
 * a 16-bit float colour attachment of at least 64x64 goes to /private/tmp/malum_dump/ as raw rows
 * without padding, at most 64 files per process. Waiting for the pass makes it synchronous. */
static void rv_dump_attachment(MalumV3DTexture *t, NSUInteger level, NSUInteger image, unsigned index) {
    static int sDumps;
    if (!MALUM_GRAPHICS_DIAGNOSTICS || !t || sDumps >= 64 || !rv_off("dumprt")) return;
    const NSUInteger pf = t->_pixelFormat;
    if (pf != 25 && pf != 65 && pf != 115) return;
    uint8_t *p = NULL;
    NSUInteger pitch = 0, w = 0, h = 0;
    rv_tex_sync_for_cpu(t);
    if (!malum_tex_level(t, level, &p, &pitch, &w, &h) || w < 64 || h < 64) return;
    p += image * h * pitch;
    MalumV3DTexture *r = rv_tex_root(t);
    char path[200];
    (void)mkdir("/private/tmp/malum_dump", 0755);
    snprintf(path, sizeof(path), "/private/tmp/malum_dump/%d-%02d-h%u-rt%u-%lux%lu-f%lu-l%lu.raw", getpid(),
             sDumps++, r ? (unsigned)r->_boHandle : 0u, index, (unsigned long)w, (unsigned long)h,
             (unsigned long)pf, (unsigned long)level);
    const int fd = open(path, 0x0601, 0644);
    if (fd < 0) return;
    for (NSUInteger y = 0; y < h; ++y)
        (void)write(fd, p + y * pitch, w * malum_bpp(pf));
    close(fd);
}

/* passmerge (malum_off: off, a job per pass as before): passes that continue an earlier one on the
 * same target share its job (mfrp_pass_resume). */
static void rv_merge_set(void) {
    if (MALUM_GPU_HAS_PASS_MERGE)
        mfrp_set_merge(gIsWindowServer || rv_off_word("passmerge") ? 0
                       : rv_off_word("mergestore")                 ? MFRP_MERGE_PASSES
                                                                   : MFRP_MERGE_PASSES | MFRP_MERGE_STORES);
}

@implementation MalumV3DAppRenderEncoder
MALUM_COMMAND_ERRORS("render command encoder")
- (void)rvUnsupported:(const char *)m {
    [self rvFail:m];
}
- (void)rvFail:(const char *)m {
    if (!_cb->_rvErr[0]) snprintf(_cb->_rvErr, sizeof(_cb->_rvErr), "%s", m);
    _failed = YES;
    static int sLogs = 0;
    if (sLogs < 40) {
        ++sLogs;
        char b[420];
        snprintf(b, sizeof(b), "render encoder: %s", m);
        malum_public_log(b);
    }
}
- (void)rvKeep:(id)o {
    if (!o) return;
    /* kept already by one of the last bindings: the same pipeline, buffer and textures are bound
     * again draw after draw (one retain keeps it until the encoder goes) */
    for (NSUInteger k = _nkeep, m = 0; k && m < 8; --k, ++m)
        if (_keep[k - 1] == o) return;
    if (_nkeep == _capKeep) {
        NSUInteger cap = _capKeep ? _capKeep * 2 : 64;
        id *k = realloc(_keep, cap * sizeof(id));
        if (!k) return;
        _keep = k;
        _capKeep = cap;
    }
    _keep[_nkeep++] = [o retain];
}
- (instancetype)initWithCommandBuffer:(MalumV3DCommandBuffer *)cb
                               device:(MalumV3DMTLDevice *)dev
                           descriptor:(id)desc {
    if (!(self = [super init])) return nil;
    _cb = cb;
    _device = dev;
    /* apprange (malum_off: off, every mirror copied whole as before): a pass whose pipelines store
     * nothing to memory uploads only the bytes of each mirrored buffer its draws read
     * (rv_app_note_draw, rv_mirror_upload_ranged). WindowServer has its own (mirrange). */
    _mir.ranged = !gIsWindowServer && !rv_off_word("apprange");
    _st.depth_compare = 7;
    _st.vs.tex_gen = 1;
    _st.fs.tex_gen = 1;
    for (int f = 0; f < 2; ++f) {
        struct mfrp_stencil_face *sf = f ? &_st.stencil_back : &_st.stencil_front;
        sf->compare = 7;
        sf->read_mask = 0xff;
        sf->write_mask = 0xff;
    }
    struct mfrp_pass_desc pd;
    memset(&pd, 0, sizeof(pd));
    const char *bad = NULL;
    id atts = rv_msg_o(desc, @selector(colorAttachments));
    uint32_t w = 0, h = 0;
    /* the attachments' sample count (Metal: all the same): 4 - V3D's 4x tile buffer */
    uint32_t samples = 0, asamples = 0;
    /* layered rendering: the vertex function's [[render_target_array_index]] picks one of
     * 'layers' slices of every attachment (a geometry shader hands the layer to V3D's binner,
     * which keeps tile lists per layer) */
    const NSUInteger layers = rv_msg_u(desc, @selector(renderTargetArrayLength), 0);
    pd.layers = layers > 1 ? (uint32_t)layers : 0;
    for (unsigned i = 0; i < MFRP_MAX_RTS && atts && !bad; ++i) {
        id a = [atts objectAtIndexedSubscript:i];
        if (!a) continue;
        bad = rv_app_attachment(&pd.color[i], a, YES, &_mir, &asamples, layers);
        if (!bad && asamples && samples && asamples != samples)
            bad = "attachments of different sample counts";
        if (asamples) samples = asamples;
        if (!bad && pd.color[i].resolve_handle) {
            id rt = rv_msg_o(a, @selector(resolveTexture));
            [self rvKeep:rt];
            _resolveTexs[i] = (MalumV3DTexture *)rt;
        }
        if (pd.color[i].pixel_format) {
            if (!w || pd.color[i].width < w) w = pd.color[i].width;
            if (!h || pd.color[i].height < h) h = pd.color[i].height;
            id ctex = rv_msg_o(a, @selector(texture));
            [self rvKeep:ctex];
            if (ctex && malum_is_cls(ctex, "MalumV3DTexture")) _colorTexs[i] = (MalumV3DTexture *)ctex;
            _colorLvl[i] = rv_msg_u(a, @selector(level), 0);
            _colorImg[i] = rv_msg_u(a, @selector(slice), 0) + rv_msg_u(a, @selector(depthPlane), 0);
        }
    }
    /* MFRP_MAX_RTS == 8 (Ported from Pectin, 7423058c; MIT license): all 8 color targets supported. */
    id da = rv_msg_o(desc, @selector(depthAttachment)), sa = rv_msg_o(desc, @selector(stencilAttachment));
    for (int z = 0; z < 2 && !bad; ++z) {
        id za = z ? sa : da;
        if (!za) continue;
        bad = rv_app_attachment(z ? &pd.stencil : &pd.depth, za, NO, &_mir, &asamples, layers);
        if (!bad && asamples) {
            _zsTexs[z] = (MalumV3DTexture *)rv_msg_o(za, @selector(texture));
            [self rvKeep:_zsTexs[z]];
        }
        if (!bad && asamples && samples && asamples != samples)
            bad = "attachments of different sample counts";
        if (asamples) samples = asamples;
    }
    /* no attachments: the pass's raster sample count */
    if (!samples) samples = (uint32_t)rv_msg_u(desc, @selector(defaultRasterSampleCount), 1);
    pd.samples = samples > 1 ? samples : 1;
    for (int z = 0; z < 2 && !bad; ++z) {
        const struct mfrp_attachment *ma = z ? &pd.stencil : &pd.depth;
        if (!ma->pixel_format) continue;
        if (!w || ma->width < w) w = ma->width;
        if (!h || ma->height < h) h = ma->height;
    }
    /* wrong or missing, it is only an error once a draw counts (setVisibilityResultMode:offset:) */
    id vis = rv_msg_o(desc, @selector(visibilityResultBuffer));
    if (vis && malum_is_cls(vis, "MalumV3DBuffer")) {
        [self rvKeep:vis];
        _visBuf = (MalumV3DBuffer *)vis;
        _visAdd = rv_msg_u(desc, @selector(visibilityResultType), 0) == 1;
    }
    /* what the pass descriptor asks for that V3D cannot do - a rasterization rate map (variable
     * rasterization rate), custom sample positions (areProgrammableSamplePositionsSupported NO: V3D's
     * 4x positions are fixed), counter sample buffers (the device has no counter sets) */
    if (!bad && rv_msg_o(desc, @selector(rasterizationRateMap)))
        bad = "rasterizationRateMap: variable rasterization rate is not supported on V3D";
    if (!bad && [desc respondsToSelector:@selector(getSamplePositions:count:)] &&
        ((NSUInteger(*)(id, SEL, void *, NSUInteger))objc_msgSend)(desc, @selector(getSamplePositions:count:),
                                                                   NULL, 0))
        bad = "setSamplePositions:count: custom sample positions are not supported on V3D (programmable "
              "sample positions: NO)";
    {
        id sba = bad ? nil : rv_msg_o(desc, @selector(sampleBufferAttachments));
        for (NSUInteger i = 0; sba && i < 4 && !bad; ++i) {
            id a = [sba objectAtIndexedSubscript:i];
            if (a && rv_msg_o(a, @selector(sampleBuffer)))
                bad = "sampleBufferAttachments: counter sampling is not supported on V3D";
        }
    }
    const NSUInteger rw = rv_msg_u(desc, @selector(renderTargetWidth), 0);
    const NSUInteger rh = rv_msg_u(desc, @selector(renderTargetHeight), 0);
    if (!w && rw) w = (uint32_t)rw;
    if (!h && rh) h = (uint32_t)rh;
    pd.width = w;
    pd.height = h;
    _rtW = w;
    _rtH = h;
    _pd = pd;
    _tileW = (uint32_t)rv_msg_u(desc, @selector(tileWidth), 0);
    _tileH = (uint32_t)rv_msg_u(desc, @selector(tileHeight), 0);
    char err[360];
    if (bad) {
        snprintf(err, sizeof(err), "render pass: %s", bad);
        [self rvFail:err];
    } else if (!w || !h) {
        [self rvFail:"render pass without attachments or size"];
    } else if (!mfcs_init(gDev.conn)) {
        [self rvFail:"render pass: V3D back end unavailable"];
    } else {
        const int async = rv_async_passes();
        mfrp_set_async(async); /* its draws make the texture copies (rp_shadow) */
        /* Non-queued v1 MALUM_SUBMIT_TFU shadow copies (rp_ordered() == false) overtake the
         * v2 FIFO queue; drain any pending async blit TFU2 on this command buffer first. */
        if (!async) rv_cb_wait_tfu(cb);
        rv_merge_set();
        rv_set_cleaning();
        /* the pass before on the same target may go on (passmerge) */
        err[0] = 0;
        _pass = MALUM_GPU_HAS_PASS_MERGE && cb && !gIsWindowServer ? mfrp_pass_resume(&pd, &cb->_renderTicket)
                                                                   : NULL;
        if (!_pass) _pass = mfrp_pass_begin(&pd, err, sizeof(err));
        if (MALUM_GPU_HAS_PASS_SPLIT && _pass)
            mfrp_pass_set_prepare_split(_pass, rv_mirror_prepare_render, &_mir);
        if (!_pass) {
            char m[400];
            snprintf(m, sizeof(m), "render pass: %s", err);
            [self rvFail:m];
        }
    }
    _st.viewport[2] = w;
    _st.viewport[3] = h;
    _st.viewport[5] = 1.0;
    return self;
}
/* The draw state of a new encoder of this pass (the next sub-encoder of a parallel render
 * encoder starts with Metal's defaults - no pipeline, bindings or depth/stencil state, the full
 * viewport - while the pass and its attachments carry on) */
- (void)rvResetDrawState {
    memset(&_st, 0, sizeof(_st));
    memset(_bufObj, 0, sizeof(_bufObj));
    _st.depth_compare = 7;
    for (int f = 0; f < 2; ++f) {
        struct mfrp_stencil_face *sf = f ? &_st.stencil_back : &_st.stencil_front;
        sf->compare = 7;
        sf->read_mask = 0xff;
        sf->write_mask = 0xff;
    }
    _st.viewport[2] = _rtW;
    _st.viewport[3] = _rtH;
    _st.viewport[5] = 1.0;
    _visMode = 0;
    (void)mfrp_pass_count(_pass, MFRP_NOT_COUNTED);
    _tilePso = nil; /* (kept by rvKeep:) */
    if (_tileCE) {
        [_tileCE release];
        _tileCE = nil;
    }
}
- (void)dealloc {
    if (_pass) {
        mfrp_pass_abort(_pass);
        _pass = NULL;
    }
    if (_tileCE) [_tileCE release];
    for (int s = 0; s < 2; ++s)
        for (int i = 0; i < MFCS_MAX_BUFFERS; ++i)
            free(_bytes[s][i]);
    for (NSUInteger i = 0; i < _nkeep; ++i)
        [_keep[i] release];
    free(_keep);
    free(_vis);
    rv_mirror_free(&_mir);
    if (_label) [_label release];
    [super dealloc];
}
- (id)device {
    return _device;
}
- (NSString *)label {
    return _label;
}
- (void)setLabel:(NSString *)l {
    if (l) [l retain];
    if (_label) [_label release];
    _label = l;
}
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLRenderCommandEncoder") == 0 || strcmp(pn, "MTLCommandEncoder") == 0))
        return YES;
    return [super conformsToProtocol:aProtocol];
}
/* ---- state ---- */
- (void)setRenderPipelineState:(id)pso {
    if (!pso) {
        _st.pipeline = NULL;
        return;
    }
    if (malum_is_cls(pso, "MalumV3DRenderPipelineState") && ((MalumV3DRenderPipelineState *)pso)->_rvTileCs) {
        [self rvKeep:pso];
        _tilePso = (MalumV3DRenderPipelineState *)pso;
        return;
    }
    if (!malum_is_cls(pso, "MalumV3DRenderPipelineState") || !((MalumV3DRenderPipelineState *)pso)->_mfrp) {
        _st.pipeline = NULL;
        [self rvFail:"render pipeline state is not an application (AIR) pipeline"];
        return;
    }
    [self rvKeep:pso];
    _st.pipeline = (struct mfrp_pipeline *)((MalumV3DRenderPipelineState *)pso)->_mfrp;
}
- (void)setDepthStencilState:(id)dss {
    _st.depth_compare = 7;
    _st.depth_write = 0;
    _st.stencil_enabled = 0;
    if (!dss || !malum_is_cls(dss, "MalumV3DDepthStencilState")) return;
    MalumV3DDepthStencilState *d = (MalumV3DDepthStencilState *)dss;
    _st.depth_compare = d->_depthCompare;
    _st.depth_write = d->_depthWrite ? 1 : 0;
    _st.stencil_enabled = d->_stencilEnabled;
    for (int f = 0; f < 2; ++f) {
        struct mfrp_stencil_face *sf = f ? &_st.stencil_back : &_st.stencil_front;
        sf->compare = d->_st[f][0];
        sf->fail = d->_st[f][1];
        sf->depth_fail = d->_st[f][2];
        sf->pass = d->_st[f][3];
        sf->read_mask = d->_st[f][4];
        sf->write_mask = d->_st[f][5];
    }
}
- (void)setViewport:(MTLViewport)vp {
    _st.viewport[0] = vp.originX;
    _st.viewport[1] = vp.originY;
    _st.viewport[2] = vp.width;
    _st.viewport[3] = vp.height;
    _st.viewport[4] = vp.znear;
    _st.viewport[5] = vp.zfar;
}
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)c {
    if (v && c) [self setViewport:v[0]];
}
- (void)setScissorRect:(MTLScissorRect)rc {
    _st.has_scissor = 1;
    _st.scissor[0] = (uint32_t)rc.x;
    _st.scissor[1] = (uint32_t)rc.y;
    _st.scissor[2] = (uint32_t)rc.width;
    _st.scissor[3] = (uint32_t)rc.height;
}
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)c {
    if (r && c) [self setScissorRect:r[0]];
}
- (void)setCullMode:(NSUInteger)mode {
    _st.cull_mode = (uint8_t)mode;
}
- (void)setFrontFacingWinding:(NSUInteger)w {
    _st.winding = (uint8_t)w;
}
- (void)setTriangleFillMode:(NSUInteger)m {
    _st.fill_lines = m == 1;
}
- (void)setDepthClipMode:(NSUInteger)m {
    _st.depth_clamp = m == 1 ? 1 : 0;
}
- (void)setDepthBias:(float)db slopeScale:(float)ss clamp:(float)cl {
    _st.depth_bias = db;
    _st.depth_slope = ss;
    _st.depth_bias_clamp = cl;
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    _st.has_blend_color = 1;
    _st.blend_color[0] = r;
    _st.blend_color[1] = g;
    _st.blend_color[2] = b;
    _st.blend_color[3] = a;
}
- (void)setStencilReferenceValue:(uint32_t)v {
    _st.stencil_ref_front = _st.stencil_ref_back = v;
}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
    _st.stencil_ref_front = f;
    _st.stencil_ref_back = b;
}
/* Occlusion queries. V3D counts the samples that pass depth and stencil; the 64-bit results go into
 * the buffer when the pass is done (rvStoreVisibility). As on Apple's GPUs, a place that is named and
 * not drawn for becomes 0, one the pass never names keeps its bytes, and a boolean result is 1.
 * "occlusion" in malum_off: the first draw that counts fails the command buffer, as before. */
- (void)setVisibilityResultMode:(NSUInteger)mode offset:(NSUInteger)off {
    if (_failed || _ended) return;
    _visMode = mode;
    if (!mode) {
        (void)mfrp_pass_count(_pass, MFRP_NOT_COUNTED);
        return;
    }
    if (rv_off_word("occlusion")) return; /* rvDraw: refuses */
    if (mode > 2 || !_visBuf || off % 8 || _visBuf->_length < 8 || off > _visBuf->_length - 8) {
        char m[160];
        snprintf(m, sizeof(m), "setVisibilityResultMode:%lu offset:%lu: %s", (unsigned long)mode,
                 (unsigned long)off,
                 mode > 2  ? "no such mode"
                 : _visBuf ? "not a multiple of 8 inside the visibilityResultBuffer"
                           : "the pass has no visibilityResultBuffer");
        [self rvFail:m];
        return;
    }
    uint32_t i = _nvis;
    while (i && _vis[i - 1].offset != off)
        --i;
    if (!i) {
        if (_nvis == _capVis) {
            const uint32_t cap = _capVis ? 2 * _capVis : 16;
            struct rv_visibility *n = realloc(_vis, cap * sizeof(*n));
            if (!n) {
                [self rvFail:"out of memory for occlusion results"];
                return;
            }
            _vis = n;
            _capVis = cap;
        }
        _vis[_nvis++] = (struct rv_visibility){.offset = off};
        i = _nvis;
    }
    _visEntry = i - 1;
    _vis[_visEntry].any = mode == 1;
    if (!mfrp_pass_count(_pass, _visEntry)) [self rvFail:"out of memory for occlusion results"];
}
- (void)rvStoreVisibility {
    if (_failed || !_nvis) return;
    uint8_t *base = (uint8_t *)rv_buf_cpu(_visBuf);
    if (!base) {
        [self rvFail:"the visibilityResultBuffer has no memory the CPU can write"];
        return;
    }
    for (uint32_t i = 0; i < _nvis; ++i) {
        uint64_t was = 0, v = _vis[i].any ? _vis[i].samples != 0 : _vis[i].samples;
        if (_visAdd) memcpy(&was, base + _vis[i].offset, sizeof(was));
        v = _vis[i].any ? was | v : was + v;
        memcpy(base + _vis[i].offset, &v, sizeof(v));
    }
    [_visBuf didModifyRange:(NSRange){0, _visBuf->_length}];
}
/* ---- resources ---- */
static struct mfrp_stage_bindings *rv_stage(MalumV3DAppRenderEncoder *e, int s) {
    return s ? &e->_st.fs : &e->_st.vs;
}
- (void)rvSetBuffer:(id)buf offset:(NSUInteger)off index:(NSUInteger)idx stage:(int)s {
    if (idx >= MFCS_MAX_BUFFERS) return;
    struct mfcs_buffer *mb = &rv_stage(self, s)->buffers[idx];
    memset(mb, 0, sizeof(*mb));
    _bufObj[s ? 1 : 0][idx] = nil;
    if (!buf || !malum_is_cls(buf, "MalumV3DBuffer")) return;
    MalumV3DBuffer *b = (MalumV3DBuffer *)buf;
    rv_cb_use(_cb, buf);
    [self rvKeep:buf];
    uint32_t bh = 0, bva = 0;
    if (!rv_buf_gpu(b, &bh, &bva)) {
        char m[160];
        snprintf(m, sizeof(m), "buffer %lu (%lu bytes) has no GPU memory", (unsigned long)idx,
                 (unsigned long)b->_length);
        [self rvFail:m];
        return;
    }
    if (_mir.ranged)
        (void)rv_mirror_slot(&_mir, b); /* the bytes it is read for: at each draw (rv_app_note_draw) */
    else
        rv_mirror_note(&_mir, b);
    _bufObj[s ? 1 : 0][idx] = b;
    mb->handle = bh;
    mb->owned_bo = rv_owned_buffer(b);
    mb->alias = b->_iosurface ? IOSurfaceGetID(b->_iosurface) : 0;
    mb->va = bva;
    mb->offset = rv_bind_offset(b, off);
    mb->size = off < b->_length ? (uint32_t)(b->_length - off) : 0;
}
/* attributeStride: of a binding; MTLAttributeStrideStatic (RV_NSU_MAX) is none: 0, as the
 * plain setters leave it (Apple's GPU, scratchpad r2w/dyn4.m) */
- (void)rvSetStride:(NSUInteger)st index:(NSUInteger)idx stage:(int)s {
    if (idx >= MFCS_MAX_BUFFERS) return;
    rv_stage(self, s)->buffers[idx].attr_stride = st == RV_NSU_MAX   ? 0u
                                                  : st > 0xfffffffeu ? 0xfffffffeu
                                                                     : (uint32_t)st;
}
- (void)rvSetOffset:(NSUInteger)off index:(NSUInteger)idx stage:(int)s {
    if (idx >= MFCS_MAX_BUFFERS) return;
    struct mfcs_buffer *mb = &rv_stage(self, s)->buffers[idx];
    mb->attr_stride = 0;
    if (!mb->handle) return;
    /* from the buffer, not from the last offset: that may have been past the end */
    const MalumV3DBuffer *b = _bufObj[s ? 1 : 0][idx];
    mb->offset = rv_bind_offset(b, off);
    mb->size = off < b->_length ? (uint32_t)(b->_length - off) : 0;
}
- (void)rvSetBytes:(const void *)bytes length:(NSUInteger)len index:(NSUInteger)idx stage:(int)s {
    if (idx >= MFCS_MAX_BUFFERS) return;
    struct mfcs_buffer *mb = &rv_stage(self, s)->buffers[idx];
    memset(mb, 0, sizeof(*mb));
    _bufObj[s ? 1 : 0][idx] = nil;
    if (!bytes || !len) return;
    if (_bytesCap[s][idx] < len) {
        uint8_t *p = realloc(_bytes[s][idx], len);
        if (!p) return;
        _bytes[s][idx] = p;
        _bytesCap[s][idx] = len;
    }
    /* the encoder owns the copy until the draw has uploaded it */
    memcpy(_bytes[s][idx], bytes, len);
    mb->bytes = _bytes[s][idx];
    mb->bytes_len = (uint32_t)len;
    mb->bytes_gen = ++_bytesGen;
}
- (void)rvSetTexture:(id)t index:(NSUInteger)idx stage:(int)s {
    if (idx >= MFCS_MAX_TEXTURES) return;
    rv_cb_use(_cb, t);
    if (t) [self rvKeep:t];
    rv_app_shader_tex(&rv_stage(self, s)->textures[idx], t, &_mir);
    rv_stage(self, s)->tex_gen++;
}
- (void)rvSetSampler:(id)so index:(NSUInteger)idx stage:(int)s {
    if (idx >= MFCS_MAX_SAMPLERS) return;
    rv_app_sampler(&rv_stage(self, s)->samplers[idx], so);
}
- (void)rvSetSampler:(id)so lodMin:(float)lo lodMax:(float)hi index:(NSUInteger)idx stage:(int)s {
    if (idx >= MFCS_MAX_SAMPLERS) return;
    rv_app_sampler_lod(&rv_stage(self, s)->samplers[idx], so, lo, hi);
}
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self rvSetBuffer:b offset:o index:i stage:0];
}
- (void)setFragmentBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self rvSetBuffer:b offset:o index:i stage:1];
}
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self rvSetOffset:o index:i stage:0];
}
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self rvSetOffset:o index:i stage:1];
}
- (void)setVertexBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {
    [self rvSetBytes:p length:n index:i stage:0];
}
- (void)setFragmentBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {
    [self rvSetBytes:p length:n index:i stage:1];
}
- (void)setVertexBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k)
        [self rvSetBuffer:b ? b[k] : nil offset:o ? o[k] : 0 index:r.location + k stage:0];
}
/* attributeStride: forms: the stride of a MTLBufferLayoutStrideDynamic layout */
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    [self rvSetBuffer:b offset:o index:i stage:0];
    [self rvSetStride:st index:i stage:0];
}
- (void)setVertexBuffers:(const id *)b
                 offsets:(const NSUInteger *)o
        attributeStrides:(const NSUInteger *)st
               withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) {
        [self rvSetBuffer:b ? b[k] : nil offset:o ? o[k] : 0 index:r.location + k stage:0];
        [self rvSetStride:st ? st[k] : RV_NSU_MAX index:r.location + k stage:0];
    }
}
- (void)setVertexBufferOffset:(NSUInteger)o attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    [self rvSetOffset:o index:i stage:0];
    [self rvSetStride:st index:i stage:0];
}
- (void)setVertexBytes:(const void *)p
                length:(NSUInteger)n
       attributeStride:(NSUInteger)st
               atIndex:(NSUInteger)i {
    [self rvSetBytes:p length:n index:i stage:0];
    [self rvSetStride:st index:i stage:0];
}
- (void)setFragmentBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k)
        [self rvSetBuffer:b ? b[k] : nil offset:o ? o[k] : 0 index:r.location + k stage:1];
}
- (void)setVertexTexture:(id)t atIndex:(NSUInteger)i {
    [self rvSetTexture:t index:i stage:0];
}
- (void)setFragmentTexture:(id)t atIndex:(NSUInteger)i {
    [self rvSetTexture:t index:i stage:1];
}
- (void)setVertexTextures:(const id *)t withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k)
        [self rvSetTexture:t ? t[k] : nil index:r.location + k stage:0];
}
- (void)setFragmentTextures:(const id *)t withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k)
        [self rvSetTexture:t ? t[k] : nil index:r.location + k stage:1];
}
- (void)setVertexSamplerState:(id)s atIndex:(NSUInteger)i {
    [self rvSetSampler:s index:i stage:0];
}
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)i {
    [self rvSetSampler:s index:i stage:1];
}
/* Metal SPI: texture + its sampler in one call (see MalumV3DRenderCommandEncoder) */
- (void)setFragmentTexture:(id)t
            atTextureIndex:(NSUInteger)ti
              samplerState:(id)s
            atSamplerIndex:(NSUInteger)si {
    [self rvSetTexture:t index:ti stage:1];
    [self rvSetSampler:s index:si stage:1];
}
- (void)setVertexSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {
    [self rvSetSampler:s lodMin:a lodMax:b index:i stage:0];
}
- (void)setFragmentSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {
    [self rvSetSampler:s lodMin:a lodMax:b index:i stage:1];
}
- (void)setVertexSamplerStates:(const id *)s
                  lodMinClamps:(const float *)a
                  lodMaxClamps:(const float *)b
                     withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k)
        [self rvSetSampler:s ? s[k] : nil
                    lodMin:a ? a[k] : 0.0f
                    lodMax:b ? b[k] : RV_FLT_MAX
                     index:r.location + k
                     stage:0];
}
- (void)setFragmentSamplerStates:(const id *)s
                    lodMinClamps:(const float *)a
                    lodMaxClamps:(const float *)b
                       withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k)
        [self rvSetSampler:s ? s[k] : nil
                    lodMin:a ? a[k] : 0.0f
                    lodMax:b ? b[k] : RV_FLT_MAX
                     index:r.location + k
                     stage:1];
}
- (void)setVertexSamplerStates:(const id *)s withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k)
        [self rvSetSampler:s ? s[k] : nil index:r.location + k stage:0];
}
- (void)setFragmentSamplerStates:(const id *)s withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k)
        [self rvSetSampler:s ? s[k] : nil index:r.location + k stage:1];
}
/* resources are resident (one GPU address space) and work runs in encoding order */
- (void)useResource:(id)res usage:(NSUInteger)u {
    (void)u;
    [self rvKeep:res];
}
- (void)useResource:(id)res usage:(NSUInteger)u stages:(NSUInteger)st {
    (void)u;
    (void)st;
    [self rvKeep:res];
}
- (void)useResources:(const id *)res count:(NSUInteger)c usage:(NSUInteger)u {
    (void)u;
    for (NSUInteger i = 0; res && i < c; ++i)
        [self rvKeep:res[i]];
}
- (void)useResources:(const id *)res count:(NSUInteger)c usage:(NSUInteger)u stages:(NSUInteger)st {
    (void)u;
    (void)st;
    for (NSUInteger i = 0; res && i < c; ++i)
        [self rvKeep:res[i]];
}
- (void)useHeap:(id)h {
    [self rvKeep:h];
}
- (void)useHeap:(id)h stages:(NSUInteger)st {
    (void)st;
    [self rvKeep:h];
}
- (void)useHeaps:(const id *)h count:(NSUInteger)c {
    for (NSUInteger i = 0; h && i < c; ++i)
        [self rvKeep:h[i]];
}
- (void)useHeaps:(const id *)h count:(NSUInteger)c stages:(NSUInteger)st {
    (void)st;
    for (NSUInteger i = 0; h && i < c; ++i)
        [self rvKeep:h[i]];
}
/* Render pass barriers. What a pass's functions write here is its attachments
 * (fragment and tile stages): vertex and fragment functions' buffer stores and texture writes are
 * refused when the pipeline is made. A barrier after the fragment or tile stage over textures or
 * render targets - a later draw reads an attachment as a texture; the deprecated -textureBarrier -
 * needs those writes in memory, while V3D keeps a job's attachments in the tile buffer until the job
 * ends: the pass's job ends there and the pass goes on in a new job that loads them
 * (mfrp_pass_barrier). Barriers after the vertex, object or mesh stage, or over buffers only, order
 * writes these stages cannot make here: nothing to do. (Apple's GPUs have no fragment-stage barriers
 * at all; Metal's validation layer refuses them on this Mac.) */
enum { RV_SCOPE_BUFFERS = 1, RV_SCOPE_TEXTURES = 2, RV_SCOPE_RTS = 4 };
enum { RV_STAGE_FRAGMENT = 2, RV_STAGE_TILE = 4 };
- (void)rvBarrier:(const char *)what {
    if (_failed || _ended || !_pass) return;
    char err[360];
    if (!mfrp_pass_barrier(_pass, err, sizeof(err))) {
        char m[420];
        snprintf(m, sizeof(m), "%s: %s", what, err);
        [self rvFail:m];
    }
}
- (void)textureBarrier {
    [self rvBarrier:"textureBarrier"];
}
- (void)memoryBarrierWithScope:(NSUInteger)s afterStages:(NSUInteger)a beforeStages:(NSUInteger)b {
    if ((s & (RV_SCOPE_TEXTURES | RV_SCOPE_RTS)) && (a & (RV_STAGE_FRAGMENT | RV_STAGE_TILE)) && b)
        [self rvBarrier:"memoryBarrierWithScope:afterStages:beforeStages:"];
}
- (void)memoryBarrierWithResources:(const id *)r
                             count:(NSUInteger)c
                       afterStages:(NSUInteger)a
                      beforeStages:(NSUInteger)b {
    if (!(a & (RV_STAGE_FRAGMENT | RV_STAGE_TILE)) || !b) return;
    for (NSUInteger i = 0; r && i < c; ++i)
        if (r[i] && malum_is_cls(r[i], "MalumV3DTexture")) {
            [self rvBarrier:"memoryBarrierWithResources:count:afterStages:beforeStages:"];
            return;
        }
}
/* see the blit encoder's: nothing to wait for. (The pass's own draws are ordered by the render
 * pass barriers above.) */
- (void)updateFence:(id)f afterStages:(NSUInteger)s {
    (void)f;
    (void)s;
}
- (void)waitForFence:(id)f beforeStages:(NSUInteger)s {
    (void)f;
    (void)s;
}
- (void)barrierAfterQueueStages:(NSUInteger)a beforeStages:(NSUInteger)b {
    (void)a;
    (void)b;
}
- (void)pushDebugGroup:(NSString *)s {
    (void)s;
}
- (void)popDebugGroup {
}
- (void)insertDebugSignpost:(NSString *)s {
    (void)s;
}
/* The depth bounds test: fragments are kept where the depth already in the depth attachment is
 * in [min, max] (V3D 7.1's depth bounds test, as this Mac's GPU: dbt_capture). Metal turns it off
 * for [0, 1] (its default) and requires 0 <= min <= max <= 1. */
- (void)setDepthTestMinBound:(float)mn maxBound:(float)mx {
    if (_failed || _ended) return;
    if (!(mn >= 0.0f && mx <= 1.0f && mn <= mx)) {
        char m[160];
        snprintf(m, sizeof(m), "setDepthTestMinBound:%g maxBound:%g: Metal requires 0 <= min <= max <= 1", mn,
                 mx);
        [self rvFail:m];
        return;
    }
    _st.depth_bounds = !(mn == 0.0f && mx == 1.0f);
    _st.depth_bounds_min = mn;
    _st.depth_bounds_max = mx;
}
/* Logical to physical colour attachment remapping: the identity (no map, or each logical index i
 * to physical i) is what draws do; another mapping is refused - the pipeline's colour
 * outputs are bound to the attachment of the same index. */
- (void)setColorAttachmentMap:(id)map {
    if (_failed || _ended || !map || ![map respondsToSelector:@selector(getPhysicalIndexForLogicalIndex:)])
        return;
    for (NSUInteger i = 0; i < 8; ++i) {
        const NSUInteger ph = ((NSUInteger(*)(id, SEL, NSUInteger))objc_msgSend)(
            map, @selector(getPhysicalIndexForLogicalIndex:), i);
        if (ph != i) {
            char m[200];
            snprintf(m, sizeof(m),
                     "setColorAttachmentMap: logical colour output %lu to attachment %lu: only the identity "
                     "mapping is supported",
                     (unsigned long)i, (unsigned long)ph);
            [self rvFail:m];
            return;
        }
    }
}
/* Vertex amplification: one view (count 1, no offsets) is a plain draw; more views are refused -
 * V3D has no multiview, and pipelines with maxVertexAmplificationCount > 1 are refused as well. */
- (void)setVertexAmplificationCount:(NSUInteger)count
                       viewMappings:(const MTLVertexAmplificationViewMapping *)vm {
    if (_failed || _ended) return;
    if (count <= 1 && (!vm || count == 0 ||
                       (vm[0].viewportArrayIndexOffset == 0 && vm[0].renderTargetArrayIndexOffset == 0)))
        return;
    char m[200];
    if (count > 1)
        snprintf(m, sizeof(m), "setVertexAmplificationCount:%lu: vertex amplification is not supported",
                 (unsigned long)count);
    else
        snprintf(m, sizeof(m),
                 "setVertexAmplificationCount:1 with view mapping offsets (viewport %u, render target %u) is "
                 "not supported",
                 vm[0].viewportArrayIndexOffset, vm[0].renderTargetArrayIndexOffset);
    [self rvFail:m];
}
/* ---- draws ---- */
/* apprange: what a recorded draw reads of the pass's mirrored buffers, as WindowServer's AIR draws
 * (rv_mirror_note_draw). Buffers also bound as a texture or attachment were noted whole already. */
static void rv_app_note_draw(MalumV3DAppRenderEncoder *e, const struct mfrp_draw *dr, MalumV3DBuffer *ib) {
    MalumV3DBuffer *bufs[2 * MFCS_MAX_BUFFERS + 1];
    NSUInteger n = 0;
    for (unsigned s = 0; s < 2; ++s) {
        const struct mfrp_stage_bindings *sb = s ? &e->_st.fs : &e->_st.vs;
        for (unsigned i = 0; i < MFCS_MAX_BUFFERS; ++i) {
            MalumV3DBuffer *b = e->_bufObj[s][i];
            if (!b || !b->_mirHandle || rv_buffer_bound(b) || !sb->buffers[i].handle) continue;
            NSUInteger k = 0;
            while (k < n && bufs[k] != b)
                ++k;
            if (k == n) bufs[n++] = b;
        }
    }
    if (ib && ib->_mirHandle && !rv_buffer_bound(ib)) {
        NSUInteger k = 0;
        while (k < n && bufs[k] != ib)
            ++k;
        if (k == n) bufs[n++] = ib;
    }
    if (!n) return;
    rv_mirror_note_draw(&e->_mir, 0, &e->_st, dr, bufs, n, e->_bufObj[0], e->_bufObj[1], MFCS_MAX_BUFFERS,
                        NULL, NULL, ib);
}
/* The bytes a pipeline's configuration argument has for this draw (mfrp_pipeline_config), when the CPU
 * can see them; otherwise the shader reads the buffer itself, with everything it can do compiled in. */
static void rv_app_draw_config(MalumV3DAppRenderEncoder *e) {
    uint32_t size = 0;
    const int slot = mfrp_pipeline_config(e->_st.pipeline, &size);
    e->_st.config = NULL;
    e->_st.config_size = 0;
    if (slot < 0) return;
    const struct mfcs_buffer *mb = &e->_st.fs.buffers[slot];
    MalumV3DBuffer *b = e->_bufObj[1][slot];
    if (mb->bytes && mb->bytes_len >= size)
        e->_st.config = mb->bytes;
    else if (b && b->_contents && (uint64_t)mb->offset - rv_heap_base(b) + size <= b->_length)
        e->_st.config = (const uint8_t *)b->_contents + (mb->offset - rv_heap_base(b));
    if (e->_st.config) e->_st.config_size = size;
    static int used, missing;
    if (e->_st.config && !__atomic_exchange_n(&used, 1, __ATOMIC_RELAXED))
        malum_public_log("V3D: draws with a configuration buffer have it compiled in");
    if (!e->_st.config && !__atomic_exchange_n(&missing, 1, __ATOMIC_RELAXED))
        malum_public_log("V3D: a draw's configuration buffer is not readable: its whole shader is compiled");
}
/* The buffers a pipeline reaches through argument buffers (MTLArgumentEncoder), bound for one draw at the
 * numbers its functions read them at. V3D binds buffers by number and size; the GPU never follows the
 * address in the argument buffer. It is read here, on the CPU, and must be inside a buffer this encoder
 * was given, by useResource: or a binding, as Metal asks of the application. What was bound at those
 * numbers is kept in 'was'. */
struct rv_indirect {
    struct mfcs_buffer mb;
    MalumV3DBuffer *obj;
    uint8_t stage, slot;
};
struct rv_indirect_texture {
    struct mfcs_texture mt;
    uint8_t stage, slot;
};
- (BOOL)rvIndirectEntry:(unsigned)ident ofBuffer:(unsigned)buffer stage:(unsigned)s value:(uint64_t *)value {
    const struct mfcs_buffer *ab = &rv_stage(self, (int)s)->buffers[buffer];
    MalumV3DBuffer *abo = _bufObj[s][buffer];
    const uint8_t *field =
        abo         ? malum_argument_slot(abo->_contents, abo->_length, ab->offset - rv_heap_base(abo), ident)
        : ab->bytes ? malum_argument_slot((void *)(uintptr_t)ab->bytes, ab->bytes_len, 0, ident)
                    : NULL;
    if (field) memcpy(value, field, sizeof(*value));
    return field != NULL;
}
/* The same for textures: the argument buffer holds a texture's gpuResourceID. */
- (unsigned)rvBindIndirectTextures:(struct rv_indirect_texture *)was max:(unsigned)max {
    unsigned n = 0, slot, buffer, ident;
    for (unsigned s = 0; s < 2; ++s) {
        for (unsigned i = 0; mfrp_pipeline_indirect_texture(_st.pipeline, s, i, &slot, &buffer, &ident);
             ++i) {
            uint64_t value = 0;
            char m[160];
            if (n == max || ![self rvIndirectEntry:ident ofBuffer:buffer stage:s value:&value]) {
                snprintf(m, sizeof(m), "argument buffer %u: entry %u is not readable", buffer, ident);
                [self rvFail:m];
                return n;
            }
            MalumV3DTexture *to = nil;
            for (NSUInteger k = _nkeep; value && k && !to; --k) {
                MalumV3DTexture *t = malum_is_cls(_keep[k - 1], "MalumV3DTexture") ? _keep[k - 1] : nil;
                if (t && [t gpuResourceID] == value) to = t;
            }
            if (value && !to) {
                snprintf(m, sizeof(m), "argument buffer %u: entry %u is no texture the encoder uses", buffer,
                         ident);
                [self rvFail:m];
                return n;
            }
            was[n++] = (struct rv_indirect_texture){rv_stage(self, (int)s)->textures[slot], (uint8_t)s,
                                                    (uint8_t)slot};
            [self rvSetTexture:to index:slot stage:(int)s];
            if (_failed) return n;
        }
    }
    return n;
}
- (unsigned)rvBindIndirect:(struct rv_indirect *)was max:(unsigned)max {
    unsigned n = 0, slot, buffer, ident;
    for (unsigned s = 0; s < 2; ++s) {
        for (unsigned i = 0; mfrp_pipeline_indirect(_st.pipeline, s, i, &slot, &buffer, &ident); ++i) {
            uint64_t value = 0;
            char m[160];
            if (n == max || ![self rvIndirectEntry:ident ofBuffer:buffer stage:s value:&value]) {
                snprintf(m, sizeof(m), "argument buffer %u: entry %u is not readable", buffer, ident);
                [self rvFail:m];
                return n;
            }
            MalumV3DBuffer *to = nil;
            for (NSUInteger k = _nkeep; value && k && !to; --k) {
                MalumV3DBuffer *b = malum_is_cls(_keep[k - 1], "MalumV3DBuffer") ? _keep[k - 1] : nil;
                const uint64_t base = b ? RV_ARGUMENT_BASE(b) : 0;
                if (b && value >= base && value - base < b->_length) to = b;
            }
            if (value && !to) {
                snprintf(m, sizeof(m), "argument buffer %u: entry %u is in no buffer the encoder uses",
                         buffer, ident);
                [self rvFail:m];
                return n;
            }
            struct mfcs_buffer *mb = &rv_stage(self, (int)s)->buffers[slot];
            was[n++] = (struct rv_indirect){*mb, _bufObj[s][slot], (uint8_t)s, (uint8_t)slot};
            [self rvSetBuffer:to offset:to ? value - RV_ARGUMENT_BASE(to) : 0 index:slot stage:(int)s];
            if (_failed) return n;
        }
    }
    return n;
}
- (void)rvDraw:(struct mfrp_draw *)dr {
    [self rvDraw:dr index:nil];
}
- (void)rvDraw:(struct mfrp_draw *)dr index:(MalumV3DBuffer *)ib {
    if (_failed || _ended) return;
    if (!_pass) {
        [self rvFail:"draw in a render pass that could not be set up"];
        return;
    }
    if (!_st.pipeline) {
        [self rvFail:"draw without an application render pipeline"];
        return;
    }
    if (_visMode != 0 && rv_off_word("occlusion")) {
        [self rvFail:"visibility result (occlusion query) counting is off"];
        return;
    }
    char err[360];
    /* A/B: "selfcopy" copies a texture that is also this pass's target for the TMU, as before */
    _st.copy_self_reads = (uint8_t)rv_off_word("selfcopy");
    rv_app_draw_config(self);
    struct rv_indirect was[2 * MFCS_MAX_BUFFERS];
    const unsigned nwas = [self rvBindIndirect:was max:2 * MFCS_MAX_BUFFERS];
    struct rv_indirect_texture twas[2 * MFCS_MAX_TEXTURES];
    const unsigned ntwas = _failed ? 0 : [self rvBindIndirectTextures:twas max:2 * MFCS_MAX_TEXTURES];
    _st.indirect_bound = !_failed;
    const uint64_t t0 = rv_uptime_ns();
    const int drawn = !_failed && mfrp_draw(_pass, &_st, dr, err, sizeof(err));
    if (drawn && _mir.ranged) rv_app_note_draw(self, dr, ib);
    for (unsigned i = nwas; i; --i) {
        const struct rv_indirect *w = &was[i - 1];
        rv_stage(self, w->stage)->buffers[w->slot] = w->mb;
        _bufObj[w->stage][w->slot] = w->obj;
    }
    for (unsigned i = ntwas; i; --i)
        rv_stage(self, twas[i - 1].stage)->textures[twas[i - 1].slot] = twas[i - 1].mt;
    if (_failed) return;
    const uint64_t ms = (rv_uptime_ns() - t0) / 1000000u;
    if (ms >= 250) {
        char m[96];
        snprintf(m, sizeof(m), "V3D: a draw took %llu ms (shader compile)", (unsigned long long)ms);
        malum_public_log(m);
    }
    if (!drawn) {
        [self rvFail:err];
        return;
    }
    if (mfrp_pipeline_writes_memory(_st.pipeline)) _passWrites = YES;
    ++_draws;
}
- (void)drawPrimitives:(NSUInteger)pt
           vertexStart:(NSUInteger)vs
           vertexCount:(NSUInteger)vc
         instanceCount:(NSUInteger)ic
          baseInstance:(NSUInteger)bi {
    struct mfrp_draw dr;
    memset(&dr, 0, sizeof(dr));
    dr.primitive = (uint8_t)pt;
    dr.vertex_start = (uint32_t)vs;
    dr.vertex_count = (uint32_t)vc;
    dr.instance_count = (uint32_t)ic;
    dr.base_instance = (uint32_t)bi;
    [self rvDraw:&dr];
}
- (void)drawPrimitives:(NSUInteger)pt
           vertexStart:(NSUInteger)vs
           vertexCount:(NSUInteger)vc
         instanceCount:(NSUInteger)ic {
    [self drawPrimitives:pt vertexStart:vs vertexCount:vc instanceCount:ic baseInstance:0];
}
- (void)drawPrimitives:(NSUInteger)pt vertexStart:(NSUInteger)vs vertexCount:(NSUInteger)vc {
    [self drawPrimitives:pt vertexStart:vs vertexCount:vc instanceCount:1 baseInstance:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                   indexCount:(NSUInteger)ic
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo
                instanceCount:(NSUInteger)inst
                   baseVertex:(NSInteger)bv
                 baseInstance:(NSUInteger)bi {
    struct mfrp_draw dr;
    memset(&dr, 0, sizeof(dr));
    dr.primitive = (uint8_t)pt;
    dr.vertex_count = (uint32_t)ic;
    dr.instance_count = (uint32_t)inst;
    dr.base_instance = (uint32_t)bi;
    dr.base_vertex = (int32_t)bv;
    dr.indexed = 1;
    dr.index_type = (uint8_t)it;
    MalumV3DBuffer *ibuf = nil;
    if (ib && malum_is_cls(ib, "MalumV3DBuffer")) {
        MalumV3DBuffer *b = (MalumV3DBuffer *)ib;
        [self rvKeep:ib];
        uint32_t bh = 0, bva = 0;
        if (rv_buf_gpu(b, &bh, &bva)) {
            if (_mir.ranged)
                (void)rv_mirror_slot(&_mir, b); /* the indices it reads: rv_app_note_draw */
            else
                rv_mirror_note(&_mir, b);
            ibuf = b;
        }
        dr.index.handle = bh;
        if (MALUM_GPU_BINDS_BY_HANDLE && b->_iosurface) dr.index.alias = IOSurfaceGetID(b->_iosurface);
        dr.index.owned_bo = rv_owned_buffer(b);
        dr.index.va = bva;
        dr.index.offset = rv_bind_offset(b, ibo);
        dr.index.size = ibo < b->_length ? (uint32_t)(b->_length - ibo) : 0;
    }
    [self rvDraw:&dr index:ibuf];
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                   indexCount:(NSUInteger)ic
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo
                instanceCount:(NSUInteger)inst {
    [self drawIndexedPrimitives:pt
                     indexCount:ic
                      indexType:it
                    indexBuffer:ib
              indexBufferOffset:ibo
                  instanceCount:inst
                     baseVertex:0
                   baseInstance:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                   indexCount:(NSUInteger)ic
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo {
    [self drawIndexedPrimitives:pt
                     indexCount:ic
                      indexType:it
                    indexBuffer:ib
              indexBufferOffset:ibo
                  instanceCount:1
                     baseVertex:0
                   baseInstance:0];
}
/* Indirect draws: the arguments are read from the buffer when the draw is built, which is when it
 * runs here - after all earlier work of this command buffer and of the command buffers before it
 * (deferred execution included), the GPU work they depend on. The draw itself runs on V3D as a
 * direct one. V3D's indirect packets cannot carry Metal's baseVertex / baseInstance (base vertex
 * reaches the shaders as a uniform here), so the arguments are read the way Mesa's v3dv reads
 * indirect compute dispatch arguments: by the CPU at execution time. */
static const void *rv_indirect_args(MalumV3DAppRenderEncoder *e, id b, NSUInteger o, NSUInteger len) {
    if (!b || !malum_is_cls(b, "MalumV3DBuffer")) {
        [e rvFail:"indirect draw: the indirect buffer is not a V3D buffer"];
        return NULL;
    }
    MalumV3DBuffer *buf = (MalumV3DBuffer *)b;
    if ((o & 3u) || o + len > buf->_length || !rv_buf_cpu(buf)) {
        char m[160];
        snprintf(m, sizeof(m), "indirect draw: arguments at offset %lu of a %lu-byte buffer",
                 (unsigned long)o, (unsigned long)buf->_length);
        [e rvFail:m];
        return NULL;
    }
    return (const uint8_t *)buf->_contents + o;
}
- (void)drawPrimitives:(NSUInteger)pt indirectBuffer:(id)b indirectBufferOffset:(NSUInteger)o {
    /* MTLDrawPrimitivesIndirectArguments: vertexCount, instanceCount, vertexStart, baseInstance */
    const uint32_t *a = (const uint32_t *)rv_indirect_args(self, b, o, 16);
    if (!a) return;
    [self drawPrimitives:pt vertexStart:a[2] vertexCount:a[0] instanceCount:a[1] baseInstance:a[3]];
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo
               indirectBuffer:(id)b
         indirectBufferOffset:(NSUInteger)o {
    /* MTLDrawIndexedPrimitivesIndirectArguments: indexCount, instanceCount, indexStart, baseVertex
     * (int32), baseInstance */
    const uint32_t *a = (const uint32_t *)rv_indirect_args(self, b, o, 20);
    if (!a) return;
    const NSUInteger isz = it == 1 ? 4u : 2u;
    [self drawIndexedPrimitives:pt
                     indexCount:a[0]
                      indexType:it
                    indexBuffer:ib
              indexBufferOffset:ibo + (NSUInteger)a[2] * isz
                  instanceCount:a[1]
                     baseVertex:(NSInteger)(int32_t)a[3]
                   baseInstance:a[4]];
}
/* Store actions set after the pass began (MTLStoreActionUnknown in the descriptor, or any): colour
 * - the samples of a 4x attachment are stored for Store / StoreAndMultisampleResolve, the resolve
 * texture written for MultisampleResolve / StoreAndMultisampleResolve; single-sampled attachments
 * are stored whatever the action (a valid don't care). */
- (void)setColorStoreAction:(NSUInteger)sa atIndex:(NSUInteger)i {
    if (_failed || _ended) return;
    if (i >= MFRP_MAX_RTS || !_pd.color[i].pixel_format) {
        if (sa == 2 || sa == 3)
            [self
                rvFail:"setColorStoreAction:atIndex: resolve for a colour attachment the pass does not have"];
        return;
    }
    struct mfrp_attachment *a = &_pd.color[i];
    if (_pd.samples != 4) {
        if (sa == 2 || sa == 3)
            [self rvFail:"setColorStoreAction:atIndex: multisample resolve of a single-sampled attachment"];
        return;
    }
    a->store = (sa == 1 || sa == 3 || sa == 4) ? 1 : 0;
    a->resolve = (sa == 2 || sa == 3) ? 1 : 0;
    char err[200];
    if (_pass && !mfrp_pass_set_color_store(_pass, (unsigned)i, a->store, a->resolve, err, sizeof(err))) {
        char m[260];
        snprintf(m, sizeof(m), "setColorStoreAction:atIndex: %s", err);
        [self rvFail:m];
    }
}
- (void)setColorStoreActionOptions:(NSUInteger)o atIndex:(NSUInteger)i {
    (void)o;
    (void)i; /* custom sample positions: none */
}
- (void)rvZsStoreAction:(NSUInteger)sa stencil:(BOOL)stencil {
    if (_failed || _ended) return;
    if (sa == 2 || sa == 3) {
        [self rvFail:"depth/stencil multisample resolve is unsupported"];
        return;
    }
    struct mfrp_attachment *a = stencil ? &_pd.stencil : &_pd.depth;
    if (!a->pixel_format || sa == 4) return;
    if (!mfrp_pass_set_zs_store(_pass, stencil, sa == 1)) {
        [self rvFail:"depth/stencil store requires backing storage"];
        return;
    }
    a->store = sa == 1;
}
- (void)setDepthStoreAction:(NSUInteger)sa {
    [self rvZsStoreAction:sa stencil:NO];
}
- (void)setStencilStoreAction:(NSUInteger)sa {
    [self rvZsStoreAction:sa stencil:YES];
}
- (void)setDepthStoreActionOptions:(NSUInteger)o {
    (void)o;
}
- (void)setStencilStoreActionOptions:(NSUInteger)o {
    (void)o;
}
- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if ([self rvRunPass]) [self rvStoreVisibility];
    if (_tileCE) {
        [_tileCE release];
        _tileCE = nil;
    }
}
RV_TILE_SETTERS
/* The tile function runs on the attachments in memory: the pass so far is run (its draws land),
 * then the kernel (rv_tile_dispatch), then the pass continues on what is there (load actions
 * Load). The tile kernel only binds colour attachments. */
- (void)dispatchThreadsPerTile:(MTLSize)tpt {
    if (_failed || _ended) return;
    if (!_tilePso) {
        [self rvFail:"dispatchThreadsPerTile: without a tile render pipeline state"];
        return;
    }
    if (_pd.depth.pixel_format || _pd.stencil.pixel_format) {
        [self rvFail:"dispatchThreadsPerTile: depth/stencil attachments are unsupported"];
        return;
    }
    if (_pd.samples == 4) {
        [self rvFail:"dispatchThreadsPerTile: in a 4x pass (tile functions see one sample per pixel here)"];
        return;
    }
    if (_pd.layers > 1) {
        [self rvFail:"dispatchThreadsPerTile: in a layered pass (the tile function runs on one slice of each "
                     "attachment here)"];
        return;
    }
    if (![self rvRunPass]) return;
    char why[400];
    for (unsigned i = 0; i < MFRP_MAX_RTS; ++i)
        rv_tex_damage_all(_colorTexs[i]);
    if (!rv_tile_dispatch([self rvTileCE], _tilePso, _colorTexs, _colorLvl, _colorImg, MFRP_MAX_RTS, _rtW,
                          _rtH, _tileW ? _tileW : 32u, _tileH ? _tileH : 32u, tpt, why, sizeof(why))) {
        if (why[0])
            [self rvFail:why];
        else
            _failed = YES; /* the command buffer has the reason */
        return;
    }
    struct mfrp_pass_desc pd = _pd;
    for (unsigned i = 0; i < MFRP_MAX_RTS; ++i)
        if (pd.color[i].pixel_format) pd.color[i].load = 1; /* MTLLoadActionLoad */
    char err[360];
    _pass = mfrp_pass_begin(&pd, err, sizeof(err));
    if (MALUM_GPU_HAS_PASS_SPLIT && _pass)
        mfrp_pass_set_prepare_split(_pass, rv_mirror_prepare_render, &_mir);
    if (_pass && _visMode && _nvis) (void)mfrp_pass_count(_pass, _visEntry);
    if (!_pass) {
        char m[420];
        snprintf(m, sizeof(m), "render pass after the tile dispatch: %s", err);
        [self rvFail:m];
    }
}
/* run the pass recorded so far (NO: it failed, with the reason recorded) */
- (BOOL)rvRunPass {
    struct mfrp_pass *p = _pass;
    _pass = NULL;
    if (!p) return !_failed;
    if (_failed) {
        mfrp_pass_abort(p);
        return NO;
    }
    char err[360];
    uint64_t us = 0;
    const int async = rv_async_passes();
    mfrp_set_async(async);
    /* Non-queued v1 MALUM_SUBMIT_TFU shadow copies (rp_ordered() == false) overtake the
     * v2 FIFO queue; drain any pending async blit TFU2 before rp_copy_shadows(). */
    if (!async) rv_cb_wait_tfu(_cb);
    const BOOL passWrites = _passWrites;
    _passWrites = NO;
    /* attachments in MTLBuffers: written by every pass, whatever its pipelines (RenderBox's
     * icon layers) - their buffers are written back even after a read-only pass */
    const void *attBufs[RV_ATT_SLOTS];
    const unsigned nAttBufs = rv_stored_attachment_buffers(_colorTexs, _resolveTexs, _zsTexs, &_pd, attBufs);
    const int wb = malum_pass_writeback(passWrites, rv_off("rpwb"), nAttBufs);
    /* Ranged (apprange) only without a writeback after the pass: that compares whole mirrors with
     * host memory, so they must hold all of it. */
    const BOOL ranged = _mir.ranged && wb == MALUM_WB_NONE;
    if (ranged)
        rv_mirror_upload_ranged(&_mir, 1, MALUM_GPU_ORDERED_MIRRORS || async);
    else
        rv_mirror_prepare_render(&_mir);
    _mir.uploaded = 0;
    const double t0 = rv_host_seconds();
    // Mirrors written by the pass require CPU writeback now. A private target
    // can keep the tile lists, constants and texture copies alive until its
    // last use. With asyncpass so can a pass that only reads its mirrors (no
    // writeback, see below), and an application's IOSurface target, whose seed
    // moves when the pass is done (rv_render_barrier: before -commit returns,
    // any CPU access, blit, event or barrier).
    MalumV3DTexture *root = rv_tex_root(_colorTexs[0]);
    MalumV3DTexture *resRoot = _resolveTexs[0] ? rv_tex_root(_resolveTexs[0]) : nil;
    MalumV3DTexture *zsRoot0 = _zsTexs[0] ? rv_tex_root(_zsTexs[0]) : nil;
    MalumV3DTexture *zsRoot1 = _zsTexs[1] ? rv_tex_root(_zsTexs[1]) : nil;
    const BOOL mirOK = !_mir.n || (async && wb == MALUM_WB_NONE);
    const BOOL surfOK = root && (!root->_iosurface || (async && !gIsWindowServer));
    const BOOL resOK =
        !resRoot || (!resRoot->_parentBuf && (!resRoot->_iosurface || (async && !gIsWindowServer)));
    const BOOL zsOK = (!zsRoot0 || !zsRoot0->_parentBuf) && (!zsRoot1 || !zsRoot1->_parentBuf);
    const BOOL colorStores = _pd.color[0].store || (_resolveTexs[0] && _pd.color[0].resolve);
    const uint32_t queuedBefore = _cb ? __atomic_load_n(&_cb->_renderTicket.queued, __ATOMIC_RELAXED) : 0;
    /* (NULL: a resumed pass came with the ticket, and is waited for as well then) */
    const BOOL later = mirOK && _cb && surfOK && !root->_parentBuf && resOK && zsOK && colorStores;
    mfrp_enqueue(p, later ? &_cb->_renderTicket : NULL);
    for (NSUInteger i = _mir.exactFrom; _mir.exact && i < _mir.n; ++i)
        mfrp_pass_note_range(p, _mir.b[i]->_mirHandle, _mir.rng[i].lo, _mir.rng[i].hi);
    uint64_t stored;
    uint64_t *samples = _nvis ? calloc(_nvis, sizeof(*samples)) : NULL;
    if (_nvis && !samples) {
        mfrp_pass_abort(p);
        [self rvFail:"out of memory for occlusion results"];
        return NO;
    }
    mfrp_pass_counts(p, samples, _nvis);
    const int ok = rv_end_color_pass(p, root, &stored, &us, err, sizeof(err));
    for (uint32_t i = 0; ok && i < _nvis; ++i)
        _vis[i].samples += samples[i];
    free(samples);
    const double t1 = rv_host_seconds();
    /* the pass is still on the GPU (rp_submit_render queued it) */
    const BOOL queued = _cb && __atomic_load_n(&_cb->_renderTicket.queued, __ATOMIC_RELAXED) != queuedBefore;
    /* Keep _colorTexs, _zsTexs, and _resolveTexs retained on _cb while the async pass is in flight. */
    if (_cb && (queued || __atomic_load_n(&_cb->_renderTicket.kept, __ATOMIC_ACQUIRE)))
        rv_cb_keep_used(_cb, _keep, _nkeep);
    if (ok) {
        /* A read-only pass stored nothing, and host memory may already hold newer CPU writes
         * (SimMetalHost: the simulated app's next frame), which a memcmp writeback would revert. */
        if (wb == MALUM_WB_ALL) {
            rv_mirror_writeback(&_mir);
        } else if (wb == MALUM_WB_ATTACHMENTS) {
            /* only the attachments' buffers: the pass's other mirrors were read, and host memory
             * may hold newer CPU writes to them */
            for (unsigned i = 0; i < nAttBufs; ++i)
                rv_buf_writeback((__bridge MalumV3DBuffer *)attBufs[i]);
        } else if (_mir.n && rv_on_word("rpwbdiag")) {
            /* a diagnostic only, because it costs a memcmp of every mirror the pass uploaded */
            static int sLogs = 0;
            if (sLogs < 48) {
                NSUInteger stale = 0;
                for (NSUInteger i = 0; i < _mir.n; ++i)
                    stale += rv_buf_stale_chunks(
                        _mir.b[i],
                        ranged ? _mir.rng[i] : malum_range_clip(0, _mir.b[i]->_length, _mir.b[i]->_length));
                if (stale) {
                    ++sLogs;
                    char m[160];
                    snprintf(m, sizeof(m),
                             "rpwb: skipped writeback of a read-only pass: %lu chunk(s) in %lu buffer(s) "
                             "would have been reverted",
                             (unsigned long)stale, (unsigned long)_mir.n);
                    malum_public_log(m);
                }
            }
        }
        if (_pd.depth.store) rv_tex_mark_gpu_wrote(_zsTexs[0], gIsWindowServer ? 1 : 0);
        if (_pd.stencil.store && (!_pd.depth.store || _zsTexs[1] != _zsTexs[0]))
            rv_tex_mark_gpu_wrote(_zsTexs[1], gIsWindowServer ? 1 : 0);
        for (unsigned i = 0; i < MFRP_MAX_RTS; ++i) {
            if (_colorTexs[i]) {
                MalumV3DTexture *r = rv_tex_root(_colorTexs[i]);
                const int seedLater = queued && r->_iosurface && !gIsWindowServer;
                rv_tex_finish_gpu_draw_ex(_colorTexs[i], gIsWindowServer ? 1 : 0, i ? ++gMalumTexGen : stored,
                                          !seedLater);
                if (seedLater) rv_cb_seed_later(_cb, r);
                rv_tex_damage_all(_colorTexs[i]);
                if (MALUM_GRAPHICS_DIAGNOSTICS && _draws)
                    rv_dump_attachment(_colorTexs[i], _colorLvl[i], _colorImg[i], i);
            }
            if (_resolveTexs[i] && _pd.color[i].resolve) {
                MalumV3DTexture *rr = rv_tex_root(_resolveTexs[i]);
                if (queued && rr->_iosurface && !gIsWindowServer) {
                    rv_tex_finish_gpu_draw_ex(_resolveTexs[i], 0, ++gMalumTexGen, 0);
                    rv_cb_seed_later(_cb, rr);
                } else {
                    rv_tex_mark_gpu_wrote(_resolveTexs[i], gIsWindowServer ? 1 : 0);
                }
            }
        }
    }
    if (!ok) {
        char m[400];
        snprintf(m, sizeof(m), "render pass (%u draws): %s", _draws, err);
        [self rvFail:m];
        return NO;
    }
    static int firstRender;
    if (!gIsWindowServer && _draws && us && !__atomic_exchange_n(&firstRender, 1, __ATOMIC_RELAXED))
        malum_public_log("V3D app render pass completed");
    if (_cb->_gpuStart == 0.0) _cb->_gpuStart = t0;
    _cb->_gpuEnd = t1;
    _cb->_gpuDurationSec += us ? (double)us * 1e-6 : t1 - t0;
    return YES;
}
@end
