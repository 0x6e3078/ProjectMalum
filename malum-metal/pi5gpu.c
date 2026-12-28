/* pi5gpu — Native macOS ARM64 Raspberry Pi 5 VideoCore VII (V3D 7.1) GPU,
 * Overclocking, Thermal Telemetry & Hardware Benchmark Utility.
 *
 * Talks directly to IOService:/IOResources/MalumV3DAccelerator via
 * IOAccelV3DUserClient (selectors 0..7 + zero-copy BO mapping).
 */
#include "../drivers/v3d71/v3d_jobs.h"
#include <stddef.h>
#include <stdint.h>

typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef mach_port_t task_port_t;
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef void *CFMutableDictionaryRef;
typedef void *pthread_t;
typedef struct { uint32_t numer; uint32_t denom; } mach_timebase_info_data_t;

#define KERN_SUCCESS 0
#define IO_OBJECT_NULL ((io_object_t)0)
#define kIOMapAnywhere 0x00000001u

extern void *__stderrp;
#define stderr __stderrp
extern int printf(const char *fmt, ...);
extern int fprintf(void *stream, const char *fmt, ...);
extern int strcmp(const char *a, const char *b);
extern int atoi(const char *s);
extern void *memset(void *p, int c, size_t n);
extern mach_port_t mach_task_self_;
#define mach_task_self() mach_task_self_
extern uint64_t mach_absolute_time(void);
extern kern_return_t mach_timebase_info(mach_timebase_info_data_t *info);
extern int pthread_create(pthread_t *th, const void *attr, void *(*fn)(void *), void *arg);
extern int pthread_join(pthread_t th, void **ret);

extern const mach_port_t kIOMasterPortDefault;
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t masterPort, CFMutableDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallMethod(io_connect_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, const void *inStruct, size_t inStructCnt,
    uint64_t *out, uint32_t *outCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallStructMethod(io_connect_t conn, uint32_t sel,
    const void *inStruct, size_t inStructCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallScalarMethod(io_connect_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, uint64_t *out, uint32_t *outCnt);
extern kern_return_t IOConnectMapMemory64(io_connect_t conn, uint32_t memoryType,
    task_port_t intoTask, mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, uint32_t options);

static double now_sec(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return (double)t * (double)tb.numer / ((double)tb.denom * 1e9);
}

static io_connect_t open_v3d(void) {
    io_service_t svc =
        IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("MalumV3DAccelerator"));
    if (!svc) {
        fprintf(stderr, "error: MalumV3DAccelerator not found in IORegistry\n");
        return IO_OBJECT_NULL;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "error: IOServiceOpen(MalumV3DAccelerator) failed: 0x%x\n", kr);
        return IO_OBJECT_NULL;
    }
    return conn;
}

static int get_info(io_connect_t conn, MalumGpuInfo *out) {
    size_t outSz = sizeof(*out);
    memset(out, 0, outSz);
    kern_return_t kr = IOConnectCallStructMethod(conn, MALUM_GPU_INFO, NULL, 0, out, &outSz);
    return kr == KERN_SUCCESS && outSz == sizeof(*out) ? 0 : -1;
}

static void print_info(const MalumGpuInfo *in) {
    printf("=== Raspberry Pi 5 (BCM2712) + VideoCore VII (V3D %u.%u.%u) ===\n",
           in->ver / 10, in->ver % 10, in->iprev);
    printf("  Board Rev       : 0x%06x\n", in->board_rev);
    printf("  GPU Silicon     : HUB_ID0=0x%08x  QPUs=%u (%u SIMD16 FP32 lanes)  MMU=%u-bit VA/%u-bit PA\n",
           in->hub_ident0, in->total_qpus, in->total_qpus * 16, in->va_width, in->pa_width);
    printf("  ARM CPU Clock   : %u MHz (measured %u MHz, ceiling %u MHz)\n", in->arm_cur_hz / 1000000,
           in->arm_meas_hz / 1000000, in->arm_max_hz / 1000000);
    printf("  V3D GPU Clock   : %u MHz (measured %u MHz, ceiling %u MHz)\n", in->v3d_cur_hz / 1000000,
           in->v3d_meas_hz / 1000000, in->v3d_max_hz / 1000000);
    printf("  Die Temperature : %u.%u C  (throttled=0x%x)\n", in->temp_millic / 1000,
           (in->temp_millic % 1000) / 100, in->throttled);
    printf("  Boot Self-Tests : TFU=%s (%u MB/s R+W) | 16-QPU CSD=%s (%u.%u GFLOPS)\n",
           in->self_test_pass ? "PASS" : "FAIL", in->self_test_mbps, in->csd_self_test_pass ? "PASS" : "FAIL",
           in->csd_gflops_x10 / 10, in->csd_gflops_x10 % 10);
    printf("  Job Totals      : TFU=%llu  CL=%llu  CSD=%llu\n", in->tfu_jobs, in->cl_jobs, in->csd_jobs);
}

