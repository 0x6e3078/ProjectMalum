#ifdef WEBGL_HOST_INTERPOSE
/* The library half: linked by the test, so that dyld takes the replacements at launch.
 *  - ANGLE asks Metal for the devices and gets ours; with none set it gets this Mac's (the control run).
 *  - The plug-in's accelerator is a stand-in: buffers are plain memory, jobs are checked (every buffer they name must
 *    exist) and count as done at once. Nothing is drawn, but shaders are compiled and command lists written. */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/mman.h>
#include "v3d_jobs.h"
id<MTLDevice> gWebGLHostDevice;
mach_port_t gWebGLHostAccelerator; /* service and connection in one */
unsigned gWebGLHostJobs[4],
    gWebGLHostStray; /* CL, TFU, CSD, others; jobs with a buffer that does not exist */
static id<MTLDevice> our_default_device(void) __attribute__((ns_returns_retained));
static id<MTLDevice> our_default_device(void) {
    return gWebGLHostDevice ?: MTLCreateSystemDefaultDevice();
}
static NSArray *our_devices(void) __attribute__((ns_returns_retained));
static NSArray *our_devices(void) {
    return gWebGLHostDevice ? @[ gWebGLHostDevice ] : MTLCopyAllDevices();
}
enum { BUFFERS = 65536 };
static struct {
    void *mem;
    uint32_t va, size;
    IOSurfaceRef surface;
} gBuf[BUFFERS];
static uint32_t gBufs = 1, gVa = 0x100000;
static uint64_t gSeq;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
enum { WEBGL_HOST_HIST = 64, WEBGL_HOST_HIST_BOS = 32 };
static struct {
    uint64_t seq;
    uint32_t method;
    uint32_t bo_count;
    uint32_t bo_handles[WEBGL_HOST_HIST_BOS];
} gJobHist[WEBGL_HOST_HIST];
__attribute__((visibility("default"))) uint64_t webgl_host_seq(void) {
    pthread_mutex_lock(&gLock);
    const uint64_t s = gSeq;
    pthread_mutex_unlock(&gLock);
    return s;
}
__attribute__((visibility("default"))) unsigned
webgl_host_jobs_with_surface(uint64_t after_seq, uint64_t through_seq, IOSurfaceID sid,
                             unsigned *queued_out) {
    unsigned matched = 0, queued = 0;
    pthread_mutex_lock(&gLock);
    for (uint32_t i = 0; i < WEBGL_HOST_HIST; i++) {
        const uint64_t s = gJobHist[i].seq;
        if (s <= after_seq || s > through_seq) continue;
        const uint32_t m = gJobHist[i].method;
        if (m == MALUM_SUBMIT_CL2 || m == MALUM_SUBMIT_TFU2 || m == MALUM_SUBMIT_CSD2) queued++;
        for (uint32_t k = 0; k < gJobHist[i].bo_count; k++) {
            const uint32_t h = gJobHist[i].bo_handles[k];
            if (h && h < BUFFERS && gBuf[h].mem && gBuf[h].surface &&
                IOSurfaceGetID(gBuf[h].surface) == sid) {
                matched++;
                break;
            }
        }
    }
    pthread_mutex_unlock(&gLock);
    if (queued_out) *queued_out = queued;
    return matched;
}
#ifdef WEBGL_HOST_MODEL
/* Queued jobs run when somebody waits for them, which is as late as a GPU may be: whoever looks at their output,
 * writes to their input or gives their memory away without waiting changes the picture. */
