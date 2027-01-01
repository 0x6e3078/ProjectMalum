// SPDX-License-Identifier: MIT
/* Runs on the board, with a Metal driver on the Mali's service: threads that allocate, compute, check and free at the same
 * time. A second thread used to get kIOReturnBusy, and the program took that for a lost GPU.
 *
 *   clang -O2 -fobjc-arc -framework Foundation -framework Metal mali_threads_test.m -o mali_threads_test
 *   ./mali_threads_test [SECONDS] [THREADS]     # 10 and 8; two at a time test more than one program */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>

static id<MTLDevice> gDevice;
static id<MTLComputePipelineState> gPipeline;
static atomic_long gJobs, gBad;

/* `words` numbers in new memory; whether all of them are right */
static bool job(id<MTLCommandQueue> queue, uint32_t words, uint32_t seed) {
    id<MTLBuffer> buffer = [gDevice newBufferWithLength:words * 4u options:MTLResourceStorageModeShared];
    if (!buffer) return false;
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:gPipeline];
    [encoder setBuffer:buffer offset:0 atIndex:0];
    [encoder setBytes:&seed length:sizeof(seed) atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    const uint32_t *out = buffer.contents;
    for (uint32_t i = 0; i < words; ++i)
        if (out[i] != i * 3u + seed) return false;
    return commands.error == nil;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const double seconds = argc > 1 ? atof(argv[1]) : 10;
        const int threads = argc > 2 ? atoi(argv[2]) : 8;
        NSError *error = nil;
        gDevice = MTLCreateSystemDefaultDevice();
        id<MTLLibrary> library = [gDevice
            newLibraryWithSource:@"kernel void fill(device uint *out [[buffer(0)]], constant uint &seed [[buffer(1)]], "
                                  "uint i [[thread_position_in_grid]]) { out[i] = i * 3 + seed; }"
                         options:nil
                           error:&error];
        gPipeline = [gDevice newComputePipelineStateWithFunction:[library newFunctionWithName:@"fill"] error:&error];
        if (!gPipeline) {
            printf("FAIL no pipeline: %s\n", error.localizedDescription.UTF8String ?: "no device");
            return 1;
        }
        NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
        dispatch_group_t running = dispatch_group_create();
        for (int t = 0; t < threads; ++t) {
            dispatch_group_enter(running);
            [NSThread detachNewThreadWithBlock:^{
                id<MTLCommandQueue> queue = [gDevice newCommandQueue];
                for (uint32_t round = 0; end.timeIntervalSinceNow > 0; ++round)
                    @autoreleasepool { /* 4 KiB to 4 MiB */
                        if (!job(queue, 1024u << (round + (uint32_t)t) % 11u, round * 131u + (uint32_t)t)) ++gBad;
                        ++gJobs;
                    }
                dispatch_group_leave(running);
            }];
        }
        const long late =
            dispatch_group_wait(running, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((seconds + 15) * NSEC_PER_SEC)));
        printf("%s %d threads: %ld jobs, %ld wrong%s\n", gBad || late || !gJobs ? "FAIL" : "ok", threads,
               (long)gJobs, (long)gBad, late ? ", not finished" : "");
        return gBad || late || !gJobs;
    }
}
