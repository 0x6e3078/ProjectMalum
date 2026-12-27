/* Encoders that record their calls until the command buffer may run, and parallel render encoders.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* =========================================================================
 * Deferred command buffer execution (applications)
 *
 * The work of an application command buffer normally runs while it is encoded (each encoder at
 * -endEncoding: synchronous V3D jobs). That cannot honour -encodeWaitForEvent:value: for a value
 * the event has not reached yet: the work after the wait may only start once the event gets there,
 * which is usually after -commit (the CPU or another command buffer signals it). From such a wait
 * on, the command buffer records its work instead: every encoder it hands out is a
 * MalumV3DRecEncoder, which keeps each call as an NSInvocation (with copies of the arrays and
 * bytes its pointer arguments point to), and waits and signals become ops in encoding order. After
 * -commit the queue runs the recorded command buffers in commit order (rv_q_run): a wait that is
 * not satisfied yet parks the queue until the event reaches the value (rv_event_when), each
 * recorded encoder is replayed on a real encoder, then the command buffer is scheduled and
 * completed (handlers, presentDrawable:, status) as one that ran at -commit. Command buffers of a
 * queue with such pending work record too, so queue order holds. WindowServer never defers.
 * ========================================================================= */
@interface MalumV3DRecEncoder : NSObject {
  @public
    MalumV3DCommandBuffer *_cb; /* not retained: the command buffer's ops hold the recorder */
    int _kind;                  /* 0 blit, 1 compute, 2 render */
    id _desc;                   /* render: a copy of the pass descriptor */
    id *_inv;
    NSUInteger _ninv, _capInv;
    void **_mem; /* copies of what pointer arguments point to */
    NSUInteger _nmem, _capMem;
    id *_ids; /* retained objects of id-array arguments */
    NSUInteger _nids, _capIds;
    NSString *_label;
    char _err[240];
    BOOL _ended;
    /* a parallel render encoder's sub-encoders one after the other: the invocation indices
     * where the next sub-encoder starts - the draw state goes back to a new encoder's there */
    NSUInteger *_segs;
    NSUInteger _nsegs;
    NSUInteger _dispType; /* compute: the MTLDispatchType it was made with */
}
@end
static void rv_rec_set_dispatch_type(id r, NSUInteger dt) {
    if (r && malum_is_cls(r, "MalumV3DRecEncoder")) ((MalumV3DRecEncoder *)r)->_dispType = dt;
}

static Class rv_rec_real_class(int kind) {
    const char *n = kind == 0   ? "MalumV3DBlitCommandEncoder"
                    : kind == 1 ? "MalumV3DComputeCommandEncoder"
                                : "MalumV3DAppRenderEncoder";
    return (Class)objc_getClass(n);
}
static BOOL rv_rec_grow(void ***arr, NSUInteger *n, NSUInteger *cap) {
    if (*n < *cap) return YES;
    NSUInteger c = *cap ? *cap * 2 : 32;
    void **a = (void **)realloc(*arr, c * sizeof(void *));
    if (!a) return NO;
    *arr = a;
    *cap = c;
    return YES;
}
static const char *rv_chr(const char *s, char c) {
    for (; s && *s; ++s)
        if (*s == c) return s;
    return NULL;
}
static int rv_has_suffix(const char *s, size_t n, const char *suf) {
    const size_t m = strlen(suf);
    return n >= m && memcmp(s + n - m, suf, m) == 0;
}
/* Element size and count of the array a pointer argument (index idx) of a recorded encoder call
 * points to. Metal names them regularly: "...Bytes:length:", "...Buffers:offsets:(attributeStrides:)
 * withRange:", "...Textures:withRange:", "...SamplerStates:(lodMinClamps:lodMaxClamps:)withRange:",
 * "setViewports:count:", "setScissorRects:count:", "useResources:count:...", "useHeaps:count:...",
 * "memoryBarrierWithResources:count:...". Anything else is not recorded (reported). */
