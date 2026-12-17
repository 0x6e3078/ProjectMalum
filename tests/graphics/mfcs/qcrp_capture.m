// qcrp_capture.m - host tool (Apple GPU): Core Animation's render pipelines as this Mac draws
// them, for test_mfcs test_qc_render (WindowServer's QuartzCore pipelines through mfrp).
//
// Core Animation makes its render pipelines from QuartzCore's default.metallib: library
// functions (fixed_vert_lph_spc, fixed_frag_lph_cpf, variable_blur_frag_lph, ...) specialised
// with function constants (-newFunctionWithDescriptor:, specializedName "TimgA2Xhfcu_Isrc" ...).
// This tool renders a set of layer trees with CARenderer (BGRA8 and RGBA16Float targets, as
// WindowServer composites) and records, per pipeline, the library functions and constants Core
// Animation gave, the descriptor (colour attachment, blending, vertex layout) and the first draw:
// buffer and setBytes contents, index data, textures, samplers, viewport, scissor.
//
// Each recorded draw is then replayed alone on this Mac's GPU, with the fragment function's
// constants as the Pi's WindowServer specialises the same variant (WindowServer on V3D asks for
// one colour attachment and no memoryless ones: fc_attachment_count 1; for a variant the Pi
// logged, tests/mfcs/qcrp_pi_constants.txt, exactly its values), on a target and textures with
// generated contents (qcrp_pattern), and writes into the current directory:
//   <fn>.bc            AIR of each library function used (-bitcodeData)
//   <case>.txt         functions, constants, descriptor state, bindings and draw (test_mfcs parses it)
//   <case>.vb<N> / .fb<N> / .ix   vertex / fragment buffer N's bytes, index data
//   <case>.ref         the target after Apple's GPU drew
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreText/CoreText.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include "qcrp_pattern.h"

#define MAXB 31
static NSMutableDictionary<NSString *, NSArray *> *gFns;       /* specializedName -> @[base, constants] */
static NSMapTable *gPsoInfo;                                    /* pipeline -> descriptor copy */
static NSMapTable *gSamplerDescs;                               /* sampler -> descriptor */
static NSMutableDictionary<NSString *, NSDictionary *> *gRecs;  /* case -> first draw */
static NSMutableArray<NSString *> *gOrder;
static NSCountedSet *gDraws;                                    /* case -> draws seen */

/* the render encoder's state (Core Animation encodes on one thread) */
static __unsafe_unretained id gPso;
static __unsafe_unretained id<MTLBuffer> gVB[MAXB], gFB[MAXB];
static NSUInteger gVOff[MAXB], gFOff[MAXB];
static NSData *gVBytes[MAXB], *gFBytes[MAXB];
static __unsafe_unretained id<MTLTexture> gFTex[MAXB];
static __unsafe_unretained id gFSamp[16];
static MTLViewport gVp; static BOOL gHasVp;
static MTLScissorRect gSc; static BOOL gHasSc;
static NSUInteger gCull, gWinding;
static __unsafe_unretained id<MTLTexture> gTarget;

static IMP oNFD, oRP1, oRP2, oRP3, oNewSamp, oRE, oSetPso, oSetVB, oSetVBO, oSetVBy, oSetFB, oSetFBO, oSetFBy, oSetFT,
    oSetFS, oSetVp, oSetSc, oCull, oWind, oDraw, oDrawI, oDrawIdx, oDrawIdxI;

static NSArray *constant_list(MTLFunctionConstantValues *cv) {
  NSMutableArray *out = [NSMutableArray array];
  for (int pass = 0; pass < 2; ++pass) {
    NSArray *arr = ((id (*)(id, SEL))objc_msgSend)(cv, NSSelectorFromString(pass ? @"newNamedConstantArray" : @"newIndexedConstantArray"));
    for (id x in arr) {
      NSUInteger t = ((NSUInteger (*)(id, SEL))objc_msgSend)(x, @selector(dataType));
      const void *p = ((const void *(*)(id, SEL))objc_msgSend)(x, @selector(data));
      unsigned n = qcrp_dt_size((unsigned)t);
      id key = pass ? [x valueForKey:@"name"] : @(((NSUInteger (*)(id, SEL))objc_msgSend)(x, @selector(index)));
      [out addObject:@[ key, @(t), [NSData dataWithBytes:p length:n] ]];
    }
  }
  return out;
}
static id hNFD(id self, SEL s, MTLFunctionDescriptor *d, NSError **e) {
  NSString *k = d.specializedName ? d.specializedName : d.name;
  if (k && !gFns[k]) gFns[k] = @[ d.name, d.constantValues ? constant_list(d.constantValues) : @[] ];
  return ((id (*)(id, SEL, id, NSError **))oNFD)(self, s, d, e);
}
static void keep_pso(id pso, MTLRenderPipelineDescriptor *d) { if (pso && d) [gPsoInfo setObject:[d copy] forKey:pso]; }
static id hRP1(id self, SEL s, MTLRenderPipelineDescriptor *d, NSError **e) {
  id r = ((id (*)(id, SEL, id, NSError **))oRP1)(self, s, d, e); keep_pso(r, d); return r;
}
static id hRP2(id self, SEL s, MTLRenderPipelineDescriptor *d, NSUInteger o, id *refl, NSError **e) {
  id r = ((id (*)(id, SEL, id, NSUInteger, id *, NSError **))oRP2)(self, s, d, o, refl, e); keep_pso(r, d); return r;
}
static void hRP3(id self, SEL s, MTLRenderPipelineDescriptor *d, void (^h)(id, NSError *)) {
  MTLRenderPipelineDescriptor *dc = [d copy];
  void (^w)(id, NSError *) = ^(id p, NSError *err) { keep_pso(p, dc); if (h) h(p, err); };
  ((void (*)(id, SEL, id, id))oRP3)(self, s, d, w);
}
static id hNewSamp(id self, SEL s, MTLSamplerDescriptor *sd) {
  id r = ((id (*)(id, SEL, id))oNewSamp)(self, s, sd);
  if (r) [gSamplerDescs setObject:[sd copy] forKey:r];
  return r;
}
static void reset_state(void) {
  gPso = nil;
  for (int i = 0; i < MAXB; ++i) { gVB[i] = gFB[i] = nil; gVBytes[i] = gFBytes[i] = nil; gFTex[i] = nil; gVOff[i] = gFOff[i] = 0; }
  for (int i = 0; i < 16; ++i) gFSamp[i] = nil;
  gHasVp = gHasSc = NO; gCull = 0; gWinding = 0;
}
static id hRE(id self, SEL s, MTLRenderPassDescriptor *d) {
  id e = ((id (*)(id, SEL, id))oRE)(self, s, d);
  reset_state();
  gTarget = d.colorAttachments[0].texture;
  return e;
}
static void hSetPso(id self, SEL s, id p) { gPso = p; ((void (*)(id, SEL, id))oSetPso)(self, s, p); }
static void hSetVB(id self, SEL s, id b, NSUInteger off, NSUInteger i) {
  if (i < MAXB) { gVB[i] = b; gVOff[i] = off; gVBytes[i] = nil; }
  ((void (*)(id, SEL, id, NSUInteger, NSUInteger))oSetVB)(self, s, b, off, i);
}
static void hSetVBO(id self, SEL s, NSUInteger off, NSUInteger i) {
  if (i < MAXB) gVOff[i] = off;
  ((void (*)(id, SEL, NSUInteger, NSUInteger))oSetVBO)(self, s, off, i);
}
static void hSetVBy(id self, SEL s, const void *p, NSUInteger len, NSUInteger i) {
  if (i < MAXB) { gVBytes[i] = [NSData dataWithBytes:p length:len]; gVB[i] = nil; }
  ((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))oSetVBy)(self, s, p, len, i);
}
static void hSetFB(id self, SEL s, id b, NSUInteger off, NSUInteger i) {
  if (i < MAXB) { gFB[i] = b; gFOff[i] = off; gFBytes[i] = nil; }
  ((void (*)(id, SEL, id, NSUInteger, NSUInteger))oSetFB)(self, s, b, off, i);
}
static void hSetFBO(id self, SEL s, NSUInteger off, NSUInteger i) {
  if (i < MAXB) gFOff[i] = off;
  ((void (*)(id, SEL, NSUInteger, NSUInteger))oSetFBO)(self, s, off, i);
}
static void hSetFBy(id self, SEL s, const void *p, NSUInteger len, NSUInteger i) {
  if (i < MAXB) { gFBytes[i] = [NSData dataWithBytes:p length:len]; gFB[i] = nil; }
  ((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))oSetFBy)(self, s, p, len, i);
}
static void hSetFT(id self, SEL s, id t, NSUInteger i) {
  if (i < MAXB) gFTex[i] = t;
  ((void (*)(id, SEL, id, NSUInteger))oSetFT)(self, s, t, i);
}
static void hSetFS(id self, SEL s, id st, NSUInteger i) {
  if (i < 16) gFSamp[i] = st;
  ((void (*)(id, SEL, id, NSUInteger))oSetFS)(self, s, st, i);
}
static void hSetVp(id self, SEL s, MTLViewport v) { gVp = v; gHasVp = YES; ((void (*)(id, SEL, MTLViewport))oSetVp)(self, s, v); }
static void hSetSc(id self, SEL s, MTLScissorRect r) { gSc = r; gHasSc = YES; ((void (*)(id, SEL, MTLScissorRect))oSetSc)(self, s, r); }
static void hCull(id self, SEL s, NSUInteger m) { gCull = m; ((void (*)(id, SEL, NSUInteger))oCull)(self, s, m); }
static void hWind(id self, SEL s, NSUInteger w) { gWinding = w; ((void (*)(id, SEL, NSUInteger))oWind)(self, s, w); }

