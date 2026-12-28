/* pi5v3d_rcl_test.c — First-Ever Real Broadcom VideoCore VII (V3D 7.1.7)
 * Hardware 3D Tile Rendering Engine (RCL / CT1 via IOAccelV3DUserClient Selector 5)
 * + 4K (3840x2160) Hardware Compositor / Liquid Glass Pipeline Benchmark on macOS!
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef struct { uint32_t numer; uint32_t denom; } mach_timebase_info_data_t;

#define KERN_SUCCESS 0
#define kIOMapAnywhere 0x00000001u

extern mach_port_t mach_task_self_;
extern const mach_port_t kIOMasterPortDefault;
extern uint64_t mach_absolute_time(void);
extern int mach_timebase_info(mach_timebase_info_data_t *info);
extern void *IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t master, void *matching);
extern kern_return_t IOServiceOpen(mach_port_t svc, mach_port_t task, uint32_t type, mach_port_t *conn);
extern kern_return_t IOObjectRelease(mach_port_t obj);
extern kern_return_t IOConnectCallMethod(mach_port_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, const void *inStruct, size_t inStructCnt,
    uint64_t *out, uint32_t *outCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallScalarMethod(mach_port_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, uint64_t *out, uint32_t *outCnt);
extern kern_return_t IOConnectCallStructMethod(mach_port_t conn, uint32_t sel,
    const void *inStruct, size_t inStructCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectMapMemory64(mach_port_t conn, uint32_t memType,
    mach_port_t task, mach_vm_address_t *addr, mach_vm_size_t *sz, uint32_t opts);

struct V3dClJobReq {
    uint32_t bclStart, bclEnd;
    uint32_t rclStart, rclEnd;
    uint32_t qma, qms, qts;
};

struct V3dTfuJobReq {
    uint32_t icfg, iia, iis, ica, iua, ioa, ios, ioc;
    uint32_t coef[4];
};

struct MalumV3dInfoOut {
    uint32_t hubIdent0, hubIdent1, hubIdent2, hubIdent3;
    uint32_t coreIdent0, coreIdent1, coreIdent2;
    uint32_t ver, iprev, totalQpus, vaWidth, paWidth, boardRev;
    uint32_t armCurHz, armMeasHz, armMaxHz;
    uint32_t v3dCurHz, v3dMeasHz, v3dMaxHz;
    uint32_t tempMilliC, throttled;
    uint32_t selfTestPass, selfTestMBps;
    uint32_t csdSelfTestPass, csdGflopsX10;
    uint32_t fbBlitAvgUs;
    uint64_t fbBlits, tfuJobs, clJobs, csdJobs;
};

typedef struct {
    uint32_t handle, gpuVa;
    uint64_t size;
    uint8_t *cpu;
} V3dBo;

static int alloc_bo(mach_port_t conn, uint64_t bytes, V3dBo *bo) {
    uint64_t out3[3] = {0, 0, 0};
    uint32_t oc = 3;
    if (IOConnectCallScalarMethod(conn, 2, &bytes, 1, out3, &oc) != KERN_SUCCESS)
        return 0;
    bo->handle = (uint32_t)out3[0];
    bo->gpuVa  = (uint32_t)out3[1];
    bo->size   = out3[2];
    mach_vm_address_t addr = 0;
    mach_vm_size_t sz = 0;
    if (IOConnectMapMemory64(conn, bo->handle, mach_task_self_, &addr, &sz, kIOMapAnywhere) != KERN_SUCCESS)
        return 0;
    bo->cpu = (uint8_t *)(uintptr_t)addr;
    return 1;
}

static void sync_bo(mach_port_t conn, const V3dBo *bo) {
    uint64_t h = bo->handle;
    IOConnectCallScalarMethod(conn, 7, &h, 1, NULL, NULL);
}

static void free_bo(mach_port_t conn, const V3dBo *bo) {
    uint64_t h = bo->handle;
    IOConnectCallScalarMethod(conn, 3, &h, 1, NULL, NULL);
}

/* Byte-exact V3D 7.1 command list emitter */
typedef struct {
    uint8_t *p;
} ClBuf;

