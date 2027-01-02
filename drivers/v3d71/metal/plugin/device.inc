/* MTLDevice: limits, and making buffers, textures, libraries and pipelines.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* The iOS Simulator's Metal host. CoreSimulator runs two SimMetalHost XPC services per booted
 * device ("SimMetalHost (<device>: render-server)" for the simulated backboardd, "SimMetalHost
 * (<device>: default)" for the simulated apps); each replays the simulated device's Metal calls
 * on this one. They differ from applications in two ways, both limited to them:
 * - they stop before replaying anything unless the host device is in an Apple GPU family
 *   (rv_claims_apple_families);
 * - the simulated CoreAnimation's shader libraries are iOS Simulator metallibs, which Metal's
 *   loader refuses on this device unless their header is retagged (metallib_retag.h). */
#include "metallib_retag.h"
#include "opengl.h"
static BOOL rv_is_sim_metal_host(void) {
    static int sIs = -1;
    int is = __atomic_load_n(&sIs, __ATOMIC_RELAXED);
    if (is < 0) {
        is = malum_has_prefix(getprogname(), "SimMetalHost") ? 1 : 0;
        __atomic_store_n(&sIs, is, __ATOMIC_RELAXED);
    }
    return is ? YES : NO;
}
/* processes that get Apple1..Apple7 from -supportsFamily: (applications get Common1 only) */
static BOOL rv_claims_apple_families(void) {
    return rv_is_sim_metal_host();
}
/* The code calling -supportsFamily: is WebKit's WebGL: the check in WebCore whether WebGL can run at all, or
 * ANGLE, which runs it. 'ra' is the method's return address (both call it, neither jumps to it). */
static BOOL rv_caller_is_webgl(const void *ra) {
    MalumDlInfo di;
    if (!ra || !dladdr(ra, &di) || !di.dli_fname) return NO;
    const char *name = strrchr(di.dli_fname, '/');
    name = name ? name + 1 : di.dli_fname;
    return strcmp(name, "WebCore") == 0 || strcmp(name, "libANGLE-shared.dylib") == 0;
}
static void rv_sim_host_note(void) {
    static int sLogged = 0;
    if (__atomic_exchange_n(&sLogged, 1, __ATOMIC_RELAXED)) return;
    char b[200];
    snprintf(b, sizeof(b),
             "%s: iOS Simulator Metal host: Apple GPU families 1-7 reported, simulator metallibs "
             "loaded as macOS",
             getprogname());
    malum_public_log(b);
}
/* A copy of a library's data with its header retagged as macOS, as dispatch data (Metal's
 * library builder maps the argument with the dispatch data API: an NSMutableData crashed there),
 * or nil when data needs no retag. The caller releases it. */
static id rv_sim_retagged_library_data(id data) {
    if (!data || ![data respondsToSelector:@selector(length)] || ![data respondsToSelector:@selector(bytes)])
        return nil;
    const NSUInteger len = [data length];
    if (len < MALUM_MTLB_HEADER_MIN) return nil;
    const uint8_t *src = (const uint8_t *)[data bytes];
    if (!malum_mtlb_needs_macos_retag(src, len)) return nil;
    uint8_t *copy = (uint8_t *)malloc(len);
    if (!copy) return nil;
    memcpy(copy, src, len);
    malum_mtlb_retag_macos(copy, len);
    id dd = dispatch_data_create(copy, len, nil, nil /* DISPATCH_DATA_DESTRUCTOR_DEFAULT: copies */);
    free(copy);
    if (dd) rv_sim_host_note();
    return dd;
}

/* An add-on's device for WindowServer or an app (kernel hook: addon_slot.h). Nil without one, or when it declines. */
static id rv_addon_device(const char *symbol, mach_port_t port) {
    void *bundle = dlopen(ADDON_DESKTOP_BUNDLE, 5 /* RTLD_LAZY | RTLD_LOCAL */);
    id (*make)(uint32_t) = bundle ? (id(*)(uint32_t))dlsym(bundle, symbol) : NULL;
    return make ? make(port) : nil;
}

@implementation MalumV3DMTLDevice
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
/* MTLAddDevice sends these to every new device in a process that runs code built for another platform
 * (Maps is one), so that libraries for that platform can be loaded. Without them Maps aborts on an
 * unrecognized selector while registering the device. Our compiler takes AIR from any platform.
 * The iOS Simulator's Metal host replays another platform's libraries, so it always allows them. */
- (BOOL)allowLibrariesFromOtherPlatforms {
    return _allowLibrariesFromOtherPlatforms || rv_is_sim_metal_host();
}
- (void)setAllowLibrariesFromOtherPlatforms:(BOOL)allow {
    _allowLibrariesFromOtherPlatforms = allow;
}
/* The kernel announces a scaler that processes HDR, without which QuartzCore offers no HDR modes, but nothing
 * can use it. QuartzCore's own setting makes it adapt HDR videos on the GPU. Ported from Pectin (8faf196d, MIT). */
static void rv_hdr_videos_on_gpu(void) {
    static int done;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    const char *(*option)(unsigned) =
        (const char *(*)(unsigned))dlsym((void *)-2, "CAGetDebugOptionEnvVariableName");
    const char *(*value)(unsigned) =
        (const char *(*)(unsigned))dlsym((void *)-2, "CAGetDebugValueEnvVariableName");
    void (*setOption)(unsigned, unsigned) =
        (void (*)(unsigned, unsigned))dlsym((void *)-2, "CASetDebugOption");
    void (*setValue)(unsigned, unsigned) = (void (*)(unsigned, unsigned))dlsym((void *)-2, "CASetDebugValue");
    if (!option || !value || !setOption || !setValue) return;
    const unsigned forced = 62, which = 65, gpu = 2;
    const char *a = option(forced), *b = value(which);
    if (!a || strcmp(a, "CA_FORCE_PREFERRED_TONEMAP_ACCELERATOR") || !b ||
        strcmp(b, "CA_PREFERRED_TONEMAP_ACCELERATOR")) {
        malum_public_log("QuartzCore has no setting for HDR videos on the GPU");
        return;
    }
    setValue(which, gpu);
    setOption(forced, 1);
}
/* With malum_hdr, WindowServer is told that this is no VM (malum_hv_vmm_present_hook). It then draws an SDR desktop in
 * Apple's 10-bit formats (550, 552), which nothing here handles, and gives a video a display layer of its own, which
 * the display driver refuses. With these settings it does both as in a VM. Without malum_hdr they stay off: virtual
 * displays (AirPlay, Sidecar) would get RGBA16Float too. */
static void rv_composite_as_in_vm(void) {
    int vm = 1;
    size_t size = sizeof vm;
    if (sysctlbyname("kern.hv_vmm_present", &vm, &size, NULL, 0) || vm) return;
    static const struct {
        unsigned number;
        const char *name;
    } settings[] = {{22, "CA_DISABLE_DETACHED"}, {127, "CA_FORCE_FP16_FRAMEBUFFER"}};
    const char *(*option)(unsigned) =
        (const char *(*)(unsigned))dlsym((void *)-2, "CAGetDebugOptionEnvVariableName");
    void (*setOption)(unsigned, unsigned) =
        (void (*)(unsigned, unsigned))dlsym((void *)-2, "CASetDebugOption");
    if (!option || !setOption) return;
    for (size_t i = 0; i < sizeof settings / sizeof *settings; i++) {
        const char *name = option(settings[i].number);
        if (name && !strcmp(name, settings[i].name)) {
            setOption(settings[i].number, 1);
            continue;
        }
        char message[96];
        snprintf(message, sizeof message, "QuartzCore's setting %u isn't %s", settings[i].number,
                 settings[i].name);
        malum_public_log(message);
    }
}

- (instancetype)initWithAcceleratorPort:(mach_port_t)port { return [self initWithAcceleratorPort:port options:0]; }
- (instancetype)initWithAcceleratorPort:(mach_port_t)port options:(uint64_t)opts {
    (void)opts;
    rv_hdr_videos_on_gpu();
    const char *prog = getprogname();
    if (prog && strcmp(prog, "WindowServer") == 0) {
        if (getenv("MALUM_NO_METAL_WS")) {
            return nil;
        }
        id addon = rv_addon_device(ADDON_DESKTOP_SYMBOL, port);
        if (addon) return addon;
        gDev.isWindowServer = 1;
        gIsWindowServer = 1;
        rv_composite_as_in_vm();
        /* one background compile at a time in WindowServer, set before its first pipeline (a
         * compile uses up to three threads: fragment, coordinate and vertex shader, at utility
         * QoS); the Pi 5 has four cores and WindowServer's frames need theirs. */
        mfrp_set_compile_threads(MALUM_GPU_WS_COMPILE_THREADS);
        /* render passes and the compositor share the kernel queue (rv_ws_ordered) */
        if (MALUM_GPU_HAS_COMPOSITOR) {
            mfrp_set_foreign_wait(mfws_wait_queued);
            mfws_set_pre_flush(rv_ws_pre_flush);
        }
        if (MALUM_GPU_HAS_IOKIT_DIAG && MALUM_GRAPHICS_DIAGNOSTICS) mf_waitstat_set_extra(rv_ws_gpu_report);
    } else {
        /* Apps can opt out with MALUM_NO_METAL_APP.
         * Do NOT call [self release] before [super init], as -[_MTLDevice dealloc] calls dispatch_release() on NULL ivars. */
        if (getenv("MALUM_NO_METAL_APP")) return nil;
        id addon = access(ADDON_APPS_LIST, 0 /* F_OK */) == 0 ? rv_addon_device(ADDON_APP_SYMBOL, port) : nil;
        if (addon) return addon;
    }
    gDev.useHwBo = (!gDev.isWindowServer && !getenv("MALUM_CPU_ONLY")) ? 1 : 0;
    self = [super init];
    if (!self) return nil;
    mach_port_t conn = gDev.conn;
    const BOOL opening = !conn;
    uint64_t registryID = 0;
    if (MALUM_GPU_REQUIRE_REGISTRY_ID && (IORegistryEntryGetRegistryEntryID(port, &registryID) ||
                                          !registryID || (!opening && registryID != gDev.registryID))) {
        [self release];
        return nil;
    }
    if (opening && malum_open_gpu(port, &conn) != KERN_SUCCESS) {
        [self release];
        return nil;
    }
    MalumGpuInfo info;
    if (!malum_probe_gpu(conn, &info)) {
        if (opening) IOServiceClose(conn);
        [self release];
        return nil;
    }
    gDev.accelPort = port;
    gDev.conn = conn;
    if (MALUM_GPU_REQUIRE_REGISTRY_ID)
        gDev.registryID = registryID;
    else
        IORegistryEntryGetRegistryEntryID(port, &gDev.registryID);
    gDev.ver = info.ver;
    gDev.iprev = info.iprev;
    gDev.totalQpus = info.total_qpus;
    /* The 3D/2D engine context (about 10 MB of GPU buffers) serves WindowServer's compositor and
     * the experimental application render passes (MALUM_METAL_APP); application compute
     * pipelines use mfcs, which allocates on first use. */
    if (MALUM_GPU_HAS_V3D_RENDERER && !gDev.hwCtx.initialized && !getenv("MALUM_CPU_ONLY") &&
        (gDev.isWindowServer || getenv("MALUM_METAL_APP"))) {
        if (gDev.iprev && malum_initialize(&gDev.hwCtx, gDev.conn, &info)) {
            char msg[96];
            snprintf(msg, sizeof(msg), "V3D %u.%u.%u HW %u-QPU 3D/2D ENGINE ONLINE!", gDev.ver / 10,
                     gDev.ver % 10, gDev.iprev, gDev.totalQpus);
            malum_public_log(msg);
        }
    }
    if (malum_scanout_mapped() && gDev.isWindowServer && !gDev.displayDirectedSwaps && gDev.conn &&
        !getenv("MALUM_CPU_ONLY")) {
        uint64_t version = 2u, outputs = 0u;
        uint32_t count = 1u;
        if (IOConnectCallScalarMethod(gDev.conn, MALUM_ENABLE_DISPLAY_SWAPS, &version, 1u, &outputs,
                                      &count) == KERN_SUCCESS &&
            count == 1u && outputs == 2u) {
            gDev.displayDirectedSwaps = 1;
            MALUM_TRACE("IOMFB display-directed hardware swaps enabled");
        }
    }
    if (malum_scanout_mapped() && gDev.isWindowServer && gDev.conn && !gDisplay.cpu[0] &&
        malum_refresh_display(&gDisplay, gDev.conn) == MalumDisplayReplaced) {
        MALUM_TRACE("Mapped display %ux%u pitch=%u size=%u gpuVa=0x%x", gDisplay.mode.width,
                    gDisplay.mode.height, gDisplay.mode.pitch, gDisplay.mode.size, gDisplay.gpuVa);
    }
    return self;
}
/* MTLCopyDeviceForRegistryID asks the accelerator for the outermost device. Without this the
 * lookup returns nil and VFX crashes building the lock-screen avatar (loginwindow restart loop). */
- (void)_setDeviceWrapper:(id)wrapper {
    _wrapper = wrapper;
}
- (id)_deviceWrapper {
    id wrapper = _wrapper;
    return wrapper ? [wrapper _deviceWrapper] : self;
}
- (void)_setAcceleratorService:(id)svc { gDev.accelService = svc; }
- (id)_acceleratorService { return gDev.accelService; }
- (mach_port_t)acceleratorPort { return gDev.accelPort; }
- (void)_purgeDevice { }
- (id)compiler {
    static MalumV3DCompiler *sCompiler = nil;
    if (!sCompiler) {
        MalumV3DCompiler *c = [[MalumV3DCompiler alloc] init];
        c->_device = self;
        if (!__sync_bool_compare_and_swap(&sCompiler, nil, c)) [c release];
    }
    return sCompiler;
}
/* G3: Metal reads featureProfile to pick the compiler's LLVM version and a metallib's AIR slice:
 * 10000-10002 (and below 8) are the profiles it treats as frozen (_MTLDeviceIsFrozen), i.e. not a
 * current Apple GPU (an M5 answers 12). Measured on a Mac: QuartzCore's and SkyLight's libraries
 * give the same AIR under 10001 as under the GPU's own profile, and Metal source of every language
 * version (2.0-4.0) still compiles. */
- (NSUInteger)featureProfile { return 10001; }
- (void)initFeatureQueries { }
- (id)architecture {
    static MalumV3DArchitecture *sArch = nil;
    if (!sArch) sArch = [[MalumV3DArchitecture alloc] init];
    return sArch;
}
- (NSString *)vendorName {
    return [NSString stringWithUTF8String:MALUM_GPU_VENDOR_NAME];
}
- (NSString *)familyName {
    return [NSString stringWithUTF8String:MALUM_GPU_FAMILY_NAME];
}
- (NSString *)productName {
    if (!gDev.ver) return [NSString stringWithUTF8String:MALUM_GPU_PRODUCT_NAME];
    char name[80];
    snprintf(name, sizeof(name), MALUM_GPU_PRODUCT_FMT, gDev.ver / 10, gDev.ver % 10, gDev.iprev);
    return [NSString stringWithUTF8String:name];
}
/* Such an attachment can be cleared and tested but not loaded or stored here (rp_zs_attachment), and an
 * application that is told YES takes it for its depth buffers: ANGLE does for every WebGL context with
 * depth and stencil. Told NO it takes Depth32Float_Stencil8, which does all of it. WindowServer keeps
 * the answer it was brought up with. */
- (BOOL)isDepth24Stencil8PixelFormatSupported {
    return gIsWindowServer ? YES : NO;
}
- (NSUInteger)readWriteTextureSupport { return 1; }
- (NSUInteger)argumentBuffersSupport {
    return 0; /* Tier 1: no Tier 2 (C3, B10) */
}
/* G4: threadgroup memory lives in a GPU buffer (no on-chip shared memory on V3D); mfcs places a
 * dispatch's [[threadgroup(n)]] buffers at the lengths set (setThreadgroupMemoryLength:atIndex:)
 * and refuses a dispatch above this in all */
