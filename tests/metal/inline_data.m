#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../drivers/v3d71/metal/encoder/inline_data.h"

static void *slots(id pass, const char *name) {
    Ivar ivar = class_getInstanceVariable(object_getClass(pass), name);
    assert(ivar);
    return (uint8_t *)(__bridge void *)pass + ivar_getOffset(ivar);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        assert(argc == 2 && dlopen(argv[1], RTLD_NOW));
        id<MTLRenderCommandEncoder> pass = class_createInstance(objc_getClass("MalumV3DRenderCommandEncoder"), 0);
        uint8_t bytes[4096];
        MalumInlineData *v = slots(pass, "_vertexData");
        MalumInlineData *f = slots(pass, "_fragmentData");
        const size_t lengths[] = {512, 513, 3552, 736, 4096, 8, 513};
        for (unsigned step = 0; step < sizeof(lengths) / sizeof(*lengths); ++step) {
            const size_t n = lengths[step];
            for (size_t i = 0; i < n; ++i) bytes[i] = i * 7 + 3;
            [pass setVertexBytes:bytes length:n atIndex:1];
            memset(bytes, 0x37, n);
            [pass setFragmentBytes:bytes length:n atIndex:1];
            memset(bytes, 0, n);
            assert(v[1].length == n && f[1].length == n);
            for (size_t i = 0; i < n; ++i) {
                assert(malum_inline_bytes(&v[1])[i] == (uint8_t)(i * 7 + 3));
                assert(malum_inline_bytes(&f[1])[i] == 0x37);
            }
            if (!step) assert(!v[1].large && !f[1].large);
        }
        [pass setFragmentBytes:bytes length:736 atIndex:11];
        [pass setVertexBytes:bytes length:3552 atIndex:7];
        [pass setVertexBuffer:nil offset:0 atIndex:1];
        assert(!malum_inline_bytes(&v[1]) && f[1].length == 513);
        [pass setFragmentBuffer:nil offset:0 atIndex:1];
        assert(!malum_inline_bytes(&f[1]));
        assert(v[7].length == 3552 && f[11].length == 736);
        puts("PASSED complete inline vertex and fragment copies, replacement and ownership");
    }
}