/* ---- recording ---- */
static NSString *case_name(MTLRenderPipelineDescriptor *d) {
  NSString *v = d.vertexFunction.name, *f = d.fragmentFunction.name;
  if (!v || !f || !gTarget) return nil;
  return [NSString stringWithFormat:@"%@+%@_pf%lu", v, f, (unsigned long)gTarget.pixelFormat];
}
/* bytes of buffer slot i the draw can read: a vertex layout's vertices exactly, else up to 64 KiB */
static NSData *buf_bytes(id<MTLBuffer> b, NSUInteger off, NSUInteger need) {
  const uint8_t *c = [b contents];
  const NSUInteger len = [b length];
  if (!c || off >= len) return nil;
  NSUInteger n = len - off;
  if (need && need < n) n = need;
  if (n > 65536) n = 65536;
  return [NSData dataWithBytes:c + off length:n];
}
static void record(NSUInteger prim, NSUInteger vstart, NSUInteger count, NSUInteger inst, int idx, NSUInteger itype,
                   id<MTLBuffer> ib, NSUInteger ibo) {
  MTLRenderPipelineDescriptor *d = gPso ? [gPsoInfo objectForKey:gPso] : nil;
  NSString *cn = d ? case_name(d) : nil;
  if (!cn) return;
  [gDraws addObject:cn];
  if (gRecs[cn]) return;
  NSMutableDictionary *r = [NSMutableDictionary dictionary];
  r[@"desc"] = d;
  r[@"draw"] = @[ @(prim), @(vstart), @(count), @(inst), @(idx), @(itype) ];
  NSUInteger maxv = vstart + count;
  if (idx) {
    const NSUInteger isz = itype == MTLIndexTypeUInt32 ? 4 : 2;
    const uint8_t *c = [ib contents];
    if (!c || ibo + count * isz > [ib length]) { fprintf(stderr, "%s: index buffer not CPU-visible\n", cn.UTF8String); return; }
    r[@"index"] = [NSData dataWithBytes:c + ibo length:count * isz];
    maxv = 0;
    for (NSUInteger i = 0; i < count; ++i) {
      NSUInteger v = isz == 4 ? ((const uint32_t *)(c + ibo))[i] : ((const uint16_t *)(c + ibo))[i];
      if (v + 1 > maxv) maxv = v + 1;
    }
  }
  NSMutableDictionary *vb = [NSMutableDictionary dictionary], *fb = [NSMutableDictionary dictionary],
                      *ft = [NSMutableDictionary dictionary], *fs = [NSMutableDictionary dictionary];
  for (int i = 0; i < MAXB; ++i) {
    NSUInteger need = 0;
    MTLVertexBufferLayoutDescriptor *lay = d.vertexDescriptor ? d.vertexDescriptor.layouts[i] : nil;
    if (lay && lay.stride) need = lay.stepFunction == MTLVertexStepFunctionPerVertex ? lay.stride * maxv : lay.stride * (inst ? inst : 1);
    if (gVBytes[i]) vb[@(i)] = gVBytes[i];
    else if (gVB[i]) { NSData *x = buf_bytes(gVB[i], gVOff[i], need); if (x) vb[@(i)] = x; }
    if (gFBytes[i]) fb[@(i)] = gFBytes[i];
    else if (gFB[i]) { NSData *x = buf_bytes(gFB[i], gFOff[i], 0); if (x) fb[@(i)] = x; }
    if (gFTex[i]) ft[@(i)] = @[ @([gFTex[i] width]), @([gFTex[i] height]), @([gFTex[i] pixelFormat]), @([gFTex[i] textureType]),
                                 @([gFTex[i] depth]) ];
  }
  for (int i = 0; i < 16; ++i)
    if (gFSamp[i] && [gSamplerDescs objectForKey:gFSamp[i]]) fs[@(i)] = [gSamplerDescs objectForKey:gFSamp[i]];
  r[@"vb"] = vb; r[@"fb"] = fb; r[@"ft"] = ft; r[@"fs"] = fs;
  r[@"target"] = @[ @([gTarget width]), @([gTarget height]), @([gTarget pixelFormat]) ];
  MTLViewport vp = gHasVp ? gVp : (MTLViewport){ 0, 0, (double)[gTarget width], (double)[gTarget height], 0, 1 };
  r[@"vp"] = @[ @(vp.originX), @(vp.originY), @(vp.width), @(vp.height), @(vp.znear), @(vp.zfar) ];
  if (gHasSc) r[@"sc"] = @[ @(gSc.x), @(gSc.y), @(gSc.width), @(gSc.height) ];
  r[@"cull"] = @[ @(gCull), @(gWinding) ];
  gRecs[cn] = r;
  [gOrder addObject:cn];
}
static void hDraw(id self, SEL s, NSUInteger p, NSUInteger vs, NSUInteger vc) {
  record(p, vs, vc, 1, 0, 0, nil, 0);
  ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger))oDraw)(self, s, p, vs, vc);
}
static void hDrawI(id self, SEL s, NSUInteger p, NSUInteger vs, NSUInteger vc, NSUInteger ic) {
  record(p, vs, vc, ic, 0, 0, nil, 0);
  ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, NSUInteger))oDrawI)(self, s, p, vs, vc, ic);
}
static void hDrawIdx(id self, SEL s, NSUInteger p, NSUInteger ic, NSUInteger it, id ib, NSUInteger ibo) {
  record(p, 0, ic, 1, 1, it, ib, ibo);
  ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger))oDrawIdx)(self, s, p, ic, it, ib, ibo);
}
static void hDrawIdxI(id self, SEL s, NSUInteger p, NSUInteger ic, NSUInteger it, id ib, NSUInteger ibo, NSUInteger inst) {
  record(p, 0, ic, inst, 1, it, ib, ibo);
  ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger, NSUInteger))oDrawIdxI)(self, s, p, ic, it, ib, ibo, inst);
}
static void swz(Class k, SEL s, IMP n, IMP *o) {
  Method m = class_getInstanceMethod(k, s);
  if (!m) { fprintf(stderr, "no %s on %s\n", sel_getName(s), class_getName(k)); exit(1); }
  *o = method_setImplementation(m, n);
}

