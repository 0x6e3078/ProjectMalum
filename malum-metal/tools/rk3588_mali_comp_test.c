/* Silicon pixel-exact verification & 1080p throughput test for Mesa-26.3.2 Valhall compositor kernels.
 *
 * Exercises all 5 compiled Mali-G610 compute shaders (clear_bgra8, clear_rgba16f, quad_bgra8,
 * quad_rgba16f, and full 1920x1080 blit_16f_to_bgra8) on real ROCK 5B hardware against an exact
 * CPU float reference implementation.
 */

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../malum-kext/rk3588_mali_uapi.h"
#include "malum_mali_programs.h"

static uint64_t cs_move48(uint8_t dst, uint64_t imm) {
    return (1ULL << 56) | ((uint64_t)dst << 48) | (imm & 0x0000FFFFFFFFFFFFULL);
}
static uint64_t cs_move32(uint8_t dst, uint32_t imm) {
    return (2ULL << 56) | ((uint64_t)dst << 48) | (uint64_t)imm;
}
static uint64_t cs_req_resource(uint32_t bits) { return (34ULL << 56) | (uint64_t)bits; }
static uint64_t cs_set_sb_entry(uint8_t ep, uint8_t other) {
    return (23ULL << 56) | (uint64_t)(ep & 0xFu) | ((uint64_t)(other & 0xFu) << 4);
}
static uint64_t cs_run_compute(uint16_t task_inc, uint8_t axis) {
    return (4ULL << 56) | ((uint64_t)(axis & 3u) << 14) | (uint64_t)(task_inc & 0x3FFFu);
}
static uint32_t pack_wg(uint32_t x, uint32_t y, uint32_t z) {
    return (((x - 1u) & 0x3FFu) << 0) | (((y - 1u) & 0x3FFu) << 10) | (((z - 1u) & 0x3FFu) << 20);
}

static uint16_t f32_to_f16(float f) {
    __fp16 h = (__fp16)f;
    uint16_t u = 0;
    memcpy(&u, &h, sizeof(u));
    return u;
}

static float f16_to_f32(uint16_t u) {
    __fp16 h = 0;
    memcpy(&h, &u, sizeof(h));
    return (float)h;
}

static float lin_to_srgb(float c) {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    return (c <= 0.0031308f) ? (c * 12.92f) : (1.055f * powf(c, 1.0f / 2.4f) - 0.055f);
}

static float srgb_to_lin(float c) {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    return (c <= 0.04045f) ? (c / 12.92f) : powf((c + 0.055f) / 1.055f, 2.4f);
}

static uint8_t clamp_u8(float f) {
    if (f <= 0.0f) return 0u;
    if (f >= 1.0f) return 255u;
    return (uint8_t)(f * 255.0f + 0.5f);
}

typedef struct {
    uint32_t handle;
    uint64_t gpu_va;
    void *cpu;
    uint64_t size;
} Bo;

static int alloc_bo(io_connect_t conn, uint64_t bytes, uint32_t flags, Bo *out) {
    const uint64_t in[2] = {bytes, flags};
    uint64_t res[3] = {0, 0, 0};
    uint32_t cnt = 3;
    kern_return_t kr = IOConnectCallScalarMethod(conn, MALUM_MALI_BO_ALLOC, in, 2, res, &cnt);
    if (kr != KERN_SUCCESS || cnt != 3) return 0;
    mach_vm_address_t addr = 0;
    mach_vm_size_t msz = 0;
    const IOOptionBits opts = kIOMapAnywhere | ((flags & MALUM_MALI_BO_UNCACHED) ? kIOMapWriteThruCache : kIOMapCopybackCache);
    kr = IOConnectMapMemory64(conn, (uint32_t)res[0], mach_task_self(), &addr, &msz, opts);
    if (kr != KERN_SUCCESS || !addr || msz < res[2]) return 0;
    out->handle = (uint32_t)res[0];
    out->gpu_va = res[1];
    out->cpu = (void *)(uintptr_t)addr;
    out->size = res[2];
    return 1;
}

