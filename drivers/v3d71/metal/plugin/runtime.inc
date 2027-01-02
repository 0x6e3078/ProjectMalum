/* Types, C and Objective-C runtime declarations, and logging. The plug-in is built without SDK headers.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>

typedef signed char BOOL;
#define YES ((BOOL)1)
#define NO  ((BOOL)0)
#ifndef nil
#define nil ((id)0)
#endif
typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;

typedef struct { NSUInteger x, y, z; } MTLOrigin;
typedef struct { NSUInteger width, height, depth; } MTLSize;
typedef struct { MTLOrigin origin; MTLSize size; } MTLRegion;
typedef struct {
    uint32_t viewportArrayIndexOffset;
    uint32_t renderTargetArrayIndexOffset;
} MTLVertexAmplificationViewMapping;
typedef struct { NSUInteger location, length; } NSRange;
typedef struct { NSUInteger size, align; } MTLSizeAndAlign;
typedef struct { double red, green, blue, alpha; } MTLClearColor;
typedef struct {
    float x, y;
} MTLSamplePosition;
typedef struct { double originX, originY, width, height, znear, zfar; } MTLViewport;
typedef struct { NSUInteger x, y, width, height; } MTLScissorRect;

#define KERN_SUCCESS 0
#define kIOMapAnywhere 0x00000001u

extern mach_port_t mach_task_self_;
#define mach_task_self() mach_task_self_
extern const char *getprogname(void);
extern char *getenv(const char *name);
extern int strcmp(const char *a, const char *b);
static inline int malum_has_prefix(const char *s, const char *p) {
    if (!s || !p) return 0;
    while (*p) { if (*s++ != *p++) return 0; }
    return 1;
}
extern void *malloc(size_t n);
extern void *calloc(size_t n, size_t sz);
extern void free(void *p);
extern void *realloc(void *p, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
extern int memcmp(const void *a, const void *b, size_t n);
extern int printf(const char *fmt, ...);

extern kern_return_t IOServiceOpen(mach_port_t svc, mach_port_t task, uint32_t type, mach_port_t *conn);
extern kern_return_t IOServiceClose(mach_port_t conn);
extern void *IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t mainPort, void *matching);
extern kern_return_t IORegistryEntryGetRegistryEntryID(mach_port_t entry, uint64_t *entryID);
extern void *IORegistryEntryCreateCFProperty(mach_port_t entry, void *key, void *allocator, uint32_t options);
extern uint64_t mach_absolute_time(void);
extern kern_return_t IOConnectCallMethod(mach_port_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, const void *inStruct, size_t inStructCnt,
    uint64_t *out, uint32_t *outCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallStructMethod(mach_port_t conn, uint32_t sel,
    const void *inStruct, size_t inStructCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallScalarMethod(mach_port_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, uint64_t *out, uint32_t *outCnt);
extern kern_return_t IOConnectMapMemory64(mach_port_t conn, uint32_t memType,
    mach_port_t task, mach_vm_address_t *addr, mach_vm_size_t *sz, uint32_t opts);
extern kern_return_t IOConnectUnmapMemory64(mach_port_t conn, uint32_t memType, mach_port_t intoTask,
                                            mach_vm_address_t atAddress);
extern uint32_t IOSurfaceGetID(void *surface);
extern uint32_t IOSurfaceGetSeed(void *surface);
extern void IOSurfaceIncrementUseCount(void *surface);
extern void IOSurfaceDecrementUseCount(void *surface);
extern kern_return_t IOSurfaceLock(void *surface, uint32_t options, uint32_t *seed);
extern kern_return_t IOSurfaceUnlock(void *surface, uint32_t options, uint32_t *seed);
extern void *IOSurfaceGetBaseAddress(void *surface);
extern size_t IOSurfaceGetWidth(void *surface);
extern size_t IOSurfaceGetHeight(void *surface);
extern size_t IOSurfaceGetBytesPerRow(void *surface);
extern size_t IOSurfaceGetAllocSize(void *surface);
extern size_t IOSurfaceGetPlaneCount(void *surface);
extern void *IOSurfaceGetBaseAddressOfPlane(void *surface, size_t planeIndex);
extern size_t IOSurfaceGetWidthOfPlane(void *surface, size_t planeIndex);
extern size_t IOSurfaceGetHeightOfPlane(void *surface, size_t planeIndex);
extern size_t IOSurfaceGetBytesPerRowOfPlane(void *surface, size_t planeIndex);
extern size_t IOSurfaceGetBytesPerElementOfPlane(void *surface, size_t planeIndex);
extern void *CFRetain(void *cf);
extern void CFRelease(void *cf);
extern void *IOSurfaceCopyValue(void *buffer, void *key);
extern void *IOSurfaceCreate(void *properties);
extern uint32_t IOSurfaceGetPixelFormat(void *buffer);

#include "rv_handlers.h"
#include "rv_overlap.h"
#include "v3d/iokit_bo.h"
#include "v3d/gpu_caps.h"
#include "desktop_gpu.h"
#include "renderer/compute.h"
#include "renderer/texture.h"
#include "renderer/display.h"
#include "texture_choice.h"
#include "desktop.h"
#include "../../../core/kext/addon_slot.h"
#include "raster.h"
#include "arguments.h"
#include "surface_size.h"
#include "transfer.h"
#include "mirror_range.h"
#include "integral.h"
#include "vblur_window.h"

@class NSString, NSArray, NSError, Protocol, NSMethodSignature, NSInvocation;
extern const char *protocol_getName(Protocol *p);
struct objc_method_description {
    SEL name;
    char *types;
};
extern id objc_getClass(const char *name);
extern const char *sel_getName(SEL sel);
extern const char *object_getClassName(id obj);
extern void *class_getInstanceMethod(id cls, SEL sel);
extern int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
extern void *method_getImplementation(void *m);
extern void *method_setImplementation(void *m, void *imp);
extern SEL sel_registerName(const char *name);
#include "mfcs.h"       /* Metal compute pipelines from AIR on V3D (CSD) */
#include "air_stitch.h" /* AIR reflection ([[stitchable]] functions, function constants) */

