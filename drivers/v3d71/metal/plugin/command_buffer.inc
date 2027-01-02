/* MTLCommandBuffer: ordering, presentation, commit.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
#include "v3d/scanout.h"

@interface MalumV3DCommandBuffer (MalumDefer)
- (void)rvFinishDeferred;
@end
/* Runs the queue's recorded command buffers in commit order until one waits (or none is left).
 * One runner at a time; a wake-up while it runs makes it look again. */
static void rv_q_run(MalumV3DCommandQueue *q) {
    rv_q_lock(q);
    if (q->_rvRunning) {
        q->_rvKick = 1;
        rv_q_unlock(q);
        return;
    }
    q->_rvPosted = 0;
    q->_rvRunning = 1;
    rv_q_unlock(q);
    [q retain]; /* the last command buffer may hold the last reference */
    for (;;) {
        rv_q_lock(q);
        q->_rvKick = 0;
        MalumV3DCommandBuffer *cb = q->_rvHead;
        if (cb && q->_rvSlots && !cb->_rvReady) cb = nil;
        rv_q_unlock(q);
        /* Bound autorelease lifetime even when producers never let the queue
         * go idle. Recorded ops themselves retain every live argument. */
        BOOL finished = NO;
        if (cb) {
            @autoreleasepool {
                finished = rv_cb_step(cb, q);
            }
        }
        if (finished) {
            rv_q_lock(q);
            q->_rvHead = cb->_rvNext;
            if (!q->_rvHead) q->_rvTail = nil;
            cb->_rvNext = nil;
            rv_q_unlock(q);
            [cb rvFinishDeferred];
            [cb release];
            continue;
        }
        rv_q_lock(q);
        if (q->_rvKick) {
            rv_q_unlock(q);
            continue;
        }
        q->_rvRunning = 0;
        rv_q_unlock(q);
        [q release];
        return;
    }
}

/* encodeSignalEvent:value: of a command buffer that has not been committed */
static BOOL rv_cb_add_signal(MalumV3DCommandBuffer *cb, id ev, uint64_t value) {
    if (cb->_sigCount == cb->_sigCap) {
        const int cap = cb->_sigCap ? cb->_sigCap * 2 : 16;
        struct rv_cb_signal *n = realloc(cb->_sig, (size_t)cap * sizeof(*n));
        if (!n) return NO;
        cb->_sig = n;
        cb->_sigCap = cap;
    }
    cb->_sig[cb->_sigCount++] = (struct rv_cb_signal){[ev retain], value};
    return YES;
}
static void rv_cb_send_signals(MalumV3DCommandBuffer *cb) {
    for (int i = 0; i < cb->_sigCount; ++i) {
        rv_event_signal((MalumV3DEvent *)cb->_sig[i].ev, cb->_sig[i].value, YES);
        [cb->_sig[i].ev release];
    }
    cb->_sigCount = 0;
}

@implementation MalumV3DCommandBuffer
MALUM_COMMAND_ERRORS("command buffer")
- (void)rvUnsupported:(const char *)m {
    if (_status < 2 && !_rvErr[0]) snprintf(_rvErr, sizeof(_rvErr), "%s", m);
    static int sLogs = 0;
    if (sLogs < 20) {
        ++sLogs;
        malum_public_log(m);
    }
}
- (void)dealloc {
    mfrp_finish(&_renderTicket);
    rv_cb_wait_tfu(self);
    rv_cb_seeds_done(self);
    rv_cb_used_done(self);
    rv_cb_unuse(self);
    free(_rvInUse);
    rv_handlers_free(_scheduled);
    rv_handlers_free(_completed);
    rv_handlers_free(_committed);
    rv_handlers_free(_rvAwait[0]);
    rv_handlers_free(_rvAwait[1]);
    for (int i = 0; i < _sigCount; ++i)
        [_sig[i].ev release];
    free(_sig);
    if (_label) [_label release];
    if (_presentTex) { [_presentTex release]; _presentTex = nil; }
    if (_userDict) { [_userDict release]; _userDict = nil; }
    for (int i = 0; i < _rvDrawableCount; ++i)
        [_rvDrawables[i].drawable release];
    free(_rvDrawables);
    for (int i = 0; i < _rvNops; ++i)
        if (_rvOps[i].obj) [_rvOps[i].obj release];
    free(_rvOps);
    rv_cb_undefer_count(self); /* recorded but never committed */
    if (_rvCompletedGroup) {
        dispatch_release(_rvScheduledGroup);
        dispatch_release(_rvCompletedGroup);
    }
    [_queue release];
    [super dealloc];
}
- (id)userDictionary {
    if (!_userDict) {
        id cls = objc_getClass("NSMutableDictionary");
        if (cls) _userDict = [[cls alloc] init];
    }
    return _userDict;
}
/* MTLCommandBufferErrorOptionEncoderExecutionStatus asks for per-encoder detail in -error; the
 * error here names the failing command itself */
- (NSUInteger)errorOptions {
    return _rvErrorOptions;
}
- (void)setErrorOptions:(NSUInteger)o {
    _rvErrorOptions = o;
}
- (void)pushDebugGroup:(NSString *)s {
    (void)s;
}
- (void)popDebugGroup {
}
/* residency sets: every allocation of this device is in GPU memory while it exists (and the device
 * makes no residency sets: -newResidencySetWithDescriptor:error: is not implemented) */
- (void)useResidencySet:(id)r {
    (void)r;
}
- (void)useResidencySets:(const id *)r count:(NSUInteger)c {
    (void)r;
    (void)c;
}
/* shader logging (os_log in a function) is not translated, so no command buffer has logs: an empty
 * container (it enumerates nothing) */
- (id)logs {
    id cls = objc_getClass("NSArray");
    return cls ? ((id(*)(id, SEL))objc_msgSend)(cls, @selector(array)) : nil;
}
- (id)blitCommandEncoder {
    if (gIsWindowServer) mfrp_desktop_barrier();
    rv_render_barrier(self);
    MALUM_TRACE("blitEnc");
    if (rv_cb_defers(self)) return rv_rec_make(self, 0, nil);
    MalumV3DBlitCommandEncoder *e = [[MalumV3DBlitCommandEncoder alloc] init];
    e->_cb = self;
    return [e autorelease];
}
- (id)blitCommandEncoderWithDescriptor:(id)desc { (void)desc; return [self blitCommandEncoder]; }
- (id)computeCommandEncoder {
    if (rv_cb_defers(self)) return rv_rec_make(self, 1, nil);
    MalumV3DComputeCommandEncoder *e = [[MalumV3DComputeCommandEncoder alloc] init];
    e->_cb = self;
    return [e autorelease];
}
- (id)computeCommandEncoderWithDispatchType:(NSUInteger)dt {
    id e = [self computeCommandEncoder];
    if (e && malum_is_cls(e, "MalumV3DComputeCommandEncoder"))
        ((MalumV3DComputeCommandEncoder *)e)->_dispatchType = dt;
    else if (e)
        rv_rec_set_dispatch_type(e, dt);
    return e;
}
/* the descriptor's dispatch type; its counter sample buffer attachments cannot be set (the device
 * has no counter sets) */
- (id)computeCommandEncoderWithDescriptor:(id)desc {
    const NSUInteger dt = desc && [desc respondsToSelector:@selector(dispatchType)]
                              ? ((NSUInteger(*)(id, SEL))objc_msgSend)(desc, @selector(dispatchType))
                              : 0;
    return [self computeCommandEncoderWithDispatchType:dt];
}
static int gMalumCommitLog = 0;