static BOOL rv_rec_ptr_arg(id inv, SEL sel, NSUInteger idx, NSUInteger nargs, size_t *elem, size_t *count,
                           BOOL *ids) {
    const char *name = sel ? sel_getName(sel) : "";
    const char *pc[16];
    size_t pl[16];
    NSUInteger np = 0;
    for (const char *p = name; *p && np < 16;) {
        const char *c = rv_chr(p, ':');
        if (!c) break;
        pc[np] = p;
        pl[np] = (size_t)(c - p);
        ++np;
        p = c + 1;
    }
    if (idx < 2 || idx - 2 >= np || np + 2 != nargs) return NO;
    const char *s = pc[idx - 2];
    const size_t n = pl[idx - 2];
    *ids = NO;
    *elem = 0;
    *count = 0;
    if (rv_has_suffix(s, n, "Bytes") || rv_has_suffix(s, n, "bytes")) {
        if (idx - 1 >= np || pl[idx - 1] != 6 || memcmp(pc[idx - 1], "length", 6) != 0) return NO;
        NSUInteger len = 0;
        [inv getArgument:&len atIndex:(NSInteger)idx + 1];
        *elem = 1;
        *count = len;
        return YES;
    }
    if (rv_has_suffix(s, n, "Buffers") || rv_has_suffix(s, n, "Textures") ||
        rv_has_suffix(s, n, "SamplerStates") || rv_has_suffix(s, n, "Resources") ||
        rv_has_suffix(s, n, "resources") || rv_has_suffix(s, n, "Heaps") || rv_has_suffix(s, n, "heaps")) {
        *elem = sizeof(id);
        *ids = YES;
    } else if (rv_has_suffix(s, n, "offsets") || rv_has_suffix(s, n, "Strides")) {
        *elem = sizeof(NSUInteger);
    } else if (rv_has_suffix(s, n, "Clamps")) {
        *elem = sizeof(float);
    } else if (rv_has_suffix(s, n, "Viewports")) {
        *elem = sizeof(MTLViewport);
    } else if (rv_has_suffix(s, n, "ScissorRects")) {
        *elem = sizeof(MTLScissorRect);
    } else {
        return NO;
    }
    for (NSUInteger k = 0; k < np; ++k) {
        if (pl[k] == 9 && memcmp(pc[k], "withRange", 9) == 0) {
            NSRange r = {0, 0};
            [inv getArgument:&r atIndex:(NSInteger)k + 2];
            *count = r.length;
            return YES;
        }
        if (pl[k] == 5 && memcmp(pc[k], "count", 5) == 0) {
            NSUInteger c = 0;
            [inv getArgument:&c atIndex:(NSInteger)k + 2];
            *count = c;
            return YES;
        }
    }
    return NO;
}

