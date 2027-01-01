/* WindowServer's render encoder: draws of the built-in compositor, on the V3D or the CPU.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
#include "mfws_glue.inc" /* V3D back end: rv_gpu_try(), mfws_flush() (MALUM_WS_GPU=0: off) */
static void rv_ws_air_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* the tile functions' bindings (-setTile*:) live on an internal compute encoder of the
 * command buffer; -dispatchThreadsPerTile: runs the tile render pipeline's kernel there. */
static MalumV3DComputeCommandEncoder *rv_tile_ce(MalumV3DComputeCommandEncoder **slot,
                                                 MalumV3DCommandBuffer *cb) {
    if (!*slot) {
        *slot = [[MalumV3DComputeCommandEncoder alloc] init];
        (*slot)->_cb = cb;
    }
    return *slot;
}
/* -dispatchThreadsPerTile: once the pass's draws so far are in the attachments' memory: one
 * threadgroup of 'tpt' threads per tw x th tile of the w x h render area, the attachments of the
 * tile memory's render targets at MFCS_TILE_RT_SLOT (rts[i] = colour attachment i, of mipmap level
 * lvls[i]). YES if it ran; NO with why (empty: the command buffer's error says why). */
static BOOL rv_tile_dispatch(MalumV3DComputeCommandEncoder *ce, MalumV3DRenderPipelineState *pso,
                             MalumV3DTexture *const *rts, const NSUInteger *lvls, const NSUInteger *imgs,
                             unsigned nrts, uint32_t w, uint32_t h, uint32_t tw, uint32_t th, MTLSize tpt,
                             char *why, size_t whyLen) {
    why[0] = 0;
    MalumV3DComputePipelineState *cs = (MalumV3DComputePipelineState *)pso->_rvTileCs;
    struct mfcs_pipeline *mp = cs ? (struct mfcs_pipeline *)cs->_mfcs : NULL;
    if (!mp) {
        snprintf(why, whyLen, "dispatchThreadsPerTile: the pipeline state is not a tile render pipeline");
        return NO;
    }
    const char *fn = cs->_fnName ? [cs->_fnName UTF8String] : "?";
    const uint32_t mask = mfcs_pipeline_tile_rt_mask(mp);
    const NSUInteger maxT = mfcs_pipeline_max_threads(mp);
    if (!w || !h) {
        snprintf(why, whyLen, "dispatchThreadsPerTile %s: the pass has no render area", fn);
        return NO;
    }
    if (!tpt.width || !tpt.height || tpt.depth != 1 || tpt.width > tw || tpt.height > th ||
        tpt.width * tpt.height > maxT) {
        snprintf(why, whyLen,
                 "dispatchThreadsPerTile %s: %lux%lux%lu threads for a %ux%u tile (at most %lu threads)", fn,
                 (unsigned long)tpt.width, (unsigned long)tpt.height, (unsigned long)tpt.depth, tw, th,
                 (unsigned long)maxT);
        return NO;
    }
    if ((tpt.width & 1u) || (tpt.height & 1u) || tpt.width > 32u || tpt.height > 32u) {
        /* the kernel runs its threads in the order Apple's GPUs do (air2nir tile_thread), which
         * they define for even sizes up to 32 */
        snprintf(why, whyLen,
                 "dispatchThreadsPerTile %s: %lux%lu threads per tile (V3D runs tile functions with an even "
                 "number of threads up to 32 in each direction, in Apple's 2x2-quad order)",
                 fn, (unsigned long)tpt.width, (unsigned long)tpt.height);
        return NO;
    }
    if (pso->_rvTileTgMatch && (tpt.width != tw || tpt.height != th)) {
        snprintf(
            why, whyLen,
            "dispatchThreadsPerTile %s: threadgroupSizeMatchesTileSize, but %lux%lu threads for a %ux%u tile",
            fn, (unsigned long)tpt.width, (unsigned long)tpt.height, tw, th);
        return NO;
    }
    for (unsigned i = 0; i < MFRP_MAX_RTS; ++i) {
        if (!(mask >> i & 1u)) continue;
        MalumV3DTexture *t = i < nrts ? rts[i] : nil;
        if (!t) {
            snprintf(why, whyLen,
                     "dispatchThreadsPerTile %s: render target %u of its tile memory is not a colour "
                     "attachment of "
                     "the pass%s",
                     fn, i, nrts == 1 ? " (this render encoder keeps colour attachment 0 only)" : "");
            return NO;
        }
        if (lvls && lvls[i]) {
            snprintf(why, whyLen,
                     "dispatchThreadsPerTile %s: colour attachment %u is mipmap level %lu (tile memory of "
                     "level 0 only)",
                     fn, i, (unsigned long)lvls[i]);
            return NO;
        }
        if (imgs && imgs[i]) {
            snprintf(
                why, whyLen,
                "dispatchThreadsPerTile %s: colour attachment %u is slice / depth plane %lu (tile memory of "
                "the first image only)",
                fn, i, (unsigned long)imgs[i]);
            return NO;
        }
        if (t->_pixelFormat != pso->_rvTilePf[i]) {
            snprintf(
                why, whyLen,
                "dispatchThreadsPerTile %s: colour attachment %u has pixel format %lu, the tile pipeline %lu",
                fn, i, (unsigned long)t->_pixelFormat, (unsigned long)pso->_rvTilePf[i]);
            return NO;
        }
    }
    MalumV3DTexture *saved[MFRP_MAX_RTS] = {nil};
    for (unsigned i = 0; i < MFRP_MAX_RTS; ++i) {
        if (!(mask >> i & 1u)) continue;
        saved[i] = ce->_boundTexs[MFCS_TILE_RT_SLOT(i)];
        if (saved[i]) [saved[i] retain];
        [ce setTexture:rts[i] atIndex:MFCS_TILE_RT_SLOT(i)];
    }
    [ce setComputePipelineState:cs];
    [ce setImageblockWidth:tw height:th];
    MalumV3DCommandBuffer *cb = ce->_cb;
    const int hadErr = cb && cb->_rvErr[0];
    const MTLSize groups = {(w + tw - 1u) / tw, (h + th - 1u) / th, 1};
    [ce dispatchThreadgroups:groups threadsPerThreadgroup:tpt];
    for (unsigned i = 0; i < MFRP_MAX_RTS; ++i) {
        if (!(mask >> i & 1u)) continue;
        [ce setTexture:saved[i] atIndex:MFCS_TILE_RT_SLOT(i)];
        if (saved[i]) [saved[i] release];
    }
    return !(cb && cb->_rvErr[0] && !hadErr);
}
#define RV_TILE_SETTERS                                                                                      \
    -(MalumV3DComputeCommandEncoder *)rvTileCE {                                                             \
        return rv_tile_ce(&_tileCE, _cb);                                                                    \
    }                                                                                                        \
    -(void)setTileBytes : (const void *)b length : (NSUInteger)n atIndex : (NSUInteger)i {                   \
        [[self rvTileCE] setBytes:b length:n atIndex:i];                                                     \
    }                                                                                                        \
    -(void)setTileBuffer : (id)b offset : (NSUInteger)o atIndex : (NSUInteger)i {                            \
        [[self rvTileCE] setBuffer:b offset:o atIndex:i];                                                    \
    }                                                                                                        \
    -(void)setTileBufferOffset : (NSUInteger)o atIndex : (NSUInteger)i {                                     \
        [[self rvTileCE] setBufferOffset:o atIndex:i];                                                       \
    }                                                                                                        \
    -(void)setTileBuffers : (const id *)b offsets : (const NSUInteger *)o withRange : (NSRange)r {           \
        [[self rvTileCE] setBuffers:b offsets:o withRange:r];                                                \
    }                                                                                                        \
    -(void)setTileTexture : (id)t atIndex : (NSUInteger)i {                                                  \
        [[self rvTileCE] setTexture:t atIndex:i];                                                            \
    }                                                                                                        \
    -(void)setTileTextures : (const id *)t withRange : (NSRange)r {                                          \
        [[self rvTileCE] setTextures:t withRange:r];                                                         \
    }                                                                                                        \
    -(void)setTileSamplerState : (id)s atIndex : (NSUInteger)i {                                             \
        [[self rvTileCE] setSamplerState:s atIndex:i];                                                       \
    }                                                                                                        \
    -(void)setTileSamplerStates : (const id *)s withRange : (NSRange)r {                                     \
        [[self rvTileCE] setSamplerStates:s withRange:r];                                                    \
    }                                                                                                        \
    -(void)setTileSamplerState : (id)s lodMinClamp : (float)lo lodMaxClamp : (float)hi atIndex               \
        : (NSUInteger)i {                                                                                    \
        [[self rvTileCE] setSamplerState:s lodMinClamp:lo lodMaxClamp:hi atIndex:i];                         \
    }                                                                                                        \
    -(void)setTileSamplerStates : (const id *)s lodMinClamps : (const float *)lo lodMaxClamps                \
        : (const float *)hi withRange : (NSRange)r {                                                         \
        for (NSUInteger k = 0; k < r.length; ++k)                                                            \
            [[self rvTileCE]                                                                                 \
                setSamplerState:(s ? s[k] : nil)                                                             \
                    lodMinClamp:(lo ? lo[k] : 0.0f)lodMaxClamp:(hi ? hi[k] : 3.4e38f)atIndex:r.location +    \
                                k];                                                                          \
    }                                                                                                        \
    -(void)setThreadgroupMemoryLength : (NSUInteger)len offset : (NSUInteger)off atIndex : (NSUInteger)i {   \
        (void)off;                                                                                           \
        [[self rvTileCE] setThreadgroupMemoryLength:len atIndex:i];                                          \
    }                                                                                                        \
    -(NSUInteger)tileWidth {                                                                                 \
        return _tileW ? _tileW : 32u;                                                                        \
    }                                                                                                        \
    -(NSUInteger)tileHeight {                                                                                \
        return _tileH ? _tileH : 32u;                                                                        \
    }
static BOOL rv_ws_air_draw(MalumV3DRenderCommandEncoder *e, MalumV3DRenderPipelineState *pso, NSUInteger pt,
                           NSUInteger vstart, NSUInteger cnt, BOOL indexed, id ibObj, NSUInteger ibo,
                           NSUInteger it, NSInteger bv, BOOL dynamicShader);
static int rv_ws_air_allows(MalumV3DRenderCommandEncoder *e, MalumV3DRenderPipelineState *pso,
                            BOOL dynamicShader);
static void rv_ws_air_pass_end(MalumV3DRenderCommandEncoder *e);
static int rv_glass_dump(MalumV3DRenderCommandEncoder *e, MalumV3DRenderPipelineState *pso, int slot);
static void rv_glass_trace(MalumV3DRenderCommandEncoder *e, MalumV3DRenderPipelineState *pso,
                           const char *route, NSUInteger vstart, NSUInteger cnt, BOOL indexed, id ibObj,
                           NSUInteger ibo, NSUInteger it, NSInteger bv);
@implementation MalumV3DRenderCommandEncoder
static inline const uint8_t *rv_enc_vbuf(MalumV3DRenderCommandEncoder *e, NSUInteger idx, NSUInteger *len) {
    *len = 0;
    if (idx < 8 && e->_vertexData[idx].length) {
        *len = e->_vertexData[idx].length;
        return malum_inline_bytes(&e->_vertexData[idx]);
    }
    if (idx < 16 && e->_vbufs[idx] && e->_vbufs[idx]->_contents && e->_voffs[idx] < e->_vbufs[idx]->_length) {
        *len = e->_vbufs[idx]->_length - e->_voffs[idx];
        return (const uint8_t *)e->_vbufs[idx]->_contents + e->_voffs[idx];
    }
    return NULL;
}

/* Execute one WindowServer draw exactly on the CPU. Returns NO only when the pipeline is not
 * understood at all (then the legacy heuristic compositor handles it). */
