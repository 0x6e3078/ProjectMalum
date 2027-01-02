/* MTLFunction, MTLLibrary, pipeline, depth-stencil and sampler states, argument encoders.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
@implementation MalumV3DFunction
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (void)dealloc {
    if (_name) [_name release];
    if (_airName) [_airName release];
    free(_fcVals);
    [super dealloc];
}
- (NSString *)name {
    return _name;
}
- (NSString *)label {
    return _name;
}
- (void)setLabel:(NSString *)label {
    (void)label;
}
- (id)device {
    return _device;
}
- (NSUInteger)functionType {
    const char *s = _name ? [_name UTF8String] : NULL;
    if (s) {
        for (const char *p = s; *p; ++p) {
            if (p[0] == 'v' && p[1] == 'e' && p[2] == 'r' && p[3] == 't') return 1; /* Vertex */
            if (p[0] == 'f' && p[1] == 'r' && p[2] == 'a' && p[3] == 'g') return 2; /* Fragment */
        }
    }
    return 3; /* Kernel */
}
- (NSUInteger)patchType { return 0; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSUInteger)options { return 0; }
- (id)vertexAttributes { id c = objc_getClass("NSArray"); return c ? [c performSelector:@selector(array)] : nil; }
- (id)stageInputAttributes { id c = objc_getClass("NSArray"); return c ? [c performSelector:@selector(array)] : nil; }
- (id)functionConstantsDictionary { id c = objc_getClass("NSDictionary"); return c ? [c performSelector:@selector(dictionary)] : nil; }
- (id)newArgumentEncoderWithBufferIndex:(NSUInteger)idx {
    (void)idx;
    MalumV3DArgumentEncoder *ae = [[MalumV3DArgumentEncoder alloc] init];
    ae->_device = _device;
    return ae;
}
- (const void *)bitCodeHash {
    /* Fixed marker shared by functions in the built-in library. */
    static const uint8_t h[32] = {'P', 'E', 'C', 'T', 'I', 'N', 0, 1};
    return h;
}
@end

/* bytes of a function constant value of MTLDataType 'type' (vectors packed); 0: not a type a
 * function constant can have */
static unsigned malum_fc_size(NSUInteger type) {
    static const struct {
        unsigned dt, esz;
    } k[] = {{3, 4},  {16, 2}, {29, 4}, {33, 4}, {37, 2}, {41, 2},
             {45, 1}, {49, 1}, {53, 1}, {81, 8}, {85, 8}, {121, 2}};
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i)
        if (type >= k[i].dt && type < k[i].dt + 4u) return k[i].esz * (unsigned)(type - k[i].dt + 1u);
    return 0;
}
static uint32_t malum_fc_raw(const void *data, NSUInteger type) {
    uint32_t v = 0;
    if (!data) return 0;
    unsigned n = malum_fc_size(type);
    memcpy(&v, data, n && n < 4u ? n : 4u); /* the first 4 bytes, never past the value */
    return v;
}
static void malum_fn_keep_value(MalumV3DFunction *fn, const char *name, int idx, NSUInteger type,
                                const void *data) {
    const unsigned n = malum_fc_size(type);
    if (!data || (!name && idx < 0)) return;
    if (!(fn->_fcValCount & 15)) {
        struct RvFcVal *nv =
            (struct RvFcVal *)realloc(fn->_fcVals, sizeof(struct RvFcVal) * (size_t)(fn->_fcValCount + 16));
        if (!nv) return;
        fn->_fcVals = nv;
    }
    struct RvFcVal *v = &fn->_fcVals[fn->_fcValCount++];
    memset(v, 0, sizeof(*v));
    if (name) snprintf(v->name, sizeof(v->name), "%s", name);
    v->index = idx;
    v->dt = (unsigned)type;
    v->size = n;
    if (n && n <= sizeof(v->bytes)) memcpy(v->bytes, data, n);
}
static void malum_fn_capture_constants(MalumV3DFunction *fn, id vals) {
    if (!fn || !vals) return;
    for (int pass = 0; pass < 2; ++pass) {
        SEL sel = pass ? @selector(newNamedConstantArray) : @selector(newIndexedConstantArray);
        if (![vals respondsToSelector:sel]) continue;
        id arr = pass ? [vals newNamedConstantArray] : [vals newIndexedConstantArray];
        if (!arr) continue;
        NSUInteger n = [arr count];
        for (NSUInteger i = 0; i < n; ++i) {
            id e = [arr objectAtIndexedSubscript:i];
            if (!e || ![e respondsToSelector:@selector(dataType)] || ![e respondsToSelector:@selector(data)])
                continue;
            NSUInteger type = [e dataType];
            const void *data = [e data];
            int idx = -1;
            if (!pass) {
                if ([e respondsToSelector:@selector(index)]) idx = (int)[e index];
                malum_fn_keep_value(fn, NULL, idx, type, data);
            } else if ([e respondsToSelector:@selector(name)]) {
                NSString *nm = [e performSelector:@selector(name)];
                const char *c = nm ? [nm UTF8String] : NULL;
                malum_fn_keep_value(fn, c, -1, type, data);
                /* its index is the AIR's declaration of that name: resolved when a pipeline is
                 * made from the function (mf_air_resolve_constants) */
            }
            if (idx < 0 || idx >= 128) continue;
            fn->_fc[idx] = malum_fc_raw(data, type);
            fn->_fcSet[idx >> 6] |= 1ull << (idx & 63);
            ++fn->_fcCount;
        }
        [arr release];
    }
}
static id malum_lib_new_fn_fc(MalumV3DLibrary *lib, NSString *name, id vals) {
    MalumV3DFunction *fn = [lib newFunctionWithName:name];
    if (fn && malum_is_cls(fn, "MalumV3DFunction")) malum_fn_capture_constants(fn, vals);
    return fn;
}