@implementation MalumV3DRecEncoder
- (void)dealloc {
    for (NSUInteger i = 0; i < _ninv; ++i)
        [_inv[i] release];
    for (NSUInteger i = 0; i < _nids; ++i)
        [_ids[i] release];
    for (NSUInteger i = 0; i < _nmem; ++i)
        free(_mem[i]);
    free(_inv);
    free(_ids);
    free(_mem);
    free(_segs);
    if (_desc) [_desc release];
    if (_label) [_label release];
    [super dealloc];
}
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (id)device {
    return _cb ? (id)_cb->_device : nil;
}
- (NSUInteger)dispatchType {
    return _dispType;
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
    const char *mine = _kind == 0   ? "MTLBlitCommandEncoder"
                       : _kind == 1 ? "MTLComputeCommandEncoder"
                                    : "MTLRenderCommandEncoder";
    if (pn && (strcmp(pn, mine) == 0 || strcmp(pn, "MTLCommandEncoder") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (BOOL)respondsToSelector:(SEL)sel {
    if ([super respondsToSelector:sel]) return YES;
    Class c = rv_rec_real_class(_kind);
    return c ? [(id)c instancesRespondToSelector:sel] : NO;
}
- (id)methodSignatureForSelector:(SEL)sel {
    Class c = rv_rec_real_class(_kind);
    id sig = c ? [(id)c instanceMethodSignatureForSelector:sel] : nil;
    if (!sig) sig = [super methodSignatureForSelector:sel];
    if (!sig) sig = rv_app_signature(sel); /* recorded as the caller passed it; fails at replay */
    return sig;
}
- (void)rvRecFail:(const char *)m {
    if (!_err[0]) snprintf(_err, sizeof(_err), "%s", m);
    static int sLogs = 0;
    if (sLogs < 16) {
        ++sLogs;
        malum_public_log(m);
    }
}
- (void)forwardInvocation:(id)inv {
    if (!inv) return;
    id sig = [inv methodSignature];
    const NSUInteger rlen = sig ? [sig methodReturnLength] : 0;
    if (rlen > 0 && rlen <= 256) {
        uint8_t zero[256];
        memset(zero, 0, rlen);
        [inv setReturnValue:zero];
    }
    SEL sel = (SEL)[inv selector];
    char m[240];
    if (_ended) {
        snprintf(m, sizeof(m), "deferred command buffer: -%s after -endEncoding is ignored",
                 sel_getName(sel));
        [self rvRecFail:m];
        return;
    }
    const NSUInteger n = sig ? [sig numberOfArguments] : 2;
    for (NSUInteger i = 2; i < n; ++i) {
        const char *ty = [sig getArgumentTypeAtIndex:i];
        while (ty && *ty && rv_chr("rnNoORV", *ty))
            ++ty;
        if (!ty || *ty != '^') continue;
        void *p = NULL;
        [inv getArgument:&p atIndex:(NSInteger)i];
        if (!p) continue;
        size_t el = 0, cnt = 0;
        BOOL ids = NO;
        if (!rv_rec_ptr_arg(inv, sel, i, n, &el, &cnt, &ids)) {
            snprintf(m, sizeof(m), "deferred command buffer: -%s (pointer argument %lu) cannot be recorded",
                     sel_getName(sel), (unsigned long)(i - 2));
            [self rvRecFail:m];
            return;
        }
        if (el && cnt > (size_t)-1 / el) {
            [self rvRecFail:"deferred command buffer: argument too large"];
            return;
        }
        const size_t bytes = el * cnt;
        void *cp = malloc(bytes ? bytes : 1);
        if (!cp || !rv_rec_grow(&_mem, &_nmem, &_capMem)) {
            free(cp);
            [self rvRecFail:"deferred command buffer: out of memory"];
            return;
        }
        memcpy(cp, p, bytes);
        _mem[_nmem++] = cp;
        for (size_t k = 0; ids && k < cnt; ++k) {
            id o = ((id *)cp)[k];
            if (!o) continue;
            if (!rv_rec_grow((void ***)&_ids, &_nids, &_capIds)) {
                [self rvRecFail:"deferred command buffer: out of memory"];
                return;
            }
            _ids[_nids++] = [o retain];
        }
        [inv setArgument:&cp atIndex:(NSInteger)i];
    }
    [inv retainArguments];
    if (!rv_rec_grow((void ***)&_inv, &_ninv, &_capInv)) {
        [self rvRecFail:"deferred command buffer: out of memory"];
        return;
    }
    _inv[_ninv++] = [inv retain];
}
- (void)endEncoding {
    _ended = YES;
}
@end

/* the recorded encoder runs on a real one, as it would have at -endEncoding */
static void rv_rec_replay(MalumV3DRecEncoder *r, MalumV3DCommandBuffer *cb) {
    if (r->_err[0]) {
        if (!cb->_rvErr[0]) snprintf(cb->_rvErr, sizeof(cb->_rvErr), "%s", r->_err);
        return;
    }
    id real = nil;
    if (r->_kind == 0) {
        MalumV3DBlitCommandEncoder *e = [[MalumV3DBlitCommandEncoder alloc] init];
        e->_cb = cb;
        real = e;
    } else if (r->_kind == 1) {
        MalumV3DComputeCommandEncoder *e = [[MalumV3DComputeCommandEncoder alloc] init];
        e->_cb = cb;
        real = e;
    } else {
        real = [[MalumV3DAppRenderEncoder alloc] initWithCommandBuffer:cb
                                                                device:cb->_device
                                                            descriptor:r->_desc];
    }
    if (!real) {
        if (!cb->_rvErr[0])
            snprintf(cb->_rvErr, sizeof(cb->_rvErr), "deferred command buffer: no encoder to run on");
        return;
    }
    NSUInteger seg = 0;
    for (NSUInteger i = 0; i < r->_ninv; ++i) {
        while (seg < r->_nsegs && r->_segs[seg] <= i) {
            if (r->_segs[seg] > 0 && r->_kind == 2) [(MalumV3DAppRenderEncoder *)real rvResetDrawState];
            ++seg;
        }
        [r->_inv[i] invokeWithTarget:real];
    }
    [real endEncoding];
    [real release];
}

static inline void rv_q_lock(MalumV3DCommandQueue *q) {
    os_unfair_lock_lock(&q->_rvLock);
}
static inline void rv_q_unlock(MalumV3DCommandQueue *q) {
    os_unfair_lock_unlock(&q->_rvLock);
}
static int gRvDeferLogs = 0;
/* From now on cb records its work (it runs after -commit, in queue order) */
static void rv_cb_set_defer(MalumV3DCommandBuffer *cb) {
    if (cb->_rvDefer) return;
    MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)cb->_queue;
    if (!q) return;
    cb->_rvDefer = YES;
    cb->_rvDeferCounted = YES;
    [q retain];
    rv_q_lock(q);
    ++q->_rvDeferring;
    rv_q_unlock(q);
}
static void rv_cb_undefer_count(MalumV3DCommandBuffer *cb) {
    if (!cb->_rvDeferCounted) return;
    cb->_rvDeferCounted = NO;
    MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)cb->_queue;
    rv_q_lock(q);
    --q->_rvDeferring;
    rv_q_unlock(q);
    [q release];
}
/* Does cb record its work? Yes once it has waited for an unreached value, and when its queue has
 * command buffers that record (their work must run first). Applications only. */
static BOOL rv_cb_defers(MalumV3DCommandBuffer *cb) {
    if (gIsWindowServer || !cb) return NO;
    if (cb->_rvDefer) return YES;
    MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)cb->_queue;
    if (!q) return NO;
    rv_q_lock(q);
    const int d = q->_rvDeferring;
    rv_q_unlock(q);
    if (d <= 0) return NO;
    rv_cb_set_defer(cb);
    return cb->_rvDefer;
}
static BOOL rv_cb_add_op(MalumV3DCommandBuffer *cb, int kind, id obj, uint64_t value) {
    if (cb->_rvNops == cb->_rvCapOps) {
        const int c = cb->_rvCapOps ? cb->_rvCapOps * 2 : 16;
        struct rv_cb_op *o = (struct rv_cb_op *)realloc(cb->_rvOps, (size_t)c * sizeof(*o));
        if (!o) {
            if (!cb->_rvErr[0])
                snprintf(cb->_rvErr, sizeof(cb->_rvErr), "deferred command buffer: out of memory");
            return NO;
        }
        cb->_rvOps = o;
        cb->_rvCapOps = c;
    }
    struct rv_cb_op *op = &cb->_rvOps[cb->_rvNops++];
    op->kind = kind;
    op->obj = obj ? [obj retain] : nil;
    op->value = value;
    op->timeoutMs = 0;
    op->armed = NO;
    op->deadline = 0.0;
    return YES;
}
static id rv_rec_make(MalumV3DCommandBuffer *cb, int kind, id desc) {
    MalumV3DRecEncoder *r = [[MalumV3DRecEncoder alloc] init];
    r->_cb = cb;
    r->_kind = kind;
    if (desc) r->_desc = [desc copy]; /* Metal copies the pass descriptor when the encoder is made */
    rv_cb_add_op(cb, RV_OP_ENCODER, r, 0);
    return [r autorelease];
}
/* Metal runs the sub-encoders' work in the order they were created, as one render pass: one load
 * of the attachments, one store. V3D draws a pass from one control list, so each sub-encoder
 * records (MalumV3DRecEncoder, from any thread) and -endEncoding replays them one after the
 * other on one MalumV3DAppRenderEncoder, each starting from a new encoder's draw state; the
 * parallel encoder's own store actions come last. A command buffer that records (deferred
 * execution) keeps the whole pass as one recorded encoder. Applications only. */