- (BOOL)_rvDraw:(NSUInteger)pt
          start:(NSUInteger)vstart
          count:(NSUInteger)cnt
        indexed:(BOOL)indexed
       indexBuf:(id)ibObj
    indexOffset:(NSUInteger)ibo
      indexType:(NSUInteger)it
     baseVertex:(NSInteger)bv {
    MalumV3DRenderPipelineState *pso = _pso;
    if (_ycc) {
        rv_ycc_before_draw(self, pso);
        _yccWrote = YES;
    }
    if (gRvForceLegacy < 0) gRvForceLegacy = getenv("MALUM_WS_LEGACY_COMPOSITE") ? 1 : 0;
    /* Generic pipelines share a descriptor. Resolve their image functions per draw,
     * before choosing a renderer. The specialized path already rejects unknown inputs. */
    const uint8_t *fc = NULL;
    NSUInteger fcl = 0;
    if (pso && pso->_rvFs == RV_FS_GENERIC) {
        if (_fragmentData[0].length) {
            fc = malum_inline_bytes(&_fragmentData[0]);
            fcl = _fragmentData[0].length;
        } else if (_fbufs[0] && _fbufs[0]->_contents && _foffs[0] < _fbufs[0]->_length) {
            fc = (const uint8_t *)_fbufs[0]->_contents + _foffs[0];
            fcl = _fbufs[0]->_length - _foffs[0];
        }
    }
    const BOOL dynamicShader = fragment_requires_air(fc, fcl);
    const BOOL air = pso && pso->_rvAirState > 0 && gRvForceLegacy != 1 && pt <= 4u &&
                     rv_ws_air_allows(self, pso, dynamicShader);
    const BOOL legacy = !pso || (pso->_rvVs == RV_VS_UNKNOWN && !air) || gRvForceLegacy == 1;
    if (!air) {
        rv_ws_air_pass_end(self);
        /* Hand-drawn and CPU paths have no AIR resource list. Queued (rv_ws_hand_queue), the hand
         * path waits per surface in rv_gpu_surface, the CPU paths in rv_tex_sync_for_cpu or the
         * mfws pre-flush hook, so only the legacy compositor still waits here. */
        if (legacy)
            mfrp_desktop_barrier();
        else if (!rv_ws_hand_queue())
            mfrp_draw_barrier();
    }
    if (legacy) {
        ++gRvStatLegacy;
        if (pso && !pso->_rvLogged) malum_rv_log_pso(pso);
        rv_tex_damage_all(_colorTex);
        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
        return NO;
    }
    malum_rv_log_pso(pso);
    if (!_colorTex || !_colorTex->_contents || !cnt) return YES;
    if (traceShapes && pt <= 2u) {
        NSUInteger length;
        rv_enc_vbuf(self, 1, &length);
        RV_LOG("shape begin t=%llu dst=%llu size=%lux%lu ff=%.32s pt=%lu start=%lu count=%lu inline=%lu "
               "available=%lu",
               (unsigned long long)mach_absolute_time(), (unsigned long long)rv_tex_root(_colorTex)->_resId,
               _colorTex->_width, _colorTex->_height, pso->_fragName ? [pso->_fragName UTF8String] : "-", pt,
               vstart, cnt, _vertexData[1].length, length);
    }
    if (air) {
        /* the pipeline's own shaders from its AIR: see rv_ws_air_draw */
        if (_wsHwPassActive && gDev.hwCtx.pass.active) {
            uint64_t fUs = 0;
            if (malum_end_pass(&gDev.hwCtx, &fUs) && _cb) _cb->_gpuDurationSec += (double)fUs / 1e6;
            _wsHwPassActive = NO;
        }
        const int dumped = rv_glass_dump(self, pso, -1);
        if (rv_ws_air_draw(self, pso, pt, vstart, cnt, indexed, ibObj, ibo, it, bv, dynamicShader)) {
            ++gRvStatDraws;
            if (dumped >= 0) (void)rv_glass_dump(self, pso, dumped);
            if (rv_glass_trace_on())
                rv_glass_trace(self, pso, "air", vstart, cnt, indexed, ibObj, ibo, it, bv);
            return YES;
        }
        /* declined (logged) or still compiling: the hand path draws it, after the pass's draws */
        rv_ws_air_pass_end(self);
        if (pso->_rvVs == RV_VS_UNKNOWN)
            mfrp_desktop_barrier();
        else if (!rv_ws_hand_queue())
            mfrp_draw_barrier();
        if (pso->_rvVs == RV_VS_UNKNOWN) {
            ++gRvStatLegacy;
            rv_tex_damage_all(_colorTex);
            if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
            return NO;
        }
    }
    if (rv_glass_trace_on())
        rv_glass_trace(self, pso, air ? "hand-after-air" : "hand", vstart, cnt, indexed, ibObj, ibo, it, bv);
    if (pso->_rvVs == RV_VS_SKIP || pso->_rvFs == RV_FS_SKIP || (pso->_rvWriteMask & 15u) == 0u || pt > 4u) {
        ++gRvStatSkips;
        rv_note_skip(pso, pso->_fragName ? [pso->_fragName UTF8String] : "-", _colorTex->_width,
                     _colorTex->_height);
        return YES;
    }
    NSUInteger dbpp = malum_bpp(_colorTex->_pixelFormat);
    if (dbpp != 1 && dbpp != 2 && dbpp != 4 && dbpp != 8) {
        ++gRvStatSkips;
        return YES;
    }
    if (cnt > 65536u) cnt = 65536u;
    uint64_t t0Ticks = mach_absolute_time();

    /* Keep ordering with any open hardware pass of the legacy path. */
    if (_wsHwPassActive && gDev.hwCtx.pass.active) {
        uint64_t fUs = 0;
        if (malum_end_pass(&gDev.hwCtx, &fUs) && _cb) _cb->_gpuDurationSec += (double)fUs / 1e6;
        _wsHwPassActive = NO;
    }

    /* ---- index source ---- */
    const uint8_t *ip = NULL;
    NSUInteger ipLen = 0;
    if (indexed) {
        if (!malum_is_cls(ibObj, "MalumV3DBuffer")) {
            ++gRvStatSkips;
            return YES;
        }
        MalumV3DBuffer *ib = (MalumV3DBuffer *)ibObj;
        if (!ib->_contents || ibo >= ib->_length) {
            ++gRvStatSkips;
            return YES;
        }
        ip = (const uint8_t *)ib->_contents + ibo;
        ipLen = ib->_length - ibo;
        NSUInteger isz = (it == 1u) ? 4u : 2u;
        if (cnt * isz > ipLen) cnt = ipLen / isz;
    }

    /* ---- vertex attribute sources ---- */
    int vs = pso->_rvVs;
    int aPos = -1, aTc0 = -1, aTc1 = -1, aCol = -1;
    if (vs == RV_VS_QC_SPC) {
        aPos = 0;
        aTc0 = 1;
        aTc1 = 2;
        aCol = 3;
    } else if (vs == RV_VS_SL_TEX) {
        aPos = 0;
        aTc0 = 1;
    } else if (vs == RV_VS_SL_COLOR) {
        aCol = 0;
        aPos = 1;
    } else if (vs == RV_VS_VD_GENERIC) {
        aPos = 0;
        for (int i = 1; i < 8; ++i) {
            NSUInteger f = pso->_rvAttrFmt[i];
            if (!f) continue;
            if (aTc0 < 0 && (f == 29u || f == 25u))
                aTc0 = i;
            else if (aCol < 0 && (f == 31u || f == 27u || f == 9u || f == 42u))
                aCol = i;
        }
    }
    NSUInteger genLen = 0;
    const uint8_t *genBuf = NULL;
    MalumGeometry geometry = {0};
    int genTm0 = 0, genTm1 = 0;
    if (vs == RV_VS_QC_GEN) {
        NSUInteger cfgLen = 0;
        const uint8_t *cfg = rv_enc_vbuf(self, 0, &cfgLen);
        if (rv_trace_on() && cfg && cfgLen >= 16)
            RV_LOG("  vcfg n=%lu %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x "
                   "%02x",
                   (unsigned long)cnt, cfg[0], cfg[1], cfg[2], cfg[3], cfg[4], cfg[5], cfg[6], cfg[7], cfg[8],
                   cfg[9], cfg[10], cfg[11], cfg[12], cfg[13], cfg[14], cfg[15]);
        /* VertexShaderConfig: byte0/byte1 = texture unit 0/1 uses a texture matrix (vertex buffer 3),
         * like the VfxU10/VfxU11 specialised vertex shaders. */
        if (cfg && cfgLen >= 2 && (cfg[0] > 1u || cfg[1] > 1u)) {
            ++gRvStatSkips;
            return YES;
        }
        genTm0 = (cfg && cfgLen >= 1) ? cfg[0] : 0;
        genTm1 = (cfg && cfgLen >= 2) ? cfg[1] : 0;
        genBuf = rv_enc_vbuf(self, 1, &genLen);
        geometry = malum_geometry(cfg, cfgLen, pso->_packedVertexColor);
        if (traceShapes && pt <= 2u)
            RV_LOG("shape layout kind=%u stride=%u packed=%d", geometry.kind, geometry.stride,
                   geometry.packed);
        if (!genBuf || !geometry.stride || genLen < geometry.stride) {
            ++gRvStatSkips;
            return YES;
        }
    } else {
        if (aPos < 0 || !pso->_rvAttrFmt[aPos]) {
            ++gRvStatSkips;
            return YES;
        }
    }

    /* ---- transforms: MVP, viewport, texture matrix ---- */
    float M[16];
    int mvpSlot = (vs == RV_VS_QC_SPC || vs == RV_VS_QC_GEN) ? 2 : 1;
    if (vs == RV_VS_VD_GENERIC) {
        int used1 = 0;
        for (int i = 0; i < 8; ++i)
            if (pso->_rvAttrFmt[i] && pso->_rvAttrBuf[i] == 1u) used1 = 1;
        mvpSlot = used1 ? 2 : 1;
    }
    {
        NSUInteger ml = 0;
        const uint8_t *mp = rv_enc_vbuf(self, (NSUInteger)mvpSlot, &ml);
        int ok = 0;
        if (mp && ml >= 64) {
            memcpy(M, mp, 64);
            ok = 1;
            int nz = 0;
            for (int i = 0; i < 16; ++i) {
                if (!rv_isfinite(M[i])) ok = 0;
                if (M[i] != 0.0f) ++nz;
            }
            if (nz < 2) ok = 0;
        }
        if (!ok) {
            static int sNoMvpLogs = 0;
            if (sNoMvpLogs < 16) {
                ++sNoMvpLogs;
                RV_LOG("skip: no usable MVP at vertex buffer %d (vf=%.40s ff=%.40s)", mvpSlot,
                       pso->_vertName ? [pso->_vertName UTF8String] : "-",
                       pso->_fragName ? [pso->_fragName UTF8String] : "-");
            }
            ++gRvStatSkips;
            return YES;
        }
    }
    float tm[8] = {1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f};
    if (vs == RV_VS_QC_GEN && (genTm0 || genTm1)) {
        NSUInteger tl = 0;
        const uint8_t *tp = rv_enc_vbuf(self, 3, &tl);
        float t8[8];
        int need = (genTm0 && genTm1) ? 32 : 16;
        if (tp && tl >= (NSUInteger)need) {
            memcpy(t8, tp, (size_t)need);
            int ok = 1;
            for (int i = 0; i < need / 4; ++i)
                if (!rv_isfinite(t8[i])) ok = 0;
            if (ok) {
                if (genTm0) {
                    for (int i = 0; i < 4; ++i)
                        tm[i] = t8[i];
                }
                if (genTm1) {
                    for (int i = 0; i < 4; ++i)
                        tm[4 + i] = t8[genTm0 ? 4 + i : i];
                }
            }
        }
    } else if (pso->_rvTexMatrix) {
        NSUInteger tl = 0;
        const uint8_t *tp = rv_enc_vbuf(self, 3, &tl);
        if (tp && tl >= 16) {
            float t8[8];
            memcpy(t8, tp, tl >= 32 ? 32 : 16);
            int ok = 1;
            for (int i = 0; i < (tl >= 32 ? 8 : 4); ++i)
                if (!rv_isfinite(t8[i])) ok = 0;
            if (ok) {
                for (int i = 0; i < (tl >= 32 ? 8 : 4); ++i)
                    tm[i] = t8[i];
            }
        }
    }
    double vpX = 0.0, vpY = 0.0, vpW = (double)_colorTex->_width, vpH = (double)_colorTex->_height;
    if (_hasVp && _vp.width > 0.5 && _vp.height > 0.5) {
        vpX = _vp.originX;
        vpY = _vp.originY;
        vpW = _vp.width;
        vpH = _vp.height;
    }

    /* ---- fetch + transform vertices (in draw order) ---- */
    RvVert stackVerts[96];
    RvVert *verts = stackVerts;
    if (cnt > 96u) {
        verts = (RvVert *)malloc(cnt * sizeof(RvVert));
        if (!verts) {
            ++gRvStatSkips;
            return YES;
        }
    }
    uint8_t stackOk[96];
    uint8_t *vok = stackOk;
    if (cnt > 96u) {
        vok = (uint8_t *)malloc(cnt);
        if (!vok) {
            free(verts);
            ++gRvStatSkips;
            return YES;
        }
    }
    float tcMax = 0.0f;
    for (NSUInteger k = 0; k < cnt; ++k) {
        int64_t vid;
        if (indexed)
            vid =
                (int64_t)((it == 1u) ? ((const uint32_t *)ip)[k] : (uint32_t)((const uint16_t *)ip)[k]) + bv;
        else
            vid = (int64_t)(vstart + k);
        vok[k] = 0;
        if (vid < 0) continue;
        float pos[4], tc0[4], tc1[4], col[4];
        tc0[0] = tc0[1] = tc1[0] = tc1[1] = 0.0f;
        col[0] = col[1] = col[2] = col[3] = 1.0f;
        if (vs == RV_VS_QC_GEN) {
            if (!malum_vertex(geometry, genBuf, genLen, (size_t)vid, pos, tc0, tc1, col)) continue;
        } else {
            int okPos = 0;
            int attrs[4] = {aPos, aTc0, aTc1, aCol};
            float *outs[4] = {pos, tc0, tc1, col};
            for (int q = 0; q < 4; ++q) {
                int ai = attrs[q];
                if (ai < 0 || !pso->_rvAttrFmt[ai]) continue;
                NSUInteger b = pso->_rvAttrBuf[ai];
                NSUInteger bl = 0;
                const uint8_t *bp = rv_enc_vbuf(self, b, &bl);
                if (!bp) continue;
                uint32_t stride = (b < 8) ? pso->_rvStride[b] : 0u;
                uint8_t step = (b < 8) ? pso->_rvStep[b] : 1u;
                int64_t elem = (step == 1u) ? vid : 0;
                const uint8_t *ap = bp + (size_t)elem * stride + pso->_rvAttrOff[ai];
                if (ap < bp) continue;
                int got = rv_fetch_attr(ap, bp + bl, pso->_rvAttrFmt[ai], outs[q]);
                if (q == 0) okPos = got;
            }
            if (!okPos) continue;
        }
        float cx = M[0] * pos[0] + M[4] * pos[1] + M[8] * pos[2] + M[12] * pos[3];
        float cy = M[1] * pos[0] + M[5] * pos[1] + M[9] * pos[2] + M[13] * pos[3];
        float cw = M[3] * pos[0] + M[7] * pos[1] + M[11] * pos[2] + M[15] * pos[3];
        if (!(cw > 1e-6f) || !rv_isfinite(cx) || !rv_isfinite(cy)) continue;
        RvVert *v = &verts[k];
        v->x = (float)(vpX + ((double)(cx / cw) + 1.0) * 0.5 * vpW);
        v->y = (float)(vpY + (1.0 - (double)(cy / cw)) * 0.5 * vpH);
        v->u0 = tc0[0] * tm[0] + tm[2];
        v->v0 = tc0[1] * tm[1] + tm[3];
        v->u1 = tc1[0] * tm[4] + tm[6];
        v->v1 = tc1[1] * tm[5] + tm[7];
        v->r = col[0];
        v->g = col[1];
        v->b = col[2];
        v->a = col[3];
        if (pso->_rvGlassTint == 1) {
            v->r = v->g = v->b = v->a = 0.22f;
        }
        if (!rv_isfinite(v->u0) || !rv_isfinite(v->v0)) {
            v->u0 = 0.0f;
            v->v0 = 0.0f;
        }
        if (!rv_isfinite(v->u1) || !rv_isfinite(v->v1)) {
            v->u1 = 0.0f;
            v->v1 = 0.0f;
        }
        float au = v->u0 < 0 ? -v->u0 : v->u0, av = v->v0 < 0 ? -v->v0 : v->v0;
        if (au > tcMax) tcMax = au;
        if (av > tcMax) tcMax = av;
        vok[k] = 1;
    }

    /* ---- point / line primitives -> exact triangle coverage ----
     * QuartzCore's CPU shape filler (CA::OGL::Shape::Lines::flush, used by render_shape for CAShapeLayer
     * fills such as the checkbox checkmark) emits interior spans as lines and edge samples as points.
     * Metal rasterises a 1-pixel line with
     * the diamond-exit rule (start pixel in, end pixel out) and a point as a size x size square around the
     * vertex; both are reproduced as quads under the triangle top-left rule. */
    NSUInteger ptIn = pt;
    if (pt <= 2u) {
        NSUInteger nPrim = (pt == 0u) ? cnt : (pt == 1u) ? cnt / 2u : (cnt >= 2u ? cnt - 1u : 0u);
        RvVert *tv = nPrim ? (RvVert *)malloc(nPrim * 6u * sizeof(RvVert)) : NULL;
        uint8_t *tok = nPrim ? (uint8_t *)malloc(nPrim * 6u) : NULL;
        NSUInteger o = 0;
        if (tv && tok) {
            for (NSUInteger p = 0; p < nPrim; ++p) {
                RvVert q[4];
                if (pt == 0u) {
                    if (!vok[p]) continue;
                    for (int i = 0; i < 4; ++i)
                        q[i] = verts[p];
                    float cx = verts[p].x, cy = verts[p].y;
                    float radius = 0.5f;
                    if (geometry.kind == MALUM_POINT_VERTEX) {
                        const size_t index =
                            indexed ? (size_t)(bv + (int64_t)(it == 1u ? ((const uint32_t *)ip)[p]
                                                                       : ((const uint16_t *)ip)[p]))
                                    : vstart + p;
                        radius *= malum_point_size(geometry, genBuf, genLen, index);
                        if (!rv_isfinite(radius) || radius <= 0) continue;
                    }
                    q[0].x = cx - radius;
                    q[0].y = cy - radius;
                    q[1].x = cx + radius;
                    q[1].y = cy - radius;
                    q[2].x = cx + radius;
                    q[2].y = cy + radius;
                    q[3].x = cx - radius;
                    q[3].y = cy + radius;
                } else {
                    NSUInteger ia = (pt == 1u) ? 2u * p : p, ib = ia + 1u;
                    if (!vok[ia] || !vok[ib]) continue;
                    const RvVert *a = &verts[ia], *b = &verts[ib];
                    float dx = b->x - a->x, dy = b->y - a->y;
                    float adx = dx < 0.0f ? -dx : dx, ady = dy < 0.0f ? -dy : dy;
                    if (adx == 0.0f && ady == 0.0f) continue;
                    q[0] = *a;
                    q[1] = *b;
                    q[2] = *b;
                    q[3] = *a;
                    /* diamond exit: the start pixel is in, the end pixel is out. Shifting the quad by 1/1024
                     * against the line direction keeps both ends off pixel centres (no tie-breaking rule needed,
                     * so the CPU raster and the V3D rasteriser agree). */
                    if (adx >= ady) {
                        float e = dx < 0.0f ? 1.0f / 1024.0f : -1.0f / 1024.0f;
                        q[0].x += e;
                        q[1].x += e;
                        q[2].x += e;
                        q[3].x += e;
                        q[0].y -= 0.5f;
                        q[1].y -= 0.5f;
                        q[2].y += 0.5f;
                        q[3].y += 0.5f;
                    } else {
                        float e = dy < 0.0f ? 1.0f / 1024.0f : -1.0f / 1024.0f;
                        q[0].y += e;
                        q[1].y += e;
                        q[2].y += e;
                        q[3].y += e;
                        q[0].x -= 0.5f;
                        q[1].x -= 0.5f;
                        q[2].x += 0.5f;
                        q[3].x += 0.5f;
                    }
                }
                tv[o + 0] = q[0];
                tv[o + 1] = q[1];
                tv[o + 2] = q[2];
                tv[o + 3] = q[0];
                tv[o + 4] = q[2];
                tv[o + 5] = q[3];
                o += 6u;
            }
        }
        if (verts != stackVerts) free(verts);
        if (vok != stackOk) free(vok);
        if (traceShapes)
            RV_LOG("shape expansion dst=%llu primitives=%lu emitted=%lu",
                   (unsigned long long)rv_tex_root(_colorTex)->_resId, nPrim, o / 6u);
        if (!o) {
            free(tv);
            free(tok);
            ++gRvStatDraws;
            gRvStatTicks += mach_absolute_time() - t0Ticks;
            return YES;
        }
        for (NSUInteger k = 0; k < o; ++k)
            tok[k] = 1;
        verts = tv;
        vok = tok;
        cnt = o;
        pt = 3u;
    }

    int sRvDbgAll = rv_trace_on();
    if (sRvDbgAll) {
        MalumV3DTexture *lt = _textures.fragment[(vs == RV_VS_QC_SPC || vs == RV_VS_QC_GEN) ? 3 : 0];
        RV_LOG("D ff=%.24s pt=%lu b=%d(%u,%u|%u,%u)wm%u fc[tf%u bf%u df%u if%u/%u ci%u/%u pm%u] n=%lu "
               "dst=%lux%lu tex=%lux%lu M=(%g,%g,%g,%g) v0=(%.1f,%.1f|%.3f,%.3f|a%.2f ok%d) "
               "v2=(%.1f,%.1f|%.3f,%.3f)",
               pso->_fragName ? [pso->_fragName UTF8String] : "-", (unsigned long)ptIn, pso->_rvBlend,
               pso->_rvSrcRGB, pso->_rvDstRGB, pso->_rvSrcA, pso->_rvDstA, pso->_rvWriteMask, pso->_fc[28],
               pso->_fc[29], pso->_fc[31], pso->_fc[47], pso->_fc[48], pso->_fc[57], pso->_fc[58],
               pso->_fc[41], (unsigned long)cnt, (unsigned long)_colorTex->_width,
               (unsigned long)_colorTex->_height, lt ? (unsigned long)lt->_width : 0ul,
               lt ? (unsigned long)lt->_height : 0ul, M[0], M[5], M[12], M[13], verts[0].x, verts[0].y,
               verts[0].u0, verts[0].v0, verts[0].a, vok[0], cnt > 2 ? verts[2].x : 0.0f,
               cnt > 2 ? verts[2].y : 0.0f, cnt > 2 ? verts[2].u0 : 0.0f, cnt > 2 ? verts[2].v0 : 0.0f);
    }
    if (pso->_rvLogged == 1) {
        /* First draw that reached this path. AIR may have handled earlier draws. */
        pso->_rvLogged = 2;
        if (pso->_rvGlassTint)
            RV_LOG("  glass geometry mode=%d target=%lux%lu", pso->_rvGlassTint,
                   (unsigned long)_colorTex->_width, (unsigned long)_colorTex->_height);
        MalumV3DTexture *lt = _textures.fragment[(vs == RV_VS_QC_SPC || vs == RV_VS_QC_GEN) ? 3 : 0];
        if (vs == RV_VS_QC_GEN) {
            NSUInteger cl = 0;
            const uint8_t *cf = rv_enc_vbuf(self, 0, &cl);
            RV_LOG("  gen cfg=%02x %02x vbuf1 off=%lu M=[%g %g %g %g | w %g %g %g %g]",
                   cf && cl > 0 ? cf[0] : 0, cf && cl > 1 ? cf[1] : 0, (unsigned long)_voffs[1], M[0], M[5],
                   M[12], M[13], M[3], M[7], M[11], M[15]);
        }
        RV_LOG("  draw pt=%lu n=%lu idx=%d tex=%lux%lu pf=%lu nz=%lu samp=%d/%d tm=[%g %g %g %g|%g %g %g %g]",
               (unsigned long)pt, (unsigned long)cnt, (int)indexed, lt ? (unsigned long)lt->_width : 0ul,
               lt ? (unsigned long)lt->_height : 0ul, lt ? (unsigned long)lt->_pixelFormat : 0ul,
               lt ? (unsigned long)malum_sample_nz(lt) : 0ul, _fragSamp[0] ? _fragSamp[0]->_rvNormalized : -1,
               _fragSamp[0] ? _fragSamp[0]->_rvLinear : -1, tm[0], tm[1], tm[2], tm[3], tm[4], tm[5], tm[6],
               tm[7]);
        for (NSUInteger k = 0; k < cnt && k < 6; ++k) {
            const RvVert *v = &verts[k];
            RV_LOG("   v%lu ok=%d xy=(%.1f,%.1f) t0=(%.4f,%.4f) t1=(%.4f,%.4f) c=(%.3f,%.3f,%.3f,%.3f)",
                   (unsigned long)k, vok[k], v->x, v->y, v->u0, v->v0, v->u1, v->v1, v->r, v->g, v->b, v->a);
        }
    }

    /* ---- raster state ---- */
    RvRaster R;
    memset(&R, 0, sizeof(R));
    R.dst = (uint8_t *)_colorTex->_contents;
    R.dstPitch = _colorTex->_pitch;
    R.dstLen = _colorTex->_bytesLen;
    R.dstW = (int)_colorTex->_width;
    R.dstH = (int)_colorTex->_height;
    R.dstPf = _colorTex->_pixelFormat;
    R.unbounded = pso->_rvUnbounded && R.dstPf == 115u;
    R.dstAlpha = (uint8_t *)_colorTex->_alphaContents;
    R.dstAlphaPitch = _colorTex->_alphaPitch;
    R.dstAlphaLen = _colorTex->_alphaLen;
    {
        NSUInteger rows = R.dstPitch ? (R.dstLen / R.dstPitch) : 0;
        if ((NSUInteger)R.dstH > rows) R.dstH = (int)rows;
        NSUInteger cols = R.dstPitch / dbpp;
        if ((NSUInteger)R.dstW > cols) R.dstW = (int)cols;
    }
    double cx0 = vpX, cy0 = vpY, cx1 = vpX + vpW, cy1 = vpY + vpH;
    if (cx0 < 0.0) cx0 = 0.0;
    if (cy0 < 0.0) cy0 = 0.0;
    R.clipX0 = (int)cx0;
    R.clipY0 = (int)cy0;
    R.clipX1 = (cx1 > (double)R.dstW) ? R.dstW : (int)(cx1 + 0.5);
    R.clipY1 = (cy1 > (double)R.dstH) ? R.dstH : (int)(cy1 + 0.5);
    if (_hasScissor) {
        int sx0 = (int)_scissor.x, sy0 = (int)_scissor.y;
        int sx1 = (int)(_scissor.x + _scissor.width), sy1 = (int)(_scissor.y + _scissor.height);
        if (sx0 > R.clipX0) R.clipX0 = sx0;
        if (sy0 > R.clipY0) R.clipY0 = sy0;
        if (sx1 < R.clipX1) R.clipX1 = sx1;
        if (sy1 < R.clipY1) R.clipY1 = sy1;
    }
    if (sRvDbgAll && _hasScissor) RV_LOG("  clip=[%d,%d..%d,%d)", R.clipX0, R.clipY0, R.clipX1, R.clipY1);
    R.blendOn = pso->_rvBlend;
    R.sRGB = pso->_rvSrcRGB;
    R.dRGB = pso->_rvDstRGB;
    R.opRGB = pso->_rvOpRGB;
    R.sA = pso->_rvSrcA;
    R.dA = pso->_rvDstA;
    R.opA = pso->_rvOpA;
    if (pso->_rvGlassTint) {
        R.blendOn = 1;
        R.sRGB = 1;
        R.dRGB = 5;
        R.opRGB = 0;
        R.sA = 1;
        R.dA = 5;
        R.opA = 0;
    }
    R.wmask = pso->_rvWriteMask;
    R.plusD = (uint8_t)(pso->_rvPlusD ? 1 : 0);
    int matrixAvailable = 0;
    {
        /* Only unpack Uniform fields needed by this pipeline (saves ~44 half->float unpacks per draw on plain Timg/Tcim). */
        int isGen = (pso->_rvFs == RV_FS_GENERIC);
        int needStArg = isGen || (pso->_rvFs == RV_FS_QC &&
                                  (RV_IN_HAS_ARG(pso->_rvQcIn0) || RV_IN_HAS_ARG(pso->_rvQcIn1)));
        int needVcm = isGen || (pso->_rvQcOp == RV_OP_VCM || pso->_rvQcOp == RV_OP_BVC);
        int needBvcm = isGen || (pso->_rvBlendFn == RV_BF_VCM);
        int needTf = isGen || (pso->_rvTexFn != RV_TF_NONE);
        int needSdfK = isGen || (pso->_rvBlendFn == RV_BF_SDFU);
        int needGlassSdf = (pso->_rvGlassTint == 2);
        const uint8_t *fu = NULL;
        NSUInteger fl = 0;
        if (needStArg || needVcm || needBvcm || needTf || needSdfK || needGlassSdf) {
            if (_fragmentData[1].length) {
                fu = malum_inline_bytes(&_fragmentData[1]);
                fl = _fragmentData[1].length;
            } else if (_fbufs[1] && _fbufs[1]->_contents && _foffs[1] < _fbufs[1]->_length) {
                fu = (const uint8_t *)_fbufs[1]->_contents + _foffs[1];
                fl = _fbufs[1]->_length - _foffs[1];
            }
        }
        /* image_arg float4[6]: stage s owns image_arg[3*s .. 3*s+2] (UberShader IR: stage 1 reads [3]) */
        if (needStArg && fu) {
            for (int st = 0; st < 2; ++st) {
                float pa[12];
                for (int c = 0; c < 12; ++c)
                    pa[c] = 0.0f;
                if (fl > (NSUInteger)(st * 48)) {
                    NSUInteger avail = fl - (NSUInteger)(st * 48);
                    memcpy(pa, fu + st * 48, avail >= 48 ? 48 : (avail & ~(NSUInteger)3));
                }
                for (int c = 0; c < 12; ++c)
                    R.stArg[st][c] = rv_isfinite(pa[c]) ? pa[c] : 0.0f;
            }
        }
        R.glassOk = 0;
        if (needGlassSdf && fu && fl >= 48) {
            /* glass_background_sdf uniforms: [0],[1] = half extents, [10] = corner radius */
            const float *g = (const float *)fu;
            float hx = g[0], hy = g[1], rr = g[10];
            if (rv_isfinite(hx) && rv_isfinite(hy) && rv_isfinite(rr) && hx > 0.5f && hy > 0.5f &&
                hx < 16384.0f && hy < 16384.0f) {
                float mn = hx < hy ? hx : hy;
                if (!(rr >= 0.0f)) rr = 0.0f;
                if (rr > mn) rr = mn;
                R.glassHx = hx;
                R.glassHy = hy;
                R.glassR = rr;
                R.glassOk = 1;
            }
            if (sRvDbgAll)
                RV_LOG("  glass u=[%g %g %g %g | %g %g %g %g | %g %g %g %g] ok=%d", g[0], g[1], g[2], g[3],
                       g[4], g[5], g[6], g[7], g[8], g[9], g[10], g[11], R.glassOk);
        }
        /* Uniform layout: the "_lph" pipelines (all of WindowServer's) use the 272-byte half Uniform:
         * image_arg float4[6] @0, blend_arg half4[6] @96, ..., union @208 (half4 colour matrix x5 @208,
         * params @248/@250). The all-float (lpf) Uniform is >= 384 bytes: blend_arg @96, union @272. */
        int uFloat = (_fragmentData[1].length && fl >= 384);
        R.texFn = pso->_rvTexFn;
        if (R.texFn == RV_TF_LUMC && rv_off_word("mpccurve")) R.texFn = RV_TF_MIX; /* as before, for A/B */
        R.blendFn = pso->_rvBlendFn;
        float t[22], bt[22];
        int tOk = 0, bOk = 0;
        if (needVcm) {
            for (int k = 0; k < 20; ++k)
                R.vcm[k] = (k < 16 && (k % 5) == 0) ? 1.0f : 0.0f;
            if (fu && !uFloat && fl >= 252) {
                for (int k = 0; k < 20; ++k) {
                    uint16_t h;
                    memcpy(&h, fu + 208 + 2 * k, 2);
                    t[k] = rv_half_to_float(h);
                }
                uint16_t h0, h1;
                memcpy(&h0, fu + 248, 2);
                memcpy(&h1, fu + 250, 2);
                t[20] = rv_half_to_float(h0);
                t[21] = rv_half_to_float(h1);
                tOk = 1;
            } else if (fu && uFloat) {
                memcpy(t, fu + 272, sizeof(t));
                tOk = 1;
            }
            for (int k = 0; k < 22 && tOk; ++k)
                if (!rv_isfinite(t[k]) || t[k] > 8.0f || t[k] < -8.0f) tOk = 0;
            R.vcmValid = tOk;
            if (tOk) {
                for (int k = 0; k < 20; ++k)
                    R.vcm[k] = t[k];
                R.vcmP0 = t[20];
                R.vcmP1 = t[21];
            }
        }
        if (needBvcm) {
            if (fu && !uFloat && fl >= 140) {
                for (int k = 0; k < 20; ++k) {
                    uint16_t h;
                    memcpy(&h, fu + 96 + 2 * k, 2);
                    bt[k] = rv_half_to_float(h);
                }
                uint16_t h0, h1;
                memcpy(&h0, fu + 136, 2);
                memcpy(&h1, fu + 138, 2);
                bt[20] = rv_half_to_float(h0);
                bt[21] = rv_half_to_float(h1);
                bOk = 1;
            } else if (fu && uFloat) {
                memcpy(bt, fu + 96, 80);
                memcpy(bt + 20, fu + 176, 8);
                bOk = 1;
            }
            for (int k = 0; k < 22 && bOk; ++k)
                if (!rv_isfinite(bt[k]) || bt[k] > 8.0f || bt[k] < -8.0f) bOk = 0;
            R.bvcmValid = bOk;
            if (bOk) {
                for (int k = 0; k < 20; ++k)
                    R.bvcm[k] = bt[k];
                R.bvcmP0 = bt[20];
                R.bvcmP1 = bt[21];
            }
        }
        if (needTf) {
            int aOk = 0;
            float ta[12];
            if (fu && !uFloat && fl >= 232) {
                aOk = 1;
                for (int k = 0; k < 12; ++k) {
                    uint16_t h;
                    memcpy(&h, fu + 208 + 2 * k, 2);
                    ta[k] = rv_half_to_float(h);
                }
            } else if (fu && uFloat && fl >= 320) {
                aOk = 1;
                memcpy(ta, fu + 272, sizeof(ta));
            }
            for (int k = 0; k < 12 && aOk; ++k)
                if (!rv_isfinite(ta[k]) || ta[k] > 64.0f || ta[k] < -64.0f) aOk = 0;
            if (aOk)
                for (int k = 0; k < 12; ++k)
                    R.tfArg[k] = ta[k];
            else if (pso->_rvTexFn == RV_TF_CM3 || pso->_rvTexFn == RV_TF_CM3NB) {
                for (int k = 0; k < 12; ++k)
                    R.tfArg[k] = 0.0f;
                R.tfArg[0] = R.tfArg[4] = R.tfArg[8] = 1.0f;
            } else {
                R.tfArg[0] = 0;
                R.tfArg[1] = 0;
                R.tfArg[2] = 1;
                R.tfArg[3] = 0;
            }
            R.tfArgOk = aOk;
            if (fu && !uFloat && fl >= 248) {
                matrixAvailable = 1;
                int count = fl >= 264 ? 28 : 20;
                for (int k = 0; k < count; ++k) {
                    uint16_t h;
                    memcpy(&h, fu + 208 + 2 * k, 2);
                    float value = rv_half_to_float(h);
                    if (k < 20 && !rv_isfinite(value)) matrixAvailable = 0;
                    R.hk[k] = rv_isfinite(value) ? value : 0;
                }
            }
        }
        if (needSdfK && fu && fl >= 98) {
            uint16_t h;
            memcpy(&h, fu + 96, 2);
            float f = uFloat ? 0.0f : rv_half_to_float(h);
            if (uFloat) memcpy(&f, fu + 96, 4);
            R.sdfK = (rv_isfinite(f) && f > 0.0f && f < 1e4f) ? f : 0.0f;
        }
        if (sRvDbgAll && (pso->_rvQcOp == RV_OP_VCM || R.texFn || R.blendFn))
            RV_LOG("  ufn tf=%d bf=%d op=%d ul=%lu%s tOk=%d bOk=%d", R.texFn, R.blendFn, pso->_rvQcOp,
                   (unsigned long)fl, _fragmentData[1].length ? "x" : "b", tOk, bOk);
    }
    int qcFs = (vs == RV_VS_QC_SPC || vs == RV_VS_QC_GEN);
    int t0Slot = qcFs ? 3 : 0, t1Slot = qcFs ? 4 : 1;
    int s0Slot = 0, s1Slot = 1;
    MalumV3DTexture *tex0 = _textures.fragment[t0Slot], *tex1 = _textures.fragment[t1Slot];
    if (tex0 == _colorTex) tex0 = NULL;
    if (tex1 == _colorTex) tex1 = NULL;
    if ((tex0 && (tex0->_rvSwizzle || tex0->_rvKind != RV_TEX_2D)) ||
        (tex1 && (tex1->_rvSwizzle || tex1->_rvKind != RV_TEX_2D))) {
        /* the hand-written approximations read the stored channels of 2D textures: a texture with a
         * channel swizzle or of another type is drawn only from the pipeline's AIR (rv_ws_air_draw,
         * which declined it) */
        static int sSwzLogs = 0;
        if (sSwzLogs < 8) {
            ++sSwzLogs;
            char m[200];
            const MalumV3DTexture *bt =
                (tex0 && (tex0->_rvSwizzle || tex0->_rvKind != RV_TEX_2D)) ? tex0 : tex1;
            snprintf(m, sizeof(m),
                     "WindowServer draw with a %s texture (swizzle %08x, type %lu) declined by the AIR path: "
                     "not drawn (the hand path reads 2D stored channels)",
                     bt->_rvSwizzle ? "swizzled" : "not 2D", bt->_rvSwizzle,
                     (unsigned long)rv_kind_mtl(bt->_rvKind));
            malum_public_log(m);
        }
        if (verts != stackVerts) free(verts);
        if (vok != stackOk) free(vok);
        ++gRvStatSkips;
        rv_note_skip(pso, "(swizzled-or-not-2D-texture)", _colorTex->_width, _colorTex->_height);
        return YES;
    }
    R.fs = pso->_rvFs;
    int ignoreColor = pso->_rvIgnoreColor;
    uint8_t cops[2]
                [6]; /* videocolor: the opcodes, from the function constants or the generic shader's config */
    for (int k = 0; k < 2; ++k) {
        const uint32_t lo = pso->_fc[59 + k], hi = pso->_fc[61 + k];
        for (int i = 0; i < 4; ++i)
            cops[k][i] = (uint8_t)(lo >> (8 * i));
        cops[k][4] = (uint8_t)hi;
        cops[k][5] = (uint8_t)(hi >> 8);
    }
    R.cclamp = (pso->_fc[37] & 1u) != 0;
    if (R.fs == RV_FS_GENERIC) {
        int gfs = -1;
        if (fc && fcl >= 40) {
            int tfn = fc[33], bfn = fc[34], nimg = fc[36];
            int blend = fragment_blend_code(bfn);
            int okBlend = bfn <= 11 || bfn == 0x3f || blend != RV_BF_NONE;
            for (int k = 0; k < 2; ++k)
                memcpy(cops[k], fc + 16 * k + 4, 6);
            if (fcl > 41) R.cclamp = fc[41] & 1u;
            if (fcl > 43 && R.dstPf == 115u) R.unbounded = fc[43] & 1u;
            R.plusD = blend == RV_BF_PLUSD;
            R.blendFn = R.plusD ? RV_BF_NONE : blend;
            int in0 = -1, in1 = -1;
            for (int k = 0; k < 2; ++k) {
                const int input = rv_input_for_function(fc[k * 16]);
                const int m = input == RV_IN_NONE ? -1 : input;
                if (k == 0)
                    in0 = m;
                else
                    in1 = m;
            }
            if (sRvDbgAll)
                RV_LOG("  gcfg tfn=%d bfn=%d n=%d i0=%d i1=%d pbl=%d", tfn, bfn, nimg, fc[0], fc[16],
                       pso->_rvBlend);
            if (bfn >= 1 && bfn <= 11 && !pso->_rvBlend) {
                /* uber shader Porter-Duff blend via framebuffer fetch -> fixed-function factors */
                static const uint8_t kPdS[12] = {0, 1, 0, 1, 8, 9, 8, 9, 0, 0, 9, 9};
                static const uint8_t kPdD[12] = {0, 0, 1, 5, 0, 0, 5, 1, 4, 5, 4, 5};
                if (bfn == 1) {
                    R.blendOn = 0;
                } else {
                    R.blendOn = 1;
                    R.sRGB = kPdS[bfn];
                    R.dRGB = kPdD[bfn];
                    R.opRGB = 0;
                    R.sA = kPdS[bfn];
                    R.dA = kPdD[bfn];
                    R.opA = 0;
                }
            }
            if (!okBlend)
                gfs = RV_FS_SKIP;
            else if (tfn == 0 || nimg == 0)
                gfs = (tfn == 13) ? RV_FS_QC : RV_FS_COLOR;
            else if ((tfn == 1 || tfn == 3) && nimg == 1 && in0 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = RV_OP_IMG;
                R.qcIn0 = in0;
                if (tfn == 1) ignoreColor = 1;
            } else if (tfn == 22 && nimg == 1 && in0 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = RV_OP_IMG;
                R.qcIn0 = in0;
                R.texFn = RV_TF_CM4;
                ignoreColor = 1;
            } else if ((tfn == 18 || tfn == 19) && nimg == 1 && in0 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = RV_OP_IMG;
                R.qcIn0 = in0;
                R.texFn = (tfn == 18) ? RV_TF_CM3NB : RV_TF_CM3;
                ignoreColor = 1;
            } else if ((tfn == 11 || tfn == 12) && nimg == 1 && in0 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = RV_OP_IMG;
                R.qcIn0 = in0;
                R.texFn = (tfn == 11) ? RV_TF_SPL : RV_TF_S1A;
            } else if ((tfn == 7 || tfn == 10) && nimg == 2 && in0 >= 0 && in1 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = (tfn == 7) ? RV_OP_LRP : RV_OP_ADD;
                R.qcIn0 = in0;
                R.qcIn1 = in1;
            } else if ((tfn == 57 || tfn == 20 || tfn == 104 || tfn == 56) &&
                       (nimg == 1 || (nimg == 2 && tfn == 56 && in1 >= 0)) && in0 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = RV_OP_IMG;
                R.qcIn0 = in0;
                R.qcIn1 = (nimg == 2) ? in1 : RV_IN_NONE;
                R.texFn = (tfn == 57)   ? RV_TF_LUMC
                          : (tfn == 20) ? RV_TF_CM3
                          : (tfn == 56) ? RV_TF_MIX
                                        : RV_TF_SDRN;
            } else if (tfn == 91 && nimg == 1 && in0 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = RV_OP_IMG;
                R.qcIn0 = in0;
                R.texFn = RV_TF_RIM;
            } else if (tfn == 103 && nimg == 1 && in0 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = RV_OP_IMG;
                R.qcIn0 = in0;
                R.texFn = RV_TF_GAIN;
            } else if (tfn == 68 && nimg == 1 && in0 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = RV_OP_IMG;
                R.qcIn0 = in0;
                R.texFn = RV_TF_DKF;
            } else if (tfn == 60 && nimg == 1 && in0 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = RV_OP_IMG;
                R.qcIn0 = in0;
                R.texFn = RV_TF_DFF;
            } else if (tfn == 53 && nimg == 1 && in0 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = RV_OP_VCM;
                R.qcIn0 = in0;
            } else if ((tfn == 14 || tfn == 15 || tfn == 52) && nimg == 2 && in0 >= 0 && in1 >= 0) {
                gfs = RV_FS_QC;
                R.qcIn0 = in0;
                R.qcIn1 = in1;
                R.qcOp = (tfn == 14) ? RV_OP_PNC : (tfn == 15) ? RV_OP_BDS : RV_OP_BVC;
            } else if ((tfn == 5 || tfn == 6) && nimg == 2 && in0 >= 0 && in1 >= 0) {
                gfs = RV_FS_QC;
                R.qcOp = (tfn == 5) ? RV_OP_MUA : RV_OP_M1A;
                R.qcIn0 = in0;
                R.qcIn1 = in1;
            } else
                gfs = RV_FS_SKIP;
            if (gfs == RV_FS_QC && tfn == 13 && nimg == 0) {
                R.qcOp = RV_OP_IMG;
                R.qcIn0 = RV_IN_WHT;
                R.texFn = RV_TF_CMA;
            }
            if (gfs == RV_FS_SKIP) {
                static int sCfgLogs = 0;
                if (sCfgLogs < 48) {
                    ++sCfgLogs;
                    RV_LOG("generic-cfg skip %lux%lu tfn=%d bfn=%d n=%d img0=%02x %02x %02x %02x img1=%02x "
                           "%02x %02x %02x b32..47=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x "
                           "%02x %02x %02x %02x %02x",
                           (unsigned long)_colorTex->_width, (unsigned long)_colorTex->_height, tfn, bfn,
                           nimg, fc[0], fc[1], fc[2], fc[3], fc[16], fc[17], fc[18], fc[19], fc[32], fc[33],
                           fc[34], fc[35], fc[36], fc[37], fc[38], fc[39], fcl > 40 ? fc[40] : 0,
                           fcl > 41 ? fc[41] : 0, fcl > 42 ? fc[42] : 0, fcl > 43 ? fc[43] : 0,
                           fcl > 44 ? fc[44] : 0, fcl > 45 ? fc[45] : 0, fcl > 46 ? fc[46] : 0,
                           fcl > 47 ? fc[47] : 0);
                }
            }
        }
        if (gfs == RV_FS_SKIP) {
            if (verts != stackVerts) free(verts);
            if (vok != stackOk) free(vok);
            ++gRvStatSkips;
            rv_note_skip(pso, "(generic-cfg)", _colorTex->_width, _colorTex->_height);
            return YES;
        }
        if (gfs < 0)
            gfs = (tex0 && tex0->_contents && (tex0->_width > 1 || tex0->_height > 1)) ? RV_FS_TEX
                                                                                       : RV_FS_COLOR;
        R.fs = gfs;
    } else if (R.fs == RV_FS_QC) {
        R.qcOp = pso->_rvQcOp;
        R.qcIn0 = pso->_rvQcIn0;
        R.qcIn1 = pso->_rvQcIn1;
    }
    if (R.texFn == RV_TF_CM4 && !matrixAvailable) {
        if (verts != stackVerts) free(verts);
        if (vok != stackOk) free(vok);
        ++gRvStatSkips;
        return YES;
    }
    /* videocolor: a Y'CbCr surface is converted to the display's colour space by the image's colour program. So is
     * an RGBA16Float image (the Dock's Display P3 icons). 8-bit images and windows have such programs too; they are
     * drawn without, except for an HDR display, which has more colours than they do. "videocolor" / "imgcolor" in malum_off: off. */
    R.hdr = R.unbounded && rv_hdr_desktop();
    if (pso->_rvVs == RV_VS_QC_SPC || pso->_rvVs == RV_VS_QC_GEN) {
        const uint8_t *cp = NULL;
        NSUInteger cl = 0;
        for (int k = 0; k < 2; ++k) {
            MalumV3DTexture *ct = k ? tex1 : tex0;
            if (!ct || (ct->_rvYccOrder ? ct->_rvYccRaw : !R.hdr && ct->_pixelFormat != 115u) ||
                !(cops[k][0] | cops[k][1] | cops[k][2] | cops[k][3] | cops[k][4] | cops[k][5]) ||
                rv_off_word(ct->_rvYccOrder ? "videocolor" : "imgcolor"))
                continue;
            if (!cp && _fbufs[4] && _fbufs[4]->_contents && _foffs[4] < _fbufs[4]->_length &&
                !(_foffs[4] & 3u)) {
                cp = (const uint8_t *)_fbufs[4]->_contents + _foffs[4];
                cl = _fbufs[4]->_length - _foffs[4];
            }
            if (cp && (NSUInteger)(k + 1) * 672u <= cl && (R.cprog[k] = rv_cprog_pack(cops[k])))
                R.cparams[k] = (const float *)(cp + 672 * k);
        }
    }
    R.needDst =
        (R.blendFn != RV_BF_NONE) ||
        (R.fs == RV_FS_QC && (R.qcOp == RV_OP_VCM || R.qcOp == RV_OP_BDS || R.qcIn0 == RV_IN_DST ||
                              ((R.qcOp != RV_OP_IMG || R.texFn == RV_TF_MIX) && R.qcIn1 == RV_IN_DST)));
    /* Float SDF path: stage 0 yields an SDF sample (analytic rsd, or a sampled RGBA16Float SDF
     * texture) that is either written raw into an RGBA16Float target (SDF build passes, optionally
     * merged with sdf_union) or turned into glass rim highlights (dkf). */
    if (R.fs == RV_FS_QC && R.qcOp == RV_OP_IMG) {
        int sdfIn = (R.qcIn0 == RV_IN_RSD || R.qcIn0 == RV_IN_DFR || R.qcIn0 == RV_IN_DFA);
        int srcF = (R.qcIn0 == RV_IN_SRC && tex0 && tex0->_pixelFormat == 115u);
        if ((R.texFn == RV_TF_DKF || R.texFn == RV_TF_DFF) && (sdfIn || srcF)) {
            R.sdfPath = 1;
        } else if (R.texFn == RV_TF_RIM && (R.qcIn0 == RV_IN_REF || sdfIn || srcF)) {
            R.sdfPath = 1;
        } else if (R.texFn == RV_TF_NONE && R.dstPf == 115u && (sdfIn || (srcF && pso->_rvFloatOut)) &&
                   !R.plusD &&
                   fragment_sdf_output(R.blendFn, R.blendOn, rv_source_over(&R), R.unbounded,
                                       sdfIn && ignoreColor)) {
            R.sdfPath = 1;
            R.floatOut = 1;
        }
    }
    if (R.blendFn == RV_BF_SDFU && !R.floatOut)
        R.blendFn = RV_BF_NONE; /* union only defined on SDF targets */
    if (R.sdfPath && rv_trace_on())
        RV_LOG("  sdf in=%d tf=%d bf=%d fo=%d k=%g A=[%g %g %g %g|%g %g %g %g|%g %g %g %g] U=[%g %g %g %g|%g "
               "%g %g %g|%g %g %g %g|%g %g %g %g|%g %g %g %g|%g %g %g %g|%g %g %g %g]",
               R.qcIn0, R.texFn, R.blendFn, R.floatOut, R.sdfK, R.stArg[0][0], R.stArg[0][1], R.stArg[0][2],
               R.stArg[0][3], R.stArg[0][4], R.stArg[0][5], R.stArg[0][6], R.stArg[0][7], R.stArg[0][8],
               R.stArg[0][9], R.stArg[0][10], R.stArg[0][11], R.hk[0], R.hk[1], R.hk[2], R.hk[3], R.hk[4],
               R.hk[5], R.hk[6], R.hk[7], R.hk[8], R.hk[9], R.hk[10], R.hk[11], R.hk[12], R.hk[13], R.hk[14],
               R.hk[15], R.hk[16], R.hk[17], R.hk[18], R.hk[19], R.hk[20], R.hk[21], R.hk[22], R.hk[23],
               R.hk[24], R.hk[25], R.hk[26], R.hk[27]);
    {
        /* skip draws that sample storage last written by a compute kernel we did not run */
        int d0 = tex0 && rv_cs_dirty(tex0->_contents), d1 = tex1 && rv_cs_dirty(tex1->_contents);
        int uses0 = (R.fs == RV_FS_TEX || R.fs == RV_FS_TEX_ALPHA || R.fs == RV_FS_TEX_MASK ||
                     R.fs == RV_FS_SHADOW_ALPHA || R.fs == RV_FS_VBLUR || R.fs == RV_FS_BLUR ||
                     (R.fs == RV_FS_QC && RV_IN_TEXTURED(R.qcIn0)));
        int uses1 =
            (R.fs == RV_FS_TEX_MASK || R.fs == RV_FS_GLASS_TEX ||
             (R.fs == RV_FS_QC && (R.qcOp != RV_OP_IMG || R.texFn == RV_TF_MIX) && RV_IN_TEXTURED(R.qcIn1)));
        /* a draw that reads the destination must not post-process storage we never filled (e.g. a
         * colour matrix over an un-run blur): it would mark the garbage as valid */
        int dd = R.needDst && rv_cs_dirty(_colorTex->_contents) && !rv_off("dd");
        /* live A/B switches for the newer stages (see rv_off) */
        int ab = (R.texFn == RV_TF_DKF && rv_off("dkf")) || (R.floatOut && rv_off("sdf")) ||
                 (R.fs == RV_FS_QC && R.qcOp == RV_OP_PNC && rv_off("pnc")) ||
                 (R.fs == RV_FS_QC && R.qcOp == RV_OP_BDS && rv_off("bds")) ||
                 (R.fs == RV_FS_QC && R.qcOp == RV_OP_BVC && rv_off("bvc")) ||
                 (R.texFn == RV_TF_MIX && rv_off("mix")) || (R.texFn == RV_TF_GAIN && rv_off("gain")) ||
                 (R.texFn == RV_TF_CM3 && rv_off("c3s")) || (R.blendFn == RV_BF_VCM && rv_off("bvcm")) ||
                 (R.texFn == RV_TF_RIM && rv_off("rim")) || (R.texFn == RV_TF_CMA && rv_off("cma")) ||
                 ((R.qcIn0 == RV_IN_DFR || R.qcIn0 == RV_IN_DFA) && rv_off("dfr"));
        if ((uses0 && d0) || (uses1 && d1) || dd || ab) {
            if (verts != stackVerts) free(verts);
            if (vok != stackOk) free(vok);
            ++gRvStatSkips;
            rv_note_skip(pso, "(compute-src)", _colorTex->_width, _colorTex->_height);
            return YES;
        }
    }
    if (R.fs == RV_FS_QC) {
        int need0 = RV_IN_TEXTURED(R.qcIn0);
        int need1 = (R.qcOp != RV_OP_IMG || R.texFn == RV_TF_MIX) && RV_IN_TEXTURED(R.qcIn1);
        if (need0) {
            R.hasT0 = rv_tex_from(&R.t0, tex0, _fragSamp[s0Slot]);
            if (R.t0.mip && (pso->_rvMipFour & 1u)) R.t0.mip = MFWS_MIP_FOUR;
            if (R.hasT0 && R.t0.normalized < 0) R.t0.normalized = (tcMax <= 1.5f) ? 1 : 0;
        }
        if (need1) {
            R.hasT1 = rv_tex_from(&R.t1, tex1, _fragSamp[s1Slot]);
            if (R.t1.mip && (pso->_rvMipFour & 2u)) R.t1.mip = MFWS_MIP_FOUR;
            if (R.hasT1 && R.t1.normalized < 0) R.t1.normalized = 1;
        }
        if ((need0 && !R.hasT0) || (need1 && !R.hasT1)) {
            static int sNoQcTexLogs = 0;
            if (sNoQcTexLogs < 16) {
                ++sNoQcTexLogs;
                RV_LOG("skip: missing texture for ff=%.48s",
                       pso->_fragName ? [pso->_fragName UTF8String] : "-");
            }
            if (verts != stackVerts) free(verts);
            if (vok != stackOk) free(vok);
            ++gRvStatSkips;
            return YES;
        }
    } else if (R.fs == RV_FS_TEX || R.fs == RV_FS_TEX_ALPHA || R.fs == RV_FS_TEX_MASK ||
               R.fs == RV_FS_SHADOW_ALPHA) {
        R.hasT0 = rv_tex_from(&R.t0, tex0, _fragSamp[s0Slot]);
        if (!R.hasT0) {
            static int sNoTexLogs = 0;
            if (sNoTexLogs < 16) {
                ++sNoTexLogs;
                RV_LOG("skip: no texture at slot %d for ff=%.48s", t0Slot,
                       pso->_fragName ? [pso->_fragName UTF8String] : "-");
            }
            if (verts != stackVerts) free(verts);
            if (vok != stackOk) free(vok);
            ++gRvStatSkips;
            return YES;
        }
        if (R.t0.normalized < 0) R.t0.normalized = (tcMax <= 1.5f) ? 1 : 0;
        R.t0.alphaOnly = (R.fs == RV_FS_TEX_ALPHA);
        if (R.fs == RV_FS_TEX_MASK) {
            R.hasT1 = rv_tex_from(&R.t1, tex1, _fragSamp[s1Slot]);
            if (R.hasT1 && R.t1.normalized < 0) R.t1.normalized = 1;
        }
    } else if (R.fs == RV_FS_VBLUR) {
        R.hasT0 = rv_tex_from(&R.t0, tex0, _fragSamp[s0Slot]);
        R.hasT1 = rv_tex_from(&R.t1, tex1, _fragSamp[s1Slot]);
        if (R.hasT0) R.t0.normalized = 1;
        if (R.hasT1) R.t1.normalized = 1;
        const uint8_t *vu = NULL;
        NSUInteger vl = 0;
        if (_fragmentData[1].length) {
            vu = malum_inline_bytes(&_fragmentData[1]);
            vl = _fragmentData[1].length;
        } else if (_fbufs[1] && _fbufs[1]->_contents && _foffs[1] < _fbufs[1]->_length) {
            vu = (const uint8_t *)_fbufs[1]->_contents + _foffs[1];
            vl = _fbufs[1]->_length - _foffs[1];
        }
        int vbOk = R.hasT0 && vu && vl >= 52 && !rv_off("vblur");
        if (vbOk) {
            memcpy(R.vb, vu, 52);
            for (int k = 0; k < 13; ++k)
                if (!rv_isfinite(R.vb[k])) vbOk = 0;
        }
        R.vbEdr = 1.0f;
        {
            const uint8_t *eu = NULL;
            if (_fragmentData[6].length >= 2)
                eu = malum_inline_bytes(&_fragmentData[6]);
            else if (_fbufs[6] && _fbufs[6]->_contents && _foffs[6] + 2 <= _fbufs[6]->_length)
                eu = (const uint8_t *)_fbufs[6]->_contents + _foffs[6];
            if (eu) {
                uint16_t h;
                memcpy(&h, eu, 2);
                float e = rv_half_to_float(h);
                if (rv_isfinite(e) && e > 0.0f && e < 16.0f) R.vbEdr = e;
            }
        }
        if (vbOk) {
            if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
            // Even the GPU draw uses a table built by the CPU. Synchronize its
            // source here, before the first read, including for texture views.
            if (sRvDbgAll || traceBlur) {
                MalumV3DTexture *root = rv_tex_root(tex0);
                if (traceBlur) {
                    lastBlurTarget = rv_tex_root(_colorTex)->_resId;
                    RV_LOG("blur target=%llu dst=%dx%d src=%dx%d fill=%.2f",
                           (unsigned long long)lastBlurTarget, R.dstW, R.dstH, R.t0.w, R.t0.h, R.vb[8]);
                }
                RV_LOG("  backdrop clip=[%d,%d..%d,%d) syncPending=%d mask=%dx%d/%lu", R.clipX0, R.clipY0,
                       R.clipX1, R.clipY1, (int)root->_gpuNeedsCpuSync, R.t1.w, R.t1.h,
                       (unsigned long)R.t1.pf);
            }
            rv_tex_sync_for_cpu(tex0);
            /* summed-area table of the source level 0 (premultiplied RGBA as floats), in the full
             * (W + 1) x (H + 1) layout both paths address; only the cells this draw can read are filled,
             * with the values a full build gives them */
            int W = R.t0.w, H = R.t0.h;
            R.satBuf = (W > 0 && H > 0 && (size_t)W * (size_t)H <= (size_t)4096 * 2048)
                           ? rv_sat_take((size_t)(W + 1) * (size_t)(H + 1) * 4u * sizeof(float))
                           : NULL;
            if (R.satBuf) {
                R.sat = R.satBuf->data;
                R.satW = W;
                R.satH = H;
                const MalumSatWindow win =
                    rv_off_word("satfull")
                        ? (MalumSatWindow){0, 0, W, H}
                        : malum_vblur_sat_window(&verts[0].x, sizeof(*verts) / sizeof(float), vok, cnt,
                                                 pt == 3u, R.clipX0, R.clipY0, R.clipX1, R.clipY1, W, H,
                                                 R.t0.normalized > 0, R.vb);
                R.satX0 = win.x0;
                R.satY0 = win.y0;
                R.satX1 = win.x1;
                R.satY1 = win.y1;
                if (win.x0 <= win.x1 && win.y0 <= win.y1)
                    malum_integral_rect(R.sat, R.t0.base, R.t0.len, R.t0.pitch, W, H, R.t0.pf == 115u, win.x0,
                                        win.y0, win.x1, win.y1);
                if (sRvDbgAll || traceBlur) {
                    RV_LOG("  backdrop table cells=[%d,%d..%d,%d] of %dx%d", win.x0, win.y0, win.x1, win.y1,
                           W + 1, H + 1);
                    if (win.y1 == H && win.x0 < win.x1) {
                        // Report aggregate coverage without logging pixel values.
                        const float *last = R.sat + (size_t)H * ((size_t)W + 1) * 4;
                        int lo = W, hi = 0;
                        for (int x = win.x0; x < win.x1; ++x) {
                            if (last[(x + 1) * 4 + 3] > last[x * 4 + 3]) {
                                if (x < lo) lo = x;
                                hi = x + 1;
                            }
                        }
                        RV_LOG("  backdrop alpha columns=[%d,%d)", hi ? lo : 0, hi);
                    }
                }
            } else
                vbOk = 0;
        }
        if (rv_trace_on())
            RV_LOG("  vblur ok=%d src=%dx%d/%lu mask=%d u=[%g %g %g %g %g %g %g %g %g %g %g %g %g] edr=%g",
                   vbOk, R.t0.w, R.t0.h, (unsigned long)R.t0.pf, R.hasT1, R.vb[0], R.vb[1], R.vb[2], R.vb[3],
                   R.vb[4], R.vb[5], R.vb[6], R.vb[7], R.vb[8], R.vb[9], R.vb[10], R.vb[11], R.vb[12],
                   R.vbEdr);
        if (!vbOk) {
            if (verts != stackVerts) free(verts);
            if (vok != stackOk) free(vok);
            ++gRvStatSkips;
            rv_note_skip(pso, "(vblur)", _colorTex->_width, _colorTex->_height);
            return YES;
        }
    } else if (R.fs == RV_FS_BLUR) {
        R.hasT0 = rv_tex_from(&R.t0, tex0, _fragSamp[s0Slot]);
        if (R.hasT0) R.t0.normalized = 1;
        const uint8_t *bu = NULL;
        NSUInteger bl = 0;
        if (_fragmentData[1].length) {
            bu = malum_inline_bytes(&_fragmentData[1]);
            bl = _fragmentData[1].length;
        } else if (_fbufs[1] && _fbufs[1]->_contents && _foffs[1] < _fbufs[1]->_length) {
            bu = (const uint8_t *)_fbufs[1]->_contents + _foffs[1];
            bl = _fbufs[1]->_length - _foffs[1];
        }
        const int kind = pso->_rvBlurKind;
        /* DownsampleBlurUniforms: off @0, w @64 (80 bytes); NarrowBlurUniforms adds divide_alpha @80 (88 bytes) */
        int bOk = R.hasT0 && bu && bl >= (kind == RV_BLUR_NARROW3 ? 82u : 80u) && !rv_off_word("blur");
        if (bOk) {
            /* read only the fields the real shader reads (unused offsets/weights are often uninitialised) */
            float off[16], w[8];
            const int nOff = kind == RV_BLUR_DS6 || kind == RV_BLUR_DSB2 ? 3 : kind == RV_BLUR_DSB4 ? 6 : 4;
            const int wOff = 64;
            const int nW = kind == RV_BLUR_DS8       ? 0
                           : kind == RV_BLUR_NARROW3 ? 1
                           : kind == RV_BLUR_DS6     ? 3
                           : kind == RV_BLUR_DSB2    ? 4
                           : kind == RV_BLUR_DSB4    ? 7
                                                     : 4;
            memcpy(off, bu, (size_t)nOff * 8);
            for (int k = 0; k < nW; ++k) {
                uint16_t h;
                memcpy(&h, bu + wOff + 2 * k, 2);
                w[k] = rv_half_to_float(h);
            }
            for (int k = 0; k < nOff * 2; ++k)
                if (!rv_isfinite(off[k])) bOk = 0;
            for (int k = 0; k < nW; ++k)
                if (!rv_isfinite(w[k])) bOk = 0;
            R.blurUniformW = 0;
            R.blurDivA = 0;
            R.blurSym = 0;
            memset(R.blurOff, 0, sizeof(R.blurOff));
            memset(R.blurW, 0, sizeof(R.blurW));
            if (kind == RV_BLUR_DSB2 || kind == RV_BLUR_DSB4) {
                /* centre tap as a mirrored pair at offset 0 with half its weight */
                R.blurSym = 1;
                R.blurTaps = nOff + 1;
                R.blurW[0] = 0.5f * w[0];
                for (int k = 0; k < nOff; ++k) {
                    R.blurOff[2 * k + 2] = off[2 * k];
                    R.blurOff[2 * k + 3] = off[2 * k + 1];
                    R.blurW[k + 1] = w[k + 1];
                }
            } else {
                R.blurTaps = nOff;
                R.blurSym = kind == RV_BLUR_DS6 ? 1 : kind == RV_BLUR_DS8 ? 2 : 0;
                memcpy(R.blurOff, off, (size_t)nOff * 8);
                for (int k = 0; k < nOff; ++k)
                    R.blurW[k] = kind == RV_BLUR_DS8 ? 0.0625f : kind == RV_BLUR_NARROW3 ? w[0] : w[k];
                if (kind == RV_BLUR_NARROW3) {
                    uint16_t h;
                    memcpy(&h, bu + 80, 2);
                    R.blurDivA = (rv_half_to_float(h) != 0.0f);
                }
            }
        }
        R.blurEdr = 1.0f;
        {
            const uint8_t *eu = NULL;
            if (_fragmentData[6].length >= 2)
                eu = malum_inline_bytes(&_fragmentData[6]);
            else if (_fbufs[6] && _fbufs[6]->_contents && _foffs[6] + 2 <= _fbufs[6]->_length)
                eu = (const uint8_t *)_fbufs[6]->_contents + _foffs[6];
            if (eu) {
                uint16_t h;
                memcpy(&h, eu, 2);
                float e = rv_half_to_float(h);
                if (rv_isfinite(e) && e > 0.0f && e < 16.0f) R.blurEdr = e;
            }
        }
        if (!bOk) {
            if (verts != stackVerts) free(verts);
            if (vok != stackOk) free(vok);
            ++gRvStatSkips;
            rv_note_skip(pso, "(blur)", _colorTex->_width, _colorTex->_height);
            return YES;
        }
    } else if (R.fs == RV_FS_GLASS_TEX) {
        R.hasT1 = rv_tex_from(&R.t1, tex1, _fragSamp[s1Slot]);
        if (!R.hasT1) {
            if (verts != stackVerts) free(verts);
            if (vok != stackOk) free(vok);
            ++gRvStatSkips;
            rv_note_skip(pso, "(glass-tex)", _colorTex->_width, _colorTex->_height);
            return YES;
        }
        R.t1.normalized = 1;
        R.t1.linear = 1;
        if (tex0 && !rv_cs_dirty(tex0->_contents)) {
            R.hasT0 = rv_tex_from(&R.t0, tex0, _fragSamp[s0Slot]);
            if (R.hasT0) {
                R.t0.normalized = 1;
                R.t0.linear = 1;
            }
        }
        /* Decode GlassBackgroundUniforms (fragment buffer 1, 240B):
         * face_cm0..2 = 3 x half4 @80..103, face_opacity = half @182;
         * GlassBackgroundUniformsExt (fragment buffer 9, 28B): max_luma_complement = float @16. */
        const uint8_t *gu = NULL;
        NSUInteger gl = 0;
        if (_fragmentData[1].length) {
            gu = malum_inline_bytes(&_fragmentData[1]);
            gl = _fragmentData[1].length;
        } else if (_fbufs[1] && _fbufs[1]->_contents && _foffs[1] < _fbufs[1]->_length) {
            gu = (const uint8_t *)_fbufs[1]->_contents + _foffs[1];
            gl = _fbufs[1]->_length - _foffs[1];
        }
        if (gu && gl >= 184) {
            int ok = 1;
            for (int k = 0; k < 12; ++k) {
                uint16_t h;
                memcpy(&h, gu + 80 + 2 * k, 2);
                R.glassCm[k] = rv_half_to_float(h);
                if (!rv_isfinite(R.glassCm[k]) || R.glassCm[k] > 8.0f || R.glassCm[k] < -8.0f) ok = 0;
            }
            uint16_t ho;
            memcpy(&ho, gu + 182, 2);
            R.glassOp = rv_half_to_float(ho);
            if (!rv_isfinite(R.glassOp) || R.glassOp < 0.0f || R.glassOp > 1.0f) ok = 0;
            R.glassCmOk = ok;
        }
        const uint8_t *ge = NULL;
        NSUInteger gel = 0;
        if (_fragmentData[9].length) {
            ge = malum_inline_bytes(&_fragmentData[9]);
            gel = _fragmentData[9].length;
        } else if (_fbufs[9] && _fbufs[9]->_contents && _foffs[9] < _fbufs[9]->_length) {
            ge = (const uint8_t *)_fbufs[9]->_contents + _foffs[9];
            gel = _fbufs[9]->_length - _foffs[9];
        }
        if (ge && gel >= 20) {
            float mlc = 0.0f;
            memcpy(&mlc, ge + 16, 4);
            if (rv_isfinite(mlc) && mlc > 0.0f && mlc < 16.0f) R.glassMlc = mlc;
        }
        if (rv_trace_on())
            RV_LOG("  glass-tex cmOk=%d op=%g mlc=%g cm=[%g %g %g %g|%g %g %g %g|%g %g %g %g]", R.glassCmOk,
                   R.glassOp, R.glassMlc, R.glassCm[0], R.glassCm[1], R.glassCm[2], R.glassCm[3],
                   R.glassCm[4], R.glassCm[5], R.glassCm[6], R.glassCm[7], R.glassCm[8], R.glassCm[9],
                   R.glassCm[10], R.glassCm[11]);
    }

    /* Timg (tfn=1) and Tc33 (tfn=18) ignore vertex colour in QuartzCore's UberShader (only Tcim multiplies
     * by vertex colour). Normalise verts to white before rv_gpu_try so BOTH GPU (mfws) and CPU match. */
    if (ignoreColor) {
        for (NSUInteger k = 0; k < cnt; ++k) {
            verts[k].r = 1.0f;
            verts[k].g = 1.0f;
            verts[k].b = 1.0f;
            verts[k].a = 1.0f;
        }
    }

    if (traceBlur && R.fs != RV_FS_VBLUR &&
        malum_blur_consumer(lastBlurTarget, R.hasT0 && tex0 ? rv_tex_root(tex0)->_resId : 0,
                            R.hasT1 && tex1 ? rv_tex_root(tex1)->_resId : 0)) {
        RV_LOG("blur sample=%llu ff=%.32s dst=%dx%d clip=[%d,%d..%d,%d)", (unsigned long long)lastBlurTarget,
               pso->_fragName ? [pso->_fragName UTF8String] : "-", R.dstW, R.dstH, R.clipX0, R.clipY0,
               R.clipX1, R.clipY1);
    }

    /* ---- GPU (mfws), else rasterise on the CPU ---- */
    const int gpuDraw = rv_gpu_try(_colorTex, &R, verts, vok, cnt, pt, tex0, tex1);
    if (traceShapes && (ptIn <= 2u || (R.fs == RV_FS_QC && R.qcOp == RV_OP_VCM))) {
        RV_LOG("shape route dst=%llu src=%llu ff=%.32s clip=%d,%d..%d,%d gpu=%d vertices=%lu",
               (unsigned long long)rv_tex_root(_colorTex)->_resId,
               (unsigned long long)(R.hasT0 && tex0 ? rv_tex_root(tex0)->_resId : 0),
               pso->_fragName ? [pso->_fragName UTF8String] : "-", R.clipX0, R.clipY0, R.clipX1, R.clipY1,
               gpuDraw, cnt);
    }
    if (gpuDraw) {
        if (verts != stackVerts) free(verts);
        if (vok != stackOk) free(vok);
        rv_sat_release(&R);
        gRvStatTicks += mach_absolute_time() - t0Ticks;
        return YES;
    }
    if ((tex0 && tex0->_rvYccOrder) || (tex1 && tex1->_rvYccOrder)) {
        /* Y'CbCr textures are sampled only by the V3D (mfws fetch_ycc / fetch_ycc2p); the CPU
         * rasteriser would read them as BGRA: skip and count the draw (see /private/tmp/mfws.log for
         * why the GPU declined) */
        if (verts != stackVerts) free(verts);
        if (vok != stackOk) free(vok);
        rv_sat_release(&R);
        ++gRvStatSkips;
        rv_note_skip(pso, "(ycc-gpu-declined)", _colorTex->_width, _colorTex->_height);
        return YES;
    }
    {
        /* The CPU rasteriser decodes only the formats malum_read_alpha / rv_sample_h4 know; any
         * other texture would be read as BGRA (a 1-byte-per-pixel plane came out as four side-by-side
         * copies): skip and count the draw instead of guessing a layout */
        const NSUInteger badPf = (R.hasT0 && !malum_can_read(R.t0.pf))   ? R.t0.pf
                                 : (R.hasT1 && !malum_can_read(R.t1.pf)) ? R.t1.pf
                                                                         : 0u;
        if (badPf) {
            static NSUInteger sLogged[8];
            static int sN = 0;
            int seen = 0;
            for (int i = 0; i < sN; ++i)
                if (sLogged[i] == badPf) seen = 1;
            if (!seen && sN < 8) {
                sLogged[sN++] = badPf;
                char b[160];
                snprintf(b, sizeof(b),
                         "CPU rasteriser: texture pixel format %lu is not decoded on the CPU: draws skipped",
                         (unsigned long)badPf);
                malum_public_log(b);
            }
            if (verts != stackVerts) free(verts);
            if (vok != stackOk) free(vok);
            rv_sat_release(&R);
            ++gRvStatSkips;
            rv_note_skip(pso, "(cpu-tex-format)", _colorTex->_width, _colorTex->_height);
            return YES;
        }
    }
    rv_tex_sync_for_cpu(_colorTex);
    rv_tex_sync_for_cpu(tex0);
    rv_tex_sync_for_cpu(tex1);
    uint32_t tris = 0;
    if (R.clipX0 < R.clipX1 && R.clipY0 < R.clipY1) {
        if (pt == 3u) {
            for (NSUInteger k = 0; k + 2 < cnt; k += 3) {
                if (!vok[k] || !vok[k + 1] || !vok[k + 2]) continue;
                rv_raster_tri(&R, &verts[k], &verts[k + 1], &verts[k + 2]);
                ++tris;
            }
        } else {
            for (NSUInteger k = 0; k + 2 < cnt; ++k) {
                if (!vok[k] || !vok[k + 1] || !vok[k + 2]) continue;
                rv_raster_tri(&R, &verts[k], &verts[k + 1], &verts[k + 2]);
                ++tris;
            }
        }
    }
    if (R.sat && __atomic_load_n(&gRvSatMisses, __ATOMIC_RELAXED)) {
        static int sSatMissReported = 0;
        if (!sSatMissReported) {
            sSatMissReported = 1;
            malum_public_log(
                "CPU rasteriser: variable blur read summed-area cells outside the window it filled");
        }
    }
    if (verts != stackVerts) free(verts);
    if (vok != stackOk) free(vok);
    rv_sat_release(&R);
    if (tris && R.pixels) {
        rv_cs_mark(_colorTex->_contents, 0); /* now holds content we produced */
        rv_tex_mark_cpu_wrote(_colorTex);
        _cpuWrote = YES;
        if (_cb && _colorTex == _cb->_presentTex) _cb->_cpuWrotePresent = YES;
    }
    ++gRvStatDraws;
    gRvStatTris += tris;
    gRvStatPixels += R.pixels;
    gRvStatTicks += mach_absolute_time() - t0Ticks;
    return YES;
}

- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (void)dealloc {
    if (_ycc && _colorTex) rv_ycc_give_back(_colorTex);
    if (_colorTex) [_colorTex release];
    for (unsigned i = 0; i < MFRP_MAX_RTS - 1; ++i)
        [_moreTex[i] release];
    [_ycc release];
    if (_yccSource) rv_ycc_give_back(_yccSource);
    [_yccSource release];
    if (_pso) [_pso release];
    if (_dss) [_dss release];
    for (int i = 0; i < 16; ++i) {
        if (_vbufs[i]) [_vbufs[i] release];
        if (i < 8) free(_vertexData[i].large);
        if (_fbufs[i]) [_fbufs[i] release];
        if (i < 12) free(_fragmentData[i].large);
    }
    malum_release_textures(&_textures);
    for (int i = 0; i < 16; ++i)
        if (_fragSamp[i]) [_fragSamp[i] release];
    if (_tilePso) [_tilePso release];
    if (_tileCE) [_tileCE release];
    /* released without -endEncoding (an error in Metal): its AIR draws are dropped */
    if (_airPass) mfrp_pass_abort((struct mfrp_pass *)_airPass);
    if (_airMir) {
        rv_mirror_free(_airMir);
        free(_airMir);
    }
    if (_airDst) [_airDst release];
    [super dealloc];
}
- (void)setRenderPipelineState:(id)pso {
    if (pso && malum_is_cls(pso, "MalumV3DRenderPipelineState") &&
        ((MalumV3DRenderPipelineState *)pso)->_rvTileCs) {
        malum_assign_retained((id *)&_tilePso, pso, "MalumV3DRenderPipelineState");
        return;
    }
    malum_assign_retained((id *)&_pso, pso, "MalumV3DRenderPipelineState");
}
RV_TILE_SETTERS
/* the tile function on colour attachment 0 once what the encoder drew so far is in its memory */
- (void)dispatchThreadsPerTile:(MTLSize)tpt {
    char why[400];
    why[0] = 0;
    if (!_cb) return;
    if (!_tilePso) {
        snprintf(why, sizeof(why), "dispatchThreadsPerTile: without a tile render pipeline state");
    } else if (!_colorTex) {
        snprintf(why, sizeof(why), "dispatchThreadsPerTile: the pass has no colour attachment");
    } else {
        rv_ws_air_pass_end(self); /* the AIR draws so far */
        mfrp_desktop_barrier();
        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush(); /* and the hand paths' queued draws */
        if ((_hwPassActive || _wsHwPassActive) && gDev.hwCtx.pass.active) {
            if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
            uint64_t hwUs = 0;
            if (malum_end_pass(&gDev.hwCtx, &hwUs)) _cb->_gpuDurationSec += (double)hwUs / 1e6;
            _hwPassActive = NO;
            _wsHwPassActive = NO;
        }
        if (_cpuWrote && _colorTex->_boHandle) malum_bo_sync(_cb->_conn, _colorTex->_boHandle);
        MalumV3DTexture *rt0[1] = {_colorTex};
        rv_tex_damage_all(_colorTex);
        if (rv_tile_dispatch([self rvTileCE], _tilePso, rt0, NULL, NULL, 1, (uint32_t)_colorTex -> _width,
                             (uint32_t)_colorTex -> _height, _tileW ? _tileW : 32u, _tileH ? _tileH : 32u,
                             tpt, why, sizeof(why))) {
            static int sLogs = 0;
            if (sLogs < 8) {
                ++sLogs;
                rv_ws_air_log("tile dispatch %s on %lux%lu pf=%lu: %lux%lu threads per %ux%u tile",
                              _tilePso->_fragName ? [_tilePso->_fragName UTF8String] : "?",
                              (unsigned long)_colorTex->_width, (unsigned long)_colorTex->_height,
                              (unsigned long)_colorTex->_pixelFormat, (unsigned long)tpt.width,
                              (unsigned long)tpt.height, _tileW ? _tileW : 32u, _tileH ? _tileH : 32u);
            }
            return;
        }
    }
    if (!why[0]) return; /* the dispatch failed: the command buffer has the reason */
    rv_ws_air_log("%s", why);
    malum_public_log(why);
    if (!_cb->_rvErr[0]) snprintf(_cb->_rvErr, sizeof(_cb->_rvErr), "%s", why);
}
- (void)setDepthStencilState:(id)dss {
    malum_assign_retained((id *)&_dss, dss, "MalumV3DDepthStencilState");
}
- (void)setViewport:(MTLViewport)vp {
    _vp = vp;
    _hasVp = YES;
}
- (void)setScissorRect:(MTLScissorRect)rc {
    _scissor = rc;
    _hasScissor = YES;
    if (_hwPassActive && gDev.hwCtx.pass.active) {
        malum_clip(&gDev.hwCtx, (uint32_t)rc.x, (uint32_t)rc.y, (uint32_t)rc.width, (uint32_t)rc.height);
    }
}
- (void)setCullMode:(NSUInteger)mode {
    _cullBack = (mode == 2);
}
- (void)setFrontFacingWinding:(NSUInteger)winding {
    (void)winding;
}
- (void)setVertexBuffer:(MalumV3DBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < 16) {
        malum_assign_retained((id *)&_vbufs[idx], buf, "MalumV3DBuffer");
        if (_vbufs[idx]) rv_buf_client(_vbufs[idx]); /* this encoder reads vertices on the CPU */
        _voffs[idx] = off;
        if (idx < 8) _vertexData[idx].length = 0;
    }
}
- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < 16) _voffs[idx] = off;
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    if (idx < 8 && bytes && len) {
        malum_inline_copy(&_vertexData[idx], bytes, len);
        malum_assign_retained((id *)&_vbufs[idx], nil, NULL);
    }
}
- (void)setFragmentBuffer:(MalumV3DBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < 16) {
        malum_assign_retained((id *)&_fbufs[idx], buf, "MalumV3DBuffer");
        if (_fbufs[idx]) rv_buf_client(_fbufs[idx]);
        _foffs[idx] = off;
        if (idx < 12) _fragmentData[idx].length = 0;
    }
}
- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < 16) _foffs[idx] = off;
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    if (idx < 12 && bytes && len) {
        malum_inline_copy(&_fragmentData[idx], bytes, len);
        malum_assign_retained((id *)&_fbufs[idx], nil, NULL);
    }
}
- (void)setFragmentTexture:(id)texture atIndex:(NSUInteger)slot {
    rv_cb_use(_cb, texture);
    malum_set_textures(&_textures, MALUM_BIND_FRAGMENT, slot, 1, &texture);
}
- (void)setFragmentTextures:(const id *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; textures && i < range.length; ++i)
        rv_cb_use(_cb, textures[i]);
    malum_set_textures(&_textures, MALUM_BIND_FRAGMENT, range.location, range.length, textures);
}
- (void)setVertexTexture:(id)texture atIndex:(NSUInteger)slot {
    rv_cb_use(_cb, texture);
    malum_set_textures(&_textures, MALUM_BIND_VERTEX, slot, 1, &texture);
}
- (void)setVertexTextures:(const id *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; textures && i < range.length; ++i)
        rv_cb_use(_cb, textures[i]);
    malum_set_textures(&_textures, MALUM_BIND_VERTEX, range.location, range.length, textures);
}
- (void)useResource:(id)resource usage:(NSUInteger)usage {
    malum_use_textures(&_textures, &resource, 1);
}
- (void)useResource:(id)resource usage:(NSUInteger)usage stages:(NSUInteger)stages {
    malum_use_textures(&_textures, &resource, 1);
}
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(NSUInteger)usage {
    malum_use_textures(&_textures, resources, count);
}
- (void)useResources:(const id *)resources
               count:(NSUInteger)count
               usage:(NSUInteger)usage
              stages:(NSUInteger)stages {
    malum_use_textures(&_textures, resources, count);
}
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)idx {
    if (idx < 16) malum_assign_retained((id *)&_fragSamp[idx], s, "MalumV3DSamplerState");
}
- (void)setFragmentSamplerState:(id)s
                    lodMinClamp:(float)lmin
                    lodMaxClamp:(float)lmax
                        atIndex:(NSUInteger)idx {
    (void)lmin;
    (void)lmax;
    [self setFragmentSamplerState:s atIndex:idx];
}
/* Metal SPI (QuartzCore binds Y'CbCr textures with it): a texture and the sampler that goes with it,
 * at their own indices - the same as the two separate calls (MTLToolsRenderCommandEncoder forwards
 * all four arguments; AGX stores the texture at textureIndex and the sampler at samplerIndex). */