/* A multisampled texture's pixel is a 2x2 block of the stored rows (_rvKind). */
_Static_assert(MALUM_GPU_MAX_SAMPLE_COUNT == 1u || MALUM_GPU_MAX_SAMPLE_COUNT == 4u,
               "1 or 4 samples per pixel");
/* -rvFlushForDispatch then returns before it flushes the compositor. */
_Static_assert(!MALUM_GPU_BACKEND_ORDERS_CS_SYNC || !MALUM_GPU_HAS_COMPOSITOR,
               "the compositor needs its flush before a dispatch");
_Static_assert(!MALUM_GPU_BINDS_BY_HANDLE ||
                   (!MALUM_GPU_HAS_V3D_RENDERER && !MALUM_GPU_HAS_COMPOSITOR && !MALUM_GPU_HAS_TFU),
               "the V3D renderer, the compositor and the TFU need GPU addresses");
static inline NSUInteger rv_max_compute_threads(void) {
    return MALUM_GPU_MAX_COMPUTE_THREADS ? MALUM_GPU_MAX_COMPUTE_THREADS : mfcs_pipeline_max_threads(NULL);
}
extern void *_os_log_default_sym __asm__("__os_log_default");
extern void _os_log_impl(void *dso, void *log, uint8_t type, const char *format, uint8_t *buf, uint32_t size);
extern char __dso_handle[];
extern int snprintf(char *str, size_t size, const char *fmt, ...);
extern int open(const char *path, int oflag, ...);
extern long write(int fd, const void *buf, size_t count);
extern int close(int fd);
extern int access(const char *path, int mode);
extern int mkdir(const char *path, unsigned short mode);
extern int getpid(void);
extern uint64_t clock_gettime_nsec_np(int clock_id);
#define RV_CLOCK_UPTIME_RAW 8
extern size_t strlen(const char *s);
extern char *strrchr(const char *s, int c);