- (id)parallelRenderCommandEncoderWithDescriptor:(id)desc {
    if (!gDev.isWindowServer) {
        MalumV3DParallelRenderEncoder *p = [[MalumV3DParallelRenderEncoder alloc] init];
        p->_cb = self;
        p->_desc = desc ? [desc copy] : nil; /* Metal copies the pass descriptor */
        p->_tail = [[MalumV3DRecEncoder alloc] init];
        p->_tail->_cb = self;
        p->_tail->_kind = 2;
        return [p autorelease];
    }
    [self rvUnsupported:"parallel render encoding is unavailable in the display compositor"];
    return nil;
}
/* The colour attachments after the first. The first pass of the encoder clears or loads all of them. */
static BOOL rv_ws_more_targets(MalumV3DRenderCommandEncoder *e, id atts) {
    unsigned n = 0;
    char sizes[200];
    size_t at = 0;
    sizes[0] = 0;
    for (unsigned i = 0; i < MFRP_MAX_RTS; ++i) {
        id a = [atts objectAtIndexedSubscript:i];
        id t = a ? rv_msg_o(a, @selector(texture)) : nil;
        if (!t || !malum_is_cls(t, "MalumV3DTexture")) continue;
        const NSUInteger level = rv_msg_u(a, @selector(level), 0);
        MalumV3DTexture *tex = (MalumV3DTexture *)t;
        if (i) {
            if (level && tex->_rvKind == RV_TEX_2D)
                e->_moreTex[i - 1] = [tex rvViewWithPixelFormat:tex->_pixelFormat
                                                    textureType:rv_kind_mtl(tex->_rvKind)
                                                         levels:(NSRange){level, 1}
                                                         slices:(NSRange){0, 1}
                                                        swizzle:RV_SWIZZLE_IDENTITY];
            else
                e->_moreTex[i - 1] = [tex retain];
            if (!e->_moreTex[i - 1]) continue;
            n = i + 1;
        }
        e->_loads[i] = (uint8_t)rv_msg_u(a, @selector(loadAction), 2);
        const MTLClearColor c = [a clearColor];
        e->_clears[i][0] = c.red;
        e->_clears[i][1] = c.green;
        e->_clears[i][2] = c.blue;
        e->_clears[i][3] = c.alpha;
        const int k = snprintf(sizes + at, sizeof(sizes) - at, "%s%lux%lu pf=%lu surface=%u.%lu load=%u",
                               i ? ", " : "", (unsigned long)tex->_width, (unsigned long)tex->_height,
                               (unsigned long)tex->_pixelFormat,
                               tex->_iosurface ? (unsigned)IOSurfaceGetID(tex->_iosurface) : 0u,
                               (unsigned long)tex->_ioPlane, e->_loads[i]);
        if (k > 0 && at + (size_t)k < sizeof(sizes)) at += (size_t)k;
    }
    e->_targets = n;
    static int logs;
    if (n && logs < 6) {
        ++logs;
        rv_ws_air_log("pass with %u colour attachments: %s", n, sizes);
    }
    return n != 0;
}
- (id)renderCommandEncoderWithDescriptor:(id)desc {
    /* applications draw with their own (AIR) render pipelines */
    if (!gDev.isWindowServer) {
        if (rv_cb_defers(self)) return rv_rec_make(self, 2, desc);
        return [[[MalumV3DAppRenderEncoder alloc] initWithCommandBuffer:self device:_device
                                                             descriptor:desc] autorelease];
    }
    MalumV3DRenderCommandEncoder *e = [[MalumV3DRenderCommandEncoder alloc] init];
    e->_cb = self;
    e->_tileW = (uint32_t)rv_msg_u(desc, @selector(tileWidth), 0);
    e->_tileH = (uint32_t)rv_msg_u(desc, @selector(tileHeight), 0);
    if (desc && [desc respondsToSelector:@selector(colorAttachments)]) {
        id atts = [desc colorAttachments];
        id att0 = atts ? [atts objectAtIndexedSubscript:0] : nil;
        if (att0 && [att0 respondsToSelector:@selector(texture)]) {
            id rawTex = [att0 texture];
            malum_assign_retained((id *)&e->_colorTex, rawTex, "MalumV3DTexture");
            if (e->_colorTex && e->_colorTex->_rvTooLarge) {
                [e->_colorTex release];
                e->_colorTex = nil;
            }
            MalumV3DTexture *tex = e->_colorTex;
            /* Metal selects a single image of the attachment. Use the same
             * level view for clears, bounds, alias checks and render output.
             * A blur pyramid reads one level while drawing the next. */
            const NSUInteger level = rv_msg_u(att0, @selector(level), 0);
            if (tex && level && tex->_rvKind == RV_TEX_2D) {
                MalumV3DTexture *image = [tex rvViewWithPixelFormat:tex->_pixelFormat
                                                        textureType:rv_kind_mtl(tex->_rvKind)
                                                             levels:(NSRange){level, 1}
                                                             slices:(NSRange){0, 1}
                                                            swizzle:RV_SWIZZLE_IDENTITY];
                if (!image) {
                    if (!_rvErr[0])
                        snprintf(_rvErr, sizeof(_rvErr), "Invalid render target level %lu",
                                 (unsigned long)level);
                    [e release];
                    return nil;
                }
                [tex release];
                tex = e->_colorTex = image;
            }
            if (rv_ycc_begin(e, rv_msg_u(att0, @selector(loadAction), 2), [att0 clearColor])) {
                e->_yccWrote = e->_loads[0] == 2 && !e->_yccMarked;
                return [e autorelease];
            }
            const int presentRank = malum_present_rank(tex);
            if (malum_frame_trace() && tex && tex->_iosurface) {
                NSUInteger la0 = [att0 respondsToSelector:@selector(loadAction)] ? [att0 loadAction] : 2;
                MALUM_FRAME_APPEND("RT %lux%lu pf=%lu sid=%u load=%lu rank=%d\n", (unsigned long)tex->_width,
                                   (unsigned long)tex->_height, (unsigned long)tex->_pixelFormat,
                                   (unsigned)IOSurfaceGetID(tex->_iosurface), (unsigned long)la0,
                                   presentRank);
            }
            if (presentRank == 0) malum_note_present_reject(tex, "render");
            /* Last display-sized target of the command buffer wins (WindowServer finishes a frame
             * on the display surface); a lower-ranked candidate never replaces a better one. */
            if (presentRank > 0 && presentRank >= _presentRank) {
                if (_presentTex) [_presentTex release];
                _presentTex = [tex retain];
                _presentRank = presentRank;
            }
            MALUM_TRACE("renderEnc tex=%p %lux%lu pf=%lu p=%lu len=%lu io=%p", tex,
                        tex ? (unsigned long)tex->_width : 0UL, tex ? (unsigned long)tex->_height : 0UL,
                        tex ? (unsigned long)tex->_pixelFormat : 0UL, tex ? (unsigned long)tex->_pitch : 0UL,
                        tex ? (unsigned long)tex->_bytesLen : 0UL, tex ? tex->_iosurface : NULL);
            if (tex && tex->_contents && tex->_pitch && tex->_bytesLen) {
                tex->_srcKind |= 8;
                NSUInteger loadAct = [att0 respondsToSelector:@selector(loadAction)] ? [att0 loadAction] : 2;
                MTLClearColor cc = [att0 respondsToSelector:@selector(clearColor)] ? [att0 clearColor] : (MTLClearColor){0.05, 0.08, 0.16, 1.0};
                uint32_t bgra = ((uint32_t)(clamp01((float)cc.alpha) * 255.0f) << 24) |
                                ((uint32_t)(clamp01((float)cc.red)   * 255.0f) << 16) |
                                ((uint32_t)(clamp01((float)cc.green) * 255.0f) << 8)  |
                                ((uint32_t)(clamp01((float)cc.blue)  * 255.0f));
                NSUInteger bpp = malum_bpp(tex->_pixelFormat);
                /* Client 3D Metal apps (MALUM_METAL_APP): open a real batched Hardware V3D 7.1.7 3D pass! */
                if (MALUM_GPU_HAS_V3D_RENDERER && !gIsWindowServer && getenv("MALUM_METAL_APP") &&
                    gDev.hwCtx.initialized && bpp == 4 && (tex->_pitch & 3u) == 0) {
                    uint32_t dstVa = malum_tex_ensure_gpu_va(tex);
                    const MalumRenderTarget target = {
                        .address = dstVa,
                        .handle = tex->_boHandle,
                        .width = tex->_width,
                        .height = tex->_height,
                        .pitch = tex->_pitch,
                        .clear = bgra,
                        .load = loadAct == 1,
                        .depth = true,
                    };
                    if (malum_begin_pass(&gDev.hwCtx, target)) {
                        e->_hwPassActive = YES;
                    }
                }
                const NSUInteger pf = tex->_pixelFormat;
                if (gIsWindowServer && !rv_off_word("targets"))
                    e->_planes = rv_ws_more_targets(e, atts) || pf == 20u || pf == 30u || pf == 60u;
                if (!MALUM_GPU_HAS_COMPOSITOR && gIsWindowServer && !e->_targets &&
                    (loadAct == 2 || loadAct == 0) && rv_tex_ensure_bo(tex) && tex->_boHandle) {
                    e->_targets = 1;
                    e->_loads[0] = (uint8_t)loadAct;
                    e->_clears[0][0] = cc.red;
                    e->_clears[0][1] = cc.green;
                    e->_clears[0][2] = cc.blue;
                    e->_clears[0][3] = cc.alpha;
                }
                if (e->_targets) {
                    /* the clears of all attachments belong to the pass (rv_ws_air_pass_open) */
                } else if (!e->_hwPassActive && loadAct == 2 /* MTLLoadActionClear */) {
                    /* Queued, a GPU clear is a hand-drawn job (rv_gpu_surface waits for it), and
                     * only the CPU fallback below drains the passes. */
                    const BOOL queuedClear = rv_ws_hand_queue();
                    if (!queuedClear) mfrp_draw_barrier();
                    MALUM_TRACE("renderEnc clear bpp=%lu bgra=0x%x", (unsigned long)bpp, bgra);
                    MALUM_SHELL_LOG("renderEnc clear %lux%lu(p%lu,io=%p) bgra=0x%08x",
                                    (unsigned long)tex->_width, (unsigned long)tex->_height,
                                    (unsigned long)tex->_pixelFormat, tex->_iosurface, bgra);
                    if (gIsWindowServer &&
                        rv_gpu_clear(tex, (float)cc.red, (float)cc.green, (float)cc.blue, (float)cc.alpha)) {
                        rv_cs_mark(tex->_contents, 0);
                    } else {
                        if (queuedClear) mfrp_desktop_barrier();
                        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
                        if (bpp == 4 &&
                            (!gDev.useHwBo || !v3d_hw_rcl_clear_bgra(_conn, tex, bgra, &_gpuDurationSec))) {
                            rv_tex_sync_for_cpu(tex);
                            fill_texture(tex, 0, 0, tex->_width, tex->_height, bgra, NO);
                            rv_tex_mark_cpu_wrote(tex);
                            e->_cpuWrote = YES;
                            if (tex == _presentTex) _cpuWrotePresent = YES;
                        } else if (bpp == 8) {
                            rv_tex_sync_for_cpu(tex);
                            fill_texture(tex, 0, 0, tex->_width, tex->_height, bgra, NO);
                            rv_tex_mark_cpu_wrote(tex);
                            e->_cpuWrote = YES;
                            if (tex == _presentTex) _cpuWrotePresent = YES;
                        } else if (bpp != 4) {
                            rv_tex_sync_for_cpu(tex);
                            NSUInteger clen = tex->_height * tex->_pitch;
                            if (clen > tex->_bytesLen) clen = tex->_bytesLen;
                            memset(tex->_contents, 0, clen);
                            rv_tex_mark_cpu_wrote(tex);
                            e->_cpuWrote = YES;
                            if (tex == _presentTex) _cpuWrotePresent = YES;
                        }
                    }
                    MALUM_TRACE("renderEnc clear OK");
                }
            }
        }
    }
    return [e autorelease];
}
- (void)enqueue {
    MALUM_TRACE("cb enqueue");
    if (_status >= 1) return;
    if (_rvCompletedGroup) {
        MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)_queue;
        dispatch_semaphore_wait(q->_rvSlots, ~(uint64_t)0);
        [self retain];
        rv_q_lock(q);
        if (q->_rvTail)
            q->_rvTail->_rvNext = self;
        else
            q->_rvHead = self;
        q->_rvTail = self;
        rv_q_unlock(q);
    }
    _status = 1;
}
/* What Swift's await has to call once the command buffer is scheduled (0) or completed (1). In Apple's command
 * buffer these blocks run after every handler, also one that was added later, and at once, before the method
 * returns, when all handlers have run (measured on an M1, macOS 27.4). An await may start on any thread while
 * another one commits, so the end is noted under the lock that the lists have: no block is lost in between.
 * The two methods are from Pectin (github.com/Cosmo/pectin, 5584d00a) by Jeff Geerling, MIT. */
static rv_lock_t gRvAwaitLock;
static void rv_cb_await(MalumV3DCommandBuffer *cb, id block, int completed) {
    if (!block) return;
    os_unfair_lock_lock(&gRvAwaitLock);
    const BOOL over = cb->_rvAwaitOver[completed];
    if (!over) rv_handlers_add(&cb->_rvAwait[completed], block);
    os_unfair_lock_unlock(&gRvAwaitLock);
    if (over) malum_invoke_block1(block, cb);
}
static void rv_cb_await_over(MalumV3DCommandBuffer *cb, int completed) { /* its handlers have run */
    os_unfair_lock_lock(&gRvAwaitLock);
    cb->_rvAwaitOver[completed] = YES;
    const struct rv_handlers waiting = rv_handlers_take(&cb->_rvAwait[completed]);
    os_unfair_lock_unlock(&gRvAwaitLock);
    rv_handlers_run(waiting, cb, malum_invoke_block1);
}
- (void)addScheduledHandler:(void (^)(id))block {
    MALUM_TRACE("cb addSched blk=%p st=%lu", block, (unsigned long)_status);
    if (!block) return;
    while (__atomic_load_n(&_status, __ATOMIC_ACQUIRE) < 3 && rv_overlap_job_runs(&_rvOverlap))
        usleep(100u);
    if (__atomic_load_n(&_status, __ATOMIC_ACQUIRE) >= 3) {
        malum_invoke_block1((id)block, self);
        return;
    }
    rv_handlers_add(&_scheduled, (id)block);
}
- (void)addCompletedHandler:(void (^)(id))block {
    MALUM_TRACE("cb addDone blk=%p st=%lu", block, (unsigned long)_status);
    if (!block) return;
    while (rv_overlap_before_completed(&_rvOverlap, t_rvOverlapHandlers == self))
        usleep(100u); /* committed, its GPU job or scheduled handlers still run */
    if (__atomic_load_n(&_status, __ATOMIC_ACQUIRE) >= 4) {
        malum_invoke_block1((id)block, self);
        return;
    }
    rv_handlers_add(&_completed, (id)block);
}
- (void)addCommittedHandler:(void (^)(id))block {
    if (!block) return;
    if (gIsWindowServer) {
        [self addCompletedHandler:block];
        return;
    }
    /* applications: runs when the command buffer is committed (status Committed) */
    if (_status >= 2) {
        malum_invoke_block1((id)block, self);
        return;
    }
    rv_handlers_add(&_committed, (id)block);
}
- (void)encodeSignalEvent:(id)ev value:(uint64_t)val {
    /* the compositor's events are signalled at -commit */
    if (_status < 2)
        rv_encode_barrier(self);
    else
        rv_render_barrier(self);
    MALUM_TRACE("cb sigEv ev=%p val=%llu", ev, (unsigned long long)val);
    if (ev && strcmp(object_getClassName(ev), "MalumV3DEvent") == 0 && _status < 2 && rv_cb_defers(self)) {
        /* in order with the recorded work (it may be waited for later in this command buffer) */
        rv_cb_add_op(self, RV_OP_SIGNAL, ev, val);
        return;
    }
    if (ev && strcmp(object_getClassName(ev), "MalumV3DEvent") == 0) {
        /* Clients (QuartzCore's buffer pools) recycle memory once the event reaches the value; it
         * must not be signalled before this command buffer has executed (commit). */
        if (_status < 2 && rv_cb_add_signal(self, ev, val)) return;
        /* committed already, or out of memory: a late client is better off than one that waits forever */
        rv_render_barrier(self);
        rv_event_signal((MalumV3DEvent *)ev, val, YES);
    }
}
/* The work of a command buffer runs while it is encoded (each encoder at -endEncoding), so a wait
 * whose value has been reached costs nothing. An application's wait for a value not reached yet
 * makes the command buffer record the rest of its work, which runs after -commit once the event
 * gets there (deferred execution, see MalumV3DRecEncoder); blocking here instead would
 * dead-lock the common pattern "encode wait, commit, signal from the CPU later". WindowServer
 * never defers (its compositor presents at -commit): an unreached wait is reported there. */
- (void)encodeWaitForEvent:(id)ev value:(uint64_t)val {
    [self encodeWaitForEvent:ev value:val timeout:0];
}
/* The same wait with a time limit in milliseconds (the selector the iOS Simulator's Metal host
 * replays waits with; it has no public header, the unit is taken to be milliseconds): when the
 * value has not been reached by then, the work after the wait runs anyway. 0 waits without a
 * limit, like -encodeWaitForEvent:value:. */