- (NSUInteger)maxThreadgroupMemoryLength {
    return MFCS_MAX_THREADGROUP_MEMORY;
}
- (NSUInteger)maxArgumentBufferSamplerCount { return 96; }
- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)areProgrammableSamplePositionsSupported { return NO; }
- (BOOL)areBarycentricCoordsSupported { return NO; }
- (BOOL)isBCTextureCompressionSupported { return NO; }
- (NSUInteger)location { return 0; }
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)maxTransferRate { return 0; }
- (uint64_t)peerGroupID { return 0; }
- (uint32_t)peerCount { return 0; }
- (uint32_t)peerIndex { return 0; }
- (id)counterSets { return nil; }
- (BOOL)supportsCounterSampling:(NSUInteger)pt { (void)pt; return NO; }
/* the V3D TMU cannot filter 32-bit float (Mesa v3dvx_formats.c); no multisample textures (C11) */
- (BOOL)supports32BitFloatFiltering {
    return NO;
}
- (BOOL)supports32BitMSAA {
    return NO;
}
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsNonUniformThreadgroupSize { return YES; }
- (BOOL)supportsFunctionPointersFromRender { return NO; }
- (BOOL)supportsPullModelInterpolation { return NO; }
- (BOOL)supportsShaderBarycentricCoordinates { return NO; }
- (BOOL)supportsFunctionPointers { return NO; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supportsRaytracing { return NO; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
/* On this Mac both are the same reading of the
 * mach_absolute_time clock in nanoseconds (CLOCK_UPTIME_RAW; measured: cpu == gpu). The GPU time
 * this device reports (GPUStartTime / GPUEndTime) is on that clock too, so the GPU timestamp is the
 * same reading. */
- (void)sampleTimestamps:(uint64_t *)cpu gpuTimestamp:(uint64_t *)gpu {
    static struct MalumTimebase tb = {0, 0};
    if (!tb.denom) mach_timebase_info(&tb);
    const uint64_t t = mach_absolute_time();
    const uint64_t ns = tb.numer && tb.denom ? (uint64_t)(((unsigned __int128)t * tb.numer) / tb.denom) : t;
    if (cpu) *cpu = ns;
    if (gpu) *gpu = ns;
}
- (void)dealloc { [super dealloc]; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLDevice") == 0 || strcmp(pn, "MTLDeviceSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)name {
    return [self productName];
}
- (uint64_t)registryID {
    return gDev.registryID || MALUM_GPU_REQUIRE_REGISTRY_ID ? gDev.registryID : 0x27127107ULL;
}
- (BOOL)hasUnifiedMemory { return YES; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
/* three quarters of the memory, at most the 4 GB that the V3D can address */
- (uint64_t)recommendedMaxWorkingSetSize {
    return [self sharedMemorySize];
}
/* an eighth of the memory: 1 GB (the kernel's limit) with 8 GB, 512 MB with 4 GB */
- (NSUInteger)maxBufferLength {
    if (MALUM_GPU_BUFFER_LIMIT) return MALUM_GPU_BUFFER_LIMIT;
    extern int sysctlbyname(const char *, void *, size_t *, void *, size_t);
    uint64_t m = 0;
    size_t n = sizeof(m);
    return sysctlbyname("hw.memsize", &m, &n, NULL, 0) == 0 && m > (6ULL << 30) ? 1024UL * 1024UL * 1024UL
                                                                                : 512UL * 1024UL * 1024UL;
}
- (NSUInteger)currentAllocatedSize { return (NSUInteger)gDev.allocatedBytes; }
- (MTLSize)maxThreadsPerThreadgroup {
    if (MALUM_GPU_MAX_COMPUTE_THREADS) {
        MTLSize s = {MALUM_GPU_MAX_COMPUTE_THREADS, MALUM_GPU_MAX_COMPUTE_THREADS,
                     MALUM_GPU_MAX_COMPUTE_THREADS};
        return s;
    }
    const NSUInteger n = rv_max_compute_threads();
    MTLSize s = {n, n, n};
    return s;
}
/* Memory the GPU works in: system RAM (no VRAM), bounded by V3D's 32-bit MMU address space;
 * 3/4 of RAM is left to the GPU like on other unified-memory Macs. */
- (uint64_t)sharedMemorySize {
    if (MALUM_GPU_VM_LIMIT) return MALUM_GPU_VM_LIMIT;
    uint64_t mem = 0;
    size_t len = sizeof(mem);
    if (sysctlbyname("hw.memsize", &mem, &len, NULL, 0) != 0 || !mem) mem = 4ULL << 30;
    uint64_t gpu = mem / 4 * 3;
    return gpu < (4ULL << 30) ? gpu : (4ULL << 30);
}
- (uint64_t)dedicatedMemorySize {
    return 0;
}
/* compute binding limits of the AIR kernel path (mfcs.h) */
- (NSUInteger)maxComputeBuffers {
    return 31;
}
- (NSUInteger)maxComputeTextures {
    return 16;
}
- (NSUInteger)maxComputeSamplers {
    return 16;
}
- (NSUInteger)maxComputeThreadgroupMemory {
    return MFCS_MAX_THREADGROUP_MEMORY;
}
- (BOOL)supportsFamily:(NSInteger)family {
    /* Mac1/Mac2 imply BC texture compression (none here: isBCTextureCompressionSupported NO),
     * Common2 and Common3 more than this device has (indirect command buffers):
     * applications get Common1 only. Indirect draws and
     * dispatches themselves work (read at execution time) */
    if (family == 3001) return YES;
    /* The iOS Simulator's Metal host asks for Apple1 to Apple8 (1001-1008) and gives up on the
     * host GPU unless one of them is supported; Apple1-Apple7 is the set the simulator was
     * brought up with on this device. Its other capability queries get the usual answers. */
    if (family >= 1001 && family <= 1007 && rv_claims_apple_families()) {
        rv_sim_host_note();
        return YES;
    }
    /* WindowServer: QuartzCore picks its renderer from Apple1..Apple4 when the context is made.
     * Apple1 selects the half-precision shader variants the hand paths match ("Xhfcu",
     * "Kbds_*Xh*"); Apple4 selects compute backdrop capture and blur instead of the fragment
     * fallback, which takes about twice the render passes. QuartzCore uses none of the
     * features these families imply that V3D lacks. "wsfam" in malum_off: Common1 only, as
     * for applications (read when WindowServer starts). */
    if (gIsWindowServer && family >= 1001 && family <= 1004 && !rv_off("wsfam")) return YES;
    /* WebKit has no WebGL without Mac2, and asks for nothing between that and none. Of what the family
     * promises, WebKit's two callers use: 4x multisampling, instancing with base vertex and instance,
     * texture swizzles, non-uniform dispatches, passes without attachments, argument buffers of
     * uniform blocks, occlusion queries (all here); block compressed textures (asked separately: NO); and what is not
     * here and ends the command buffer with an error: more than four colour attachments.
     * Everybody else, CoreGraphics and QuartzCore in the same process included, keeps
     * the answer of this device. "webglfam" in malum_off: no WebGL, as before. */
    if (family == 2002 && rv_caller_is_webgl(__builtin_return_address(0)) && !rv_off("webglfam")) {
        static int sLogged = 0;
        if (!__atomic_exchange_n(&sLogged, 1, __ATOMIC_RELAXED))
            malum_public_log("V3D: Mac2 reported to WebKit's WebGL");
        return YES;
    }
    return NO;
}
/* the MTLFeatureSet values (iOS, tvOS, macOS GPU families 1/2): all of them imply features this
 * device lacks (BC or PVRTC texture compression) */
- (BOOL)supportsFeatureSet:(NSUInteger)fs {
    (void)fs;
    return NO;
}
/* V3D's tile buffer holds 1 or 4 samples per pixel (TILE_RENDERING_MODE_CFG multisample_mode_4x);
 * 4x textures, render passes, resolves, sample masks, per-sample shading and texture2d_ms reads */
- (BOOL)supportsTextureSampleCount:(NSUInteger)count {
    return count == 1 || (MALUM_GPU_MAX_SAMPLE_COUNT > 1u && count == MALUM_GPU_MAX_SAMPLE_COUNT);
}
/* The encoder and pipeline accept one view. V3D has no multiview support. */
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count {
    return count == 1;
}
/* V3D's 4x sample positions (fixed: no programmable positions; Mesa v3d_get_sample_position for
 * V3D 4.2+: x = 0.5 + {-1, 3, -3, 1}[i] / 8, y = 1/8 + i / 4), in the same order as this Mac's GPU
 * reports and renders its own (ms_capture): (0.375, 0.125), (0.875, 0.375), (0.125, 0.625),
 * (0.625, 0.875) */
- (void)getDefaultSamplePositions:(MTLSamplePosition *)pos count:(NSUInteger)count {
    static const float p4[4][2] = {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};
    for (NSUInteger i = 0; pos && i < count; ++i) {
        pos[i].x = count == 4 ? p4[i][0] : 0.5f;
        pos[i].y = count == 4 ? p4[i][1] : 0.5f;
    }
}
- (id)newCommandQueue {
    return [self newCommandQueueWithMaxCommandBufferCount:64];
}
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCount {
    MalumV3DCommandQueue *q = [[MalumV3DCommandQueue alloc] init];
    const char *async = gIsWindowServer ? NULL : getenv("MALUM_ASYNC_CB");
    if (async && !strcmp(async, "1")) {
        q->_rvLimit = maxCount ? maxCount : 64;
        if (q->_rvLimit > ((NSUInteger)-1 >> 1) ||
            !(q->_rvSlots = dispatch_semaphore_create((intptr_t)q->_rvLimit))) {
            [q release];
            return nil;
        }
    }
    q->_device = self;
    q->_conn = gDev.conn;
    return q;
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options {
    if (MALUM_GPU_BUFFER_LIMIT && length > MALUM_GPU_BUFFER_LIMIT) return nil;
    /* private storage (2 << 4): the app gets no pointer, so the CPU maps it only if the driver needs to */
    return [[MalumV3DBuffer alloc] initWithDevice:self
                                             conn:gDev.conn
                                           length:length
                                            noMap:!gIsWindowServer && (options & 0xF0u) == 0x20u];
}
- (id)newBufferWithBytes:(const void *)ptr length:(NSUInteger)length options:(NSUInteger)options {
    MalumV3DBuffer *b = [self newBufferWithLength:length options:options];
    if (b && ptr && length) {
        if (rv_buf_cpu(b)) memcpy(b->_contents, ptr, length);
        NSRange r = {0, length};
        [b didModifyRange:r];
    }
    return b;
}
- (id)newBufferWithBytesNoCopy:(void *)ptr
                        length:(NSUInteger)length
                       options:(NSUInteger)options
                   deallocator:(id)dealloc {
    if (MALUM_GPU_BUFFER_LIMIT && length > MALUM_GPU_BUFFER_LIMIT) return nil;
    (void)options;
    if (!ptr || !length) return [self newBufferWithLength:(length ? length : 4096) options:options];
    return [[MalumV3DBuffer alloc] initNoCopyWithDevice:self bytes:ptr length:length deallocator:dealloc];
}
/* Every pair of sizes once, outside the trace limit of MALUM_TRACE. Diagnostic builds also write them to a
 * file of their own, started anew by each WindowServer. */
static void rv_log_size_pair(const struct malum_size_pair *pair, uint32_t sid, NSUInteger pf) {
    static rv_sd_lock_t lock;
    static struct malum_size_pair seen[MALUM_SIZE_PAIRS];
    static unsigned count;
    os_unfair_lock_lock(&lock);
    const bool first = malum_size_first(seen, &count, pair);
    const unsigned n = count;
    os_unfair_lock_unlock(&lock);
    if (!first) return;
    char b[200];
    snprintf(b, sizeof(b), "IOSurface texture %u of %u: asked %ux%u, surface %ux%u, pf %lu, sid %u (%s)", n,
             MALUM_SIZE_PAIRS, pair->asked_w, pair->asked_h, pair->surface_w, pair->surface_h,
             (unsigned long)pf, sid, pair->used ? "asked size used" : "surface size kept");
    malum_public_log(b);
    if (MALUM_GRAPHICS_DIAGNOSTICS) {
        static MalumLog sizes = {"/private/tmp/malum_surface_sizes.log",
                                 -1,
                                 MALUM_LOG_REPLACE,
                                 0644,
                                 MALUM_SIZE_PAIRS,
                                 240,
                                 false,
                                 false};
        os_unfair_lock_lock(&lock);
        malum_record(&sizes, b);
        os_unfair_lock_unlock(&lock);
    }
}
/* Keep IOSurface failures visible to every client, including WindowServer. */
static void rv_iosurface_refused(uint32_t sid, const char *why) {
    static int sLogs = 0;
    if (sLogs >= 16) return;
    ++sLogs;
    char b[160];
    snprintf(b, sizeof(b), "IOSurface texture (surface %u) refused: %s", sid, why);
    malum_public_log(b);
}
static BOOL rv_pf_known(NSUInteger pf, BOOL iosurface) {
    /* 2-plane formats: only over an IOSurface, whose planes they read */
    if (malum_block_side(pf) > 1) return !iosurface && malum_compressed_supported(pf);
    if (pf >= 505u && pf <= 507u) return iosurface && gIsWindowServer;
    if (pf == 543u) return iosurface; /* 'x420', raw values: for compute (HDRProcessing) */
    if (pf == 500u || pf == 502u || pf == 503u || pf == 550u || pf == 551u) return iosurface;
    switch (pf) {
    case 1:
    case 10:
    case 11:
    case 12:
    case 13:
    case 14: /* 8-bit */
    case 20:
    case 22:
    case 23:
    case 24:
    case 25:
    case 30:
    case 31:
    case 32:
    case 33:
    case 34:
    case 40:
    case 41:
    case 42:
    case 43:
    case 240:
    case 241:
    case 501:
    case 562: /* 16-bit */
    case 53:
    case 54:
    case 55:
    case 60:
    case 62:
    case 63:
    case 64:
    case 65:
    case 70:
    case 71:
    case 72:
    case 73:
    case 74:
    case 75:
    case 80:
    case 81:
    case 90:
    case 91:
    case 92:
    case 93:
    case 94:
    case 554:
    case 555: /* 32-bit */
    case 250:
    case 252:
    case 253:
    case 255:
    case 260: /* depth / stencil */
    case 103:
    case 104:
    case 105:
    case 110:
    case 112:
    case 113:
    case 114:
    case 115:
    case 552:
    case 553:
    case 123:
    case 124:
    case 125: /* 64/128-bit */
        return YES;
    default:
        return NO;
    }
}
static const char *rv_tex_desc_refusal(id desc, BOOL iosurface, char *buf, size_t n) {
    if (!desc) return NULL;
    const NSUInteger tt = [desc respondsToSelector:@selector(textureType)] ? [desc textureType] : 2u;
    const NSUInteger d = [desc respondsToSelector:@selector(depth)] ? [desc depth] : 1u;
    const NSUInteger al = [desc respondsToSelector:@selector(arrayLength)] ? [desc arrayLength] : 1u;
    const NSUInteger sc = [desc respondsToSelector:@selector(sampleCount)] ? [desc sampleCount] : 1u;
    const NSUInteger pf = [desc pixelFormat];
    const int kind = rv_mtl_kind(tt);
    const NSUInteger lv =
        [desc respondsToSelector:@selector(mipmapLevelCount)] ? [desc mipmapLevelCount] : 1u;
    if (tt == 8u)
        snprintf(buf, n, "texture type 8: multisample arrays are not supported");
    else if (!MALUM_GPU_HAS_COMBINED_DS_TEXTURE && (pf == 260u || pf == 261u))
        snprintf(buf, n, "combined depth/stencil planes are not supported");
    else if (MALUM_GPU_MAX_SAMPLE_COUNT == 1u && (tt == 4u || sc > 1u))
        snprintf(buf, n, "multisample texture storage is not supported");
    else if ((tt == 4u || sc > 1u) && gDev.isWindowServer)
        snprintf(buf, n,
                 "texture type %lu, sample count %lu: WindowServer's compositor renders single-sampled (4x "
                 "render passes are the application encoder's)",
                 (unsigned long)tt, (unsigned long)sc);
    else if (tt == 4u && sc != MALUM_GPU_MAX_SAMPLE_COUNT)
        snprintf(
            buf, n,
            "sample count %lu: V3D's tile buffer holds 1 or 4 samples per pixel (supportsTextureSampleCount)",
            (unsigned long)sc);
    else if (tt != 4u && sc > 1u)
        snprintf(buf, n, "sample count %lu for a type %lu texture", (unsigned long)sc, (unsigned long)tt);
    else if (tt == 4u && lv > 1u)
        snprintf(buf, n, "a 4x texture with %lu mipmap levels", (unsigned long)lv);
    else if (malum_block_side(pf) > 1 && kind != RV_TEX_2D)
        snprintf(buf, n, "ASTC sampling requires a 2D texture");
    else if (kind < 0)
        snprintf(buf, n, "texture type %lu is not supported", (unsigned long)tt);
    else if (iosurface && kind != RV_TEX_2D)
        snprintf(buf, n, "texture type %lu over an IOSurface (2D only)", (unsigned long)tt);
    else if (d > 1u && kind != RV_TEX_3D)
        snprintf(buf, n, "depth %lu for a type %lu texture", (unsigned long)d, (unsigned long)tt);
    else if (al > 1u && kind != RV_TEX_1D_ARRAY && kind != RV_TEX_2D_ARRAY && kind != RV_TEX_CUBE_ARRAY)
        snprintf(buf, n, "array length %lu for a type %lu texture", (unsigned long)al, (unsigned long)tt);
    else if (rv_swz_norm(rv_desc_swizzle(desc)) == 0xffffffffu)
        snprintf(buf, n, "swizzle %08x (a channel value above 5 is not a MTLTextureSwizzle)",
                 rv_desc_swizzle(desc));
    else if (!rv_pf_known(pf, iosurface))
        snprintf(buf, n, "pixel format %lu (%s)", (unsigned long)pf,
                 pf >= 500u && pf <= 551u ? "2-plane: only over an IOSurface"
                                          : "compressed or not supported");
    else
        return NULL;
    return buf;
}
/* G4: the largest texture V3D is known to handle - Mesa's V3D_MAX_IMAGE_DIMENSION, for the TMU
 * and the tile buffer: "The HW can do 16384 (15), but we run into hangs when we expose that"
 * (broadcom/common/v3d_limits.h) - per 1D/2D/cube dimension; 3D 2048 per dimension; 2048 slices */
#define RV_MAX_TEX_DIM 4096u
/* plain 2D textures without multisampling: what Mesa's v3d_nonmsaa_texture_size_limit reports. Geekbench's
 * RAW test needs 4208 x 3122; MetalPerformanceShaders retries a refused temporary texture without end. */
#define RV_MAX_TEX_DIM_2D 7680u
#define RV_MAX_TEX_DIM_3D 2048u
#define RV_MAX_TEX_LAYERS 2048u
static const char *rv_tex_size_refusal(id desc, char *buf, size_t n) {
    const NSUInteger tt = [desc respondsToSelector:@selector(textureType)] ? [desc textureType] : 2u;
    const NSUInteger w = [desc width], h = [desc height];
    const NSUInteger d = [desc respondsToSelector:@selector(depth)] ? [desc depth] : 1u;
    const NSUInteger al = [desc respondsToSelector:@selector(arrayLength)] ? [desc arrayLength] : 1u;
    const NSUInteger lim = rv_mtl_kind(tt) == RV_TEX_3D ? RV_MAX_TEX_DIM_3D
                           : tt == 2u || tt == 3u       ? RV_MAX_TEX_DIM_2D
                                                        : RV_MAX_TEX_DIM;
    if (w > lim || h > lim || (rv_mtl_kind(tt) == RV_TEX_3D && d > lim))
        snprintf(buf, n, "above %lu texels per dimension (the largest texture V3D is known to handle)",
                 (unsigned long)lim);
    else if (al > RV_MAX_TEX_LAYERS)
        snprintf(buf, n, "array length %lu above %u", (unsigned long)al, RV_MAX_TEX_LAYERS);
    else
        return NULL;
    return buf;
}
/* Apply the same descriptor contract to every Metal client. */
static BOOL rv_tex_desc_ok(id desc, BOOL iosurface, const char *what) {
    char why[96];
    if (!rv_tex_desc_refusal(desc, iosurface, why, sizeof(why)) &&
        !rv_tex_size_refusal(desc, why, sizeof(why)))
        return YES;
    static int logged = 0;
    if (logged < 24) {
        ++logged;
        char message[220];
        snprintf(message, sizeof(message), "%s %lux%lu refused (%s)", what, (unsigned long)[desc width],
                 (unsigned long)[desc height], why);
        malum_public_log(message);
    }
    return NO;
}
- (id)newTextureWithDescriptor:(id)desc {
    NSUInteger w = 256, h = 256, pf = 80;
    if (desc && !rv_tex_desc_ok(desc, NO, "newTextureWithDescriptor:")) return nil;
    if (desc) {
        w = [desc width];
        h = [desc height];
        pf = [desc pixelFormat];
    }
    if (!w) w = 1;
    if (!h) h = 1;
    /* the texture's type and images (a descriptor still refused - kept as 2D in a verified
     * process, rv_tex_desc_ok - is one 2D image) */
    uint8_t kind = RV_TEX_2D;
    NSUInteger imgs = 1, dep = 1;
    char kwhy[160];
    if (desc && !rv_tex_desc_refusal(desc, NO, kwhy, sizeof(kwhy)) &&
        [desc respondsToSelector:@selector(textureType)]) {
        const int k = rv_mtl_kind([desc textureType]);
        kind = k >= 0 ? (uint8_t)k : RV_TEX_2D;
        if (kind == RV_TEX_3D && [desc respondsToSelector:@selector(depth)])
            dep = [desc depth] ? [desc depth] : 1;
        else if (kind == RV_TEX_CUBE)
            imgs = 6;
        else if ((kind == RV_TEX_1D_ARRAY || kind == RV_TEX_2D_ARRAY) &&
                 [desc respondsToSelector:@selector(arrayLength)])
            imgs = [desc arrayLength] ? [desc arrayLength] : 1;
        else if (kind == RV_TEX_CUBE_ARRAY) /* 6 images per cube, slice 6 * index + face */
            imgs = 6u * ([desc respondsToSelector:@selector(arrayLength)] && [desc arrayLength]
                             ? [desc arrayLength]
                             : 1u);
        if (kind == RV_TEX_1D || kind == RV_TEX_1D_ARRAY) h = 1;
    }
    const NSUInteger imgs0 = kind == RV_TEX_3D ? dep : imgs;
    NSUInteger bpp = malum_bpp(pf);
    /* 4x: the samples, rows of 2 x width pixels, 2 x height of them (_rvKind) */
    const NSUInteger msf = kind == RV_TEX_2D_MS ? 2u : 1u;
    const NSUInteger side = malum_block_side(pf);
    /* Depth32Float_Stencil8 and Stencil8 hold UIF S8 (mfrp_zs_pitch, mfrp_s8_pitch) */
    NSUInteger pitch = pf == 260   ? mfrp_zs_pitch(w * msf, h * msf)
                       : pf == 253 ? mfrp_s8_pitch(w * msf, h * msf)
                                   : ((msf * malum_blocks(w, side) * bpp) + 63) & ~63UL;
    NSUInteger bytes = pitch * malum_blocks(h, side) * msf;
    MALUM_TRACE("newTex %lux%lu pf=%lu bpp=%lu", (unsigned long)w, (unsigned long)h, (unsigned long)pf,
                (unsigned long)bpp);
    MalumV3DTexture *tex = [[MalumV3DTexture alloc] init];
    tex->_device = self;
    tex->_conn = gDev.conn;
    tex->_width = w;
    tex->_height = h;
    tex->_pitch = pitch;
    tex->_pixelFormat = pf;
    tex->_bytesLen = bytes;
    rv_ycc_describe(tex);
    tex->_cpuDirty = 1;
    tex->_contentGen = ++gMalumTexGen;
    tex->_rvKind = kind;
    tex->_rvImgs = imgs;
    tex->_rvDepth = dep;
    /* mip levels (e.g. QuartzCore variable-blur pyramids): raster after level 0 in the same BO;
     * each level holds its images one after the other */
    NSUInteger levels =
        desc && [desc respondsToSelector:@selector(mipmapLevelCount)] ? [desc mipmapLevelCount] : 1;
    NSUInteger total = bytes * imgs0;
    if (levels > 1) {
        NSUInteger full = 1;
        NSUInteger m0 = w > h ? w : h;
        if (kind == RV_TEX_3D && dep > m0) m0 = dep;
        for (NSUInteger m = m0; m > 1; m >>= 1)
            ++full;
        if (levels > full) levels = full;
        if (levels > RV_MAX_LEVELS) levels = RV_MAX_LEVELS;
        tex->_rvLvlOff[0] = 0;
        tex->_rvLvlPitch[0] = pitch;
        for (NSUInteger l = 1; l < levels; ++l) {
            NSUInteger lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
            tex->_rvLvlOff[l] = total;
            tex->_rvLvlPitch[l] = pf == 260   ? mfrp_zs_pitch(lw, lh)
                                  : pf == 253 ? mfrp_s8_pitch(lw, lh)
                                              : ((malum_blocks(lw, side) * bpp) + 63) & ~63UL;
            total += tex->_rvLvlPitch[l] * malum_blocks(lh, side) * rv_tex_imgs(tex, l);
        }
    }
    tex->_rvLevels = levels > 1 ? levels : 1;
    tex->_allocationBytes = total;
    bytes = total; /* _bytesLen describes a single level-zero image */
    if (MALUM_GPU_BUFFER_LIMIT && bytes > MALUM_GPU_BUFFER_LIMIT) {
        [tex release];
        return nil;
    }
    int wantHwBo = gDev.useHwBo || side > 1 || (imgs0 > 1 && bytes <= 64u * 1024u * 1024u) ||
                   (gIsWindowServer &&
                    MALUM_GPU_WS_TEXTURE_IN_BO(pf, levels, w, h, bytes, rv_msg_u(desc, @selector(usage), 0)));
    if (wantHwBo && gDev.conn) {
        uint64_t out3[3] = {0, 0, 0};
        if (rv_create_bo(gDev.conn, bytes, out3)) {
            tex->_boHandle = (uint32_t)out3[0];
            tex->_gpuVa = (uint32_t)out3[1];
            mach_vm_address_t addr = 0;
            mach_vm_size_t sz = 0;
            if (malum_bo_map(gDev.conn, tex->_boHandle, &addr, &sz) == KERN_SUCCESS && addr) {
                tex->_ownedBoMap = addr;
                tex->_contents = (void *)(uintptr_t)addr;
                texture_resource_id(tex);
                return rv_tex_swizzled(tex, desc);
            }
            malum_bo_free(gDev.conn, tex->_boHandle);
            tex->_boHandle = 0;
            tex->_gpuVa = 0;
        }
    }
    tex->_contents = calloc(1, bytes ? bytes : 4096);
    if (!tex->_contents) {
        [tex release];
        return nil;
    }
    if (wantHwBo && gDev.conn && tex->_rvYccOrder != 3) {
        /* the kernel refused its BO: it moves into one when the GPU next needs it (rv_tex_reback) */
        tex->_rvBoMissed = 1;
        tex->_rvBoRetryNs = rv_uptime_ns() + 100000000ull;
        static int sLogs = 0;
        if (sLogs < 16) {
            ++sLogs;
            char m[160];
            snprintf(m, sizeof(m), "texture %lux%lu pf %lu (%lu bytes): no GPU memory, host memory for now",
                     (unsigned long)w, (unsigned long)h, (unsigned long)pf, (unsigned long)bytes);
            malum_public_log(m);
        }
    }
    texture_resource_id(tex);
    return rv_tex_swizzled(tex, desc);
}
/* CVPixelBuffer x420 public plane views use R16Unorm and RG16Unorm.
 * AIR uses a 32-bit byte offset into the entire IOSurface BO, and fetches
 * aligned 32-bit words even for a single luma value. Check the full raster
 * including padding, independently of any smaller descriptor crop. */
static BOOL rv_x420_layout(uintptr_t root, uintptr_t base, size_t alloc, size_t w, size_t h, size_t stride,
                           size_t element, size_t bpp, size_t dw, size_t dh) {
    if (!root || base < root || !dw || !dh || dw > w || dh > h || element != bpp || !stride ||
        (stride & 3u) || w > stride / bpp || alloc > 0xffffffffu)
        return NO;
    const size_t off = base - root;
    return !(off & 3u) && off < alloc && h <= (alloc - off) / stride;
}
/* SkyLight does not check that a recording has its target: a client that asks for a size only Apple's GPUs can
 * draw would end WindowServer. Such a target exists, and its passes draw nothing. */
static BOOL rv_target_too_large(id desc) {
    char why[160];
    return gIsWindowServer && desc &&
           (rv_msg_u(desc, @selector(usage), 0) & 4u /* MTLTextureUsageRenderTarget */) &&
           !rv_tex_desc_refusal(desc, YES, why, sizeof(why)) && rv_tex_size_refusal(desc, why, sizeof(why));
}
- (id)newTextureWithDescriptor:(id)desc iosurface:(void *)iosurface plane:(NSUInteger)plane {
    if (!iosurface) return nil;
    const int x420 = desc && [desc pixelFormat] == 505u && plane == 0 &&
                     IOSurfaceGetPixelFormat(iosurface) == 0x78343230u &&
                     IOSurfaceGetPlaneCount(iosurface) == 2;
    const BOOL tooLarge = rv_target_too_large(desc);
    if (desc && !rv_tex_desc_ok(desc, YES, "IOSurface texture") && !tooLarge) return nil;
    if (x420 && gIsWindowServer) {
        static int logged;
        if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
            malum_public_log("WindowServer x420 pf505 IOSurface received");
    }
    uint32_t sid = IOSurfaceGetID(iosurface);
    const NSUInteger pf = desc ? [desc pixelFormat] : 0;
    const BOOL raw420 = (pf == 20u || pf == 60u) && IOSurfaceGetPixelFormat(iosurface) == 0x78343230u;
    if (raw420 && (IOSurfaceGetPlaneCount(iosurface) != 2 || plane != (pf == 60u ? 1u : 0u) ||
                   rv_msg_u(desc, @selector(mipmapLevelCount), 1) != 1)) {
        rv_iosurface_refused(sid, "x420 needs R16Unorm luma or RG16Unorm chroma at level zero");
        return nil;
    }
    /* Keep the CPU mapping locked. Import the surface lazily on first GPU use. */
    CFRetain(iosurface);
    uint32_t lockOpts = 0u;
    kern_return_t lkr = IOSurfaceLock(iosurface, 0u, NULL);
    if (lkr != KERN_SUCCESS) {
        lockOpts = 1u; /* kIOSurfaceLockReadOnly */
        lkr = IOSurfaceLock(iosurface, lockOpts, NULL);
    }
    if (lkr != KERN_SUCCESS) {
        CFRelease(iosurface);
        rv_iosurface_refused(sid, "could not be locked");
        return nil;
    }
    size_t pCnt = IOSurfaceGetPlaneCount(iosurface);
    void *base = NULL;
    size_t sw = 0, sh = 0, sp = 0;
    size_t slen = IOSurfaceGetAllocSize(iosurface);
    if (pCnt > 0 && plane < pCnt) {
        base = IOSurfaceGetBaseAddressOfPlane(iosurface, plane);
        sw = IOSurfaceGetWidthOfPlane(iosurface, plane);
        sh = IOSurfaceGetHeightOfPlane(iosurface, plane);
        sp = IOSurfaceGetBytesPerRowOfPlane(iosurface, plane);
    } else {
        base = IOSurfaceGetBaseAddress(iosurface);
        sw = IOSurfaceGetWidth(iosurface);
        sh = IOSurfaceGetHeight(iosurface);
        sp = IOSurfaceGetBytesPerRow(iosurface);
    }
    if (raw420 && !rv_x420_layout((uintptr_t)IOSurfaceGetBaseAddress(iosurface), (uintptr_t)base, slen, sw,
                                  sh, sp, IOSurfaceGetBytesPerElementOfPlane(iosurface, plane), malum_bpp(pf),
                                  [desc width], [desc height])) {
        IOSurfaceUnlock(iosurface, lockOpts, NULL);
        CFRelease(iosurface);
        rv_iosurface_refused(sid, "invalid x420 plane layout or extent");
        return nil;
    }
    if (!base || !sw || !sh) {
        IOSurfaceUnlock(iosurface, lockOpts, NULL);
        CFRelease(iosurface);
        rv_iosurface_refused(sid, "has no memory for that plane");
        return nil;
    }
    MalumV3DTexture *tex = [[MalumV3DTexture alloc] init];
    tex->_device = self;
    tex->_conn = gDev.conn;
    tex->_iosurface = iosurface;
    tex->_rvTooLarge = tooLarge;
    tex->_ioPlane = plane < pCnt ? plane : 0;
    tex->_ioLockOpts = lockOpts;
    tex->_contents = base;
    tex->_cpuDirty = 1;
    tex->_lastIosurfSeed = IOSurfaceGetSeed(iosurface);
    tex->_contentGen = ++gMalumTexGen;
    tex->_srcKind |= 16;
    tex->_pixelFormat = desc ? [desc pixelFormat] : 80;
    NSUInteger bpp = malum_bpp(tex->_pixelFormat);
    rv_ycc_describe(tex);
    tex->_width = sw;
    tex->_height = sh;
    tex->_pitch = sp ? sp : sw * bpp;
    tex->_bytesLen = (pCnt > 1) ? (tex->_pitch * sh) : (slen ? slen : tex->_pitch * sh);
    {
        /* A Metal texture over an IOSurface has the descriptor's size, which may be smaller
         * than the surface: CoreImage renders a 60x44 intermediate into a pooled 64x64 surface
         * and relies on clamp-to-edge at 60x44. The rows stay the surface's (_pitch). Off-word
         * surfacesize: WindowServer gets the surface's size. */
        struct malum_size_pair pair = {desc ? (uint32_t)[desc width] : 0, desc ? (uint32_t)[desc height] : 0,
                                       (uint32_t)sw, (uint32_t)sh, 1};
        if (malum_size_smaller(&pair)) {
            if (gIsWindowServer) {
                pair.used = !rv_off_word("surfacesize");
                rv_log_size_pair(&pair, sid, tex->_pixelFormat);
            }
            if (pair.used) {
                tex->_width = pair.asked_w;
                tex->_height = pair.asked_h;
            }
        }
    }
    rv_second_plane(tex, plane);
    texture_resource_id(tex);
    if (gIsWindowServer && compositor_log.remaining) {
        MALUM_TRACE("newTexIO sid=%u %lux%lu pf=%lu p=%lu ro=%u", sid, (unsigned long)sw, (unsigned long)sh,
                    (unsigned long)tex->_pixelFormat, (unsigned long)tex->_pitch, lockOpts);
    }
    return rv_tex_swizzled(tex, desc);
}
- (id)newTextureWithDescriptor:(id)desc
                     iosurface:(void *)iosurface
                         plane:(NSUInteger)plane
                         slice:(NSUInteger)slice {
    if (slice != 0) {
        rv_iosurface_refused(iosurface ? IOSurfaceGetID(iosurface) : 0, "slice > 0 (only slice 0)");
        return nil;
    }
    (void)slice;
    return [self newTextureWithDescriptor:desc iosurface:iosurface plane:plane];
}
/* Shared textures live in an IOSurface, imported like any client surface
 * (-newTextureWithDescriptor:iosurface:plane:), so a texture made from the handle in another
 * process maps the same memory. The surface's creation properties carry what the other side
 * needs: kMetalRegistryID (MTLSharedTextureHandle resolves the handle's device from it; without
 * it the handle cannot be made) and the texture's pixel format and size. 2D textures with one
 * mipmap level and one sample only (Apple's drivers also refuse mipmapped shared textures). */
static id rv_number(unsigned long long v) {
    id cls = objc_getClass("NSNumber");
    return cls ? [[cls alloc] initWithUnsignedLongLong:v] : nil;
}
static void rv_dict_set_u64(id dict, NSString *key, unsigned long long v) {
    id n = rv_number(v);
    if (!n) return;
    [dict setObject:n forKey:key];
    [n release];
}
static BOOL rv_dict_get_u64(id dict, NSString *key, unsigned long long *v) {
    id n = dict ? [dict objectForKey:key] : nil;
    if (!n || ![n respondsToSelector:@selector(unsignedLongLongValue)]) return NO;
    *v = [n unsignedLongLongValue];
    return YES;
}
static void rv_shared_texture_refused(const char *what, const char *why) {
    static int sLogs = 0;
    if (sLogs >= 16) return;
    ++sLogs;
    char b[200];
    snprintf(b, sizeof(b), "%s: %s: nil", what, why);
    malum_public_log(b);
}
- (id)newSharedTextureWithDescriptor:(id)desc {
    static const char kWhat[] = "newSharedTextureWithDescriptor:";
    if (!desc || !rv_tex_desc_ok(desc, YES, kWhat)) return nil;
    const NSUInteger pf = [desc pixelFormat], w = [desc width], h = [desc height];
    const size_t bpp = malum_bpp(pf);
    if (rv_msg_u(desc, @selector(mipmapLevelCount), 1) != 1 ||
        rv_msg_u(desc, @selector(sampleCount), 1) != 1) {
        rv_shared_texture_refused(kWhat, "only one mipmap level and one sample can be shared");
        return nil;
    }
    if (!w || !h || !bpp || malum_block_side(pf) > 1 || (pf >= 500u && pf <= 551u)) {
        rv_shared_texture_refused(kWhat, "pixel format has no single-plane IOSurface layout");
        return nil;
    }
    id dictCls = objc_getClass("NSMutableDictionary");
    id props = dictCls ? [[dictCls alloc] init] : nil;
    if (!props) return nil;
    rv_dict_set_u64(props, @"IOSurfaceWidth", w);
    rv_dict_set_u64(props, @"IOSurfaceHeight", h);
    rv_dict_set_u64(props, @"IOSurfaceBytesPerElement", bpp);
    rv_dict_set_u64(props, @"kMetalRegistryID", [self registryID]);
    rv_dict_set_u64(props, @"kMetalTexturePixelFormat", pf);
    rv_dict_set_u64(props, @"kMetalTextureWidth", w);
    rv_dict_set_u64(props, @"kMetalTextureHeight", h);
    [props setObject:@"Metal" forKey:@"IOSurfaceName"];
    void *surface = IOSurfaceCreate(props);
    [props release];
    if (!surface) {
        rv_shared_texture_refused(kWhat, "IOSurfaceCreate failed");
        return nil;
    }
    id tex = [self newTextureWithDescriptor:desc iosurface:surface plane:0];
    CFRelease(surface); /* the texture holds its own reference */
    return tex;
}
/* The texture behind a handle from -newSharedTextureHandle (this or another process): the same
 * IOSurface, described by the creation properties -newSharedTextureWithDescriptor: gave it. */
- (id)newSharedTextureWithHandle:(id)h {
    static const char kWhat[] = "newSharedTextureWithHandle:";
    void *surface = h && [h respondsToSelector:@selector(ioSurface)] ? [h ioSurface] : NULL;
    if (!surface) return nil;
    id hdev = [h respondsToSelector:@selector(device)] ? [h device] : nil;
    if (hdev && hdev != self &&
        (![hdev respondsToSelector:@selector(registryID)] || [hdev registryID] != [self registryID])) {
        rv_shared_texture_refused(kWhat, "the handle belongs to another GPU");
        return nil;
    }
    id props = (id)IOSurfaceCopyValue(surface, (void *)@"CreationProperties");
    unsigned long long pf = 0, w = 0, ht = 0;
    const BOOL described = rv_dict_get_u64(props, @"kMetalTexturePixelFormat", &pf) &&
                           rv_dict_get_u64(props, @"kMetalTextureWidth", &w) &&
                           rv_dict_get_u64(props, @"kMetalTextureHeight", &ht);
    if (props) CFRelease(props);
    if (!described || !pf || !w || !ht) {
        rv_shared_texture_refused(kWhat, "the surface has no shared texture description");
        return nil;
    }
    id descCls = objc_getClass("MTLTextureDescriptor");
    id desc = descCls ? [[descCls alloc] init] : nil;
    if (!desc) return nil;
    [desc setTextureType:2u /* MTLTextureType2D */];
    [desc setPixelFormat:(NSUInteger)pf];
    [desc setWidth:(NSUInteger)w];
    [desc setHeight:(NSUInteger)ht];
    id tex = [self newTextureWithDescriptor:desc iosurface:surface plane:0];
    [desc release];
    id label = [h respondsToSelector:@selector(label)] ? [h label] : nil;
    if (tex && label) [tex setLabel:label];
    return tex;
}
/* Metal's function objects make an argument encoder from the compiler's reflection of the function, a
 * format only Apple's back end writes, and abort the process without it. Ours need no layout: every
 * entry [[id(n)]] is the eight bytes at 8n (arguments.h). So functions of this device get their
 * encoder directly; those of any other device go on to Metal. */
typedef id (*RvNewArgEncoder)(id, SEL, NSUInteger, void *, void *);
enum { RV_ARG_ENCODER_FORMS = 5 };
static const char *const kRvArgEncoderForms[RV_ARG_ENCODER_FORMS] = {
    "newArgumentEncoderWithBufferIndex:",
    "newArgumentEncoderWithBufferIndex:reflection:",
    "newArgumentEncoderWithBufferIndex:reflection:binaryArchives:",
    "newArgumentEncoderWithBufferIndex:reflection:pipelineLibrary:",
    "newArgumentEncoderWithBufferIndex:pipelineLibrary:",
};
static RvNewArgEncoder gRvArgEncoderNext[RV_ARG_ENCODER_FORMS];
static id rv_fn_arg_encoder(int form, id fn, SEL sel, NSUInteger index, void *a, void *b) {
    id device = [fn device];
    if (!malum_is_cls(device, MALUM_GPU_DEVICE_CLASS)) return gRvArgEncoderNext[form](fn, sel, index, a, b);
    if (form >= 1 && form <= 3 && a) *(id *)a = nil; /* the reflection asked for with it */
    return [device newArgumentEncoderWithArguments:nil];
}
#define RV_ARG_ENCODER_FORM(n)                                                                               \
    static id rv_fn_arg_encoder_##n(id fn, SEL sel, NSUInteger index, void *a, void *b) {                    \
        return rv_fn_arg_encoder(n, fn, sel, index, a, b);                                                   \
    }
RV_ARG_ENCODER_FORM(0)
RV_ARG_ENCODER_FORM(1)
RV_ARG_ENCODER_FORM(2)
RV_ARG_ENCODER_FORM(3)
RV_ARG_ENCODER_FORM(4)
/* before the first library, so before the first function */
static void rv_take_arg_encoders(void) {
    static int sLock = 0, sDone = 0;
    if (__atomic_load_n(&sDone, __ATOMIC_ACQUIRE)) return;
    rv_heap_lock(&sLock);
    static void *const forms[RV_ARG_ENCODER_FORMS] = {
        (void *)rv_fn_arg_encoder_0, (void *)rv_fn_arg_encoder_1, (void *)rv_fn_arg_encoder_2,
        (void *)rv_fn_arg_encoder_3, (void *)rv_fn_arg_encoder_4};
    id cls = sDone ? nil : objc_getClass("_MTLFunction");
    for (int i = 0; cls && i < RV_ARG_ENCODER_FORMS; ++i) {
        void *m = class_getInstanceMethod(cls, sel_registerName(kRvArgEncoderForms[i]));
        if (!m) continue;
        gRvArgEncoderNext[i] = (RvNewArgEncoder)method_getImplementation(m);
        method_setImplementation(m, forms[i]);
    }
    __atomic_store_n(&sDone, 1, __ATOMIC_RELEASE);
    rv_heap_unlock(&sLock);
}
/* Applications (not WindowServer): libraries come from Apple's Metal front end in the base
 * class (_MTLDevice) - real MTLLibrary / MTLFunction objects for metallibs, stitched
 * libraries and source, with each function's AIR - and compute pipelines are built from that
 * AIR by mfcs (air2nir + the V3D compiler). WindowServer keeps the built-in library below,
 * whose functions carry only names for its exact compositor. */
static void *rv_base_imp(SEL sel) {
    rv_take_arg_encoders();
    static id base = nil;
    if (!base) base = objc_getClass("_MTLDevice");
    void *m = base ? class_getInstanceMethod(base, sel) : NULL;
    return m ? method_getImplementation(m) : NULL;
}
#define RV_APP_LIBS (!gDev.isWindowServer)
static NSError *rv_error_in_domain(const char *domain, NSInteger code, const char *msg) {
    id strCls = objc_getClass("NSString"), dictCls = objc_getClass("NSDictionary"),
       errCls = objc_getClass("NSError");
    if (!strCls || !dictCls || !errCls) return nil;
    id dict = [dictCls dictionaryWithObject:[strCls stringWithUTF8String:msg ? msg : "error"]
                                     forKey:[strCls stringWithUTF8String:"NSLocalizedDescription"]];
    return [errCls errorWithDomain:[strCls stringWithUTF8String:domain] code:code userInfo:dict];
}
static NSError *rv_make_error(NSInteger code, const char *msg) {
    return rv_error_in_domain("MTLLibraryErrorDomain", code, msg);
}
/* Descriptor state of a render pipeline (everything but the functions) for mfrp. */
static void rv_rp_desc_state(struct mfrp_pipeline_desc *d, id desc) {
    d->rasterization_enabled = [desc respondsToSelector:@selector(isRasterizationEnabled)]
                                   ? (rv_msg_u(desc, @selector(isRasterizationEnabled), 1) ? 1 : 0)
                                   : 1;
    d->sample_count = (uint32_t)rv_msg_u(desc, @selector(rasterSampleCount), 1);
    d->alpha_to_coverage = rv_msg_u(desc, @selector(isAlphaToCoverageEnabled), 0) ? 1 : 0;
    d->alpha_to_one = rv_msg_u(desc, @selector(isAlphaToOneEnabled), 0) ? 1 : 0;
    d->depth_format = (uint32_t)rv_msg_u(desc, @selector(depthAttachmentPixelFormat), 0);
    d->stencil_format = (uint32_t)rv_msg_u(desc, @selector(stencilAttachmentPixelFormat), 0);
    d->topology_class = (uint8_t)rv_msg_u(desc, @selector(inputPrimitiveTopology), 0);
    id atts = rv_msg_o(desc, @selector(colorAttachments));
    for (unsigned i = 0; i < MFRP_MAX_RTS && atts; ++i) {
        id a = [atts objectAtIndexedSubscript:i];
        if (!a) continue;
        struct mfrp_color_desc *c = &d->color[i];
        c->pixel_format = (uint32_t)rv_msg_u(a, @selector(pixelFormat), 0);
        c->blend = rv_msg_u(a, @selector(isBlendingEnabled), 0) ? 1 : 0;
        c->src_rgb = (uint8_t)rv_msg_u(a, @selector(sourceRGBBlendFactor), 1);
        c->dst_rgb = (uint8_t)rv_msg_u(a, @selector(destinationRGBBlendFactor), 0);
        c->op_rgb = (uint8_t)rv_msg_u(a, @selector(rgbBlendOperation), 0);
        c->src_a = (uint8_t)rv_msg_u(a, @selector(sourceAlphaBlendFactor), 1);
        c->dst_a = (uint8_t)rv_msg_u(a, @selector(destinationAlphaBlendFactor), 0);
        c->op_a = (uint8_t)rv_msg_u(a, @selector(alphaBlendOperation), 0);
        c->write_mask = (uint8_t)(rv_msg_u(a, @selector(writeMask), 15) & 15u);
    }
    id vd = rv_msg_o(desc, @selector(vertexDescriptor));
    if (vd) {
        id attrs = rv_msg_o(vd, @selector(attributes)), lays = rv_msg_o(vd, @selector(layouts));
        for (unsigned i = 0; i < MFRP_MAX_ATTRS && attrs; ++i) {
            id a = [attrs objectAtIndexedSubscript:i];
            NSUInteger f = a ? rv_msg_u(a, @selector(format), 0) : 0;
            if (!f) continue;
            d->attr[i].format = (uint8_t)(f < 256 ? f : 255);
            d->attr[i].buffer = (uint8_t)rv_msg_u(a, @selector(bufferIndex), 0);
            d->attr[i].offset = (uint32_t)rv_msg_u(a, @selector(offset), 0);
            d->has_vertex_desc = 1;
        }
        for (unsigned i = 0; i < MFCS_MAX_BUFFERS && lays && d->has_vertex_desc; ++i) {
            id l = [lays objectAtIndexedSubscript:i];
            if (!l) continue;
            const NSUInteger lst = rv_msg_u(l, @selector(stride), 0);
            if (lst == RV_NSU_MAX)
                d->layout[i].stride = MFRP_STRIDE_DYNAMIC; /* MTLBufferLayoutStrideDynamic */
            else
                d->layout[i].stride = lst > 0xfffffffeu ? 0xfffffffeu : (uint32_t)lst;
            d->layout[i].step_function = (uint8_t)rv_msg_u(l, @selector(stepFunction), 1);
            d->layout[i].step_rate = (uint32_t)rv_msg_u(l, @selector(stepRate), 1);
        }
    }
}

/* An application render pipeline: vertex + fragment AIR (specialised by Apple's front end) and
 * the descriptor state, translated by mfrp (air2nir + the V3D compiler). Anything the back end
 * cannot do yet is refused with an error naming it. */
/* The visible functions a render pipeline links statically for one stage
 * (MTLRenderPipelineDescriptor vertex/fragmentLinkedFunctions): .functions and
 * .privateFunctions, with their AIR. RenderBox builds its custom-effect
 * pipelines this way when the device has no function pointers: the effect is a
 * specialised visible function ("custom_fn" / "custom_blend") the fragment
 * function calls; air2nir links and inlines it. Binary functions (compiled for
 * another GPU, called through function pointers) cannot run on the V3D: those
 * pipelines are refused with the reason. Groups only describe which functions
 * an indirect call site may reach; indirect calls are refused by the
 * translator. Returns 0 with 'why' set when the stage cannot be linked. */
#define RV_MAX_LINKED 16
static const char *rv_desc_dylibs(id desc, SEL which, const char *what, char *why, size_t whyLen);
static int rv_rp_linked(id desc, SEL which, const char *stage, struct mfrp_linked_function *out,
                        unsigned *count, char *why, size_t why_size) {
    *count = 0;
    if (![desc respondsToSelector:which]) return 1;
    id lf = rv_msg_o(desc, which);
    if (!lf) return 1;
    NSArray *bin =
        [lf respondsToSelector:@selector(binaryFunctions)] ? rv_msg_o(lf, @selector(binaryFunctions)) : nil;
    if ([bin count]) {
        snprintf(why, why_size,
                 "%s stage links %lu binary function(s) (function pointers), which the V3D cannot call",
                 stage, (unsigned long)[bin count]);
        return 0;
    }
    const SEL kinds[2] = { @selector(functions), @selector(privateFunctions) };
    for (int k = 0; k < 2; k++) {
        NSArray *fns = [lf respondsToSelector:kinds[k]] ? rv_msg_o(lf, kinds[k]) : nil;
        const NSUInteger nf = [fns count];
        for (NSUInteger i = 0; i < nf; i++) {
            id f = [fns objectAtIndex:i];
            NSString *nm = rv_msg_o(f, @selector(name));
            id bc = [f respondsToSelector:@selector(bitcodeData)] ? rv_msg_o(f, @selector(bitcodeData)) : nil;
            if (!nm || ![bc length]) {
                snprintf(why, why_size, "%s linked function %s has no AIR bitcode", stage,
                         nm ? [nm UTF8String] : "-");
                return 0;
            }
            if (*count >= RV_MAX_LINKED) {
                snprintf(why, why_size, "%s stage links more than %d functions", stage, RV_MAX_LINKED);
                return 0;
            }
            out[*count].name = [nm UTF8String];
            out[*count].bitcode = [bc bytes];
            out[*count].size = [bc length];
            (*count)++;
        }
    }
    return 1;
}

static id rv_new_air_render_pipeline(MalumV3DMTLDevice *dev, id desc, NSError **err) {
    char msg[480];
    msg[0] = 0;
    struct mfrp_pipeline_desc d;
    memset(&d, 0, sizeof(d));
    struct mfrp_linked_function vs_linked[RV_MAX_LINKED], fs_linked[RV_MAX_LINKED];
    char why[200];
    why[0] = 0;
    id vf = rv_msg_o(desc, @selector(vertexFunction));
    id ff = rv_msg_o(desc, @selector(fragmentFunction));
    NSString *vn = vf ? rv_msg_o(vf, @selector(name)) : nil, *fn = ff ? rv_msg_o(ff, @selector(name)) : nil;
    d.vs_name = vn ? [vn UTF8String] : "-";
    d.fs_name = fn ? [fn UTF8String] : "-";
    id vbc = vf ? rv_msg_o(vf, @selector(bitcodeData)) : nil;
    id fbc = ff ? rv_msg_o(ff, @selector(bitcodeData)) : nil;
    d.vs_bitcode = vbc ? [vbc bytes] : NULL;
    d.vs_size = vbc ? [vbc length] : 0;
    d.fs_bitcode = fbc ? [fbc bytes] : NULL;
    d.fs_size = fbc ? [fbc length] : 0;
    rv_rp_desc_state(&d, desc);
    const int linked_ok = rv_rp_linked(desc, @selector(vertexLinkedFunctions), "vertex", vs_linked,
                                       &d.vs_linked_count, why, sizeof(why)) &&
                          rv_rp_linked(desc, @selector(fragmentLinkedFunctions), "fragment", fs_linked,
                                       &d.fs_linked_count, why, sizeof(why));
    d.vs_linked = vs_linked;
    d.fs_linked = fs_linked;
    unsigned rt_over = 0;
    {
        id atts = rv_msg_o(desc, @selector(colorAttachments));
        for (unsigned i = MFRP_MAX_RTS; i < 8 && atts; ++i) {
            id a = [atts objectAtIndexedSubscript:i];
            if (a && rv_msg_u(a, @selector(pixelFormat), 0)) rt_over = i;
        }
    }
    /* what the descriptor asks for that V3D cannot do, before anything is translated - a
     * post-tessellation vertex function ([[patch]]: Apple reports its patchType, 1 triangle /
     * 2 quad), vertex amplification (no multiview), dynamic libraries */
    const NSUInteger patch = vf ? rv_msg_u(vf, @selector(patchType), 0) : 0;
    const NSUInteger ampl = rv_msg_u(desc, @selector(maxVertexAmplificationCount), 1);
    char dwhy[160];
    const char *dyl = rv_desc_dylibs(desc, @selector(vertexPreloadedLibraries), "vertexPreloadedLibraries",
                                     dwhy, sizeof(dwhy));
    if (!dyl)
        dyl = rv_desc_dylibs(desc, @selector(fragmentPreloadedLibraries), "fragmentPreloadedLibraries", dwhy,
                             sizeof(dwhy));
    if (!vf || !d.vs_bitcode || !d.vs_size || (ff && (!d.fs_bitcode || !d.fs_size))) {
        snprintf(msg, sizeof(msg), "render pipeline (%s, %s): function without AIR bitcode", d.vs_name,
                 d.fs_name);
    } else if (patch) {
        snprintf(msg, sizeof(msg),
                 "render pipeline (%s, %s): a post-tessellation vertex function (%s patches): "
                 "tessellation is not supported on V3D",
                 d.vs_name, d.fs_name,
                 patch == 1   ? "triangle"
                 : patch == 2 ? "quad"
                              : "other");
    } else if (ampl > 1) {
        snprintf(msg, sizeof(msg),
                 "render pipeline (%s, %s): maxVertexAmplificationCount %lu: vertex amplification is "
                 "not supported on V3D",
                 d.vs_name, d.fs_name, (unsigned long)ampl);
    } else if (dyl) {
        snprintf(msg, sizeof(msg), "render pipeline (%s, %s): %s", d.vs_name, d.fs_name, dyl);
    } else if (rt_over) {
        snprintf(msg, sizeof(msg),
                 "render pipeline (%s, %s): colour attachment %u: V3D render pipelines have %u "
                 "(maxColorAttachments)",
                 d.vs_name, d.fs_name, rt_over, (unsigned)MFRP_MAX_RTS);
    } else if (!linked_ok) {
        snprintf(msg, sizeof(msg), "render pipeline (%s, %s): %s", d.vs_name, d.fs_name, why);
    } else if (!mfcs_init(gDev.conn)) {
        snprintf(msg, sizeof(msg), "render pipeline (%s, %s): V3D back end unavailable", d.vs_name,
                 d.fs_name);
    } else {
        char emsg[360];
        struct mfrp_pipeline *mp = mfrp_pipeline_create(&d, emsg, sizeof(emsg));
        if (mp) {
            MalumV3DRenderPipelineState *pso = [[MalumV3DRenderPipelineState alloc] init];
            pso->_device = dev;
            pso->_mfrp = mp;
            if (vn) pso->_vertName = [vn retain];
            if (fn) pso->_fragName = [fn retain];
            NSString *lbl = rv_msg_o(desc, @selector(label));
            if (lbl) pso->_label = [lbl retain];
            return pso;
        }
        snprintf(msg, sizeof(msg), "render pipeline (%s, %s): %s", d.vs_name, d.fs_name, emsg);
    }
    static int sLogs = 0;
    if (sLogs < 40) {
        ++sLogs;
        malum_public_log(msg);
    }
    if (err) *err = rv_make_error(2 /* MTLLibraryErrorCompileFailure */, msg);
    return nil;
}

#include "desktop_air.inc"

/* 'desc' (nil from -newComputePipelineStateWithFunction:): its linkedFunctions are linked in,
 * its label and maxTotalThreadsPerThreadgroup kept */
static id rv_new_air_compute_pipeline(MalumV3DMTLDevice *dev, id fn, id desc, NSError **err) {
    char msg[384];
    NSString *nm = [fn respondsToSelector:@selector(name)] ? [fn name] : nil;
    const char *name = nm ? [nm UTF8String] : NULL;
    id bc = [fn respondsToSelector:@selector(bitcodeData)] ? [fn bitcodeData] : nil;
    const void *bytes = bc ? [bc bytes] : NULL;
    NSUInteger len = bc ? [bc length] : 0;
    struct mfrp_linked_function linked[RV_MAX_LINKED];
    unsigned nlinked = 0;
    char lwhy[200];
    lwhy[0] = 0;
    const int linked_ok = !desc || rv_rp_linked(desc, @selector(linkedFunctions), "kernel", linked, &nlinked,
                                                lwhy, sizeof(lwhy));
    if (!name || !bytes || !len) {
        snprintf(msg, sizeof(msg), "compute pipeline: function %s (%s) has no AIR bitcode", name ? name : "?",
                 object_getClassName(fn));
    } else if (!linked_ok) {
        snprintf(msg, sizeof(msg), "compute pipeline %s: %s", name, lwhy);
    } else if (!mfcs_init(gDev.conn)) {
        snprintf(msg, sizeof(msg), "compute pipeline %s: V3D compute back end unavailable", name);
    } else {
        char emsg[320];
        struct mfcs_pipeline *mp =
            mfcs_pipeline_create_linked(bytes, len, name, NULL, linked, nlinked, emsg, sizeof(emsg));
        if (mp && mfcs_pipeline_tile_rt_mask(mp)) {
            mfcs_pipeline_destroy(mp);
            mp = NULL;
            snprintf(emsg, sizeof(emsg),
                     "a tile function (tile memory) runs in a tile render pipeline only "
                     "(newRenderPipelineStateWithTileDescriptor:)");
        }
        if (mp) {
            MalumV3DComputePipelineState *pso = [[MalumV3DComputePipelineState alloc] init];
            pso->_device = dev;
            pso->_fnName = [nm retain];
            pso->_mfcs = mp;
            if (desc) {
                NSString *lbl = rv_msg_o(desc, @selector(label));
                if (lbl) pso->_rvLabel = [lbl retain];
                pso->_rvMaxThreads = rv_msg_u(desc, @selector(maxTotalThreadsPerThreadgroup), 0);
            }
            return pso;
        }
        snprintf(msg, sizeof(msg), "compute pipeline %s: %s", name, emsg);
    }
    malum_public_log(msg);
    if (err) *err = rv_make_error(2 /* MTLLibraryErrorCompileFailure */, msg);
    return nil;
}
typedef id (*rv_lib1_fn)(id, SEL, id, NSError **);
typedef id (*rv_lib2_fn)(id, SEL, id, id, NSError **);
typedef void (*rv_libasync1_fn)(id, SEL, id, id);
typedef void (*rv_libasync2_fn)(id, SEL, id, id, id);
/* explicit selectors, not _cmd: the base method is looked up by its own name even when a
 * caller reaches ours through a renamed or forwarded selector */
#define RV_BASE_LIB1(sel_, arg)                                                                              \
    do {                                                                                                     \
        if (RV_APP_LIBS) {                                                                                   \
            rv_lib1_fn f_ = (rv_lib1_fn)rv_base_imp(@selector(sel_));                                        \
            if (f_) return f_(self, @selector(sel_), (arg), err);                                            \
        }                                                                                                    \
    } while (0)
/* WindowServer runs CoreImage for a layer's CIFilter inside QuartzCore's render server
 * (CA::OGL::MetalContext::create_cicontext / render_ciimage, on this device). CoreImage's
 * metallibs (and MetalPerformanceShaders', which it uses for blurs) and the kernels it stitches
 * from them are not the compositor's: they come from Apple's front end as in an application and
 * run from their AIR (mfcs). The compositor's own libraries stay the built-in one. */
static int rv_ws_foreign_path(const char *p) {
    static const char *const kDirs[] = {
        "/System/Library/Frameworks/CoreImage.framework/",
        "/System/Library/Frameworks/MetalPerformanceShaders.framework/",
        "/System/Library/PrivateFrameworks/HDRProcessing.framework/",
    };
    if (!p) return 0;
    for (unsigned i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); ++i) {
        const char *d = kDirs[i], *q = p;
        while (*d && *q == *d) {
            ++d;
            ++q;
        }
        if (!*d) return 1;
    }
    return 0;
}
static int rv_ws_foreign_lib(id pathOrURL) {
    if (!gDev.isWindowServer || !pathOrURL) return 0;
    id s = [pathOrURL respondsToSelector:@selector(path)] ? [pathOrURL path] : pathOrURL;
    if (!s || ![s respondsToSelector:@selector(UTF8String)]) return 0;
    const int r = rv_ws_foreign_path([s UTF8String]);
    if (r) {
        static int sLogs = 0;
        if (sLogs < 16) {
            ++sLogs;
            char m[300];
            snprintf(m, sizeof(m), "library %s from Apple's front end (AIR kernels)", [s UTF8String]);
            malum_public_log(m);
        }
    }
    return r;
}
/* Which Apple library a WindowServer library was loaded from: QuartzCore's default.metallib
 * or SkyLight's shaders (RV_LIB_*). Pipelines made of its functions take the functions' AIR from there. */
static id rv_lib_tag(id lib, id src) {
    if (!lib || !src || !malum_is_cls(lib, "MalumV3DLibrary")) return lib;
    id s = [src respondsToSelector:@selector(bundlePath)] ? rv_msg_o(src, @selector(bundlePath))
           : [src respondsToSelector:@selector(path)]     ? rv_msg_o(src, @selector(path))
                                                          : src;
    const char *p = s && [s respondsToSelector:@selector(UTF8String)] ? [s UTF8String] : NULL;
    if (!p) return lib;
    if (rv_contains(p, "/QuartzCore.framework"))
        ((MalumV3DLibrary *)lib)->_rvSrc = RV_LIB_QUARTZCORE;
    else if (rv_contains(p, "/SkyLight.framework"))
        ((MalumV3DLibrary *)lib)->_rvSrc = RV_LIB_SKYLIGHT;
    return lib;
}
/* a stitched library of functions from such libraries (none of them built-in) */
static int rv_ws_foreign_stitched(id desc) {
    if (!gDev.isWindowServer || !desc || ![desc respondsToSelector:@selector(functions)]) return 0;
    id fns = [desc functions];
    NSUInteger n = fns ? [fns count] : 0;
    if (!n) return 0;
    for (NSUInteger i = 0; i < n; ++i)
        if (malum_is_cls([fns objectAtIndex:i], "MalumV3DFunction")) return 0;
    return 1;
}
#define RV_BASE_LIB_IF(sel_, arg, cond_)                                                                     \
    do {                                                                                                     \
        if (RV_APP_LIBS || (cond_)) {                                                                        \
            rv_lib1_fn f_ = (rv_lib1_fn)rv_base_imp(@selector(sel_));                                        \
            if (f_) return f_(self, @selector(sel_), (arg), err);                                            \
        }                                                                                                    \
    } while (0)
- (id)newDefaultLibrary {
    if (RV_APP_LIBS) {
        id (*f)(id, SEL) = (id(*)(id, SEL))rv_base_imp(@selector(newDefaultLibrary));
        if (f) return f(self, @selector(newDefaultLibrary));
    }
    MalumV3DLibrary *lib = [[MalumV3DLibrary alloc] init];
    lib->_device = self;
    return lib;
}
/* WindowServer only (applications' libraries go to _MTLDevice, see RV_APP_LIBS): whatever source or
 * data it passes, it gets the built-in library, whose compute kernels are selected by function
 * name. It depends on getting a library, so this is logged and not refused. */
static void malum_warn_stub_library(void) {
    static int warned = 0;
    if (!warned) {
        warned = 1;
        malum_public_log("newLibraryWith*: caller's shader code ignored; using the built-in V3D library");
    }
}
- (id)newLibraryWithSource:(NSString *)src options:(id)opts error:(NSError **)err {
    if (RV_APP_LIBS) {
        rv_lib2_fn f = (rv_lib2_fn)rv_base_imp(@selector(newLibraryWithSource:options:error:));
        if (f) return f(self, @selector(newLibraryWithSource:options:error:), src, opts, err);
    }
    (void)src;
    (void)opts;
    if (err) *err = nil;
    malum_warn_stub_library();
    return [self newDefaultLibrary];
}
- (id)newLibraryWithData:(id)data error:(NSError **)err {
    if (RV_APP_LIBS && rv_is_sim_metal_host()) {
        id retagged = rv_sim_retagged_library_data(data);
        rv_lib1_fn f_ = retagged ? (rv_lib1_fn)rv_base_imp(@selector(newLibraryWithData:error:)) : NULL;
        id lib = f_ ? f_(self, @selector(newLibraryWithData:error:), retagged, err) : nil;
        if (retagged) [retagged release];
        if (f_) return lib;
    }
    RV_BASE_LIB1(newLibraryWithData:error:, data);
    (void)data;
    if (err) *err = nil;
    malum_warn_stub_library();
    return [self newDefaultLibrary];
}
- (id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)err {
    if (err) *err = nil;
    /* a function with AIR (an application's, or CoreImage's in WindowServer - see
     * rv_ws_foreign_lib): an mfcs kernel; the built-in library's functions are WindowServer's
     * compositor kernels, emulated by name below */
    if (fn && !malum_is_cls(fn, "MalumV3DFunction")) return rv_new_air_compute_pipeline(self, fn, nil, err);
    if (gDev.isWindowServer && fn && malum_is_cls(fn, "MalumV3DFunction")) {
        id airPso = rv_ws_air_cs_make(self, (MalumV3DFunction *)fn);
        if (airPso) return airPso;
    }
    NSString *nm = fn && [fn respondsToSelector:@selector(name)] ? [fn name] : nil;
    /* Outside WindowServer the built-in library only has the self-test kernels (saxpy, fill:
     * QPU code of their own, dispatched by name); any other function has no kernel on V3D, so
     * the pipeline is refused with the reason. WindowServer's compositor kernels are handled by
     * name at dispatch (GPU paths, else their outputs are marked as not produced). */
    if (!gDev.isWindowServer && !(nm && rv_cs_selftest([nm UTF8String]))) {
        char msg[300];
        snprintf(msg, sizeof(msg), "compute pipeline %s: the built-in library has no V3D kernel of that name",
                 nm ? [nm UTF8String] : "(unnamed)");
        malum_public_log(msg);
        if (err) *err = rv_make_error(2 /* MTLLibraryErrorCompileFailure */, msg);
        return nil;
    }
    MalumV3DComputePipelineState *pso = [[MalumV3DComputePipelineState alloc] init];
    pso->_device = self;
    if (nm) pso->_fnName = [nm retain];
    return pso;
}
- (id)newRenderPipelineStateWithDescriptor:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    if (!gDev.isWindowServer) {
        id vf = [desc respondsToSelector:@selector(vertexFunction)] ? [desc vertexFunction] : nil;
        if (!vf) { /* Apple's Metal stops the program here, or returns this error for no descriptor */
            const char *why = desc ? "render pipeline: vertexFunction must not be nil"
                                   : "render pipeline: pipeline descriptor is nil";
            malum_public_log(why);
            if (err) *err = rv_make_error(3 /* MTLLibraryErrorCompileFailure */, why);
            return nil;
        }
        id ff = [desc respondsToSelector:@selector(fragmentFunction)] ? [desc fragmentFunction] : nil;
        if ((vf && !malum_is_cls(vf, "MalumV3DFunction")) || (ff && !malum_is_cls(ff, "MalumV3DFunction")))
            return rv_new_air_render_pipeline(self, desc, err);
    }
    MalumV3DRenderPipelineState *pso = [[MalumV3DRenderPipelineState alloc] init];
    pso->_device = self;
    if (desc) {
        if ([desc respondsToSelector:@selector(label)]) {
            NSString *lbl = [desc performSelector:@selector(label)];
            if (lbl) pso->_label = [lbl retain];
        }
        if ([desc respondsToSelector:@selector(vertexFunction)]) {
            id vf = [desc vertexFunction];
            if (vf && [vf respondsToSelector:@selector(name)]) {
                NSString *vn = [vf name];
                if (vn) pso->_vertName = [vn retain];
                if (malum_is_cls(vf, "MalumV3DFunction")) {
                    MalumV3DFunction *vertex = (MalumV3DFunction *)vf;
                    for (int i = 0; i < vertex->_fcValCount; ++i) {
                        const struct RvFcVal *value = &vertex->_fcVals[i];
                        if (value->index == 1 || !strcmp(value->name, "fc_base_color"))
                            pso->_packedVertexColor = value->bytes[0] != 0;
                    }
                }
            }
        }
        if ([desc respondsToSelector:@selector(fragmentFunction)]) {
            id ff = [desc fragmentFunction];
            if (ff && [ff respondsToSelector:@selector(name)]) {
                NSString *fn = [ff name];
                if (fn) pso->_fragName = [fn retain];
            }
            if (ff && malum_is_cls(ff, "MalumV3DFunction")) {
                MalumV3DFunction *rf = (MalumV3DFunction *)ff;
                pso->_fcSet[0] = rf->_fcSet[0];
                pso->_fcSet[1] = rf->_fcSet[1];
                memcpy(pso->_fc, rf->_fc, sizeof(pso->_fc));
                /* WindowServer: named values too, at the index the function's AIR declares */
                size_t bcSize = 0;
                const void *bc = gDev.isWindowServer && rf->_fcValCount
                                     ? rv_qc_air([rv_ws_fn_air_name(rf, rf->_name) UTF8String], &bcSize)
                                     : NULL;
                struct mfcs_constants *c = bc ? (struct mfcs_constants *)malloc(sizeof(*c)) : NULL;
                char cwhy[200];
                if (c && rv_ws_fn_constants(rf, bc, bcSize, c, cwhy, sizeof(cwhy))) {
                    for (int i = 0; i < 128; ++i) {
                        if (!((c->set[i >> 6] >> (i & 63)) & 1ull)) continue;
                        memcpy(&pso->_fc[i], c->bytes[i], 4);
                        pso->_fcSet[i >> 6] |= 1ull << (i & 63);
                    }
                }
                free(c);
            }
        }
        malum_rv_read_pipeline(pso, desc);
        if (gDev.isWindowServer) rv_ws_air_prepare(pso, desc);
    }
    return pso;
}
- (id)newDepthStencilStateWithDescriptor:(id)desc {
    MalumV3DDepthStencilState *dss = [[MalumV3DDepthStencilState alloc] init];
    dss->_device = self; dss->_depthWrite = YES;
    dss->_depthCompare = 7; /* always */
    for (int f = 0; f < 2; ++f) {
        dss->_st[f][0] = 7;
        dss->_st[f][4] = 0xff;
        dss->_st[f][5] = 0xff;
    }
    if (desc && !gDev.isWindowServer) {
        dss->_depthCompare = (uint8_t)rv_msg_u(desc, @selector(depthCompareFunction), 7);
        dss->_depthWrite = rv_msg_u(desc, @selector(isDepthWriteEnabled), 0) ? YES : NO;
        for (int f = 0; f < 2; ++f) {
            id sd = rv_msg_o(desc, f ? @selector(backFaceStencil) : @selector(frontFaceStencil));
            if (!sd) continue;
            dss->_st[f][0] = (uint8_t)rv_msg_u(sd, @selector(stencilCompareFunction), 7);
            dss->_st[f][1] = (uint8_t)rv_msg_u(sd, @selector(stencilFailureOperation), 0);
            dss->_st[f][2] = (uint8_t)rv_msg_u(sd, @selector(depthFailureOperation), 0);
            dss->_st[f][3] = (uint8_t)rv_msg_u(sd, @selector(depthStencilPassOperation), 0);
            dss->_st[f][4] = (uint8_t)rv_msg_u(sd, @selector(readMask), 0xff);
            dss->_st[f][5] = (uint8_t)rv_msg_u(sd, @selector(writeMask), 0xff);
            if (dss->_st[f][0] != 7 || dss->_st[f][1] || dss->_st[f][2] || dss->_st[f][3])
                dss->_stencilEnabled = 1;
        }
    }
    return dss;
}
- (id)newSamplerStateWithDescriptor:(id)desc {
    MalumV3DSamplerState *s = [[MalumV3DSamplerState alloc] init];
    s->_device = self;
    s->_rvNormalized = 1;
    s->_rvLinear = 0;
    if (desc && [desc respondsToSelector:@selector(normalizedCoordinates)] &&
        [desc respondsToSelector:@selector(magFilter)] && [desc respondsToSelector:@selector(minFilter)]) {
        s->_rvValid = 1;
        s->_rvNormalized = [desc normalizedCoordinates] ? 1 : 0;
        /* MTLSamplerMinMagFilter: 0 nearest, 1 linear, 2 bicubic, which V3D doesn't have: linear comes closest */
        s->_rvMinLinear = [desc minFilter] != 0;
        s->_rvMagLinear = [desc magFilter] != 0;
        s->_rvLinear = s->_rvMinLinear || s->_rvMagLinear;
        if ([desc respondsToSelector:@selector(sAddressMode)]) s->_rvAddrS = (uint8_t)[desc sAddressMode];
        if ([desc respondsToSelector:@selector(tAddressMode)]) s->_rvAddrT = (uint8_t)[desc tAddressMode];
        if ([desc respondsToSelector:@selector(borderColor)]) s->_rvBorder = (uint8_t)[desc borderColor];
        s->_rvMip = (uint8_t)rv_msg_u(desc, @selector(mipFilter), 0);
        s->_rvAddrR = (uint8_t)rv_msg_u(desc, @selector(rAddressMode), 0);
        s->_rvCompare = (uint8_t)rv_msg_u(desc, @selector(compareFunction), 0);
        s->_rvLodMin = rv_msg_fl(desc, @selector(lodMinClamp), 0.0f);
        s->_rvLodMax = rv_msg_fl(desc, @selector(lodMaxClamp), RV_FLT_MAX);
        s->_rvAniso = (uint8_t)rv_msg_u(desc, @selector(maxAnisotropy), 1);
    }
    return s;
}
- (id)newHeapWithDescriptor:(id)desc {
    MalumV3DHeap *h = [[MalumV3DHeap alloc] init];
    h->_device = self;
    if (desc) {
        if ([desc respondsToSelector:@selector(size)]) h->_size = (NSUInteger)[desc performSelector:@selector(size)];
        h->_type = rv_msg_u(desc, @selector(type), 0) == 1;
        if ([desc respondsToSelector:@selector(storageMode)]) h->_storageMode = (NSUInteger)[desc performSelector:@selector(storageMode)];
        if ([desc respondsToSelector:@selector(cpuCacheMode)]) h->_cpuCacheMode = (NSUInteger)[desc performSelector:@selector(cpuCacheMode)];
    }
    if (MALUM_GPU_BUFFER_LIMIT && h->_size > MALUM_GPU_BUFFER_LIMIT) {
        [h release];
        return nil;
    }
    return h;
}
- (id)newFence {
    MalumV3DFence *f = [[MalumV3DFence alloc] init];
    f->_device = self;
    return f;
}
- (id)newEvent {
    MalumV3DEvent *e = [[MalumV3DEvent alloc] init];
    e->_device = self;
    return e;
}
- (id)newSharedEvent {
    MalumV3DEvent *e = [self newEvent];
    if (!rv_event_make_shared(e, 0)) {
        malum_public_log("newSharedEvent: no shareable page: nil");
        [e release];
        return nil;
    }
    return e;
}
/* the shared event behind a handle from -newSharedEventHandle (this or another process). A port
 * that is not such a page (e.g. an event of another Metal driver) cannot be mapped: nil. */
- (id)newSharedEventWithMachPort:(mach_port_t)p {
    MalumV3DEvent *e = [self newEvent];
    if (!p || !rv_event_make_shared(e, p)) {
        char b[128];
        snprintf(b, sizeof(b), "newSharedEventWithHandle: port %u is not a shared event page: nil", p);
        malum_public_log(b);
        [e release];
        return nil;
    }
    return e;
}
- (id)newSharedEventWithHandle:(id)h {
    if (!h || ![h respondsToSelector:@selector(eventPort)]) return nil;
    MalumV3DEvent *e = [self newSharedEventWithMachPort:[h eventPort]];
    if (e && [h respondsToSelector:@selector(label)]) [e setLabel:[h label]];
    return e;
}
/* macOS 27 WindowServer / SkyLight / CompositorMetal / QuartzCore SPIs */
- (BOOL)supportPriorityBand { return NO; }
- (BOOL)supportDynamicAttributeStride { return NO; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (BOOL)supportRayTracing { return NO; }
- (BOOL)supportsBufferWithIOSurface { return YES; }
- (BOOL)supportsSRGBwrites { return YES; }
- (BOOL)supportsBGR10A2 { return YES; }
- (BOOL)supportsP3DisplaySpace { return YES; }
/* Only for WindowServer, which draws recordings into them (ycbcr_target.inc). QuartzCore in it asks too, for the
 * packed formats of video surfaces (tv20 and the like), and does without those when it gets no texture. */
- (BOOL)supportsYCBCRFormats12 {
    return rv_ycc_on();
}
- (BOOL)isFramebufferReadSupported { return YES; }
- (BOOL)isFloat32FilteringSupported {
    return NO;
}
- (BOOL)supportsTextureSwizzle {
    return YES; /* descriptor and view swizzles (C5: mfcs_texture.swizzle) */
}
- (id)deviceWrapper { return self; }
- (id)newCommandQueueWithDescriptor:(id)desc {
    return
        [self newCommandQueueWithMaxCommandBufferCount:rv_msg_u(desc, @selector(maxCommandBufferCount), 64)];
}
- (NSUInteger)linearTextureAlignmentBytes { return 64; }
/* bytesPerRow alignment an IOSurface needs to be made into a texture. The base class reads it
 * from its own limits table, which this device does not fill (0), and CoreImage then renders
 * nothing. Clients check IOSurfaces sized by IOSurfaceAlignProperty (32-byte rows) against it,
 * so it must not exceed that; the compute path (mfcs) needs only texel alignment. */
- (NSUInteger)iosurfaceTextureAlignmentBytes {
    return 16;
}
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes {
    return 16;
}
/* QuartzCore's MetalBufferPool uses this as the minimum sub-allocation alignment. Returning 0
   (forwarding stub) makes align(cursor, 0) == 0, so a zero-sized arg rewinds the pool cursor and
   later args overwrite earlier MVP/vertex data of the same encoder (garbage first frames). */
- (NSUInteger)minConstantBufferAlignmentBytes {
    return 16;
}
- (NSUInteger)minBufferNoCopyAlignmentBytes {
    return 16384;
}
- (NSUInteger)deviceLinearTextureAlignmentBytes { return 64; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 64; }
- (NSUInteger)linearTextureArrayAlignmentBytes { return 64; }
- (NSUInteger)linearTextureArrayAlignmentSlice { return 64; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(NSUInteger)pf { (void)pf; return 64; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)pf { (void)pf; return 64; }
/* G4: the texture sizes newTextureWithDescriptor: makes (rv_tex_size_refusal). Core Animation
 * (CA::OGL::new_metal_context) and Core Image (CIMetalDeviceGetLimits) tile larger images to these. */
- (NSUInteger)maxTextureWidth1D {
    return RV_MAX_TEX_DIM;
}
- (NSUInteger)maxTextureWidth2D {
    return RV_MAX_TEX_DIM_2D;
}
- (NSUInteger)maxTextureHeight2D {
    return RV_MAX_TEX_DIM_2D;
}
- (NSUInteger)maxTextureWidth3D {
    return RV_MAX_TEX_DIM_3D;
}
- (NSUInteger)maxTextureHeight3D {
    return RV_MAX_TEX_DIM_3D;
}
- (NSUInteger)maxTextureDepth3D {
    return RV_MAX_TEX_DIM_3D;
}
- (NSUInteger)maxTextureDimensionCube {
    return RV_MAX_TEX_DIM;
}
- (NSUInteger)maxTextureLayers {
    return RV_MAX_TEX_LAYERS;
}
- (NSUInteger)maxTextureBufferWidth { return 65536; }
/* Core Animation reads these limits when it creates a Metal context. */
- (NSUInteger)maxColorAttachments {
    return MFRP_MAX_RTS;
}
- (NSUInteger)maxFragmentTextures {
    return MFCS_MAX_TEXTURES;
}
- (NSUInteger)maxVertexTextures {
    return MFCS_MAX_TEXTURES;
}
- (NSUInteger)maxFragmentSamplers {
    return MFCS_MAX_SAMPLERS;
}
- (NSUInteger)maxVertexSamplers {
    return MFCS_MAX_SAMPLERS;
}
- (NSUInteger)maxFragmentBuffers {
    return MFCS_MAX_BUFFERS;
}
- (NSUInteger)maxVertexBuffers {
    return MFCS_MAX_BUFFERS;
}
- (NSUInteger)maxVertexAttributes {
    return MFRP_MAX_ATTRS;
}
/* per pixel, all colour attachments: 8 render targets of up to 128 bits (RGBA32) in the V3D 7.1 tile buffer */
- (NSUInteger)maxFramebufferStorageBits {
    return MFRP_MAX_RTS * 128u;
}
- (NSUInteger)maxViewportCount {
    return 1;
}
/* function constant indices mfcs takes (mfcs_pipeline_create_raw: fc_set[2], fc_bytes[128]) */
- (NSUInteger)maxFunctionConstantIndices {
    return 128;
}
- (NSUInteger)maxTotalComputeThreadsPerThreadgroup {
    return rv_max_compute_threads();
}
- (NSUInteger)maxComputeThreadgroupMemoryAlignmentBytes {
    return 16;
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(id)desc {
    NSUInteger w = desc ? [desc width] : 256;
    NSUInteger h = desc ? [desc height] : 256;
    if (!w) w = 1; if (!h) h = 1;
    NSUInteger sz = (((w * 4) + 63) & ~63UL) * h;
    MTLSizeAndAlign r = { sz ? sz : 4096, 64 };
    return r;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)len options:(NSUInteger)opts {
    (void)opts;
    MTLSizeAndAlign r = {(len + 255) & ~255UL, 256}; /* RV_HEAP_ALIGN */
    return r;
}
- (id)newDefaultLibraryWithBundle:(id)b error:(NSError **)err {
    RV_BASE_LIB1(newDefaultLibraryWithBundle:error:, b);
    if (err) *err = nil;
    return rv_lib_tag([self newDefaultLibrary], b);
}
- (id)newLibraryWithFile:(NSString *)path error:(NSError **)err {
    RV_BASE_LIB_IF(newLibraryWithFile:error:, path, rv_ws_foreign_lib(path));
    if (err) *err = nil;
    return rv_lib_tag([self newDefaultLibrary], path);
}
- (id)newLibraryWithURL:(id)url error:(NSError **)err {
    RV_BASE_LIB_IF(newLibraryWithURL:error:, url, rv_ws_foreign_lib(url));
    if (err) *err = nil;
    return rv_lib_tag([self newDefaultLibrary], url);
}
- (id)newLibraryWithStitchedDescriptor:(id)desc error:(NSError **)err {
    RV_BASE_LIB_IF(newLibraryWithStitchedDescriptor:error:, desc, rv_ws_foreign_stitched(desc));
    (void)desc;
    if (err) *err = nil;
    return [self newDefaultLibrary];
}
- (id)newRenderPipelineStateWithDescriptor:(id)desc options:(NSUInteger)opts reflection:(id *)refl error:(NSError **)err {
    id pso = [self newRenderPipelineStateWithDescriptor:desc error:err];
    if (refl) *refl = pso ? reflect_render_pipeline(desc, opts) : nil;
    return pso;
}
- (void)newRenderPipelineStateWithDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    if (handler && malum_rv_async_pso(self, desc, (id)handler, 2, 0)) return;
    NSError *err = nil;
    id pso = [self newRenderPipelineStateWithDescriptor:desc error:&err];
    if (handler) malum_invoke_block2((id)handler, pso, err);
    if (pso) [pso release];
}
- (id)newComputePipelineStateWithFunction:(id)fn options:(NSUInteger)opts reflection:(id *)refl error:(NSError **)err {
    id pso = [self newComputePipelineStateWithFunction:fn error:err];
    if (refl) *refl = pso ? reflect_compute_pipeline(fn, opts) : nil;
    return pso;
}
/* A buffer over an IOSurface's memory (shared with every process that has the surface): the
 * CPU address is the surface's, locked for the buffer's lifetime like an IOSurface texture's, and
 * the GPU address its V3D import. nil when the surface cannot be locked - never a buffer that
 * merely has the surface's size. */
- (id)newBufferWithIOSurface:(void *)surf {
    if (!surf) return nil;
    const size_t sz = IOSurfaceGetAllocSize(surf);
    if (!sz || (MALUM_GPU_BUFFER_LIMIT && sz > MALUM_GPU_BUFFER_LIMIT)) return nil;
    CFRetain(surf);
    uint32_t lockOpts = 0u;
    kern_return_t lkr = IOSurfaceLock(surf, 0u, NULL);
    if (lkr != KERN_SUCCESS) {
        lockOpts = 1u; /* kIOSurfaceLockReadOnly */
        lkr = IOSurfaceLock(surf, lockOpts, NULL);
    }
    void *base = lkr == KERN_SUCCESS ? IOSurfaceGetBaseAddress(surf) : NULL;
    if (!base) {
        if (lkr == KERN_SUCCESS) IOSurfaceUnlock(surf, lockOpts, NULL);
        CFRelease(surf);
        char b[128];
        snprintf(b, sizeof(b), "newBufferWithIOSurface: surface %u could not be locked: no buffer",
                 IOSurfaceGetID(surf));
        malum_public_log(b);
        return nil;
    }
    MalumV3DBuffer *buf = [[MalumV3DBuffer alloc] init];
    buf->_device = self;
    buf->_conn = gDev.conn;
    buf->_iosurface = surf;
    buf->_ioLockOpts = lockOpts;
    buf->_contents = base;
    buf->_length = sz;
    uint32_t h = 0, va = 0;
    if (gDev.conn && malum_import(gDev.conn, IOSurfaceGetID(surf), &h, &va) && h &&
        (MALUM_GPU_BINDS_BY_HANDLE || va)) {
        buf->_boHandle = h;
        buf->_gpuVa = va;
    } /* else rv_buf_gpu gives GPU jobs a mirror of the surface's memory */
    return buf;
}
- (id)newTextureWithDescriptor:(id)desc iosurface:(void *)iosurface plane:(NSUInteger)plane slice:(NSUInteger)slice options:(NSUInteger)opts {
    (void)opts;
    /* slice > 0: refused for applications (C4, see the 4-argument variant) */
    return [self newTextureWithDescriptor:desc iosurface:iosurface plane:plane slice:slice];
}
/* Complete macOS 27 CoreAnimation / QuartzCore / SkyLight library, archive & pipeline SPIs */
/* CoreImage hands its stitched kernels over as an MTLStitchedLibraryDescriptor through this
 * generic entry point (newLibraryWithStitchedDescriptor: is not what it calls) */
- (id)newLibraryWithDescriptor:(id)desc error:(NSError **)err {
    RV_BASE_LIB_IF(newLibraryWithDescriptor:error:, desc, rv_ws_foreign_stitched(desc));
    (void)desc;
    if (err) *err = nil;
    return [self newDefaultLibrary];
}
- (id)newLibraryWithDescriptorSPI:(id)desc error:(NSError **)err {
    RV_BASE_LIB_IF(newLibraryWithDescriptorSPI:error:, desc, rv_ws_foreign_stitched(desc));
    (void)desc;
    if (err) *err = nil;
    return [self newDefaultLibrary];
}
- (void)newLibraryWithDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    if (RV_APP_LIBS || rv_ws_foreign_stitched(desc)) {
        SEL s_ = @selector(newLibraryWithDescriptor:completionHandler:);
        rv_libasync1_fn f = (rv_libasync1_fn)rv_base_imp(s_);
        if (f) {
            f(self, s_, desc, (id)handler);
            return;
        }
    }
    (void)desc; id lib = [self newDefaultLibrary];
    if (handler) malum_invoke_block2((id)handler, lib, nil);
    if (lib) [lib release];
}
- (void)newLibraryWithSource:(NSString *)src options:(id)opts completionHandler:(void (^)(id, NSError *))handler {
    if (RV_APP_LIBS) {
        SEL s_ = @selector(newLibraryWithSource:options:completionHandler:);
        rv_libasync2_fn f = (rv_libasync2_fn)rv_base_imp(s_);
        if (f) {
            f(self, s_, src, opts, (id)handler);
            return;
        }
    }
    (void)src; (void)opts; id lib = [self newDefaultLibrary];
    if (handler) malum_invoke_block2((id)handler, lib, nil);
    if (lib) [lib release];
}
- (void)newLibraryWithStitchedDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    if (RV_APP_LIBS || rv_ws_foreign_stitched(desc)) {
        SEL s_ = @selector(newLibraryWithStitchedDescriptor:completionHandler:);
        rv_libasync1_fn f = (rv_libasync1_fn)rv_base_imp(s_);
        if (f) {
            f(self, s_, desc, (id)handler);
            return;
        }
    }
    (void)desc; id lib = [self newDefaultLibrary];
    if (handler) malum_invoke_block2((id)handler, lib, nil);
    if (lib) [lib release];
}
- (id)newLibraryWithStitchedDescriptorSPI:(id)desc error:(NSError **)err {
    RV_BASE_LIB_IF(newLibraryWithStitchedDescriptorSPI:error:, desc, rv_ws_foreign_stitched(desc));
    (void)desc;
    if (err) *err = nil;
    return [self newDefaultLibrary];
}
/* MetalPerformanceShaders joins its kernels through newLibraryWithDAG: (Geekbench 7, Core ML); WindowServer keeps the built-in library */
#define RV_BASE_LIB2(sel_, a_, b_)                                                                           \
    do {                                                                                                     \
        if (RV_APP_LIBS) {                                                                                   \
            id (*f_)(id, SEL, id, const void *, NSError **) =                                                \
                (id(*)(id, SEL, id, const void *, NSError **))rv_base_imp(@selector(sel_));                  \
            if (f_) return f_(self, @selector(sel_), a_, (const void *)(b_), err);                           \
        }                                                                                                    \
    } while (0)
- (id)newLibraryWithCIFilters:(id)f imageFilterFunctionInfo:(const void *)i error:(NSError **)err {
    RV_BASE_LIB2(newLibraryWithCIFilters:imageFilterFunctionInfo:error:, f, i);
    (void)f;
    (void)i;
    if (err) *err = nil;
    return [self newDefaultLibrary];
}
- (id)newLibraryWithCIFiltersForComputePipeline:(id)f imageFilterFunctionInfo:(const void *)i error:(NSError **)err { (void)f; (void)i; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newLibraryWithImageFilterFunctionsSPI:(id)f
                    imageFilterFunctionInfo:(const void *)i
                                      error:(NSError **)err {
    RV_BASE_LIB2(newLibraryWithImageFilterFunctionsSPI:imageFilterFunctionInfo:error:, f, i);
    (void)f;
    (void)i;
    if (err) *err = nil;
    return [self newDefaultLibrary];
}
- (id)newLibraryWithDAG:(id)d functions:(id)f error:(NSError **)err {
    RV_BASE_LIB2(newLibraryWithDAG:functions:error:, d, f);
    (void)d;
    (void)f;
    if (err) *err = nil;
    return [self newDefaultLibrary];
}
- (id)newLibraryWithGraphs:(id)g functions:(id)f error:(NSError **)err { (void)g; (void)f; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newLibraryWithGraphsSPI:(id)g functions:(id)f error:(NSError **)err { (void)g; (void)f; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newLibraryWithMPSGraphPackageURL:(id)u name:(id)n error:(NSError **)err {
    RV_BASE_LIB2(newLibraryWithMPSGraphPackageURL:name:error:, u, n);
    (void)u;
    (void)n;
    if (err) *err = nil;
    return [self newDefaultLibrary];
}
- (id)newBinaryArchiveWithDescriptor:(id)desc error:(NSError **)err {
    (void)desc;
    /* MTLBinaryArchiveError has no unsupported case. */
    if (err) *err = rv_error_in_domain("MTLBinaryArchiveDomain", 4, "V3D does not implement binary archives");
    return nil;
}
/* The superclass has neither of these, so an app that asks without checking the GPU family first ended with an
 * unrecognized selector. nil and an empty tile are what Metal has for "not here". */
- (id)newIndirectCommandBufferWithDescriptor:(id)desc
                             maxCommandCount:(NSUInteger)count
                                     options:(NSUInteger)options {
    (void)desc;
    (void)count;
    (void)options;
    return nil;
}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type
                             pixelFormat:(NSUInteger)format
                             sampleCount:(NSUInteger)samples {
    (void)type;
    (void)format;
    (void)samples;
    return (MTLSize){0, 0, 0};
}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type
                             pixelFormat:(NSUInteger)format
                             sampleCount:(NSUInteger)samples
                          sparsePageSize:(NSInteger)page {
    (void)page;
    return [self sparseTileSizeWithTextureType:type pixelFormat:format sampleCount:samples];
}
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)err {
    (void)path;
    if (err) *err = rv_make_error(1, "V3D does not implement pipeline libraries");
    return nil;
}
- (id)newDynamicLibrary:(id)lib error:(NSError **)err {
    (void)lib;
    if (err)
        *err = rv_error_in_domain("MTLDynamicLibraryDomain", 5, "V3D does not support dynamic libraries");
    return nil;
}
- (id)newDynamicLibrary:(id)lib computeDescriptor:(id)d error:(NSError **)err {
    (void)lib;
    (void)d;
    if (err)
        *err = rv_error_in_domain("MTLDynamicLibraryDomain", 5, "V3D does not support dynamic libraries");
    return nil;
}
- (id)newDynamicLibraryWithURL:(id)u error:(NSError **)err {
    (void)u;
    if (err)
        *err = rv_error_in_domain("MTLDynamicLibraryDomain", 5, "V3D does not support dynamic libraries");
    return nil;
}
- (id)newDynamicLibraryWithURL:(id)u options:(NSUInteger)o error:(NSError **)err {
    (void)u;
    (void)o;
    if (err)
        *err = rv_error_in_domain("MTLDynamicLibraryDomain", 5, "V3D does not support dynamic libraries");
    return nil;
}
- (id)newDynamicLibraryFromURL:(id)u error:(NSError **)err {
    (void)u;
    if (err)
        *err = rv_error_in_domain("MTLDynamicLibraryDomain", 5, "V3D does not support dynamic libraries");
    return nil;
}
- (id)newDynamicLibraryWithDescriptor:(id)d error:(NSError **)err {
    (void)d;
    if (err)
        *err = rv_error_in_domain("MTLDynamicLibraryDomain", 5, "V3D does not support dynamic libraries");
    return nil;
}
- (void)newRenderPipelineStateWithDescriptor:(id)desc options:(NSUInteger)opts completionHandler:(void (^)(id, id, NSError *))handler {
    if (handler && malum_rv_async_pso(self, desc, (id)handler, 3, opts)) return;
    NSError *err = nil;
    id refl = nil, pso = [self newRenderPipelineStateWithDescriptor:desc
                                                            options:opts
                                                         reflection:&refl
                                                              error:&err];
    if (handler) malum_invoke_block3((id)handler, pso, refl, err);
    if (pso) [pso release];
}
/* a tile render pipeline (MTLTileRenderPipelineDescriptor). Its tile function is a kernel on
 * the render pass's tile memory, which V3D has no programmable form of: mfcs runs it as a compute
 * kernel with the tile memory in memory - render target n is the colour attachment's texture, bound
 * at texture slot MFCS_TILE_RT_SLOT(n), read and written at the threadgroup's tile - and the render
 * encoder runs it after the draws before -dispatchThreadsPerTile: have landed (rv_tile_dispatch).
 * An explicit imageblock (data kept in tile memory across the pass, for fragment functions too)
 * has no memory between V3D's tile passes and is refused with the reason. */
static id rv_new_tile_pipeline(MalumV3DMTLDevice *dev, id desc, NSError **err) {
    char msg[440], emsg[320];
    msg[0] = emsg[0] = 0;
    id fn = desc ? rv_msg_o(desc, @selector(tileFunction)) : nil;
    NSString *nm = fn && [fn respondsToSelector:@selector(name)] ? [fn name] : nil;
    const char *name = nm ? [nm UTF8String] : NULL;
    struct mfcs_pipeline *mp = NULL;
    if (!fn || !name) {
        snprintf(msg, sizeof(msg), "tile render pipeline: no tile function");
    } else if (!mfcs_init(gDev.conn)) {
        snprintf(msg, sizeof(msg), "tile render pipeline %s: V3D compute back end unavailable", name);
    } else if (malum_is_cls(fn, "MalumV3DFunction")) {
        /* WindowServer's built-in library: QuartzCore's tile function (tile_*), from its AIR */
        MalumV3DFunction *rf = (MalumV3DFunction *)fn;
        const char *an = rf->_airName ? [rf->_airName UTF8String] : name;
        size_t n = 0;
        const void *bc = an ? rv_qc_air(an, &n) : NULL;
        uint64_t fcSet[2];
        uint8_t fcBytes[128][16];
        if (!an) an = name;
        if (!bc || !n)
            snprintf(msg, sizeof(msg), "tile render pipeline %s: no AIR in " RV_QC_METALLIB, an);
        else if (!rv_ws_air_fc(rf, bc, n, fcSet, fcBytes, emsg, sizeof(emsg)) ||
                 !(mp = mfcs_pipeline_create_raw(bc, n, an, fcSet, (const uint8_t(*)[16])fcBytes, emsg,
                                                 sizeof(emsg))))
            snprintf(msg, sizeof(msg), "tile render pipeline %s: %s", an, emsg);
    } else {
        id bc = [fn respondsToSelector:@selector(bitcodeData)] ? [fn bitcodeData] : nil;
        const void *bytes = bc ? [bc bytes] : NULL;
        const NSUInteger len = bc ? [bc length] : 0;
        if (!bytes || !len)
            snprintf(msg, sizeof(msg), "tile render pipeline %s: function (%s) has no AIR bitcode", name,
                     object_getClassName(fn));
        else if (!(mp = mfcs_pipeline_create(bytes, len, name, NULL, emsg, sizeof(emsg))))
            snprintf(msg, sizeof(msg), "tile render pipeline %s: %s", name, emsg);
    }
    NSUInteger pf[8] = {0};
    const uint32_t rts = mp ? mfcs_pipeline_tile_rt_mask(mp) : 0;
    if (mp && mfcs_pipeline_imageblock_pixel_bytes(mp))
        snprintf(msg, sizeof(msg),
                 "tile render pipeline %s: an explicit imageblock (tile memory kept across the render "
                 "pass) has no equivalent between V3D's tile passes",
                 name);
    else if (mp && (rts >> MFRP_MAX_RTS))
        snprintf(msg, sizeof(msg), "tile render pipeline %s: tile memory render target above %u", name,
                 MFRP_MAX_RTS - 1);
    id cas = mp && !msg[0] ? rv_msg_o(desc, @selector(colorAttachments)) : nil;
    for (unsigned i = 0; mp && !msg[0] && i < MFRP_MAX_RTS; ++i) {
        id ca = cas ? [cas objectAtIndexedSubscript:i] : nil;
        pf[i] = ca ? rv_msg_u(ca, @selector(pixelFormat), 0) : 0;
        if ((rts >> i & 1u) && !pf[i])
            snprintf(msg, sizeof(msg),
                     "tile render pipeline %s: render target %u of its tile memory has no pixel format", name,
                     i);
    }
    if (msg[0]) {
        if (mp) mfcs_pipeline_destroy(mp);
        if (gDev.isWindowServer) rv_ws_air_log("%s", msg);
        malum_public_log(msg);
        if (err) *err = rv_make_error(2 /* MTLLibraryErrorCompileFailure */, msg);
        return nil;
    }
    MalumV3DComputePipelineState *cs = [[MalumV3DComputePipelineState alloc] init];
    cs->_device = dev;
    cs->_fnName = [nm retain];
    cs->_mfcs = mp;
    MalumV3DRenderPipelineState *pso = [[MalumV3DRenderPipelineState alloc] init];
    pso->_device = dev;
    id lbl = rv_msg_o(desc, @selector(label));
    if (lbl) pso->_label = [lbl retain];
    pso->_fragName = [nm retain];
    pso->_rvTileCs = cs;
    pso->_rvTileRts = rts;
    for (unsigned i = 0; i < 8; ++i)
        pso->_rvTilePf[i] = pf[i];
    pso->_rvTileTgMatch = rv_msg_u(desc, @selector(threadgroupSizeMatchesTileSize), 0) ? YES : NO;
    if (gDev.isWindowServer)
        rv_ws_air_log("tile pipeline %s from %s AIR (render targets 0x%x, max_t=%u)", name,
                      malum_is_cls(fn, "MalumV3DFunction") ? "QuartzCore" : "its", rts,
                      mfcs_pipeline_max_threads(mp));
    return pso;
}
- (id)newRenderPipelineStateWithTileDescriptor:(id)desc error:(NSError **)err {
    return [self newRenderPipelineStateWithTileDescriptor:desc options:0 reflection:NULL error:err];
}
- (id)newRenderPipelineStateWithTileDescriptor:(id)desc options:(NSUInteger)opts reflection:(id *)refl error:(NSError **)err {
    (void)opts;
    if (refl) *refl = nil;
    if (err) *err = nil;
    return rv_new_tile_pipeline(self, desc, err);
}
- (void)newRenderPipelineStateWithTileDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    NSError *err = nil;
    id pso = [self newRenderPipelineStateWithTileDescriptor:desc options:0 reflection:NULL error:&err];
    if (handler) malum_invoke_block2((id)handler, pso, err);
    if (pso) [pso release];
}
- (void)newRenderPipelineStateWithTileDescriptor:(id)desc options:(NSUInteger)opts completionHandler:(void (^)(id, id, NSError *))handler {
    NSError *err = nil;
    id pso = [self newRenderPipelineStateWithTileDescriptor:desc options:opts reflection:NULL error:&err];
    if (handler) malum_invoke_block3((id)handler, pso, nil, err);
    if (pso) [pso release];
}
/* Mesh render pipelines (object and mesh functions): V3D has no mesh shading - applications get nil
 * and the reason. WindowServer's descriptors go down the vertex path. */
- (id)rvMeshRefusal:(id)desc error:(NSError **)err {
    id mf = rv_msg_o(desc, @selector(meshFunction)), of = rv_msg_o(desc, @selector(objectFunction));
    NSString *mn = mf ? rv_msg_o(mf, @selector(name)) : nil, *on = of ? rv_msg_o(of, @selector(name)) : nil;
    char msg[300];
    snprintf(msg, sizeof(msg),
             "render pipeline (object %s, mesh %s): mesh render pipelines are not supported on V3D",
             on ? [on UTF8String] : "-", mn ? [mn UTF8String] : "-");
    static int sLogs = 0;
    if (sLogs < 20) {
        ++sLogs;
        malum_public_log(msg);
    }
    if (err) *err = rv_make_error(2 /* MTLLibraryErrorCompileFailure */, msg);
    return nil;
}
- (id)newRenderPipelineStateWithMeshDescriptor:(id)desc error:(NSError **)err {
    if (!gDev.isWindowServer) return [self rvMeshRefusal:desc error:err];
    return [self newRenderPipelineStateWithDescriptor:desc error:err];
}
- (id)newRenderPipelineStateWithMeshDescriptor:(id)desc options:(NSUInteger)opts reflection:(id *)refl error:(NSError **)err {
    (void)opts;
    if (refl) *refl = nil;
    if (!gDev.isWindowServer) return [self rvMeshRefusal:desc error:err];
    return [self newRenderPipelineStateWithDescriptor:desc error:err];
}
- (id)newRenderPipelineWithDescriptor:(id)desc vertexVariant:(void *)vv fragmentVariant:(void *)fv errorMessage:(id *)em {
    (void)vv; (void)fv; if (em) *em = nil; return [self newRenderPipelineStateWithDescriptor:desc error:NULL];
}
- (id)newRenderPipelineWithTileDescriptor:(id)desc tileVariant:(void *)tv errorMessage:(id *)em {
    (void)tv;
    NSError *e = nil;
    id pso = [self newRenderPipelineStateWithTileDescriptor:desc options:0 reflection:NULL error:&e];
    if (em) *em = pso || !e ? nil : rv_msg_o(e, @selector(localizedDescription));
    return pso;
}
static id malum_cs_desc_fn(id desc) {
    /* keep the kernel's name (QuartzCore builds compute pipelines from descriptors) */
    if (desc && [desc respondsToSelector:@selector(computeFunction)])
        return [desc performSelector:@selector(computeFunction)];
    return nil;
}
/* Dynamic libraries a pipeline descriptor brings (preloadedLibraries / insertLibraries, or a render
 * stage's): the device has none (supportsDynamicLibraries NO), so a function that calls into one
 * cannot be translated - refused with the reason. NULL: none. */
static const char *rv_desc_dylibs(id desc, SEL which, const char *what, char *why, size_t whyLen) {
    NSArray *libs = [desc respondsToSelector:which] ? rv_msg_o(desc, which) : nil;
    if (![libs count]) return NULL;
    snprintf(why, whyLen, "%s: %lu dynamic librar%s (supportsDynamicLibraries is NO on V3D)", what,
             (unsigned long)[libs count], [libs count] == 1 ? "y" : "ies");
    return why;
}
/* What a compute pipeline descriptor asks for beyond its function that V3D does not do: NULL,
 * else the reason (stage input attributes - a kernel's [[stage_in]] fetched through
 * stageInputDescriptor; mfcs has no vertex fetch for compute - or dynamic libraries). Read and
 * honoured elsewhere: label, maxTotalThreadsPerThreadgroup, linkedFunctions (rv_new_air_compute_pipeline).
 * Hints that change nothing here: threadGroupSizeIsMultipleOfThreadExecutionWidth,
 * requiredThreadsPerThreadgroup (Apple keeps maxTotalThreadsPerThreadgroup), buffers' mutability,
 * binaryArchives, shaderValidation, supportIndirectCommandBuffers (the pipeline answers NO: no
 * indirect command buffers), supportAddingBinaryFunctions / maxCallStackDepth (no function pointers). */
static const char *rv_cs_desc_refusal(id desc) {
    static char why[160];
    if (rv_desc_dylibs(desc, @selector(preloadedLibraries), "compute pipeline: preloadedLibraries", why,
                       sizeof(why)) ||
        rv_desc_dylibs(desc, @selector(insertLibraries), "compute pipeline: insertLibraries", why,
                       sizeof(why)))
        return why;
    id sid = rv_msg_o(desc, @selector(stageInputDescriptor));
    id attrs = rv_msg_o(sid, @selector(attributes));
    for (NSUInteger i = 0; attrs && i < 31; ++i) {
        id a = [attrs objectAtIndexedSubscript:i];
        if (a && rv_msg_u(a, @selector(format), 0)) {
            snprintf(why, sizeof(why),
                     "compute pipeline: stageInputDescriptor attribute %lu ([[stage_in]] kernel input "
                     "fetched from buffers) is not supported",
                     (unsigned long)i);
            return why;
        }
    }
    return NULL;
}
- (id)rvNewCSWithDescriptor:(id)desc error:(NSError **)err {
    const char *why = rv_cs_desc_refusal(desc);
    if (why) {
        if (err) *err = rv_make_error(2, why);
        return nil;
    }
    id fn = malum_cs_desc_fn(desc);
    if (fn && !malum_is_cls(fn, "MalumV3DFunction")) return rv_new_air_compute_pipeline(self, fn, desc, err);
    return [self newComputePipelineStateWithFunction:fn error:err];
}
- (id)newComputePipelineStateWithDescriptor:(id)desc error:(NSError **)err {
    return [self rvNewCSWithDescriptor:desc error:err];
}
- (id)newComputePipelineStateWithDescriptor:(id)desc options:(NSUInteger)opts reflection:(id *)refl error:(NSError **)err {
    id pso = [self rvNewCSWithDescriptor:desc error:err];
    if (refl) *refl = pso ? reflect_compute_pipeline(malum_cs_desc_fn(desc), opts) : nil;
    return pso;
}
- (void)newComputePipelineStateWithDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    NSError *err = nil;
    id pso = [self rvNewCSWithDescriptor:desc error:&err];
    if (handler) malum_invoke_block2((id)handler, pso, err);
    if (pso) [pso release];
}
- (void)newComputePipelineStateWithDescriptor:(id)desc options:(NSUInteger)opts completionHandler:(void (^)(id, id, NSError *))handler {
    NSError *err = nil;
    id refl = nil, pso = [self newComputePipelineStateWithDescriptor:desc
                                                             options:opts
                                                          reflection:&refl
                                                               error:&err];
    if (handler) malum_invoke_block3((id)handler, pso, refl, err);
    if (pso) [pso release];
}
- (void)newComputePipelineStateWithFunction:(id)fn completionHandler:(void (^)(id, NSError *))handler {
    NSError *err = nil;
    id pso = [self newComputePipelineStateWithFunction:fn error:&err];
    if (handler) malum_invoke_block2((id)handler, pso, err);
    if (pso) [pso release];
}
- (void)newComputePipelineStateWithFunction:(id)fn options:(NSUInteger)opts completionHandler:(void (^)(id, id, NSError *))handler {
    NSError *err = nil;
    id refl = nil, pso = [self newComputePipelineStateWithFunction:fn
                                                           options:opts
                                                        reflection:&refl
                                                             error:&err];
    if (handler) malum_invoke_block3((id)handler, pso, refl, err);
    if (pso) [pso release];
}
- (id)newComputePipelineWithDescriptor:(id)desc variant:(void *)v errorMessage:(id *)em {
    (void)desc; (void)v; if (em) *em = nil; return [self newComputePipelineStateWithFunction:nil error:NULL];
}
- (id)newArgumentEncoderWithArguments:(id)args {
    (void)args;
    MalumV3DArgumentEncoder *ae = [[MalumV3DArgumentEncoder alloc] init];
    ae->_device = self;
    return ae;
}
- (id)newFunctionWithGLIR:(void *)ir functionType:(NSUInteger)ft { (void)ir; (void)ft; return [[self newDefaultLibrary] newFunctionWithName:nil]; }
- (id)newFunctionWithGLCoreIR:(void *)ir functionType:(NSUInteger)ft { (void)ir; (void)ft; return [[self newDefaultLibrary] newFunctionWithName:nil]; }
- (id)newFunctionWithGLESIR:(void *)ir functionType:(NSUInteger)ft { (void)ir; (void)ft; return [[self newDefaultLibrary] newFunctionWithName:nil]; }
- (id)newFunctionWithIR:(void *)ir { (void)ir; return [[self newDefaultLibrary] newFunctionWithName:nil]; }
@end
