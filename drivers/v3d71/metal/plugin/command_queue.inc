/* MTLCommandQueue and the device's MTLCompiler object.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
@implementation MalumV3DCommandQueue
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (void)dealloc {
    if (_rvSlots) dispatch_release(_rvSlots);
    if (_label) [_label release];
    [super dealloc];
}
/* residency sets: every allocation of this device is in GPU memory while it exists */
- (void)addResidencySet:(id)r {
    (void)r;
}
- (void)addResidencySets:(const id *)r count:(NSUInteger)c {
    (void)r;
    (void)c;
}
- (void)removeResidencySet:(id)r {
    (void)r;
}
- (void)removeResidencySets:(const id *)r count:(NSUInteger)c {
    (void)r;
    (void)c;
}
/* GPU frame capture is not offered: there is no capture to bound */
- (void)insertDebugCaptureBoundary {
}
- (id)commandBuffer {
    MalumV3DCommandBuffer *cb = [[MalumV3DCommandBuffer alloc] init];
    cb->_device = _device;
    cb->_conn = _conn;
    cb->_status = 0;
    cb->_queue = [self retain]; /* an app may keep only the command buffer */
    if (_rvSlots) {
        cb->_rvScheduledGroup = dispatch_group_create();
        cb->_rvCompletedGroup = dispatch_group_create();
        rv_cb_set_defer(cb);
    }
    return [cb autorelease];
}
- (id)commandBufferWithDescriptor:(id)desc { (void)desc; return [self commandBuffer]; }
- (id)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (BOOL)setGPUPriority:(NSUInteger)p { (void)p; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)p offset:(unsigned short)off { (void)p; (void)off; return YES; }
- (NSUInteger)getGPUPriority { return 2; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p { (void)p; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p offset:(unsigned short)off { (void)p; (void)off; return YES; }
- (NSUInteger)getBackgroundGPUPriority { return 2; }
- (void)setSubmissionQueue:(id)q { (void)q; }
- (void)setCompletionQueue:(id)q { (void)q; }
- (void)setSkipRender:(BOOL)s { (void)s; }
- (BOOL)skipRender { return NO; }
- (void)finish { }
- (NSUInteger)maxCommandBufferCount {
    return _rvSlots ? _rvLimit : 64;
}
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLCommandQueue") == 0 || strcmp(pn, "MTLCommandQueueSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label {
    return _label;
}
- (void)setLabel:(NSString *)label {
    if (_label) [_label release];
    _label = label ? [label retain] : nil;
}
@end

/* The device's compiler (-[_MTLDevice compiler]).
 *
 * Metal reflects a [[stitchable]] function (-[MTLFunction arguments] / -returnType, which
 * Core Image's CIKernelReflection reads for every CIKL and Metal Core Image kernel) by asking
 * the device's compiler: -reflectionWithFunction:options:0x20000000 sync:completionHandler:.
 * Apple's GPU drivers hand out an MTLCompiler that runs their back end in MTLCompilerService;
 * _MTLDevice's own -compiler is nil, so on V3D the request went to nil, the completion handler
 * never ran, and every stitchable function had no arguments and no return type (Core Image
 * then classifies the kernel wrongly and crashes in CIKernelReflection::consolidate).
 *
 * This compiler answers the stitchable reflection from the function's AIR
 * (mf_air_stitching_reflection: the !air.stitching_info metadata, serialised in the format
 * Metal's MTLStitchingReflectionDeserializer reads; byte-identical to Apple's compiler output in
 * test_air_stitch). It has no back end: other reflection requests complete with an
 * error. This reflection service has no compiled library cache. */
extern id dispatch_data_create(const void *buffer, size_t size, id queue, id destructor);
/* MTLCompiler -libraryCacheStats has the macOS 27 encoding {?=II}16@0:8. */
typedef struct {
    uint32_t first, second;
} MalumLibraryCacheStats;
@interface MalumV3DCompiler : NSObject {
  @public
    id _device;
}
@end
#define RV_STITCHING_REFLECTION                                                                              \
    0x20000000u /* the reflection option -[_MTLFunctionInternal arguments] sends */
@implementation MalumV3DCompiler
- (MalumLibraryCacheStats)libraryCacheStats {
    return (MalumLibraryCacheStats){0, 0};
}
- (id)device {
    return _device;
}
- (uint64_t)compilerFlags {
    return 0;
}
- (void)reflectionWithFunction:(id)fn
                       options:(NSUInteger)opts
                          sync:(BOOL)sync
             completionHandler:(void (^)(NSUInteger, id, id))handler {
    (void)sync; /* answered synchronously either way */
    char err[360];
    err[0] = '\0';
    void *blob = NULL;
    size_t n = 0;
    NSString *nm = fn && [fn respondsToSelector:@selector(name)] ? [fn name] : nil;
    const char *name = nm ? [nm UTF8String] : NULL;
    if (!(opts & RV_STITCHING_REFLECTION)) {
        snprintf(err, sizeof(err),
                 "reflection of %s (options 0x%lx): V3D has no Metal back-end compiler; "
                 "only stitchable-function reflection is available",
                 name ? name : "?", (unsigned long)opts);
    } else {
        id bc = fn && [fn respondsToSelector:@selector(bitcodeData)] ? [fn bitcodeData] : nil;
        const void *bytes = bc ? [bc bytes] : NULL;
        const NSUInteger len = bc ? [bc length] : 0;
        if (!bytes || !len)
            snprintf(err, sizeof(err), "stitching reflection of %s: the function has no AIR",
                     name ? name : "?");
        else if (mf_air_stitching_reflection(bytes, len, name, &blob, &n, err, sizeof(err)) != 0)
            blob = NULL;
    }
    id data =
        blob ? dispatch_data_create(blob, n, nil, nil /* DISPATCH_DATA_DESTRUCTOR_DEFAULT: copies */) : nil;
    free(blob);
    if (!data) {
        static int sLogs = 0;
        if (sLogs < 24) {
            ++sLogs;
            malum_public_log(err[0] ? err : "stitching reflection: out of memory");
        }
    }
    if (handler)
        handler(data ? 0 : 1, data,
                data ? nil : [NSString stringWithUTF8String:err[0] ? err : "out of memory"]);
    if (data) [data release];
}
/* The other forms of the request in macOS 27. There is no archive, pipeline library or compiler task to use here. */
- (void)reflectionWithFunction:(id)fn
                       options:(NSUInteger)opts
                          sync:(BOOL)sync
                binaryArchives:(id)binaryArchives
             completionHandler:(void (^)(NSUInteger, id, id))handler {
    (void)sync;
    (void)binaryArchives;
    [self reflectionWithFunction:fn options:opts sync:YES completionHandler:handler];
}
- (void)reflectionWithFunction:(id)fn
                       options:(NSUInteger)opts
                          sync:(BOOL)sync
                  compilerTask:(id)compilerTask
             completionHandler:(void (^)(NSUInteger, id, id))handler {
    (void)sync;
    (void)compilerTask;
    [self reflectionWithFunction:fn options:opts sync:YES completionHandler:handler];
}
- (void)reflectionWithFunction:(id)fn
                       options:(NSUInteger)opts
                          sync:(BOOL)sync
               pipelineLibrary:(id)pipelineLibrary
             completionHandler:(void (^)(NSUInteger, id, id))handler {
    (void)sync;
    (void)pipelineLibrary;
    [self reflectionWithFunction:fn options:opts sync:YES completionHandler:handler];
}
- (void)reflectionWithFunction:(id)fn
                       options:(NSUInteger)opts
                          sync:(BOOL)sync
                binaryArchives:(id)binaryArchives
                  compilerTask:(id)compilerTask
             completionHandler:(void (^)(NSUInteger, id, id))handler {
    (void)sync;
    (void)binaryArchives;
    (void)compilerTask;
    [self reflectionWithFunction:fn options:opts sync:YES completionHandler:handler];
}
- (void)reflectionWithFunction:(id)fn
                       options:(NSUInteger)opts
                          sync:(BOOL)sync
               pipelineLibrary:(id)pipelineLibrary
                  compilerTask:(id)compilerTask
             completionHandler:(void (^)(NSUInteger, id, id))handler {
    (void)sync;
    (void)pipelineLibrary;
    (void)compilerTask;
    [self reflectionWithFunction:fn options:opts sync:YES completionHandler:handler];
}
- (void)reflectionWithFunction:(id)fn
                       options:(NSUInteger)opts
                          sync:(BOOL)sync
               pipelineLibrary:(id)pipelineLibrary
                binaryArchives:(id)binaryArchives
             completionHandler:(void (^)(NSUInteger, id, id))handler {
    (void)sync;
    (void)pipelineLibrary;
    (void)binaryArchives;
    [self reflectionWithFunction:fn options:opts sync:YES completionHandler:handler];
}
- (void)reflectionWithFunction:(id)fn
                       options:(NSUInteger)opts
                          sync:(BOOL)sync
               pipelineLibrary:(id)pipelineLibrary
                binaryArchives:(id)binaryArchives
                  compilerTask:(id)compilerTask
             completionHandler:(void (^)(NSUInteger, id, id))handler {
    (void)sync;
    (void)pipelineLibrary;
    (void)binaryArchives;
    (void)compilerTask;
    [self reflectionWithFunction:fn options:opts sync:YES completionHandler:handler];
}
- (void)reflectionWithFunction:(id)fn
                       options:(NSUInteger)opts
             completionHandler:(void (^)(NSUInteger, id, id))handler {
    [self reflectionWithFunction:fn options:opts sync:YES completionHandler:handler];
}
- (void)reflectionWithFunction:(id)fn
                       options:(NSUInteger)opts
                  compilerTask:(id)compilerTask
             completionHandler:(void (^)(NSUInteger, id, id))handler {
    (void)compilerTask;
    [self reflectionWithFunction:fn options:opts sync:YES completionHandler:handler];
}
@end