typedef struct {
    const char *dli_fname;
    void *dli_fbase;
    const char *dli_sname;
    void *dli_saddr;
} MalumDlInfo;
extern int dladdr(const void *addr, MalumDlInfo *info);

/* A plug-in must not install process-wide fatal signal handlers. Darwin
 * may leave SIGILL caught across SA_RESETHAND. Returning to the faulting
 * instruction would loop indefinitely. Keep the host's own dispositions. */

static int gIsWindowServer = 0;
#include "diagnostics.h"

static void malum_public_log(const char *msg) {
    struct __attribute__((packed)) {
        uint8_t flags;
        uint8_t count;
        uint8_t arg_desc;
        uint8_t arg_size;
        const char *str;
    } buf = { 0x02, 0x01, 0x22, 0x08, msg };
    _os_log_impl(&__dso_handle, &_os_log_default_sym, 0x00, "[malum:metal] %{public}s", (uint8_t *)&buf,
                 sizeof(buf));
    if (gIsWindowServer) malum_record(&compositor_log, msg);
}

static int gMalumTraceCount = 0;
#define MALUM_TRACE(fmt, ...)                                                                                \
    do {                                                                                                     \
        if (gMalumTraceCount < 180) {                                                                        \
            ++gMalumTraceCount;                                                                              \
            char _tb[224];                                                                                   \
            snprintf(_tb, sizeof(_tb), "#%d " fmt, gMalumTraceCount, ##__VA_ARGS__);                         \
            malum_public_log(_tb);                                                                           \
        }                                                                                                    \
    } while (0)

@interface NSObject {
    Class isa;
}
+ (instancetype)alloc;
+ (Class)class;
- (BOOL)isKindOfClass:(Class)cls;
- (id)methodSignatureForSelector:(SEL)sel;
- (void)forwardInvocation:(id)inv;
- (instancetype)init;
- (void)dealloc;
- (instancetype)retain;
- (oneway void)release;
- (instancetype)autorelease;
- (id)copy;
- (id)performSelector:(SEL)aSelector;
- (BOOL)conformsToProtocol:(Protocol *)aProtocol;
- (BOOL)respondsToSelector:(SEL)aSelector;
@end

@interface NSObject (MalumDescriptorAccess)
- (id)objectAtIndex:(NSUInteger)index;
- (NSString *)path;
- (NSArray *)functions;
@end

@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char *)cstr;
- (const char *)UTF8String;
@end

@interface NSMethodSignature : NSObject
+ (id)signatureWithObjCTypes:(const char *)types;
- (NSUInteger)methodReturnLength;
@end

@interface NSInvocation : NSObject
- (SEL)selector;
- (id)methodSignature;
- (void)setReturnValue:(void *)retLoc;
@end
/* recording encoders (deferred command buffer execution) */
@interface NSMethodSignature (MalumRec)
- (NSUInteger)numberOfArguments;
- (const char *)getArgumentTypeAtIndex:(NSUInteger)idx;
@end
@interface NSInvocation (MalumRec)
- (void)retainArguments;
- (void)getArgument:(void *)loc atIndex:(NSInteger)idx;
- (void)setArgument:(void *)loc atIndex:(NSInteger)idx;
- (void)invokeWithTarget:(id)target;
@end
@interface NSObject (MalumRecClass)
+ (id)instanceMethodSignatureForSelector:(SEL)sel;
+ (BOOL)instancesRespondToSelector:(SEL)sel;
@end

struct malum_block_literal {
    void *isa;
    int flags;
    int reserved;
    void *invoke;
    void *descriptor;
};

static inline void malum_invoke_block1(id blk, id a1) {
    if (!blk) return;
    struct malum_block_literal *b = (struct malum_block_literal *)blk;
    uintptr_t fn = (uintptr_t)b->invoke & 0x00007FFFFFFFFFFFULL;
    if (fn) ((void (*)(void *, id))fn)(b, a1);
}