@interface MalumV3DParallelRenderEncoder : NSObject {
  @public
    MalumV3DCommandBuffer *_cb; /* not retained, as the other encoders */
    id _desc;                   /* a copy of the pass descriptor */
    MalumV3DRecEncoder **_subs; /* retained, in creation order */
    NSUInteger _nsub, _capSub;
    MalumV3DRecEncoder *_tail; /* the parallel encoder's store actions */
    rv_lock_t _lock;
    NSString *_label;
    char _err[240];
    BOOL _ended;
}
@end
@implementation MalumV3DParallelRenderEncoder
- (void)dealloc {
    for (NSUInteger i = 0; i < _nsub; ++i)
        [_subs[i] release];
    free(_subs);
    if (_tail) [_tail release];
    if (_desc) [_desc release];
    if (_label) [_label release];
    [super dealloc];
}
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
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
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLParallelRenderCommandEncoder") == 0 || strcmp(pn, "MTLCommandEncoder") == 0))
        return YES;
    return [super conformsToProtocol:aProtocol];
}
- (void)rvFail:(const char *)m {
    if (!_err[0]) snprintf(_err, sizeof(_err), "%s", m);
    static int sLogs = 0;
    if (sLogs < 16) {
        ++sLogs;
        malum_public_log(m);
    }
}
- (id)renderCommandEncoder {
    MalumV3DRecEncoder *r = [[MalumV3DRecEncoder alloc] init];
    r->_cb = _cb;
    r->_kind = 2;
    os_unfair_lock_lock(&_lock);
    BOOL ok = !_ended && rv_rec_grow((void ***)&_subs, &_nsub, &_capSub);
    if (ok) _subs[_nsub++] = r;
    os_unfair_lock_unlock(&_lock);
    if (!ok) {
        [self rvFail:_ended ? "parallel render encoder: -renderCommandEncoder after -endEncoding"
                            : "parallel render encoder: out of memory"];
        [r release];
        return nil;
    }
    return [[r retain] autorelease];
}
/* store actions of the pass (MTLParallelRenderCommandEncoder): after every sub-encoder */
- (void)setColorStoreAction:(NSUInteger)sa atIndex:(NSUInteger)i {
    ((void (*)(id, SEL, NSUInteger, NSUInteger))objc_msgSend)(_tail, @selector(setColorStoreAction:atIndex:),
                                                              sa, i);
}
- (void)setColorStoreActionOptions:(NSUInteger)o atIndex:(NSUInteger)i {
    ((void (*)(id, SEL, NSUInteger, NSUInteger))objc_msgSend)(
        _tail, @selector(setColorStoreActionOptions:atIndex:), o, i);
}
- (void)setDepthStoreAction:(NSUInteger)sa {
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(_tail, @selector(setDepthStoreAction:), sa);
}
- (void)setStencilStoreAction:(NSUInteger)sa {
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(_tail, @selector(setStencilStoreAction:), sa);
}
- (void)setDepthStoreActionOptions:(NSUInteger)o {
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(_tail, @selector(setDepthStoreActionOptions:), o);
}
- (void)setStencilStoreActionOptions:(NSUInteger)o {
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(_tail, @selector(setStencilStoreActionOptions:), o);
}
/* debug markers: nothing to do on V3D */
- (void)insertDebugSignpost:(NSString *)s {
    (void)s;
}
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup { }
/* see the blit encoder's: earlier encoders have finished */
- (void)barrierAfterQueueStages:(NSUInteger)a beforeStages:(NSUInteger)b {
    (void)a;
    (void)b;
}
- (id)methodSignatureForSelector:(SEL)sel {
    id sig = [super methodSignatureForSelector:sel];
    if (!sig) sig = rv_app_signature(sel); /* as the caller passed it */
    return sig;
}
/* anything else is not done: the command buffer fails naming it */
- (void)forwardInvocation:(id)inv {
    if (!inv) return;
    id sig = [inv methodSignature];
    const NSUInteger rlen = sig ? [sig methodReturnLength] : 0;
    if (rlen > 0 && rlen <= 256) {
        uint8_t zero[256];
        memset(zero, 0, rlen);
        [inv setReturnValue:zero];
    }
    char m[200];
    snprintf(m, sizeof(m), "parallel render encoder: -%s is not supported", sel_getName((SEL)[inv selector]));
    [self rvFail:m];
}
- (void)endEncoding {
    os_unfair_lock_lock(&_lock);
    const BOOL again = _ended;
    _ended = YES;
    os_unfair_lock_unlock(&_lock);
    if (again) return;
    /* one recorded render encoder for the whole pass: the sub-encoders' calls in order */
    MalumV3DRecEncoder *m = [[MalumV3DRecEncoder alloc] init];
    m->_cb = _cb;
    m->_kind = 2;
    m->_desc = _desc ? [_desc retain] : nil;
    m->_ended = YES;
    if (_err[0]) [m rvRecFail:_err];
    m->_segs = (NSUInteger *)calloc(_nsub ? _nsub : 1, sizeof(NSUInteger));
    if (!m->_segs) [m rvRecFail:"parallel render encoder: out of memory"];
    for (NSUInteger k = 0; k <= _nsub && !m->_err[0]; ++k) {
        MalumV3DRecEncoder *r = k < _nsub ? _subs[k] : _tail;
        if (!r) continue;
        if (r->_err[0]) {
            [m rvRecFail:r->_err];
            break;
        }
        if (k < _nsub && !r->_ended) {
            char e[120];
            snprintf(e, sizeof(e), "parallel render encoder: sub-encoder %lu was not ended",
                     (unsigned long)k);
            [m rvRecFail:e];
            break;
        }
        if (k < _nsub) m->_segs[m->_nsegs++] = m->_ninv;
        /* the sub-encoder keeps its argument copies: the merged one keeps the sub-encoder */
        if (!rv_rec_grow((void ***)&m->_ids, &m->_nids, &m->_capIds)) {
            [m rvRecFail:"parallel render encoder: out of memory"];
            break;
        }
        m->_ids[m->_nids++] = [r retain];
        for (NSUInteger i = 0; i < r->_ninv; ++i) {
            if (!rv_rec_grow((void ***)&m->_inv, &m->_ninv, &m->_capInv)) {
                [m rvRecFail:"parallel render encoder: out of memory"];
                break;
            }
            m->_inv[m->_ninv++] = [r->_inv[i] retain];
        }
    }
    if (rv_cb_defers(_cb))
        rv_cb_add_op(_cb, RV_OP_ENCODER, m, 0);
    else
        rv_rec_replay(m, _cb);
    [m release];
}
@end