- (void)encodeWaitForEvent:(id)ev value:(uint64_t)val timeout:(uint32_t)timeoutMs {
    rv_encode_barrier(self);
    MALUM_TRACE("cb waitEv ev=%p val=%llu timeout=%u", ev, (unsigned long long)val, timeoutMs);
    if (!ev || strcmp(object_getClassName(ev), "MalumV3DEvent") != 0) return;
    const uint64_t cur = rv_event_value((MalumV3DEvent *)ev);
    if (!gIsWindowServer && _status < 2 && (cur < val || rv_cb_defers(self))) {
        if (cur < val) rv_cb_set_defer(self);
        if (_rvDefer) {
            if (cur < val && gRvDeferLogs < 16) {
                ++gRvDeferLogs;
                char b[200];
                snprintf(b, sizeof(b),
                         "encodeWaitForEvent: value %llu not reached (event at %llu): the work after it "
                         "runs after -commit, once the event gets there",
                         (unsigned long long)val, (unsigned long long)cur);
                malum_public_log(b);
            }
            if (rv_cb_add_op(self, RV_OP_WAIT, ev, val))
                self->_rvOps[self->_rvNops - 1].timeoutMs = timeoutMs;
            return;
        }
    }
    if (cur >= val) return;
    static int sLogs = 0;
    if (sLogs < 16) {
        ++sLogs;
        char b[200];
        snprintf(b, sizeof(b),
                 "encodeWaitForEvent: value %llu not reached (event at %llu): the work after it "
                 "runs without waiting (encoders execute as they are encoded)",
                 (unsigned long long)val, (unsigned long long)cur);
        malum_public_log(b);
    }
}
/* -presentDrawable: and variants. Apple's command buffer presents the drawable (CAMetalDrawable
 * -presentWithOptions:, which calls -present) once the command buffer is scheduled (host check:
 * host-verify/present_probe). Here the work of an application command buffer has run when it is
 * committed, so the drawables are presented at commit, after status Scheduled, through the public
 * MTLDrawable methods (-present, -presentAtTime:, -presentAfterMinimumDuration:).
 * WindowServer presents its framebuffer itself (_presentTex); its behaviour is unchanged. */
static void rv_present_drawable(id d, int mode, double t) {
    SEL sel = mode == 1   ? @selector(presentAtTime:)
              : mode == 2 ? @selector(presentAfterMinimumDuration:)
                          : @selector(present);
    if (!d || ![d respondsToSelector:sel]) {
        static int sLogs = 0;
        if (sLogs < 8) {
            ++sLogs;
            char b[160];
            snprintf(b, sizeof(b), "presentDrawable: %s does not respond to %s: not presented",
                     d ? object_getClassName(d) : "nil", sel_getName(sel));
            malum_public_log(b);
        }
        return;
    }
    if (mode == 1)
        [d presentAtTime:t];
    else if (mode == 2)
        [d presentAfterMinimumDuration:t];
    else
        [d present];
}
static void rv_cb_add_drawable(MalumV3DCommandBuffer *cb, id d, int mode, double t) {
    MALUM_TRACE("cb present d=%p mode=%d", d, mode);
    if (gIsWindowServer || !d) return;
    if (cb->_status >= 3) {
        rv_present_drawable(d, mode, t);
        return;
    } /* already scheduled */
    if (cb->_rvDrawableCount == cb->_rvDrawableCap) {
        cb->_rvDrawableCap = cb->_rvDrawableCap ? 2 * cb->_rvDrawableCap : 4;
        cb->_rvDrawables = realloc(cb->_rvDrawables, (size_t)cb->_rvDrawableCap * sizeof(*cb->_rvDrawables));
        if (!cb->_rvDrawables) __builtin_trap();
    }
    cb->_rvDrawables[cb->_rvDrawableCount++] = (struct rv_drawable){[d retain], t, mode};
}
/* The command buffer is scheduled and its work has run. The drawables are presented even when that failed
 * (status Error), as Apple's command buffer presents at scheduling time, before it knows. */
static int rv_cb_present(MalumV3DCommandBuffer *cb) {
    const int n = cb->_rvDrawableCount;
    cb->_rvDrawableCount = 0;
    for (int i = 0; i < n; ++i) {
        const struct rv_drawable p = cb->_rvDrawables[i];
        rv_present_drawable(p.drawable, p.mode, p.time);
        [p.drawable release];
    }
    return n;
}
- (void)presentDrawable:(id)drawable {
    rv_cb_add_drawable(self, drawable, 0, 0.0);
}
- (void)presentDrawable:(id)drawable atTime:(double)t {
    rv_cb_add_drawable(self, drawable, 1, t);
}
- (void)presentDrawable:(id)drawable afterMinimumDuration:(double)d {
    rv_cb_add_drawable(self, drawable, 2, d);
}
- (void)commitAndWaitUntilSubmitted { [self commit]; }
#define RV_DEFER_MAX 256
static id gDeferCb[RV_DEFER_MAX], gDeferBlk[RV_DEFER_MAX];
static int gDeferN = 0;
static void malum_defer_done(id cb, id blk) {
    if (gDeferN >= RV_DEFER_MAX) {
        malum_invoke_block1(blk, cb);
        [blk release];
        return;
    }
    gDeferCb[gDeferN] = [cb retain];
    gDeferBlk[gDeferN] = blk;
    ++gDeferN;
}
static void malum_flush_deferred_done(void) {
    int n = gDeferN;
    id cbs[RV_DEFER_MAX], blks[RV_DEFER_MAX];
    for (int i = 0; i < n; ++i) {
        cbs[i] = gDeferCb[i];
        blks[i] = gDeferBlk[i];
    }
    gDeferN = 0;
    for (int i = 0; i < n; ++i) {
        malum_invoke_block1(blks[i], cbs[i]);
        [blks[i] release];
        [cbs[i] release];
    }
}
static MalumV3DTexture *malum_create_present_stage(MalumV3DMTLDevice *dev, uint32_t w, uint32_t h) {
    if (!gDev.conn || !w || !h) return nil;
    NSUInteger pitch = (((NSUInteger)w * 4u) + 63u) & ~63UL;
    NSUInteger bytes = pitch * (NSUInteger)h;
    uint64_t out3[3] = {0, 0, 0};
    if (malum_bo_create(gDev.conn, bytes, out3) != KERN_SUCCESS || !out3[0] || !out3[1]) return nil;
    mach_vm_address_t addr = 0;
    mach_vm_size_t sz = 0;
    if (malum_bo_map(gDev.conn, (uint32_t)out3[0], &addr, &sz) != KERN_SUCCESS || !addr) {
        malum_bo_free(gDev.conn, out3[0]);
        return nil;
    }
    MalumV3DTexture *tex = [[MalumV3DTexture alloc] init];
    tex->_device = dev;
    tex->_conn = gDev.conn;
    tex->_width = w;
    tex->_height = h;
    tex->_pitch = pitch;
    tex->_pixelFormat = 80u;
    tex->_bytesLen = bytes;
    tex->_boHandle = (uint32_t)out3[0];
    tex->_gpuVa = (uint32_t)out3[1];
    tex->_ownedBoMap = addr;
    tex->_contents = (void *)(uintptr_t)addr;
    return tex;
}

static MalumV3DTexture *malum_present_stage_bo(MalumV3DMTLDevice *dev, uint32_t w, uint32_t h) {
    static MalumV3DTexture *gStage = nil;
    if (gStage && gStage->_width == w && gStage->_height == h && gStage->_boHandle && gStage->_gpuVa)
        return gStage;
    [gStage release];
    gStage = malum_create_present_stage(dev, w, h);
    return gStage;
}

// Storage for the actual CA swap surfaces. Each display may have several
// surfaces in flight, including during a reconfiguration.
extern void os_unfair_lock_lock(void *lock);
extern void os_unfair_lock_unlock(void *lock);
static uint32_t gScanoutStagesLock;

/* The conversion goes straight into the back buffer of the surface's display (V3D user-client selector 21)
 * and the swap only flips to it, instead of into a stage that the swap then copies (8 MB, 5.7 ms per frame at
 * 1080p). No texture: use the stage. That is for a surface whose display is not known yet or that both displays
 * show, a scaled surface, an older kernel, or the word "directdisplay" in /private/tmp/malum_off. */
static void malum_follow(MalumDisplay *display, BOOL sizeMismatch);
static kern_return_t rv_direct_call(uint64_t op, uint32_t sid, uint64_t a, uint64_t b, uint64_t c,
                                    uint64_t *out) {
    const uint64_t in[5] = {op, sid, a, b, c};
    uint32_t n = out ? 4u : 0u;
    return IOConnectCallScalarMethod(gDev.conn, MALUM_DIRECT_SCANOUT, in, 5u, out, out ? &n : NULL);
}
struct rv_direct {
    MalumV3DTexture *texture;
    MalumDisplay *display;
    int buffer, lost;
    uint32_t white;
};
static struct rv_direct rv_direct_target(MalumV3DMTLDevice *dev, uint32_t sid, uint32_t w, uint32_t h) {
    static MalumV3DTexture *textures[2][MALUM_DISPLAY_BUFFERS];
    static double retry[2];
    /* 3: any of the kernel's scanout buffers (three- and four-buffer scanout); 0: buffers 0 and 1 only, for
     * a kernel that does not know operation 3 */
    static uint64_t acquireOp = 3;
    /* a kernel that does not know operation 4: only its single display can be drawn to directly */
    static BOOL oneDisplay;
    struct rv_direct none = {.white = gDisplay.mode.white};
    uint64_t out[4] = {0};
    if (rv_off_word("directdisplay")) return none;
    if (!oneDisplay && rv_direct_call(4, sid, 0, 0, 0, out) != KERN_SUCCESS) {
        oneDisplay = YES;
        out[0] = 0;
    }
    const BOOL known = out[0] < 2u;
    const unsigned which = known ? (unsigned)out[0] : 0;
    MalumDisplay *display = which ? &gSecondDisplay : &gDisplay;
    malum_follow(display, w != display->mode.width || h != display->mode.height);
    const MalumDisplayMode mode = display->mode;
    none.white = mode.white;
    const double now = rv_host_seconds();
    if (!known || now < retry[which] || w != mode.width || h != mode.height || (mode.pitch & 3u) ||
        mode.pitch < w * 4u || !display->cpu[0])
        return none;
    const uint64_t in[6] = {acquireOp, sid, w, h, mode.pitch, which};
    uint32_t n = 4;
    kern_return_t kr = oneDisplay
                           ? rv_direct_call(acquireOp, sid, w, h, mode.pitch, out)
                           : IOConnectCallScalarMethod(gDev.conn, MALUM_DIRECT_SCANOUT, in, 6u, out, &n);
    if (kr == (kern_return_t)0xe00002c2 && acquireOp == 3) { /* kIOReturnBadArgument: an older kernel */
        acquireOp = 0;
        MALUM_PRESENT_LOG("direct to display: kernel hands out two buffers only");
        kr = rv_direct_call(acquireOp, sid, w, h, mode.pitch, out);
    }
    if (kr != KERN_SUCCESS) {
        if (kr != (kern_return_t)0xe00002d5) retry[which] = now + 1.0; /* kIOReturnBusy: only this frame */
        return none;
    }
    none.lost = (out[0] & 0x100u) != 0; /* a job failed: no telling what the buffers hold */
    const uint32_t white = display->mode.white = none.white = (uint32_t)(out[0] >> 16);
    out[0] &= 0xffu;
    if (out[0] >= MALUM_DISPLAY_BUFFERS) {
        rv_direct_call(2, sid, out[0], 0, which, NULL);
        retry[which] = now + 1.0;
        return none;
    }
    const int i = (int)out[0];
    const uint64_t bytes = (uint64_t)mode.pitch * h;
    malum_display_plane(display, gDev.conn, (unsigned)i);
    uint8_t *cpu = display->cpu[i];
    MalumV3DTexture **slot = &textures[which][i];
    if (!*slot) *slot = [[MalumV3DTexture alloc] init];
    MalumV3DTexture *t = *slot;
    if (out[2] != bytes || !out[1] || !out[3] || !cpu || !t) {
        rv_direct_call(2, sid, out[0], 0, which, NULL);
        retry[which] = now + 1.0;
        return none;
    }
    const NSUInteger format = white ? 94u : 80u;
    if (MALUM_GPU_HAS_COMPOSITOR && t->_boHandle &&
        (t->_boHandle != (uint32_t)out[3] || t->_pixelFormat != format))
        mfws_onepass_forget(t->_boHandle);
    t->_device = dev;
    t->_conn = gDev.conn;
    t->_width = w;
    t->_height = h;
    t->_pitch = mode.pitch;
    t->_pixelFormat = format;
    t->_hdrWhite = (float)white;
    t->_bytesLen = (NSUInteger)bytes;
    t->_boHandle = (uint32_t)out[3];
    t->_gpuVa = (uint32_t)out[1];
    t->_contents = cpu;
    t->_iosurface = NULL;
    t->_parentBuf = nil;
    t->_cpuDirty = 0;
    t->_gpuNeedsCpuSync = 0;
    return (struct rv_direct){t, display, i, none.lost, white};
}