- (void)setFragmentTexture:(id)tex
            atTextureIndex:(NSUInteger)ti
              samplerState:(id)s
            atSamplerIndex:(NSUInteger)si {
    [self setFragmentTexture:tex atIndex:ti];
    [self setFragmentSamplerState:s atIndex:si];
}

static void consider_textures(MalumChoice *best, MalumBindingKind kind, MalumV3DTexture *target,
                              MalumV3DTexture *const *textures, int count) {
    for (int i = 0; i < count; ++i) {
        MalumV3DTexture *t = textures[i];
        if (!t || t == target || !t->_contents) continue;
        const bool shared = t->_iosurface != NULL;
        if (!malum_layer_candidate(kind, t->_width, t->_height, t->_pixelFormat, shared)) continue;
        if (malum_consider(best, kind, t, malum_sample_nz(t), t->_width * t->_height, shared)) return;
    }
}

static MalumBytes malum_bound_bytes(MalumV3DBuffer *buffer, NSUInteger offset) {
    if (!buffer || !buffer->_contents || offset >= buffer->_length) return (MalumBytes){0};
    return (MalumBytes){(const uint8_t *)buffer->_contents + offset, buffer->_length - offset};
}

typedef struct {
    MalumMeshInput input;
    uint32_t image, sampler;
    uint32_t linear, handle;
} MalumMeshSource;

