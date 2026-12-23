/* Radxa ROCK 5B (RK3588) ARM Mali-G610 MP4 WindowServer Hardware Compositor (Milestone B4b-2).
 *
 * Implements the mfws.h compositor contract + mfws_mali_present() over MALUM_MALI_* IOKit calls
 * using Mesa 26.3.2 Valhall Gen 10 compute shaders (malum_mali_programs.h). Batches up to 12
 * Mali-G610 dispatches per CSF submit and flushes cleanly before any CPU-only fallback draw.
 */

#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <mach/mach.h>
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

enum {
    MALI_PROG_CLEAR_BGRA8 = 0,
    MALI_PROG_CLEAR_RGBA16F = 1,
    MALI_PROG_BLIT_16F_TO_BGRA8 = 2,
    MALI_PROG_QUAD_BGRA8 = 3,
    MALI_PROG_QUAD_RGBA16F = 4,
    MALI_PROG_COUNT = 5,

    MALI_MAX_BATCH_DRAWS = 24,
    MALI_FAU_STRIDE = 128u, /* 128 B per draw FAU slot (64 B aligned) */
    MALI_STAGE_BYTES = 8u * 1024u * 1024u,
};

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
    char stats_buf[320];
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

    if (!mali_alloc_bo(conn_u32, 65536u, MALUM_MALI_BO_EXEC, &g_mali.shader_bo) ||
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

    memset(g_mali.desc_bo.cpu, 0, (size_t)g_mali.desc_bo.size);
    uint32_t code_off = 0u;
    for (int i = 0; i < MALI_PROG_COUNT; ++i) {
        const MaliCompiledProgram *p = g_mali.progs[i];
        const size_t bytes = (size_t)p->qwords * 8u;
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
    uint32_t *tsd = (uint32_t *)(g_mali.desc_bo.cpu + 0x200u);
    tsd[1] = 31u; /* MALI_LOCAL_STORAGE_NO_WORKGROUP_MEM */
    g_mali.tsd_va = g_mali.desc_bo.gpu_va + 0x200u;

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

static int mali_queue_dispatch(int prog_idx, const void *args, size_t args_bytes, uint32_t w, uint32_t h,
                               uint32_t h0, uint32_t h1) {
    if (g_mali.state != 1 || w == 0u || h == 0u) return 0;
    const MaliCompiledProgram *p = g_mali.progs[prog_idx];
    const uint32_t need_cmds = (g_mali.batch_draws == 0u) ? 16u : 15u; /* WAIT(1<<0) + 14 regs/RUN */
    if (g_mali.batch_draws >= MALI_MAX_BATCH_DRAWS ||
        g_mali.req.cmd_count + need_cmds > MALUM_MALI_MAX_SUBMIT_CMDS ||
        g_mali.req.bo_count + 2u > MALUM_MALI_MAX_SUBMIT_BOS) {
        mali_flush_batch();
        if (g_mali.state != 1) return 0;
    }
    if (!mali_batch_add_bo(h0) || !mali_batch_add_bo(h1)) {
        mali_flush_batch();
        if (g_mali.state != 1) return 0;
        if (!mali_batch_add_bo(h0) || !mali_batch_add_bo(h1)) return 0;
    }

    const uint32_t fau_off = 0x400u + g_mali.batch_draws * MALI_FAU_STRIDE;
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

static int mali_stage_surface(const struct mfws_surface *s, uint64_t *out_va, uint32_t *out_handle,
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

int mfws_init_backend(uint32_t conn) { return mali_ensure_init(conn); }

int mfws_clear(uint32_t conn, const struct mfws_surface *dst, const float rgba[4]) {
    if (!dst || !rgba || !mali_ensure_init(conn)) return 0;
    if (!dst->handle || !dst->va || !dst->width || !dst->height) {
        mali_flush_batch();
        return 0;
    }
    if (dst->fmt == MFWS_FMT_BGRA8 || dst->fmt == MFWS_FMT_RGBA8) {
        if ((dst->pitch & 3u) != 0u) { mali_flush_batch(); return 0; }
        const uint8_t r = clamp_u8(rgba[0]), g = clamp_u8(rgba[1]), b = clamp_u8(rgba[2]), a = clamp_u8(rgba[3]);
        const uint32_t packed = (dst->fmt == MFWS_FMT_RGBA8)
                                    ? (((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | r)
                                    : (((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b);
        MaliClearBgra8Args args = {
            (uint64_t)dst->va + dst->bo_offset, dst->pitch / 4u, 0u, 0u, dst->width, dst->height, packed
        };
        if (mali_queue_dispatch(MALI_PROG_CLEAR_BGRA8, &args, sizeof(args), dst->width, dst->height, dst->handle, 0u)) {
            ++g_mali.total_clears;
            return 1;
        }
    } else if (dst->fmt == MFWS_FMT_RGBA16F) {
        if ((dst->pitch & 7u) != 0u) { mali_flush_batch(); return 0; }
        const uint32_t rg = (uint32_t)f32_to_f16(rgba[0]) | ((uint32_t)f32_to_f16(rgba[1]) << 16);
        const uint32_t ba = (uint32_t)f32_to_f16(rgba[2]) | ((uint32_t)f32_to_f16(rgba[3]) << 16);
        MaliClearRgba16fArgs args = {
            (uint64_t)dst->va + dst->bo_offset, dst->pitch / 8u, 0u, 0u, dst->width, dst->height, rg, ba, 0u
        };
        if (mali_queue_dispatch(MALI_PROG_CLEAR_RGBA16F, &args, sizeof(args), dst->width, dst->height, dst->handle, 0u)) {
            ++g_mali.total_clears;
            return 1;
        }
    }
    mali_flush_batch();
    return 0;
}

int mfws_draw(uint32_t conn, const struct mfws_draw *d) {
    if (!d || !mali_ensure_init(conn)) return 0;
    if (!d->dst.handle || !d->dst.va) { ++g_mali.dec_other; goto decline; }
    if (d->write_mask != 0u && d->write_mask != 0xFu) { ++g_mali.dec_other; goto decline; }

    const int dst_16f = (d->dst.fmt == MFWS_FMT_RGBA16F);
    const int dst_rgba8 = (d->dst.fmt == MFWS_FMT_RGBA8);
    if (!dst_16f && d->dst.fmt != MFWS_FMT_BGRA8 && !dst_rgba8) { ++g_mali.dec_fmt; goto decline; }
    const uint32_t dst_bpp = dst_16f ? 8u : 4u;
    if ((d->dst.pitch % dst_bpp) != 0u) { ++g_mali.dec_fmt; goto decline; }

    /* Blend mode: NONE or premultiplied SOVER (including equivalent MTLBlendState). */
    int sover = 0;
    if (d->blend == MFWS_BLEND_NONE) {
        sover = 0;
    } else if (d->blend == MFWS_BLEND_SOVER) {
        sover = 1;
    } else if (d->blend == MFWS_BLEND_STATE) {
        /* Metal enums: One=1, Zero=0, OneMinusSourceAlpha=5, Add=0. */
        if (d->blend_state[0] == 1u && d->blend_state[1] == 0u && d->blend_state[2] == 0u &&
            d->blend_state[3] == 1u && d->blend_state[4] == 0u && d->blend_state[5] == 0u) {
            sover = 0;
        } else if (d->blend_state[0] == 1u && d->blend_state[1] == 5u && d->blend_state[2] == 0u &&
                   d->blend_state[3] == 1u && d->blend_state[4] == 5u && d->blend_state[5] == 0u) {
            sover = 1;
        } else {
            ++g_mali.dec_blend;
            goto decline;
        }
    } else {
        ++g_mali.dec_blend;
        goto decline;
    }

    /* Decode fragment kind / QuartzCore stage into solid or single-texture quad. */
    uint32_t qflags = (sover ? MALI_QUAD_F_SOVER : 0u) | (dst_rgba8 ? MALI_QUAD_F_DST_SWAP_RB : 0u) |
                      ((dst_16f && d->unbounded) ? MALI_QUAD_F_UNBOUNDED : 0u);
    int need_tex = 0;
    int force_blk = 0, force_zero = 0;

    if (d->fs != 0) {
        switch (d->fs) {
        case MFWS_FS_COLOR:
            qflags |= MALI_QUAD_F_SOLID;
            break;
        case MFWS_FS_TEX:
            need_tex = 1;
            break;
        case MFWS_FS_TEX_ALPHA:
            if (d->tex[0].fmt != MFWS_FMT_R8) { ++g_mali.dec_fmt; goto decline; }
            need_tex = 1;
            break;
        default:
            ++g_mali.dec_other;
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
                goto decline;
            }
            need_tex = 1;
        } else if (d->op == MFWS_OP_IMG && d->texfn == MFWS_TF_NONE) {
            switch (d->in[0]) {
            case MFWS_IN_WHT:
                qflags |= MALI_QUAD_F_SOLID;
                break;
            case MFWS_IN_BLK:
                qflags |= MALI_QUAD_F_SOLID;
                force_blk = 1;
                break;
            case MFWS_IN_ZERO:
                qflags |= MALI_QUAD_F_SOLID;
                force_zero = 1;
                break;
            case MFWS_IN_TEX:
                need_tex = 1;
                break;
            case MFWS_IN_XRG:
                need_tex = 1;
                qflags |= MALI_QUAD_F_SRC_XRG;
                break;
            case MFWS_IN_AAAA:
            case MFWS_IN_RRRR:
                if (d->tex[0].fmt != MFWS_FMT_R8) { ++g_mali.dec_fmt; goto decline; }
                need_tex = 1;
                break;
            default:
                ++g_mali.dec_op[MFWS_OP_IMG];
                goto decline;
            }
        } else {
            if (d->op >= 0 && d->op < MFWS_OP_COUNT) ++g_mali.dec_op[d->op];
            else ++g_mali.dec_other;
            goto decline;
        }
    }

    uint64_t src_va = 0ULL;
    uint32_t src_handle = 0u, src_pitch_px = 0u, src_w = 1u, src_h = 1u;
    if (need_tex) {
        const struct mfws_surface *t = &d->tex[0];
        if (!t->width || !t->height) { ++g_mali.dec_other; goto decline; }
        if (t->cprog != 0u) { ++g_mali.dec_cprog; goto decline; }
        if (t->fmt == MFWS_FMT_BGRA8) {
            /* default */
        } else if (t->fmt == MFWS_FMT_RGBA8) {
            qflags |= MALI_QUAD_F_SWAP_RB;
        } else if (t->fmt == MFWS_FMT_R8) {
            qflags |= MALI_QUAD_F_SRC_R8;
        } else if (t->fmt == MFWS_FMT_RGBA16F) {
            qflags |= MALI_QUAD_F_SRC_16F;
        } else if (t->fmt == MFWS_FMT_RGBA16F_RAW) {
            qflags |= MALI_QUAD_F_SRC_16F | MALI_QUAD_F_SRC_RAW;
        } else {
            ++g_mali.dec_fmt;
            goto decline;
        }
        if (t->linear) qflags |= MALI_QUAD_F_BILINEAR;
        src_w = t->width;
        src_h = t->height;
    }

    MaliRectQuad q;
    const int qrc = mfws_mali_extract_quad(d->verts, d->vok, d->count, d->strip, need_tex, src_w, src_h,
                                           need_tex ? d->tex[0].normalized : 0, d->dst.width, d->dst.height,
                                           d->clip_x0, d->clip_y0, d->clip_x1, d->clip_y1, &q);
    if (qrc == 0) { ++g_mali.dec_quad; goto decline; }
    if (qrc == 2) return 1; /* valid quad completely clipped -> no-op */

    if (need_tex) {
        /* Flush before staging if batch is near capacity so stage_bo offset stays valid. */
        if (g_mali.batch_draws >= MALI_MAX_BATCH_DRAWS ||
            g_mali.req.cmd_count + 16u > MALUM_MALI_MAX_SUBMIT_CMDS ||
            g_mali.req.bo_count + 2u > MALUM_MALI_MAX_SUBMIT_BOS) {
            mali_flush_batch();
            if (g_mali.state != 1) goto decline;
        }
        if (!mali_stage_surface(&d->tex[0], &src_va, &src_handle, &src_pitch_px)) goto decline;
    }

    float cr = q.r, cg = q.g, cb = q.b, ca = q.a;
    if (force_blk) { cr = 0.0f; cg = 0.0f; cb = 0.0f; }
    if (force_zero) { cr = cg = cb = ca = 0.0f; }

    /* Fast path: full opaque solid fill without blend uses the 32-insn clear kernel. */
    if (!need_tex && !sover) {
        if (!dst_16f) {
            const uint8_t r8 = clamp_u8(cr), g8 = clamp_u8(cg), b8 = clamp_u8(cb), a8 = clamp_u8(ca);
            const uint32_t packed = dst_rgba8
                                        ? (((uint32_t)a8 << 24) | ((uint32_t)b8 << 16) | ((uint32_t)g8 << 8) | r8)
                                        : (((uint32_t)a8 << 24) | ((uint32_t)r8 << 16) | ((uint32_t)g8 << 8) | b8);
            MaliClearBgra8Args c8 = {
                (uint64_t)d->dst.va + d->dst.bo_offset, d->dst.pitch / 4u, q.x0, q.y0, q.w, q.h, packed
            };
            if (mali_queue_dispatch(MALI_PROG_CLEAR_BGRA8, &c8, sizeof(c8), q.w, q.h, d->dst.handle, 0u)) {
                ++g_mali.total_draws;
                return 1;
            }
            goto decline;
        } else {
            const uint32_t rg = (uint32_t)f32_to_f16(cr) | ((uint32_t)f32_to_f16(cg) << 16);
            const uint32_t ba = (uint32_t)f32_to_f16(cb) | ((uint32_t)f32_to_f16(ca) << 16);
            MaliClearRgba16fArgs c16 = {
                (uint64_t)d->dst.va + d->dst.bo_offset, d->dst.pitch / 8u, q.x0, q.y0, q.w, q.h, rg, ba, 0u
            };
            if (mali_queue_dispatch(MALI_PROG_CLEAR_RGBA16F, &c16, sizeof(c16), q.w, q.h, d->dst.handle, 0u)) {
                ++g_mali.total_draws;
                return 1;
            }
            goto decline;
        }
    }

    MaliQuadArgs args = {
        (uint64_t)d->dst.va + d->dst.bo_offset,
        src_va,
        d->dst.pitch / dst_bpp,
        src_pitch_px,
        q.x0, q.y0, q.w, q.h,
        src_w, src_h,
        qflags, 0u,
        q.u0, q.v0, q.du_dx, q.dv_dy,
        cr, cg, cb, ca,
    };
    const int prog = dst_16f ? MALI_PROG_QUAD_RGBA16F : MALI_PROG_QUAD_BGRA8;
    if (mali_queue_dispatch(prog, &args, sizeof(args), q.w, q.h, d->dst.handle, src_handle)) {
        ++g_mali.total_draws;
        return 1;
    }

decline:
    mali_flush_batch();
    return 0;
}

int mfws_mali_present(uint32_t conn, uint32_t src_handle, uint64_t src_va, uint32_t src_w, uint32_t src_h,
                      uint32_t src_pitch_bytes, uint32_t src_pf, uint64_t fb_va, uint32_t fb_w, uint32_t fb_h,
                      uint32_t fb_pitch_bytes, uint32_t fit_x, uint32_t fit_y, uint32_t fit_w, uint32_t fit_h) {
    if (!mali_ensure_init(conn) || !src_handle || !src_va || !fb_va || (fb_pitch_bytes & 3u) != 0u) return 0;
    if (fit_w == 0u || fit_h == 0u || fit_x + fit_w > fb_w || fit_y + fit_h > fb_h) return 0;

    const int is_16f = (src_pf == 115u);
    const int is_bgra = (src_pf == 80u || src_pf == 81u);
    const int is_rgba = (src_pf == 70u || src_pf == 71u);
    if (!is_16f && !is_bgra && !is_rgba) return 0;

    const uint32_t src_bpp = is_16f ? 8u : 4u;
    if ((src_pitch_bytes % src_bpp) != 0u) return 0;

    /* Flush any open compositing batch on src before presenting to scanout FB. */
    mali_flush_batch();
    if (g_mali.state != 1) return 0;

    if (fit_x != 0u || fit_y != 0u || fit_w != fb_w || fit_h != fb_h) {
        MaliClearBgra8Args clr = {fb_va, fb_pitch_bytes / 4u, 0u, 0u, fb_w, fb_h, 0xFF000000u};
        (void)mali_queue_dispatch(MALI_PROG_CLEAR_BGRA8, &clr, sizeof(clr), fb_w, fb_h, 0u, 0u);
    }

    int ok = 0;
    if (is_16f && fit_x == 0u && fit_y == 0u && fit_w == fb_w && fit_h == fb_h && src_w == fb_w && src_h == fb_h) {
        MaliBlit16fToBgra8Args blit = {
            fb_va, src_va, fb_pitch_bytes / 4u, src_pitch_bytes / 8u, 0u, 0u, fb_w, fb_h
        };
        ok = mali_queue_dispatch(MALI_PROG_BLIT_16F_TO_BGRA8, &blit, sizeof(blit), fb_w, fb_h, src_handle, 0u);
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
        ok = mali_queue_dispatch(MALI_PROG_QUAD_BGRA8, &q, sizeof(q), fit_w, fit_h, src_handle, 0u);
    }
    if (!ok) return 0;
    mali_flush_batch();
    if (g_mali.state != 1) return 0;
    ++g_mali.total_presents;
    if (g_mali.total_presents == 1u || (g_mali.total_presents % 120u) == 0u) {
        mfws_log("[mfws-mali] %s", mfws_stats());
    }
    return 1;
}

void mfws_flush(void) { mali_flush_batch(); }
void mfws_flush_for(const uint32_t *handles, unsigned n) { (void)handles; (void)n; mali_flush_batch(); }
int mfws_submit_async(void) { mali_flush_batch(); return 0; }
uint64_t mfws_submit_nowait(void) { mali_flush_batch(); return 0ULL; }
int mfws_wait_job(uint64_t seq) { (void)seq; return 1; }
void mfws_onepass_pair(const struct mfws_surface *src, const struct mfws_surface *bgra) { (void)src; (void)bgra; }
void mfws_onepass_forget(uint32_t bgra_handle) { (void)bgra_handle; }
int mfws_onepass(const struct mfws_surface *src, uint32_t bgra_handle, int (*rects)[4], int n) {
    (void)src; (void)bgra_handle; (void)rects; (void)n;
    return 0;
}

const char *mfws_stats(void) {
    const uint64_t avg_us = g_mali.total_submits ? (g_mali.total_gpu_us / g_mali.total_submits) : 0ULL;
    int top_op = -1;
    uint64_t top_op_n = 0ULL;
    for (int i = 0; i < MFWS_OP_COUNT; ++i) {
        if (g_mali.dec_op[i] > top_op_n) { top_op_n = g_mali.dec_op[i]; top_op = i; }
    }
    snprintf(g_mali.stats_buf, sizeof(g_mali.stats_buf),
             "mali-g610: draws=%llu clears=%llu presents=%llu submits=%llu avg=%lluus px=%lluM "
             "dec(op%d=%llu b=%llu q=%llu f=%llu c=%llu o=%llu)",
             (unsigned long long)g_mali.total_draws, (unsigned long long)g_mali.total_clears,
             (unsigned long long)g_mali.total_presents, (unsigned long long)g_mali.total_submits,
             (unsigned long long)avg_us, (unsigned long long)(g_mali.total_pixels / 1000000ULL),
             top_op, (unsigned long long)top_op_n, (unsigned long long)g_mali.dec_blend,
             (unsigned long long)g_mali.dec_quad, (unsigned long long)g_mali.dec_fmt,
             (unsigned long long)g_mali.dec_cprog, (unsigned long long)g_mali.dec_other);
    return g_mali.stats_buf;
}
