/* MTLHeap, MTLFence, MTLEvent and MTLSharedEvent.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* a heap is one BO and its buffers are ranges of it, as on Apple's GPUs.
 * MetalPerformanceShaders places all of a graph's intermediate results in a few heaps, again for every
 * run: with memory of its own for every buffer, a running network uses up the kernel's BO table.
 * WindowServer keeps separate buffers (its compositor reads them on the CPU). A buffer that does not fit
 * gets memory of its own. */
#define RV_HEAP_ALIGN 256u
static MalumV3DBuffer *rv_heap_back(MalumV3DHeap *h) { /* locked */
    if (!h->_backTried) {
        h->_backTried = YES;
        if (!gIsWindowServer && gDev.useHwBo && h->_size) {
            h->_back = [[MalumV3DBuffer alloc] initWithDevice:h->_device
                                                         conn:gDev.conn
                                                       length:h->_size
                                                        noMap:YES];
            if (h->_back && !h->_back->_rvNoMap) {
                [h->_back release];
                h->_back = nil;
            }
        }
    }
    return h->_back;
}
static void rv_heap_release_range(MalumV3DHeap *h, NSUInteger off) {
    if (h->_type) return;
    rv_heap_lock(&h->_lock);
    for (NSUInteger i = 0; i < h->_nUsed; ++i)
        if (h->_used[i].off == off) {
            h->_usedSize -= h->_used[i].len;
            memmove(&h->_used[i], &h->_used[i + 1], (h->_nUsed - i - 1) * sizeof(h->_used[0]));
            --h->_nUsed;
            break;
        }
    rv_heap_unlock(&h->_lock);
}
/* the first gap of 'len' bytes (locked); *largest: the largest gap */
static BOOL rv_heap_gap(MalumV3DHeap *h, NSUInteger len, NSUInteger align, NSUInteger *off, NSUInteger *at,
                        NSUInteger *largest) {
    NSUInteger pos = 0, big = 0;
    BOOL found = NO;
    for (NSUInteger i = 0; i <= h->_nUsed; ++i) {
        const NSUInteger a = (pos + align - 1) / align * align,
                         end = i < h->_nUsed ? h->_used[i].off : h->_size;
        if (end > a && end - a > big) big = end - a;
        if (!found && end >= a && end - a >= len) {
            found = YES;
            *off = a;
            *at = i;
        }
        if (i < h->_nUsed) pos = h->_used[i].off + h->_used[i].len;
    }
    if (largest) *largest = big;
    return found;
}
static id rv_heap_buffer(MalumV3DHeap *h, NSUInteger length, BOOL placed, NSUInteger off) {
    if (MALUM_GPU_BUFFER_LIMIT && length > MALUM_GPU_BUFFER_LIMIT) return nil;
    const NSUInteger len = ((length ? length : 4) + RV_HEAP_ALIGN - 1) & ~(NSUInteger)(RV_HEAP_ALIGN - 1);
    MalumV3DBuffer *b = nil;
    rv_heap_lock(&h->_lock);
    MalumV3DBuffer *back = rv_heap_back(h);
    BOOL ok = NO;
    if (back && placed) {
        ok = off <= h->_size && length <= h->_size - off;
    } else if (back) {
        NSUInteger at = 0;
        ok = rv_heap_gap(h, len, RV_HEAP_ALIGN, &off, &at, NULL);
        if (ok && h->_nUsed == h->_capUsed) {
            const NSUInteger nc = h->_capUsed ? 2 * h->_capUsed : 16;
            struct rv_span *ns = realloc(h->_used, nc * sizeof(*ns));
            if (ns) {
                h->_used = ns;
                h->_capUsed = nc;
            } else
                ok = NO;
        }
        if (ok) {
            memmove(&h->_used[at + 1], &h->_used[at], (h->_nUsed - at) * sizeof(h->_used[0]));
            h->_used[at].off = off;
            h->_used[at].len = len;
            ++h->_nUsed;
            h->_usedSize += len;
        }
    }
    if (ok) {
        b = [[MalumV3DBuffer alloc] init];
        b->_device = h->_device;
        b->_conn = back->_conn;
        b->_length = length ? length : 4;
        b->_boHandle = back->_boHandle;
        b->_gpuVa = MALUM_GPU_BINDS_BY_HANDLE ? 0 : back->_gpuVa + (uint32_t)off;
        b->_rvHeap = [h retain];
        b->_rvHeapOff = off;
        /* a new BO is zero; memory of a heap holds whatever was there, as Metal says */
    }
    rv_heap_unlock(&h->_lock);
    return b;
}