// Both array and indexed meshes read the same vertex constants and source.
// Preserve the current distinction between a sampled image and a linear
// buffer. Only the latter contributes an explicit buffer dependency.
static MalumMeshSource malum_mesh_source(MalumV3DRenderCommandEncoder *encoder) {
    const MalumBytes bytes =
        encoder->_vertexData[1].length
            ? (MalumBytes){malum_inline_bytes(&encoder->_vertexData[1]), encoder->_vertexData[1].length}
            : malum_bound_bytes(encoder->_vbufs[1], encoder->_voffs[1]);
    MalumMeshSource source = {.input = malum_mesh_input(bytes.base, bytes.bytes)};
    MalumV3DTexture *texture = encoder->_textures.fragment[0];
    if (!texture) return source;

    if (!getenv("MALUM_NO_TMU")) {
        const uint32_t address = malum_tex_ensure_uif_va(texture);
        const MalumTexture layout = malum_texture(texture->_width, texture->_height, texture->_uifMaxLevel);
        if (address &&
            malum_sampler(&gDev.hwCtx, layout, address, true, true, false, &source.image, &source.sampler))
            return source;
    }
    source.linear = malum_tex_ensure_gpu_va(texture);
    if (source.linear) {
        source.handle = texture->_boHandle;
        source.input.constants.texW = (uint32_t)texture->_width;
        source.input.constants.texH = (uint32_t)texture->_height;
        source.input.constants.texPitchU32 = (uint32_t)(texture->_pitch >> 2);
    }
    return source;
}