/* overlap: the commit that draws a finished desktop picture does not wait for the GPU. The kernel flips to
 * the picture when its job is done, and this queue then completes the command buffer (status, completed handlers), so
 * WindowServer gives a window's or video's picture back no earlier than before. Word "overlap" in malum_off: waits. */
extern MalumDispatchQueue dispatch_queue_create(const char *label, void *attr);
struct rv_overlap {
    MalumV3DCommandBuffer *cb;
    uint64_t seq;
    struct rv_handlers done;
};
static _Thread_local const void *t_rvOverlapHandlers; /* whose completed handlers this thread runs */
static void rv_overlap_handlers(void *ctx) {
    struct rv_overlap *o = ctx;
    t_rvOverlapHandlers = o->cb;
    rv_handlers_run(o->done, o->cb, malum_invoke_block1);
    t_rvOverlapHandlers = NULL;
}
static void rv_overlap_finish(void *ctx) {
    if (!MALUM_GPU_HAS_COMPOSITOR) return;
    struct rv_overlap *o = ctx;
    const int ok = mfws_wait_job(o->seq);
    @autoreleasepool {
        MalumV3DCommandBuffer *cb = o->cb;
        static int sBad = 0;
        rv_render_barrier(cb); /* the passes folded into its jobs, which have run */
        rv_cb_unuse(cb);
        if (!ok) {
            if (!cb->_rvErr[0])
                snprintf(cb->_rvErr, sizeof(cb->_rvErr), "Display job %llu did not complete successfully",
                         (unsigned long long)o->seq);
            if (sBad < 8) {
                ++sBad;
                MALUM_PRESENT_LOG("overlap: GPU job %llu failed", (unsigned long long)o->seq);
            }
        }
        __atomic_store_n(&cb->_status, (NSUInteger)(cb->_rvErr[0] ? 5 : 4), __ATOMIC_RELEASE);
        rv_overlap_complete(&cb->_rvOverlap, rv_overlap_handlers, o);
        rv_cb_await_over(cb, 1);
        [cb release];
    }
    free(o);
}
static MalumDispatchQueue rv_overlap_queue(void) {
    static MalumDispatchQueue q; /* only the committing thread gets here, under gScanoutStagesLock */
    if (!q) q = dispatch_queue_create("com.malum.MalumV3DMetal.overlap", NULL);
    return q;
}

/* Stage-2 double-buffered async -commit overlap for non-WindowServer applications:
 * Allows -commit to return immediately while V3D executes frame N, overlapping CPU frame N+1
 * draw encoding with GPU frame N execution. Backpressure caps in-flight committed frames at 2.
 * Set MALUM_SYNC_COMMIT=1 (or "overlap" in malum_off) to force synchronous -commit. */
#define RV_APP_OVERLAP_MAX 2
static rv_lock_t gAppOverlapInitLock;
static MalumDispatchQueue gAppOverlapQueue;
static void *gAppOverlapSem;
static int gAppOverlapInFlight;
static _Thread_local int t_rvAppOverlapThread;

struct rv_app_overlap {
    MalumV3DCommandBuffer *cb;
    struct rv_handlers scheduled;
    struct rv_handlers completed;
    struct rv_handlers lateCompleted;
    int tookSlot;
};

static int rv_app_sync_commit(void) {
    static int sSync = -1;
    int v = __atomic_load_n(&sSync, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *e = getenv("MALUM_SYNC_COMMIT");
        v = (e && e[0] && e[0] != '0') ? 1 : 0;
        __atomic_store_n(&sSync, v, __ATOMIC_RELAXED);
    }
    return v || rv_off_word("overlap");
}

static MalumDispatchQueue rv_app_overlap_init(void **outSem) {
    os_unfair_lock_lock(&gAppOverlapInitLock);
    if (!gAppOverlapQueue)
        gAppOverlapQueue = dispatch_queue_create("com.malum.MalumV3DMetal.app_overlap", NULL);
    if (!gAppOverlapSem) gAppOverlapSem = dispatch_semaphore_create((intptr_t)RV_APP_OVERLAP_MAX);
    MalumDispatchQueue q = gAppOverlapQueue;
    if (outSem) *outSem = gAppOverlapSem;
    os_unfair_lock_unlock(&gAppOverlapInitLock);
    return q;
}

static void rv_app_overlap_drain(void) {
    if (t_rvAppOverlapThread) return;
    while (__atomic_load_n(&gAppOverlapInFlight, __ATOMIC_ACQUIRE) > 0)
        usleep(100u);
}

static void rv_app_overlap_render_barrier(void *ctx) {
    struct rv_app_overlap *o = ctx;
    rv_render_barrier(o->cb);
}

static void rv_app_overlap_send_signals(void *ctx) {
    struct rv_app_overlap *o = ctx;
    rv_cb_send_signals(o->cb);
}

static void rv_app_overlap_mark_scheduled(void *ctx) {
    struct rv_app_overlap *o = ctx;
    __atomic_store_n(&o->cb->_status, (NSUInteger)3, __ATOMIC_RELEASE);
}

static void rv_app_overlap_present(void *ctx) {
    struct rv_app_overlap *o = ctx;
    if (rv_cb_present(o->cb) && MALUM_GRAPHICS_DIAGNOSTICS) mfcs_perf_take(NULL);
}

static void rv_app_overlap_scheduled(void *ctx) {
    struct rv_app_overlap *o = ctx;
    const void *prev = t_rvOverlapHandlers;
    t_rvOverlapHandlers = o->cb;
    rv_handlers_run(o->scheduled, o->cb, malum_invoke_block1);
    rv_cb_await_over(o->cb, 0);
    t_rvOverlapHandlers = prev;
}

static void rv_app_overlap_unuse(void *ctx) {
    struct rv_app_overlap *o = ctx;
    rv_cb_unuse(o->cb);
}

static void rv_app_overlap_take_late_completed(void *ctx) {
    struct rv_app_overlap *o = ctx;
    o->lateCompleted = rv_handlers_take(&o->cb->_completed);
}

static void rv_app_overlap_mark_completed(void *ctx) {
    struct rv_app_overlap *o = ctx;
    __atomic_store_n(&o->cb->_status, (NSUInteger)(o->cb->_rvErr[0] ? 5 : 4), __ATOMIC_RELEASE);
}

static void rv_app_overlap_release_slot(void *ctx) {
    struct rv_app_overlap *o = ctx;
    /* Release backpressure slot after GPU completion, drawable present, scheduled handlers,
     * and rv_cb_unuse, before completed handlers run, so a handler committing cannot deadlock. */
    __atomic_sub_fetch(&gAppOverlapInFlight, 1, __ATOMIC_RELEASE);
    if (o->tookSlot && gAppOverlapSem) dispatch_semaphore_signal(gAppOverlapSem);
}

static void rv_app_overlap_handlers(void *ctx) {
    struct rv_app_overlap *o = ctx;
    const void *prev = t_rvOverlapHandlers;
    t_rvOverlapHandlers = o->cb;
    rv_handlers_run(o->completed, o->cb, malum_invoke_block1);
    rv_handlers_run(o->lateCompleted, o->cb, malum_invoke_block1);
    t_rvOverlapHandlers = prev;
}

static void rv_app_overlap_await_completed(void *ctx) {
    struct rv_app_overlap *o = ctx;
    rv_cb_await_over(o->cb, 1);
}

static void rv_app_overlap_finish(void *ctx) {
    struct rv_app_overlap *o = ctx;
    MalumV3DCommandBuffer *cb = o->cb;
    static const struct rv_overlap_app_ops kOps = {
        .render_barrier = rv_app_overlap_render_barrier,
        .send_signals = rv_app_overlap_send_signals,
        .mark_scheduled = rv_app_overlap_mark_scheduled,
        .present = rv_app_overlap_present,
        .run_scheduled = rv_app_overlap_scheduled,
        .unuse = rv_app_overlap_unuse,
        .take_late_completed = rv_app_overlap_take_late_completed,
        .mark_completed = rv_app_overlap_mark_completed,
        .release_slot = rv_app_overlap_release_slot,
        .run_completed = rv_app_overlap_handlers,
        .await_completed = rv_app_overlap_await_completed,
    };
    t_rvAppOverlapThread = 1;
    @autoreleasepool {
        rv_overlap_run_app_finish(&cb->_rvOverlap, &kOps, o);
        [cb release];
    }
    t_rvAppOverlapThread = 0;
    free(o);
}