/* 4-core NEON FP32 FMA CPU benchmark thread */
struct CpuBenchArg {
    uint64_t iters;
    float sink;
};

static void *cpu_fma_worker(void *p) {
    struct CpuBenchArg *a = (struct CpuBenchArg *)p;
    typedef float v4f __attribute__((vector_size(16)));
    v4f v0 = {1.0001f, 1.0002f, 1.0003f, 1.0004f};
    v4f v1 = {0.9999f, 0.9998f, 0.9997f, 0.9996f};
    v4f v2 = {1.0005f, 1.0006f, 1.0007f, 1.0008f};
    v4f v3 = {0.9995f, 0.9994f, 0.9993f, 0.9992f};
    v4f m  = {1.000001f, 1.000001f, 1.000001f, 1.000001f};
    v4f c  = {0.000001f, 0.000001f, 0.000001f, 0.000001f};
    for (uint64_t i = 0; i < a->iters; ++i) {
        v0 = v0 * m + c;
        v1 = v1 * m + c;
        v2 = v2 * m + c;
        v3 = v3 * m + c;
    }
    v4f s = v0 + v1 + v2 + v3;
    a->sink = s[0] + s[1] + s[2] + s[3];
    return NULL;
}

/* Closing the client releases any allocations left on an error path. */
static int allocate_buffer(io_connect_t conn, uint64_t size, uint32_t *handle, uint32_t *va) {
    uint64_t reply[3] = {0};
    uint32_t count = 3;
    if (IOConnectCallScalarMethod(conn, MALUM_CREATE_BUFFER, &size, 1, reply, &count) || count != 3 ||
        !reply[0] || reply[0] > UINT32_MAX || reply[1] > UINT32_MAX || reply[2] < size)
        return 1;
    *handle = (uint32_t)reply[0];
    *va = (uint32_t)reply[1];
    return 0;
}