// A resource ID lookup returns a retained object. Only the selected
// texture stays retained until the end of the composite operation.
static bool consider_handles(MalumChoice *best, MalumV3DTexture *target, MalumBytes bytes,
                             const char *label) {
    const size_t limit = bytes.bytes < 4096 ? bytes.bytes : 4096;
    for (size_t offset = 0; offset + sizeof(uint64_t) <= limit; offset += sizeof(uint64_t)) {
        uint64_t handle;
        memcpy(&handle, bytes.base + offset, sizeof handle);
        MalumV3DTexture *t = retain_texture(handle);
        if (!t) continue;
        if (t != target && t->_width >= 2 && t->_height >= 2) {
            const NSUInteger lit = malum_sample_nz(t);
            if (lit) {
                best->chosen = t;
                best->samples = lit;
                best->label = label;
                return true;
            }
        }
        [t release];
    }
    return false;
}

static MalumChoice choose_texture(MalumV3DRenderCommandEncoder *encoder, bool *retained) {
    MalumV3DTexture *target = encoder->_colorTex;
    MalumChoice choice = {.label = "none"};
    consider_textures(&choice, MALUM_PRIMARY, target, encoder->_textures.fragment + 3, 1);
    if (!choice.chosen)
        consider_textures(&choice, MALUM_FRAGMENT, target, encoder->_textures.fragment,
                          MALUM_FRAGMENT_TEXTURES);
    if (choice.chosen) return choice;

    // Handles search inline and buffer bindings independently, including
    // buffers shadowed by inline data in the argument masks.
    for (unsigned i = 0; i < 24; ++i) {
        MalumBytes bytes;
        if (i < 8) {
            if (!encoder->_fragmentData[i].length) continue;
            bytes = (MalumBytes){malum_inline_bytes(&encoder->_fragmentData[i]),
                                 encoder->_fragmentData[i].length};
        } else {
            bytes = malum_bound_bytes(encoder->_fbufs[i - 8], encoder->_foffs[i - 8]);
        }
        if (consider_handles(&choice, target, bytes, i < 8 ? "fbytes" : "fbuf")) {
            *retained = true;
            return choice;
        }
    }
    consider_textures(&choice, MALUM_REFERENCED, target, encoder->_textures.indirect,
                      encoder->_textures.indirect_count);
    if (!choice.chosen)
        consider_textures(&choice, MALUM_VERTEX, target, encoder->_textures.vertex, MALUM_VERTEX_TEXTURES);
    if (!choice.chosen && choice.empty) {
        choice.chosen = choice.empty;
        choice.label = "blk";
    }
    return choice;
}