static struct {
    uint32_t method, handle; /* MALUM_RELEASE_BUFFER: the kernel keeps the memory of the jobs before */
    uint64_t seq;
    union {
        MalumQueuedCl cl;
        MalumQueuedTfu tfu;
        MalumQueuedCsd csd;
    } rec;
} gLate[256];
static uint32_t gLates;
static bool gGone[65536];
static void let_go(uint32_t handle);
static void run_late(uint64_t until) {
    uint32_t n = 0;
    for (; n < gLates && gLate[n].seq <= until; n++)
        if (gLate[n].method == MALUM_RELEASE_BUFFER)
            let_go(gLate[n].handle);
        else
            WEBGL_HOST_MODEL(gLate[n].method, &gLate[n].rec);
    memmove(gLate, gLate + n, (gLates - n) * sizeof(gLate[0]));
    gLates -= n;
}
static void later(uint32_t method, uint32_t handle, const void *rec, size_t size, uint64_t seq) {
    if (gLates == 256) run_late(gLate[128].seq);
    gLate[gLates].method = method, gLate[gLates].handle = handle, gLate[gLates].seq = seq;
    if (size) memcpy(&gLate[gLates].rec, rec, size);
    gLates++;
}
#endif
/* the accelerator's buffers that nobody released (buffer_owner_test.m) */
unsigned webgl_host_live(void) {
    unsigned n = 0;
    pthread_mutex_lock(&gLock);
    for (uint32_t i = 1; i < gBufs; i++)
        n += gBuf[i].mem != NULL;
    pthread_mutex_unlock(&gLock);
    return n;
}
static bool mine(mach_port_t c) {
    return c && c == gWebGLHostAccelerator;
}
static kern_return_t our_open(io_service_t s, task_port_t t, uint32_t type, io_connect_t *c) {
    if (!mine(s)) return IOServiceOpen(s, t, type, c);
    *c = s;
    return KERN_SUCCESS;
}
static kern_return_t our_close(io_connect_t c) {
    return mine(c) ? KERN_SUCCESS : IOServiceClose(c);
}
static void job(int kind, const uint32_t *handles, uint32_t n) {
    ++gWebGLHostJobs[kind];
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t h = handles[i] & ~MALUM_JOB_READS;
        if (h && (h >= BUFFERS || !gBuf[h].mem)) ++gWebGLHostStray;
    }
}
static void let_go(uint32_t handle) {
    if (gBuf[handle].surface)
        CFRelease(gBuf[handle].surface);
    else
        munmap(gBuf[handle].mem, gBuf[handle].size);
    gBuf[handle].mem = NULL;
}
static kern_return_t request(uint32_t method, const uint64_t *in, uint32_t nin, const void *rec,
                             uint64_t *out, uint32_t *nout) {
    const uint32_t room = nout ? *nout : 0;
    if (nout) *nout = 0;
    switch (malum_plain_method(method)) {
    case MALUM_IMPORT_SURFACE:
    case MALUM_CREATE_BUFFER: {
        IOSurfaceRef io = method == MALUM_IMPORT_SURFACE ? IOSurfaceLookup((IOSurfaceID)in[0]) : NULL;
        if (method == MALUM_IMPORT_SURFACE && !io) return kIOReturnNotFound;
        const uint64_t size = ((io ? IOSurfaceGetAllocSize(io) : in[0]) + 0x3fff) & ~0x3fffull;
        if (gBufs == BUFFERS || !size || size > 0xf0000000u - gVa) {
            /* addresses are not used again: what is drawn from here on proves nothing */
            if (gBufs == BUFFERS || size < 0x10000000u) ++gWebGLHostStray;
            return kIOReturnNoMemory;
        }
        void *m = io ? IOSurfaceGetBaseAddress(io)
                     : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (m == MAP_FAILED) return kIOReturnNoMemory;
        gBuf[gBufs].surface = io, gBuf[gBufs].mem = m, gBuf[gBufs].va = gVa,
        gBuf[gBufs].size = (uint32_t)size;
        out[0] = gBufs++, out[1] = gVa, out[2] = size;
        gVa += (uint32_t)size + 0x4000;
        *nout = 3;
        return KERN_SUCCESS;
    }
    case MALUM_RELEASE_BUFFER:
        if (in[0] >= BUFFERS || !gBuf[in[0]].mem) return kIOReturnNotFound;
#ifdef WEBGL_HOST_MODEL
        if (gGone[in[0]]) return kIOReturnNotFound;
        gGone[in[0]] = true;
        if (gLates) {
            later(MALUM_RELEASE_BUFFER, (uint32_t)in[0], NULL, 0, gSeq);
            return KERN_SUCCESS;
        }
#endif
        let_go((uint32_t)in[0]);
        return KERN_SUCCESS;
    case MALUM_SYNC_BUFFER: {
        if (in[0] >= BUFFERS || !gBuf[in[0]].mem) return kIOReturnNotFound;
        uint64_t first = 0, count = gBuf[in[0]].size;
        if (nin == 3 && !malum_sync_range(gBuf[in[0]].va, gBuf[in[0]].size, in[1], in[2], &first, &count))
            return kIOReturnNotFound;
#ifdef WEBGL_HOST_CLEAN
        WEBGL_HOST_CLEAN((uint32_t)in[0], first, count); /* cache_test.m */
#endif
        return KERN_SUCCESS;
    }
    case MALUM_QUERY_QUEUE:
    case MALUM_WAIT_SEQNO: {
#ifdef WEBGL_HOST_MODEL
        run_late(malum_plain_method(method) == MALUM_WAIT_SEQNO ? in[0] : UINT64_MAX);
#endif
        const uint32_t n = room < MALUM_QUEUE_WORDS ? room : MALUM_QUEUE_WORDS;
        memset(out, 0, n * sizeof(*out));
        if (n > 0) out[0] = gSeq;
#ifdef WEBGL_HOST_MODEL
        if (n > 0 && gLates) out[0] = gLate[0].seq - 1;
#endif
        if (n > 1) out[1] = gSeq;
        *nout = n;
        return KERN_SUCCESS;
    }
    case MALUM_SUBMIT_CL2:
        job(0, ((const MalumQueuedCl *)rec)->bo_handles, ((const MalumQueuedCl *)rec)->bo_count);
        break;
    case MALUM_SUBMIT_TFU2:
        job(1, ((const MalumQueuedTfu *)rec)->bo_handles, ((const MalumQueuedTfu *)rec)->bo_count);
        break;
    case MALUM_SUBMIT_CSD2:
        job(2, ((const MalumQueuedCsd *)rec)->bo_handles, ((const MalumQueuedCsd *)rec)->bo_count);
        break;
    case MALUM_SUBMIT_CL:
        job(0, NULL, 0);
        break;
    case MALUM_SUBMIT_TFU:
        job(1, NULL, 0);
        break;
    case MALUM_SUBMIT_CSD:
        job(2, NULL, 0);
        break;
    default:
        job(3, NULL, 0);
        printf("     request %u?\n", method);
        return kIOReturnUnsupported;
    }
    const uint32_t plain_m = malum_plain_method(method);
#ifdef WEBGL_HOST_MODEL
    { /* a job without the queue overtakes it: it runs now (web_jobs_test.m) */
        const size_t size = plain_m == MALUM_SUBMIT_CL2    ? sizeof(MalumQueuedCl)
                            : plain_m == MALUM_SUBMIT_TFU2 ? sizeof(MalumQueuedTfu)
                            : plain_m == MALUM_SUBMIT_CSD2 ? sizeof(MalumQueuedCsd)
                                                           : 0;
        if (size)
            later(plain_m, 0, rec, size, gSeq + 1);
        else
            WEBGL_HOST_MODEL(plain_m, rec);
    }
#endif
    ++gSeq;
    {
        const uint32_t *bos = plain_m == MALUM_SUBMIT_CL2    ? ((const MalumQueuedCl *)rec)->bo_handles
                              : plain_m == MALUM_SUBMIT_TFU2 ? ((const MalumQueuedTfu *)rec)->bo_handles
                              : plain_m == MALUM_SUBMIT_CSD2 ? ((const MalumQueuedCsd *)rec)->bo_handles
                                                             : NULL;
        const uint32_t nbos = plain_m == MALUM_SUBMIT_CL2    ? ((const MalumQueuedCl *)rec)->bo_count
                              : plain_m == MALUM_SUBMIT_TFU2 ? ((const MalumQueuedTfu *)rec)->bo_count
                              : plain_m == MALUM_SUBMIT_CSD2 ? ((const MalumQueuedCsd *)rec)->bo_count
                                                             : 0;
        const uint32_t slot = (uint32_t)(gSeq % WEBGL_HOST_HIST);
        const uint32_t keep = nbos < WEBGL_HOST_HIST_BOS ? nbos : WEBGL_HOST_HIST_BOS;
        gJobHist[slot].seq = gSeq;
        gJobHist[slot].method = plain_m;
        gJobHist[slot].bo_count = keep;
        for (uint32_t i = 0; i < keep; i++)
            gJobHist[slot].bo_handles[i] = bos[i] & ~MALUM_JOB_READS;
    }
    if (room) out[0] = gSeq, *nout = 1;
    return KERN_SUCCESS;
}
static kern_return_t our_call(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin, const void *is,
                              size_t isn, uint64_t *out, uint32_t *nout, void *os, size_t *osn) {
    if (!mine(c)) return IOConnectCallMethod(c, sel, in, nin, is, isn, out, nout, os, osn);
    pthread_mutex_lock(&gLock);
    const kern_return_t r = request(sel, in, nin, is, out, nout);
    pthread_mutex_unlock(&gLock);
    return r;
}
static kern_return_t our_scalar(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out,
                                uint32_t *nout) {
    if (!mine(c)) return IOConnectCallScalarMethod(c, sel, in, nin, out, nout);
    return our_call(c, sel, in, nin, NULL, 0, out, nout, NULL, NULL);
}
static kern_return_t our_struct(mach_port_t c, uint32_t sel, const void *in, size_t nin, void *out,
                                size_t *nout) {
    if (!mine(c)) return IOConnectCallStructMethod(c, sel, in, nin, out, nout);
    if (sel != MALUM_GPU_INFO || *nout < sizeof(MalumGpuInfo)) return kIOReturnUnsupported;
    /* a V3D 7.1.7 with 12 QPUs, as mfv3d_offline.c describes it */
    *(MalumGpuInfo *)out = (MalumGpuInfo){.hub_ident1 = 7u,
                                          .hub_ident3 = 7u << 8,
                                          .core_ident0 = (7u << 24) | 0x443356u,
                                          .core_ident1 = (2u << 28) | (4u << 8) | (4u << 4) | 1u,
                                          .ver = 71,
                                          .iprev = 7,
                                          .total_qpus = 12,
                                          .va_width = 32,
                                          .pa_width = 36};
    *nout = sizeof(MalumGpuInfo);
    return KERN_SUCCESS;
}
static kern_return_t our_map(io_connect_t c, uint32_t type, task_port_t t, mach_vm_address_t *at,
                             mach_vm_size_t *size, IOOptionBits o) {
    if (!mine(c)) return IOConnectMapMemory64(c, type, t, at, size, o);
    if (type >= BUFFERS || !gBuf[type].mem) return kIOReturnNotFound;
    *at = (mach_vm_address_t)(uintptr_t)gBuf[type].mem;
    *size = gBuf[type].size;
    return KERN_SUCCESS;
}
static kern_return_t our_unmap(io_connect_t c, uint32_t type, task_port_t t, mach_vm_address_t at) {
    return mine(c) ? KERN_SUCCESS : IOConnectUnmapMemory64(c, type, t, at);
}
#define TAKE(ours, theirs) {(const void *)ours, (const void *)theirs}
__attribute__((used, section("__DATA,__interpose"))) static const void *const gReplaced[][2] = {
    TAKE(our_default_device, MTLCreateSystemDefaultDevice),
    TAKE(our_devices, MTLCopyAllDevices),
    TAKE(our_open, IOServiceOpen),
    TAKE(our_close, IOServiceClose),
    TAKE(our_call, IOConnectCallMethod),
    TAKE(our_scalar, IOConnectCallScalarMethod),
    TAKE(our_struct, IOConnectCallStructMethod),
    TAKE(our_map, IOConnectMapMemory64),
    TAKE(our_unmap, IOConnectUnmapMemory64)};
#else
// Host test: WebKit's own ANGLE (libANGLE-shared.dylib of this Mac) runs WebGL 1 and 2 work on the plug-in's
// device, without any V3D, so every message it sends to a Metal object reaches our classes. Nothing is drawn: the
// passes fail for want of a GPU, which is hidden from ANGLE so that it goes on.
//  1. every selector ANGLE sends to a kind of object it uses is answered by ours, and by a method of ours where
//     Metal's base class only has a placeholder;
//  2. the messages sent while it runs are counted; those it did not send are sent here directly;
//  3. what the answers must be: owners, slices of views, argument encoders, reflection requests.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <spawn.h>
#include <sys/wait.h>
#import <objc/message.h>
#import <objc/runtime.h>
extern char **environ;
static int fails;
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        const BOOL ok_ = (c);                                                                                \
        printf(ok_ ? "ok   " : "FAIL ");                                                                     \
        printf(__VA_ARGS__);                                                                                 \
        printf("\n");                                                                                        \
        if (!ok_) ++fails;                                                                                   \
    } while (0)
extern id<MTLDevice> gWebGLHostDevice; /* what ANGLE gets from Metal */
extern mach_port_t gWebGLHostAccelerator;
extern unsigned gWebGLHostJobs[4], gWebGLHostStray;
static id<MTLDevice> gDevice;

static char gBad[200]; /* the scene's first error */
#define BAD(...)                                                                                             \
    do {                                                                                                     \
        if (!gBad[0]) snprintf(gBad, sizeof(gBad), __VA_ARGS__);                                             \
    } while (0)

/* --- which messages arrive: each listed method is moved aside and reached through -forwardInvocation: */
static NSMutableSet<NSString *> *gSent;
static NSMutableSet<NSString *> *gWatched;
static NSString *key_of(Class c, SEL s) {
    return [NSString stringWithFormat:@"%s %s", class_getName(c), sel_getName(s)];
}
static SEL aside(SEL s) {
    return NSSelectorFromString([@"malumtest_" stringByAppendingString:NSStringFromSelector(s)]);
}
static void forward(id self, SEL cmd, NSInvocation *i) {
    const SEL s = i.selector;
    for (Class c = object_getClass(self); c; c = class_getSuperclass(c)) {
        NSString *k = key_of(c, s);
        if (![gWatched containsObject:k]) continue;
        @synchronized(gSent) {
            [gSent addObject:k];
        }
        i.selector = aside(s);
        [i invoke];
        if (s == @selector(error)) { /* say why a command buffer failed */
            __unsafe_unretained NSError *e = nil;
            [i getReturnValue:&e];
            if (e) BAD("%s", e.localizedDescription.UTF8String);
        }
        return;
    }
    [self doesNotRecognizeSelector:s];
}
static void watch(Class c, SEL s) {
    unsigned n;
    Method *m = class_copyMethodList(c, &n);
    for (unsigned i = 0; i < n; ++i)
        if (method_getName(m[i]) == s) {
            const char *types = method_getTypeEncoding(m[i]);
            if (!class_addMethod(c, aside(s), method_getImplementation(m[i]), types)) break;
            [gWatched addObject:key_of(c, s)];
            method_setImplementation(m[i], (IMP)_objc_msgForward);
        }
    free(m);
    class_replaceMethod(c, @selector(forwardInvocation:), (IMP)forward, "v@:@");
}

