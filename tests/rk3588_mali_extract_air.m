/* SPDX-License-Identifier: MIT */
/* Compiles a Metal source on the Mac and writes the AIR of its functions: <source> {<function> <file>}... */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
@interface NSObject (MalumBitcode)
- (NSData *)bitcodeData;
@end
int main(int argc, char **argv) {
    @autoreleasepool {
        NSError *err = nil;
        NSString *src = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&err];
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "no MTLDevice on host\n"); return 2; }
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { fprintf(stderr, "compile failed: %s\n", [[err description] UTF8String]); return 1; }
        for (int i = 2; i + 1 < argc; i += 2) {
            id<MTLFunction> fn = [lib newFunctionWithName:@(argv[i])];
            NSData *bc = fn ? [(id)fn bitcodeData] : nil;
            if (!bc || ![bc writeToFile:@(argv[i + 1]) atomically:YES]) {
                fprintf(stderr, "missing bitcode for %s\n", argv[i]); return 1;
            }
        }
    }
    return 0;
}