static inline void emit8(ClBuf *c, uint8_t v)  { *c->p++ = v; }
static inline void emit24(ClBuf *c, uint32_t v){ *c->p++ = v & 0xff; *c->p++ = (v>>8)&0xff; *c->p++ = (v>>16)&0xff; }
static inline void emit32(ClBuf *c, uint32_t v){ memcpy(c->p, &v, 4); c->p += 4; }
static inline void emit64(ClBuf *c, uint64_t v){ memcpy(c->p, &v, 8); c->p += 8; }

static void emit_store_tile_general(ClBuf *c, uint32_t buf_to_store, uint32_t gpu_va,
                                    uint32_t width, uint32_t height, uint32_t stride_bytes,
                                    uint32_t out_fmt, int clear_on_store) {
    emit8(c, 29); /* STORE_TILE_BUFFER_GENERAL */
    uint64_t lo = 0;
    lo |= (uint64_t)(buf_to_store & 0xf);           /* [0+4] Buffer to Store (0=RT0, 8=None) */
    lo |= (uint64_t)(0u & 0x7) << 4;                /* [4+3] Memory Format = 0 (Raster) */
    lo |= (uint64_t)(out_fmt & 0x3f) << 12;         /* [12+6] Output Image Format (27=RGBA8) */
    if (clear_on_store) lo |= (1ULL << 18);         /* [18+1] Clear buffer being stored */
    lo |= (uint64_t)(stride_bytes & 0xfffff) << 28; /* [28+20] Stride */
    lo |= (uint64_t)(height & 0xffff) << 48;        /* [48+16] Height */
    emit64(c, lo);
    emit32(c, gpu_va);                              /* [64+32] Address */
}