static void free_bo(io_connect_t conn, const Bo *b) {
    if (!b->handle) return;
    const uint64_t h = b->handle;
    IOConnectCallScalarMethod(conn, MALUM_MALI_BO_FREE, &h, 1, NULL, NULL);
}

typedef struct {
    io_connect_t conn;
    Bo shader_bo;
    Bo desc_bo;
    uint64_t spd_va[5];
    uint64_t tsd_va;
} MaliCtx;

static int dispatch_2d(MaliCtx *ctx, int prog_idx, const MaliCompiledProgram *prog, const void *args,
                       size_t args_bytes, uint32_t w, uint32_t h, const uint32_t *extra_bos, uint32_t extra_cnt,
                       uint64_t *out_us) {
    uint8_t *desc = (uint8_t *)ctx->desc_bo.cpu;
    const uint32_t fau_off = 0x400u;
    memset(desc + fau_off, 0, 512u);
    memcpy(desc + fau_off, args, args_bytes);

    const uint32_t gx = (w + prog->wg_x - 1u) / prog->wg_x;
    const uint32_t gy = (h + prog->wg_y - 1u) / prog->wg_y;
    const uint64_t fau_ptr = (ctx->desc_bo.gpu_va + fau_off) | ((uint64_t)prog->fau_slots << 56);

    MalumMaliCsfSubmit req;
    memset(&req, 0, sizeof(req));
    req.timeout_us = 2000000u;
    req.bo_handles[req.bo_count++] = ctx->shader_bo.handle;
    req.bo_handles[req.bo_count++] = ctx->desc_bo.handle;
    for (uint32_t i = 0; i < extra_cnt; ++i) req.bo_handles[req.bo_count++] = extra_bos[i];

    uint32_t n = 0;
    req.cmds[n++] = cs_req_resource(1u);
    req.cmds[n++] = cs_set_sb_entry(0u, 0u);
    req.cmds[n++] = cs_move48(0u, 0ULL);
    req.cmds[n++] = cs_move32(8u, (uint32_t)(fau_ptr & 0xFFFFFFFFULL));
    req.cmds[n++] = cs_move32(9u, (uint32_t)(fau_ptr >> 32));
    req.cmds[n++] = cs_move48(16u, ctx->spd_va[prog_idx]);
    req.cmds[n++] = cs_move48(24u, ctx->tsd_va);
    req.cmds[n++] = cs_move32(32u, 0u);
    req.cmds[n++] = cs_move32(33u, pack_wg(prog->wg_x, prog->wg_y, prog->wg_z));
    req.cmds[n++] = cs_move32(34u, 0u);
    req.cmds[n++] = cs_move32(35u, 0u);
    req.cmds[n++] = cs_move32(36u, 0u);
    req.cmds[n++] = cs_move32(37u, gx);
    req.cmds[n++] = cs_move32(38u, gy);
    req.cmds[n++] = cs_move32(39u, 1u);
    req.cmds[n++] = cs_run_compute(1u, 0u);
    req.cmd_count = n;

    uint64_t sub_out[2] = {0, 0};
    uint32_t sub_cnt = 2;
    kern_return_t kr = IOConnectCallMethod(ctx->conn, MALUM_MALI_SUBMIT_CSF, NULL, 0, &req, sizeof(req),
                                           sub_out, &sub_cnt, NULL, NULL);
    if (kr != KERN_SUCCESS || sub_cnt != 2) {
        fprintf(stderr, "FAIL: dispatch %s (%ux%u, grid=%ux%u) -> 0x%x\n", prog->name, w, h, gx, gy, kr);
        return 0;
    }
    if (out_us) *out_us = sub_out[1];
    return 1;
}

static int diff_bgra(uint32_t a, uint32_t b) {
    int maxd = 0;
    for (int s = 0; s < 32; s += 8) {
        int d = abs((int)((a >> s) & 0xFFu) - (int)((b >> s) & 0xFFu));
        if (d > maxd) maxd = d;
    }
    return maxd;
}