/* --- what ANGLE sends to each kind (its selector references in macOS 27.2.1). A selector it sends to another kind of object as well is listed where Metal has it. */
static NSDictionary<NSString *, NSString *> *expected(void) {
    return @{
        @"MalumV3DMTLDevice" :
            @"areProgrammableSamplePositionsSupported areRasterOrderGroupsSupported "
             "hasUnifiedMemory isDepth24Stencil8PixelFormatSupported isHeadless isLowPower "
             "isRemovable maxBufferLength name newBufferWithLength:options: newCommandQueue "
             "newComputePipelineStateWithFunction:error: newDepthStencilStateWithDescriptor: "
             "newEvent newLibraryWithData:error: newLibraryWithSource:options:error: "
             "newRenderPipelineStateWithDescriptor:error: newSamplerStateWithDescriptor: "
             "newSharedEvent newTextureWithDescriptor: newTextureWithDescriptor:iosurface:plane: "
             "readWriteTextureSupport registryID supports32BitFloatFiltering "
             "supportsBCTextureCompression supportsFamily: supportsPullModelInterpolation "
             "supportsRasterizationRateMapWithLayerCount: supportsTextureSampleCount:",
        @"MalumV3DTexture" :
            @"arrayLength depth device "
             "getBytes:bytesPerRow:bytesPerImage:fromRegion:mipmapLevel:slice: height iosurface "
             "mipmapLevelCount newTextureViewWithPixelFormat: "
             "newTextureViewWithPixelFormat:textureType:levels:slices: "
             "newTextureViewWithPixelFormat:textureType:levels:slices:swizzle: parentRelativeLevel "
             "parentRelativeSlice parentTexture pixelFormat "
             "replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage: sampleCount "
             "setLabel: setOwnerWithIdentity: storageMode textureType usage width",
        @"MalumV3DBuffer" :
            @"contents device didModifyRange: length setLabel: setOwnerWithIdentity: storageMode",
        @"MalumV3DCommandQueue" : @"commandBuffer device setLabel:",
        @"MalumV3DCommandBuffer" :
            @"GPUEndTime GPUStartTime addCompletedHandler: addScheduledHandler: blitCommandEncoder "
             "commit computeCommandEncoder encodeSignalEvent:value: encodeWaitForEvent:value: "
             "enqueue error popDebugGroup presentDrawable: pushDebugGroup: "
             "renderCommandEncoderWithDescriptor: setLabel: status waitUntilCompleted "
             "waitUntilScheduled",
        @"MalumV3DBlitCommandEncoder" :
            @"copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:"
            @"destinationSlice:destinationLevel:destinationOrigin:options: "
             "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size: "
             "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:"
             "destinationBytesPerRow:destinationBytesPerImage:options: "
             "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:"
             "destinationLevel:destinationOrigin: "
             "endEncoding fillBuffer:range:value: generateMipmapsForTexture: insertDebugSignpost: "
             "popDebugGroup pushDebugGroup: setLabel: synchronizeResource:",
        @"MalumV3DComputeCommandEncoder" :
            @"dispatchThreadgroups:threadsPerThreadgroup: dispatchThreads:threadsPerThreadgroup: "
             "endEncoding insertDebugSignpost: popDebugGroup pushDebugGroup: "
             "setBuffer:offset:atIndex: setBytes:length:atIndex: setComputePipelineState: "
             "setLabel: setTexture:atIndex:",
        @"MalumV3DAppRenderEncoder" :
            @"drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset: "
             "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount: "
             "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:"
             "baseVertex:baseInstance: "
             "drawPrimitives:vertexStart:vertexCount: "
             "drawPrimitives:vertexStart:vertexCount:instanceCount: "
             "drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance: endEncoding "
             "insertDebugSignpost: memoryBarrierWithResources:count:afterStages:beforeStages: "
             "memoryBarrierWithScope:afterStages:beforeStages: popDebugGroup pushDebugGroup: "
             "setBlendColorRed:green:blue:alpha: setCullMode: setDepthBias:slopeScale:clamp: "
             "setDepthClipMode: setDepthStencilState: setFragmentBuffer:offset:atIndex: "
             "setFragmentBufferOffset:atIndex: setFragmentBytes:length:atIndex: "
             "setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex: setFragmentTexture:atIndex: "
             "setFrontFacingWinding: setLabel: setRenderPipelineState: setScissorRect: "
             "setStencilFrontReferenceValue:backReferenceValue: setStencilReferenceValue: "
             "setTriangleFillMode: setVertexBuffer:offset:atIndex: setVertexBufferOffset:atIndex: "
             "setVertexBytes:length:atIndex: "
             "setVertexSamplerState:lodMinClamp:lodMaxClamp:atIndex: setVertexTexture:atIndex: "
             "setViewport: setVisibilityResultMode:offset: useResource:usage:stages:",
        @"MalumV3DComputePipelineState" : @"maxTotalThreadsPerThreadgroup threadExecutionWidth",
        @"MalumV3DEvent" : @"notifyListener:atValue:block: setLabel: signaledValue",
        @"MalumV3DArgumentEncoder" : @"encodedLength setArgumentBuffer:offset: setBuffer:offset:atIndex:",
    };
}