@implementation MalumV3DLibrary
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)newFunctionWithName:(NSString *)name {
    MalumV3DFunction *fn = [[MalumV3DFunction alloc] init];
    fn->_device = _device;
    fn->_rvSrc = _rvSrc;
    fn->_name = name ? [name retain] : [[NSString stringWithUTF8String:"kernel_main"] retain];
    return fn;
}
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals error:(NSError **)err {
    if (err) *err = nil;
    return malum_lib_new_fn_fc(self, name, vals);
}
- (void)newFunctionWithName:(NSString *)name constantValues:(id)vals completionHandler:(void (^)(id, NSError *))handler {
    id fn = malum_lib_new_fn_fc(self, name, vals);
    if (handler) malum_invoke_block2((id)handler, fn, nil);
    if (fn) [fn release];
}
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals pipelineLibrary:(id)pl error:(NSError **)err {
    (void)pl;
    if (err) *err = nil;
    return malum_lib_new_fn_fc(self, name, vals);
}
- (void)newFunctionWithName:(NSString *)name constantValues:(id)vals pipelineLibrary:(id)pl completionHandler:(void (^)(id, NSError *))handler {
    (void)pl;
    id fn = malum_lib_new_fn_fc(self, name, vals);
    if (handler) malum_invoke_block2((id)handler, fn, nil);
    if (fn) [fn release];
}
/* a function named 'name' made from library function 'base' (a specialised name) */
static id malum_lib_new_fn_named(MalumV3DLibrary *lib, NSString *name, NSString *base, id vals) {
    MalumV3DFunction *fn = malum_lib_new_fn_fc(lib, name ? name : base, vals);
    const char *n8 = name ? [name UTF8String] : NULL, *b8 = base ? [base UTF8String] : NULL;
    if (fn && n8 && b8 && strcmp(n8, b8) && malum_is_cls(fn, "MalumV3DFunction"))
        fn->_airName = [base retain];
    return fn;
}
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals functionCache:(id)fc specializedName:(NSString *)sname error:(NSError **)err {
    (void)fc;
    if (err) *err = nil;
    return malum_lib_new_fn_named(self, sname, name, vals);
}
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals options:(NSUInteger)opts error:(NSError **)err {
    (void)opts;
    if (err) *err = nil;
    return malum_lib_new_fn_fc(self, name, vals);
}
- (id)newFunctionWithDescriptor:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    NSString *nm = nil, *base = nil;
    if (desc && [desc respondsToSelector:@selector(specializedName)]) nm = [desc performSelector:@selector(specializedName)];
    if (desc && [desc respondsToSelector:@selector(name)]) base = [desc performSelector:@selector(name)];
    id vals = (desc && [desc respondsToSelector:@selector(constantValues)])
                  ? [desc performSelector:@selector(constantValues)]
                  : nil;
    return malum_lib_new_fn_named(self, nm, base, vals);
}
- (void)newFunctionWithDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    NSError *err = nil;
    id fn = [self newFunctionWithDescriptor:desc error:&err];
    if (handler) malum_invoke_block2((id)handler, fn, err);
    if (fn) [fn release];
}
- (id)newIntersectionFunctionWithDescriptor:(id)desc error:(NSError **)err {
    return [self newFunctionWithDescriptor:desc error:err];
}
- (void)newIntersectionFunctionWithDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    [self newFunctionWithDescriptor:desc completionHandler:handler];
}
- (id)newExternFunctionWithName:(NSString *)name { return [self newFunctionWithName:name]; }
- (id)functionNames { id c = objc_getClass("NSArray"); return c ? [c performSelector:@selector(array)] : nil; }
- (NSInteger)type { return 0; }
- (NSString *)installName { return nil; }
- (BOOL)shaderValidationEnabled { return NO; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLLibrary") == 0 || strcmp(pn, "MTLLibrarySPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

/* the built-in library's self-test kernels: their own QPU code, dispatched by name */
static int rv_cs_selftest(const char *fn) {
    return fn && (!strcmp(fn, "cs_saxpy_f32") || !strcmp(fn, "malum_cs_saxpy") || !strcmp(fn, "saxpy") ||
                  !strcmp(fn, "cs_fill_u32") || !strcmp(fn, "malum_cs_fill") || !strcmp(fn, "fill_u32"));
}
@implementation MalumV3DComputePipelineState
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (void)dealloc {
    if (_rvLabel) [_rvLabel release];
    if (_mfcs) mfcs_pipeline_destroy((struct mfcs_pipeline *)_mfcs);
    if (_fnName) [_fnName release];
    [super dealloc];
}
- (id)device { return _device; }
/* AIR kernels: V3D runs 16-wide QPUs and workgroups of <= 256 invocations; a kernel that
 * only uses thread_position_in_grid takes any threadgroup up to 1024 (re-tiled by mfcs). */
/* a descriptor's maxTotalThreadsPerThreadgroup lowers it (Apple reports that value, e.g. 64 or 1000;
 * requiredThreadsPerThreadgroup leaves it alone - measured) */
- (NSUInteger)maxTotalThreadsPerThreadgroup {
    /* an app that names its limit gets it whenever such a group can run at all (MPSGraph: 512) */
    const NSUInteger own =
        _mfcs ? mfcs_pipeline_max_threads((struct mfcs_pipeline *)_mfcs) : rv_max_compute_threads();
    const NSUInteger most =
        _mfcs ? mfcs_pipeline_most_threads((struct mfcs_pipeline *)_mfcs) : rv_max_compute_threads();
    return !_rvMaxThreads ? own : _rvMaxThreads < most ? _rvMaxThreads : most;
}
- (NSUInteger)threadExecutionWidth {
    return _mfcs ? 16 : 32;
}
- (NSUInteger)staticThreadgroupMemoryLength {
    return _mfcs ? mfcs_pipeline_static_shared((struct mfcs_pipeline *)_mfcs) : 0;
}
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims {
    if (_mfcs) {
        uint32_t pb = mfcs_pipeline_imageblock_pixel_bytes((struct mfcs_pipeline *)_mfcs);
        return pb ? ((dims.width * dims.height * (NSUInteger)pb + 15u) & ~15u) : 0;
    }
    return dims.width * dims.height * 8u;
}
- (NSString *)label {
    return _rvLabel ? _rvLabel : _fnName;
}
- (BOOL)supportIndirectCommandBuffers {
    return NO;
}
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && strcmp(pn, "MTLComputePipelineState") == 0) return YES;
    return [super conformsToProtocol:aProtocol];
}
@end

