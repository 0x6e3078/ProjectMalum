// qcbd_capture.m - host tool (Apple GPU): Core Animation's backdrop capture kernels as this Mac runs them,
// for test_mfcs test_qc_backdrop.
//
// Core Animation makes its backdrop capture kernels ("Kbds_..." / "Kbdsd_...") from QuartzCore's
// backdrop_capture_compute_tile_lph with -newFunctionWithDescriptor: (specializedName + function
// constants). This tool renders CABackdropLayer scenes with CARenderer (8-bit and half-float
// targets, with and without downsampling) and records, per kernel variant, the constants Core
// Animation gave and the first dispatch's bindings (buffer and setBytes contents, textures,
// samplers, grid, imageblock). It then replays each recorded dispatch on this Mac's GPU with
// generated texture contents (qcbd_pattern, which test_mfcs generates the same way), once with
// Core Animation's constants and once with fc_attachment_count 0 (the "A2" in the names: the
// variants V3D's WindowServer creates carry no attachment count), and writes into the current
// directory:
//   backdrop_capture_compute_tile_lph.bc   the kernel's AIR (-bitcodeData)
//   <variant>.txt     constants, bindings and dispatch (test_mfcs parses it)
//   <variant>.b<N>    buffer N's bytes
//   <variant>.t<N>    texture N after Apple's GPU ran the kernel (every bound texture)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include "qcbd_pattern.h"

static NSString *const kBase = @"backdrop_capture_compute_tile_lph";

/* ---- what Core Animation does ---- */
static NSMutableDictionary<NSString *, NSArray *> *gConsts;      /* variant -> [[name|@idx, type, NSData]] */
static NSMutableDictionary<NSString *, NSDictionary *> *gRecs;   /* variant -> first dispatch */
static NSMapTable *gSamplerDescs;                                /* MTLSamplerState -> descriptor */
static __unsafe_unretained id gPso;
static __unsafe_unretained id<MTLBuffer> gBuf[31]; static NSUInteger gBufOff[31]; static NSData *gBytes[31];
static __unsafe_unretained id<MTLTexture> gTex[31];
static __unsafe_unretained id gSamp[16];
static NSUInteger gIbW, gIbH;
static IMP oNFD, oCPD, oSetPso, oSetBuf, oSetBytes, oSetTex, oSetSamp, oSetIb, oDisp, oDispT, oNewSamp, oSetBufOff;