static void malum_stage_dual_scanout(MalumV3DMTLDevice *device, MalumV3DTexture *source, BOOL mayOverlap,
                                     uint64_t *job) {
    if (!MALUM_GPU_HAS_COMPOSITOR) return;
    if (!source || !source->_iosurface || source->_pixelFormat != 115u || source->_width > 4096u ||
        source->_height > 2160u || malum_surface_kind(source) != 1)
        return;
    const uint32_t sid = IOSurfaceGetID(source->_iosurface);
    const uint32_t width = (uint32_t)source->_width, height = (uint32_t)source->_height;
    if (!sid || !width || !height) return;
    // Convert RGhA at surface size. The framebuffer that receives the swap
    // owns the output timing and scaling. BGRA needs no Metal conversion.
    os_unfair_lock_lock(&gScanoutStagesLock);
    struct Stage {
        uint32_t sid, take;
        uint64_t lastUse;
        MalumV3DTexture *texture;
    };
    static struct Stage stages[12];
    static uint64_t sequence;
    struct Stage *slot = &stages[0];
    int fresh = 0; /* the stage holds no conversion of the surface the damage record can patch */
    /* bufage: a buffer that holds an older conversion (take) of the surface gets what changed since then;
     * with "bufage" in malum_off only the last conversion is patched, as before */
    const unsigned ages = rv_off_word("bufage") ? 1u : RV_SD_AGES;
    uint32_t held = 0; /* the take the stage holds */
    struct Conversion {
        MalumDisplayMode mode;
        uint32_t sid, handle, va, take, white;
    };
    static struct Conversion
        history[2][MALUM_DISPLAY_BUFFERS]; /* the last conversion into each display's scanout buffers */
    static uint32_t lastSource; // diagnostic comparison only, under gScanoutStagesLock
    int otherSlot = 0, remapped = 0;
    struct Conversion next = {0};
    const uint64_t acquireStart = rv_uptime_ns();
    const struct rv_direct target = rv_direct_target(device, sid, width, height);
    MalumV3DTexture *direct = target.texture;
    const int directIndex = direct ? target.buffer : -1, lost = target.lost;
    const unsigned which = direct ? target.display->index : 0;
    const uint64_t acquireTime = rv_uptime_ns() - acquireStart;
    if (lost || !direct) memset(history, 0, sizeof(history));
    if (direct) {
        next = (struct Conversion){target.display->mode, sid, direct->_boHandle,
                                   direct->_gpuVa,       0u,  target.white};
        const struct Conversion prev = history[which][directIndex];
        for (int b = 0; b < MALUM_DISPLAY_BUFFERS; ++b)
            if (b != directIndex && history[which][b].sid == sid) otherSlot = 1;
        remapped = prev.handle != next.handle || prev.va != next.va || prev.white != target.white ||
                   !malum_same_mode(prev.mode, next.mode);
        fresh = prev.sid != sid || remapped;
        held = fresh ? 0 : prev.take;
        // Consume the selected buffer: only a successful handoff can establish the
        // next reusable conversion. Other buffers that hold the surface keep their
        // older takes (bufage); patching only the last take consumes them too.
        history[which][directIndex].sid = 0;
        for (unsigned b = 0; ages == 1u && b < 2 * MALUM_DISPLAY_BUFFERS; ++b) {
            struct Conversion *c = &history[b / MALUM_DISPLAY_BUFFERS][b % MALUM_DISPLAY_BUFFERS];
            if (c->sid == sid) c->sid = 0;
        }
    }
    if (direct) {
        for (unsigned i = 0; i < sizeof(stages) / sizeof(stages[0]); ++i) {
            if (stages[i].sid != sid || !stages[i].texture) continue;
            mfws_onepass_forget(stages[i].texture->_boHandle);
            [stages[i].texture release];
            stages[i] = (struct Stage){0};
        }
    } else {
        for (unsigned i = 0; i < sizeof(stages) / sizeof(stages[0]); ++i) {
            if (stages[i].sid == sid) {
                slot = &stages[i];
                break;
            }
            if (stages[i].lastUse < slot->lastUse) slot = &stages[i];
        }
        if (slot->sid != sid || !slot->texture || slot->texture->_width != width ||
            slot->texture->_height != height || slot->texture->_hdrWhite != (float)target.white) {
            if (slot->texture) mfws_onepass_forget(slot->texture->_boHandle);
            [slot->texture release];
            slot->texture = malum_create_present_stage(device, width, height);
            if (slot->texture && target.white) {
                slot->texture->_pixelFormat = 94u;
                slot->texture->_hdrWhite = (float)target.white;
            }
            slot->sid = sid;
            slot->take = 0;
            fresh = 1;
        }
        held = slot->take;
        slot->lastUse = ++sequence;
    }
    MalumV3DTexture *stage = direct ? direct : slot->texture;
    if (stage) {
        int rects[RV_SD_MAX_RECTS][4];
        uint32_t take = 0;
        int nrects =
            rv_sd_take(sid, width, height, IOSurfaceGetSeed(source->_iosurface), held, ages, rects, &take);
        if (rv_off_word("stagedamage")) nrects = -1;
        next.take = take;
        if (!direct) slot->take = 0; /* until this conversion is in */
        int converted;
        /* onepass: in the job that is still open, or (0) as its own job */
        const bool fused = !fresh && !target.white && rv_gpu_onepass(source, stage, rects, nrects);
        mfcs_perf_scanout(acquireTime, direct ? directIndex : -1, fresh, nrects < 0, fused, lastSource == sid,
                          otherSlot, lost, remapped);
        {
            uint64_t px = (uint64_t)width * height;
            if (nrects >= 0) {
                px = 0;
                for (int i = 0; i < nrects; ++i)
                    px += (uint64_t)(rects[i][2] - rects[i][0]) * (uint64_t)(rects[i][3] - rects[i][1]);
            }
            mfws_count_conversion(px, nrects < 0 ? px : 0);
        }
        lastSource = sid;
        if (fused) {
            converted = 1;
        } else {
            /* convflush: the conversion job is queued behind everything that drew the surface
             * (rv_gpu_surface waits only where cache maintenance could race), so the frame's
             * work is only submitted here, not waited for. "convflush" in malum_off: wait. */
            if (direct && mayOverlap && rv_ws_hand_queue() && !rv_off_word("convflush"))
                mfws_submit_pending();
            else
                mfws_flush();
            if (nrects >= 0) {
                converted = rv_gpu_copy_rects(source, stage, rects, nrects);
            } else {
                const float rect[4] = {0, 0, (float)(width - 1), (float)(height - 1)};
                (void)rv_gpu_clear(stage, 0.0f, 0.0f, 0.0f, 1.0f);
                converted = rv_gpu_copy_quad(source, stage, 0, 0, (int)width, (int)height, 0.0f, 0.0f,
                                             (float)width, (float)height, rect, 1);
            }
        }
        if (converted) {
            const uint64_t seq = direct && mayOverlap && !rv_off_word("overlap") && rv_overlap_queue()
                                     ? mfws_submit_nowait()
                                     : 0;
            if (!seq) mfws_flush();
            if (!target.white) rv_gpu_onepass_pair(source, stage);
            if (!direct) slot->take = take;
            if (direct) {
                const kern_return_t rc = rv_direct_call(1, sid, (uint64_t)directIndex, seq, which, NULL);
                if (seq && rc != KERN_SUCCESS)
                    mfws_flush();
                else
                    *job = seq;
                if (rc == KERN_SUCCESS) history[which][directIndex] = next;
                static uint32_t sDirect = 0;
                if (rc != KERN_SUCCESS || sDirect < 4u) {
                    if (sDirect < 40u) ++sDirect;
                    if (sDirect < 40u)
                        MALUM_PRESENT_LOG(
                            "direct to display %u: surface=%u buffer=%d %ux%u whole=%d job=%llu rc=0x%x",
                            which, sid, directIndex, width, height, fresh, (unsigned long long)seq, rc);
                }
                os_unfair_lock_unlock(&gScanoutStagesLock);
                return;
            }
            const uint64_t args[3] = {sid, stage->_boHandle, stage->_pitch};
            const kern_return_t rc =
                IOConnectCallScalarMethod(gDev.conn, MALUM_REGISTER_SCANOUT_CONVERSION, args, 3u, NULL, NULL);
            static uint32_t sLogW = 0, sLogH = 0;
            if (rc != KERN_SUCCESS || sequence <= 8u || width != sLogW || height != sLogH) {
                sLogW = width;
                sLogH = height;
                MALUM_PRESENT_LOG("dual scanout %ux%u surface=%u -> BGRA BO=%u pitch=%u rc=0x%x", width,
                                  height, sid, stage->_boHandle, stage->_pitch, rc);
            }
        } else {
            mfws_onepass_forget(stage->_boHandle);
            if (direct)
                rv_direct_call(2, sid, (uint64_t)directIndex, 0, which, NULL);
            else
                [slot->texture release];
            if (!direct) *slot = (struct Stage){0}; /* the next conversion finds a fresh stage */
            MALUM_PRESENT_LOG("dual scanout GPU conversion failed for surface=%u (%ux%u)", sid, width,
                              height);
        }
    }
    os_unfair_lock_unlock(&gScanoutStagesLock);
}

/* Persistent non-owning texture wrappers around the kernel HVS scanout buffers
 * (0xFB00 .. 0xFB03). Never released with a live _boHandle so MalumV3DTexture -dealloc
 * never calls DESTROY_BO on the kernel-owned scanout BOs. */
static MalumV3DTexture *malum_scanout_texture(MalumV3DMTLDevice *dev, int idx, uint32_t va, uint32_t handle,
                                              uint8_t *cpu) {
    static MalumV3DTexture *gScanTex[MALUM_DISPLAY_BUFFERS];
    if (idx < 0 || idx >= MALUM_DISPLAY_BUFFERS || !va || !handle || !cpu || !gDev.conn ||
        !gDisplay.mode.width || !gDisplay.mode.height || (gDisplay.mode.pitch & 3u) != 0 ||
        gDisplay.mode.pitch < gDisplay.mode.width * 4u)
        return nil;
    NSUInteger bytes = (NSUInteger)gDisplay.mode.pitch * (NSUInteger)gDisplay.mode.height;
    if (gDisplay.mode.size && bytes > gDisplay.mode.size) return nil;
    MalumV3DTexture *tex = gScanTex[idx];
    if (!tex) {
        tex = [[MalumV3DTexture alloc] init];
        if (!tex) return nil;
        gScanTex[idx] = tex;
    }
    tex->_device = dev;
    tex->_conn = gDev.conn;
    tex->_width = gDisplay.mode.width;
    tex->_height = gDisplay.mode.height;
    tex->_pitch = gDisplay.mode.pitch;
    tex->_pixelFormat = 80u;
    tex->_bytesLen = bytes;
    tex->_boHandle = handle;
    tex->_gpuVa = va;
    tex->_contents = cpu;
    tex->_iosurface = NULL;
    tex->_parentBuf = nil;
    tex->_cpuDirty = 0;
    tex->_gpuNeedsCpuSync = 0;
    return tex;
}
/* Tear-free scanout. The kernel display driver keeps two to four framebuffers and flips between them on
 * the HVS6 display list at the start of a frame (V3D user-client selectors 16 SCANOUT_ACQUIRE and
 * 17 SCANOUT_FLIP). A present renders the whole frame into a buffer that is not scanned out and
 * then flips to it; SCANOUT_ACQUIRE hands out a buffer the display does not read (with two buffers it
 * waits for the previous flip to be taken over), so the buffer being written is never on screen. Without the kernel support (or with
 * /private/tmp/malum_off containing "flip") the single framebuffer is written in place as before.
 * MALUM_SCANOUT_HELD: another client owns the display, so this frame is not shown. */
enum { MALUM_SCANOUT_HELD = -2 };
static int malum_scanout_acquire(uint32_t *outVa, uint8_t **outCpu, uint32_t *outHandle) {
    if (outHandle) *outHandle = 0u;
    if (gDisplay.flipState < 0 || !gDev.conn || !gDisplay.gpuVa) return -1;
    if (rv_off("flip")) return -1;
    /* us: a flip is normally taken over within one frame; then the buffers this process can map. An older
     * kernel takes only the timeout (kIOReturnBadArgument) and hands out buffers 0 and 1. */
    static uint32_t inputs = 2;
    const uint64_t in[2] = {50000, MALUM_DISPLAY_BUFFERS};
    uint64_t out[5] = {0, 0, 0, 0, 0};
    uint32_t oc = 5;
    kern_return_t kr = IOConnectCallScalarMethod(gDev.conn, MALUM_ACQUIRE_SCANOUT, in, inputs, out, &oc);
    if (kr == (kern_return_t)0xe00002c2 && inputs == 2) {
        inputs = 1;
        oc = 5;
        kr = IOConnectCallScalarMethod(gDev.conn, MALUM_ACQUIRE_SCANOUT, in, inputs, out, &oc);
    }
    const int before = gDisplay.flipState;
    const bool wasHeld = gDisplay.held;
    const MalumScanout answer =
        malum_scanout_result(&gDisplay, kr,
                             oc >= 4 && out[0] < MALUM_DISPLAY_BUFFERS && out[1] &&
                                 out[2] >= (uint64_t)gDisplay.mode.pitch * gDisplay.mode.height);
    if (gDisplay.held != wasHeld)
        MALUM_PRESENT_LOG("display %s", wasHeld ? "given back" : "held by another client: frames wait");
    if (answer == MalumScanoutHeld) return MALUM_SCANOUT_HELD;
    if (answer == MalumScanoutSingle) {
        MALUM_PRESENT_LOG("two-buffer scanout %s (kr=0x%x idx=%llu va=0x%llx size=%llu): single framebuffer",
                          before == 1 ? "stopped" : "not available", (unsigned)kr, (unsigned long long)out[0],
                          (unsigned long long)out[1], (unsigned long long)out[2]);
        return -1;
    }
    malum_display_plane(&gDisplay, gDev.conn, (unsigned)out[0]);
    const uint32_t handle = (oc >= 5 && out[4]) ? (uint32_t)out[4] : (out[0] == 0u ? gDisplay.handle : 0u);
    if (before == 0)
        MALUM_PRESENT_LOG("two-buffer scanout on: back=%llu front=%llu va=0x%llx h=%u cpu1=%p",
                          (unsigned long long)out[0], (unsigned long long)out[3], (unsigned long long)out[1],
                          handle, gDisplay.cpu[1]);
    *outVa = (uint32_t)out[1];
    *outCpu = gDisplay.cpu[out[0]];
    if (outHandle) *outHandle = handle;
    return (int)out[0];
}

// Only WindowServer tracks live HDMI changes. A size mismatch shortens the polling interval.
static void malum_follow(MalumDisplay *display, BOOL sizeMismatch) {
    if (!gDev.isWindowServer || !gDev.conn) return;
    const double now = rv_host_seconds();
    if (now < display->nextCheck) return;
    display->nextCheck = now + (sizeMismatch ? 0.25 : 1.0);
    const MalumDisplayMode before = display->mode;
    switch (malum_refresh_display(display, gDev.conn)) {
    case MalumDisplayCurrent:
        break;
    case MalumDisplayRetry:
        MALUM_PRESENT_LOG("Display mapping unavailable or changing, will retry");
        break;
    case MalumDisplayReplaced:
        MALUM_PRESENT_LOG("Display %ux%u -> %ux%u, generation %llu, pitch=%u gpuVa=0x%x", before.width,
                          before.height, display->mode.width, display->mode.height,
                          (unsigned long long)display->mode.generation, display->mode.pitch, display->gpuVa);
        break;
    }
}
static void malum_fb_follow(BOOL sizeMismatch) {
    malum_follow(&gDisplay, sizeMismatch);
}