static void rv_q_run(MalumV3DCommandQueue *q);
/* A single posted or running consumer per async queue. A parked event never
 * holds a thread. Wakeups only request another scan of the FIFO. */
static void rv_q_worker(void *ctx) {
    MalumV3DCommandQueue *q = ctx;
    @autoreleasepool {
        rv_q_run(q);
    }
    [q release];
}
static void rv_q_request(MalumV3DCommandQueue *q) {
    if (!q->_rvSlots) {
        rv_q_run(q);
        return;
    }
    rv_q_lock(q);
    int post = !q->_rvPosted && !q->_rvRunning;
    if (post)
        q->_rvPosted = 1;
    else
        q->_rvKick = 1;
    rv_q_unlock(q);
    if (post) dispatch_async_f(dispatch_get_global_queue(0, 0), [q retain], rv_q_worker);
}
static void rv_q_wake(void *ctx, uint64_t v) {
    (void)v;
    MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)ctx;
    rv_q_request(q);
    [q release];
}
/* Moves the seeds of the IOSurfaces queued passes drew (rv_cb_seed_later): they are done. */
static void rv_cb_seeds_done(MalumV3DCommandBuffer *cb) {
    const int n = cb->_rvSeedCount;
    cb->_rvSeedCount = 0;
    for (int i = 0; i < n; ++i) {
        rv_tex_seed_done(cb->_rvSeedTex[i]);
        [cb->_rvSeedTex[i] release];
        cb->_rvSeedTex[i] = nil;
    }
}
/* passmerge: a pass can wait for a later part after its encoder is gone. Its textures and buffers stay
 * until it is done, or the end of one of them would submit it. */