int main(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RavynRk3588Accelerator"));
    if (!svc) {
        fprintf(stderr, "FAIL: RavynRk3588Accelerator not found\n");
        return 1;
    }
    MaliCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &ctx.conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || !ctx.conn) {
        fprintf(stderr, "FAIL: IOServiceOpen -> 0x%x\n", kr);
        return 1;
    }

    if (!alloc_bo(ctx.conn, 65536, MALUM_MALI_BO_EXEC, &ctx.shader_bo) ||
        !alloc_bo(ctx.conn, 16384, 0, &ctx.desc_bo)) {
        fprintf(stderr, "FAIL: shader/desc BO alloc\n");
        return 1;
    }

    const MaliCompiledProgram *progs[5] = {
        &k_mali_clear_bgra8_prog,
        &k_mali_clear_rgba16f_prog,
        &k_mali_blit_16f_to_bgra8_prog,
        &k_mali_quad_bgra8_prog,
        &k_mali_quad_rgba16f_prog,
    };

    memset(ctx.desc_bo.cpu, 0, (size_t)ctx.desc_bo.size);
    uint32_t code_off = 0u;
    for (int i = 0; i < 5; ++i) {
        const size_t bytes = (size_t)progs[i]->qwords * 8u;
        memcpy((uint8_t *)ctx.shader_bo.cpu + code_off, progs[i]->code, bytes);
        uint32_t *spd = (uint32_t *)((uint8_t *)ctx.desc_bo.cpu + (size_t)i * 64u);
        const uint64_t bin_va = ctx.shader_bo.gpu_va + code_off;
        spd[0] = 8u | (1u << 4) | ((uint32_t)(progs[i]->reg_alloc & 3u) << 30);
        spd[1] = progs[i]->preload;
        spd[2] = (uint32_t)(bin_va & 0xFFFFFFFFULL);
        spd[3] = (uint32_t)(bin_va >> 32);
        ctx.spd_va[i] = ctx.desc_bo.gpu_va + (uint64_t)i * 64u;
        code_off = (code_off + (uint32_t)bytes + 63u) & ~63u;
    }
    uint32_t *tsd = (uint32_t *)((uint8_t *)ctx.desc_bo.cpu + 0x200u);
    tsd[1] = 31u; /* MALI_LOCAL_STORAGE_NO_WORKGROUP_MEM */
    ctx.tsd_va = ctx.desc_bo.gpu_va + 0x200u;

    /* Test 1: mali_clear_bgra8 sub-rect */
    Bo dst_bo = {0}, src_bo = {0}, f16_bo = {0};
    if (!alloc_bo(ctx.conn, 1920ULL * 1080ULL * 4ULL, 0, &dst_bo) ||
        !alloc_bo(ctx.conn, 512ULL * 256ULL * 4ULL, 0, &src_bo) ||
        !alloc_bo(ctx.conn, 1920ULL * 1080ULL * 8ULL, 0, &f16_bo)) {
        fprintf(stderr, "FAIL: image BO alloc\n");
        return 1;
    }

    uint32_t *dst32 = (uint32_t *)dst_bo.cpu;
    for (uint32_t i = 0; i < 512u * 256u; ++i) dst32[i] = 0x11223344u;
    MaliClearBgra8Args c8 = {dst_bo.gpu_va, 512u, 37u, 29u, 251u, 113u, 0xFF4488CCu};
    uint64_t us = 0;
    if (!dispatch_2d(&ctx, 0, progs[0], &c8, sizeof(c8), c8.w, c8.h, &dst_bo.handle, 1, &us)) return 1;
    for (uint32_t y = 0; y < 256u; ++y) {
        for (uint32_t x = 0; x < 512u; ++x) {
            const int inside = (x >= c8.x0 && x < c8.x0 + c8.w && y >= c8.y0 && y < c8.y0 + c8.h);
            const uint32_t exp = inside ? c8.bgra : 0x11223344u;
            if (dst32[y * 512u + x] != exp) {
                fprintf(stderr, "FAIL clear_bgra8 at (%u,%u): got 0x%08x exp 0x%08x\n",
                        x, y, dst32[y * 512u + x], exp);
                return 1;
            }
        }
    }
    printf("PASS Test 1: mali_clear_bgra8 (251x113 sub-rect exact, %llu us)\n", (unsigned long long)us);

    /* Test 2: mali_clear_rgba16f sub-rect */
    uint64_t *f16_64 = (uint64_t *)f16_bo.cpu;
    for (uint32_t i = 0; i < 256u * 128u; ++i) f16_64[i] = 0x0102030405060708ULL;
    const uint32_t rg16 = (uint32_t)f32_to_f16(0.25f) | ((uint32_t)f32_to_f16(0.5f) << 16);
    const uint32_t ba16 = (uint32_t)f32_to_f16(0.75f) | ((uint32_t)f32_to_f16(1.0f) << 16);
    const uint64_t exp16 = (uint64_t)rg16 | ((uint64_t)ba16 << 32);
    MaliClearRgba16fArgs c16 = {f16_bo.gpu_va, 256u, 11u, 13u, 137u, 71u, rg16, ba16, 0u};
    if (!dispatch_2d(&ctx, 1, progs[1], &c16, sizeof(c16), c16.w, c16.h, &f16_bo.handle, 1, &us)) return 1;
    for (uint32_t y = 0; y < 128u; ++y) {
        for (uint32_t x = 0; x < 256u; ++x) {
            const int inside = (x >= c16.x0 && x < c16.x0 + c16.w && y >= c16.y0 && y < c16.y0 + c16.h);
            const uint64_t exp = inside ? exp16 : 0x0102030405060708ULL;
            if (f16_64[y * 256u + x] != exp) {
                fprintf(stderr, "FAIL clear_rgba16f at (%u,%u)\n", x, y);
                return 1;
            }
        }
    }
    printf("PASS Test 2: mali_clear_rgba16f (137x71 sub-rect exact, %llu us)\n", (unsigned long long)us);

    /* Test 3: mali_quad_bgra8 textured bilinear + SOVER blend vs CPU float reference */
    uint32_t *src32 = (uint32_t *)src_bo.cpu;
    for (uint32_t y = 0; y < 64u; ++y) {
        for (uint32_t x = 0; x < 64u; ++x) {
            uint8_t a = (uint8_t)(64u + (x * 191u) / 63u);
            uint8_t r = (uint8_t)((x * a) / 63u);
            uint8_t g = (uint8_t)((y * a) / 63u);
            uint8_t b = (uint8_t)(((63u - x) * a) / 63u);
            src32[y * 64u + x] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        }
    }
    for (uint32_t i = 0; i < 256u * 256u; ++i) dst32[i] = 0xFF204060u;
    MaliQuadArgs q8 = {
        dst_bo.gpu_va, src_bo.gpu_va, 256u, 64u,
        16u, 20u, 128u, 128u, 64u, 64u,
        MALI_QUAD_F_SOVER | MALI_QUAD_F_BILINEAR, 0u,
        0.25f, 0.25f, 0.5f, 0.5f,
        0.8f, 0.9f, 1.0f, 0.75f
    };
    uint32_t qbos[2] = {dst_bo.handle, src_bo.handle};
    if (!dispatch_2d(&ctx, 3, progs[3], &q8, sizeof(q8), q8.w, q8.h, qbos, 2, &us)) return 1;
    int max_err = 0;
    for (uint32_t ly = 0; ly < q8.h; ++ly) {
        for (uint32_t lx = 0; lx < q8.w; ++lx) {
            float uf = q8.u0 + lx * q8.du_dx - 0.5f;
            float vf = q8.v0 + ly * q8.dv_dy - 0.5f;
            int ix0 = (int)floorf(uf), iy0 = (int)floorf(vf);
            float fx = uf - ix0, fy = vf - iy0;
            float acc[4] = {0, 0, 0, 0};
            const float wx[2] = {1.0f - fx, fx}, wy[2] = {1.0f - fy, fy};
            for (int dy = 0; dy < 2; ++dy) {
                int cy = iy0 + dy; if (cy < 0) cy = 0; if (cy > 63) cy = 63;
                for (int dx = 0; dx < 2; ++dx) {
                    int cx = ix0 + dx; if (cx < 0) cx = 0; if (cx > 63) cx = 63;
                    uint32_t p = src32[cy * 64 + cx];
                    float w = wx[dx] * wy[dy];
                    acc[0] += ((p >> 16) & 255u) / 255.0f * w;
                    acc[1] += ((p >> 8) & 255u) / 255.0f * w;
                    acc[2] += (p & 255u) / 255.0f * w;
                    acc[3] += ((p >> 24) & 255u) / 255.0f * w;
                }
            }
            float sr = acc[0] * q8.col_r, sg = acc[1] * q8.col_g, sb = acc[2] * q8.col_b, sa = acc[3] * q8.col_a;
            float ia = 1.0f - (sa < 0.0f ? 0.0f : (sa > 1.0f ? 1.0f : sa));
            float or_ = sr + (0x20 / 255.0f) * ia, og = sg + (0x40 / 255.0f) * ia, ob = sb + (0x60 / 255.0f) * ia, oa = sa + ia;
            uint32_t exp = ((uint32_t)clamp_u8(oa) << 24) | ((uint32_t)clamp_u8(or_) << 16) |
                           ((uint32_t)clamp_u8(og) << 8) | clamp_u8(ob);
            int d = diff_bgra(dst32[(q8.y0 + ly) * 256u + (q8.x0 + lx)], exp);
            if (d > max_err) max_err = d;
        }
    }
    if (max_err > 1) {
        fprintf(stderr, "FAIL quad_bgra8 bilinear+SOVER max_err=%d (>1)\n", max_err);
        return 1;
    }
    printf("PASS Test 3: mali_quad_bgra8 (128x128 bilinear+SOVER max_err=%d/255, %llu us)\n", max_err, (unsigned long long)us);

    /* Test 4: mali_quad_rgba16f (BGRA8 sRGB -> RGBA16F linear + SOVER) */
    for (uint32_t i = 0; i < 64u * 64u; ++i) {
        uint16_t *p = (uint16_t *)((uint8_t *)f16_bo.cpu + i * 8u);
        p[0] = f32_to_f16(0.1f); p[1] = f32_to_f16(0.2f); p[2] = f32_to_f16(0.3f); p[3] = f32_to_f16(1.0f);
    }
    MaliQuadArgs q16 = {
        f16_bo.gpu_va, src_bo.gpu_va, 64u, 64u, 0u, 0u, 64u, 64u, 64u, 64u,
        MALI_QUAD_F_SOVER, 0u, 0.5f, 0.5f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f
    };
    uint32_t q16bos[2] = {f16_bo.handle, src_bo.handle};
    if (!dispatch_2d(&ctx, 4, progs[4], &q16, sizeof(q16), 64u, 64u, q16bos, 2, &us)) return 1;
    float max_ferr = 0.0f;
    for (uint32_t y = 0; y < 64u; ++y) {
        for (uint32_t x = 0; x < 64u; ++x) {
            uint32_t sp = src32[y * 64u + x];
            float sr = srgb_to_lin(((sp >> 16) & 255u) / 255.0f);
            float sg = srgb_to_lin(((sp >> 8) & 255u) / 255.0f);
            float sb = srgb_to_lin((sp & 255u) / 255.0f);
            float sa = ((sp >> 24) & 255u) / 255.0f;
            float ia = 1.0f - sa;
            float exp[4] = {sr + 0.1f * ia, sg + 0.2f * ia, sb + 0.3f * ia, sa + ia};
            uint16_t *got = (uint16_t *)((uint8_t *)f16_bo.cpu + (y * 64u + x) * 8u);
            for (int c = 0; c < 4; ++c) {
                float e = fabsf(f16_to_f32(got[c]) - exp[c]);
                if (e > max_ferr) max_ferr = e;
            }
        }
    }
    if (max_ferr > 0.005f) {
        fprintf(stderr, "FAIL quad_rgba16f max_ferr=%.5f\n", max_ferr);
        return 1;
    }
    printf("PASS Test 4: mali_quad_rgba16f (64x64 sRGB->linear+SOVER max_err=%.5f, %llu us)\n", max_ferr, (unsigned long long)us);

    /* Test 5: Full 1920x1080 RGBA16F -> BGRA8 sRGB scanout blit (correctness + 10-run benchmark) */
    uint16_t *f16_px = (uint16_t *)f16_bo.cpu;
    for (uint32_t y = 0; y < 1080u; ++y) {
        uint16_t hg = f32_to_f16((float)y / 1079.0f);
        uint16_t ha = f32_to_f16(1.0f);
        for (uint32_t x = 0; x < 1920u; ++x) {
            size_t idx = ((size_t)y * 1920u + x) * 4u;
            f16_px[idx + 0] = f32_to_f16((float)x / 1919.0f);
            f16_px[idx + 1] = hg;
            f16_px[idx + 2] = f32_to_f16((float)((x ^ y) & 255u) / 255.0f);
            f16_px[idx + 3] = ha;
        }
    }
    memset(dst_bo.cpu, 0, 1920ULL * 1080ULL * 4ULL);
    MaliBlit16fToBgra8Args b1080 = {dst_bo.gpu_va, f16_bo.gpu_va, 1920u, 1920u, 0u, 0u, 1920u, 1080u};
    uint32_t bbos[2] = {dst_bo.handle, f16_bo.handle};
    uint64_t total_us = 0, min_us = ~0ULL;
    for (int it = 0; it < 10; ++it) {
        if (!dispatch_2d(&ctx, 2, progs[2], &b1080, sizeof(b1080), 1920u, 1080u, bbos, 2, &us)) return 1;
        if (it > 0) { /* skip 1 warmup */
            total_us += us;
            if (us < min_us) min_us = us;
        }
    }
    max_err = 0;
    for (uint32_t y = 0; y < 1080u; ++y) {
        uint8_t eg = clamp_u8(lin_to_srgb(f16_to_f32(f32_to_f16((float)y / 1079.0f))));
        for (uint32_t x = 0; x < 1920u; ++x) {
            size_t p = (size_t)y * 1920u + x;
            uint8_t er = clamp_u8(lin_to_srgb(f16_to_f32(f16_px[p * 4u + 0])));
            uint8_t eb = clamp_u8(lin_to_srgb(f16_to_f32(f16_px[p * 4u + 2])));
            uint32_t exp = 0xFF000000u | ((uint32_t)er << 16) | ((uint32_t)eg << 8) | eb;
            int d = diff_bgra(dst32[p], exp);
            if (d > max_err) max_err = d;
        }
    }
    if (max_err > 1) {
        fprintf(stderr, "FAIL 1080p blit_16f_to_bgra8 max_err=%d (>1)\n", max_err);
        return 1;
    }
    const double avg_ms = (double)total_us / 9000.0;
    const double min_ms = (double)min_us / 1000.0;
    printf("PASS Test 5: 1920x1080 blit_16f_to_bgra8 (2,073,600 px verified, max_err=%d/255) avg=%.2f ms min=%.2f ms (%.1f FPS @198MHz)\n",
           max_err, avg_ms, min_ms, 1000.0 / avg_ms);

    free_bo(ctx.conn, &f16_bo);
    free_bo(ctx.conn, &src_bo);
    free_bo(ctx.conn, &dst_bo);
    free_bo(ctx.conn, &ctx.desc_bo);
    free_bo(ctx.conn, &ctx.shader_bo);
    IOServiceClose(ctx.conn);
    printf("ALL 5 MESA-26.3.2 VALHALL COMPOSITOR KERNELS VERIFIED ON MALI-G610 SILICON!\n");
    return 0;
}
