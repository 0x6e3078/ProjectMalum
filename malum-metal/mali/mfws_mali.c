/* Radxa ROCK 5B (RK3588) ARM Mali-G610 MP4 WindowServer Hardware Compositor (Milestone B4b-2).
 *
 * Implements the mfws.h compositor contract + mfws_mali_present() over MALUM_MALI_* IOKit calls
 * using Mesa 26.3.2 Valhall Gen 10 compute shaders (malum_mali_programs.h). Batches up to 12
 * Mali-G610 dispatches per CSF submit and flushes cleanly before any CPU-only fallback draw.
 */

#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../malum-kext/rk3588_mali_uapi.h"
#include "malum_mali_programs.h"
#include "mfws.h"
#include "mfws_mali.h"
#include "mfws_mali_internal.h"

static inline uint64_t cs_move48(uint8_t dst, uint64_t imm) {
    return (1ULL << 56) | ((uint64_t)dst << 48) | (imm & 0x0000FFFFFFFFFFFFULL);
}
static inline uint64_t cs_move32(uint8_t dst, uint32_t imm) {
    return (2ULL << 56) | ((uint64_t)dst << 48) | (uint64_t)imm;
}
static inline uint64_t cs_wait(uint16_t mask) {
    return (3ULL << 56) | ((uint64_t)(mask & 0x00FFu) << 16);
}
static inline uint64_t cs_req_resource(uint32_t bits) { return (34ULL << 56) | (uint64_t)bits; }
static inline uint64_t cs_set_sb_entry(uint8_t ep, uint8_t other) {
    return (23ULL << 56) | (uint64_t)(ep & 7u) | ((uint64_t)(other & 7u) << 4);
}
static inline uint64_t cs_run_compute(uint16_t task_inc, uint8_t axis) {
    return (4ULL << 56) | ((uint64_t)(axis & 3u) << 14) | (uint64_t)(task_inc & 0x3FFFu);
}
static inline uint32_t pack_wg(uint32_t x, uint32_t y, uint32_t z) {
    return (((x - 1u) & 0x3FFu) << 0) | (((y - 1u) & 0x3FFu) << 10) | (((z - 1u) & 0x3FFu) << 20);
}
static inline uint16_t f32_to_f16(float f) {
    __fp16 h = (__fp16)f;
    uint16_t u = 0;
    memcpy(&u, &h, sizeof(u));
    return u;
}
static inline uint8_t clamp_u8(float f) {
    if (f <= 0.0f) return 0u;
    if (f >= 1.0f) return 255u;
    return (uint8_t)(f * 255.0f + 0.5f);
}

typedef struct {
    uint32_t handle;
    uint64_t gpu_va;
    uint8_t *cpu;
    uint64_t size;
} MaliBo;

static pthread_mutex_t g_mali_lock = PTHREAD_MUTEX_INITIALIZER;

static struct {
    int state; /* 0=uninit, 1=ready, -1=dead/disabled */
    io_connect_t conn;
    MaliBo shader_bo;
    MaliBo desc_bo;
    MaliBo stage_bo;
    uint64_t spd_va[MALI_PROG_COUNT];
    uint64_t tsd_va;
    const MaliCompiledProgram *progs[MALI_PROG_COUNT];

    /* Open batch state */
    MalumMaliCsfSubmit req;
    uint32_t batch_draws;
    uint32_t stage_used;

    /* Telemetry */
    uint64_t total_draws;
    uint64_t total_clears;
    uint64_t total_presents;
    uint64_t total_submits;
    uint64_t total_gpu_us;
    uint64_t total_pixels;
    uint64_t dec_op[MFWS_OP_COUNT];
    uint64_t dec_blend;
    uint64_t dec_quad;
    uint64_t dec_fmt;
    uint64_t dec_cprog;
    uint64_t dec_other;
    uint32_t last_dec_op_sig; /* (op<<16)|(in0<<8)|tf */
    uint32_t last_dec_blend_sig;
    uint32_t last_dec_qcnt;
    uint32_t last_dec_fmt;
    char stats_buf[384];
} g_mali;

void mfws_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1u, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf) - 1u) n = (int)(sizeof(buf) - 2u);
    buf[n++] = '\n';
    int fd = open("/private/tmp/mfws.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        (void)write(fd, buf, (size_t)n);
        close(fd);
    }
}

