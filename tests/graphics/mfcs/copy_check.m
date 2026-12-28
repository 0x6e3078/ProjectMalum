// copy_check <drivers/v3d71/air2v3d/runtime/mfcs_copy_bytes.metal>: kernel pectin_copy_bytes run on this Mac's GPU the way the
// Metal plug-in runs it for its blit copies (rows of bytes between raster memories, bound at the
// word of the first byte, split into dispatches of at most 65535 threadgroups per dimension)
// writes the same bytes as Apple's blits:
//  - copyFromBuffer:toBuffer: for source / destination offsets 0..6, 64, 4093 x sizes 1..100003, and
//    a 40 MB copy at odd offsets (several dispatches);
//  - copyFromTexture:toTexture:, copyFromBuffer:toTexture:, copyFromTexture:toBuffer: on linear
//    textures (made from buffers, as the plug-in's are raster) of 1, 2, 4, 8 and 16 bytes per pixel,
//    random bits (float NaNs included): the whole backing memory is compared.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static id<MTLComputePipelineState> gPs;
// the plug-in's rv_copy_rows: rows of rowBytes, dispatches of at most 65535 rows and 16 MiB - 1 KiB per row
static void copy_rows(id<MTLCommandBuffer> cb, id<MTLBuffer> dst, NSUInteger dOff, NSUInteger dPitch,
                      id<MTLBuffer> src, NSUInteger sOff, NSUInteger sPitch, NSUInteger rowBytes, NSUInteger rows) {
  const NSUInteger maxRows = 65535, maxBytes = (16u << 20) - 1024;
  id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce setComputePipelineState:gPs];
  for (NSUInteger r0 = 0; r0 < rows; r0 += maxRows)
    for (NSUInteger c0 = 0; c0 < rowBytes; c0 += maxBytes) {
      const NSUInteger nr = rows - r0 < maxRows ? rows - r0 : maxRows;
      const NSUInteger nb = rowBytes - c0 < maxBytes ? rowBytes - c0 : maxBytes;
      const NSUInteger d = dOff + r0 * dPitch + c0, s = sOff + r0 * sPitch + c0;
      const NSUInteger words = (3 + nb + 3) / 4;
      const uint32_t p[8] = { (uint32_t)(d & 3), (uint32_t)(s & 3), (uint32_t)nb, (uint32_t)nr,
                              (uint32_t)dPitch, (uint32_t)sPitch, (uint32_t)words, 0 };
      [ce setBuffer:dst offset:d & ~(NSUInteger)3 atIndex:0];
      [ce setBuffer:src offset:s & ~(NSUInteger)3 atIndex:1];
      [ce setBytes:p length:sizeof(p) atIndex:2];
      [ce dispatchThreads:MTLSizeMake(words, nr, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    }
  [ce endEncoding];
}
static void fill_rand(id<MTLBuffer> b, uint32_t seed) {
  uint8_t *p = (uint8_t *)b.contents;
  for (NSUInteger i = 0; i < b.length; ++i) { seed = seed * 1664525u + 1013904223u; p[i] = (uint8_t)(seed >> 24); }
}
static id<MTLBuffer> clone(id<MTLDevice> d, id<MTLBuffer> b) {
  return [d newBufferWithBytes:b.contents length:b.length options:MTLResourceStorageModeShared];
}
int main(int argc, char **argv) { @autoreleasepool {
  if (argc != 2) { fprintf(stderr, "usage: copy_check <mfcs_copy_bytes.metal>\n"); return 2; }
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [d newCommandQueue]; NSError *e = nil;
  id<MTLLibrary> lib = [d newLibraryWithSource:[NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:nil] options:nil error:&e];
  gPs = lib ? [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"pectin_copy_bytes"] error:&e] : nil;
  if (!gPs) { printf("%s\n", e.description.UTF8String); return 1; }
  int bad = 0, n = 0;
  // buffer to buffer
  static const NSUInteger offs[] = { 0, 1, 2, 3, 4, 5, 6, 64, 4093 };
  static const NSUInteger sizes[] = { 1, 2, 3, 4, 5, 7, 8, 9, 63, 64, 65, 1023, 1024, 4097, 100003 };
  for (unsigned si = 0; si < 9; ++si) for (unsigned di = 0; di < 9; ++di) for (unsigned zi = 0; zi < 15; ++zi) {
    const NSUInteger so = offs[si], dof = offs[di], sz = sizes[zi];
    id<MTLBuffer> src = [d newBufferWithLength:so + sz + 37 options:MTLResourceStorageModeShared];
    id<MTLBuffer> a = [d newBufferWithLength:dof + sz + 41 options:MTLResourceStorageModeShared];
    fill_rand(src, (uint32_t)(si * 1000 + di * 100 + zi)); fill_rand(a, (uint32_t)(7 + zi));
    id<MTLBuffer> b = clone(d, a);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromBuffer:src sourceOffset:so toBuffer:a destinationOffset:dof size:sz]; [be endEncoding];
    copy_rows(cb, b, dof, 0, src, so, 0, sz, 1);
    [cb commit]; [cb waitUntilCompleted]; ++n;
    if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"command buffer failed: %@", cb.error); return 1; }
    if (memcmp(a.contents, b.contents, a.length) && bad++ < 5) printf("buffer copy %lu -> %lu, %lu bytes differs\n", (unsigned long)so, (unsigned long)dof, (unsigned long)sz);
  }
  { // 40 MB at odd offsets: three dispatches per copy
    const NSUInteger sz = (40u << 20) + 3, so = 5, dof = 2;
    id<MTLBuffer> src = [d newBufferWithLength:so + sz + 9 options:MTLResourceStorageModeShared];
    id<MTLBuffer> a = [d newBufferWithLength:dof + sz + 9 options:MTLResourceStorageModeShared];
    fill_rand(src, 99); fill_rand(a, 98);
    id<MTLBuffer> b = clone(d, a);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromBuffer:src sourceOffset:so toBuffer:a destinationOffset:dof size:sz]; [be endEncoding];
    copy_rows(cb, b, dof, 0, src, so, 0, sz, 1);
    [cb commit]; [cb waitUntilCompleted]; ++n;
    if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"command buffer failed: %@", cb.error); return 1; }
    if (memcmp(a.contents, b.contents, a.length) && bad++ < 5) printf("40 MB buffer copy differs\n");
  }
  // textures: linear (buffer-backed) W x H, pitch = the alignment rounded up plus one alignment of padding
  static const struct { MTLPixelFormat pf; NSUInteger bpp; } F[] = {
    { MTLPixelFormatR8Unorm, 1 }, { MTLPixelFormatRG8Unorm, 2 }, { MTLPixelFormatRGBA8Unorm, 4 },
    { MTLPixelFormatRGBA16Float, 8 }, { MTLPixelFormatRGBA32Float, 16 } };
  static const struct { NSUInteger sx, sy, w, h, dx, dy; } R[] = {
    { 3, 2, 17, 11, 5, 7 }, { 0, 0, 37, 21, 0, 0 }, { 36, 20, 1, 1, 0, 0 }, { 1, 0, 3, 21, 33, 0 }, { 0, 5, 37, 1, 0, 19 } };
  const NSUInteger W = 37, H = 21;
  for (unsigned fi = 0; fi < 5; ++fi) for (unsigned ri = 0; ri < 5; ++ri) for (int kind = 0; kind < 3; ++kind) {
    const NSUInteger bpp = F[fi].bpp, al = [d minimumLinearTextureAlignmentForPixelFormat:F[fi].pf];
    const NSUInteger pitch = (W * bpp + al - 1) / al * al + al;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:F[fi].pf width:W height:H mipmapped:NO];
    td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    // kind 0: texture -> texture, 1: buffer -> texture, 2: texture -> buffer (buffers: offset 3 pixels, rows 20 + ri pixels apart)
    const NSUInteger bOff = 3 * bpp, bPitch = (20 + ri) * bpp;
    const NSUInteger rp = R[ri].w * bpp > bPitch ? R[ri].w * bpp : bPitch;   // the buffer's bytes per row
    id<MTLBuffer> srcMem = [d newBufferWithLength:kind == 1 ? bOff + rp * H + 64 : pitch * H options:MTLResourceStorageModeShared];
    id<MTLBuffer> a = [d newBufferWithLength:kind == 2 ? bOff + rp * H + 64 : pitch * H options:MTLResourceStorageModeShared];
    fill_rand(srcMem, fi * 100 + ri * 10 + kind); fill_rand(a, fi * 7 + ri + 1000);
    id<MTLBuffer> b = clone(d, a);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    const MTLSize size = MTLSizeMake(R[ri].w, R[ri].h, 1);
    if (kind == 0) {
      id<MTLTexture> st = [srcMem newTextureWithDescriptor:td offset:0 bytesPerRow:pitch];
      id<MTLTexture> dt = [a newTextureWithDescriptor:td offset:0 bytesPerRow:pitch];
      [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(R[ri].sx, R[ri].sy, 0) sourceSize:size
                toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(R[ri].dx, R[ri].dy, 0)];
      [be endEncoding];
      copy_rows(cb, b, R[ri].dy * pitch + R[ri].dx * bpp, pitch, srcMem, R[ri].sy * pitch + R[ri].sx * bpp, pitch, R[ri].w * bpp, R[ri].h);
    } else if (kind == 1) {
      id<MTLTexture> dt = [a newTextureWithDescriptor:td offset:0 bytesPerRow:pitch];
      [be copyFromBuffer:srcMem sourceOffset:bOff sourceBytesPerRow:rp sourceBytesPerImage:rp * R[ri].h sourceSize:size
               toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(R[ri].dx, R[ri].dy, 0)];
      [be endEncoding];
      copy_rows(cb, b, R[ri].dy * pitch + R[ri].dx * bpp, pitch, srcMem, bOff, rp, R[ri].w * bpp, R[ri].h);
    } else {
      id<MTLTexture> st = [srcMem newTextureWithDescriptor:td offset:0 bytesPerRow:pitch];
      [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(R[ri].sx, R[ri].sy, 0) sourceSize:size
                 toBuffer:a destinationOffset:bOff destinationBytesPerRow:rp destinationBytesPerImage:rp * R[ri].h];
      [be endEncoding];
      copy_rows(cb, b, bOff, rp, srcMem, R[ri].sy * pitch + R[ri].sx * bpp, pitch, R[ri].w * bpp, R[ri].h);
    }
    [cb commit]; [cb waitUntilCompleted]; ++n;
    if (cb.status != MTLCommandBufferStatusCompleted) { printf("command buffer failed: %s\n", cb.error.description.UTF8String); return 1; }
    if (memcmp(a.contents, b.contents, a.length) && bad++ < 5)
      printf("%s copy, %lu bytes per pixel, region %u differs\n", kind == 0 ? "texture->texture" : kind == 1 ? "buffer->texture" : "texture->buffer",
             (unsigned long)bpp, ri);
  }
  printf("copy_check: pectin_copy_bytes %s Apple's blit copies (%d of %d copies differ)\n", bad ? "DIFFERS FROM" : "writes the same bytes as", bad, n);
  return bad != 0;
}}