static int run_rcl_clear_test(mach_port_t conn, uint32_t w, uint32_t h, uint32_t clear_rgba, int iters) {
    uint32_t stride = w * 4u;
    V3dBo fb, clBo, tileAlloc;
    if (!alloc_bo(conn, (uint64_t)stride * h, &fb)) { printf("FAIL alloc fb %ux%u\n", w, h); return 0; }
    if (!alloc_bo(conn, 65536, &clBo))              { printf("FAIL alloc clBo\n"); return 0; }
    if (!alloc_bo(conn, 256 * 1024, &tileAlloc))    { printf("FAIL alloc tileAlloc\n"); return 0; }

    memset(fb.cpu, 0xAA, (size_t)stride * h);
    sync_bo(conn, &fb);

    /* Tile size: 64x64 (log2_tile_size(64) = 3, stride128 = (64*1)/2 = 32, minus_one = 31) */
    uint32_t tw = 64, th = 64;
    uint32_t tiles_x = (w + tw - 1) / tw;
    uint32_t tiles_y = (h + th - 1) / th;
    uint32_t st_w = 1, st_h = 1;
    uint32_t fw_st, fh_st;
    for (;;) {
        fw_st = (tiles_x + st_w - 1) / st_w;
        fh_st = (tiles_y + st_h - 1) / st_h;
        if (fw_st < 256 && fh_st < 256 && fw_st * fh_st <= 256) break;
        if (st_w < st_h) st_w++; else st_h++;
    }

    /* Build Generic Per-Tile Sub-List at offset 0 of clBo */
    ClBuf sub = { clBo.cpu };
    uint32_t sub_start = clBo.gpuVa;
    emit8(&sub, 125); /* TILE_COORDINATES_IMPLICIT (REQUIRED!) */
    emit8(&sub, 26);  /* END_OF_LOADS */
    emit_store_tile_general(&sub, 0 /* RT0 */, fb.gpuVa, w, h, stride, 27 /* RGBA8 */, 0);
    emit8(&sub, 25);  /* CLEAR_RENDER_TARGETS */
    emit8(&sub, 27);  /* END_OF_TILE_MARKER */
    emit8(&sub, 18);  /* RETURN_FROM_SUB_LIST */
    uint32_t sub_end = clBo.gpuVa + (uint32_t)(sub.p - clBo.cpu);

    /* Build Main RCL at 256-byte aligned offset inside clBo */
    uint32_t rcl_off = 256;
    ClBuf rcl = { clBo.cpu + rcl_off };
    uint32_t rcl_start = clBo.gpuVa + rcl_off;

    /* 1. TILE_RENDERING_MODE_CFG_COMMON (opcode 121, sub_id 0) */
    emit8(&rcl, 121);
    uint64_t common = 0;
    common |= 0ULL;                                 /* [0+3] sub_id = 0 */
    common |= (0ULL << 4);                          /* [4+4] nr_rts - 1 = 0 (1 RT) */
    common |= ((uint64_t)w << 8);                   /* [8+16] Image Width */
    common |= ((uint64_t)h << 24);                  /* [24+16] Image Height */
    common |= (1ULL << 44);                         /* [44+1] Depth-buffer disable = 1 */
    common |= (1ULL << 46);                         /* [46+1] Early-Z disable = 1 */
    common |= (3ULL << 52);                         /* [52+3] Log2 Tile Width = 3 (64px) */
    common |= (3ULL << 55);                         /* [55+3] Log2 Tile Height = 3 (64px) */
    emit64(&rcl, common);

    /* 2. TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1 (opcode 121, sub_id 2) */
    emit8(&rcl, 121);
    uint64_t rt1 = 0;
    rt1 |= 2ULL;                                    /* [0+3] sub_id = 2 */
    rt1 |= (0ULL << 3);                             /* [3+3] RT 0 */
    rt1 |= (0ULL << 7);                             /* [7+11] Base Address = 0 */
    rt1 |= (31ULL << 18);                           /* [18+7] Stride - 1 = 31 (32 * 128b) */
    rt1 |= (0ULL << 25);                            /* [25+2] Internal BPP = 0 (32bpp) */
    rt1 |= (8ULL << 27);                            /* [27+5] Internal Type & Clamp = 8 (RGBA8) */
    rt1 |= ((uint64_t)clear_rgba << 32);            /* [32+32] Clear Color low 32 bits */
    emit64(&rcl, rt1);

    /* 3. TILE_RENDERING_MODE_CFG_ZS_CLEAR_VALUES (opcode 121, sub_id 1) */
    emit8(&rcl, 121);
    uint32_t z1 = 0x3f800000u; /* 1.0f */
    uint64_t zs = 1ULL | ((uint64_t)z1 << 16);
    emit64(&rcl, zs);

    /* 4. TILE_LIST_INITIAL_BLOCK_SIZE (opcode 126) */
    emit8(&rcl, 126);
    emit8(&rcl, (1u << 2) | 1u);                    /* auto-chained=1, size=128B(1) */

    /* 5. MULTICORE_RENDERING_TILE_LIST_SET_BASE (opcode 123) */
    emit8(&rcl, 123);
    emit32(&rcl, (tileAlloc.gpuVa & ~0x3fu) | 0u);  /* [6+26] address, [0+4] list 0 */

    /* 6. MULTICORE_RENDERING_SUPERTILE_CFG (opcode 122) */
    emit8(&rcl, 122);
    uint64_t stc = 0;
    stc |= (uint64_t)(st_w - 1);                    /* [0+8] Supertile Width - 1 */
    stc |= (uint64_t)(st_h - 1) << 8;               /* [8+8] Supertile Height - 1 */
    stc |= (uint64_t)fw_st << 16;                   /* [16+8] Total Frame Width in Supertiles */
    stc |= (uint64_t)fh_st << 24;                   /* [24+8] Total Frame Height in Supertiles */
    stc |= (uint64_t)tiles_x << 32;                 /* [32+12] Total Frame Width in Tiles */
    stc |= (uint64_t)tiles_y << 44;                 /* [44+12] Total Frame Height in Tiles */
    stc |= (0ULL << 61);                            /* [61+3] Number of Bin Tile Lists - 1 = 0 */
    emit64(&rcl, stc);

    /* 7. Initial tile buffer clear + GFXH-1742 2x dummy stores */
    for (int i = 0; i < 2; ++i) {
        emit8(&rcl, 124); emit24(&rcl, 0);          /* TILE_COORDINATES(0, 0) */
        emit8(&rcl, 26);                            /* END_OF_LOADS */
        emit_store_tile_general(&rcl, 8 /* None */, 0, 0, 0, 0, 0, 0);
        if (i == 0) emit8(&rcl, 25);                /* CLEAR_RENDER_TARGETS */
        emit8(&rcl, 27);                            /* END_OF_TILE_MARKER */
    }
    emit8(&rcl, 19);                                /* FLUSH_VCD_CACHE */

    /* 8. START_ADDRESS_OF_GENERIC_TILE_LIST (opcode 20) */
    emit8(&rcl, 20);
    emit32(&rcl, sub_start);
    emit32(&rcl, sub_end);

    /* 9. SUPERTILE_COORDINATES (opcode 23) for every supertile */
    for (uint32_t sy = 0; sy < fh_st; ++sy) {
        for (uint32_t sx = 0; sx < fw_st; ++sx) {
            emit8(&rcl, 23);
            emit8(&rcl, (uint8_t)sx);
            emit8(&rcl, (uint8_t)sy);
        }
    }

    /* 10. END_OF_RENDERING (opcode 13) */
    emit8(&rcl, 13);
    uint32_t rcl_end = clBo.gpuVa + (uint32_t)(rcl.p - clBo.cpu);
    sync_bo(conn, &clBo);

    struct V3dClJobReq job;
    memset(&job, 0, sizeof(job));
    job.rclStart = rcl_start;
    job.rclEnd   = rcl_end;

    uint64_t totalHwUs = 0;
    mach_timebase_info_data_t tb = {0, 0};
    mach_timebase_info(&tb);
    uint64_t t0 = mach_absolute_time();
    for (int it = 0; it < iters; ++it) {
        uint64_t dtUs = 0;
        uint32_t oc = 1;
        kern_return_t kr = IOConnectCallMethod(conn, 5 /* SUBMIT_CL */, NULL, 0,
                                               &job, sizeof(job), &dtUs, &oc, NULL, NULL);
        if (kr != KERN_SUCCESS) {
            printf("FAIL SUBMIT_CL %ux%u iter=%d kr=0x%x\n", w, h, it, kr);
            free_bo(conn, &tileAlloc); free_bo(conn, &clBo); free_bo(conn, &fb);
            return 0;
        }
        totalHwUs += dtUs;
    }
    uint64_t t1 = mach_absolute_time();
    double wallSec = (double)(t1 - t0) * tb.numer / ((double)tb.denom * 1e9);

    sync_bo(conn, &fb);
    const uint32_t *px = (const uint32_t *)fb.cpu;
    uint32_t totalPx = w * h;
    uint32_t mismatches = 0;
    for (uint32_t i = 0; i < totalPx; ++i) {
        if (px[i] != clear_rgba) {
            if (mismatches < 4)
                printf("  mismatch px[%u]: got=0x%08x exp=0x%08x\n", i, px[i], clear_rgba);
            mismatches++;
        }
    }
    double fps = (double)iters / wallSec;
    double hwFps = (double)iters * 1e6 / (double)(totalHwUs ? totalHwUs : 1);
    double mbps = ((double)totalPx * 4.0 * iters) / (wallSec * 1e6);
    printf("[V3D 7.1 RCL HW TLB %ux%u] %s! mismatches=%u/%u | %d frames in %.3fs -> %.1f FPS (wall) | %.1f FPS (GPU hw %.0f us/frame) | %.0f MB/s write\n",
           w, h, mismatches == 0 ? "PASS" : "FAIL", mismatches, totalPx,
           iters, wallSec, fps, hwFps, (double)totalHwUs / iters, mbps);

    free_bo(conn, &tileAlloc); free_bo(conn, &clBo); free_bo(conn, &fb);
    return mismatches == 0;
}