/* --- the messages the scenes do not lead to, sent as ANGLE sends them */
#define ID(obj, sel) ((id(*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel))
static void rest(void) {
    id<MTLDevice> d = gDevice;
    id<MTLCommandQueue> q = [d newCommandQueue];
    q.label = @"queue";
    (void)q.device, (void)d.headless, (void)d.lowPower, (void)d.removable;
    id<MTLBuffer> b = [d newBufferWithLength:65536 options:MTLResourceStorageModeShared];
    b.label = @"buffer";
    CHECK(b.device == d, "a buffer names its device");
    [b didModifyRange:NSMakeRange(0, 16)];
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:16
                                                          height:16
                                                       mipmapped:YES];
    td.textureType = MTLTextureType2DArray;
    td.arrayLength = 6;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    t.label = @"texture";
    CHECK(t.device == d && (t.usage & td.usage) == td.usage,
          "a texture names its device and allows the usage asked for");
    id<MTLTexture> v = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
    CHECK(v.parentTexture == t && !v.parentRelativeLevel && !v.parentRelativeSlice,
          "a view of another format starts at the parent's first level and slice");
    v = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                             textureType:MTLTextureType2DArray
                                  levels:NSMakeRange(1, 3)
                                  slices:NSMakeRange(2, 3)
                                 swizzle:MTLTextureSwizzleChannelsMake(
                                             MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                             MTLTextureSwizzleOne)];
    CHECK(v.parentTexture == t && v.parentRelativeLevel == 1 && v.parentRelativeSlice == 2,
          "a view tells its level and slice (%lu, %lu)", (unsigned long)v.parentRelativeLevel,
          (unsigned long)v.parentRelativeSlice);
    v = [v newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                             textureType:MTLTextureType2D
                                  levels:NSMakeRange(1, 1)
                                  slices:NSMakeRange(1, 1)];
    CHECK(v.parentTexture == t && v.parentRelativeLevel == 2 && v.parentRelativeSlice == 3,
          "a view of a view counts from the texture it names as its parent (%lu, %lu)",
          (unsigned long)v.parentRelativeLevel, (unsigned long)v.parentRelativeSlice);

    /* owners: as Apple's drivers answer */
    extern kern_return_t task_create_identity_token(task_t, mach_port_t *);
    mach_port_t identity = 0;
    task_create_identity_token(mach_task_self(), &identity);
    int (*own)(id, SEL, uint32_t) = (int (*)(id, SEL, uint32_t))objc_msgSend;
    const SEL so = sel_registerName("setOwnerWithIdentity:");
    CHECK(!own(b, so, identity) && !own(b, so, identity) && !own(t, so, identity) && !own(v, so, identity),
          "buffers, textures and views take an owner");
    CHECK(own(b, so, 0) == (int)0xe00002c2 && own(t, so, 0) == (int)0xe00002c2,
          "no identity is refused with kIOReturnBadArgument");

    id<MTLCommandBuffer> c = [q commandBuffer];
    c.label = @"commands";
    [c pushDebugGroup:@"group"];
    id<MTLBlitCommandEncoder> blit = [c blitCommandEncoder];
    blit.label = @"blit";
    [blit pushDebugGroup:@"group"];
    [blit insertDebugSignpost:@"mark"];
    [blit fillBuffer:b range:NSMakeRange(0, 256) value:7];
    [blit copyFromTexture:t
                     sourceSlice:1
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(16, 16, 1)
                        toBuffer:b
               destinationOffset:4096
          destinationBytesPerRow:256
        destinationBytesPerImage:4096
                         options:0];
    [blit synchronizeResource:b];
    [blit popDebugGroup];
    [blit endEncoding];
    id<MTLComputeCommandEncoder> cs = [c computeCommandEncoder];
    cs.label = @"compute";
    [cs pushDebugGroup:@"group"];
    [cs insertDebugSignpost:@"mark"];
    [cs popDebugGroup];
    [cs endEncoding];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = v;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> r = [c renderCommandEncoderWithDescriptor:rp];
    r.label = @"render";
    [r pushDebugGroup:@"group"];
    [r setTriangleFillMode:MTLTriangleFillModeFill];
    [r setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    [r memoryBarrierWithScope:MTLBarrierScopeBuffers
                  afterStages:MTLRenderStageVertex
                 beforeStages:MTLRenderStageVertex];
    [r memoryBarrierWithResources:&b
                            count:1
                      afterStages:MTLRenderStageVertex
                     beforeStages:MTLRenderStageVertex];
    [r popDebugGroup];
    [r endEncoding];
    [c popDebugGroup];
    id<MTLSharedEvent> e = [d newSharedEvent];
    e.label = @"event";
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_queue_t told = dispatch_queue_create("told", NULL);
    [e notifyListener:[[MTLSharedEventListener alloc] initWithDispatchQueue:told]
              atValue:5
                block:^(id<MTLSharedEvent> x, uint64_t n) {
                  dispatch_semaphore_signal(done);
                }];
    [c encodeSignalEvent:e value:5];
    [c commit];
    [c waitUntilScheduled];
    [c waitUntilCompleted];
    CHECK(c.status == MTLCommandBufferStatusCompleted && !c.error,
          "a command buffer with every marker and barrier completes (%s)",
          c.error.localizedDescription.UTF8String ?: "no error");
    CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5000000000ll)) &&
              e.signaledValue == 5,
          "a shared event tells its listener");
    /* presentDrawable: is for layers; ANGLE's surfaces in WebKit are IOSurfaces */
}
/* What Metal's own function objects ask of the device and its compiler for an argument encoder (uniform blocks) */
static void functions(void) {
    NSString *src = @"#include <metal_stdlib>\nusing namespace metal; struct B { float4 c; }; struct A { "
                    @"constant B *p [[id(1)]]; constant B *q [[id(3)]]; };"
                     " fragment float4 f(constant A &a [[buffer(24)]]) { return a.p->c + a.q->c; }";
    NSError *e = nil;
    id<MTLFunction> f = [[gDevice newLibraryWithSource:src options:nil error:&e] newFunctionWithName:@"f"];
    CHECK(f != nil, "Metal source compiles (%s)", e.localizedDescription.UTF8String ?: "no error");
    if (!f) return;
    static const char *const forms[] = {
        "newArgumentEncoderWithBufferIndex:", "newArgumentEncoderWithBufferIndex:reflection:",
        "newArgumentEncoderWithBufferIndex:reflection:binaryArchives:",
        "newArgumentEncoderWithBufferIndex:reflection:pipelineLibrary:",
        "newArgumentEncoderWithBufferIndex:pipelineLibrary:"};
    for (int i = 0; i < 5; ++i) {
        const SEL s = sel_registerName(forms[i]);
        if (![f respondsToSelector:s]) {
            printf("     this macOS has no %s\n", forms[i]);
            continue;
        }
        __autoreleasing id refl = @"untouched";
        id<MTLArgumentEncoder> enc =
            i == 0 || i == 4
                ? ((id(*)(id, SEL, NSUInteger, id))objc_msgSend)(f, s, 24, nil)
                : ((id(*)(id, SEL, NSUInteger, __autoreleasing id *, id))objc_msgSend)(f, s, 24, &refl, nil);
        CHECK(enc && object_getClass(enc) == objc_getClass("MalumV3DArgumentEncoder") &&
                  enc.encodedLength >= 4 * 8,
              "%s gives our encoder (%lu bytes)", forms[i], (unsigned long)enc.encodedLength);
    }
    /* the encoder writes the address of a buffer at 8 bytes an id */
    id<MTLBuffer> args = [gDevice newBufferWithLength:512 options:0], b = [gDevice newBufferWithLength:256
                                                                                               options:0];
    id<MTLArgumentEncoder> enc = [f newArgumentEncoderWithBufferIndex:24];
    [enc setArgumentBuffer:args offset:0];
    [enc setBuffer:b offset:16 atIndex:3];
    CHECK(((uint64_t *)args.contents)[3] == b.gpuAddress + 16,
          "an encoded buffer is its address at 8 times its id");
    /* another device's functions still go to Metal */
    gWebGLHostDevice = nil;
    for (id<MTLDevice> d in MTLCopyAllDevices()) {
        id<MTLFunction> g = [[d newLibraryWithSource:src options:nil error:NULL] newFunctionWithName:@"f"];
        id<MTLArgumentEncoder> x = [g newArgumentEncoderWithBufferIndex:24];
        CHECK(x && object_getClass(x) != objc_getClass("MalumV3DArgumentEncoder"),
              "%s keeps its own encoder (%s)", d.name.UTF8String, object_getClassName(x));
    }
    gWebGLHostDevice = gDevice;
    /* reflection: every form there is answers its handler once */
    id compiler = ID(gDevice, "compiler");
    static const char *const refl[] = {
        "options:completionHandler:",
        "options:compilerTask:completionHandler:",
        "options:sync:completionHandler:",
        "options:sync:binaryArchives:completionHandler:",
        "options:sync:compilerTask:completionHandler:",
        "options:sync:pipelineLibrary:completionHandler:",
        "options:sync:binaryArchives:compilerTask:completionHandler:",
        "options:sync:pipelineLibrary:compilerTask:completionHandler:",
        "options:sync:pipelineLibrary:binaryArchives:completionHandler:",
        "options:sync:pipelineLibrary:binaryArchives:compilerTask:completionHandler:"};
    for (unsigned i = 0; i < sizeof(refl) / sizeof(*refl); ++i) {
        const SEL s = NSSelectorFromString([@"reflectionWithFunction:" stringByAppendingString:@(refl[i])]);
        if (![compiler respondsToSelector:s]) {
            CHECK(0, "the compiler answers %s", sel_getName(s));
            continue;
        }
        NSInvocation *call =
            [NSInvocation invocationWithMethodSignature:[compiler methodSignatureForSelector:s]];
        __block int told = 0;
        void (^h)(NSUInteger, id, id) = ^(NSUInteger status, id data, id error) {
          ++told;
        };
        NSUInteger options = 3;
        BOOL sync = YES;
        call.target = compiler;
        call.selector = s;
        [call setArgument:&f atIndex:2];
        [call setArgument:&options atIndex:3];
        if (strstr(refl[i], "sync:")) [call setArgument:&sync atIndex:4];
        [call setArgument:&h atIndex:(NSInteger)call.methodSignature.numberOfArguments - 1];
        [call invoke];
        CHECK(told == 1, "%s answers", sel_getName(s));
    }
}

/* --- ANGLE */
static void *gl_;
#define GL(ret, name, ...) ((ret(*)(__VA_ARGS__))gl_need("GL_" #name))
#define EGL(ret, name, ...) ((ret(*)(__VA_ARGS__))gl_need("EGL_" #name))
static void *gl_need(const char *n) {
    void *f = dlsym(gl_, n);
    if (!f) {
        printf("FAIL ANGLE has no %s\n", n);
        exit(1);
    }
    return f;
}
typedef unsigned U;
#define STEP()                                                                                               \
    do {                                                                                                     \
        const U e_ = GL(U, GetError, void)();                                                                \
        if (e_) BAD("GL error 0x%x before line %d", e_, __LINE__);                                           \
    } while (0)