/* Last-frame desktop draw recorder (flushed to /private/tmp/malum_ws_desk.log on desktop FB_PRESENT) */
static int gMalumPresentSeq = 0;

- (void)_malumComposite2D:(BOOL)isIndexed count:(NSUInteger)cnt {
    if (!_colorTex || !_colorTex->_contents || _colorTex->_ioLockOpts == 1u) return;
    bool srcRetained = false;
    const MalumChoice chosen = choose_texture(self, &srcRetained);
    MalumV3DTexture *src = chosen.chosen;
    const NSUInteger srcNz = chosen.samples;
    const char *via = chosen.label;
    const uint32_t ftexMask = _textures.fragment_mask;

    MalumArguments vertex = {0}, fragment = {0};
    for (unsigned i = 0; i < 16; ++i) {
        const bool vi = i < 8 && _vertexData[i].length, fi = i < 8 && _fragmentData[i].length;
        malum_argument(&vertex, i,
                       vi ? (MalumBytes){malum_inline_bytes(&_vertexData[i]), _vertexData[i].length}
                          : malum_bound_bytes(_vbufs[i], _voffs[i]),
                       vi);
        malum_argument(&fragment, i,
                       fi ? (MalumBytes){malum_inline_bytes(&_fragmentData[i]), _fragmentData[i].length}
                          : malum_bound_bytes(_fbufs[i], _foffs[i]),
                       fi);
    }
    const uint32_t vbm = vertex.mask, fbm = fragment.mask;
    /* Compute clip rect from _scissor (NEVER use _scissor as the layer destination rect!) */
    NSUInteger clipX0 = 0, clipY0 = 0, clipX1 = _colorTex->_width, clipY1 = _colorTex->_height;
    if (_hasScissor && _scissor.width > 0 && _scissor.height > 0) {
        if (_scissor.x > clipX0) clipX0 = _scissor.x;
        if (_scissor.y > clipY0) clipY0 = _scissor.y;
        if (_scissor.x + _scissor.width < clipX1) clipX1 = _scissor.x + _scissor.width;
        if (_scissor.y + _scissor.height < clipY1) clipY1 = _scissor.y + _scissor.height;
    }

    NSUInteger dx = 0, dy = 0, dw = _colorTex->_width, dh = _colorTex->_height;
    if (_hasVp && _vp.width > 0.5 && _vp.height > 0.5) {
        dx = (NSUInteger)_vp.originX;
        dy = (NSUInteger)_vp.originY;
        dw = (NSUInteger)_vp.width;
        dh = (NSUInteger)_vp.height;
    }

    const NSUInteger canvasWidth = _colorTex->_width, canvasHeight = _colorTex->_height;
    MalumLayer quad = {0};
    BOOL gotQuad = NO;
    if (!src || src->_width != canvasWidth || src->_height != canvasHeight) {
        // Slot 1 typically carries an origin. Scan it after the other inline slots.
        static const uint8_t order[] = {0, 2, 3, 4, 5, 6, 7, 1, 8, 9, 10, 11, 12, 13, 14, 15};
        for (unsigned k = 0; !gotQuad && k < sizeof order; ++k)
            gotQuad = malum_layer_quad(vertex.slots[order[k]], canvasWidth, canvasHeight, &quad);
        if (src && src->_width <= 64 && src->_height <= 64 &&
            (quad.width > 3 * src->_width || quad.height > 3 * src->_height))
            gotQuad = NO;
    }
    const char *fn = (_pso && _pso->_fragName) ? [_pso->_fragName UTF8String] : "-";
    const bool isOffscreen = !malum_desktop_size(texture_bitmap(_colorTex));
    BOOL gotOrigin = NO;
    NSUInteger origX = 0, origY = 0;
    MalumPoint point;
    if (malum_layer_origin(vertex.slots[1], &point)) {
        // An offscreen backing store records the window origin on its clear pass.
        if (isOffscreen && !src && malum_fill_shader(fn)) {
            _colorTex->_offX = point.x;
            _colorTex->_offY = point.y;
            _colorTex->_hasOffOrigin = YES;
            fill_texture(_colorTex, 0, 0, canvasWidth, canvasHeight, 0, NO);
        }
        if (isOffscreen && _colorTex->_hasOffOrigin) {
            point.x -= _colorTex->_offX;
            point.y -= _colorTex->_offY;
        }
        if (point.x >= -4 && point.y >= -4 && point.x <= (float)canvasWidth + 4 &&
            point.y <= (float)canvasHeight + 4) {
            origX = point.x < 0 ? 0 : (NSUInteger)point.x;
            origY = point.y < 0 ? 0 : (NSUInteger)point.y;
            gotOrigin = YES;
        }
    }

    MalumLayer destination = {dx, dy, dw, dh};
    if (gotQuad)
        destination = quad;
    else if (src) {
        MalumSource source = {src->_width, src->_height, src->_pixelFormat, origX,
                              origY,       gotOrigin,    isOffscreen,       _hasScissor || _hasVp};
        destination = malum_place_layer(source, canvasWidth, canvasHeight, destination);
    }
    dx = destination.x;
    dy = destination.y;
    dw = destination.width;
    dh = destination.height;

    MALUM_SHELL_LOG("draw fn=%.18s dst=%lux%lu(p%lu,io=%p) src=%lux%lu(p%lu,nz=%lu,%s) r=(%lu,%lu,%lu,%lu)",
                    fn ? fn : "-", (unsigned long)_colorTex->_width, (unsigned long)_colorTex->_height,
                    (unsigned long)_colorTex->_pixelFormat, _colorTex->_iosurface,
                    src ? (unsigned long)src->_width : 0UL, src ? (unsigned long)src->_height : 0UL,
                    src ? (unsigned long)src->_pixelFormat : 0UL, (unsigned long)srcNz, via,
                    (unsigned long)dx, (unsigned long)dy, (unsigned long)dw, (unsigned long)dh);
    if (gIsWindowServer) {
        MALUM_TRACE("%s c=%lu fn=%.18s dst=%lux%lu src=%lux%lu(p%lu,nz=%lu,%s) m=0x%x vb=0x%x fb=0x%x "
                    "r=(%lu,%lu,%lu,%lu) q=%u o=%u",
                    isIndexed ? "drawIdx" : "drawPri", (unsigned long)cnt, fn ? fn : "-",
                    (unsigned long)_colorTex->_width, (unsigned long)_colorTex->_height,
                    src ? (unsigned long)src->_width : 0UL, src ? (unsigned long)src->_height : 0UL,
                    src ? (unsigned long)src->_pixelFormat : 0UL, (unsigned long)srcNz, via, ftexMask, vbm,
                    fbm, (unsigned long)dx, (unsigned long)dy, (unsigned long)dw, (unsigned long)dh,
                    gotQuad ? 1u : 0u, gotOrigin ? 1u : 0u);
        MALUM_FRAME_APPEND(
            "frame=%d fn=%.24s dst=%lux%lu src=%lux%lu rect=(%lu,%lu,%lu,%lu) clip=[%lu,%lu..%lu,%lu)\n",
            gMalumPresentSeq + 1, fn, (unsigned long)canvasWidth, (unsigned long)canvasHeight,
            src ? (unsigned long)src->_width : 0UL, src ? (unsigned long)src->_height : 0UL,
            (unsigned long)dx, (unsigned long)dy, (unsigned long)dw, (unsigned long)dh, (unsigned long)clipX0,
            (unsigned long)clipY0, (unsigned long)clipX1, (unsigned long)clipY1);
    }

    const MalumDesktopLayer layer = {
        .target = texture_bitmap(_colorTex),
        .source = src ? texture_bitmap(src) : (MalumBitmap){0},
        .area = destination,
        .x = origX,
        .y = origY,
        .samples = srcNz,
        .bound = src != nil,
        .surface = src && src->_iosurface,
        .origin = gotOrigin,
        .quad = gotQuad,
        .shader = fn,
    };
    const MalumLayerAction action = malum_desktop_action(layer);
    if (action == MALUM_IMAGE_LAYER) {
        const MalumBitmap target = layer.target;
        const MalumClip clip = {clipX0, clipY0, clipX1, clipY1};
        MalumDesktopPass batch = {&gDev.hwCtx, _wsHwPassActive, 0};
        MalumDesktopInput input;
        bool queued = false;
        if (batch.engine->initialized && !getenv("MALUM_WS_NO_HW") &&
            malum_desktop_input(&input, layer.source, texture_coverage(src), target, destination)) {
            const uint32_t targetAddress = malum_tex_ensure_gpu_va(_colorTex);
            const uint32_t sourceAddress = malum_tex_ensure_gpu_va(src);
            queued = malum_desktop_draw(&batch, target, targetAddress, _colorTex->_boHandle, &input,
                                        sourceAddress, src->_boHandle, destination, clip);
        }
        // Finish queued work before a CPU write to the same surface.
        if (!queued) malum_desktop_flush(&batch);
        _wsHwPassActive = batch.active;
        if (_cb) _cb->_gpuDurationSec += batch.elapsed / 1e6;
        if (!queued) composite_texture(target, src, destination, clip, true);
    } else if (action == MALUM_FILL_LAYER) {
        uint32_t fillBgra = 0xFF000000u;
        if (fragment.first.base && fragment.first.bytes >= 16)
            (void)malum_layer_color(fragment.first, &fillBgra);
        NSUInteger fx0 = dx > clipX0 ? dx : clipX0;
        NSUInteger fy0 = dy > clipY0 ? dy : clipY0;
        NSUInteger fx1 = (dx + dw) < clipX1 ? (dx + dw) : clipX1;
        NSUInteger fy1 = (dy + dh) < clipY1 ? (dy + dh) : clipY1;
        if (fx0 < fx1 && fy0 < fy1) {
            if (_wsHwPassActive && gDev.hwCtx.pass.active) {
                float fr = (float)((fillBgra >> 16) & 0xffu) / 255.0f;
                float fg = (float)((fillBgra >> 8) & 0xffu) / 255.0f;
                float fb = (float)(fillBgra & 0xffu) / 255.0f;
                float fa = (float)((fillBgra >> 24) & 0xffu) / 255.0f;
                malum_clip(&gDev.hwCtx, (uint32_t)fx0, (uint32_t)fy0, (uint32_t)(fx1 - fx0),
                           (uint32_t)(fy1 - fy0));
                const MalumQuad quad = {fx0, fy0, fx1 - fx0, fy1 - fy0, 0, 0, 1, 1, fr, fg, fb, fa};
                malum_draw_quad(&gDev.hwCtx, MALUM_QUAD_SOLID, quad, (MalumBindings){0}, 0, 0);
            } else {
                fill_texture(_colorTex, fx0, fy0, fx1 - fx0, fy1 - fy0, fillBgra, NO);
            }
        }
    }
    if (srcRetained && src) [src release];
}

- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount {
    if (!_colorTex || !_colorTex->_contents) return;
    if (gIsWindowServer && [self _rvDraw:primType
                                     start:vstart
                                     count:vcount
                                   indexed:NO
                                  indexBuf:nil
                               indexOffset:0
                                 indexType:0
                                baseVertex:0])
        return;
    int W = (int)_colorTex->_width, H = (int)_colorTex->_height;
    int stridePx = (int)(_colorTex->_pitch >> 2);
    uint32_t *fb = (uint32_t *)_colorTex->_contents;

    /* =========================================================================
     * REAL HARDWARE VIDEOCORE VII (V3D 7.1.7) 16-QPU RENDERING PATH
     * ========================================================================= */
    if (!gIsWindowServer && _hwPassActive && gDev.hwCtx.pass.active) {
        if (!_vbufs[0] || !_vbufs[0]->_contents || vcount < 3) return;

        const MalumMeshSource mesh = malum_mesh_source(self);
        if (mesh.input.has_uv && _vbufs[0]->_gpuVa) {
            /* Zero-copy VBO directly from MTLBuffer GPU VA! */
            if (mesh.image) {
                if (_vbufs[0]->_boHandle) malum_reference(&gDev.hwCtx, _vbufs[0]->_boHandle);
                malum_draw(&gDev.hwCtx, (MalumDraw){
                                            .pipe = MALUM_MESH_SAMPLER,
                                            .layout = &malum_mesh,
                                            .vertex = _vbufs[0]->_gpuVa + (uint32_t)_voffs[0],
                                            .first = (uint32_t)vstart,
                                            .count = (uint32_t)vcount,
                                            .limit = (uint32_t)(vstart + vcount),
                                            .bindings = {(const uint32_t *)&mesh.input.constants,
                                                         {mesh.image, mesh.sampler}},
                                            .cull = !!_cullBack,
                                            .depth = true,
                                            .write_depth = true,
                                        });
            } else {
                malum_reference(&gDev.hwCtx, _vbufs[0]->_boHandle);
                malum_draw_mesh(&gDev.hwCtx, _vbufs[0]->_gpuVa + (uint32_t)_voffs[0], (uint32_t)vstart,
                                (uint32_t)vcount, &mesh.input.constants, mesh.linear, mesh.handle,
                                !!_cullBack);
            }
            return;
        }
        const MalumSpan vertices = {_vbufs[0]->_contents, _vbufs[0]->_length, _voffs[0]};
        uint32_t address;
        const MalumStage stage = malum_stage_mesh(&gDev.hwCtx, vertices, mesh.input.has_uv, vstart, vcount,
                                                  (MalumSpan){0}, 0, &address);
        if (stage == MALUM_INVALID_MESH) return;
        if (stage == MALUM_STAGED) {
            malum_draw_mesh(&gDev.hwCtx, address, 0, (uint32_t)vcount, &mesh.input.constants, mesh.linear,
                            mesh.handle, !!_cullBack);
            return;
        }
    }

    /* WindowServer / CoreAnimation / UI 2D compositor path */
    if (gIsWindowServer || !gDev.useHwBo) {
        [self _malumComposite2D:NO count:vcount];
        return;
    }

    if (!_vbufs[0] || !_vbufs[0]->_contents) return;
    if (!_colorTex->_depthBuf) {
        _colorTex->_depthBuf = (float *)malloc((size_t)W * (size_t)H * sizeof(float));
        if (!_colorTex->_depthBuf) return;
        for (int i = 0; i < W * H; ++i)
            _colorTex->_depthBuf[i] = 1e9f;
    }

    const MalumLighting *u =
        _vertexData[1].length
            ? (const MalumLighting *)malum_inline_bytes(&_vertexData[1])
            : (_vbufs[1] ? (const MalumLighting *)((const uint8_t *)_vbufs[1]->_contents + _voffs[1]) : NULL);
    MalumLighting ident;
    if (!u) {
        memset(&ident, 0, sizeof(ident));
        ident.mvp[0] = ident.mvp[5] = ident.mvp[10] = ident.mvp[15] = 1.0f;
        ident.lightDir[1] = 1.0f;
        ident.lightDir[3] = 0.35f;
        u = &ident;
    }

    const MalumVertex *verts = (const MalumVertex *)((const uint8_t *)_vbufs[0]->_contents + _voffs[0]);
    for (NSUInteger i = vstart; i + 2 < vstart + vcount; i += 3) {
        malum_triangle((MalumCanvas){fb, _colorTex->_depthBuf, W, H, stridePx}, verts + i, u, _cullBack);
    }
}
- (void)drawPrimitives:(NSUInteger)primType
           vertexStart:(NSUInteger)vstart
           vertexCount:(NSUInteger)vcount
         instanceCount:(NSUInteger)icount {
    (void)icount;
    [self drawPrimitives:primType vertexStart:vstart vertexCount:vcount];
}
- (void)drawPrimitives:(NSUInteger)primType
           vertexStart:(NSUInteger)vstart
           vertexCount:(NSUInteger)vcount
         instanceCount:(NSUInteger)icount
          baseInstance:(NSUInteger)bi {
    (void)icount;
    (void)bi;
    [self drawPrimitives:primType vertexStart:vstart vertexCount:vcount];
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                   indexCount:(NSUInteger)ic
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo {
    if (gIsWindowServer && [self _rvDraw:pt
                                     start:0
                                     count:ic
                                   indexed:YES
                                  indexBuf:ib
                               indexOffset:ibo
                                 indexType:it
                                baseVertex:0])
        return;
    if (!gIsWindowServer && _hwPassActive && gDev.hwCtx.pass.active && _vbufs[0] && _vbufs[0]->_contents &&
        malum_is_cls(ib, "MalumV3DBuffer") && ic >= 3) {
        MalumV3DBuffer *idxBuf = (MalumV3DBuffer *)ib;
        if (rv_buf_cpu(idxBuf) && ibo < idxBuf->_length) {
            const MalumMeshSource mesh = malum_mesh_source(self);
            /* Zero-copy Hardware INDEX_BUFFER_SETUP + INDEXED_PRIM_LIST with VCM post-transform vertex cache! */
            if (mesh.input.has_uv && _vbufs[0]->_gpuVa && idxBuf->_gpuVa) {
                if (_vbufs[0]->_boHandle) malum_reference(&gDev.hwCtx, _vbufs[0]->_boHandle);
                if (idxBuf->_boHandle) malum_reference(&gDev.hwCtx, idxBuf->_boHandle);
                if (mesh.handle) malum_reference(&gDev.hwCtx, mesh.handle);
                uint32_t vRem =
                    (_vbufs[0]->_length > _voffs[0]) ? (uint32_t)(_vbufs[0]->_length - _voffs[0]) : 0u;
                uint32_t maxIdx = vRem / (uint32_t)sizeof(MalumMeshVertex);
                if (!maxIdx) maxIdx = 65535u;
                int pipeId =
                    mesh.image ? MALUM_MESH_SAMPLER : (mesh.linear ? MALUM_MESH_TEXTURE : MALUM_MESH_LIT);
                uint32_t ssbo0 = mesh.image ? mesh.image : mesh.linear;
                uint32_t ssbo1 = mesh.image ? mesh.sampler : 0u;
                malum_draw(&gDev.hwCtx,
                           (MalumDraw){
                               .pipe = pipeId,
                               .layout = &malum_mesh,
                               .vertex = _vbufs[0]->_gpuVa + (uint32_t)_voffs[0],
                               .limit = maxIdx,
                               .index = idxBuf->_gpuVa + (uint32_t)ibo,
                               .index_bytes = (uint32_t)(idxBuf->_length - ibo),
                               .index_width = it == 1 ? 4u : 2u,
                               .count = (uint32_t)ic,
                               .bindings = {(const uint32_t *)&mesh.input.constants, {ssbo0, ssbo1}},
                               .cull = !!_cullBack,
                               .depth = true,
                               .write_depth = true,
                           });
                return;
            }
            const MalumSpan vertices = {_vbufs[0]->_contents, _vbufs[0]->_length, _voffs[0]};
            const MalumSpan indices = {idxBuf->_contents, idxBuf->_length, ibo};
            uint32_t address;
            const MalumStage stage = malum_stage_mesh(&gDev.hwCtx, vertices, mesh.input.has_uv, 0, ic,
                                                      indices, it == 1 ? 4 : 2, &address);
            if (stage == MALUM_INVALID_MESH) return;
            if (stage == MALUM_STAGED) {
                malum_draw_mesh(&gDev.hwCtx, address, 0, (uint32_t)ic, &mesh.input.constants, mesh.linear,
                                mesh.handle, !!_cullBack);
                return;
            }
        }
    }
    [self _malumComposite2D:YES count:ic];
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                   indexCount:(NSUInteger)ic
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo
                instanceCount:(NSUInteger)inst {
    (void)inst;
    if (gIsWindowServer && [self _rvDraw:pt
                                     start:0
                                     count:ic
                                   indexed:YES
                                  indexBuf:ib
                               indexOffset:ibo
                                 indexType:it
                                baseVertex:0])
        return;
    if (!gIsWindowServer && _hwPassActive && gDev.hwCtx.pass.active) {
        [self drawIndexedPrimitives:pt indexCount:ic indexType:it indexBuffer:ib indexBufferOffset:ibo];
        return;
    }
    [self _malumComposite2D:YES count:ic];
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                   indexCount:(NSUInteger)ic
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo
                instanceCount:(NSUInteger)inst
                   baseVertex:(NSInteger)bv
                 baseInstance:(NSUInteger)bi {
    (void)inst;
    (void)bi;
    if (gIsWindowServer && [self _rvDraw:pt
                                     start:0
                                     count:ic
                                   indexed:YES
                                  indexBuf:ib
                               indexOffset:ibo
                                 indexType:it
                                baseVertex:bv])
        return;
    if (!gIsWindowServer && _hwPassActive && gDev.hwCtx.pass.active) {
        [self drawIndexedPrimitives:pt indexCount:ic indexType:it indexBuffer:ib indexBufferOffset:ibo];
        return;
    }
    [self _malumComposite2D:YES count:ic];
}
- (void)setLabel:(NSString *)lbl {
    (void)lbl;
}
- (NSString *)label {
    return nil;
}
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)c {
    if (r && c) {
        _scissor = r[0];
        _hasScissor = YES;
    }
}
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)c {
    if (v && c) {
        _vp = v[0];
        _hasVp = YES;
    }
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    (void)r;
    (void)g;
    (void)b;
    (void)a;
}
- (void)setDepthBias:(float)db slopeScale:(float)ss clamp:(float)cl {
    (void)db;
    (void)ss;
    (void)cl;
}
- (void)setTriangleFillMode:(NSUInteger)m {
    (void)m;
}
- (void)setDepthClipMode:(NSUInteger)m {
    (void)m;
}
- (void)setStencilReferenceValue:(uint32_t)v {
    (void)v;
}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
    (void)f;
    (void)b;
}
- (void)setVertexBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setVertexBuffer:(b ? b[i] : nil) offset:(o ? o[i] : 0)atIndex:r.location + i];
}
- (void)setFragmentBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setFragmentBuffer:(b ? b[i] : nil) offset:(o ? o[i] : 0)atIndex:r.location + i];
}
- (void)setFragmentSamplerStates:(const id *)s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setFragmentSamplerState:(s ? s[i] : nil) atIndex:r.location + i];
}
- (void)setVertexSamplerState:(id)s atIndex:(NSUInteger)idx {
    (void)s;
    (void)idx;
}
- (void)setVertexSamplerStates:(const id *)s withRange:(NSRange)r {
    (void)s;
    (void)r;
}
- (void)useHeap:(id)h {
    (void)h;
}
- (void)useHeap:(id)h stages:(NSUInteger)st {
    (void)h;
    (void)st;
}
- (void)pushDebugGroup:(NSString *)s {
    (void)s;
}
- (void)popDebugGroup {
}
- (void)insertDebugSignpost:(NSString *)s {
    (void)s;
}
- (void)endEncoding {
    rv_ws_air_pass_end(self); /* WindowServer's AIR draws */
    if (_ycc) {
        rv_ycc_end(self);
        return;
    }
    /* Only kick async early for offscreen passes; leave display-surface passes open so consecutive
     * load=1 encoders targeting the 1920x1080 display surface merge into ONE V3D tile pass! */
    int isDisplay = (_colorTex && malum_present_rank_size(_colorTex) > 0);
    int mfwsPending = MALUM_GPU_HAS_COMPOSITOR ? (isDisplay ? 1 : mfws_submit_async()) : 0;
    MALUM_TRACE("endEnc tex=%p bo=%u hw=%d wsHw=%d", _colorTex, _colorTex ? _colorTex->_boHandle : 0u,
                (int)_hwPassActive, (int)_wsHwPassActive);
    if ((_hwPassActive || _wsHwPassActive) && gDev.hwCtx.pass.active) {
        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
        uint64_t hwUs = 0;
        if (malum_end_pass(&gDev.hwCtx, &hwUs) && _cb) {
            _cb->_gpuDurationSec += (double)hwUs / 1e6;
        }
        _hwPassActive = NO;
        _wsHwPassActive = NO;
        return;
    }
    if (!mfwsPending && _cpuWrote && _colorTex && _cb && _colorTex->_boHandle)
        malum_bo_sync(_cb->_conn, _colorTex->_boHandle);
}
@end