static NSArray *constant_list(MTLFunctionConstantValues *cv) {
  NSMutableArray *out = [NSMutableArray array];
  for (int pass = 0; pass < 2; ++pass) {
    NSArray *arr = ((id (*)(id, SEL))objc_msgSend)(cv, NSSelectorFromString(pass ? @"newNamedConstantArray" : @"newIndexedConstantArray"));
    for (id x in arr) {
      NSUInteger t = ((NSUInteger (*)(id, SEL))objc_msgSend)(x, @selector(dataType));
      const void *p = ((const void *(*)(id, SEL))objc_msgSend)(x, @selector(data));
      unsigned n = qcbd_dt_size((unsigned)t);
      id key = pass ? [x valueForKey:@"name"] : @(((NSUInteger (*)(id, SEL))objc_msgSend)(x, @selector(index)));
      [out addObject:@[ key, @(t), [NSData dataWithBytes:p length:n] ]];
    }
  }
  return out;
}
static id hNFD(id self, SEL s, MTLFunctionDescriptor *d, NSError **e) {
  if ([d.name isEqual:kBase] && d.specializedName && !gConsts[d.specializedName])
    gConsts[d.specializedName] = constant_list(d.constantValues);
  return ((id (*)(id, SEL, id, NSError **))oNFD)(self, s, d, e);
}
static id hCPD(id self, SEL s, MTLComputePipelineDescriptor *d, NSUInteger o, id *refl, NSError **e) {
  return ((id (*)(id, SEL, id, NSUInteger, id *, NSError **))oCPD)(self, s, d, o, refl, e);
}
static id hNewSamp(id self, SEL s, MTLSamplerDescriptor *sd) {
  id r = ((id (*)(id, SEL, id))oNewSamp)(self, s, sd);
  if (r) [gSamplerDescs setObject:[sd copy] forKey:r];
  return r;
}
static void reset_bindings(void) {
  for (int i = 0; i < 31; ++i) { gBuf[i] = nil; gBytes[i] = nil; gTex[i] = nil; }
  for (int i = 0; i < 16; ++i) gSamp[i] = nil;
  gIbW = gIbH = 0;
}
static void hSetPso(id self, SEL s, id p) { gPso = p; ((void (*)(id, SEL, id))oSetPso)(self, s, p); }
static void hSetBuf(id self, SEL s, id b, NSUInteger off, NSUInteger i) {
  if (i < 31) { gBuf[i] = b; gBufOff[i] = off; gBytes[i] = nil; }
  ((void (*)(id, SEL, id, NSUInteger, NSUInteger))oSetBuf)(self, s, b, off, i);
}
static void hSetBufOff(id self, SEL s, NSUInteger off, NSUInteger i) {
  if (i < 31) gBufOff[i] = off;
  ((void (*)(id, SEL, NSUInteger, NSUInteger))oSetBufOff)(self, s, off, i);
}
static void hSetBytes(id self, SEL s, const void *p, NSUInteger len, NSUInteger i) {
  if (i < 31) { gBytes[i] = [NSData dataWithBytes:p length:len]; gBuf[i] = nil; }
  ((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))oSetBytes)(self, s, p, len, i);
}
static void hSetTex(id self, SEL s, id t, NSUInteger i) {
  if (i < 31) gTex[i] = t;
  ((void (*)(id, SEL, id, NSUInteger))oSetTex)(self, s, t, i);
}
static void hSetSamp(id self, SEL s, id st, NSUInteger i) {
  if (i < 16) gSamp[i] = st;
  ((void (*)(id, SEL, id, NSUInteger))oSetSamp)(self, s, st, i);
}
static void hSetIb(id self, SEL s, NSUInteger w, NSUInteger h) {
  gIbW = w; gIbH = h;
  ((void (*)(id, SEL, NSUInteger, NSUInteger))oSetIb)(self, s, w, h);
}
static void record(MTLSize g, MTLSize t, int threads) {
  NSString *variant = [gPso label];
  if ([variant hasPrefix:@"Kbd"] && gConsts[variant] && !gRecs[variant]) {
    NSMutableDictionary *r = [NSMutableDictionary dictionary];
    NSMutableDictionary *bufs = [NSMutableDictionary dictionary], *texs = [NSMutableDictionary dictionary],
                        *samps = [NSMutableDictionary dictionary];
    for (int i = 0; i < 31; ++i) {
      if (gBytes[i]) bufs[@(i)] = gBytes[i];
      else if (gBuf[i]) {
        const uint8_t *c = [gBuf[i] contents];
        NSUInteger len = [gBuf[i] length], off = gBufOff[i];
        if (!c || off >= len) { fprintf(stderr, "%s: buffer %d is not CPU-visible\n", variant.UTF8String, i); continue; }
        NSUInteger n = len - off; if (n > 65536) n = 65536;
        bufs[@(i)] = [NSData dataWithBytes:c + off length:n];
      }
      if (gTex[i]) texs[@(i)] = @[ @([gTex[i] width]), @([gTex[i] height]), @([gTex[i] pixelFormat]), @([gTex[i] usage]) ];
    }
    for (int i = 0; i < 16; ++i)
      if (gSamp[i] && [gSamplerDescs objectForKey:gSamp[i]]) samps[@(i)] = [gSamplerDescs objectForKey:gSamp[i]];
    r[@"buffers"] = bufs; r[@"textures"] = texs; r[@"samplers"] = samps;
    r[@"grid"] = @[ @(g.width), @(g.height), @(g.depth) ];
    r[@"tg"] = @[ @(t.width), @(t.height), @(t.depth) ];
    r[@"ib"] = @[ @(gIbW), @(gIbH) ];
    r[@"threads"] = @(threads);
    gRecs[variant] = r;
  }
}
static void hDisp(id self, SEL s, MTLSize g, MTLSize t) {
  record(g, t, 0);
  ((void (*)(id, SEL, MTLSize, MTLSize))oDisp)(self, s, g, t);
}
static void hDispT(id self, SEL s, MTLSize g, MTLSize t) {
  record(g, t, 1);
  ((void (*)(id, SEL, MTLSize, MTLSize))oDispT)(self, s, g, t);
}
static void swz(Class k, SEL s, IMP n, IMP *o) {
  Method m = class_getInstanceMethod(k, s);
  if (!m) { fprintf(stderr, "no %s on %s\n", sel_getName(s), class_getName(k)); exit(1); }
  *o = method_setImplementation(m, n);
}