static U program(const char *v, const char *f) {
    const char *src[2] = {v, f};
    const U p = GL(U, CreateProgram, void)();
    for (int i = 0; i < 2; ++i) {
        const U s = GL(U, CreateShader, U)(i ? 0x8B30 : 0x8B31);
        int ok = 0;
        GL(void, ShaderSource, U, int, const char **, const int *)(s, 1, &src[i], NULL);
        GL(void, CompileShader, U)(s);
        GL(void, GetShaderiv, U, U, int *)(s, 0x8B81, &ok);
        if (!ok) {
            char log[400] = "";
            GL(void, GetShaderInfoLog, U, int, int *, char *)(s, 400, NULL, log);
            BAD("shader: %s", log);
        }
        GL(void, AttachShader, U, U)(p, s);
    }
    int ok = 0;
    GL(void, LinkProgram, U)(p);
    GL(void, GetProgramiv, U, U, int *)(p, 0x8B82, &ok);
    if (!ok) BAD("program does not link");
    GL(void, UseProgram, U)(p);
    return p;
}
static void clear(void) {
    GL(void, ClearColor, float, float, float, float)(1, .5, 0, 1);
    GL(void, ClearDepthf, float)(1);
    GL(void, Clear, U)(0x4000 | 0x100 | 0x400);
}
static void read_back(void) {
    uint8_t px[4];
    GL(void, ReadPixels, int, int, int, int, U, U, void *)(1, 1, 1, 1, 0x1908, 0x1401, px);
}
static void on(U cap, BOOL yes) {
    if (yes)
        GL(void, Enable, U)(cap);
    else
        GL(void, Disable, U)(cap);
}
static U texture(U target, int side) {
    U t;
    uint8_t *data = calloc(4, (size_t)(side * side));
    GL(void, GenTextures, int, U *)(1, &t);
    GL(void, BindTexture, U, U)(target, t);
    GL(void, TexImage2D, U, int, int, int, int, int, U, U, const void *)
    (target, 0, 0x1908, side, side, 0, 0x1908, 0x1401, data);
    GL(void, TexParameteri, U, U, int)(target, 0x2801, 0x2703);
    GL(void, GenerateMipmap, U)(target);
    GL(void, TexSubImage2D, U, int, int, int, int, int, U, U, const void *)
    (target, 0, 1, 1, 2, 2, 0x1908, 0x1401, data);
    free(data);
    return t;
}
static void state(void) { /* everything a pass can be told */
    on(0x0B71, YES), on(0x0B90, YES), on(0x0BE2, YES), on(0x0B44, YES), on(0x8037, YES), on(0x0C11, YES);
    GL(void, BlendColor, float, float, float, float)(.1, .2, .3, .4);
    GL(void, BlendFunc, U, U)(0x8001, 0x0303);
    GL(void, PolygonOffset, float, float)(1, 1);
    GL(void, Scissor, int, int, int, int)(2, 2, 40, 40);
    GL(void, StencilFuncSeparate, U, U, int, U)(0x0404, 0x0207, 1, 255);
    GL(void, StencilFuncSeparate, U, U, int, U)(0x0405, 0x0203, 1, 255); /* WebGL wants one reference value */
}
static void plain_state(void) {
    on(0x0B71, NO), on(0x0B90, NO), on(0x0BE2, NO), on(0x0B44, NO), on(0x8037, NO), on(0x0C11, NO);
}
static void said(U source, U type, U id, U severity, int length, const char *text, const void *user) {
    const char *why = strstr(text, "Internal error. ");
    if (type == 0x824C) BAD("%s", why ? why + 16 : text);
}
/* what pages switch on with getExtension() */
static void extensions(void) {
    const char *all = GL(const char *, GetString, U)(0x93A8);
    for (NSString *e in [@(all ?: "") componentsSeparatedByString:@" "])
        if (e.length) GL(void, RequestExtensionANGLE, const char *)(e.UTF8String);
    on(0x92E0, YES);
    GL(void, DebugMessageCallbackKHR, void *, const void *)((void *)said, NULL);
    STEP();
}
static void webgl1(void) {
    const U p = program(
        "attribute vec4 p; uniform vec4 m; varying vec2 uv; void main() { uv = p.xy; gl_Position = p * m; }",
        "precision mediump float; varying vec2 uv; uniform sampler2D s; uniform samplerCube c; uniform vec4 "
        "k; void main() { gl_FragColor = texture2D(s, uv) * k + textureCube(c, vec3(uv, 1.)); }");
    const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    const uint8_t index8[] = {0, 1, 2, 2, 1, 3};
    const uint16_t index16[] = {0, 1, 2, 2, 1, 3};
    U b[3], cube;
    GL(void, GenBuffers, int, U *)(3, b);
    GL(void, BindBuffer, U, U)(0x8892, b[0]);
    STEP();
    GL(void, BufferData, U, long, const void *, U)(0x8892, sizeof quad, quad, 0x88E4);
    STEP();
    GL(void, BufferSubData, U, long, long, const void *)(0x8892, 0, 8, quad);
    STEP();
    GL(void, EnableVertexAttribArray, U)(0);
    GL(void, VertexAttribPointer, U, int, U, uint8_t, int, const void *)(0, 2, 0x1406, 0, 8, NULL);
    GL(void, Uniform4f, int, float, float, float, float)
    (GL(int, GetUniformLocation, U, const char *)(p, "m"), 1, 1, 1, 1);
    STEP();
    GL(void, Uniform4f, int, float, float, float, float)
    (GL(int, GetUniformLocation, U, const char *)(p, "k"), 1, 1, 1, 1);
    STEP();
    GL(void, Uniform1i, int, int)(GL(int, GetUniformLocation, U, const char *)(p, "c"), 1);
    STEP();
    texture(0x0DE1, 16);
    GL(void, ActiveTexture, U)(0x84C1);
    GL(void, GenTextures, int, U *)(1, &cube);
    GL(void, BindTexture, U, U)(0x8513, cube);
    STEP();
    for (U f = 0; f < 6; ++f)
        GL(void, TexImage2D, U, int, int, int, int, int, U, U, const void *)
        (0x8515 + f, 0, 0x1908, 4, 4, 0, 0x1908, 0x1401, (uint8_t[64]){0});
    GL(void, GenerateMipmap, U)(0x8513);
    STEP();
    GL(void, ActiveTexture, U)(0x84C0);
    clear();
    state();
    for (U mode = 0; mode < 7; ++mode)
        GL(void, DrawArrays, U, int, int)(mode, 0, 4);
    GL(void, BindBuffer, U, U)(0x8893, b[1]);
    STEP();
    GL(void, BufferData, U, long, const void *, U)(0x8893, sizeof index8, index8, 0x88E4);
    STEP();
    GL(void, DrawElements, U, int, U, const void *)(4, 6, 0x1401, NULL);
    STEP();
    GL(void, BindBuffer, U, U)(0x8893, b[2]);
    STEP();
    GL(void, BufferData, U, long, const void *, U)(0x8893, sizeof index16, index16, 0x88E4);
    STEP();
    GL(void, DrawElements, U, int, U, const void *)(4, 6, 0x1403, NULL);
    STEP();
    GL(void, BufferSubData, U, long, long, const void *)(0x8892, 0, sizeof quad, quad); /* in use: a copy */
    GL(void, DrawElements, U, int, U, const void *)(4, 6, 0x1403, NULL);
    STEP();
    GL(void, CopyTexImage2D, U, int, U, int, int, int, int, int)(0x0DE1, 0, 0x1908, 0, 0, 8, 8, 0);
    STEP();
    GL(void, CopyTexSubImage2D, U, int, int, int, int, int, int, int)(0x0DE1, 0, 1, 1, 0, 0, 4, 4);
    STEP();
    plain_state();
    clear();
    read_back();
    GL(void, Finish, void)();
}
static void webgl2(void) {
    const char *full = "#version 300 es\nuniform float z; out vec2 uv; flat out int inst; void main() { vec2 "
                       "q = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); uv = q; inst = gl_InstanceID; "
                       "gl_Position = vec4(q * 2. - 1., z, 1); }";
    /* uniform blocks, two targets, arrays and 3D textures, texture and sampler in the vertex function */
    program("#version 300 es\nlayout(std140) uniform W { vec4 w[2]; }; uniform sampler2D vt; out vec2 uv; "
            "void main() { vec2 q = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); uv = q; gl_Position = "
            "vec4(q * 2. - 1., 0, 1) + w[gl_InstanceID & 1] + textureLod(vt, q, 0.); }",
            "#version 300 es\nprecision highp float; precision highp sampler2DArray; precision highp "
            "sampler3D; layout(std140) uniform K { vec4 k[2]; }; uniform sampler2DArray a; uniform sampler3D "
            "t; in vec2 uv; layout(location = 0) out vec4 o; layout(location = 1) out vec4 p; void main() { "
            "o = k[0] + texture(a, vec3(uv, 1)); p = k[1] + texture(t, vec3(uv, .5)); }");
    U b[4], tex[4], fbo[3], rb[2], sampler;
    GL(void, GenBuffers, int, U *)(4, b);
    for (U i = 0; i < 2; ++i) {
        GL(void, BindBufferBase, U, U, U)(0x8A11, i, b[i]);
        GL(void, BufferData, U, long, const void *, U)(0x8A11, 256, (uint8_t[256]){0}, 0x88E8);
    }
    int cur = 0;
    GL(void, GetIntegerv, U, int *)(0x8B8D, &cur);
    GL(void, UniformBlockBinding, U, U, U)((U)cur, 1, 1);
    STEP();
    GL(void, GenTextures, int, U *)(4, tex);
    GL(void, GenFramebuffers, int, U *)(3, fbo);
    GL(void, GenSamplers, int, U *)(1, &sampler);
    GL(void, SamplerParameterf, U, U, float)(sampler, 0x813A, 1);
    STEP();
    GL(void, SamplerParameterf, U, U, float)(sampler, 0x813B, 2);
    STEP();
    for (U i = 0; i < 3; ++i)
        GL(void, BindSampler, U, U)(i, sampler);
    GL(void, ActiveTexture, U)(0x84C1);
    GL(void, BindTexture, U, U)(0x8C1A, tex[0]);
    STEP();
    GL(void, TexStorage3D, U, int, U, int, int, int)(0x8C1A, 4, 0x8058, 16, 16, 4);
    STEP();
    GL(void, TexSubImage3D, U, int, int, int, int, int, int, int, U, U, const void *)
    (0x8C1A, 0, 0, 0, 1, 16, 16, 2, 0x1908, 0x1401, calloc(1, 4096));
    STEP();
    GL(void, GenerateMipmap, U)(0x8C1A);
    STEP();
    GL(void, ActiveTexture, U)(0x84C2);
    GL(void, BindTexture, U, U)(0x806F, tex[1]);
    STEP();
    GL(void, TexStorage3D, U, int, U, int, int, int)(0x806F, 3, 0x8058, 8, 8, 8);
    STEP();
    GL(void, GenerateMipmap, U)(0x806F);
    STEP();
    const char *names[3] = {"vt", "a", "t"};
    for (int i = 0; i < 3; ++i)
        GL(void, Uniform1i, int, int)(GL(int, GetUniformLocation, U, const char *)((U)cur, names[i]), i);
    GL(void, ActiveTexture, U)(0x84C0);
    texture(0x0DE1, 16);
    /* two targets; a layer and a level of an array */
    GL(void, BindFramebuffer, U, U)(0x8D40, fbo[0]);
    STEP();
    for (U i = 2; i < 4; ++i) {
        GL(void, BindTexture, U, U)(0x0DE1, tex[i]);
        GL(void, TexStorage2D, U, int, U, int, int)(0x0DE1, 1, i == 2 ? 0x8058 : 0x881A, 16, 16);
        GL(void, FramebufferTexture2D, U, U, U, U, int)(0x8D40, 0x8CE0 + i - 2, 0x0DE1, tex[i], 0);
    }
    GL(void, DrawBuffers, int, const U *)(2, (U[]){0x8CE0, 0x8CE1});
    STEP();
    GL(void, Viewport, int, int, int, int)(0, 0, 16, 16);
    texture(0x0DE1, 16);
    for (int i = 0; i < 3; ++i) {
        GL(void, BindBufferRange, U, U, U, long, long)(0x8A11, 0, b[0], 0, 64);
        GL(void, BufferSubData, U, long, long, const void *)(0x8A11, 0, 64, (uint8_t[64]){(uint8_t)i});
        GL(void, DrawArraysInstanced, U, int, int, int)(4, 0, 3, 2);
    }
    read_back();
    const U simple = program(
        full, "#version 300 es\nprecision highp float; in vec2 uv; flat in int inst; uniform vec4 k; out "
              "vec4 o; void main() { if (uv.x > 1.5) discard; o = k + vec4(uv, float(inst), 1); }");
    GL(void, BindFramebuffer, U, U)(0x8D40, fbo[1]);
    STEP();
    GL(void, FramebufferTextureLayer, U, U, U, int, int)(0x8D40, 0x8CE0, tex[0], 1, 2);
    STEP();
    clear();
    GL(void, DrawArrays, U, int, int)(4, 0, 3);
    STEP();
    read_back();
    /* 4x with depth and stencil, resolved, and blits of colour and depth */
    GL(void, GenRenderbuffers, int, U *)(2, rb);
    GL(void, BindFramebuffer, U, U)(0x8D40, fbo[2]);
    STEP();
    for (U i = 0; i < 2; ++i) {
        GL(void, BindRenderbuffer, U, U)(0x8D41, rb[i]);
        GL(void, RenderbufferStorageMultisample, U, int, U, int, int)(0x8D41, 4, i ? 0x88F0 : 0x8058, 16, 16);
        GL(void, FramebufferRenderbuffer, U, U, U, U)(0x8D40, i ? 0x821A : 0x8CE0, 0x8D41, rb[i]);
    }
    clear();
    state();
    on(0x809E, YES); /* sample alpha to coverage */
    GL(void, DrawArraysInstanced, U, int, int, int)(5, 0, 3, 3);
    STEP();
    on(0x809E, NO);
    plain_state();
    GL(void, BindFramebuffer, U, U)(0x8CA9, fbo[0]);
    STEP();
    GL(void, DrawBuffers, int, const U *)(2, (U[]){0x8CE0, 0});
    STEP();
    GL(void, BlitFramebuffer, int, int, int, int, int, int, int, int, U, U)
    (0, 0, 16, 16, 0, 0, 16, 16, 0x4000, 0x2600);
    STEP();
    GL(void, BindFramebuffer, U, U)(0x8D40, 0);
    STEP();
    GL(void, Viewport, int, int, int, int)(0, 0, 64, 64);
    /* indices: instanced, primitive restart, a range; 32 bits */
    on(0x8D69, YES); /* primitive restart, always on in WebGL 2 */
    const U index32[] = {0, 1, 2, 0xffffffff, 0, 1, 2};
    GL(void, BindBuffer, U, U)(0x8893, b[2]);
    STEP();
    GL(void, BufferData, U, long, const void *, U)(0x8893, sizeof index32, index32, 0x88E4);
    STEP();
    GL(void, DrawElementsInstanced, U, int, U, const void *, int)(5, 7, 0x1405, NULL, 2);
    STEP();
    GL(void, DrawElements, U, int, U, const void *)(2, 3, 0x1405, NULL);
    STEP();
    /* copies between buffers, pixels into and out of buffers, fences */
    GL(void, BindBuffer, U, U)(0x8F36, b[0]);
    STEP();
    GL(void, BindBuffer, U, U)(0x8F37, b[3]);
    STEP();
    GL(void, BufferData, U, long, const void *, U)(0x8F37, 4096, NULL, 0x88E9);
    STEP();
    GL(void, CopyBufferSubData, U, U, long, long, long)(0x8F36, 0x8F37, 0, 0, 16);
    STEP();
    GL(void, BindBuffer, U, U)(0x88EB, b[3]);
    STEP();
    GL(void, ReadPixels, int, int, int, int, U, U, void *)(0, 0, 16, 16, 0x1908, 0x1401, NULL);
    STEP();
    GL(void, BindBuffer, U, U)(0x88EB, 0);
    STEP();
    GL(void, BindBuffer, U, U)(0x88EC, b[3]);
    STEP();
    GL(void, TexSubImage2D, U, int, int, int, int, int, U, U, const void *)
    (0x0DE1, 0, 0, 0, 16, 16, 0x1908, 0x1401, NULL);
    STEP();
    GL(void, BindBuffer, U, U)(0x88EC, 0);
    STEP();
    void *sync = GL(void *, FenceSync, U, U)(0x9117, 0);
    GL(void, WaitSync, void *, U, uint64_t)(sync, 0, ~0ull);
    STEP();
    GL(void, Flush, void)();
    GL(void, UseProgram, U)(simple);
    STEP();
    clear();
    read_back();
    GL(void, Finish, void)();
}
static void transform_feedback(void) {
    /* transform feedback */
    const char *vary = "v";
    const char *src[2] = {
        "#version 300 es\nout vec4 v; void main() { v = vec4(gl_VertexID); gl_Position = v; }",
        "#version 300 es\nprecision highp float; out vec4 o; void main() { o = vec4(1); }"};
    const U tf = GL(U, CreateProgram, void)();
    for (int i = 0; i < 2; ++i) {
        const U s = GL(U, CreateShader, U)(i ? 0x8B30 : 0x8B31);
        GL(void, ShaderSource, U, int, const char **, const int *)(s, 1, &src[i], NULL);
        GL(void, CompileShader, U)(s);
        GL(void, AttachShader, U, U)(tf, s);
    }
    GL(void, TransformFeedbackVaryings, U, int, const char **, U)(tf, 1, &vary, 0x8C8D);
    GL(void, LinkProgram, U)(tf);
    STEP();
    GL(void, UseProgram, U)(tf);
    STEP();
    U b;
    GL(void, GenBuffers, int, U *)(1, &b);
    GL(void, BindBufferBase, U, U, U)(0x8C8E, 0, b);
    GL(void, BufferData, U, long, const void *, U)(0x8C8E, 4096, NULL, 0x88E9);
    STEP();
    GL(void, BeginTransformFeedback, U)(0);
    GL(void, DrawArrays, U, int, int)(0, 0, 4);
    STEP();
    GL(void, EndTransformFeedback, void)();
    STEP();
    GL(void, Finish, void)();
}
static const char *const kFull = "#version 300 es\nvoid main() { gl_Position = vec4(vec2((gl_VertexID << 1) "
                                 "& 2, gl_VertexID & 2) * 2. - 1., 0, 1); }";
