// Host test: a surface that one command queue draws and another one, or another process such as WindowServer, reads is
// ordered by the driver across independent queues. When -commit returns, the writer's jobs have already been submitted
// to the kernel with the IOSurface's live BO handle (so kernel BO-fence serialization and strict seqno ordering hold),
// even when async -commit defers completion wait until -waitUntilCompleted. Linked against libwebjobs.dylib so
// picture_model.h executes delayed jobs and verifies real pixel visibility plus an out-of-order negative control.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdatomic.h>
#include <stdlib.h>
extern mach_port_t gWebGLHostAccelerator;
extern unsigned gWebGLHostJobs[4], gWebGLHostStray;
extern uint64_t webgl_host_seq(void);
extern unsigned webgl_host_jobs_with_surface(uint64_t after_seq, uint64_t through_seq, IOSurfaceID sid,
                                             unsigned *queued_out);
extern void web_jobs_totals(uint64_t t[8]);
enum { SIDE = 64, ROW = SIDE * 4, ROUNDS = 20 };

static id<MTLRenderPipelineState> gDraw;

static uint64_t hash_texture(id<MTLTexture> tex) {
    static uint8_t bytes[SIDE * ROW];
    [tex getBytes:bytes bytesPerRow:ROW fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < sizeof(bytes); i++)
        h = (h ^ bytes[i]) * 0x100000001b3ull;
    return h;
}

static void fill_source(id<MTLTexture> tex, uint32_t tag) {
    static uint32_t px[SIDE * SIDE];
    for (uint32_t i = 0; i < SIDE * SIDE; i++)
        px[i] = 0xff000000u | ((tag * 2654435761u + i * 2246822519u) & 0x00ffffffu);
    [tex replaceRegion:MTLRegionMake2D(0, 0, SIDE, SIDE)
           mipmapLevel:0
             withBytes:px
           bytesPerRow:ROW];
}