/* ---- scenes ---- */
static CGColorRef rgb(double r, double g, double b, double a) { return CGColorCreateGenericRGB(r, g, b, a); }
static id filter(NSString *type) {
  return ((id (*)(id, SEL, id))objc_msgSend)(NSClassFromString(@"CAFilter"), NSSelectorFromString(@"filterWithType:"), type);
}
static CGImageRef image(int w, int h, int seed) {
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGContextRef c = CGBitmapContextCreate(NULL, w, h, 8, w * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedFirst);
  CGContextSetRGBFillColor(c, 0.9, 0.2 + 0.1 * seed, 0.3, 1); CGContextFillRect(c, CGRectMake(0, 0, w, h));
  CGContextSetRGBFillColor(c, 0.1, 0.4, 1, 0.6); CGContextFillEllipseInRect(c, CGRectMake(w / 8, h / 8, w * 3 / 4, h * 3 / 4));
  CGImageRef img = CGBitmapContextCreateImage(c);
  CGContextRelease(c); CGColorSpaceRelease(cs);
  return img;
}
static CALayer *layer(CGRect r, CGColorRef bg) { CALayer *l = [CALayer layer]; l.frame = r; l.backgroundColor = bg; return l; }
static void scene(id<MTLDevice> dev, id<MTLCommandQueue> q, MTLPixelFormat pf, int which) {
  const int W = 320, H = 240;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:W height:H mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  td.storageMode = MTLStorageModePrivate;
  CARenderer *r = [CARenderer rendererWithMTLTexture:[dev newTextureWithDescriptor:td] options:@{ kCARendererMetalCommandQueue: q }];
  CALayer *root = layer(CGRectMake(0, 0, W, H), rgb(0.2, 0.3, 0.4, 1));
  switch (which) {
  case 0: {   /* colours, rounded corners, borders, shadows, opacity */
    CALayer *a = layer(CGRectMake(10, 10, 100, 80), rgb(1, 0, 0, 0.7));
    a.cornerRadius = 12; a.borderWidth = 2; a.borderColor = rgb(0, 1, 0, 1);
    a.shadowOpacity = 0.5; a.shadowRadius = 6; a.shadowOffset = CGSizeMake(3, -3);
    [root addSublayer:a];
    CALayer *b = layer(CGRectMake(130, 30, 120, 90), rgb(0.1, 0.8, 0.3, 1)); b.opacity = 0.5; [root addSublayer:b];
    CALayer *c = layer(CGRectMake(40, 120, 200, 100), rgb(1, 1, 1, 0.3)); c.cornerRadius = 40; c.cornerCurve = kCACornerCurveContinuous; [root addSublayer:c];
    break;
  }
  case 1: {   /* images: plain, opacity, rounded + masked, contentsRect, mask layer */
    CGImageRef img = image(64, 64, 0), img2 = image(48, 32, 3);
    CALayer *a = layer(CGRectMake(10, 10, 100, 100), NULL); a.contents = (__bridge id)img; [root addSublayer:a];
    CALayer *b = layer(CGRectMake(120, 20, 100, 100), NULL); b.contents = (__bridge id)img; b.opacity = 0.8;
    b.cornerRadius = 20; b.masksToBounds = YES; [root addSublayer:b];
    CALayer *c = layer(CGRectMake(230, 20, 80, 120), NULL); c.contents = (__bridge id)img2; c.contentsRect = CGRectMake(0.25, 0.25, 0.5, 0.5);
    c.contentsGravity = kCAGravityResizeAspectFill; c.minificationFilter = kCAFilterTrilinear; [root addSublayer:c];
    CALayer *d = layer(CGRectMake(20, 130, 140, 100), NULL); d.contents = (__bridge id)img2;
    CALayer *m = layer(d.bounds, NULL); m.contents = (__bridge id)img; d.mask = m; [root addSublayer:d];
    CALayer *e = layer(CGRectMake(180, 140, 120, 90), NULL); e.contents = (__bridge id)img;
    [e setValue:(__bridge id)rgb(0.5, 1, 0.5, 1) forKey:@"contentsMultiplyColor"]; [root addSublayer:e];
    break;
  }
  case 2: {   /* gradients and text */
    CAGradientLayer *g = [CAGradientLayer layer]; g.frame = CGRectMake(10, 10, 140, 100);
    g.colors = @[ (__bridge_transfer id)rgb(1, 1, 0, 1), (__bridge_transfer id)rgb(0, 0, 1, 0.5) ]; [root addSublayer:g];
    CAGradientLayer *rg = [CAGradientLayer layer]; rg.frame = CGRectMake(160, 10, 140, 100); rg.type = kCAGradientLayerRadial;
    rg.colors = @[ (__bridge_transfer id)rgb(1, 0, 1, 1), (__bridge_transfer id)rgb(0, 1, 1, 0.2) ];
    rg.startPoint = CGPointMake(0.5, 0.5); rg.endPoint = CGPointMake(1, 1); [root addSublayer:rg];
    CATextLayer *t = [CATextLayer layer]; t.frame = CGRectMake(10, 130, 300, 50); t.string = @"Malum on V3D";
    t.fontSize = 28; t.foregroundColor = rgb(1, 1, 1, 1); [root addSublayer:t];
    CATextLayer *t2 = [CATextLayer layer]; t2.frame = CGRectMake(10, 180, 300, 40); t2.string = @"subpixel text";
    t2.fontSize = 18; t2.foregroundColor = rgb(0, 0, 0, 1); t2.backgroundColor = rgb(1, 1, 1, 1); [root addSublayer:t2];
    break;
  }
  case 3: {   /* compositing filters (blend modes) and colour filters */
    NSArray *modes = @[ @"multiplyBlendMode", @"screenBlendMode", @"overlayBlendMode", @"plusL", @"plusD", @"sourceAtop",
                        @"darkenBlendMode", @"lightenBlendMode", @"colorDodgeBlendMode", @"differenceBlendMode" ];
    CGImageRef img = image(32, 32, 1);
    for (NSUInteger i = 0; i < modes.count; ++i) {
      CALayer *l = layer(CGRectMake(10 + (i % 5) * 60, 10 + (i / 5) * 60, 50, 50), rgb(0.3 + 0.07 * i, 0.6, 0.2, 0.8));
      if (i & 1) l.contents = (__bridge id)img;
      l.compositingFilter = filter(modes[i]);
      [root addSublayer:l];
    }
    CALayer *cm = layer(CGRectMake(10, 140, 140, 90), NULL); cm.contents = (__bridge id)img;
    id f = filter(@"colorMatrix");
    struct CAColorMatrix { float m[20]; } m = { { 0.5, 0.2, 0.1, 0, 0.05, 0.1, 0.7, 0.1, 0, 0, 0.2, 0.1, 0.6, 0, 0.1, 0, 0, 0, 1, 0 } };
    [f setValue:[NSValue valueWithBytes:&m objCType:@encode(struct CAColorMatrix)] forKey:@"inputColorMatrix"];
    cm.filters = @[ f ]; [root addSublayer:cm];
    CALayer *vb = layer(CGRectMake(170, 140, 140, 90), rgb(0.9, 0.9, 0.9, 0.6));
    vb.compositingFilter = filter(@"vibrantDark"); [root addSublayer:vb];
    break;
  }
  case 4: {   /* backdrop blur (material) and a blurred layer */
    CALayer *a = layer(CGRectMake(0, 0, W / 2, H), rgb(1, 0.5, 0, 1)); [root addSublayer:a];
    CALayer *bd = [NSClassFromString(@"CABackdropLayer") layer]; bd.frame = CGRectMake(60, 40, 200, 160);
    id f = filter(@"gaussianBlur"); [f setValue:@12 forKey:@"inputRadius"]; bd.filters = @[ f ];
    [root addSublayer:bd];
    CALayer *b = layer(CGRectMake(20, 180, 100, 50), rgb(0, 0, 1, 1));
    id f2 = filter(@"gaussianBlur"); [f2 setValue:@4 forKey:@"inputRadius"]; b.filters = @[ f2 ]; [root addSublayer:b];
    break;
  }
  }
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
/* ---- replay on this Mac's GPU ---- */
static NSString *hex(const void *p, NSUInteger n) {
  NSMutableString *s = [NSMutableString string];
  for (NSUInteger i = 0; i < n; ++i) [s appendFormat:@"%02x", ((const uint8_t *)p)[i]];
  return s;
}
static NSDictionary<NSString *, NSDictionary *> *gPi;   /* Pi fragment variant -> index -> value */
static NSArray<NSDictionary *> *gPiList;                /* every Pi pipeline (qcrp_pi_constants.txt) */
static NSString *pi_name(NSString *spec) {
  /* the Pi's WindowServer specialises without the attachment count in the name ("A2"/"A3") */
  NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:@"A[0-9]" options:0 error:nil];
  return [re stringByReplacingMatchesInString:spec options:0 range:NSMakeRange(0, spec.length) withTemplate:@""];
}
/* the Pi's values for a fragment variant, typed by the library function's declarations */
static NSArray *pi_values(id<MTLFunction> base, NSDictionary *pv) {
  NSMutableArray *out = [NSMutableArray array];
  NSDictionary *decl = base.functionConstantsDictionary;
  for (NSString *nm in [decl.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
    MTLFunctionConstant *c = decl[nm];
    NSNumber *v = pv[@(c.index)];
    if (!v) continue;
    uint32_t w = v.unsignedIntValue;
    const unsigned n = qcrp_dt_size((unsigned)c.type);
    uint8_t b[16] = { 0 };
    memcpy(b, &w, n < 4 ? n : 4);
    [out addObject:@[ nm, @(c.type), [NSData dataWithBytes:b length:n] ]];
  }
  return out;
}
/* the constants a captured fragment variant gets on the Pi: the Pi's logged values for it if
 * there are any, else Core Animation's with one colour attachment and no memoryless ones */
static NSArray *pi_constants(id<MTLFunction> base, NSString *spec, NSArray *mac, NSString **how) {
  NSDictionary *pv = gPi[pi_name(spec)];
  if (pv) { *how = @"pi"; return pi_values(base, pv); }
  *how = @"mac";
  NSMutableArray *out = [NSMutableArray array];
  for (NSArray *c in mac) {
    NSString *nm = [c[0] isKindOfClass:[NSString class]] ? c[0] : nil;
    if ([nm isEqual:@"fc_attachment_count"]) { uint8_t one = 1; [out addObject:@[ c[0], c[1], [NSData dataWithBytes:&one length:1] ]]; }
    else if ([nm hasPrefix:@"fc_memoryless_index"] || [nm hasPrefix:@"fc_has_attachment_"]) {
      uint8_t z[16] = { 0 }; [out addObject:@[ c[0], c[1], [NSData dataWithBytes:z length:((NSData *)c[2]).length] ]];
    } else [out addObject:c];
  }
  return out;
}
static int mac_value(NSArray *consts, NSString *name) {
  for (NSArray *c in consts)
    if ([c[0] isEqual:name]) return ((const uint8_t *)((NSData *)c[2]).bytes)[0];
  return -1;
}
static id<MTLFunction> make_fn(id<MTLLibrary> qc, NSString *base, NSString *spec, NSArray *consts, NSMutableString *txt,
                               const char *tag, NSMutableSet *bcs) {
  MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
  [txt appendFormat:@"%s %@ %@\n", tag, base, spec];
  for (NSArray *c in consts) {
    NSData *v = c[2];
    if ([c[0] isKindOfClass:[NSString class]]) {
      [cv setConstantValue:v.bytes type:(MTLDataType)[c[1] unsignedIntegerValue] withName:c[0]];
      [txt appendFormat:@"%sconst %@ %@ %@\n", tag, c[0], c[1], hex(v.bytes, v.length)];
    } else {
      [cv setConstantValue:v.bytes type:(MTLDataType)[c[1] unsignedIntegerValue] atIndex:[c[0] unsignedIntegerValue]];
      [txt appendFormat:@"%siconst %@ %@ %@\n", tag, c[0], c[1], hex(v.bytes, v.length)];
    }
  }
  if (![bcs containsObject:base]) {
    NSData *bc = [(id)[qc newFunctionWithName:base] performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc.length) { fprintf(stderr, "no AIR for %s\n", base.UTF8String); return nil; }
    [bc writeToFile:[base stringByAppendingString:@".bc"] atomically:NO];
    [bcs addObject:base];
  }
  MTLFunctionDescriptor *fd = [MTLFunctionDescriptor new];
  fd.name = base; fd.specializedName = spec; fd.constantValues = cv;
  NSError *e = nil;
  id<MTLFunction> f = [qc newFunctionWithDescriptor:fd error:&e];
  if (!f) fprintf(stderr, "%s: %s\n", spec.UTF8String, e.description.UTF8String);
  return f;
}
/* a 2D texture, or a 3D one of 'depth' slices (the pattern continues through the slices: rows h..) */
static id<MTLTexture> pattern_tex(id<MTLDevice> dev, NSUInteger w, NSUInteger h, NSUInteger depth, BOOL is3d, MTLPixelFormat pf,
                                  unsigned slot, MTLTextureUsage u) {
  const unsigned bpp = qcrp_bpp((unsigned)pf);
  if (!bpp) return nil;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:w height:h mipmapped:NO];
  if (is3d) { td.textureType = MTLTextureType3D; td.depth = depth; }
  td.usage = u; td.storageMode = MTLStorageModeShared;
  id<MTLTexture> t = [dev newTextureWithDescriptor:td];
  NSMutableData *px = [NSMutableData dataWithLength:w * h * depth * bpp];
  qcrp_pattern(px.mutableBytes, (unsigned)w, (unsigned)(h * depth), (unsigned)(w * bpp), (unsigned)pf, slot);
  [t replaceRegion:MTLRegionMake3D(0, 0, 0, w, h, depth) mipmapLevel:0 slice:0 withBytes:px.bytes bytesPerRow:w * bpp bytesPerImage:w * h * bpp];
  return t;
}