static void occlusion_query(void) {
    U q;
    program(kFull, "#version 300 es\nprecision highp float; out vec4 o; void main() { o = vec4(.5); }");
    GL(void, GenQueries, int, U *)(1, &q);
    GL(void, BeginQuery, U, U)(0x8C2F, q);
    GL(void, DrawArrays, U, int, int)(4, 0, 3);
    GL(void, EndQuery, U)(0x8C2F);
    GL(void, Finish, void)();
}
static void polygon_lines(void) {
    program(kFull, "#version 300 es\nprecision highp float; out vec4 o; void main() { o = vec4(.5); }");
    GL(void, PolygonModeANGLE, U, U)(0x0408, 0x1B01);
    GL(void, DrawArrays, U, int, int)(4, 0, 3);
    GL(void, Finish, void)();
}
/* formats that are only read: uploaded and sampled with a filter */
static void sampled_formats(void) {
    static const U f[][3] = {{0x8C3D, 0x1907, 0x8C3E}, /* RGB9_E5 */
                             {0x8F94, 0x1903, 0x1400}, /* R8_SNORM */
                             {0x8F95, 0x8227, 0x1400},
                             {0x8F96, 0x1907, 0x1400},
                             {0x8F97, 0x1908, 0x1400}};
    program(kFull,
            "#version 300 es\nprecision highp float; uniform sampler2D s; out vec4 o; void main() { o = "
            "texture(s, gl_FragCoord.xy / 64.); }");
    for (size_t i = 0; i < sizeof(f) / sizeof(*f); ++i) {
        U t;
        GL(void, GenTextures, int, U *)(1, &t);
        GL(void, BindTexture, U, U)(0x0DE1, t);
        GL(void, TexParameteri, U, U, int)(0x0DE1, 0x2801, 0x2601);
        GL(void, TexStorage2D, U, int, U, int, int)(0x0DE1, 1, f[i][0], 16, 16);
        GL(void, TexSubImage2D, U, int, int, int, int, int, U, U, const void *)
        (0x0DE1, 0, 0, 0, 16, 16, f[i][1], f[i][2], (uint8_t[1024]){0});
        STEP();
        GL(void, DrawArrays, U, int, int)(4, 0, 3);
        STEP();
    }
    GL(void, Finish, void)();
}
/* EXT_float_blend, with a blend colour, and a target without alpha */
static void float_blending(void) {
    U tex, fbo;
    program(kFull, "#version 300 es\nprecision highp float; out vec4 o; void main() { o = vec4(.5); }");
    on(0x0BE2, YES);
    GL(void, BlendColor, float, float, float, float)(.1, .2, .3, .4);
    for (int i = 0; i < 2; ++i) {
        GL(void, GenTextures, int, U *)(1, &tex);
        GL(void, BindTexture, U, U)(0x0DE1, tex);
        GL(void, TexStorage2D, U, int, U, int, int)(0x0DE1, 1, i ? 0x822E : 0x8814, 32, 32);
        GL(void, GenFramebuffers, int, U *)(1, &fbo);
        GL(void, BindFramebuffer, U, U)(0x8D40, fbo);
        GL(void, FramebufferTexture2D, U, U, U, U, int)(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
        GL(void, BlendFunc, U, U)(1, 1);
        GL(void, DrawArrays, U, int, int)(4, 0, 3);
        STEP();
        GL(void, BlendFunc, U, U)(0x8001, 0x0304);
        GL(void, DrawArrays, U, int, int)(4, 0, 3);
        STEP();
        GL(void, BlendEquation, U)(0x8008);
        GL(void, DrawArrays, U, int, int)(4, 0, 3);
        STEP();
    }
    GL(void, Finish, void)();
}
static void marks_and_winding(void) {
    program(kFull, "#version 300 es\nprecision highp float; out vec4 o; void main() { o = vec4(.5); }");
    on(0x0B44, YES);
    GL(void, FrontFace, U)(0x0900);
    GL(void, PushGroupMarkerEXT, int, const char *)(0, "group");
    GL(void, InsertEventMarkerEXT, int, const char *)(0, "mark");
    GL(void, DrawArrays, U, int, int)(4, 0, 3);
    GL(void, PopGroupMarkerEXT, void)();
    on(0x864F, YES); /* EXT_depth_clamp */
    GL(void, DrawArrays, U, int, int)(4, 0, 3);
    GL(void, Finish, void)();
}
/* ANGLE gives every attribute a Metal buffer index of its own, also when they share one buffer: particle systems
 * have 7 attributes (the WebGL Aquarium's bubbles), and WebGL promises 16 */
static void many_attributes(void) {
    static const int counts[] = {5, 6, 7, 16};
    float data[4 * 16 * 2] = {0}; /* two floats each: WebGL allows a stride of 255 */
    U b;
    GL(void, GenBuffers, int, U *)(1, &b);
    GL(void, BindBuffer, U, U)(0x8892, b);
    GL(void, BufferData, U, long, const void *, U)(0x8892, sizeof data, data, 0x88E4);
    for (size_t c = 0; c < sizeof(counts) / sizeof(*counts); ++c) {
        const int n = counts[c];
        NSMutableString *in = [NSMutableString string], *sum = [NSMutableString stringWithString:@"a0"];
        for (int i = 0; i < n; ++i) {
            [in appendFormat:@"layout(location = %d) in vec2 a%d; ", i, i];
            if (i) [sum appendFormat:@" + a%d", i];
        }
        program([NSString stringWithFormat:@"#version 300 es\n%@void main() { gl_Position = vec4(%@, 0., 1.); }", in, sum].UTF8String,
                "#version 300 es\nprecision mediump float; out vec4 o; void main() { o = vec4(1.); }");
        for (int i = 0; i < n; ++i) {
            GL(void, EnableVertexAttribArray, U)((U)i);
            GL(void, VertexAttribPointer, U, int, U, uint8_t, int, const void *)
            ((U)i, 2, 0x1406, 0, n * 8, (const void *)(intptr_t)(i * 8));
        }
        clear();
        GL(void, DrawArrays, U, int, int)(5, 0, 4);
        read_back();
        STEP();
    }
}
static void timer_query(void) {
    U q;
    uint64_t ns = 0;
    GL(void, GenQueriesEXT, int, U *)(1, &q);
    GL(void, BeginQueryEXT, U, U)(0x88BF, q);
    clear();
    GL(void, EndQueryEXT, U)(0x88BF);
    GL(void, Finish, void)();
    GL(void, GetQueryObjectui64vEXT, U, U, uint64_t *)(q, 0x8866, &ns);
}
static const struct format {
    U format;
    const char *name;
    int kind; /* 0 float, 1 int, 2 unsigned */
    bool gap;
} kFormats[] = {{0x8058, "RGBA8"},
                {0x8051, "RGB8"},
                {0x8056, "RGBA4"},
                {0x8057, "RGB5_A1"},
                {0x8D62, "RGB565"},
                {0x8C43, "SRGB8_ALPHA8"},
                {0x8059, "RGB10_A2"},
                {0x8229, "R8"},
                {0x822B, "RG8"},
                {0x881A, "RGBA16F"},
                {0x822D, "R16F"},
                {0x822F, "RG16F"},
                {0x822E, "R32F"},
                {0x8230, "RG32F"},
                {0x8814, "RGBA32F"},
                {0x8C3A, "R11F_G11F_B10F"},
                {0x8231, "R8I", 1},
                {0x8232, "R8UI", 2},
                {0x8233, "R16I", 1},
                {0x8234, "R16UI", 2},
                {0x8235, "R32I", 1},
                {0x8236, "R32UI", 2},
                {0x8237, "RG8I", 1},
                {0x8238, "RG8UI", 2},
                {0x8239, "RG16I", 1},
                {0x823A, "RG16UI", 2},
                {0x823B, "RG32I", 1},
                {0x823C, "RG32UI", 2},
                {0x8D8E, "RGBA8I", 1},
                {0x8D7C, "RGBA8UI", 2},
                {0x8D88, "RGBA16I", 1},
                {0x8D76, "RGBA16UI", 2},
                {0x8D82, "RGBA32I", 1},
                {0x8D70, "RGBA32UI", 2},
                {0x906F, "RGB10_A2UI", 2},
                {0x822A, "R16"}, /* EXT_texture_norm16 */
                {0x822C, "RG16"},
                {0x805B, "RGBA16"},
                {0x81A5, "DEPTH16"},
                {0x81A6, "DEPTH24"},
                {0x8CAC, "DEPTH32F"},
                {0x88F0, "DEPTH24_STENCIL8"},
                {0x8CAD, "DEPTH32F_STENCIL8"}};
static const struct format *gFormat;
static bool gStencilToo;
/* clear it, draw to it, load it again, read it as a texture, and draw to it with four samples */
static void draw_to_format(void) {
    static const char *const out[3] = {"out vec4 o; void main() { o = vec4(.5); }",
                                       "out ivec4 o; void main() { o = ivec4(3); }",
                                       "out uvec4 o; void main() { o = uvec4(3); }"};
    static const char *const in[3] = {
        "uniform sampler2D s; out vec4 o; void main() { o = texelFetch(s, ivec2(1), 0); }",
        "uniform isampler2D s; out vec4 o; void main() { o = vec4(texelFetch(s, ivec2(1), 0)); }",
        "uniform usampler2D s; out vec4 o; void main() { o = vec4(texelFetch(s, ivec2(1), 0)); }"};
    char fs[2][300];
    const bool depth = !strncmp(gFormat->name, "DEPTH", 5),
               stencil = strstr(gFormat->name, "STENCIL") != NULL;
    const U at = stencil ? 0x821A : depth ? 0x8D00 : 0x8CE0;
    const char *const head = "#version 300 es\nprecision highp float; precision highp int; precision highp "
                             "isampler2D; precision highp usampler2D; ";
    snprintf(fs[0], sizeof(fs[0]), "%s%s", head, out[gFormat->kind]);
    snprintf(fs[1], sizeof(fs[1]), "%s%s", head, in[gFormat->kind]);
    const U draw = program(kFull, fs[0]);
    U fbo[2], tex, rb;
    GL(void, GenFramebuffers, int, U *)(2, fbo);
    GL(void, GenTextures, int, U *)(1, &tex);
    GL(void, BindTexture, U, U)(0x0DE1, tex);
    GL(void, TexParameteri, U, U, int)(0x0DE1, 0x2801, 0x2600);
    GL(void, TexParameteri, U, U, int)(0x0DE1, 0x2800, 0x2600);
    GL(void, TexStorage2D, U, int, U, int, int)(0x0DE1, 1, gFormat->format, 32, 32);
    STEP();
    GL(void, BindFramebuffer, U, U)(0x8D40, fbo[0]);
    GL(void, FramebufferTexture2D, U, U, U, U, int)(0x8D40, at, 0x0DE1, tex, 0);
    if (GL(U, CheckFramebufferStatus, U)(0x8D40) != 0x8CD5) BAD("framebuffer incomplete");
    if (depth) on(0x0B71, YES);
    GL(void, DrawArrays, U, int, int)(4, 0, 3);
    GL(void, Flush, void)();
    GL(void, DrawArrays, U, int, int)(4, 0, 3);
    STEP();
    GL(void, BindFramebuffer, U, U)(0x8D40, 0);
    program(kFull, fs[1]);
    GL(void, DrawArrays, U, int, int)(4, 0, 3);
    STEP();
    int samples = 0;
    GL(void, GetInternalformativ, U, U, U, int, int *)(0x8D41, gFormat->format, 0x80A9, 1, &samples);
    if (gFormat->kind) samples = 0; /* WebGL has no multisampled integer formats */
    if (samples >= 4) {
        GL(void, UseProgram, U)(draw);
        GL(void, GenRenderbuffers, int, U *)(1, &rb);
        GL(void, BindRenderbuffer, U, U)(0x8D41, rb);
        GL(void, RenderbufferStorageMultisample, U, int, U, int, int)(0x8D41, 4, gFormat->format, 32, 32);
        GL(void, BindFramebuffer, U, U)(0x8D40, fbo[1]);
        GL(void, FramebufferRenderbuffer, U, U, U, U)(0x8D40, at, 0x8D41, rb);
        GL(void, DrawArrays, U, int, int)(4, 0, 3);
        GL(void, BindFramebuffer, U, U)(0x8CA9, fbo[0]);
        GL(void, BlitFramebuffer, int, int, int, int, int, int, int, int, U, U)
        (0, 0, 32, 32, 0, 0, 32, 32, depth ? gStencilToo ? 0x500 : 0x100 : 0x4000, 0x2600);
    }
    GL(void, Finish, void)();
}

static void *gDisplay;
/* one scene in a context of its own; gap: a known fault, printed but not counted */
static void scene(const char *name, int version, void (*draw)(void), bool gap) {
    static mach_port_t identity;
    extern kern_return_t task_create_identity_token(task_t, mach_port_t *);
    if (!identity) task_create_identity_token(mach_task_self(), &identity);
    void *config = NULL, *ctx = NULL, *client = NULL;
    int n = 0;
    gBad[0] = 0;
    if (!EGL(U, Initialize, void *, int *, int *)(gDisplay, NULL, NULL))
        BAD("eglInitialize: 0x%x", EGL(int, GetError, void)());
    EGL(U, ChooseConfig, void *, const int *, void **, int, int *)
    (gDisplay,
     (int[]){0x3040, version == 1 ? 4 : 0x40, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3025, 24, 0x3026,
             8, 0x3038},
     &config, 1, &n);
    /* WebGL compatibility, robust initialization, the page's process as the owner of the memory: as WebKit asks */
    if (n)
        ctx = EGL(void *, CreateContext, void *, void *, void *, const int *)(
            gDisplay, config, NULL,
            (int[]){0x3098, version + 1, 0x33AC, 1, 0x3453, 1, 0x34D2, (int)identity, 0x3038});
    void *surf = ctx ? EGL(void *, CreatePbufferSurface, void *, void *,
                           const int *)(gDisplay, config, (int[]){0x3057, 64, 0x3056, 64, 0x3038})
                     : NULL;
    if (!ctx || !EGL(U, MakeCurrent, void *, void *, void *, void *)(gDisplay, surf, surf, ctx))
        BAD("no context: 0x%x", EGL(int, GetError, void)());
    else {
        extensions();
        /* the page's drawing buffer: an IOSurface bound as a texture */
        IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef) @{
            (id)kIOSurfaceWidth : @64,
            (id)kIOSurfaceHeight : @64,
            (id)kIOSurfaceBytesPerElement : @4,
            (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA')
        });
        client = EGL(void *, CreatePbufferFromClientBuffer, void *, U, void *, void *,
                     const int *)(gDisplay, 0x3454, io, config,
                                  (int[]){0x3057, 64, 0x3056, 64, 0x345A, 0, 0x3081, 0x305F, 0x345D, 0x80E1,
                                          0x3080, 0x305E, 0x345C, 0x1401, 0x3038});
        if (!client) BAD("no IOSurface drawing buffer: 0x%x", EGL(int, GetError, void)());
        U t, f;
        GL(void, GenTextures, int, U *)(1, &t);
        GL(void, BindTexture, U, U)(0x0DE1, t);
        if (client) EGL(U, BindTexImage, void *, void *, int)(gDisplay, client, 0x3084);
        GL(void, GenFramebuffers, int, U *)(1, &f);
        GL(void, BindFramebuffer, U, U)(0x8D40, f);
        GL(void, FramebufferTexture2D, U, U, U, U, int)(0x8D40, 0x8CE0, 0x0DE1, t, 0);
        clear();
        GL(void, Flush, void)();
        GL(void, BindFramebuffer, U, U)(0x8D40, 0);
        STEP();
        draw();
        STEP();
        CFRelease(io);
    }
    if (gap)
        printf("%s WebGL %d %s: %s\n", gBad[0] ? "gap " : "ok  ", version, name,
               gBad[0] ? gBad : "works now, take it off the list of gaps");
    else
        CHECK(!gBad[0], "WebGL %d %s%s%s", version, name, gBad[0] ? ": " : "", gBad);
    EGL(U, MakeCurrent, void *, void *, void *, void *)(gDisplay, NULL, NULL, NULL);
    EGL(U, Terminate, void *)(gDisplay);
}
static char **gArgv;
static int gChild = -1;
enum { FORMATS = sizeof(kFormats) / sizeof(*kFormats), CHILDREN = FORMATS + 7 };
static BOOL run_angle(void) {
    gl_ = dlopen("/System/Library/Frameworks/WebKit.framework/Versions/A/Frameworks/WebCore.framework/"
                 "Versions/A/Frameworks/libANGLE-shared.dylib",
                 RTLD_NOW);
    if (gChild < 0) CHECK(gl_ != NULL, "WebKit's ANGLE loads");
    if (!gl_) return NO;
    gDisplay = EGL(void *, GetPlatformDisplayEXT, U, void *, const int *)(0x3202, NULL,
                                                                          (int[]){0x3203, 0x3489, 0x3038});
    if (gChild < 0) {
        scene("everyday drawing", 1, webgl1, false);
        scene("everyday drawing", 2, webgl2, false);
        scene("winding, depth clamp, markers", 2, marks_and_winding, false);
        scene("timer query", 2, timer_query, false);
        /* a failed command buffer ends ANGLE's display for good, so what may fail runs in processes of its own */
        for (int i = 0; i < CHILDREN; ++i) {
            char n[12];
            pid_t pid;
            int status = -1;
            snprintf(n, sizeof(n), "%d", i);
            if (posix_spawn(
                    &pid, gArgv[0], NULL, NULL,
                    (char *[]){gArgv[0], gArgv[1], (char *)(gWebGLHostDevice ? "ours" : "control"), n, NULL},
                    environ) ||
                waitpid(pid, &status, 0) != pid || status)
                ++fails;
        }
    } else if (gChild < FORMATS) {
        gFormat = &kFormats[gChild];
        scene(gFormat->name, 2, draw_to_format, gFormat->gap);
    } else if (gChild == FORMATS)
        scene("occlusion query", 2, occlusion_query, false);
    else if (gChild == FORMATS + 1)
        scene("transform feedback", 2, transform_feedback, false);
    else if (gChild == FORMATS + 2)
        scene("polygon mode lines", 2, polygon_lines, false);
    else if (gChild == FORMATS + 3)
        scene("formats that are only sampled", 2, sampled_formats, false);
    else if (gChild == FORMATS + 4)
        scene("blending of 32-bit float targets", 2, float_blending, false);
    else if (gChild == FORMATS + 5)
        scene("up to 16 vertex attributes", 2, many_attributes, false);
    else {
        gFormat = &kFormats[FORMATS - 1];
        gStencilToo = true;
        scene("blit of 4x depth and stencil together", 2, draw_to_format, false);
    }
    return !fails;
}
int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    gArgv = argv;
    if (argc > 3) gChild = atoi(argv[3]);
    @autoreleasepool {
        if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) {
            printf("dlopen failed: %s\n", dlerror());
            return 2;
        }
        gSent = [NSMutableSet set];
        gWatched = [NSMutableSet set];
        Class device = objc_getClass(MALUM_DEVICE_CLASS);
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
        gDevice = ((id(*)(id, SEL, mach_port_t))objc_msgSend)(
            [device alloc], sel_registerName("initWithAcceleratorPort:"), gWebGLHostAccelerator);
        if (gChild < 0) CHECK(gDevice != nil, "our device starts on the stand-in accelerator");
        if (!gDevice) return 1;
        NSDictionary *want = expected();
        for (NSString *cn in want) {
            Class c = objc_getClass(cn.UTF8String);
            NSMutableArray *missing = [NSMutableArray array];
            int n = 0;
            for (NSString *name in [want[cn] componentsSeparatedByString:@" "]) {
                const SEL s = NSSelectorFromString(name);
                ++n;
                if (![c instancesRespondToSelector:s])
                    [missing addObject:name];
                else if (s != @selector(supportsFamily:))
                    watch(c, s); /* its answer depends on the caller */
            }
            if (gChild < 0)
                CHECK(!missing.count, "%s answers all %d selectors of ANGLE's%s%s", cn.UTF8String, n,
                      missing.count ? ", not: " : "", [[missing componentsJoinedByString:@" "] UTF8String]);
        }
        if (argc > 2 && !strcmp(argv[2], "control")) return !run_angle(); /* this Mac's device */
        gWebGLHostDevice = gDevice;
        if (gChild < 0) CHECK(MTLCreateSystemDefaultDevice() == gDevice, "Metal's default device is ours");
        @try {
            run_angle();
        } @catch (NSException *e) {
            CHECK(0, "ANGLE: %s", e.reason.UTF8String);
        }
        if (gChild >= 0) return fails != 0;
        rest();
        functions();
        CHECK(!gDevice.supportsBCTextureCompression, "no BC textures");
        printf("     jobs: %u render, %u transfer, %u compute\n", gWebGLHostJobs[0], gWebGLHostJobs[1],
               gWebGLHostJobs[2]);
        CHECK(gWebGLHostJobs[0] && !gWebGLHostStray && !gWebGLHostJobs[3],
              "every job names buffers that exist (%u do not), no unknown request (%u)", gWebGLHostStray,
              gWebGLHostJobs[3]);
        int sent = 0, rest_ = 0;
        NSMutableString *line = [NSMutableString string];
        for (NSString *k in [gWatched.allObjects sortedArrayUsingSelector:@selector(compare:)]) {
            if ([gSent containsObject:k])
                ++sent;
            else
                ++rest_, [line appendFormat:@" %@", k];
        }
        printf("     %d methods were sent, %d not:%s\n", sent, rest_, line.UTF8String);
        CHECK(!rest_ || (rest_ == 1 && [line hasSuffix:@"presentDrawable:"]),
              "every message but -presentDrawable: was sent");
        printf("%s\n", fails ? "FAILED" : "PASSED");
    }
    return fails != 0;
}
#endif