static int64_t malum_scanout_flip(int idx) {
    uint64_t in = (uint64_t)idx, out[1] = {0};
    uint32_t oc = 1;
    kern_return_t kr = IOConnectCallScalarMethod(gDev.conn, MALUM_FLIP_SCANOUT, &in, 1, out, &oc);
    if (kr == KERN_SUCCESS) {
        if (++gDev.flips <= 3)
            MALUM_PRESENT_LOG("flip #%llu -> buffer %d (frame %llu)", (unsigned long long)gDev.flips, idx,
                              (unsigned long long)out[0]);
        return oc ? (int64_t)out[0] : -1;
    } else if (kr ==
               (kern_return_t)0xe00002c7) { /* kIOReturnUnsupported: the kernel went back to one buffer */
        MALUM_PRESENT_LOG("flip to buffer %d refused (unsupported): single framebuffer", idx);
        gDisplay.flipState = -1;
    } else {
        static int sFlipErrs = 0;
        if (sFlipErrs++ < 8)
            MALUM_PRESENT_LOG("flip to buffer %d failed kr=0x%x (frame dropped)", idx, (unsigned)kr);
    }
    return -1;
}

static inline void malum_present_fit_rect(NSUInteger srcW, NSUInteger srcH, uint32_t fbW, uint32_t fbH,
                                          uint32_t *outX, uint32_t *outY, uint32_t *outW, uint32_t *outH) {
    uint32_t dx = 0u, dy = 0u, dw = fbW, dh = fbH;
    if (srcW && srcH && fbW && fbH) {
        uint64_t lhs = (uint64_t)srcW * (uint64_t)fbH;
        uint64_t rhs = (uint64_t)srcH * (uint64_t)fbW;
        if (lhs < rhs) {
            /* Narrower than physical FB (e.g. 4:3, 5:4, 16:10 on 16:9): centered pillarbox */
            dw = (uint32_t)((lhs + (uint64_t)(srcH >> 1)) / (uint64_t)srcH);
            if (dw < 1u) dw = 1u;
            if (dw > fbW) dw = fbW;
            dx = (fbW - dw) >> 1;
        } else if (lhs > rhs) {
            /* Wider than physical FB: centered letterbox */
            dh = (uint32_t)((rhs + (uint64_t)(srcW >> 1)) / (uint64_t)srcW);
            if (dh < 1u) dh = 1u;
            if (dh > fbH) dh = fbH;
            dy = (fbH - dh) >> 1;
        }
    }
    *outX = dx;
    *outY = dy;
    *outW = dw;
    *outH = dh;
}
/* Sample the opt-in flag between presents, with an independent budget for each capture. */
static int malum_present_timing_fd(void) {
    if (!MALUM_GRAPHICS_DIAGNOSTICS) return -1;
    static unsigned polls, lines;
    static int logFd = -1;
    if ((polls++ & 15u) == 0) {
        int flagFd = open("/private/tmp/malum_present_timing", 0);
        if (flagFd >= 0) {
            close(flagFd);
            if (logFd < 0) {
                logFd = open("/private/tmp/malum_present_timing.log", 0x0209, 0644);
                lines = 0;
            }
        } else if (logFd >= 0) {
            close(logFd);
            logFd = -1;
        }
    }
    if (logFd < 0 || lines >= 1024) return -1;
    ++lines;
    return logFd;
}