static int run_bench(io_connect_t conn) {
    MalumGpuInfo info;
    if (get_info(conn, &info) != 0) return 1;
    print_info(&info);
    printf("\n--- Running Hardware Benchmarks ---\n");

    /* 1. 4-Core Cortex-A76 NEON FP32 FMA */
    {
        const int nthr = 4;
        const uint64_t iters = 25000000ULL; /* 4 vec * 4 lanes * 2 FLOP = 32 FLOPs/iter -> 3.2 GFLOPs total */
        pthread_t th[4];
        struct CpuBenchArg args[4];
        double t0 = now_sec();
        for (int i = 0; i < nthr; ++i) {
            args[i].iters = iters;
            pthread_create(&th[i], NULL, cpu_fma_worker, &args[i]);
        }
        float sink = 0;
        for (int i = 0; i < nthr; ++i) {
            pthread_join(th[i], NULL);
            sink += args[i].sink;
        }
        double dt = now_sec() - t0;
        double gflops = (double)(nthr * iters * 32ULL) / (dt * 1e9);
        printf("[CPU 4x Cortex-A76 NEON FP32] 3.20 GFLOP in %.3f s -> %.2f GFLOPS (chk=%.2f)\n",
               dt, gflops, sink);
    }

    /* 2. V3D 7.1 Hardware TFU 1024x768 BGRA8888 2D Blit (120 frames = 720 MiB R+W) */
    {
        const uint32_t W = 1024, H = 768, BYTES = W * H * 4;
        uint32_t srcH, srcVa, dstH, dstVa;
        if (allocate_buffer(conn, BYTES, &srcH, &srcVa) || allocate_buffer(conn, BYTES, &dstH, &dstVa))
            return 1;
        mach_vm_address_t srcMap = 0, dstMap = 0;
        mach_vm_size_t srcSz = 0, dstSz = 0;
        if (IOConnectMapMemory64(conn, srcH, mach_task_self(), &srcMap, &srcSz, kIOMapAnywhere) ||
            IOConnectMapMemory64(conn, dstH, mach_task_self(), &dstMap, &dstSz, kIOMapAnywhere) || !srcMap ||
            !dstMap || srcSz < BYTES || dstSz < BYTES)
            return 1;
        uint32_t *sp = (uint32_t *)(uintptr_t)srcMap;
        uint32_t *dp = (uint32_t *)(uintptr_t)dstMap;
        for (uint32_t i = 0; i < W * H; ++i) {
            sp[i] = 0xFF112233u ^ i;
            dp[i] = 0;
        }
        uint64_t sSync = srcH, dSync = dstH;
        if (IOConnectCallScalarMethod(conn, MALUM_SYNC_BUFFER, &sSync, 1, NULL, NULL)) return 1;
        if (IOConnectCallScalarMethod(conn, MALUM_SYNC_BUFFER, &dSync, 1, NULL, NULL)) return 1;

        MalumTfuJob tfu;
        memset(&tfu, 0, sizeof(tfu));
        tfu.iia = srcVa;
        tfu.iis = W;
        tfu.ioa = dstVa;
        tfu.ios = (H << 16) | W;
        tfu.ioc = (0u << 12) | (W << 16);
        tfu.icfg = (0u << 23) | (101u << 16);

        const int N = 120;
        uint64_t hwUsTotal = 0;
        double t0 = now_sec();
        for (int f = 0; f < N; ++f) {
            uint64_t dtUs = 0;
            uint32_t oc = 1;
            if (IOConnectCallMethod(conn, MALUM_SUBMIT_TFU, NULL, 0, &tfu, sizeof(tfu), &dtUs, &oc, NULL,
                                    NULL) ||
                oc != 1)
                return 1;
            hwUsTotal += dtUs;
        }
        double wall = now_sec() - t0;
        if (IOConnectCallScalarMethod(conn, MALUM_SYNC_BUFFER, &dSync, 1, NULL, NULL)) return 1;
        uint32_t bad = 0;
        for (uint32_t i = 0; i < W * H; ++i)
            if (dp[i] != sp[i]) bad++;
        if (wall <= 0) return 1;
        double fps = (double)N / wall;
        double mbps = ((double)N * BYTES * 2.0) / (wall * 1e6);
        printf("[GPU V3D 7.1 TFU HW BLIT]     %d x 1024x768 BGRA8 in %.3f s -> %.1f copies/s | %.0f MB/s R+W "
               "(hw avg %.0f us, err=%u)\n",
               N, wall, fps, mbps, (double)hwUsTotal / N, bad);
        uint64_t f1 = srcH, f2 = dstH;
        if (IOConnectCallScalarMethod(conn, MALUM_RELEASE_BUFFER, &f1, 1, NULL, NULL)) return 1;
        if (IOConnectCallScalarMethod(conn, MALUM_RELEASE_BUFFER, &f2, 1, NULL, NULL)) return 1;
        if (bad) return 1;
    }

    /* 3. V3D 7.1 Hardware 16-QPU SIMD16 FP32 Compute Shader (CSD) */
    {
        uint32_t shH, shVa, unH, unVa;
        if (allocate_buffer(conn, 16384, &shH, &shVa) || allocate_buffer(conn, 4096, &unH, &unVa)) return 1;
        mach_vm_address_t shMap = 0;
        mach_vm_size_t shSz = 0;
        if (IOConnectMapMemory64(conn, shH, mach_task_self(), &shMap, &shSz, kIOMapAnywhere) || !shMap ||
            shSz < 16384)
            return 1;
        uint64_t *code = (uint64_t *)(uintptr_t)shMap;
        const uint32_t kFma = 512, kWgs = 1024, kBatchesPerWg = 16, kTotalBatches = kWgs * kBatchesPerWg;
        uint32_t n = 0;
        for (uint32_t i = 0; i < kFma; ++i) {
            uint64_t b = (i & 3u) * 4u;
            uint64_t ra = b, rb = b + 1, rc = b + 2, rd = b + 3;
            code[n++] = (21ULL << 58) | (rc << 38) | (ra << 32) | (5ULL << 24) |
                        (rc << 18) | (rd << 12) | (ra << 6) | rb;
        }
        /* one thread switch ends it: a second would reach the next thread on the same QPU */
        code[n++] = 0x38200000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        uint64_t sSync = shH;
        if (IOConnectCallScalarMethod(conn, MALUM_SYNC_BUFFER, &sSync, 1, NULL, NULL)) return 1;

        MalumCsdJob csd;
        memset(&csd, 0, sizeof(csd));
        csd.cfg[0] = (kWgs << 16);
        csd.cfg[1] = (1u << 16);
        csd.cfg[2] = (1u << 16);
        csd.cfg[3] = (1u << 26) | (15u << 20) | ((kBatchesPerWg - 1u) << 12) | (1u << 8) | 0u;
        csd.cfg[4] = (info.iprev >= 6u) ? kTotalBatches : (kTotalBatches - 1u);
        csd.cfg[5] = shVa | 0x6u;
        csd.cfg[6] = unVa;

        const int D = 16; /* 16 * 268.4M = 4.295 GFLOPs */
        uint64_t hwUs = 0;
        double t0 = now_sec();
        for (int d = 0; d < D; ++d) {
            uint64_t dt = 0; uint32_t outc = 1;
            if (IOConnectCallMethod(conn, MALUM_SUBMIT_CSD, NULL, 0, &csd, sizeof(csd), &dt, &outc, NULL,
                                    NULL) ||
                outc != 1)
                return 1;
            hwUs += dt;
        }
        double wall = now_sec() - t0;
        if (!hwUs || wall <= 0) return 1;
        double totalFlops = (double)D * kTotalBatches * 16.0 * kFma * 2.0;
        printf("[GPU V3D 7.1 16-QPU CSD FP32] %.2f GFLOP in %.3f s -> %.1f GFLOPS (wall) | %.1f GFLOPS (GPU hw %.1f ms)\n",
               totalFlops / 1e9, wall, totalFlops / (wall * 1e9),
               totalFlops / ((double)hwUs * 1e3), (double)hwUs / 1000.0);

        uint64_t f1 = shH, f2 = unH;
        if (IOConnectCallScalarMethod(conn, MALUM_RELEASE_BUFFER, &f1, 1, NULL, NULL)) return 1;
        if (IOConnectCallScalarMethod(conn, MALUM_RELEASE_BUFFER, &f2, 1, NULL, NULL)) return 1;
    }

    if (get_info(conn, &info)) return 1;
    printf("\nPost-Bench Thermal: %u.%u C | ARM=%u MHz | V3D=%u MHz | throttled=0x%x\n",
           info.temp_millic / 1000, (info.temp_millic % 1000) / 100, info.arm_meas_hz / 1000000,
           info.v3d_meas_hz / 1000000, info.throttled);
    return 0;
}

