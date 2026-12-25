// Checks on the GPU that a value made in a loop is still right after the loop, for threads that leave the loop
// earlier than others. Every loop is bounded (200 rounds). Ends after 60 s at the latest.
//   loop_values [fake]    last line: LOOP PASS (exit 0), LOOP FAIL (1), LOOP HANG (3), LOOP REFUSED (4, a shader
//                     didn't compile), LOOP NOT RUN (2, no Metal device), LOOP TIMEOUT (5)
// 'fake' spoils the value of every thread that leaves early, to see that the test finds it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { N = 96, GROUP = 32, ROUNDS = 16 };
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static int bad, refused;
static const char *volatile current = "start";

static void late(int s) {
    (void)s;
    static const char m[] = "\nLOOP TIMEOUT: 60 s are over in case ";
    (void)!write(1, m, sizeof(m) - 1);
    (void)!write(1, current, strlen(current));
    (void)!write(1, "\n", 1);
    _exit(5);
}

// Thread i stays for stop[i] rounds. data[i * ROUNDS + r] is what it reads in round r, never 0; bit 0 says whether
// it stays for another one. (If only the round count ended the loop, Apple's compiler would remove the loop.)
static uint32_t stop(int i, bool together) {
    return together ? 9 : 1 + (i * 5) % ROUNDS;
}
static uint32_t datum(int i, int r, uint32_t s) {
    return 1000000 + i * 1000 + r * 2 + (r + 1 < (int)s);
}

static NSString *const head =
    @"#include <metal_stdlib>\nusing namespace metal;\n#define R memory_order_relaxed\n"
     "kernel void k(device atomic_uint *mem [[buffer(0)]], device uint4 *out [[buffer(1)]],\n"
     "    const device uint *data [[buffer(2)]], const device uint *stop [[buffer(3)]],\n"
     "    texture2d<uint, access::read> tex [[texture(0)]], threadgroup uint *tg [[threadgroup(0)]],\n"
     "    uint i [[thread_position_in_grid]], uint l [[thread_position_in_threadgroup]]) {\n"
     "  uint v = 0, n = 0; const uint s = stop[i];\n";
static NSString *const tail = @"\n  if (FAKE && s < 16) v = 0;\n  out[i] = uint4(v, n, 0, 0);\n}\n";

static void check(const char *name, bool together, NSString *body, uint32_t (^want)(int i, uint32_t s)) {
    current = name;
    @autoreleasepool {
        NSError *err = nil;
        MTLCompileOptions *o = [MTLCompileOptions new];
        o.preprocessorMacros = @{@"FAKE" : getenv("LOOP_FAKE") ? @"1" : @"0"};
        NSString *source = [NSString stringWithFormat:@"%@%@%@", head, body, tail];
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:o error:&err];
        id<MTLComputePipelineState> pso =
            lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:&err] : nil;
        if (!pso) {
            printf("REFUSED %-10s %.200s\n", name, err.localizedDescription.UTF8String);
            refused++;
            return;
        }
        const MTLResourceOptions shared = MTLResourceStorageModeShared;
        id<MTLBuffer> mem = [dev newBufferWithLength:N * 4 options:shared];
        id<MTLBuffer> out = [dev newBufferWithLength:N * 16 options:shared];
        id<MTLBuffer> data = [dev newBufferWithLength:N * ROUNDS * 4 options:shared];
        id<MTLBuffer> stops = [dev newBufferWithLength:N * 4 options:shared];
        memset(out.contents, 0xee, out.length);
        MTLTextureDescriptor *d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                               width:ROUNDS
                                                              height:N
                                                           mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:d];
        for (int i = 0; i < N; i++) {
            ((uint32_t *)mem.contents)[i] = 500 + i;
            ((uint32_t *)stops.contents)[i] = stop(i, together);
            for (int r = 0; r < ROUNDS; r++)
                ((uint32_t *)data.contents)[i * ROUNDS + r] = datum(i, r, stop(i, together));
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, ROUNDS, N)
               mipmapLevel:0
                 withBytes:data.contents
               bytesPerRow:ROUNDS * 4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:pso];
        [e setBuffer:mem offset:0 atIndex:0];
        [e setBuffer:out offset:0 atIndex:1];
        [e setBuffer:data offset:0 atIndex:2];
        [e setBuffer:stops offset:0 atIndex:3];
        [e setTexture:tex atIndex:0];
        [e setThreadgroupMemoryLength:GROUP * ROUNDS * 4 atIndex:0];
        [e dispatchThreadgroups:MTLSizeMake(N / GROUP, 1, 1) threadsPerThreadgroup:MTLSizeMake(GROUP, 1, 1)];
        [e endEncoding];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
          (void)b;
          dispatch_semaphore_signal(done);
        }];
        [cb commit];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) ||
            cb.status != MTLCommandBufferStatusCompleted) {
            printf("HANG    %-10s the GPU didn't finish: %s\nLOOP HANG\n", name,
                   cb.error.localizedDescription.UTF8String ?: "10 s are over");
            fflush(stdout);
            _exit(3);
        }
        int wrong = 0, last = 0, rounds = 0;
        char first[160] = "";
        for (int i = 0; i < N; i++) {
            const uint32_t *r = (const uint32_t *)out.contents + i * 4, s = stop(i, together), w = want(i, s);
            rounds += r[1] != s;
            if (r[0] == w) {
                last += s == ROUNDS;
                continue;
            }
            if (!wrong++)
                snprintf(first, sizeof(first), ", first: thread %d (%u rounds) has %u, want %u", i, s, r[0],
                         w);
        }
        printf("%-7s %-10s %d of %d values right (%d of them left last), %d wrong round counts%s\n",
               wrong || rounds ? "BAD" : "ok", name, N - wrong, N, last, rounds, first);
        fflush(stdout);
        bad += wrong || rounds;
    }
}