static uint8_t *argument_field(MalumV3DArgumentEncoder *encoder, NSUInteger index) {
    MalumV3DBuffer *buffer = encoder->_argBuf;
    return buffer ? malum_argument_slot(buffer->_contents, buffer->_length, encoder->_argOff, index) : NULL;
}

@implementation MalumV3DArgumentEncoder
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (void)dealloc {
    if (_argBuf) [_argBuf release];
    if (_label) [_label release];
    [super dealloc];
}
- (id)device { return _device; }
- (NSUInteger)encodedLength {
    return MALUM_ARGUMENT_BYTES;
}
- (NSUInteger)alignment {
    return MALUM_ARGUMENT_ALIGN;
}
- (void)setArgumentBuffer:(id)buf offset:(NSUInteger)off {
    malum_assign_retained((id *)&_argBuf, buf, "MalumV3DBuffer");
    if (_argBuf) rv_buf_cpu(_argBuf);
    _argOff = off;
}
- (void)setArgumentBuffer:(id)buf startOffset:(NSUInteger)off arrayElement:(NSUInteger)el {
    [self setArgumentBuffer:buf offset:malum_argument_offset(off, el)];
}
// Keep the Objective-C selector at the call sites for the Pi's selector table.
#define RV_ARGUMENT_BASE(b) (MALUM_GPU_BINDS_BY_HANDLE ? rv_argument_token(b) : [(b) gpuAddress])
// The CPU resolves argument entries before dispatch. Give each live BO a disjoint
// range above user pointers, including unmapped private buffers. Never submit this value.
static inline uint64_t rv_argument_token(MalumV3DBuffer *b) {
    if (!b->_boHandle) return (uintptr_t)b->_contents;
    return (1ULL << 63) | ((uint64_t)b->_boHandle << 30) | rv_heap_base(b);
}