- (void)commit {
    /* The scanout converter may read another import of the same IOSurface. It joins the compositor's open
     * job, so the passes folded into that job are finished after it is queued. */
    const BOOL queue = rv_ws_commit_queue() && gDev.displayDirectedSwaps && _presentTex && !_cpuWrotePresent;
    const BOOL folded = queue || (gIsWindowServer && __atomic_load_n(&_renderTicket.held, __ATOMIC_ACQUIRE));
    malum_gpu_batch_commit(&_renderTicket);
    const BOOL appAsync = !gIsWindowServer && !t_rvAppOverlapThread && !rv_app_sync_commit() &&
                          !rv_cb_defers(self) && !_cpuWrotePresent && !gDisplay.cpu[0] &&
                          (__atomic_load_n(&_renderTicket.outstanding, __ATOMIC_ACQUIRE) != 0 ||
                           __atomic_load_n(&_renderTicket.kept, __ATOMIC_ACQUIRE) != 0);
    if (appAsync) {
        /* Stage-2 async -commit: kick off any passmerge-kept passes now without stalling;
         * rv_app_overlap_finish will retire the ticket, present drawables, and run handlers. */
        if (MALUM_GPU_HAS_PASS_MERGE) mfrp_flush_kept(&_renderTicket);
    } else if (queue) {
        /* rv_render_barrier: below, or once the display's job has run (rv_overlap_finish) */
    } else if (folded) {
        mfrp_draw_barrier();
    } else {
        if (gIsWindowServer) mfrp_desktop_barrier();
        rv_render_barrier(self);
    }
    if (!gIsWindowServer) rv_merge_log();
    if (!gIsWindowServer && rv_cb_defers(self)) {
        [self rvCommitDeferred];
        return;
    }
    if (gDev.displayDirectedSwaps && _cpuWrotePresent && _presentTex) {
        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
        (void)malum_tex_ensure_gpu_va(_presentTex);
        if (_presentTex->_boHandle) malum_bo_sync(gDev.conn, _presentTex->_boHandle);
    }
    if (malum_scanout_mapped() && gDev.isWindowServer && !gDev.displayDirectedSwaps)
        malum_fb_follow(_presentTex && (_presentTex->_width != gDisplay.mode.width ||
                                        _presentTex->_height != gDisplay.mode.height));
    // With two outputs, IOMobileFramebuffer SwapSubmit carries the
    // authoritative IOSurface and display ID and performs the hardware flip.
    BOOL doPresent = (malum_scanout_mapped() && !gDev.displayDirectedSwaps && gDisplay.cpu[0] &&
                      _presentTex && _presentTex->_contents && _presentTex->_width && _presentTex->_height);
    if (doPresent) {
        static uint64_t gLastHighRankTick = 0;
        static NSUInteger gPendR1W = 0, gPendR1H = 0;
        static int gPendR1Count = 0;
        uint64_t nowTick = mach_absolute_time();
        if (_presentRank >= 2) {
            gLastHighRankTick = nowTick;
            gPendR1Count = 0;
        } else {
            /* Standard-mode fallback (Rank 1): require 2 consecutive frames of the same mode
             * (or >50ms since the last Rank >= 2 native frame) so a stray 1-frame offscreen CB
             * during native 1920x1080 compositing can never flash over the screen. */
            if (_presentTex->_width == gPendR1W && _presentTex->_height == gPendR1H) {
                if (gPendR1Count < 4) ++gPendR1Count;
            } else {
                gPendR1W = _presentTex->_width;
                gPendR1H = _presentTex->_height;
                gPendR1Count = 1;
            }
            if (gPendR1Count < 2 && gLastHighRankTick && (nowTick - gLastHighRankTick) <= 2700000ULL)
                doPresent = NO;
        }
    }
    const int timingFd = gIsWindowServer && doPresent ? malum_present_timing_fd() : -1;
    uint32_t fitX = 0u, fitY = 0u, fitW = gDisplay.mode.width, fitH = gDisplay.mode.height;
    if (doPresent)
        malum_present_fit_rect(_presentTex->_width, _presentTex->_height, gDisplay.mode.width,
                               gDisplay.mode.height, &fitX, &fitY, &fitW, &fitH);
    /* Acquire the tear-free scanout backbuffer before encoding the format-conversion/scale pass
     * so we can render directly into the HVS backbuffer and eliminate the 5.7 ms scanout TFU copy. */
    uint32_t scanVa = gDisplay.gpuVa;
    uint8_t *scanCpu = gDisplay.cpu[0];
    uint32_t scanHandle = gDisplay.handle;
    const double timingAcquire = timingFd >= 0 ? rv_host_seconds() : 0.0;
    const int scanIdx =
        (doPresent && gIsWindowServer) ? malum_scanout_acquire(&scanVa, &scanCpu, &scanHandle) : -1;
    const double timingAcquired = timingFd >= 0 ? rv_host_seconds() : 0.0;
    /* not shown: the next commit brings a newer picture and asks again */
    const BOOL held = scanIdx == MALUM_SCANOUT_HELD;
    if (held) doPresent = NO;
    int directPresented = 0;
    MalumV3DTexture *gpuStage = nil;
    if (MALUM_GPU_HAS_COMPOSITOR && doPresent && gDisplay.gpuVa && mfws_enabled() &&
        (gDisplay.mode.pitch & 3u) == 0) {
        NSUInteger ppf = _presentTex->_pixelFormat;
        BOOL sameSize =
            (_presentTex->_width == gDisplay.mode.width && _presentTex->_height == gDisplay.mode.height);
        BOOL canGpuSrc = (ppf == 80u || ppf == 81u || ppf == 115u || ppf == 70u || ppf == 71u ||
                          ppf == 554u || ppf == 555u || ppf == 550u || ppf == 551u);
        if (canGpuSrc && (!sameSize || (ppf != 80u && ppf != 81u))) {
            if (_cpuWrotePresent) {
                if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
                (void)malum_tex_ensure_gpu_va(_presentTex);
                if (_presentTex->_boHandle) malum_bo_sync(gDev.conn, _presentTex->_boHandle);
            }
            MalumV3DTexture *directTex =
                (scanIdx >= 0 && !rv_off("directscanout"))
                    ? malum_scanout_texture(_device, scanIdx, scanVa, scanHandle, scanCpu)
                    : nil;
            MalumV3DTexture *dst =
                directTex ? directTex
                          : malum_present_stage_bo(_device, gDisplay.mode.width, gDisplay.mode.height);
            if (dst) {
                /* Unconditional free V3D TLB hardware clear (MF_LOAD_CLEAR): avoids loading 8.3 MB of
                 * stale backbuffer pixels from DRAM and clears letterbox/pillarbox bars in the same pass. */
                (void)rv_gpu_clear(dst, 0.0f, 0.0f, 0.0f, 1.0f);
                float rc[4];
                int copyEdge;
                if (sameSize) {
                    rc[0] = 0.0f;
                    rc[1] = 0.0f;
                    rc[2] = (float)(_presentTex->_width - 1u);
                    rc[3] = (float)(_presentTex->_height - 1u);
                    copyEdge = 1; /* exact 1:1 integer texel copy */
                } else {
                    /* V3D hardware bilinear scaling (mode 4): clamp to valid texel centers [0.5, dim-0.5] */
                    rc[0] = 0.5f;
                    rc[1] = 0.5f;
                    rc[2] = (float)_presentTex->_width - 0.5f;
                    rc[3] = (float)_presentTex->_height - 0.5f;
                    copyEdge = 4;
                }
                if (rv_gpu_copy_quad(_presentTex, dst, (int)fitX, (int)fitY, (int)fitW, (int)fitH, 0.0f, 0.0f,
                                     (float)_presentTex->_width, (float)_presentTex->_height, rc, copyEdge)) {
                    if (dst == directTex)
                        directPresented = 1;
                    else
                        gpuStage = dst;
                }
            }
        }
    }
    const double timingBeforeFinalFlush = timingFd >= 0 ? rv_host_seconds() : 0.0;
    /* the conversion may join the open job (onepass), so it comes before the flush */
    uint64_t overlapJob = 0;
    if (gDev.displayDirectedSwaps)
        malum_stage_dual_scanout(_device, _presentTex,
                                 gIsWindowServer && !_sigCount && !_rvDrawableCount && timingFd < 0,
                                 &overlapJob);
    if (!overlapJob) {
        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
        if (folded) rv_render_barrier(self);
        if (!malum_scanout_mapped() && gIsWindowServer && _presentTex)
            malum_scanout_publish(gDev.conn, _presentTex, _rvErr[0] != 0);
    }
    if (gDev.displayDirectedSwaps) {
        /* The IOMFB route bypasses doPresent. Count one CA framebuffer
         * per staging commit, excluding captures and offscreen work. */
        if (gIsWindowServer && _presentTex && _presentTex->_iosurface &&
            malum_surface_kind(_presentTex) == 1) {
            mfcs_perf_take(NULL);
            rv_ws_wait_frame();
        }
    } else if (held) {
        mfcs_perf_take(NULL);
        rv_ws_wait_frame();
    }
    const double timingFlushed = timingFd >= 0 ? rv_host_seconds() : 0.0;
    [self retain];
    if (!gIsWindowServer) {
        /* applications: MTLCommandBufferStatusCommitted, then the committed handlers. The work
         * itself ran in encode order on the encoders (synchronous V3D jobs), so the command
         * buffer then goes Scheduled -> Completed (or Error) below. */
        if (_status < 2) _status = 2;
        rv_handlers_run(rv_handlers_take(&_committed), self, malum_invoke_block1);
        if (_gpuStart == 0.0) _gpuStart = _gpuEnd = rv_host_seconds();
    }
    int logIdx = (gMalumCommitLog < 8) ? ++gMalumCommitLog : 0;
    const struct rv_handlers scheduled = rv_handlers_take(&_scheduled),
                             completed = rv_handlers_take(&_completed);
    if (logIdx) {
        char tmp[128];
        snprintf(tmp, sizeof(tmp), "commit #%d start sched=%d done=%d", logIdx, scheduled.n, completed.n);
        malum_public_log(tmp);
    }
    if (appAsync) {
        void *sem = NULL;
        MalumDispatchQueue aq = rv_app_overlap_init(&sem);
        struct rv_app_overlap *ao = aq ? calloc(1, sizeof(*ao)) : NULL;
        if (ao) {
            int took = 0;
            if (!t_rvAppOverlapThread && sem) {
                dispatch_semaphore_wait(sem, ~(uint64_t)0);
                took = 1;
            }
            __atomic_add_fetch(&gAppOverlapInFlight, 1, __ATOMIC_RELEASE);
            ao->cb = [self retain];
            ao->scheduled = scheduled;
            ao->completed = completed;
            ao->tookSlot = took;
            rv_overlap_begin(&_rvOverlap);
            dispatch_async_f(aq, ao, rv_app_overlap_finish);
            [self release];
            return;
        }
        rv_render_barrier(self);
        rv_app_overlap_drain();
    } else if (!gIsWindowServer) {
        /* Keep strict FIFO ordering for presents, events, and handlers behind earlier async commits. */
        rv_app_overlap_drain();
    }
    static NSUInteger gLastPresentNz = (NSUInteger)-1;
    static int gPresentLogs = 0;
    if (doPresent) {
        ++gMalumPresentSeq;
        const uint64_t presT0Ns = MALUM_GRAPHICS_DIAGNOSTICS && gIsWindowServer ? rv_uptime_ns() : 0ULL;
        int tfuPresented = 0;
        bool tfuAttempted = false;
        uint64_t tfuDurationUs = 0;
        uint32_t tfuOutputCount = 1;
        MalumV3DTexture *tfuSrc = NULL;
        const double timingCopyStart = timingFd >= 0 ? rv_host_seconds() : 0.0;
        if (MALUM_GPU_HAS_TFU && !directPresented) {
            if (gpuStage) tfuSrc = gpuStage;
            if (!tfuSrc && (_presentTex->_pixelFormat == 80u || _presentTex->_pixelFormat == 81u))
                tfuSrc = _presentTex;
            if (gDisplay.gpuVa && tfuSrc && tfuSrc->_width == gDisplay.mode.width &&
                tfuSrc->_height == gDisplay.mode.height && (tfuSrc->_pitch & 3u) == 0 &&
                (gDisplay.mode.pitch & 3u) == 0) {
                uint32_t srcVa = malum_tex_ensure_gpu_va(tfuSrc);
                if (srcVa) {
                    /* Skip 8.3 MB CPU DCache clean+invalidate when 100% of draws ran on V3D GPU (mfws_flush already synced). */
                    if (tfuSrc == _presentTex && _cpuWrotePresent && tfuSrc->_boHandle)
                        malum_bo_sync(gDev.conn, tfuSrc->_boHandle);
                    MalumTfuJob tfu;
                    memset(&tfu, 0, sizeof(tfu));
                    tfu.iia = srcVa;
                    tfu.iis = (uint32_t)(tfuSrc->_pitch >> 2);
                    tfu.ioa = scanVa;
                    tfu.ios = (gDisplay.mode.height << 16) | gDisplay.mode.width;
                    tfu.ioc = (gDisplay.mode.pitch >> 2) << 16;
                    tfu.icfg = (101u << 16);
                    tfuAttempted = true;
                    if (IOConnectCallMethod(gDev.conn, MALUM_SUBMIT_TFU, NULL, 0, &tfu, sizeof(tfu),
                                            &tfuDurationUs, &tfuOutputCount, NULL, NULL) == KERN_SUCCESS) {
                        _gpuDurationSec += (double)tfuDurationUs / 1e6;
                        tfuPresented = (tfuSrc != _presentTex) ? 2 : 1;
                    }
                }
            }
        }
        int cpuPresented = 0;
        if (!directPresented && !tfuPresented && scanCpu) {
            /* letterbox bars are cleared once per buffer and fit rectangle */
            static uint32_t gCpuFit[MALUM_DISPLAY_BUFFERS][4];
            uint32_t *cf = gCpuFit[scanIdx > 0 ? scanIdx : 0];
            if ((fitX != 0u || fitY != 0u || fitW != gDisplay.mode.width || fitH != gDisplay.mode.height) &&
                (fitX != cf[0] || fitY != cf[1] || fitW != cf[2] || fitH != cf[3])) {
                size_t clrLen = (size_t)gDisplay.mode.height * (size_t)gDisplay.mode.pitch;
                if (clrLen > gDisplay.mode.size) clrLen = gDisplay.mode.size;
                memset(scanCpu, 0, clrLen);
            }
            cf[0] = fitX;
            cf[1] = fitY;
            cf[2] = fitW;
            cf[3] = fitH;
            cpuPresented = 1;
            rv_tex_sync_for_cpu(_presentTex);
            const MalumBitmap target = {
                scanCpu, gDisplay.mode.pitch, gDisplay.mode.size, gDisplay.mode.width, gDisplay.mode.height,
                80};
            composite_texture(target, _presentTex, (MalumLayer){fitX, fitY, fitW, fitH},
                              (MalumClip){0, 0, gDisplay.mode.width, gDisplay.mode.height}, false);
        }
        /* Direct RCL / TFU job has completed (mfws_flush / SUBMIT_TFU is synchronous) or CPU stores are issued:
         * show the new frame from the next display frame start on */
        const double timingCopied = timingFd >= 0 ? rv_host_seconds() : 0.0;
        int64_t flipFrame = -1;
        if (scanIdx >= 0 && (directPresented || tfuPresented || cpuPresented)) {
            __sync_synchronize();
            flipFrame = malum_scanout_flip(scanIdx);
        }
        if (gIsWindowServer) rv_ws_wait_frame();
        if (gIsWindowServer && !MALUM_GRAPHICS_DIAGNOSTICS) mfcs_perf_take(NULL);
        if (gIsWindowServer && MALUM_GRAPHICS_DIAGNOSTICS) {
            const uint64_t presUs = presT0Ns ? (rv_uptime_ns() - presT0Ns) / 1000ULL : 0ULL;
            struct mfcs_perf_frame pf;
            mfcs_perf_take(&pf);
            const uint64_t totalUs = pf.csd_us + pf.shadow_tfu_us + pf.mfrp_us + pf.mfws_us + presUs;
            static int gPerfFd = -1;
            static size_t gPerfBytes = 0;
            static unsigned gPerfPolls = 0;
            static int gPerfResetArmed = 1;
            if ((gPerfPolls++ & 15u) == 0u) {
                int rfd = open("/private/tmp/malum_perf_reset", 0);
                if (rfd >= 0) {
                    close(rfd);
                    if (gPerfResetArmed) {
                        if (gPerfFd >= 0) {
                            close(gPerfFd);
                            gPerfFd = -1;
                        }
                        gPerfBytes = 0;
                        gPerfResetArmed = 0;
                    }
                } else {
                    gPerfResetArmed = 1;
                }
            }
            if (totalUs > 15000ULL || (gMalumPresentSeq % 120) == 0) {
                if (gPerfBytes < 65536u) {
                    if (gPerfFd < 0) gPerfFd = open("/private/tmp/malum_perf.log", 0x0601, 0644);
                    if (gPerfFd >= 0) {
                        char pl[384];
                        int pn = snprintf(
                            pl, sizeof(pl),
                            "f#%d tot=%llu csd=%llu(%u top=%s:%llu) sh=%llu(h=%u m=%u) mfrp=%llu(%u) "
                            "mfws=%llu(%u) sync=%llu(b=%llu sk=%llu) pres=%llu\n",
                            gMalumPresentSeq, (unsigned long long)totalUs, (unsigned long long)pf.csd_us,
                            pf.csd_count, pf.csd_top_name[0] ? pf.csd_top_name : "-",
                            (unsigned long long)pf.csd_top_us, (unsigned long long)pf.shadow_tfu_us,
                            pf.shadow_hits, pf.shadow_misses, (unsigned long long)pf.mfrp_us, pf.mfrp_passes,
                            (unsigned long long)pf.mfws_us, pf.mfws_flushes, (unsigned long long)pf.sync_us,
                            (unsigned long long)pf.sync_bytes, (unsigned long long)pf.sync_skipped_bytes,
                            (unsigned long long)presUs);
                        if (pn > 0 && (size_t)pn < sizeof(pl) && gPerfBytes + (size_t)pn <= 65536u) {
                            (void)write(gPerfFd, pl, (size_t)pn);
                            gPerfBytes += (size_t)pn;
                        } else {
                            gPerfBytes = 65536u;
                        }
                    }
                }
            }
        }
        if (timingFd >= 0) {
            const double timingFlipped = rv_host_seconds();
            const unsigned sid = _presentTex->_iosurface ? IOSurfaceGetID(_presentTex->_iosurface) : 0u;
            const bool hasTfuDuration = tfuPresented != 0 && tfuOutputCount != 0;
            const char *tfuStatus = !tfuAttempted    ? "unused"
                                    : !tfuPresented  ? "failed"
                                    : hasTfuDuration ? "ok"
                                                     : "unreported";
            const char *pathName = directPresented     ? "direct"
                                   : tfuPresented == 2 ? "gpu+tfu"
                                   : tfuPresented      ? "tfu"
                                   : cpuPresented      ? "cpu"
                                                       : "none";
            char line[384];
            int n = snprintf(line, sizeof(line),
                             "present=%d sid=%u draws=%u buffer=%d hvs=%lld path=%s flush_us=%.0f "
                             "acquire_us=%.0f copy_us=%.0f flip_us=%.0f"
                             " stage_us=%.0f final_flush_us=%.0f tfu=%s tfu_us=%llu arm_ack_us=%.0f\n",
                             gMalumPresentSeq, sid, gRvStatDraws, scanIdx, (long long)flipFrame, pathName,
                             (timingFlushed - timingAcquired) * 1e6, (timingAcquired - timingAcquire) * 1e6,
                             (timingCopied - timingCopyStart) * 1e6, (timingFlipped - timingCopied) * 1e6,
                             (timingBeforeFinalFlush - timingAcquired) * 1e6,
                             (timingFlushed - timingBeforeFinalFlush) * 1e6, tfuStatus,
                             hasTfuDuration ? (unsigned long long)tfuDurationUs : 0ULL,
                             flipFrame >= 0 ? timingFlipped * 1e6 : -1.0);
            if (n > 0 && (size_t)n < sizeof(line)) (void)write(timingFd, line, (size_t)n);
        }
        NSUInteger pNz = 0;
        int sampledNz = 0;
        {
            static uint32_t gSeenPresSid[16];
            static int gSeenPresCount = 0;
            static NSUInteger gLastPresW = 0, gLastPresH = 0;
            uint32_t sid = _presentTex->_iosurface ? IOSurfaceGetID(_presentTex->_iosurface) : 0u;
            int isNew = 1;
            for (int k = 0; k < gSeenPresCount; ++k)
                if (gSeenPresSid[k] == sid) {
                    isNew = 0;
                    break;
                }
            if (isNew && gSeenPresCount < 16) gSeenPresSid[gSeenPresCount++] = sid;
            int sizeChanged = (_presentTex->_width != gLastPresW || _presentTex->_height != gLastPresH);
            gLastPresW = _presentTex->_width;
            gLastPresH = _presentTex->_height;
            if (gMalumPresentSeq <= 8 || (gMalumPresentSeq % 600) == 0 || isNew || sizeChanged) {
                rv_tex_sync_for_cpu(_presentTex);
                pNz = malum_sample_nz(_presentTex);
                sampledNz = 1;
                MALUM_PRESENT_LOG(
                    "present #%d %lux%lu pf=%lu sid=%u%s rank=%d via=%s fit=%u,%u+%ux%u nz=%lu -> fb %ux%u",
                    gMalumPresentSeq, (unsigned long)_presentTex->_width, (unsigned long)_presentTex->_height,
                    (unsigned long)_presentTex->_pixelFormat, (unsigned)sid, isNew ? "(new)" : "",
                    _presentRank,
                    directPresented ? "direct"
                                    : (tfuPresented == 2 ? "gpu+tfu" : (tfuPresented == 1 ? "tfu" : "cpu")),
                    fitX, fitY, fitW, fitH, (unsigned long)pNz, gDisplay.mode.width, gDisplay.mode.height);
            }
        }
        if (malum_frame_trace() && frame_log.length) {
            int fd = open("/private/tmp/malum_ws_desk.log", MALUM_LOG_REPLACE, 0644);
            if (fd >= 0) {
                (void)write(fd, frame_log.text, frame_log.length);
                close(fd);
            }
            frame_log.length = 0;
        }
        if (gIsWindowServer) {
            /* Exact-composition statistics since the previous present. */
            static uint32_t sRvStatSeq = 0;
            static int sBusyLogs = 0;
            ++sRvStatSeq;
            int busy = (gRvStatDraws > 4 || gRvSkipCount > 0) && sBusyLogs < 300;
            if (busy && sRvStatSeq > 20) ++sBusyLogs;
            if (sRvStatSeq <= 20 || (sRvStatSeq % 120) == 0 || busy || rv_trace_on()) {
                static struct MalumTimebase sTb;
                if (!sTb.denom) {
                    mach_timebase_info(&sTb);
                    if (!sTb.denom) {
                        sTb.numer = 1;
                        sTb.denom = 1;
                    }
                }
                double ms = (double)gRvStatTicks * (double)sTb.numer / (double)sTb.denom / 1e6;
                static uint64_t sPrevPresentTick = 0;
                const uint64_t nowTick = mach_absolute_time();
                double gapMs = sPrevPresentTick ? (double)(nowTick - sPrevPresentTick) * (double)sTb.numer /
                                                      (double)sTb.denom / 1e6
                                                : 0.0;
                RV_LOG("frame present#%d sid=%u(%s) rank=%d gap=%.1fms draws=%u tris=%u px=%llu skipped=%u "
                       "legacy=%u cpu=%.2fms",
                       gMalumPresentSeq,
                       _presentTex->_iosurface ? (unsigned)IOSurfaceGetID(_presentTex->_iosurface) : 0u,
                       _presentTex->_rvSurfKind == 1 || _presentTex->_rvSurfKind == 4
                           ? _presentTex->_rvSurfName
                           : "-",
                       _presentRank, gapMs, gRvStatDraws, gRvStatTris, (unsigned long long)gRvStatPixels,
                       gRvStatSkips, gRvStatLegacy, ms);
                sPrevPresentTick = nowTick;
                for (int i = 0; i < gRvSkipCount; ++i)
                    RV_LOG("  skipped %s x%u on %ux%u", gRvSkipTab[i].name, gRvSkipTab[i].n,
                           (unsigned)gRvSkipTab[i].w, (unsigned)gRvSkipTab[i].h);
            }
            gRvSkipCount = 0;
            gRvStatDraws = gRvStatTris = gRvStatSkips = gRvStatLegacy = 0;
            gRvStatPixels = gRvStatTicks = 0;
        }
        static int sDumpPpm = -1;
        if (sDumpPpm < 0) sDumpPpm = getenv("MALUM_DUMP_PPM") ? 1 : 0;
        if (sDumpPpm && gIsWindowServer &&
            (gMalumPresentSeq == 30 || gMalumPresentSeq == 120 ||
             (gMalumPresentSeq >= 300 && (gMalumPresentSeq % 300) == 0))) {
            /* Capture exact 16:9 1280x720 bilinear-filtered screenshot from native 1920x1080 _presentTex */
            uint32_t outW = (_presentTex->_width >= 1280) ? 1280u : (uint32_t)_presentTex->_width;
            uint32_t outH = (_presentTex->_height >= 720) ? 720u  : (uint32_t)_presentTex->_height;
            dump_texture_rgb("/private/tmp/malum_fb.ppm", _presentTex, outW, outH);
        }
        if (gPresentLogs < 24) {
            if (!sampledNz) {
                pNz = malum_sample_nz(_presentTex);
                sampledNz = 1;
            }
            if (logIdx || pNz != gLastPresentNz) {
                gLastPresentNz = pNz;
                ++gPresentLogs;
                char tmp[144];
                snprintf(tmp, sizeof(tmp), "FB_PRESENT #%d %lux%lu(pf=%lu,nz=%lu) -> %ux%u", gPresentLogs,
                         (unsigned long)_presentTex->_width, (unsigned long)_presentTex->_height,
                         (unsigned long)_presentTex->_pixelFormat, (unsigned long)pNz, gDisplay.mode.width,
                         gDisplay.mode.height);
                malum_public_log(tmp);
            }
        }
    }
    rv_cb_send_signals(self);
    _status = 3;
    if (rv_cb_present(self) && MALUM_GRAPHICS_DIAGNOSTICS && !gIsWindowServer)
        mfcs_perf_take(NULL); /* one frame of the log */
    rv_handlers_run(scheduled, self, malum_invoke_block1);
    rv_cb_await_over(self, 0);
    static int sDefer = -1;
    if (sDefer < 0) sDefer = getenv("MALUM_DEFER_DONE") ? 1 : 0;
    if (overlapJob) {
        struct rv_overlap *o = calloc(1, sizeof(*o));
        if (o) {
            o->cb = [self retain];
            o->seq = overlapJob;
            o->done = completed;
            rv_overlap_begin(&_rvOverlap);
            dispatch_async_f(rv_overlap_queue(), o, rv_overlap_finish);
            [self release];
            return;
        }
        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
        if (folded) rv_render_barrier(self);
    }
    rv_cb_unuse(self);
    if (sDefer) {
        /* experiment: completion handlers of this command buffer run after the NEXT commit */
        malum_flush_deferred_done();
        for (int i = 0; i < completed.n; ++i)
            malum_defer_done(self, completed.list[i]);
        free(completed.list); /* the blocks are the deferred list's now */
        _status = 4;
    } else {
        _status = _rvErr[0] ? 5 /* MTLCommandBufferStatusError */ : 4;
        rv_handlers_run(completed, self, malum_invoke_block1);
    }
    rv_cb_await_over(self, 1);
    if (logIdx) {
        char tmp[96];
        snprintf(tmp, sizeof(tmp), "commit #%d OK", logIdx);
        malum_public_log(tmp);
    }
    [self release];
}
/* MTLCommandBufferStatusCommitted (2) until a recorded command buffer has run */
- (void)waitUntilScheduled {
    if (_rvScheduledGroup) {
        dispatch_group_wait(_rvScheduledGroup, ~(uint64_t)0);
        return;
    }
    while (rv_overlap_waits_scheduled(&_rvOverlap, t_rvOverlapHandlers == self)) {
        if (gIsWindowServer && __atomic_load_n(&_status, __ATOMIC_ACQUIRE) >= 3) break;
        usleep(100u);
    }
    while (_rvDefer && __atomic_load_n(&_status, __ATOMIC_ACQUIRE) == 2)
        usleep(100u);
}
- (void)waitUntilCompleted {
    if (_rvCompletedGroup) {
        dispatch_group_wait(_rvCompletedGroup, ~(uint64_t)0);
        return;
    }
    while (rv_overlap_waits(&_rvOverlap, t_rvOverlapHandlers == self))
        usleep(100u);
    while (_rvDefer && __atomic_load_n(&_status, __ATOMIC_ACQUIRE) >= 2 &&
           __atomic_load_n(&_status, __ATOMIC_ACQUIRE) < 4)
        usleep(100u);
    malum_flush_deferred_done();
}
/* Swift's "await commandBuffer.scheduled()" and "await commandBuffer.completed()" */
- (void)__waitUntilScheduledAsync:(void (^)(id))block {
    rv_cb_await(self, (id)block, 0);
}
- (void)__waitUntilCompletedAsync:(void (^)(id))block {
    rv_cb_await(self, (id)block, 1);
}
/* -commit of a command buffer that recorded its work: Committed now (committed handlers, and the
 * signals encoded before the recording started, whose work has run), then it is queued and runs
 * in commit order (rv_q_run) */