int main(int argc, char **argv) {
    signal(SIGALRM, late);
    alarm(60);
    if (argc > 1 && !strcmp(argv[1], "fake")) setenv("LOOP_FAKE", "1", 1);
    @autoreleasepool {
        dev = MTLCreateSystemDefaultDevice();
        queue = [dev newCommandQueue];
        if (!queue) return puts("LOOP NOT RUN: no Metal device"), 2;
        printf("%s, macOS %s%s\n", dev.name.UTF8String,
               NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String,
               getenv("LOOP_FAKE") ? ", FAKE" : "");
        fflush(stdout);
        uint32_t (^read)(int, uint32_t) = ^(int i, uint32_t s) {
          return datum(i, s - 1, s);
        };
        // only registers
        check("plain", false,
              @"  v = i + 1; do { v = v * 1664525u + 1013904223u; n++; } while (n < s && n < 200);",
              ^(int i, uint32_t s) {
                uint32_t v = i + 1;
                while (s--)
                    v = v * 1664525u + 1013904223u;
                return v;
              });
        // what memory returned in the thread's own last round
        check("read", false, @"  do { v = data[i * 16 + n]; n++; } while ((v & 1) && n < 200);", read);
        check(
            "read+calc", false,
            @"  do { uint w = data[i * 16 + n]; v = w * 3 + 1; n++; if (!(w & 1)) break; } while (n < 200);",
            ^(int i, uint32_t s) {
              return datum(i, s - 1, s) * 3 + 1;
            });
        check("texture", false, @"  do { v = tex.read(uint2(n, i)).x; n++; } while ((v & 1) && n < 200);",
              read);
        check("threadgrp", false,
              @"  for (uint r = 0; r < 16; r++) tg[l * 16 + r] = data[i * 16 + r];\n"
               "  do { v = tg[l * 16 + n]; n++; } while ((v & 1) && n < 200);",
              read);
        check("atomic add", false,
              @"  do { v = atomic_fetch_add_explicit(mem + i, 1, R); n++; } while (n < s && n < 200);",
              ^(int i, uint32_t s) {
                return 500 + i + s - 1;
              });
        // a sum over all rounds is needed in the next round, so it is in a register of its own anyway
        check("sum", false,
              @"  uint w; do { w = data[i * 16 + n]; v += w; n++; } while ((w & 1) && n < 200);",
              ^(int i, uint32_t s) {
                uint32_t v = 0;
                for (uint32_t r = 0; r < s; r++)
                    v += datum(i, r, s);
                return v;
              });
        // the same read with all threads leaving in the same round
        check("together", true, @"  do { v = data[i * 16 + n]; n++; } while ((v & 1) && n < 200);", read);
    }
    puts(bad ? "LOOP FAIL" : refused ? "LOOP REFUSED" : "LOOP PASS");
    return bad ? 1 : refused ? 4 : 0;
}