- (void)setBuffer:(id)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    uint8_t *field = argument_field(self, idx);
    if (!field) return;
    MalumV3DBuffer *b = buf;
    if (MALUM_GPU_BINDS_BY_HANDLE && b && off >= b->_length) {
        malum_encode(field, UINT64_MAX); // Reject on resolution instead of aliasing the next buffer.
        return;
    }
    malum_encode(field, b ? RV_ARGUMENT_BASE(b) + off : 0);
}
- (void)setBuffers:(const id *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setBuffer:(bufs ? bufs[i] : nil) offset:(offs ? offs[i] : 0) atIndex:r.location + i];
}
- (void)setTexture:(id)tex atIndex:(NSUInteger)idx {
    uint8_t *field = argument_field(self, idx);
    if (field) malum_encode(field, tex ? [(MalumV3DTexture *)tex gpuResourceID] : 0);
}
- (void)setTextures:(const id *)texs withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setTexture:(texs ? texs[i] : nil) atIndex:r.location + i];
}
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx {
    uint8_t *field = argument_field(self, idx);
    if (field) malum_encode(field, s != nil);
}
- (void)setSamplerStates:(const id *)s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setSamplerState:(s ? s[i] : nil) atIndex:r.location + i];
}
- (void *)constantDataAtIndex:(NSUInteger)idx {
    uint8_t *field = argument_field(self, idx);
    return field ? field : _scratch;
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

@implementation MalumV3DRenderPipelineState
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (void)dealloc {
    if (_label) [_label release];
    if (_vertName) [_vertName release];
    if (_fragName) [_fragName release];
    if (_mfrp) mfrp_pipeline_destroy((struct mfrp_pipeline *)_mfrp);
    free(_rvAir);
    if (_rvTileCs) [_rvTileCs release];
    [super dealloc];
}
- (id)device { return _device; }
/* tile render pipelines: the tile function's limits (0 for other pipelines, which have none) */
- (NSUInteger)maxTotalThreadsPerThreadgroup {
    return _rvTileCs ? [(MalumV3DComputePipelineState *)_rvTileCs maxTotalThreadsPerThreadgroup] : 0;
}
- (BOOL)threadgroupSizeMatchesTileSize {
    return _rvTileTgMatch;
}
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLRenderPipelineState") == 0 || strcmp(pn, "MTLRenderPipelineStateSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
@end

@implementation MalumV3DDepthStencilState
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (id)device { return _device; }
@end

@implementation MalumV3DSamplerState
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (id)device { return _device; }
@end