static void scene(id<MTLDevice> dev, MTLPixelFormat pf, double scale) {
  const int W = 512, H = 512;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:W height:H mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  td.storageMode = MTLStorageModePrivate;
  CARenderer *r = [CARenderer rendererWithMTLTexture:[dev newTextureWithDescriptor:td]
                                             options:@{ kCARendererMetalCommandQueue: [dev newCommandQueue] }];
  CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
  CALayer *bg = [CALayer layer]; bg.frame = root.bounds; bg.backgroundColor = CGColorCreateGenericRGB(1, 0.5, 0, 1);
  CALayer *sq = [CALayer layer]; sq.frame = CGRectMake(100, 100, 200, 200); sq.backgroundColor = CGColorCreateGenericRGB(0, 0, 1, 1);
  [root addSublayer:bg]; [root addSublayer:sq];
  CALayer *bd = [NSClassFromString(@"CABackdropLayer") layer]; bd.frame = CGRectMake(50, 50, 300, 300);
  if (scale != 1.0) [bd setValue:@(scale) forKey:@"scale"];
  id f = ((id (*)(id, SEL, id))objc_msgSend)(NSClassFromString(@"CAFilter"), NSSelectorFromString(@"filterWithType:"), @"gaussianBlur");
  [f setValue:@20 forKey:@"inputRadius"];
  bd.filters = @[ f ];
  [root addSublayer:bd];
  r.layer = root; r.bounds = root.bounds;
  for (int i = 0; i < 2; ++i) {
    [CATransaction flush];
    [r beginFrameAtTime:CACurrentMediaTime() + i * 0.016 timeStamp:NULL];
    [r addUpdateRect:root.bounds];
    [r render];
    [r endFrame];
  }
}