static void rv_cb_keep_used(MalumV3DCommandBuffer *cb, id const *objs, NSUInteger n) {
    for (NSUInteger i = 0; i < n; ++i) {
        BOOL have = NO;
        for (NSUInteger k = cb->_rvUsedCount, m = 0; k && m < 32 && !have; --k, ++m)
            have = cb->_rvUsed[k - 1] == objs[i];
        if (have) continue;
        if (cb->_rvUsedCount == cb->_rvUsedCap) {
            const NSUInteger cap = cb->_rvUsedCap ? cb->_rvUsedCap * 2 : 64;
            id *u = realloc(cb->_rvUsed, cap * sizeof(id));
            if (!u) return; /* it is submitted early, that is all */
            cb->_rvUsed = u;
            cb->_rvUsedCap = cap;
        }
        cb->_rvUsed[cb->_rvUsedCount++] = [objs[i] retain];
    }
}
static void rv_cb_used_done(MalumV3DCommandBuffer *cb) {
    id *u = cb->_rvUsed;
    const NSUInteger n = cb->_rvUsedCount;
    cb->_rvUsed = NULL;
    cb->_rvUsedCount = cb->_rvUsedCap = 0;
    for (NSUInteger i = 0; i < n; ++i)
        [u[i] release];
    free(u);
}
/* Runs cb's ops from where it stopped; NO when a wait is not satisfied yet (the queue runs again
 * when the event gets there). */