static inline void malum_invoke_block2(id blk, id a1, id a2) {
    if (!blk) return;
    struct malum_block_literal *b = (struct malum_block_literal *)blk;
    uintptr_t fn = (uintptr_t)b->invoke & 0x00007FFFFFFFFFFFULL;
    if (fn) ((void (*)(void *, id, id))fn)(b, a1, a2);
}
static inline void malum_invoke_block3(id blk, id a1, id a2, id a3) {
    if (!blk) return;
    struct malum_block_literal *b = (struct malum_block_literal *)blk;
    uintptr_t fn = (uintptr_t)b->invoke & 0x00007FFFFFFFFFFFULL;
    if (fn) ((void (*)(void *, id, id, id))fn)(b, a1, a2, a3);
}

/* Y'CbCr description of a 4:2:2 texture (see the MalumV3DTexture ivars).
 * Order from the Metal pixel format: GBGR422 (240) and YCBCR8_422_1P (501) are Y'0 Cb Y'1 Cr,
 * BGRG422 (241) and YCBCR8_422_1P_REV (562) Cb Y'0 Cr Y'1 (QuartzCore makes 562 from '2vuy' and 501
 * from 'yuvs'/'yuvf' IOSurfaces on a device answering Apple GPU families, as WindowServer's does).
 * For the YCBCR8 formats Apple GPUs take the matrix from the IOSurface's "IOSurfaceYCbCrMatrix"
 * value (BT.601 when absent) and the range from the surface's pixel format ('yuvf' = full range);
 * both measured on the M5 Max (host-verify/ycc_oracle). */
static void rv_ycc_describe(id tex);
/* Reject unsupported commands using only declared Metal selector encodings. */
extern void *dlopen(const char *path, int mode);
extern void *dlsym(void *handle, const char *sym);
static id rv_app_signature(SEL sel) {
    /* libobjc's protocol lookups, found at run time (the plug-in links against a fixed export list) */
    static Protocol *(*getProto)(const char *);
    static struct objc_method_description (*getDesc)(Protocol *, SEL, BOOL, BOOL);
    if (!getProto || !getDesc) {
        getProto = (Protocol * (*)(const char *)) dlsym((void *)-2 /* RTLD_DEFAULT */, "objc_getProtocol");
        getDesc = (struct objc_method_description(*)(Protocol *, SEL, BOOL, BOOL))dlsym(
            (void *)-2, "protocol_getMethodDescription");
        if (!getProto || !getDesc) return nil;
    }
    static const char *const kProtos[] = {
        "MTLRenderCommandEncoder",    "MTLComputeCommandEncoder",
        "MTLBlitCommandEncoder",      "MTLParallelRenderCommandEncoder",
        "MTLCommandBuffer",           "MTLCommandEncoder",
        "MTLRenderCommandEncoderSPI", "MTLComputeCommandEncoderSPI",
        "MTLBlitCommandEncoderSPI",   "MTLCommandBufferSPI",
        "MTLCommandEncoderSPI",
    };
    for (size_t i = 0; sel && i < sizeof(kProtos) / sizeof(kProtos[0]); ++i) {
        Protocol *p = getProto(kProtos[i]);
        if (!p) continue;
        for (int req = 1; req >= 0; --req) {
            struct objc_method_description d = getDesc(p, sel, req ? YES : NO, YES);
            if (d.types) {
                id cls = objc_getClass("NSMethodSignature");
                return cls ? [cls signatureWithObjCTypes:d.types] : nil;
            }
        }
    }
    return nil;
}
static int rv_app_unsupported_msg(id inv, const char *kind, char *m, size_t mlen) {
    if (!inv) return 0;
    id sig = [inv methodSignature];
    const NSUInteger rlen = sig ? [sig methodReturnLength] : 0;
    if (rlen > 0 && rlen <= 256) {
        uint8_t zero[256];
        memset(zero, 0, rlen);
        [inv setReturnValue:zero];
    }
    SEL s = (SEL)[inv selector];
    snprintf(m, mlen, "%s -%s is not supported on V3D", kind, s ? sel_getName(s) : "?");
    return 1;
}
#define MALUM_COMMAND_ERRORS(KIND)                                                                           \
    -(uint64_t)globalTraceObjectID {                                                                         \
        return (uint64_t)(uintptr_t)self;                                                                    \
    }                                                                                                        \
    -(id)methodSignatureForSelector : (SEL)sel {                                                             \
        id sig = [super methodSignatureForSelector:sel];                                                     \
        return sig ? sig : rv_app_signature(sel);                                                            \
    }                                                                                                        \
    -(void)forwardInvocation : (id)inv {                                                                     \
        char m[300];                                                                                         \
        if (rv_app_unsupported_msg(inv, KIND, m, sizeof(m))) [self rvUnsupported:m];                         \
    }