int main(int argc, char **argv) {
    io_connect_t conn = open_v3d();
    if (!conn) return 1;

    int rc = 0;
    if (argc < 2 || strcmp(argv[1], "info") == 0) {
        MalumGpuInfo info;
        if (get_info(conn, &info) == 0) print_info(&info);
        else rc = 1;
    } else if (strcmp(argv[1], "bench") == 0) {
        rc = run_bench(conn);
        if (rc) fprintf(stderr, "GPU benchmark failed\n");
    } else if (strcmp(argv[1], "oc") == 0 && argc >= 4) {
        uint64_t in2[2] = { (uint64_t)atoi(argv[2]), (uint64_t)atoi(argv[3]) };
        uint64_t out2[2] = { 0, 0 };
        uint32_t oc = 2;
        kern_return_t kr = IOConnectCallScalarMethod(conn, MALUM_SET_CLOCKS, in2, 2, out2, &oc);
        if (kr == KERN_SUCCESS) {
            printf("SET_CLOCKS OK -> ARM=%llu MHz  V3D=%llu MHz\n", out2[0], out2[1]);
        } else {
            fprintf(stderr, "SET_CLOCKS failed: 0x%x\n", kr);
            rc = 1;
        }
    } else {
        fprintf(stderr, "usage: pi5gpu [info | bench | oc <arm_mhz> <v3d_mhz>]\n");
        rc = 2;
    }

    IOServiceClose(conn);
    return rc;
}