static void rv_render_barrier(MalumV3DCommandBuffer *cb) {
    if (!mfrp_finish(&cb->_renderTicket) && !cb->_rvErr[0])
        snprintf(cb->_rvErr, sizeof(cb->_rvErr), "V3D render submission failed");
    rv_cb_wait_tfu(cb);
    rv_cb_seeds_done(cb);
    rv_cb_used_done(cb);
}
/* While the command buffer is still being encoded: passes folded into the compositor's open job stay there
 * until -commit has queued the job (rv_render_barrier after it). */
static void rv_encode_barrier(MalumV3DCommandBuffer *cb) {
    if (gIsWindowServer && __atomic_load_n(&cb->_renderTicket.held, __ATOMIC_ACQUIRE))
        mfrp_draw_barrier();
    else
        rv_render_barrier(cb);
}
/* r (an IOSurface texture's root) was the target of a pass that is still queued */
static void rv_cb_seed_later(MalumV3DCommandBuffer *cb, MalumV3DTexture *r) {
    for (int i = 0; i < cb->_rvSeedCount; ++i)
        if (cb->_rvSeedTex[i] == r) return;
    if (cb->_rvSeedCount == RV_CB_MAX_SEEDS) rv_render_barrier(cb);
    cb->_rvSeedTex[cb->_rvSeedCount++] = [r retain];
}