/* ---- replay on this Mac's GPU ---- */
static NSString *hex(NSData *d) {
  NSMutableString *s = [NSMutableString string];
  const uint8_t *p = d.bytes;
  for (NSUInteger i = 0; i < d.length; ++i) [s appendFormat:@"%02x", p[i]];
  return s;
}
static int replay(id<MTLDevice> dev, id<MTLLibrary> qc, NSString *variant, NSString *out, NSArray *consts, NSDictionary *rec) {
  MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
  NSMutableString *txt = [NSMutableString stringWithFormat:@"function %@\n", kBase];
  for (NSArray *c in consts) {
    NSData *v = c[2];
    if ([c[0] isKindOfClass:[NSString class]]) {
      [cv setConstantValue:v.bytes type:(MTLDataType)[c[1] unsignedIntegerValue] withName:c[0]];
      [txt appendFormat:@"const %@ %@ %@\n", c[0], c[1], hex(v)];
    } else {
      [cv setConstantValue:v.bytes type:(MTLDataType)[c[1] unsignedIntegerValue] atIndex:[c[0] unsignedIntegerValue]];
      [txt appendFormat:@"iconst %@ %@ %@\n", c[0], c[1], hex(v)];
    }
  }
  MTLFunctionDescriptor *fd = [MTLFunctionDescriptor new];
  fd.name = kBase; fd.specializedName = out; fd.constantValues = cv;
  NSError *e = nil;
  id<MTLFunction> fn = [qc newFunctionWithDescriptor:fd error:&e];
  if (!fn) { fprintf(stderr, "%s: %s\n", out.UTF8String, e.description.UTF8String); return 0; }
  id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:fn error:&e];
  if (!ps) { fprintf(stderr, "%s: %s\n", out.UTF8String, e.description.UTF8String); return 0; }
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
  id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce setComputePipelineState:ps];
  NSDictionary *bufs = rec[@"buffers"], *texs = rec[@"textures"], *samps = rec[@"samplers"];
  for (NSNumber *i in [bufs.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
    NSData *d = bufs[i];
    [d writeToFile:[NSString stringWithFormat:@"%@.b%@", out, i] atomically:NO];
    [txt appendFormat:@"buffer %@ %lu\n", i, (unsigned long)d.length];
    id<MTLBuffer> b = [dev newBufferWithBytes:d.bytes length:d.length options:MTLResourceStorageModeShared];
    [ce setBuffer:b offset:0 atIndex:i.unsignedIntegerValue];
  }
  NSMutableDictionary *written = [NSMutableDictionary dictionary];
  for (NSNumber *i in [texs.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
    NSArray *t = texs[i];
    const NSUInteger w = [t[0] unsignedIntegerValue], h = [t[1] unsignedIntegerValue], pf = [t[2] unsignedIntegerValue],
                     usage = [t[3] unsignedIntegerValue];
    const unsigned bpp = qcbd_bpp((unsigned)pf);
    if (!bpp) { fprintf(stderr, "%s: texture %s pixel format %lu not handled\n", out.UTF8String, i.description.UTF8String, (unsigned long)pf); return 0; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)pf width:w height:h mipmapped:NO];
    td.usage = usage; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tx = [dev newTextureWithDescriptor:td];
    NSMutableData *px = [NSMutableData dataWithLength:w * h * bpp];
    qcbd_pattern(px.mutableBytes, (unsigned)w, (unsigned)h, (unsigned)w * bpp, (unsigned)pf, i.unsignedIntValue);
    [tx replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px.bytes bytesPerRow:w * bpp];
    [ce setTexture:tx atIndex:i.unsignedIntegerValue];
    [txt appendFormat:@"texture %@ %lu %lu %lu %lu\n", i, (unsigned long)w, (unsigned long)h, (unsigned long)pf, (unsigned long)usage];
    written[i] = tx;   /* imageblock stores reach textures without ShaderWrite usage too */
  }
  for (NSNumber *i in [samps.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
    MTLSamplerDescriptor *sd = samps[i];
    [ce setSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:i.unsignedIntegerValue];
    [txt appendFormat:@"sampler %@ %lu %lu %lu %lu %lu %d %lu\n", i, (unsigned long)sd.minFilter, (unsigned long)sd.magFilter,
                      (unsigned long)sd.mipFilter, (unsigned long)sd.sAddressMode, (unsigned long)sd.tAddressMode,
                      sd.normalizedCoordinates ? 1 : 0, (unsigned long)sd.borderColor];
  }
  NSArray *g = rec[@"grid"], *tg = rec[@"tg"], *ib = rec[@"ib"];
  if ([ib[0] unsignedIntegerValue]) [ce setImageblockWidth:[ib[0] unsignedIntegerValue] height:[ib[1] unsignedIntegerValue]];
  [txt appendFormat:@"imageblock %@ %@\n", ib[0], ib[1]];
  const int threads = [rec[@"threads"] intValue];
  [txt appendFormat:@"%s %@ %@ %@ %@ %@ %@\n", threads ? "dispatch_threads" : "dispatch", g[0], g[1], g[2], tg[0], tg[1], tg[2]];
  const MTLSize mg = MTLSizeMake([g[0] unsignedIntegerValue], [g[1] unsignedIntegerValue], [g[2] unsignedIntegerValue]),
                mt = MTLSizeMake([tg[0] unsignedIntegerValue], [tg[1] unsignedIntegerValue], [tg[2] unsignedIntegerValue]);
  if (threads) [ce dispatchThreads:mg threadsPerThreadgroup:mt];
  else [ce dispatchThreadgroups:mg threadsPerThreadgroup:mt];
  [ce endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.error) { fprintf(stderr, "%s: %s\n", out.UTF8String, cb.error.description.UTF8String); return 0; }
  for (NSNumber *i in written) {
    id<MTLTexture> tx = written[i];
    const unsigned bpp = qcbd_bpp((unsigned)tx.pixelFormat);
    NSMutableData *px = [NSMutableData dataWithLength:tx.width * tx.height * bpp];
    [tx getBytes:px.mutableBytes bytesPerRow:tx.width * bpp fromRegion:MTLRegionMake2D(0, 0, tx.width, tx.height) mipmapLevel:0];
    [px writeToFile:[NSString stringWithFormat:@"%@.t%@", out, i] atomically:NO];
    [txt appendFormat:@"result %@\n", i];
  }
  [txt writeToFile:[out stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("%s: %lu constants, %lu buffers, %lu textures, %lu samplers, %s %lux%lu of %lux%lu\n", out.UTF8String,
         (unsigned long)consts.count, (unsigned long)bufs.count, (unsigned long)texs.count, (unsigned long)samps.count,
         threads ? "threads" : "groups", (unsigned long)mg.width, (unsigned long)mg.height, (unsigned long)mt.width, (unsigned long)mt.height);
  return 1;
}

int main(void) {
  @autoreleasepool {
    setbuf(stdout, NULL);
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    gConsts = [NSMutableDictionary dictionary]; gRecs = [NSMutableDictionary dictionary];
    gSamplerDescs = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsObjectPointerPersonality | NSPointerFunctionsWeakMemory
                                          valueOptions:NSPointerFunctionsStrongMemory];
    NSError *e = nil;
    id<MTLLibrary> qc = [dev newLibraryWithURL:[NSURL fileURLWithPath:@"/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib"] error:&e];
    if (!qc) { fprintf(stderr, "QuartzCore metallib: %s\n", e.description.UTF8String); return 1; }
    NSData *bc = [(id)[qc newFunctionWithName:kBase] performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc.length) { fprintf(stderr, "no AIR for %s\n", kBase.UTF8String); return 1; }
    [bc writeToFile:[kBase stringByAppendingString:@".bc"] atomically:NO];
    swz([qc class], @selector(newFunctionWithDescriptor:error:), (IMP)hNFD, &oNFD);
    swz([dev class], @selector(newComputePipelineStateWithDescriptor:options:reflection:error:), (IMP)hCPD, &oCPD);
    swz([dev class], @selector(newSamplerStateWithDescriptor:), (IMP)hNewSamp, &oNewSamp);
    id<MTLComputeCommandEncoder> probe = [[[dev newCommandQueue] commandBuffer] computeCommandEncoder];
    Class ec = [probe class];
    [probe endEncoding];
    swz(ec, @selector(setComputePipelineState:), (IMP)hSetPso, &oSetPso);
    swz(ec, @selector(setBuffer:offset:atIndex:), (IMP)hSetBuf, &oSetBuf);
    swz(ec, @selector(setBufferOffset:atIndex:), (IMP)hSetBufOff, &oSetBufOff);
    swz(ec, @selector(setBytes:length:atIndex:), (IMP)hSetBytes, &oSetBytes);
    swz(ec, @selector(setTexture:atIndex:), (IMP)hSetTex, &oSetTex);
    swz(ec, @selector(setSamplerState:atIndex:), (IMP)hSetSamp, &oSetSamp);
    swz(ec, @selector(setImageblockWidth:height:), (IMP)hSetIb, &oSetIb);
    swz(ec, @selector(dispatchThreadgroups:threadsPerThreadgroup:), (IMP)hDisp, &oDisp);
    swz(ec, @selector(dispatchThreads:threadsPerThreadgroup:), (IMP)hDispT, &oDispT);
    reset_bindings();
    scene(dev, MTLPixelFormatBGRA8Unorm, 1.0);
    scene(dev, MTLPixelFormatRGBA16Float, 1.0);
    scene(dev, MTLPixelFormatBGRA8Unorm, 0.25);
    scene(dev, MTLPixelFormatRGBA16Float, 0.25);
    /* replay with the hooks off (the original implementations back) */
    method_setImplementation(class_getInstanceMethod(ec, @selector(dispatchThreadgroups:threadsPerThreadgroup:)), oDisp);
    method_setImplementation(class_getInstanceMethod(ec, @selector(dispatchThreads:threadsPerThreadgroup:)), oDispT);
    int ok = 0, n = 0;
    for (NSString *v in [gRecs.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
      ++n; ok += replay(dev, qc, v, v, gConsts[v], gRecs[v]);
      /* the same kernel without the attachment count */
      NSMutableArray *c0 = [NSMutableArray array];
      for (NSArray *c in gConsts[v]) {
        if ([c[0] isEqual:@"fc_attachment_count"]) { uint8_t z = 0; [c0 addObject:@[ c[0], c[1], [NSData dataWithBytes:&z length:1] ]]; }
        else [c0 addObject:c];
      }
      ++n; ok += replay(dev, qc, v, [[v stringByReplacingOccurrencesOfString:@"A2" withString:@""] stringByAppendingString:@"_a0"], c0, gRecs[v]);
    }
    printf("qcbd_capture: %d of %d backdrop kernel replays written (%lu variants seen)\n", ok, n, (unsigned long)gRecs.count);
    return ok == n && n >= 4 ? 0 : 1;
  }
}