static void write_by(int way, id<MTLCommandBuffer> cb, id<MTLTexture> to, id<MTLTexture> from,
                     MTLClearColor clearColor) {
    if (way == 2) {
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromTexture:from toTexture:to];
        [e endEncoding];
        return;
    }
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = to;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].clearColor = clearColor;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    if (way == 1) {
        [e setRenderPipelineState:gDraw];
        [e setFragmentTexture:from atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [e endEncoding];
}

int main(int argc, char **argv) {
    static const char *const ways[3] = {"cleared", "drawn", "copied"};
    const char *sync_env = getenv("MALUM_SYNC_COMMIT");
    const BOOL sync_mode = sync_env && atoi(sync_env) != 0;
    int fails = 0;
    setbuf(stdout, NULL);
    @autoreleasepool {
        if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) return printf("dlopen failed: %s\n", dlerror()), 2;
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
        id<MTLDevice> device = ((id(*)(id, SEL, mach_port_t))objc_msgSend)(
            [objc_getClass(MALUM_DEVICE_CLASS) alloc], sel_registerName("initWithAcceleratorPort:"),
            gWebGLHostAccelerator);
        NSError *error = nil;
        id<MTLLibrary> library =
            [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
                                          "vertex float4 v(uint i [[vertex_id]]) { return float4(i == 1 ? 3 "
                                          ": -1, i == 2 ? 3 : -1, 0, 1); }\n"
                                          "fragment float4 f(float4 p [[position]], texture2d<float> t "
                                          "[[texture(0)]]) { return t.read(uint2(p.xy)); }\n"
                                 options:nil
                                   error:&error];
        MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
        r.vertexFunction = [library newFunctionWithName:@"v"];
        r.fragmentFunction = [library newFunctionWithName:@"f"];
        r.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        gDraw = library ? [device newRenderPipelineStateWithDescriptor:r error:&error] : nil;
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef) @{
            (id)kIOSurfaceWidth : @(SIDE),
            (id)kIOSurfaceHeight : @(SIDE),
            (id)kIOSurfaceBytesPerElement : @4,
            (id)kIOSurfaceBytesPerRow : @(ROW),
            (id)kIOSurfacePixelFormat : @(0x42475241)
        });
        MTLTextureDescriptor *d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:SIDE
                                                              height:SIDE
                                                           mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> drawn = [device newTextureWithDescriptor:d iosurface:s plane:0];
        id<MTLTexture> shown = [device newTextureWithDescriptor:d iosurface:s plane:0];
        id<MTLTexture> source = [device newTextureWithDescriptor:d],
                       screen = [device newTextureWithDescriptor:d];
        id<MTLCommandQueue> first = [device newCommandQueue], second = [device newCommandQueue];
        if (!gDraw || !s || !drawn || !shown || !source || !screen || !first || !second)
            return printf("FAIL set-up: %s\n", error.localizedDescription.UTF8String), 1;
        const IOSurfaceID sid = IOSurfaceGetID(s);
        const MTLClearColor reader_clear = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        uint64_t prev_hash = 0;

        for (int way = 0; way < 3; way++) {
            unsigned early = 0, late = 0, bo_miss = 0, bad_status = 0, bad_cb = 0, stale_px = 0,
                     async_seen = 0;
            for (int i = 0; i < ROUNDS; i++)
                @autoreleasepool {
                    const uint32_t tag = (uint32_t)(way * 100 + i + 1);
                    const MTLClearColor cc = MTLClearColorMake(
                        (double)(tag % 7) / 6.0, (double)((tag / 7) % 7) / 6.0,
                        (double)((tag / 49) % 7) / 6.0, 1.0);
                    fill_source(source, tag);

                    id<MTLCommandBuffer> reader = [second commandBuffer], writer = [first commandBuffer];
                    __block _Atomic int w_sched = 0, w_comp = 0, w_order_err = 0;
                    __block _Atomic int r_sched = 0, r_comp = 0, r_order_err = 0;
                    [writer addScheduledHandler:^(id<MTLCommandBuffer> b) {
                        (void)b;
                        if (atomic_load(&w_comp) != 0) atomic_store(&w_order_err, 1);
                        atomic_fetch_add(&w_sched, 1);
                    }];
                    [writer addCompletedHandler:^(id<MTLCommandBuffer> b) {
                        (void)b;
                        if (atomic_load(&w_sched) != 1) atomic_store(&w_order_err, 1);
                        atomic_fetch_add(&w_comp, 1);
                    }];
                    [reader addScheduledHandler:^(id<MTLCommandBuffer> b) {
                        (void)b;
                        if (atomic_load(&r_comp) != 0) atomic_store(&r_order_err, 1);
                        atomic_fetch_add(&r_sched, 1);
                    }];
                    [reader addCompletedHandler:^(id<MTLCommandBuffer> b) {
                        (void)b;
                        if (atomic_load(&r_sched) != 1) atomic_store(&r_order_err, 1);
                        atomic_fetch_add(&r_comp, 1);
                    }];

                    const uint64_t before_seq = webgl_host_seq();
                    write_by(way, writer, drawn, source, cc);
                    [writer commit]; /* nobody waits for it */
                    const uint64_t writer_seq = webgl_host_seq();
                    early += (writer_seq <= before_seq);

                    const MTLCommandBufferStatus w_st = writer.status;
                    if (sync_mode) {
                        bad_status += (w_st != MTLCommandBufferStatusCompleted);
                    } else {
                        if (w_st < MTLCommandBufferStatusCommitted ||
                            w_st > MTLCommandBufferStatusCompleted)
                            bad_status++;
                        if (w_st < MTLCommandBufferStatusCompleted) async_seen++;
                    }

                    write_by(1, reader, screen, shown, reader_clear);
                    [reader commit];
                    const uint64_t reader_seq = webgl_host_seq();
                    late += (reader_seq <= writer_seq);

                    unsigned w_queued = 0, r_queued = 0;
                    const unsigned w_bo =
                        webgl_host_jobs_with_surface(before_seq, writer_seq, sid, &w_queued);
                    const unsigned r_bo =
                        webgl_host_jobs_with_surface(writer_seq, reader_seq, sid, &r_queued);
                    if ((w_queued && !w_bo) || (r_queued && !r_bo)) bo_miss++;

                    [writer waitUntilCompleted];
                    [reader waitUntilCompleted];
                    if (writer.status != MTLCommandBufferStatusCompleted || writer.error != nil ||
                        reader.status != MTLCommandBufferStatusCompleted || reader.error != nil)
                        bad_status++;
                    if (atomic_load(&w_sched) != 1 || atomic_load(&w_comp) != 1 ||
                        atomic_load(&w_order_err) || atomic_load(&r_sched) != 1 ||
                        atomic_load(&r_comp) != 1 || atomic_load(&r_order_err))
                        bad_cb++;

                    const uint64_t cur_hash = hash_texture(screen);
                    if (cur_hash == prev_hash) stale_px++;
                    prev_hash = cur_hash;
                }
            const BOOL good =
                !early && !late && !bo_miss && !bad_status && !bad_cb && !stale_px && !gWebGLHostStray;
            fails += !good;
            printf("%s a surface %s by one queue, read by another (%s): %u/%d early, %u late, %u bo_miss, "
                   "%u status_err, %u cb_err, %u stale_px, %u async_inflight\n",
                   good ? "ok  " : "FAIL", ways[way], sync_mode ? "sync" : "async", early, ROUNDS, late,
                   bo_miss, bad_status, bad_cb, stale_px, async_seen);
        }

        /* Negative control: running reader BEFORE writer is encoded/committed must observe stale
         * pre-write pixels (h_ooo == h_old), and a subsequent reader after writer commits must
         * observe the updated pixels (h_after != h_old). */
        {
            const MTLClearColor c_old = MTLClearColorMake(0.2, 0.4, 0.6, 1.0);
            const MTLClearColor c_new = MTLClearColorMake(0.9, 0.1, 0.3, 1.0);
            id<MTLCommandBuffer> w0 = [first commandBuffer], r0 = [second commandBuffer];
            write_by(0, w0, drawn, source, c_old);
            [w0 commit];
            write_by(1, r0, screen, shown, reader_clear);
            [r0 commit];
            [w0 waitUntilCompleted];
            [r0 waitUntilCompleted];
            const uint64_t h_old = hash_texture(screen);

            /* Reader executes before writer is encoded/committed: must still see c_old. */
            id<MTLCommandBuffer> r_ooo = [second commandBuffer];
            write_by(1, r_ooo, screen, shown, reader_clear);
            [r_ooo commit];
            [r_ooo waitUntilCompleted];
            const uint64_t h_ooo = hash_texture(screen);

            /* Now writer encodes and commits c_new, followed by reader: must see updated pixels. */
            id<MTLCommandBuffer> w1 = [first commandBuffer], r_after = [second commandBuffer];
            write_by(0, w1, drawn, source, c_new);
            [w1 commit];
            write_by(1, r_after, screen, shown, reader_clear);
            [r_after commit];
            [w1 waitUntilCompleted];
            [r_after waitUntilCompleted];
            const uint64_t h_after = hash_texture(screen);

            const BOOL neg_ok = (h_ooo == h_old) && (h_after != h_old);
            fails += !neg_ok;
            printf("%s negative control (out-of-order reader saw %s pixels: old=%016llx ooo=%016llx "
                   "after=%016llx)\n",
                   neg_ok ? "ok  " : "FAIL", (h_ooo == h_old) ? "stale" : "unexpected",
                   (unsigned long long)h_old, (unsigned long long)h_ooo, (unsigned long long)h_after);
        }

        uint64_t t[8];
        web_jobs_totals(t);
        const BOOL model_ok = (t[0] > 0) && !t[5] && !t[6];
        fails += !model_ok;
        printf("%s model integrity: %llu jobs, %llu copies, %llu faults, %llu stray handles\n",
               model_ok ? "ok  " : "FAIL", (unsigned long long)t[0], (unsigned long long)t[1],
               (unsigned long long)t[5], (unsigned long long)t[6]);

        CFRelease(s);
        printf("%s\n", fails ? "FAILED" : "PASSED");
    }
    return fails != 0;
}