/* A bounded wait (-encodeWaitForEvent:value:timeout:) that has not been satisfied: YES once its
 * time is up (the work after it then runs, as on a GPU whose wait expires), NO while the queue
 * must keep waiting. The first call starts the clock and asks for one wake-up when the event
 * gets there and one at the deadline, whichever comes first runs the queue again. */
extern uint64_t dispatch_time(uint64_t when, int64_t delta);
extern void dispatch_after_f(uint64_t when, MalumDispatchQueue queue, void *context, void (*work)(void *));
static void rv_q_wake_timer(void *ctx) {
    rv_q_wake(ctx, 0);
}
static BOOL rv_cb_wait_timed_out(struct rv_cb_op *op, MalumV3DCommandQueue *q) {
    const double now = rv_host_seconds();
    if (!op->armed) {
        op->armed = YES;
        op->deadline = now + (double)op->timeoutMs / 1000.0;
        rv_event_when((MalumV3DEvent *)op->obj, op->value, rv_q_wake, [q retain]);
        /* 1 ms after the deadline: a timer never fires early, so its run sees the time is up */
        dispatch_after_f(dispatch_time(0 /* DISPATCH_TIME_NOW */, ((int64_t)op->timeoutMs + 1) * 1000000),
                         dispatch_get_global_queue(0, 0), [q retain], rv_q_wake_timer);
        return NO;
    }
    if (now < op->deadline) return NO;
    if (rv_event_forget((MalumV3DEvent *)op->obj, op->value, rv_q_wake, q)) [q release];
    static int sLogs = 0;
    if (sLogs < 16) {
        ++sLogs;
        char b[200];
        snprintf(b, sizeof(b),
                 "encodeWaitForEvent:value:timeout: value %llu not reached within %u ms (event at %llu): "
                 "the work after it runs",
                 (unsigned long long)op->value, op->timeoutMs,
                 (unsigned long long)rv_event_value((MalumV3DEvent *)op->obj));
        malum_public_log(b);
    }
    return YES;
}
static BOOL rv_cb_step(MalumV3DCommandBuffer *cb, MalumV3DCommandQueue *q) {
    while (cb->_rvPc < cb->_rvNops) {
        struct rv_cb_op *op = &cb->_rvOps[cb->_rvPc];
        if (op->kind != RV_OP_ENCODER || ((MalumV3DRecEncoder *)op->obj)->_kind == 0) rv_render_barrier(cb);
        if (op->kind == RV_OP_WAIT) {
            MalumV3DEvent *ev = (MalumV3DEvent *)op->obj;
            if (rv_event_value(ev) < op->value) {
                if (!op->timeoutMs) {
                    /* every commit behind this wait comes here again: keep one wake-up, not one each */
                    if (rv_event_forget(ev, op->value, rv_q_wake, q)) [q release];
                    rv_event_when(ev, op->value, rv_q_wake, [q retain]);
                    return NO;
                }
                if (!rv_cb_wait_timed_out(op, q)) return NO;
            }
        } else if (op->kind == RV_OP_SIGNAL) {
            rv_event_signal((MalumV3DEvent *)op->obj, op->value, YES);
        } else {
            const double t0 = rv_host_seconds();
            rv_rec_replay((MalumV3DRecEncoder *)op->obj, cb);
            if (cb->_gpuStart == 0.0) cb->_gpuStart = t0;
            if (cb->_gpuEnd < t0) cb->_gpuEnd = rv_host_seconds(); /* copies do not set it */
        }
        [op->obj release];
        op->obj = nil;
        ++cb->_rvPc;
    }
    return YES;
}
