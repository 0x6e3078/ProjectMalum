// Run on the build Mac to extract AIR for test_mfcs --rg16.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

int main(void) {
   @autoreleasepool {
      NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
         "vertex float4 seed_vs(uint id [[vertex_id]]) {"
         " return float4(id & 1 ? 1.f : -1.f, id & 2 ? 1.f : -1.f, 0, 1); }"
         "fragment uint2 seed_fs(float4 pos [[position]], texture2d<uint> seeds [[texture(3)]]) {"
         " uint4 v = seeds.read(uint2(pos.xy)); return uint2(v.y + v.z, v.x ^ v.w); }";
      NSError *error = nil;
      id<MTLLibrary> lib = [MTLCreateSystemDefaultDevice() newLibraryWithSource:src options:nil error:&error];
      if (!lib) { NSLog(@"Metal compilation failed %@", error); return 1; }
      for (NSString *name in @[@"seed_vs", @"seed_fs"]) {
         id fn = [lib newFunctionWithName:name];
         NSData *air = [fn performSelector:NSSelectorFromString(@"bitcodeData")];
         if (!air.length || ![air writeToFile:[name stringByAppendingString:@".bc"] atomically:NO]) return 1;
      }
   }
   return 0;
}