@interface _MTLDevice : NSObject
- (void)_setDeviceWrapper:(id)wrapper;
- (id)_deviceWrapper;
@end

/* Apple Metal descriptor selector signatures (Duck-typed from real Metal.framework objects) */
/* MTLIndexedConstantValue / MTLNamedConstantValue (Metal SPI) */
@interface NSObject (MalumMTLConstHints)
- (NSUInteger)dataType;
- (const void *)data;
- (NSUInteger)index;
- (id)newIndexedConstantArray;
- (id)newNamedConstantArray;
- (id)constantValues;
- (NSUInteger)count;
@end
@interface NSObject (MalumMTLDescHints)
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)pixelFormat;
- (id)colorAttachments;
- (id)objectAtIndexedSubscript:(NSUInteger)idx;
- (id)texture;
- (NSUInteger)loadAction;
- (MTLClearColor)clearColor;
- (id)vertexFunction;
- (id)fragmentFunction;
- (NSString *)name;
- (unsigned int)unsignedIntValue;
/* MTLRenderPipelineDescriptor / MTLVertexDescriptor / colour attachment / sampler descriptor */
- (id)vertexDescriptor;
- (id)attributes;
- (id)layouts;
- (NSUInteger)format;
- (NSUInteger)offset;
- (NSUInteger)bufferIndex;
- (NSUInteger)stride;
- (NSUInteger)stepFunction;
- (BOOL)isBlendingEnabled;
- (NSUInteger)sourceRGBBlendFactor;
- (NSUInteger)destinationRGBBlendFactor;
- (NSUInteger)rgbBlendOperation;
- (NSUInteger)sourceAlphaBlendFactor;
- (NSUInteger)destinationAlphaBlendFactor;
- (NSUInteger)alphaBlendOperation;
- (NSUInteger)writeMask;
- (BOOL)normalizedCoordinates;
- (NSUInteger)minFilter;
- (NSUInteger)magFilter;
@end
/* compute pipelines from AIR: Apple's MTLFunction / NSData / NSError / sampler descriptor */
@interface NSObject (MalumMTLComputeHints)
+ (id)errorWithDomain:(NSString *)domain code:(NSInteger)code userInfo:(id)dict;
+ (id)dictionaryWithObject:(id)obj forKey:(id)key;
- (id)bitcodeData;
- (const void *)bytes;
- (NSUInteger)length;
- (NSUInteger)sAddressMode;
- (NSUInteger)tAddressMode;
- (NSUInteger)borderColor;
- (id)computeFunction;
@end

/* MTLDrawable (CAMetalDrawable) */
@interface NSObject (MalumMTLDrawableHints)
- (void)present;
- (void)presentAtTime:(double)t;
- (void)presentAfterMinimumDuration:(double)d;
@end

_Static_assert(sizeof(MalumVertex) == offsetof(MalumMeshVertex, u), "Compact vertex must end at UV");

@class MalumV3DMTLDevice;