@implementation MalumV3DHeap
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (void)dealloc {
    if (_label) [_label release];
    if (_back) [_back release];
    free(_used);
    [super dealloc];
}
- (id)device { return _device; }
- (NSUInteger)size { return _size ? _size : (64UL * 1024UL * 1024UL); }
- (NSUInteger)usedSize { return _usedSize; }
- (NSUInteger)currentAllocatedSize { return _size ? _size : _usedSize; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    if (_type) return 0;
    if (gIsWindowServer || !_size)
        return (_size > _usedSize) ? (_size - _usedSize) : (16UL * 1024UL * 1024UL);
    NSUInteger off = 0, at = 0, big = 0;
    rv_heap_lock(&_lock);
    rv_heap_gap(self, 1, alignment > RV_HEAP_ALIGN ? alignment : RV_HEAP_ALIGN, &off, &at, &big);
    rv_heap_unlock(&_lock);
    return big & ~(NSUInteger)(RV_HEAP_ALIGN - 1);
}
- (NSUInteger)storageMode { return _storageMode; }
- (NSUInteger)cpuCacheMode { return _cpuCacheMode; }
- (NSUInteger)hazardTrackingMode { return _hazardTrackingMode; }
- (NSUInteger)protectionOptions { return 0; }
- (NSUInteger)type {
    return _type;
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options {
    id b = _type ? nil : rv_heap_buffer(self, length, NO, 0);
    return b ? b : [_device newBufferWithLength:length options:options];
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset {
    id b = _type ? rv_heap_buffer(self, length, YES, offset) : nil;
    return b ? b : [_device newBufferWithLength:length options:options];
}
- (id)newTextureWithDescriptor:(id)desc { return [_device newTextureWithDescriptor:desc]; }
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)offset { (void)offset; return [_device newTextureWithDescriptor:desc]; }
- (NSUInteger)setPurgeableState:(NSUInteger)state { return state; }
@end

@implementation MalumV3DFence
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLFence") == 0 || strcmp(pn, "MTLFenceSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

/* MTLEvent / MTLSharedEvent.
 * - The value is read and written atomically; a shared event keeps it in a 16 KiB page made
 *   shareable by a mach memory entry. -newSharedEventHandle wraps that entry in Metal's own
 *   MTLSharedEventHandle (its -initWithSharedEvent: asks for -eventPort, -label, -labelTraceID:
 *   host-verify/handle_probe), so a handle passed over XPC reaches another process, whose
 *   -newSharedEventWithHandle: maps the same page.
 * - -notifyListener:atValue:block: runs the block on the listener's dispatch queue once the value
 *   reaches atValue: at once if it already has, when this process signals it, or - for a shared
 *   event, which another process can signal - when a poller (0.5 ms) sees the page change.
 * - -waitUntilSignaledValue:timeoutMS: waits for the value. */
extern kern_return_t mach_vm_allocate(mach_port_t task, mach_vm_address_t *addr, mach_vm_size_t size,
                                      int flags);
extern kern_return_t mach_vm_deallocate(mach_port_t task, mach_vm_address_t addr, mach_vm_size_t size);
extern kern_return_t mach_make_memory_entry_64(mach_port_t task, uint64_t *size, uint64_t offset,
                                               int permission, mach_port_t *object_handle,
                                               mach_port_t parent_entry);
extern kern_return_t mach_vm_map(mach_port_t task, mach_vm_address_t *addr, mach_vm_size_t size,
                                 mach_vm_address_t mask, int flags, mach_port_t object, uint64_t offset,
                                 int copy, int cur_prot, int max_prot, unsigned inheritance);
extern kern_return_t mach_port_deallocate(mach_port_t task, mach_port_t name);
extern kern_return_t mach_port_mod_refs(mach_port_t task, mach_port_t name, uint32_t right, int32_t delta);
extern int usleep(uint32_t usec);
#define RV_EVENT_PAGE 16384u
@interface NSObject (MalumMTLEventHints)
- (id)dispatchQueue;
- (mach_port_t)eventPort;
- (id)initWithSharedEvent:(id)ev;
@end
struct rv_ev_listen {
    MalumV3DEvent *ev; /* retained */
    uint64_t at;
    id queue;                     /* retained dispatch queue */
    id block;                     /* copied void (^)(id<MTLSharedEvent>, uint64_t) */
    void (*fn)(void *, uint64_t); /* or a C callback (deferred command buffers) */
    void *ctx;
    struct rv_ev_listen *next;
};
struct rv_ev_note {
    MalumV3DEvent *ev;
    id block;
    id queue;
    uint64_t value;
    void (*fn)(void *, uint64_t);
    void *ctx;
};
static struct rv_ev_listen *gEvListen = NULL;
static rv_lock_t gEvLock;
static int gEvPollRunning = 0;
static inline void rv_ev_lock(void) {
    os_unfair_lock_lock(&gEvLock);
}
static inline void rv_ev_unlock(void) {
    os_unfair_lock_unlock(&gEvLock);
}
static void rv_ev_note_work(void *ctx) {
    struct rv_ev_note *n = (struct rv_ev_note *)ctx;
    if (n->fn) {
        n->fn(n->ctx, n->value);
    } else {
        struct malum_block_literal *b = (struct malum_block_literal *)n->block;
        uintptr_t fn = (uintptr_t)b->invoke & 0x00007FFFFFFFFFFFULL;
        if (fn) ((void (*)(void *, id, uint64_t))fn)(b, n->ev, n->value);
        [n->block release];
    }
    [n->queue release];
    [n->ev release];
    free(n);
}
static void rv_ev_post(struct rv_ev_listen *l, uint64_t value) {
    struct rv_ev_note *n = (struct rv_ev_note *)calloc(1, sizeof(*n));
    if (!n) return;
    n->ev = l->ev;
    n->block = l->block;
    n->queue = l->queue;
    n->value = value;
    n->fn = l->fn;
    n->ctx = l->ctx;
    dispatch_async_f(l->queue ? (MalumDispatchQueue)l->queue : dispatch_get_global_queue(0, 0), n,
                     rv_ev_note_work);
    free(l);
}
/* Posts the listeners whose value has been reached; ev NULL: those of every shared event (poller).
 * Returns the number of shared-event listeners still waiting. */
static int rv_ev_fire(MalumV3DEvent *ev) {
    struct rv_ev_listen *due = NULL;
    int sharedLeft = 0;
    rv_ev_lock();
    for (struct rv_ev_listen **pp = &gEvListen; *pp;) {
        struct rv_ev_listen *l = *pp;
        if ((ev ? l->ev == ev : l->ev->_shared) && rv_event_value(l->ev) >= l->at) {
            *pp = l->next;
            l->next = due;
            due = l;
            continue;
        }
        if (l->ev->_shared) ++sharedLeft;
        pp = &l->next;
    }
    rv_ev_unlock();
    while (due) {
        struct rv_ev_listen *n = due->next;
        rv_ev_post(due, rv_event_value(due->ev));
        due = n;
    }
    return sharedLeft;
}
static void rv_ev_poll_work(void *ctx) {
    (void)ctx;
    for (;;) {
        usleep(500u);
        if (rv_ev_fire(NULL) == 0) {
            rv_ev_lock();
            int left = 0;
            for (struct rv_ev_listen *l = gEvListen; l; l = l->next)
                if (l->ev->_shared) ++left;
            if (!left) gEvPollRunning = 0;
            rv_ev_unlock();
            if (!left) return;
        }
    }
}
static void rv_event_signal(MalumV3DEvent *e, uint64_t v, BOOL onlyRaise) {
    if (!e) return;
    volatile uint64_t *p = e->_val ? e->_val : &e->_signaledValue;
    if (onlyRaise) {
        uint64_t cur = __atomic_load_n(p, __ATOMIC_ACQUIRE);
        while (v > cur && !__atomic_compare_exchange_n(p, &cur, v, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        }
    } else {
        __atomic_store_n(p, v, __ATOMIC_RELEASE);
    }
    if (gEvListen) rv_ev_fire(e);
}
/* A shared event over a page: a new one (port 0) or the page of another process's event */
static BOOL rv_event_make_shared(MalumV3DEvent *e, mach_port_t port) {
    mach_vm_address_t a = 0;
    if (port) {
        if (mach_vm_map(mach_task_self_, &a, RV_EVENT_PAGE, 0, 1 /* VM_FLAGS_ANYWHERE */, port, 0, 0, 3,
                        3 /* read | write */, 2 /* VM_INHERIT_NONE */) != KERN_SUCCESS ||
            !a)
            return NO;
        mach_port_mod_refs(mach_task_self_, port, 0 /* MACH_PORT_RIGHT_SEND */, 1);
        e->_entry = port;
    } else {
        if (mach_vm_allocate(mach_task_self_, &a, RV_EVENT_PAGE, 1) != KERN_SUCCESS || !a) return NO;
        uint64_t sz = RV_EVENT_PAGE;
        mach_port_t me = 0;
        if (mach_make_memory_entry_64(mach_task_self_, &sz, a, 3, &me, 0) != KERN_SUCCESS || !me) {
            mach_vm_deallocate(mach_task_self_, a, RV_EVENT_PAGE);
            return NO;
        }
        e->_entry = me;
    }
    e->_page = (void *)(uintptr_t)a;
    e->_val = (volatile uint64_t *)e->_page;
    e->_shared = YES;
    return YES;
}

/* fn(ctx, value) runs on a global dispatch queue once e reaches at (at once if it has); shared
 * events changed by another process are seen by the poller, as for notifyListener: */
static void rv_event_when(MalumV3DEvent *e, uint64_t at, void (*fn)(void *, uint64_t), void *ctx) {
    struct rv_ev_listen *l = (struct rv_ev_listen *)calloc(1, sizeof(*l));
    if (!l) {
        fn(ctx, rv_event_value(e));
        return;
    }
    l->ev = [e retain];
    l->at = at;
    l->fn = fn;
    l->ctx = ctx;
    if (rv_event_value(e) >= at) {
        rv_ev_post(l, rv_event_value(e));
        return;
    }
    BOOL poll = NO;
    rv_ev_lock();
    l->next = gEvListen;
    gEvListen = l;
    if (e->_shared && !gEvPollRunning) {
        gEvPollRunning = 1;
        poll = YES;
    }
    rv_ev_unlock();
    if (poll) dispatch_async_f(dispatch_get_global_queue(0, 0), NULL, rv_ev_poll_work);
    rv_ev_fire(e); /* signalled between the check and the insert */
}
/* Takes back one rv_event_when(e, at, fn, ctx) that has not run yet (a wait that timed out, so
 * that a value never reached does not keep the shared-event poller going). YES: it will not run,
 * the caller owns ctx again; NO: it has run or is about to. */
static BOOL rv_event_forget(MalumV3DEvent *e, uint64_t at, void (*fn)(void *, uint64_t), void *ctx) {
    struct rv_ev_listen *found = NULL;
    rv_ev_lock();
    for (struct rv_ev_listen **pp = &gEvListen; *pp; pp = &(*pp)->next) {
        struct rv_ev_listen *l = *pp;
        if (l->ev == e && l->at == at && l->fn == fn && l->ctx == ctx) {
            *pp = l->next;
            found = l;
            break;
        }
    }
    rv_ev_unlock();
    if (!found) return NO;
    [found->ev release];
    free(found);
    return YES;
}

@implementation MalumV3DEvent
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (void)dealloc {
    if (_page) mach_vm_deallocate(mach_task_self_, (mach_vm_address_t)(uintptr_t)_page, RV_EVENT_PAGE);
    if (_entry) mach_port_deallocate(mach_task_self_, _entry);
    if (_label) [_label release];
    [super dealloc];
}
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLEvent") == 0 || (_shared && strcmp(pn, "MTLSharedEvent") == 0))) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (id)device { return _device; }
- (uint64_t)signaledValue {
    return rv_event_value(self);
}
- (void)setSignaledValue:(uint64_t)val {
    rv_event_signal(self, val, NO);
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (uint64_t)labelTraceID {
    return 0;
}
- (mach_port_t)eventPort {
    return _entry;
}
- (id)newSharedEventHandle {
    if (!_shared || !_entry) return nil;
    id cls = objc_getClass("MTLSharedEventHandle");
    return cls ? [[cls alloc] initWithSharedEvent:self] : nil;
}
- (void)notifyListener:(id)listener atValue:(uint64_t)value block:(id)block {
    if (!block) return;
    struct rv_ev_listen *l = (struct rv_ev_listen *)calloc(1, sizeof(*l));
    if (!l) return;
    l->ev = [self retain];
    l->at = value;
    id q =
        listener && [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;
    l->queue = q ? [q retain] : nil;
    l->block = [block copy];
    if (rv_event_value(self) >= value) {
        rv_ev_post(l, rv_event_value(self));
        return;
    }
    BOOL poll = NO;
    rv_ev_lock();
    l->next = gEvListen;
    gEvListen = l;
    if (_shared && !gEvPollRunning) {
        gEvPollRunning = 1;
        poll = YES;
    }
    rv_ev_unlock();
    if (poll) dispatch_async_f(dispatch_get_global_queue(0, 0), NULL, rv_ev_poll_work);
    rv_ev_fire(self); /* signalled between the check and the insert */
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)ms {
    if (rv_event_value(self) >= value) return YES;
    const double end = ms == ~0ull ? 0.0 : rv_host_seconds() + (double)ms * 1e-3;
    for (;;) {
        usleep(100u);
        if (rv_event_value(self) >= value) return YES;
        if (ms != ~0ull && rv_host_seconds() >= end) return NO;
    }
}
@end

/* the blit copies' GPU work (defined with the built-in kernels, MalumBuiltinKernels) */
static void rv_blit_fail(MalumV3DCommandBuffer *cb, const char *what, const char *why);
static void rv_app_sampler(struct mfcs_sampler *ms, id so);
static void rv_app_sampler_lod(struct mfcs_sampler *ms, id so, float lo, float hi);