- (void)rvCommitDeferred {
    if (_status >= 2) return;
    if (_rvCompletedGroup) {
        [self enqueue];
        dispatch_group_enter(_rvScheduledGroup);
        dispatch_group_enter(_rvCompletedGroup);
    }
    __atomic_store_n(&_status, (NSUInteger)2, __ATOMIC_RELEASE);
    rv_handlers_run(rv_handlers_take(&_committed), self, malum_invoke_block1);
    rv_cb_send_signals(self);
    MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)_queue;
    if (_rvCompletedGroup) {
        rv_q_lock(q);
        _rvReady = YES;
        rv_q_unlock(q);
        rv_q_request(q);
        return;
    }
    [self retain]; /* the queue's list holds it until it has run */
    rv_q_lock(q);
    _rvNext = nil;
    if (q->_rvTail)
        q->_rvTail->_rvNext = self;
    else
        q->_rvHead = self;
    q->_rvTail = self;
    rv_q_unlock(q);
    rv_q_run(q);
}
/* the recorded work has run: Scheduled (drawables presented, scheduled handlers), then Completed
 * or Error (completed handlers), as at the end of -commit */
- (void)rvFinishDeferred {
    rv_render_barrier(self);
    rv_cb_undefer_count(self);
    if (_gpuStart == 0.0) _gpuStart = _gpuEnd = rv_host_seconds();
    __atomic_store_n(&_status, (NSUInteger)3, __ATOMIC_RELEASE);
    if (_rvScheduledGroup) dispatch_group_leave(_rvScheduledGroup);
    if (rv_cb_present(self) && MALUM_GRAPHICS_DIAGNOSTICS) mfcs_perf_take(NULL);
    rv_handlers_run(rv_handlers_take(&_scheduled), self, malum_invoke_block1);
    rv_cb_await_over(self, 0);
    const struct rv_handlers completed = rv_handlers_take(&_completed);
    __atomic_store_n(&_status, (NSUInteger)(_rvErr[0] ? 5 : 4), __ATOMIC_RELEASE);
    if (_rvCompletedGroup) dispatch_semaphore_signal(((MalumV3DCommandQueue *)_queue)->_rvSlots);
    rv_handlers_run(completed, self, malum_invoke_block1);
    if (_rvCompletedGroup) dispatch_group_leave(_rvCompletedGroup);
    rv_cb_await_over(self, 1);
}
- (NSUInteger)status {
    return __atomic_load_n(&_status, __ATOMIC_ACQUIRE);
}
/* MTLGPUProtection options the caller set; content protection itself (which keeps the output from
 * unprotected readers) is not something V3D can enforce: only stored and reported back */
- (NSUInteger)protectionOptions {
    return _rvProtection;
}
- (void)setProtectionOptions:(NSUInteger)o {
    _rvProtection = o;
}
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (double)kernelStartTime { return 0.0; }
- (double)kernelEndTime { return _gpuDurationSec; }
- (double)GPUStartTime {
    return gIsWindowServer ? 0.0 : _gpuStart;
}
- (double)GPUEndTime {
    return gIsWindowServer ? _gpuDurationSec : _gpuEnd;
}
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLCommandBuffer") == 0 || strcmp(pn, "MTLCommandBufferSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (id)commandQueue { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (NSError *)error {
    if (!_rvErr[0]) return nil;
    /* MTLCommandBufferErrorDomain, MTLCommandBufferErrorInternal (1) */
    id strCls = objc_getClass("NSString"), dictCls = objc_getClass("NSDictionary"),
       errCls = objc_getClass("NSError");
    if (!strCls || !dictCls || !errCls) return nil;
    id dict = [dictCls dictionaryWithObject:[strCls stringWithUTF8String:_rvErr]
                                     forKey:[strCls stringWithUTF8String:"NSLocalizedDescription"]];
    return [errCls errorWithDomain:[strCls stringWithUTF8String:"MTLCommandBufferErrorDomain"]
                              code:1
                          userInfo:dict];
}
@end