/* One replay: the carrier draw 'r' (a recorded Core Animation draw: vertex function, vertex
 * buffers, viewport, scissor, textures, samplers, fragment buffers) with fragment function
 * 'fbase' specialised as 'fspec' with 'fconsts', drawn into a target of 'pf' with colour state
 * 'color' (nil: the recorded pipeline's). Bindings the fragment function uses that the carrier
 * does not provide (Apple's binding reflection) get generated contents: buffers of half values
 * in [0.25, 0.75) (as float words: finite and small), 64x64 BGRA8 2D / 8x8x8 3D textures,
 * linear clamp-to-edge samplers. Writes <out>.txt / .vb / .fb / .ix / .ref. 0 + why on failure. */
static int run_case(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> qc, NSString *out, NSDictionary *r, NSString *fbase,
                    NSString *fspec, NSArray *fconsts, NSString *how, NSDictionary *color, NSMutableSet *bcs, NSString **why) {
  MTLRenderPipelineDescriptor *d = r[@"desc"];
  NSString *vs = d.vertexFunction.name;
  NSArray *vinfo = gFns[vs] ? gFns[vs] : @[ vs, @[] ];
  NSMutableString *txt = [NSMutableString string];
  [txt appendFormat:@"case %@ constants %@\n", fspec, how];
  id<MTLFunction> vf = make_fn(qc, vinfo[0], vs, vinfo[1], txt, "v", bcs);
  id<MTLFunction> ff = make_fn(qc, fbase, fspec, fconsts, txt, "f", bcs);
  if (!vf || !ff) { *why = @"function not made"; return 0; }
  MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
  rd.vertexFunction = vf; rd.fragmentFunction = ff;
  rd.vertexDescriptor = d.vertexDescriptor;
  MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[0], *ra = rd.colorAttachments[0];
  if (color) {
    NSArray *b = color[@"blend"];
    ra.pixelFormat = (MTLPixelFormat)[color[@"pf"] unsignedIntegerValue];
    ra.blendingEnabled = [b[0] boolValue];
    ra.sourceRGBBlendFactor = [b[1] unsignedIntegerValue]; ra.destinationRGBBlendFactor = [b[2] unsignedIntegerValue];
    ra.rgbBlendOperation = [b[3] unsignedIntegerValue]; ra.sourceAlphaBlendFactor = [b[4] unsignedIntegerValue];
    ra.destinationAlphaBlendFactor = [b[5] unsignedIntegerValue]; ra.alphaBlendOperation = [b[6] unsignedIntegerValue];
    ra.writeMask = [color[@"wm"] unsignedIntegerValue];
  } else {
    ra.pixelFormat = ca.pixelFormat; ra.blendingEnabled = ca.blendingEnabled; ra.writeMask = ca.writeMask;
    ra.sourceRGBBlendFactor = ca.sourceRGBBlendFactor; ra.destinationRGBBlendFactor = ca.destinationRGBBlendFactor;
    ra.rgbBlendOperation = ca.rgbBlendOperation; ra.sourceAlphaBlendFactor = ca.sourceAlphaBlendFactor;
    ra.destinationAlphaBlendFactor = ca.destinationAlphaBlendFactor; ra.alphaBlendOperation = ca.alphaBlendOperation;
  }
  [txt appendFormat:@"color %lu %d %lu %lu %lu %lu %lu %lu %lu\n", (unsigned long)ra.pixelFormat, ra.blendingEnabled ? 1 : 0,
                    (unsigned long)ra.sourceRGBBlendFactor, (unsigned long)ra.destinationRGBBlendFactor, (unsigned long)ra.rgbBlendOperation,
                    (unsigned long)ra.sourceAlphaBlendFactor, (unsigned long)ra.destinationAlphaBlendFactor,
                    (unsigned long)ra.alphaBlendOperation, (unsigned long)ra.writeMask];
  for (int i = 0; i < 31 && d.vertexDescriptor; ++i) {
    MTLVertexAttributeDescriptor *a = d.vertexDescriptor.attributes[i];
    if (a.format) [txt appendFormat:@"attr %d %lu %lu %lu\n", i, (unsigned long)a.format, (unsigned long)a.offset, (unsigned long)a.bufferIndex];
    MTLVertexBufferLayoutDescriptor *l = d.vertexDescriptor.layouts[i];
    if (l.stride) [txt appendFormat:@"layout %d %lu %lu %lu\n", i, (unsigned long)l.stride, (unsigned long)l.stepFunction, (unsigned long)l.stepRate];
  }
  NSError *e = nil;
  MTLRenderPipelineReflection *refl = nil;
  id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:rd options:MTLPipelineOptionBindingInfo reflection:&refl error:&e];
  if (!ps) { *why = [NSString stringWithFormat:@"pipeline: %@", e.localizedDescription]; return 0; }
  NSArray *tg = r[@"target"];
  const NSUInteger W = [tg[0] unsignedIntegerValue], H = [tg[1] unsignedIntegerValue];
  const MTLPixelFormat tpf = ra.pixelFormat;
  id<MTLTexture> rt = pattern_tex(dev, W, H, 1, NO, tpf, QCRP_TARGET_SLOT, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
  if (!rt) { *why = [NSString stringWithFormat:@"target format %lu not handled", (unsigned long)tpf]; return 0; }
  /* a blend function that unpremultiplies the destination it reads gets valid premultiplied
   * destinations (qcrp_pattern_premul, 2z15) */
  const BOOL premul = mac_value(fconsts, @"fc_framebuffer_fetch") == 1 &&
                      qcrp_blend_unpremultiplies_dst(mac_value(fconsts, @"fc_blend_function"));
  if (premul) {
    const unsigned tbpp = qcrp_bpp((unsigned)tpf);
    NSMutableData *pp = [NSMutableData dataWithLength:W * H * tbpp];
    qcrp_pattern_premul(pp.mutableBytes, (unsigned)W, (unsigned)H, (unsigned)(W * tbpp), (unsigned)tpf, QCRP_TARGET_SLOT);
    [rt replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:pp.bytes bytesPerRow:W * tbpp];
    [txt appendString:@"target_premul\n"];
  }
  [txt appendFormat:@"target %lu %lu %lu\n", (unsigned long)W, (unsigned long)H, (unsigned long)tpf];
  NSMutableDictionary *fb = [r[@"fb"] mutableCopy], *ft = [r[@"ft"] mutableCopy], *fsm = [r[@"fs"] mutableCopy];
  for (id<MTLBinding> b in refl.vertexBindings) {
    if (!b.used) continue;
    if (b.type == MTLBindingTypeBuffer && !r[@"vb"][@(b.index)]) { *why = [NSString stringWithFormat:@"vertex buffer %lu not bound by the carrier", (unsigned long)b.index]; return 0; }
    if (b.type == MTLBindingTypeTexture || b.type == MTLBindingTypeSampler) { *why = @"vertex textures"; return 0; }
  }
  /* only what the fragment function reads: Core Animation also leaves dummies bound (a 1x1x1
   * 3D texture at 12) that the variant never samples */
  NSMutableSet *usedTex = [NSMutableSet set], *usedBuf = [NSMutableSet set], *usedSmp = [NSMutableSet set];
  for (id<MTLBinding> b in refl.fragmentBindings) {
    if (!b.used) continue;
    if (b.type == MTLBindingTypeTexture) [usedTex addObject:@(b.index)];
    else if (b.type == MTLBindingTypeBuffer) [usedBuf addObject:@(b.index)];
    else if (b.type == MTLBindingTypeSampler) [usedSmp addObject:@(b.index)];
  }
  for (NSNumber *i in ft.allKeys) if (![usedTex containsObject:i]) [ft removeObjectForKey:i];
  for (NSNumber *i in fb.allKeys) if (![usedBuf containsObject:i]) [fb removeObjectForKey:i];
  for (NSNumber *i in fsm.allKeys) if (![usedSmp containsObject:i]) [fsm removeObjectForKey:i];
  int generated = 0;
  for (id<MTLBinding> b in refl.fragmentBindings) {
    if (!b.used) continue;
    NSNumber *ix = @(b.index);
    if (b.type == MTLBindingTypeBuffer && !fb[ix]) {
      NSUInteger n = ((id<MTLBufferBinding>)b).bufferDataSize;
      n = n < 256 ? 4096 : (n + 255) & ~(NSUInteger)255;
      NSMutableData *u = [NSMutableData dataWithLength:n];
      qcrp_uniforms(u.mutableBytes, (unsigned)n, (unsigned)b.index);
      fb[ix] = u; ++generated;
    } else if (b.type == MTLBindingTypeTexture && !ft[ix]) {
      const MTLTextureType ty = ((id<MTLTextureBinding>)b).textureType;
      if (ty == MTLTextureType2D) ft[ix] = @[ @64, @64, @80, @(MTLTextureType2D), @1 ];
      else if (ty == MTLTextureType3D) ft[ix] = @[ @8, @8, @80, @(MTLTextureType3D), @8 ];
      else { *why = [NSString stringWithFormat:@"fragment texture %@ of type %lu", ix, (unsigned long)ty]; return 0; }
      ++generated;
    } else if (b.type == MTLBindingTypeSampler && !fsm[ix]) {
      MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
      sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
      fsm[ix] = sd; ++generated;
    }
  }
  NSMutableDictionary *texs = [NSMutableDictionary dictionary];
  for (NSNumber *i in [ft.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
    NSArray *t = ft[i];
    const NSUInteger ty = [t[3] unsignedIntegerValue];
    if (ty != MTLTextureType2D && ty != MTLTextureType3D) { *why = [NSString stringWithFormat:@"texture %@ of type %lu", i, (unsigned long)ty]; return 0; }
    const NSUInteger depth = ty == MTLTextureType3D ? [t[4] unsignedIntegerValue] : 1;
    id<MTLTexture> tx = pattern_tex(dev, [t[0] unsignedIntegerValue], [t[1] unsignedIntegerValue], depth, ty == MTLTextureType3D,
                                    (MTLPixelFormat)[t[2] unsignedIntegerValue], i.unsignedIntValue, MTLTextureUsageShaderRead);
    if (!tx) { *why = [NSString stringWithFormat:@"texture %@ pixel format %@ not handled", i, t[2]]; return 0; }
    texs[i] = tx;
    [txt appendFormat:@"ftex %@ %@ %@ %@ %lu %lu\n", i, t[0], t[1], t[2], (unsigned long)ty, (unsigned long)depth];
  }
  MTLRenderPassDescriptor *pd = [MTLRenderPassDescriptor renderPassDescriptor];
  pd.colorAttachments[0].texture = rt; pd.colorAttachments[0].loadAction = MTLLoadActionLoad;
  pd.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pd];
  [re setRenderPipelineState:ps];
  NSArray *vp = r[@"vp"];
  MTLViewport v = { [vp[0] doubleValue], [vp[1] doubleValue], [vp[2] doubleValue], [vp[3] doubleValue], [vp[4] doubleValue], [vp[5] doubleValue] };
  [re setViewport:v];
  [txt appendFormat:@"viewport %.9g %.9g %.9g %.9g %.9g %.9g\n", v.originX, v.originY, v.width, v.height, v.znear, v.zfar];
  if (r[@"sc"]) {
    NSArray *s = r[@"sc"];
    MTLScissorRect sr = { [s[0] unsignedIntegerValue], [s[1] unsignedIntegerValue], [s[2] unsignedIntegerValue], [s[3] unsignedIntegerValue] };
    [re setScissorRect:sr];
    [txt appendFormat:@"scissor %lu %lu %lu %lu\n", (unsigned long)sr.x, (unsigned long)sr.y, (unsigned long)sr.width, (unsigned long)sr.height];
  }
  NSArray *cw = r[@"cull"];
  [re setCullMode:(MTLCullMode)[cw[0] unsignedIntegerValue]];
  [re setFrontFacingWinding:(MTLWinding)[cw[1] unsignedIntegerValue]];
  [txt appendFormat:@"cull %@ %@\n", cw[0], cw[1]];
  for (int st = 0; st < 2; ++st) {
    NSDictionary *bufs = st ? fb : r[@"vb"];
    for (NSNumber *i in [bufs.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
      NSData *dd = bufs[i];
      [dd writeToFile:[NSString stringWithFormat:@"%@.%s%@", out, st ? "fb" : "vb", i] atomically:NO];
      [txt appendFormat:@"%s %@ %lu\n", st ? "fbuf" : "vbuf", i, (unsigned long)dd.length];
      id<MTLBuffer> b = [dev newBufferWithBytes:dd.bytes length:dd.length options:MTLResourceStorageModeShared];
      if (st) [re setFragmentBuffer:b offset:0 atIndex:i.unsignedIntegerValue];
      else [re setVertexBuffer:b offset:0 atIndex:i.unsignedIntegerValue];
    }
  }
  for (NSNumber *i in texs) [re setFragmentTexture:texs[i] atIndex:i.unsignedIntegerValue];
  for (NSNumber *i in [fsm.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
    MTLSamplerDescriptor *sd = fsm[i];
    [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:i.unsignedIntegerValue];
    [txt appendFormat:@"fsamp %@ %lu %lu %lu %lu %lu %d %lu %lu\n", i, (unsigned long)sd.minFilter, (unsigned long)sd.magFilter,
                      (unsigned long)sd.mipFilter, (unsigned long)sd.sAddressMode, (unsigned long)sd.tAddressMode,
                      sd.normalizedCoordinates ? 1 : 0, (unsigned long)sd.borderColor, (unsigned long)sd.rAddressMode];
  }
  NSArray *dr = r[@"draw"];
  const NSUInteger prim = [dr[0] unsignedIntegerValue], vstart = [dr[1] unsignedIntegerValue], cnt = [dr[2] unsignedIntegerValue],
                   inst = [dr[3] unsignedIntegerValue], itype = [dr[5] unsignedIntegerValue];
  if ([dr[4] intValue]) {
    NSData *ix = r[@"index"];
    [ix writeToFile:[out stringByAppendingString:@".ix"] atomically:NO];
    id<MTLBuffer> ib = [dev newBufferWithBytes:ix.bytes length:ix.length options:MTLResourceStorageModeShared];
    [re drawIndexedPrimitives:(MTLPrimitiveType)prim indexCount:cnt indexType:(MTLIndexType)itype indexBuffer:ib indexBufferOffset:0 instanceCount:inst];
    [txt appendFormat:@"drawindexed %lu %lu %lu %lu\n", (unsigned long)prim, (unsigned long)cnt, (unsigned long)itype, (unsigned long)inst];
  } else {
    [re drawPrimitives:(MTLPrimitiveType)prim vertexStart:vstart vertexCount:cnt instanceCount:inst];
    [txt appendFormat:@"draw %lu %lu %lu %lu\n", (unsigned long)prim, (unsigned long)vstart, (unsigned long)cnt, (unsigned long)inst];
  }
  [re endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.error) { *why = cb.error.localizedDescription; return 0; }
  const unsigned bpp = qcrp_bpp((unsigned)tpf);
  NSMutableData *px = [NSMutableData dataWithLength:W * H * bpp];
  [rt getBytes:px.mutableBytes bytesPerRow:W * bpp fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
  [px writeToFile:[out stringByAppendingString:@".ref"] atomically:NO];
  /* pixels the draw changed: a replay that draws nothing proves nothing */
  NSMutableData *before = [NSMutableData dataWithLength:W * H * bpp];
  if (premul)
    qcrp_pattern_premul(before.mutableBytes, (unsigned)W, (unsigned)H, (unsigned)(W * bpp), (unsigned)tpf, QCRP_TARGET_SLOT);
  else
    qcrp_pattern(before.mutableBytes, (unsigned)W, (unsigned)H, (unsigned)(W * bpp), (unsigned)tpf, QCRP_TARGET_SLOT);
  NSUInteger changed = 0;
  for (NSUInteger p = 0; p < W * H; ++p) changed += memcmp((uint8_t *)px.bytes + p * bpp, (uint8_t *)before.bytes + p * bpp, bpp) != 0;
  [txt appendFormat:@"changed %lu\n", (unsigned long)changed];
  [txt writeToFile:[out stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("%s: %s + %s (%s constants%s), %lu pixels drawn\n", out.UTF8String, [vinfo[0] UTF8String], fbase.UTF8String,
         how.UTF8String, generated ? [NSString stringWithFormat:@", %d generated bindings", generated].UTF8String : "",
         (unsigned long)changed);
  return 1;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    setbuf(stdout, NULL);
    if (argc != 2) { fprintf(stderr, "usage: qcrp_capture <qcrp_pi_constants.txt>\n"); return 2; }
    NSMutableDictionary *pi = [NSMutableDictionary dictionary];
    NSMutableArray *piList = [NSMutableArray array];
    NSString *pt = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:nil];
    for (NSString *line in [pt componentsSeparatedByString:@"\n"]) {
      if (!line.length || [line hasPrefix:@"#"]) continue;
      NSArray *w = [line componentsSeparatedByString:@" "];
      if (w.count < 11) continue;
      NSMutableDictionary *v = [NSMutableDictionary dictionary];
      for (NSUInteger i = 11; i < w.count; ++i) {
        NSArray *kv = [w[i] componentsSeparatedByString:@"="];
        if (kv.count == 2) v[@([kv[0] intValue])] = @((uint32_t)[kv[1] longLongValue]);
      }
      pi[w[0]] = v;
      [piList addObject:@{ @"ff": w[0], @"vf": w[1], @"pf": @([w[2] integerValue]),
                           @"blend": @[ @([w[3] integerValue]), @([w[4] integerValue]), @([w[5] integerValue]), @([w[6] integerValue]),
                                        @([w[7] integerValue]), @([w[8] integerValue]), @([w[9] integerValue]) ],
                           @"wm": @([w[10] integerValue]), @"fc": v }];
    }
    gPi = pi; gPiList = piList;
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> q = [dev newCommandQueue];
    gFns = [NSMutableDictionary dictionary]; gRecs = [NSMutableDictionary dictionary]; gOrder = [NSMutableArray array];
    gDraws = [NSCountedSet new];
    gPsoInfo = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsObjectPointerPersonality | NSPointerFunctionsWeakMemory
                                     valueOptions:NSPointerFunctionsStrongMemory];
    gSamplerDescs = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsObjectPointerPersonality | NSPointerFunctionsWeakMemory
                                          valueOptions:NSPointerFunctionsStrongMemory];
    NSError *e = nil;
    id<MTLLibrary> qc = [dev newLibraryWithURL:[NSURL fileURLWithPath:@"/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib"] error:&e];
    if (!qc) { fprintf(stderr, "QuartzCore metallib: %s\n", e.description.UTF8String); return 1; }
    swz([qc class], @selector(newFunctionWithDescriptor:error:), (IMP)hNFD, &oNFD);
    swz([dev class], @selector(newRenderPipelineStateWithDescriptor:error:), (IMP)hRP1, &oRP1);
    swz([dev class], @selector(newRenderPipelineStateWithDescriptor:options:reflection:error:), (IMP)hRP2, &oRP2);
    swz([dev class], @selector(newRenderPipelineStateWithDescriptor:completionHandler:), (IMP)hRP3, &oRP3);
    swz([dev class], @selector(newSamplerStateWithDescriptor:), (IMP)hNewSamp, &oNewSamp);
    MTLTextureDescriptor *ptd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:8 height:8 mipmapped:NO];
    ptd.usage = MTLTextureUsageRenderTarget;
    MTLRenderPassDescriptor *ppd = [MTLRenderPassDescriptor renderPassDescriptor];
    ppd.colorAttachments[0].texture = [dev newTextureWithDescriptor:ptd];
    id<MTLCommandBuffer> pcb = [q commandBuffer];
    Class cbc = [pcb class];
    id<MTLRenderCommandEncoder> probe = [pcb renderCommandEncoderWithDescriptor:ppd];
    Class ec = [probe class];
    [probe endEncoding];
    swz(cbc, @selector(renderCommandEncoderWithDescriptor:), (IMP)hRE, &oRE);
    swz(ec, @selector(setRenderPipelineState:), (IMP)hSetPso, &oSetPso);
    swz(ec, @selector(setVertexBuffer:offset:atIndex:), (IMP)hSetVB, &oSetVB);
    swz(ec, @selector(setVertexBufferOffset:atIndex:), (IMP)hSetVBO, &oSetVBO);
    swz(ec, @selector(setVertexBytes:length:atIndex:), (IMP)hSetVBy, &oSetVBy);
    swz(ec, @selector(setFragmentBuffer:offset:atIndex:), (IMP)hSetFB, &oSetFB);
    swz(ec, @selector(setFragmentBufferOffset:atIndex:), (IMP)hSetFBO, &oSetFBO);
    swz(ec, @selector(setFragmentBytes:length:atIndex:), (IMP)hSetFBy, &oSetFBy);
    swz(ec, @selector(setFragmentTexture:atIndex:), (IMP)hSetFT, &oSetFT);
    swz(ec, @selector(setFragmentSamplerState:atIndex:), (IMP)hSetFS, &oSetFS);
    swz(ec, @selector(setViewport:), (IMP)hSetVp, &oSetVp);
    swz(ec, @selector(setScissorRect:), (IMP)hSetSc, &oSetSc);
    swz(ec, @selector(setCullMode:), (IMP)hCull, &oCull);
    swz(ec, @selector(setFrontFacingWinding:), (IMP)hWind, &oWind);
    swz(ec, @selector(drawPrimitives:vertexStart:vertexCount:), (IMP)hDraw, &oDraw);
    swz(ec, @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:), (IMP)hDrawI, &oDrawI);
    swz(ec, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:), (IMP)hDrawIdx, &oDrawIdx);
    swz(ec, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:), (IMP)hDrawIdxI, &oDrawIdxI);
    for (int s = 0; s < 5; ++s) {
      scene(dev, q, MTLPixelFormatBGRA8Unorm, s);
      scene(dev, q, MTLPixelFormatRGBA16Float, s);
    }
    /* replay with the hooks off (the original implementations back) */
    method_setImplementation(class_getInstanceMethod(cbc, @selector(renderCommandEncoderWithDescriptor:)), oRE);
    method_setImplementation(class_getInstanceMethod(ec, @selector(setRenderPipelineState:)), oSetPso);
    method_setImplementation(class_getInstanceMethod(ec, @selector(drawPrimitives:vertexStart:vertexCount:)), oDraw);
    method_setImplementation(class_getInstanceMethod(ec, @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:)), oDrawI);
    method_setImplementation(class_getInstanceMethod(ec, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:)), oDrawIdx);
    method_setImplementation(class_getInstanceMethod(ec, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:)), oDrawIdxI);
    NSMutableSet *bcs = [NSMutableSet set], *covered = [NSMutableSet set];
    NSMutableString *list = [NSMutableString string];
    int ok = 0, fromPi = 0, n = 0;
    /* 1. Core Animation's own draws, each with its pipeline as the Pi makes it */
    for (NSString *cn in gOrder) {
      NSDictionary *r = gRecs[cn];
      MTLRenderPipelineDescriptor *d = r[@"desc"];
      NSString *fs = d.fragmentFunction.name;
      NSArray *finfo = gFns[fs] ? gFns[fs] : @[ fs, @[] ];
      NSString *how = @"plain", *why = nil;
      NSArray *fc = [finfo[1] count] ? pi_constants([qc newFunctionWithName:finfo[0]], fs, finfo[1], &how) : @[];
      if ([how isEqual:@"pi"]) ++fromPi;
      NSString *out = [cn stringByReplacingOccurrencesOfString:@"+" withString:@"__"];
      ++n;
      /* A variant that reads a memoryless attachment (IsrcM1: its image is [[color(1)]] of a
       * memoryless texture; Core Animation gave it fc_memoryless_index0/1 != 0) loses that input
       * with the Pi's constants (no memoryless attachments) and samples the null texture. Apple's
       * GPU does not draw that consistently (measured, fixed_frag_lph_cpf TcimXhfc_IsrcM1 fed
       * color_lin 1 by a trivial vertex function: RGBA16Float unblended gives 0 = the null sample,
       * as the AIR computes, but BGRA8 blended One/OneMinusSourceColor onto 32 gives 255 66 34 255
       * instead of 32; a plain Metal shader sampling a null texture gives 0 either way), so there
       * is no reference to compare with. The Pi's WindowServer never makes such a variant: none
       * of its logged variants (qcrp_pi_constants.txt) reads a memoryless attachment. (The
       * specialised function's -bitcodeData is the library's unspecialised AIR, so this is
       * decided from Core Animation's constants, not by looking for air.get_null_texture.) */
      if ([how isEqual:@"mac"] && (mac_value(finfo[1], @"fc_memoryless_index0") > 0 ||
                                   mac_value(finfo[1], @"fc_memoryless_index1") > 0)) {
        printf("%s: not replayed: reads a memoryless attachment, which the Pi's constants remove (Apple's output for the null "
               "texture it then samples is undefined)\n", out.UTF8String);
        continue;
      }
      if (run_case(dev, q, qc, out, r, finfo[0], pi_name(fs), fc, how, nil, bcs, &why)) {
        ++ok;
        [list appendFormat:@"%@\n", out];
        [covered addObject:[NSString stringWithFormat:@"%@ %@ %@", d.vertexFunction.name, pi_name(fs), r[@"target"][2]]];
      } else printf("%s: not replayed: %s\n", out.UTF8String, why.UTF8String);
    }
    /* 2. every other fixed_frag pipeline the Pi's WindowServer made: its fragment function with
     *    the Pi's constants and colour state, on a recorded draw of the same vertex function whose
     *    fragment function takes the same images and texture coordinates (most alike first) */
    int synth = 0, nosynth = 0;
    id<MTLFunction> fixedFrag = [qc newFunctionWithName:@"fixed_frag_lph_cpf"];
    for (NSDictionary *p in gPiList) {
      NSString *key = [NSString stringWithFormat:@"%@ %@ %@", p[@"vf"], p[@"ff"], p[@"pf"]];
      if ([covered containsObject:key]) continue;
      NSDictionary *pv = p[@"fc"];
      static const int kShape[] = { 32, 51, 52, 53, 54, 3 };
      static NSString *const kShapeName[] = { @"fc_image_count", @"fc_plane_count0", @"fc_plane_count1", @"fc_texcoord_count0",
                                             @"fc_texcoord_count1", @"fc_vertex_layout" };
      NSString *best = nil;
      int bestScore = -1;
      for (NSString *cn in gOrder) {
        MTLRenderPipelineDescriptor *d = gRecs[cn][@"desc"];
        if (![d.vertexFunction.name isEqual:p[@"vf"]]) continue;
        NSArray *mc = gFns[d.fragmentFunction.name][1];
        if (![gFns[d.fragmentFunction.name][0] isEqual:@"fixed_frag_lph_cpf"]) continue;
        int score = 0;
        for (int k = 0; k < 6; ++k) score += mac_value(mc, kShapeName[k]) == (int)[pv[@(kShape[k])] intValue];
        if ([gRecs[cn][@"target"][2] isEqual:p[@"pf"]]) score += 1;
        if (score > bestScore) { bestScore = score; best = cn; }
      }
      NSString *out = [NSString stringWithFormat:@"pi__%@__%@_pf%@", p[@"vf"], p[@"ff"], p[@"pf"]], *why = nil;
      ++n;
      if (!best) { printf("%s: not replayed: no recorded draw of %s\n", out.UTF8String, [p[@"vf"] UTF8String]); ++nosynth; continue; }
      if (bestScore < 6) { printf("%s: not replayed: no recorded draw takes the same images (%s)\n", out.UTF8String, best.UTF8String); ++nosynth; continue; }
      if (run_case(dev, q, qc, out, gRecs[best], @"fixed_frag_lph_cpf", p[@"ff"], pi_values(fixedFrag, pv), @"pi", p, bcs, &why)) {
        ++ok; ++synth;
        [list appendFormat:@"%@\n", out];
      } else printf("%s: not replayed: %s\n", out.UTF8String, why.UTF8String);
    }
    [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
    printf("qcrp_capture: %d of %d replays written: %lu Core Animation pipelines recorded (%d with the Pi's own constants), "
           "%d more of the Pi's pipelines on recorded draws (%d without a matching draw), %lu library functions\n",
           ok, n, (unsigned long)gOrder.count, fromPi, synth, nosynth, (unsigned long)bcs.count);
    return ok >= 16 ? 0 : 1;
  }
}