static int mali_alloc_bo(io_connect_t conn, uint64_t bytes, uint32_t flags, MaliBo *out) {
    const uint64_t in[2] = {bytes, flags};
    uint64_t res[3] = {0, 0, 0};
    uint32_t cnt = 3;
    if (IOConnectCallScalarMethod(conn, MALUM_MALI_BO_ALLOC, in, 2, res, &cnt) != KERN_SUCCESS || cnt != 3) {
        return 0;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t msz = 0;
    const IOOptionBits opts =
        kIOMapAnywhere | ((flags & MALUM_MALI_BO_UNCACHED) ? kIOMapWriteThruCache : kIOMapCopybackCache);
    if (IOConnectMapMemory64(conn, (uint32_t)res[0], mach_task_self(), &addr, &msz, opts) != KERN_SUCCESS ||
        !addr || msz < res[2]) {
        const uint64_t h = res[0];
        IOConnectCallScalarMethod(conn, MALUM_MALI_BO_FREE, &h, 1, NULL, NULL);
        return 0;
    }
    out->handle = (uint32_t)res[0];
    out->gpu_va = res[1];
    out->cpu = (uint8_t *)(uintptr_t)addr;
    out->size = res[2];
    return 1;
}

static void mali_reset_batch(void) {
    memset(&g_mali.req, 0, sizeof(g_mali.req));
    g_mali.req.timeout_us = 2000000u;
    g_mali.req.bo_handles[0] = g_mali.shader_bo.handle;
    g_mali.req.bo_handles[1] = g_mali.desc_bo.handle;
    g_mali.req.bo_count = 2u;
    g_mali.batch_draws = 0u;
    g_mali.stage_used = 0u;
}

static int mali_ensure_init(uint32_t conn_u32) {
    if (g_mali.state == 1) return 1;
    if (g_mali.state < 0) return 0;
    const char *env = getenv("MALUM_WS_GPU");
    if (env && env[0] == '0') {
        g_mali.state = -1;
        return 0;
    }
    if (!conn_u32) return 0;

    MalumMaliInfo info;
    size_t isz = sizeof(info);
    memset(&info, 0, sizeof(info));
    if (IOConnectCallStructMethod(conn_u32, MALUM_MALI_GET_INFO, NULL, 0, &info, &isz) != KERN_SUCCESS ||
        isz != sizeof(info) || (info.flags & MALUM_MALI_FLAG_COMPUTE_VERIFIED) == 0u) {
        g_mali.state = -1;
        return 0;
    }

    if (!mali_alloc_bo(conn_u32, 262144u, MALUM_MALI_BO_EXEC, &g_mali.shader_bo) ||
        !mali_alloc_bo(conn_u32, 16384u, 0u, &g_mali.desc_bo) ||
        !mali_alloc_bo(conn_u32, MALI_STAGE_BYTES, 0u, &g_mali.stage_bo)) {
        mfws_log("[mfws-mali] BO allocation failed; disabling Mali GPU compositor");
        g_mali.state = -1;
        return 0;
    }

    g_mali.progs[MALI_PROG_CLEAR_BGRA8] = &k_mali_clear_bgra8_prog;
    g_mali.progs[MALI_PROG_CLEAR_RGBA16F] = &k_mali_clear_rgba16f_prog;
    g_mali.progs[MALI_PROG_BLIT_16F_TO_BGRA8] = &k_mali_blit_16f_to_bgra8_prog;
    g_mali.progs[MALI_PROG_QUAD_BGRA8] = &k_mali_quad_bgra8_prog;
    g_mali.progs[MALI_PROG_QUAD_RGBA16F] = &k_mali_quad_rgba16f_prog;
    g_mali.progs[MALI_PROG_QUAD_EXT_BGRA8] = &k_mali_quad_ext_bgra8_prog;
    g_mali.progs[MALI_PROG_QUAD_EXT_RGBA16F] = &k_mali_quad_ext_rgba16f_prog;
    g_mali.progs[MALI_PROG_QUAD2_BGRA8] = &k_mali_quad2_bgra8_prog;
    g_mali.progs[MALI_PROG_QUAD2_RGBA16F] = &k_mali_quad2_rgba16f_prog;
    g_mali.progs[MALI_PROG_GLASS_BGRA8] = &k_mali_glass_bgra8_prog;
    g_mali.progs[MALI_PROG_GLASS_RGBA16F] = &k_mali_glass_rgba16f_prog;
    g_mali.progs[MALI_PROG_VCM_BGRA8] = &k_mali_vcm_bgra8_prog;
    g_mali.progs[MALI_PROG_VCM_RGBA16F] = &k_mali_vcm_rgba16f_prog;
    g_mali.progs[MALI_PROG_BLUR_BGRA8] = &k_mali_blur_bgra8_prog;
    g_mali.progs[MALI_PROG_BLUR_RGBA16F] = &k_mali_blur_rgba16f_prog;

    memset(g_mali.desc_bo.cpu, 0, (size_t)g_mali.desc_bo.size);
    uint32_t code_off = 0u;
    for (int i = 0; i < MALI_PROG_COUNT; ++i) {
        const MaliCompiledProgram *p = g_mali.progs[i];
        const size_t bytes = (size_t)p->qwords * 8u;
        if (code_off + bytes > g_mali.shader_bo.size) {
            mfws_log("[mfws-mali] shader_bo overflow (%u + %zu > %llu)", code_off, bytes,
                     (unsigned long long)g_mali.shader_bo.size);
            g_mali.state = -1;
            return 0;
        }
        memcpy(g_mali.shader_bo.cpu + code_off, p->code, bytes);
        uint32_t *spd = (uint32_t *)(g_mali.desc_bo.cpu + (size_t)i * 64u);
        const uint64_t bin_va = g_mali.shader_bo.gpu_va + code_off;
        spd[0] = 8u | (1u << 4) | ((uint32_t)(p->reg_alloc & 3u) << 30);
        spd[1] = p->preload;
        spd[2] = (uint32_t)(bin_va & 0xFFFFFFFFULL);
        spd[3] = (uint32_t)(bin_va >> 32);
        g_mali.spd_va[i] = g_mali.desc_bo.gpu_va + (uint64_t)i * 64u;
        code_off = (code_off + (uint32_t)bytes + 63u) & ~63u;
    }
    uint32_t *tsd = (uint32_t *)(g_mali.desc_bo.cpu + 0x400u);
    tsd[1] = 31u; /* MALI_LOCAL_STORAGE_NO_WORKGROUP_MEM */
    g_mali.tsd_va = g_mali.desc_bo.gpu_va + 0x400u;

    g_mali.conn = conn_u32;
    g_mali.state = 1;
    mali_reset_batch();
    mfws_log("[mfws-mali] ONLINE! Mali-G610 id=0x%08x cores=%u L2=%uKiB (%u Valhall shaders loaded)",
             info.gpu_id, info.shader_cores, info.l2_bytes / 1024u, (unsigned)MALI_PROG_COUNT);
    return 1;
}

static int mali_batch_add_bo(uint32_t handle) {
    /* Only user BO handles (0x1000..0xEFFF) belong in bo_handles[]; scanout FB (0xFB00) is NC. */
    if (handle < MALUM_MALI_BO_HANDLE_BASE || handle >= 0xF000u) return 1;
    for (uint32_t i = 0; i < g_mali.req.bo_count; ++i) {
        if (g_mali.req.bo_handles[i] == handle) return 1;
    }
    if (g_mali.req.bo_count >= MALUM_MALI_MAX_SUBMIT_BOS) return 0;
    g_mali.req.bo_handles[g_mali.req.bo_count++] = handle;
    return 1;
}

static void mali_flush_batch(void) {
    if (g_mali.state != 1 || g_mali.batch_draws == 0u) return;
    uint64_t out[2] = {0, 0};
    uint32_t out_cnt = 2;
    kern_return_t kr = IOConnectCallMethod(g_mali.conn, MALUM_MALI_SUBMIT_CSF, NULL, 0, &g_mali.req,
                                           sizeof(g_mali.req), out, &out_cnt, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        mfws_log("[mfws-mali] SUBMIT_CSF failed (kr=0x%x, draws=%u, cmds=%u); falling back to CPU",
                 kr, g_mali.batch_draws, g_mali.req.cmd_count);
        g_mali.state = -1;
        mali_reset_batch();
        return;
    }
    ++g_mali.total_submits;
    g_mali.total_gpu_us += out[1];
    mali_reset_batch();
}

int mali_queue_dispatch(int prog_idx, const void *args, size_t args_bytes, uint32_t w, uint32_t h,
                        uint32_t h0, uint32_t h1, uint32_t h2) {
    if (g_mali.state != 1 || w == 0u || h == 0u) return 0;
    const MaliCompiledProgram *p = g_mali.progs[prog_idx];
    const uint32_t need_cmds = (g_mali.batch_draws == 0u) ? 16u : 7u; /* 10+6 initial, WAIT+6 subsequent */
    if (g_mali.batch_draws >= MALI_MAX_BATCH_DRAWS ||
        g_mali.req.cmd_count + need_cmds > MALUM_MALI_MAX_SUBMIT_CMDS ||
        g_mali.req.bo_count + 3u > MALUM_MALI_MAX_SUBMIT_BOS) {
        mali_flush_batch();
        if (g_mali.state != 1) return 0;
    }
    if (!mali_batch_add_bo(h0) || !mali_batch_add_bo(h1) || !mali_batch_add_bo(h2)) {
        mali_flush_batch();
        if (g_mali.state != 1) return 0;
        if (!mali_batch_add_bo(h0) || !mali_batch_add_bo(h1) || !mali_batch_add_bo(h2)) return 0;
    }

    const uint32_t fau_off = 0x600u + g_mali.batch_draws * MALI_FAU_STRIDE;
    memset(g_mali.desc_bo.cpu + fau_off, 0, MALI_FAU_STRIDE);
    memcpy(g_mali.desc_bo.cpu + fau_off, args, args_bytes);

    const uint32_t gx = (w + p->wg_x - 1u) / p->wg_x;
    const uint32_t gy = (h + p->wg_y - 1u) / p->wg_y;
    const uint64_t fau_ptr = (g_mali.desc_bo.gpu_va + fau_off) | ((uint64_t)p->fau_slots << 56);

    uint32_t n = g_mali.req.cmd_count;
    if (g_mali.batch_draws == 0u) {
        g_mali.req.cmds[n++] = cs_req_resource(1u);
        g_mali.req.cmds[n++] = cs_set_sb_entry(0u, 0u);
        g_mali.req.cmds[n++] = cs_move48(0u, 0ULL);
        g_mali.req.cmds[n++] = cs_move48(24u, g_mali.tsd_va);
        g_mali.req.cmds[n++] = cs_move32(32u, 0u);
        g_mali.req.cmds[n++] = cs_move32(33u, pack_wg(p->wg_x, p->wg_y, p->wg_z));
        g_mali.req.cmds[n++] = cs_move32(34u, 0u);
        g_mali.req.cmds[n++] = cs_move32(35u, 0u);
        g_mali.req.cmds[n++] = cs_move32(36u, 0u);
        g_mali.req.cmds[n++] = cs_move32(39u, 1u);
    } else {
        /* Serialize overlapping WindowServer draws in exact painter's order. */
        g_mali.req.cmds[n++] = cs_wait(1u << 0);
    }
    g_mali.req.cmds[n++] = cs_move32(8u, (uint32_t)(fau_ptr & 0xFFFFFFFFULL));
    g_mali.req.cmds[n++] = cs_move32(9u, (uint32_t)(fau_ptr >> 32));
    g_mali.req.cmds[n++] = cs_move48(16u, g_mali.spd_va[prog_idx]);
    g_mali.req.cmds[n++] = cs_move32(37u, gx);
    g_mali.req.cmds[n++] = cs_move32(38u, gy);
    g_mali.req.cmds[n++] = cs_run_compute(1u, 0u);

    g_mali.req.cmd_count = n;
    ++g_mali.batch_draws;
    g_mali.total_pixels += (uint64_t)w * (uint64_t)h;
    return 1;
}

int mali_reserve_batch(uint32_t nquads, uint32_t need_bos) {
    const uint32_t need_c = (g_mali.batch_draws == 0u) ? (10u + 7u * nquads) : (7u * nquads);
    if (g_mali.batch_draws + nquads > MALI_MAX_BATCH_DRAWS ||
        g_mali.req.cmd_count + need_c > MALUM_MALI_MAX_SUBMIT_CMDS ||
        g_mali.req.bo_count + need_bos > MALUM_MALI_MAX_SUBMIT_BOS) {
        mali_flush_batch();
        if (g_mali.state != 1) return 0;
    }
    return 1;
}

void mali_record_draw(void) { ++g_mali.total_draws; }

void mali_record_op_decline(int op, uint32_t sig) {
    if (op >= 0 && op < MFWS_OP_COUNT) ++g_mali.dec_op[op];
    else ++g_mali.dec_other;
    g_mali.last_dec_op_sig = sig;
}

int mali_stage_surface(const struct mfws_surface *s, uint64_t *out_va, uint32_t *out_handle,
                       uint32_t *out_pitch_px) {
    if (!s || s->bpp == 0u || (s->pitch % s->bpp) != 0u) return 0;
    *out_pitch_px = s->pitch / s->bpp;
    if (s->handle && s->va) {
        *out_va = (uint64_t)s->va + (uint64_t)s->bo_offset;
        *out_handle = s->handle;
        return 1;
    }
    if (!s->cpu) return 0;
    const size_t bytes = (size_t)s->pitch * (size_t)s->height;
    if (bytes == 0u || bytes > MALI_STAGE_BYTES) return 0;
    uint32_t aligned = (uint32_t)((bytes + 63u) & ~63u);
    if (g_mali.stage_used + aligned > MALI_STAGE_BYTES) {
        mali_flush_batch();
        if (g_mali.state != 1) return 0;
    }
    const uint32_t off = g_mali.stage_used;
    memcpy(g_mali.stage_bo.cpu + off, s->cpu, bytes);
    g_mali.stage_used += aligned;
    *out_va = g_mali.stage_bo.gpu_va + off;
    *out_handle = g_mali.stage_bo.handle;
    return 1;
}

/* ---- Public mfws.h API ---- */

int mfws_enabled(void) {
    const char *env = getenv("MALUM_WS_GPU");
    if (env && env[0] == '0') return 0;
    return g_mali.state >= 0;
}

int mfws_init_backend(uint32_t conn) {
    pthread_mutex_lock(&g_mali_lock);
    const int ok = mali_ensure_init(conn);
    pthread_mutex_unlock(&g_mali_lock);
    return ok;
}

int mfws_clear(uint32_t conn, const struct mfws_surface *dst, const float rgba[4]) {
    pthread_mutex_lock(&g_mali_lock);
    int ok = 0;
    if (!dst || !rgba || !mali_ensure_init(conn)) goto out;
    if (!dst->handle || !dst->va || !dst->width || !dst->height) {
        mali_flush_batch();
        goto out;
    }
    if (dst->fmt == MFWS_FMT_BGRA8 || dst->fmt == MFWS_FMT_RGBA8) {
        if ((dst->pitch & 3u) != 0u) { mali_flush_batch(); goto out; }
        const uint8_t r = clamp_u8(rgba[0]), g = clamp_u8(rgba[1]), b = clamp_u8(rgba[2]), a = clamp_u8(rgba[3]);
        const uint32_t packed = (dst->fmt == MFWS_FMT_RGBA8)
                                    ? (((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | r)
                                    : (((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b);
        MaliClearBgra8Args args = {
            (uint64_t)dst->va + dst->bo_offset, dst->pitch / 4u, 0u, 0u, dst->width, dst->height, packed
        };
        if (mali_queue_dispatch(MALI_PROG_CLEAR_BGRA8, &args, sizeof(args), dst->width, dst->height, dst->handle, 0u, 0u)) {
            ++g_mali.total_clears;
            ok = 1;
            goto out;
        }
    } else if (dst->fmt == MFWS_FMT_RGBA16F) {
        if ((dst->pitch & 7u) != 0u) { mali_flush_batch(); goto out; }
        const uint32_t rg = (uint32_t)f32_to_f16(rgba[0]) | ((uint32_t)f32_to_f16(rgba[1]) << 16);
        const uint32_t ba = (uint32_t)f32_to_f16(rgba[2]) | ((uint32_t)f32_to_f16(rgba[3]) << 16);
        MaliClearRgba16fArgs args = {
            (uint64_t)dst->va + dst->bo_offset, dst->pitch / 8u, 0u, 0u, dst->width, dst->height, rg, ba, 0u
        };
        if (mali_queue_dispatch(MALI_PROG_CLEAR_RGBA16F, &args, sizeof(args), dst->width, dst->height, dst->handle, 0u, 0u)) {
            ++g_mali.total_clears;
            ok = 1;
            goto out;
        }
    }
    mali_flush_batch();
out:
    pthread_mutex_unlock(&g_mali_lock);
    return ok;
}

static int mali_map_swizzle(int in_kind, uint32_t *out_swiz) {
    switch (in_kind) {
    case MFWS_IN_TEX: *out_swiz = MALI_SWIZ_TEX; return 1;
    case MFWS_IN_XRG: *out_swiz = MALI_SWIZ_XRG; return 1;
    case MFWS_IN_AAAA: *out_swiz = MALI_SWIZ_AAAA; return 1;
    case MFWS_IN_RRRR: *out_swiz = MALI_SWIZ_RRRR; return 1;
    case MFWS_IN_GGGG: *out_swiz = MALI_SWIZ_GGGG; return 1;
    case MFWS_IN_BBBB: *out_swiz = MALI_SWIZ_BBBB; return 1;
    case MFWS_IN_RRRG: *out_swiz = MALI_SWIZ_RRRG; return 1;
    case MFWS_IN_INV: *out_swiz = MALI_SWIZ_INV; return 1;
    case MFWS_IN_AAA1: *out_swiz = MALI_SWIZ_AAA1; return 1;
    case MFWS_IN_RRR1: *out_swiz = MALI_SWIZ_RRR1; return 1;
    case MFWS_IN_SXR: *out_swiz = MALI_SWIZ_SXR; return 1;
    default: return 0;
    }
}

static int mali_tex_flags(const struct mfws_surface *t, uint32_t *flags_io, int *use_ext_io) {
    if (!t->width || !t->height) { ++g_mali.dec_other; return 0; }
    if (t->cprog != 0u) { ++g_mali.dec_cprog; return 0; }
    if (t->fmt == MFWS_FMT_BGRA8) {
    } else if (t->fmt == MFWS_FMT_RGBA8) {
        *flags_io |= MALI_QUAD_F_SWAP_RB;
    } else if (t->fmt == MFWS_FMT_R8) {
        *flags_io |= MALI_QUAD_F_SRC_R8;
    } else if (t->fmt == MFWS_FMT_RG8) {
        *flags_io |= MALI_QUAD_F_SRC_RG8;
        if (use_ext_io) *use_ext_io = 1;
    } else if (t->fmt == MFWS_FMT_XR10) {
        *flags_io |= MALI_QUAD_F_SRC_XR10;
        if (use_ext_io) *use_ext_io = 1;
    } else if (t->fmt == MFWS_FMT_RGBA16F) {
        *flags_io |= MALI_QUAD_F_SRC_16F;
    } else if (t->fmt == MFWS_FMT_RGBA16F_RAW) {
        *flags_io |= MALI_QUAD_F_SRC_16F | MALI_QUAD_F_SRC_RAW;
    } else {
        ++g_mali.dec_fmt;
        g_mali.last_dec_fmt = (uint32_t)(t->fmt & 0xFF);
        return 0;
    }
    if (t->linear) *flags_io |= MALI_QUAD_F_BILINEAR;
    return 1;
}

int mali_tex_flags_basic(const struct mfws_surface *t, uint32_t *flags_io) {
    if (!t->width || !t->height) { ++g_mali.dec_other; return 0; }
    if (t->cprog != 0u) { ++g_mali.dec_cprog; return 0; }
    if (t->fmt == MFWS_FMT_BGRA8) {
    } else if (t->fmt == MFWS_FMT_RGBA8) {
        *flags_io |= MALI_QUAD_F_SWAP_RB;
    } else if (t->fmt == MFWS_FMT_R8) {
        *flags_io |= MALI_QUAD_F_SRC_R8;
    } else if (t->fmt == MFWS_FMT_RGBA16F) {
        *flags_io |= MALI_QUAD_F_SRC_16F;
    } else if (t->fmt == MFWS_FMT_RGBA16F_RAW) {
        *flags_io |= MALI_QUAD_F_SRC_16F | MALI_QUAD_F_SRC_RAW;
    } else {
        ++g_mali.dec_fmt;
        g_mali.last_dec_fmt = (uint32_t)(t->fmt & 0xFF);
        return 0;
    }
    if (t->linear) *flags_io |= MALI_QUAD_F_BILINEAR;
    return 1;
}

int mali_extract_draw_quads(const struct mfws_draw *d, int need_uv0, uint32_t tex0_w, uint32_t tex0_h, int norm0,
                            int need_uv1, uint32_t tex1_w, uint32_t tex1_h, int norm1, MaliRectQuad *quads,
                            uint32_t *out_nquads) {
    uint32_t nquads = 0u;
    if (d->strip) {
        if (d->count != 4u) {
            ++g_mali.dec_quad;
            g_mali.last_dec_qcnt = 0x80000000u | d->count;
            return 0;
        }
        const int qrc = mfws_mali_extract_quad2(d->verts, d->vok, 4u, 1, need_uv0, tex0_w, tex0_h, norm0,
                                                need_uv1, tex1_w, tex1_h, norm1, d->dst.width, d->dst.height,
                                                d->clip_x0, d->clip_y0, d->clip_x1, d->clip_y1, &quads[0]);
        if (qrc == 0) { ++g_mali.dec_quad; g_mali.last_dec_qcnt = 0x80000004u; return 0; }
        if (qrc == 1) nquads = 1u;
    } else {
        if (d->count < 6u || (d->count % 6u) != 0u || (d->count / 6u) > MALI_MAX_MULTI_QUADS) {
            ++g_mali.dec_quad;
            g_mali.last_dec_qcnt = d->count;
            return 0;
        }
        const uint32_t total_q = d->count / 6u;
        for (uint32_t qi = 0u; qi < total_q; ++qi) {
            const uint32_t base = qi * 6u;
            const int qrc = mfws_mali_extract_quad2(
                d->verts + base, d->vok ? (d->vok + base) : NULL, 6u, 0, need_uv0, tex0_w, tex0_h, norm0,
                need_uv1, tex1_w, tex1_h, norm1, d->dst.width, d->dst.height, d->clip_x0, d->clip_y0,
                d->clip_x1, d->clip_y1, &quads[nquads]);
            if (qrc == 0) { ++g_mali.dec_quad; g_mali.last_dec_qcnt = d->count; return 0; }
            if (qrc == 1) ++nquads;
        }
    }
    *out_nquads = nquads;
    return nquads ? 1 : 2;
}

int mali_map_quad2_input(int in_kind, uint32_t *flags_out, int *need_tex_out) {
    uint32_t swiz = 0u;
    if (in_kind == MFWS_IN_WHT) {
        *flags_out |= MALI_QUAD_F_SOLID | (0u << MALI_QUAD_F_SWIZ_SHIFT);
        *need_tex_out = 0;
        return 1;
    }
    if (in_kind == MFWS_IN_BLK) {
        *flags_out |= MALI_QUAD_F_SOLID | (1u << MALI_QUAD_F_SWIZ_SHIFT);
        *need_tex_out = 0;
        return 1;
    }
    if (in_kind == MFWS_IN_ZERO) {
        *flags_out |= MALI_QUAD_F_SOLID | (2u << MALI_QUAD_F_SWIZ_SHIFT);
        *need_tex_out = 0;
        return 1;
    }
    if (mali_map_swizzle(in_kind, &swiz)) {
        *flags_out |= (swiz & 0xFu) << MALI_QUAD_F_SWIZ_SHIFT;
        *need_tex_out = 1;
        return 1;
    }
    return 0;
}

static int mfws_draw_locked(uint32_t conn, const struct mfws_draw *d) {
    if (!d || !mali_ensure_init(conn)) return 0;
    if (!d->dst.handle || !d->dst.va) { ++g_mali.dec_other; goto decline; }
    if (d->write_mask != 0u && d->write_mask != 0xFu) { ++g_mali.dec_other; goto decline; }

    const int dst_16f = (d->dst.fmt == MFWS_FMT_RGBA16F);
    const int dst_rgba8 = (d->dst.fmt == MFWS_FMT_RGBA8);
    if (!dst_16f && d->dst.fmt != MFWS_FMT_BGRA8 && !dst_rgba8) {
        ++g_mali.dec_fmt;
        g_mali.last_dec_fmt = 0x100u | (uint32_t)(d->dst.fmt & 0xFF);
        goto decline;
    }
    const uint32_t dst_bpp = dst_16f ? 8u : 4u;
    if ((d->dst.pitch % dst_bpp) != 0u) {
        ++g_mali.dec_fmt;
        g_mali.last_dec_fmt = 0x200u | (uint32_t)(d->dst.fmt & 0xFF);
        goto decline;
    }

    /* Blend mode: NONE, SOVER, general MTLBlendState (0..10 / 0..4), or PLUS_DARKER. */
    int sover = 0;
    int use_ext = 0;
    uint32_t blend_cfg = 0u;
    if (d->blend == MFWS_BLEND_NONE) {
        sover = 0;
        blend_cfg = mali_pack_blend_cfg(MALI_BLEND_NONE, 1, 0, 0, 1, 0, 0);
    } else if (d->blend == MFWS_BLEND_SOVER) {
        sover = 1;
        blend_cfg = mali_pack_blend_cfg(MALI_BLEND_SOVER, 1, 5, 0, 1, 5, 0);
    } else if (d->blend == MFWS_BLEND_STATE) {
        if (d->blend_state[0] == 1u && d->blend_state[1] == 0u && d->blend_state[2] == 0u &&
            d->blend_state[3] == 1u && d->blend_state[4] == 0u && d->blend_state[5] == 0u) {
            sover = 0;
            blend_cfg = mali_pack_blend_cfg(MALI_BLEND_NONE, 1, 0, 0, 1, 0, 0);
        } else if (d->blend_state[0] == 1u && d->blend_state[1] == 5u && d->blend_state[2] == 0u &&
                   d->blend_state[3] == 1u && d->blend_state[4] == 5u && d->blend_state[5] == 0u) {
            sover = 1;
            blend_cfg = mali_pack_blend_cfg(MALI_BLEND_SOVER, 1, 5, 0, 1, 5, 0);
        } else if (d->blend_state[0] <= 10u && d->blend_state[1] <= 10u && d->blend_state[2] <= 4u &&
                   d->blend_state[3] <= 10u && d->blend_state[4] <= 10u && d->blend_state[5] <= 4u) {
            use_ext = 1;
            blend_cfg = mali_pack_blend_cfg(MALI_BLEND_STATE, d->blend_state[0], d->blend_state[1], d->blend_state[2],
                                            d->blend_state[3], d->blend_state[4], d->blend_state[5]);
        } else {
            ++g_mali.dec_blend;
            g_mali.last_dec_blend_sig = 0x1000000u | ((uint32_t)d->blend_state[0] << 16) |
                                        ((uint32_t)d->blend_state[1] << 8) | d->blend_state[2];
            goto decline;
        }
    } else if (d->blend == MFWS_BLEND_PLUS_DARKER) {
        use_ext = 1;
        blend_cfg = mali_pack_blend_cfg(MALI_BLEND_PLUS_DARKER, 1, 5, 0, 1, 5, 0);
    } else if (d->blend == MFWS_BLEND_CDG) {
        use_ext = 1;
        blend_cfg = mali_pack_blend_cfg(MALI_BLEND_CDG, 1, 5, 0, 1, 5, 0);
    } else if (d->blend == MFWS_BLEND_DRK) {
        use_ext = 1;
        blend_cfg = mali_pack_blend_cfg(MALI_BLEND_DRK, 1, 5, 0, 1, 5, 0);
    } else if (d->blend == MFWS_BLEND_ADC) {
        use_ext = 1;
        blend_cfg = mali_pack_blend_cfg(MALI_BLEND_ADC, 1, 5, 0, 1, 5, 0);
    } else if (d->blend == MFWS_BLEND_VCM) {
        if (mfws_mali_draw_vcm(d, dst_16f, dst_rgba8, 0u, 1)) return 1;
        ++g_mali.dec_blend;
        g_mali.last_dec_blend_sig = (uint32_t)d->blend;
        goto decline;
    } else {
        ++g_mali.dec_blend;
        g_mali.last_dec_blend_sig = (uint32_t)d->blend;
        goto decline;
    }

    if (d->fs == 0) {
        if (d->op == MFWS_OP_GLASS_TEX || d->op == MFWS_OP_GLASS) {
            if (mfws_mali_draw_glass(d, dst_16f, dst_rgba8, blend_cfg)) return 1;
            goto decline;
        }
        if (d->op == MFWS_OP_VCM || d->op == MFWS_OP_BVC) {
            if (mfws_mali_draw_vcm(d, dst_16f, dst_rgba8, blend_cfg, 0)) return 1;
            goto decline;
        }
        if (d->op == MFWS_OP_BLUR) {
            if (mfws_mali_draw_blur(d, dst_16f, dst_rgba8, blend_cfg)) return 1;
            goto decline;
        }
    }

    /* Decode fragment kind / QuartzCore stage into single-texture or 2-texture masked quad. */
    uint32_t qflags = (sover ? MALI_QUAD_F_SOVER : 0u) | (dst_rgba8 ? MALI_QUAD_F_DST_SWAP_RB : 0u) |
                      ((dst_16f && d->unbounded) ? MALI_QUAD_F_UNBOUNDED : 0u);
    uint32_t qflags1 = 0u;
    uint32_t swiz = MALI_SWIZ_TEX;
    int use_quad2 = 0;
    int need_tex = 0, need_tex1 = 0;
    int force_blk = 0, force_zero = 0, apply_cma = 0, tf_gain = 0;

    if (d->fs != 0) {
        switch (d->fs) {
        case MFWS_FS_COLOR:
            qflags |= MALI_QUAD_F_SOLID;
            break;
        case MFWS_FS_TEX:
            need_tex = 1;
            break;
        case MFWS_FS_TEX_ALPHA:
            need_tex = 1;
            swiz = MALI_SWIZ_AAAA;
            if (d->tex[0].fmt != MFWS_FMT_R8) use_ext = 1;
            break;
        case MFWS_FS_TEX_MASK:
            use_quad2 = 1;
            need_tex = 1;
            need_tex1 = 1;
            qflags1 = (MALI_SWIZ_AAAA << MALI_QUAD_F_SWIZ_SHIFT) | (MALI_Q2_OP_MUA << MALI_Q2_OP_SHIFT);
            break;
        case MFWS_FS_SHADOW_ALPHA:
            need_tex = 1;
            qflags |= MALI_QUAD_F_OP_SHADOW;
            use_ext = 1;
            break;
        default:
            ++g_mali.dec_other;
            goto decline;
        }
    } else if (d->op == MFWS_OP_MUA || d->op == MFWS_OP_M1A || d->op == MFWS_OP_PNC ||
               d->op == MFWS_OP_ADD || d->op == MFWS_OP_LRP) {
        use_quad2 = 1;
        uint32_t op2 = MALI_Q2_OP_MUA;
        if (d->op == MFWS_OP_M1A) op2 = MALI_Q2_OP_M1A;
        else if (d->op == MFWS_OP_PNC) op2 = MALI_Q2_OP_PNC;
        else if (d->op == MFWS_OP_ADD) op2 = MALI_Q2_OP_ADD;
        else if (d->op == MFWS_OP_LRP) op2 = MALI_Q2_OP_LRP;
        qflags1 = op2 << MALI_Q2_OP_SHIFT;
        if (!mali_map_quad2_input(d->in[0], &qflags, &need_tex) ||
            !mali_map_quad2_input(d->in[1], &qflags1, &need_tex1)) {
            ++g_mali.dec_op[d->op];
            g_mali.last_dec_op_sig =
                ((uint32_t)d->op << 16) | ((uint32_t)(d->in[0] & 0xFF) << 8) | (uint32_t)(d->in[1] & 0xFF);
            goto decline;
        }
    } else {
        if (d->op == MFWS_OP_COLOR) {
            qflags |= MALI_QUAD_F_SOLID;
        } else if (d->op == MFWS_OP_COPY_CLAMP) {
            /* Only accept full-source clamp edges; sub-rect/transparent/mirror borders stay on CPU. */
            const struct mfws_surface *t = &d->tex[0];
            if ((d->copy_edge != 1 && d->copy_edge != 3 && d->copy_edge != 4) ||
                d->copy_rc[0] > 0.5f || d->copy_rc[1] > 0.5f ||
                d->copy_rc[2] < (float)t->width - 1.0f || d->copy_rc[3] < (float)t->height - 1.0f) {
                ++g_mali.dec_op[MFWS_OP_COPY_CLAMP];
                g_mali.last_dec_op_sig = ((uint32_t)MFWS_OP_COPY_CLAMP << 16) | (uint32_t)(d->copy_edge & 0xFF);
                goto decline;
            }
            need_tex = 1;
        } else if (d->op == MFWS_OP_IMG && d->texfn == MFWS_TF_CMA) {
            qflags |= MALI_QUAD_F_SOLID;
            apply_cma = 1;
        } else if ((d->op == MFWS_OP_IMG && (d->texfn == MFWS_TF_NONE || d->texfn == MFWS_TF_GAIN)) ||
                   d->op == MFWS_OP_SHADOW || d->op == MFWS_OP_SPL || d->op == MFWS_OP_S1A) {
            if (d->op == MFWS_OP_SHADOW) {
                qflags |= MALI_QUAD_F_OP_SHADOW;
                use_ext = 1;
            } else if (d->op == MFWS_OP_SPL) {
                qflags |= MALI_QUAD_F_OP_SPL;
                use_ext = 1;
            } else if (d->op == MFWS_OP_S1A) {
                qflags |= MALI_QUAD_F_OP_S1A;
                use_ext = 1;
            } else if (d->texfn == MFWS_TF_GAIN) {
                qflags |= MALI_QUAD_F_TF_GAIN;
                tf_gain = 1;
                use_ext = 1;
            }
            if (d->in[0] == MFWS_IN_WHT) {
                qflags |= MALI_QUAD_F_SOLID;
                if (d->op == MFWS_OP_SHADOW || d->op == MFWS_OP_S1A || tf_gain) {
                    ++g_mali.dec_op[d->op];
                    g_mali.last_dec_op_sig =
                        ((uint32_t)d->op << 16) | ((uint32_t)(d->in[0] & 0xFF) << 8) | (uint32_t)(d->texfn & 0xFF);
                    goto decline;
                }
            } else if (d->in[0] == MFWS_IN_BLK && d->op == MFWS_OP_IMG && d->texfn == MFWS_TF_NONE) {
                qflags |= MALI_QUAD_F_SOLID;
                force_blk = 1;
            } else if (d->in[0] == MFWS_IN_ZERO && d->op == MFWS_OP_IMG && d->texfn == MFWS_TF_NONE) {
                qflags |= MALI_QUAD_F_SOLID;
                force_zero = 1;
            } else if (mali_map_swizzle(d->in[0], &swiz)) {
                need_tex = 1;
                if (swiz == MALI_SWIZ_XRG) {
                    qflags |= MALI_QUAD_F_SRC_XRG;
                } else if (swiz != MALI_SWIZ_TEX &&
                           !((swiz == MALI_SWIZ_AAAA || swiz == MALI_SWIZ_RRRR) && d->tex[0].fmt == MFWS_FMT_R8)) {
                    use_ext = 1;
                }
            } else {
                ++g_mali.dec_op[d->op];
                g_mali.last_dec_op_sig =
                    ((uint32_t)d->op << 16) | ((uint32_t)(d->in[0] & 0xFF) << 8) | (uint32_t)(d->texfn & 0xFF);
                goto decline;
            }
        } else {
            if (d->op >= 0 && d->op < MFWS_OP_COUNT) ++g_mali.dec_op[d->op];
            else ++g_mali.dec_other;
            g_mali.last_dec_op_sig =
                ((uint32_t)(d->op & 0xFF) << 16) | ((uint32_t)(d->in[0] & 0xFF) << 8) | (uint32_t)(d->texfn & 0xFF);
            goto decline;
        }
    }
    if (!use_quad2) qflags |= (swiz & 0xFu) << MALI_QUAD_F_SWIZ_SHIFT;

    uint64_t src_va = 0ULL, src1_va = 0ULL;
    uint32_t src_handle = 0u, src_pitch_px = 0u, src_w = 1u, src_h = 1u;
    uint32_t src1_handle = 0u, src1_pitch_px = 0u, src1_w = 1u, src1_h = 1u;
    if (need_tex) {
        if (!mali_tex_flags(&d->tex[0], &qflags, &use_ext)) goto decline;
        src_w = d->tex[0].width;
        src_h = d->tex[0].height;
    }
    if (need_tex1) {
        if (!mali_tex_flags(&d->tex[1], &qflags1, NULL)) goto decline;
        src1_w = d->tex[1].width;
        src1_h = d->tex[1].height;
    }

    /* Extract 1 quad (strip count==4) or N axis-aligned quads (tri-list count==6*N, N<=32). */
    MaliRectQuad quads[MALI_MAX_MULTI_QUADS];
    uint32_t nquads = 0u;
    const int qrc = mali_extract_draw_quads(d, need_tex, src_w, src_h, need_tex ? d->tex[0].normalized : 0,
                                            need_tex1, src1_w, src1_h, need_tex1 ? d->tex[1].normalized : 0,
                                            quads, &nquads);
    if (qrc == 0) goto decline;
    if (qrc == 2 || nquads == 0u) return 1; /* all valid quads clipped -> no-op */

    if (need_tex || need_tex1) {
        if (!mali_reserve_batch(nquads, 1u + (uint32_t)need_tex + (uint32_t)need_tex1)) goto decline;
        if (need_tex && !mali_stage_surface(&d->tex[0], &src_va, &src_handle, &src_pitch_px)) goto decline;
        if (need_tex1 && !mali_stage_surface(&d->tex[1], &src1_va, &src1_handle, &src1_pitch_px)) goto decline;
    }

    if (use_quad2) {
        const int prog2 = dst_16f ? MALI_PROG_QUAD2_RGBA16F : MALI_PROG_QUAD2_BGRA8;
        for (uint32_t qi = 0u; qi < nquads; ++qi) {
            const MaliRectQuad *q = &quads[qi];
            MaliQuad2Args a2 = {
                (uint64_t)d->dst.va + d->dst.bo_offset, src_va, src1_va,
                d->dst.pitch / dst_bpp, src_pitch_px, src1_pitch_px,
                q->x0, q->y0, q->w, q->h, src_w, src_h, src1_w, src1_h,
                qflags, qflags1, blend_cfg,
                q->u0, q->v0, q->du_dx, q->dv_dy, q->u1, q->v1, q->du1_dx, q->dv1_dy,
                q->r, q->g, q->b, q->a,
            };
            if (!mali_queue_dispatch(prog2, &a2, sizeof(a2), q->w, q->h, d->dst.handle, src_handle, src1_handle))
                goto decline;
        }
        ++g_mali.total_draws;
        return 1;
    }

    const int prog = use_ext ? (dst_16f ? MALI_PROG_QUAD_EXT_RGBA16F : MALI_PROG_QUAD_EXT_BGRA8)
                             : (dst_16f ? MALI_PROG_QUAD_RGBA16F : MALI_PROG_QUAD_BGRA8);
    for (uint32_t qi = 0u; qi < nquads; ++qi) {
        const MaliRectQuad *q = &quads[qi];
        float cr = q->r, cg = q->g, cb = q->b, ca = q->a;
        if (force_blk) { cr = 0.0f; cg = 0.0f; cb = 0.0f; }
        if (force_zero) { cr = cg = cb = ca = 0.0f; }
        if (apply_cma) {
            if (cr < 0.0f) cr = 0.0f; else if (cr > 1.0f) cr = 1.0f;
            if (cg < 0.0f) cg = 0.0f; else if (cg > 1.0f) cg = 1.0f;
            if (cb < 0.0f) cb = 0.0f; else if (cb > 1.0f) cb = 1.0f;
            if (ca < 0.0f) ca = 0.0f; else if (ca > 1.0f) ca = 1.0f;
            cr *= ca; cg *= ca; cb *= ca;
        }
        if (tf_gain) {
            cr = d->tf[0] > 0.0f ? d->tf[0] : 0.0f;
            cg = cb = ca = 1.0f;
        }

        /* Fast path: full opaque solid fill without blend uses the 32-insn clear kernel. */
        if (!need_tex && !sover && !use_ext) {
            if (!dst_16f) {
                const uint8_t r8 = clamp_u8(cr), g8 = clamp_u8(cg), b8 = clamp_u8(cb), a8 = clamp_u8(ca);
                const uint32_t packed = dst_rgba8
                                            ? (((uint32_t)a8 << 24) | ((uint32_t)b8 << 16) | ((uint32_t)g8 << 8) | r8)
                                            : (((uint32_t)a8 << 24) | ((uint32_t)r8 << 16) | ((uint32_t)g8 << 8) | b8);
                MaliClearBgra8Args c8 = {
                    (uint64_t)d->dst.va + d->dst.bo_offset, d->dst.pitch / 4u, q->x0, q->y0, q->w, q->h, packed
                };
                if (!mali_queue_dispatch(MALI_PROG_CLEAR_BGRA8, &c8, sizeof(c8), q->w, q->h, d->dst.handle, 0u, 0u))
                    goto decline;
                continue;
            } else {
                const uint32_t rg = (uint32_t)f32_to_f16(cr) | ((uint32_t)f32_to_f16(cg) << 16);
                const uint32_t ba = (uint32_t)f32_to_f16(cb) | ((uint32_t)f32_to_f16(ca) << 16);
                MaliClearRgba16fArgs c16 = {
                    (uint64_t)d->dst.va + d->dst.bo_offset, d->dst.pitch / 8u, q->x0, q->y0, q->w, q->h, rg, ba, 0u
                };
                if (!mali_queue_dispatch(MALI_PROG_CLEAR_RGBA16F, &c16, sizeof(c16), q->w, q->h, d->dst.handle, 0u, 0u))
                    goto decline;
                continue;
            }
        }

        MaliQuadArgs args = {
            (uint64_t)d->dst.va + d->dst.bo_offset,
            src_va,
            d->dst.pitch / dst_bpp,
            src_pitch_px,
            q->x0, q->y0, q->w, q->h,
            src_w, src_h,
            qflags, blend_cfg,
            q->u0, q->v0, q->du_dx, q->dv_dy,
            cr, cg, cb, ca,
        };
        if (!mali_queue_dispatch(prog, &args, sizeof(args), q->w, q->h, d->dst.handle, src_handle, 0u)) goto decline;
    }
    ++g_mali.total_draws;
    return 1;

decline:
    mali_flush_batch();
    return 0;
}

int mfws_draw(uint32_t conn, const struct mfws_draw *d) {
    pthread_mutex_lock(&g_mali_lock);
    const int ok = mfws_draw_locked(conn, d);
    pthread_mutex_unlock(&g_mali_lock);
    return ok;
}

static const char *mfws_stats_locked(void);

int mfws_mali_present(uint32_t conn, uint32_t src_handle, uint64_t src_va, uint32_t src_w, uint32_t src_h,
                      uint32_t src_pitch_bytes, uint32_t src_pf, uint64_t fb_va, uint32_t fb_w, uint32_t fb_h,
                      uint32_t fb_pitch_bytes, uint32_t fit_x, uint32_t fit_y, uint32_t fit_w, uint32_t fit_h) {
    pthread_mutex_lock(&g_mali_lock);
    int res = 0;
    if (!mali_ensure_init(conn) || !src_handle || !src_va || !fb_va || (fb_pitch_bytes & 3u) != 0u) goto out;
    if (fit_w == 0u || fit_h == 0u || fit_x + fit_w > fb_w || fit_y + fit_h > fb_h) goto out;

    const int is_16f = (src_pf == 115u);
    const int is_bgra = (src_pf == 80u || src_pf == 81u);
    const int is_rgba = (src_pf == 70u || src_pf == 71u);
    if (!is_16f && !is_bgra && !is_rgba) goto out;

    const uint32_t src_bpp = is_16f ? 8u : 4u;
    if ((src_pitch_bytes % src_bpp) != 0u) goto out;

    /* Flush any open compositing batch on src before presenting to scanout FB. */
    mali_flush_batch();
    if (g_mali.state != 1) goto out;

    if (fit_x != 0u || fit_y != 0u || fit_w != fb_w || fit_h != fb_h) {
        MaliClearBgra8Args clr = {fb_va, fb_pitch_bytes / 4u, 0u, 0u, fb_w, fb_h, 0xFF000000u};
        (void)mali_queue_dispatch(MALI_PROG_CLEAR_BGRA8, &clr, sizeof(clr), fb_w, fb_h, 0u, 0u, 0u);
    }

    int ok = 0;
    if (is_16f && fit_x == 0u && fit_y == 0u && fit_w == fb_w && fit_h == fb_h && src_w == fb_w && src_h == fb_h) {
        MaliBlit16fToBgra8Args blit = {
            fb_va, src_va, fb_pitch_bytes / 4u, src_pitch_bytes / 8u, 0u, 0u, fb_w, fb_h
        };
        ok = mali_queue_dispatch(MALI_PROG_BLIT_16F_TO_BGRA8, &blit, sizeof(blit), fb_w, fb_h, src_handle, 0u, 0u);
    } else {
        uint32_t flags = MALI_QUAD_F_SRC_XRG;
        if (is_16f) flags |= MALI_QUAD_F_SRC_16F;
        if (is_rgba) flags |= MALI_QUAD_F_SWAP_RB;
        if (src_w != fit_w || src_h != fit_h) flags |= MALI_QUAD_F_BILINEAR;
        const float du = (float)src_w / (float)fit_w;
        const float dv = (float)src_h / (float)fit_h;
        MaliQuadArgs q = {
            fb_va, src_va, fb_pitch_bytes / 4u, src_pitch_bytes / src_bpp,
            fit_x, fit_y, fit_w, fit_h, src_w, src_h, flags, 0u,
            0.5f * du, 0.5f * dv, du, dv, 1.0f, 1.0f, 1.0f, 1.0f
        };
        ok = mali_queue_dispatch(MALI_PROG_QUAD_BGRA8, &q, sizeof(q), fit_w, fit_h, src_handle, 0u, 0u);
    }
    if (!ok) goto out;
    mali_flush_batch();
    if (g_mali.state != 1) goto out;
    ++g_mali.total_presents;
    if (g_mali.total_presents == 1u || (g_mali.total_presents % 120u) == 0u) {
        mfws_log("[mfws-mali] %s", mfws_stats_locked());
    }
    res = 1;
out:
    pthread_mutex_unlock(&g_mali_lock);
    return res;
}

static void (*g_mali_pre_flush)(void);

void mfws_set_pre_flush(void (*fn)(void)) {
    g_mali_pre_flush = fn;
}

void mfws_flush(void) {
    if (g_mali_pre_flush) g_mali_pre_flush();
    pthread_mutex_lock(&g_mali_lock);
    mali_flush_batch();
    pthread_mutex_unlock(&g_mali_lock);
}
void mfws_flush_for(const struct mfws_use *uses, unsigned n) {
    (void)uses; (void)n;
    mfws_flush();
}
void mfws_flush_air(const struct mfws_use *dst, const struct mfws_use *reads, unsigned n, int how) {
    (void)dst; (void)reads; (void)n; (void)how;
    mfws_flush();
}
uint64_t mfws_fold(const struct mf_job *src, const struct mfws_use *reads, unsigned n) {
    (void)src; (void)reads; (void)n;
    mfws_flush();
    return 0ULL;
}
int mfws_fold_finish(uint64_t id) { (void)id; return 0; }
void mfws_submit_pending(void) { mfws_flush(); }
void mfws_submit_for(const struct mfws_use *uses, unsigned n) { (void)uses; (void)n; mfws_flush(); }
void mfws_flush_before_pass(void) { mfws_flush(); }
void mfws_wait_queued(const struct mf_submit_cl *next) { (void)next; mfws_flush(); }
void mfws_count_conversion(uint64_t px, uint64_t full_px) { (void)px; (void)full_px; }
int mfws_submit_async(void) { mfws_flush(); return 0; }
uint64_t mfws_submit_nowait(void) { mfws_flush(); return 0ULL; }
int mfws_wait_job(uint64_t seq) { (void)seq; return 1; }
void mfws_onepass_pair(const struct mfws_surface *src, const struct mfws_surface *bgra) { (void)src; (void)bgra; }
void mfws_onepass_forget(uint32_t bgra_handle) { (void)bgra_handle; }
int mfws_onepass(const struct mfws_surface *src, uint32_t bgra_handle, int (*rects)[4], int n) {
    (void)src; (void)bgra_handle; (void)rects; (void)n;
    return 0;
}

static const char *mfws_stats_locked(void) {
    const uint64_t avg_us = g_mali.total_submits ? (g_mali.total_gpu_us / g_mali.total_submits) : 0ULL;
    int top_op = -1;
    uint64_t top_op_n = 0ULL;
    for (int i = 0; i < MFWS_OP_COUNT; ++i) {
        if (g_mali.dec_op[i] > top_op_n) { top_op_n = g_mali.dec_op[i]; top_op = i; }
    }
    snprintf(g_mali.stats_buf, sizeof(g_mali.stats_buf),
             "mali-g610: draws=%llu clears=%llu presents=%llu submits=%llu avg=%lluus px=%lluM "
             "dec(op%d=%llu[0x%x] b=%llu[0x%x] q=%llu[0x%x] f=%llu[0x%x] c=%llu o=%llu)",
             (unsigned long long)g_mali.total_draws, (unsigned long long)g_mali.total_clears,
             (unsigned long long)g_mali.total_presents, (unsigned long long)g_mali.total_submits,
             (unsigned long long)avg_us, (unsigned long long)(g_mali.total_pixels / 1000000ULL),
             top_op, (unsigned long long)top_op_n, g_mali.last_dec_op_sig,
             (unsigned long long)g_mali.dec_blend, g_mali.last_dec_blend_sig,
             (unsigned long long)g_mali.dec_quad, g_mali.last_dec_qcnt,
             (unsigned long long)g_mali.dec_fmt, g_mali.last_dec_fmt,
             (unsigned long long)g_mali.dec_cprog, (unsigned long long)g_mali.dec_other);
    return g_mali.stats_buf;
}

const char *mfws_stats(void) {
    pthread_mutex_lock(&g_mali_lock);
    const char *s = mfws_stats_locked();
    pthread_mutex_unlock(&g_mali_lock);
    return s;
}