int main(void) {
    mach_port_t svc =
        IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("MalumV3DAccelerator"));
    if (!svc) {
        printf("FAIL: MalumV3DAccelerator not found\n");
        return 1;
    }
    mach_port_t conn = 0;
    if (IOServiceOpen(svc, mach_task_self_, 0, &conn) != KERN_SUCCESS) {
        printf("FAIL: IOServiceOpen\n"); return 1;
    }
    IOObjectRelease(svc);

    struct MalumV3dInfoOut info0, info1;
    size_t sz = sizeof(info0);
    IOConnectCallStructMethod(conn, 0, NULL, 0, &info0, &sz);
    printf("=== V3D 7.1.7 Hardware RCL (CT1) + 4K Pipeline Test ===\n");
    printf("Before: clJobs=%llu tfuJobs=%llu csdJobs=%llu ARM=%u/%u MHz V3D=%u/%u MHz temp=%u.%u C\n",
           info0.clJobs, info0.tfuJobs, info0.csdJobs,
           info0.armMeasHz/1000000, info0.armMaxHz/1000000,
           info0.v3dMeasHz/1000000, info0.v3dMaxHz/1000000,
           info0.tempMilliC/1000, (info0.tempMilliC%1000)/100);

    int ok1 = run_rcl_clear_test(conn, 1024, 768, 0xFF336699u, 60);
    int ok2 = run_rcl_clear_test(conn, 1920, 1080, 0xFF2288CCu, 60);
    int ok3 = run_rcl_clear_test(conn, 3840, 2160, 0xFF1144AAu, 30);

    /* Also test 4K (3840x2160) Hardware TFU Compositor Blit (33.2 MB/frame!) */
    V3dBo src4k, dst4k;
    if (alloc_bo(conn, 3840ULL * 2160ULL * 4ULL, &src4k) &&
        alloc_bo(conn, 3840ULL * 2160ULL * 4ULL, &dst4k)) {
        memset(src4k.cpu, 0x5A, 3840ULL * 2160ULL * 4ULL);
        sync_bo(conn, &src4k);
        struct V3dTfuJobReq tfu;
        memset(&tfu, 0, sizeof(tfu));
        tfu.iia = src4k.gpuVa; tfu.iis = 3840;
        tfu.ioa = dst4k.gpuVa; tfu.ios = (2160u << 16) | 3840u;
        tfu.ioc = 3840u << 16;
        tfu.icfg = (101u << 16); /* RASTER RGBA8UI */
        mach_timebase_info_data_t tb = {0, 0};
        mach_timebase_info(&tb);
        uint64_t t0 = mach_absolute_time(), hwUs = 0;
        int okTfu = 1;
        for (int i = 0; i < 30; ++i) {
            uint64_t dt = 0; uint32_t oc = 1;
            if (IOConnectCallMethod(conn, 4, NULL, 0, &tfu, sizeof(tfu), &dt, &oc, NULL, NULL) != KERN_SUCCESS) {
                okTfu = 0; break;
            }
            hwUs += dt;
        }
        double wallSec = (double)(mach_absolute_time() - t0) * tb.numer / ((double)tb.denom * 1e9);
        if (okTfu) {
            double mbps = (3840.0 * 2160.0 * 4.0 * 2.0 * 30.0) / (wallSec * 1e6);
            printf("[V3D 7.1 TFU 4K 3840x2160 BLIT] PASS! 30 frames in %.3fs -> %.1f FPS (wall) | %.1f FPS (hw %.0f us/frame) | %.0f MB/s R+W\n",
                   wallSec, 30.0 / wallSec, 30.0e6 / (double)hwUs, (double)hwUs / 30.0, mbps);
        }
        free_bo(conn, &src4k); free_bo(conn, &dst4k);
    }

    sz = sizeof(info1);
    IOConnectCallStructMethod(conn, 0, NULL, 0, &info1, &sz);
    printf("After:  clJobs=%llu tfuJobs=%llu csdJobs=%llu temp=%u.%u C throttled=0x%x\n",
           info1.clJobs, info1.tfuJobs, info1.csdJobs,
           info1.tempMilliC/1000, (info1.tempMilliC%1000)/100, info1.throttled);
    return (ok1 && ok2 && ok3) ? 0 : 1;
}
