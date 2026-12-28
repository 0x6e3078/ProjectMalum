// SPDX-License-Identifier: MIT
/* Radxa ROCK 5B (RK3588) ARM Mali-G610 MP4 (Valhall Gen 10 / CSF) 3D Render Pass Runtime.
 *
 * Implements the mf_job_* / submit_cl render backend hooks for mfcs.c when built with
 * -DMALUM_MALI_COMPUTE=1. Records application Metal 3D draws (mfrp_pass_begin -> mfrp_draw
 * -> mfrp_pass_end), builds Valhall Gen 10 descriptors (Tiler Heap, Tiler Context, FBD,
 * linear RGB RTs, linear ZS, Blend, Depth/Stencil, SPD, TSD, FAU, Binding/Vattr tables),
 * emits multi-batch CSF IDVS + FINISH_TILING + RUN_FRAGMENT streams, and submits via
 * MALUM_MALI_SUBMIT_CSF.
 */

#include <IOKit/IOKitLib.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../malum-kext/rk3588_mali_uapi.h"
#include "mfrp_mali_internal.h"
#include "mfcs_mali_hooks.h"
#include "mfv3d.h"

extern "C" void mfws_log(const char *fmt, ...);
extern "C" void mfws_flush(void);

namespace {

constexpr uint32_t kTilerHeapBytes = 4u * 1024u * 1024u; /* 4 MiB static tiler heap */
constexpr uint32_t kGeomBufBytes = 64u * 1024u;          /* 64 KiB tiler geometry buffer */
constexpr uint32_t kDescArenaInitBytes = 512u * 1024u;   /* grows dynamically if needed */
constexpr uint32_t kMaliThreadsPerCore = 2048u;
constexpr uint32_t kPreloadCacheMax = 16u;

inline uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }

inline uint32_t next_pow2(uint32_t v) {
    if (v <= 1u) return 1u;
    return 1u << (32u - static_cast<uint32_t>(__builtin_clz(v - 1u)));
}

/* ---- Recorded per-draw state (copied out of transient stack structs during mf_job_draw) ---- */

struct MaliRecordedDraw {
    const Mali3dProg *prog;
    bool is_preload, preload_srgb_raw;
    uint64_t preload_base_va;
    uint32_t preload_stride;
    uint32_t prim_mode, vertex_count, first_vertex, instance_count, first_instance;
    int32_t base_vertex;
    bool indexed, primitive_restart;
    uint32_t index_type, index_size, index_handle;
    uint64_t index_va;
    float vp_x, vp_y, vp_w, vp_h, vp_zmin, vp_zmax, point_size;
    bool has_scissor, front_ccw, discard;
    uint32_t sc_x0, sc_y0, sc_x1, sc_y1;
    uint8_t cull_mode, depth_func;
    bool depth_enable, depth_write, depth_clamp, depth_bias_enable, stencil_enable;
    float depth_bias_factor, depth_bias_units, depth_bias_limit;
    struct mf_stencil_face stencil_front, stencil_back;
    struct mf_draw_rt rt[MF_MAX_RTS];
    uint32_t nrt;
    bool has_blend_color;
    float blend_color[4];
    Mali3dBinding bindings[MALI_3D_MAX_UBOS];
    uint32_t binding_handles[MALI_3D_MAX_UBOS];
    bool binding_write[MALI_3D_MAX_UBOS];
    uint32_t binding_count;
    Mali3dVattrDesc vattrs[MALI_3D_MAX_ATTRS];
    uint32_t vattr_handles[MALI_3D_MAX_ATTRS];
    uint32_t nattrs;
};

struct MaliJobRec {
    struct mf_job *owner;
    uint32_t width, height, nrt;
    struct mf_rt_target rts[MF_MAX_RTS];
    bool has_zs;
    enum mf_format zs_fmt;
    struct mf_zs_target zs[2];
    float clear_depth;
    uint8_t clear_stencil;
    MaliRecordedDraw *draws;
    uint32_t ndraws, cap_draws;
    bool submitted_ok;
};

struct PreloadCacheEnt {
    bool valid, is_depth;
    enum mf_format fmt;
    uint32_t rt_idx;
    Mali3dProg prog;
};

struct Mali3dState {
    pthread_mutex_t lock;
    bool ready, disabled;
    uint32_t conn;
    Mali3dBo heap_bo, geom_bo, sample_pos_bo, desc_bo, tls_bo;
    PreloadCacheEnt preload[kPreloadCacheMax];
    uint32_t npreload;
    uint64_t total_passes, total_draws, last_job_us;
    uint32_t consecutive_fails;
};

Mali3dState g_rp = {PTHREAD_MUTEX_INITIALIZER, false, false, 0, {}, {}, {}, {}, {}, {}, 0, 0, 0, 0, 0};

bool ensure_3d_state_locked(uint32_t conn) {
    if (g_rp.disabled) return false;
    if (g_rp.ready && g_rp.conn == conn) return true;
    if (!conn) return false;

    if (!g_rp.heap_bo.handle && !mf_mali_bo_alloc_raw(conn, kTilerHeapBytes, 0u, true, &g_rp.heap_bo)) return false;
    if (!g_rp.geom_bo.handle && !mf_mali_bo_alloc_raw(conn, kGeomBufBytes, 0u, false, &g_rp.geom_bo)) return false;
    if (!g_rp.sample_pos_bo.handle) {
        if (!mf_mali_bo_alloc_raw(conn, 4096u, 0u, true, &g_rp.sample_pos_bo)) return false;
        mali_pack_sample_positions_1x(reinterpret_cast<uint32_t *>(g_rp.sample_pos_bo.cpu));
    }
    if (!g_rp.desc_bo.handle && !mf_mali_bo_alloc_raw(conn, kDescArenaInitBytes, 0u, true, &g_rp.desc_bo))
        return false;

    g_rp.conn = conn;
    g_rp.ready = true;
    return true;
}

bool ensure_grow_bo_locked(uint32_t conn, Mali3dBo *bo, uint64_t need, bool need_map) {
    if (need == 0ULL) return true;
    if (bo->handle && bo->size >= need) return true;
    if (need > MALUM_MALI_MAX_BO_BYTES) return false;
    uint64_t alloc_sz = next_pow2(static_cast<uint32_t>(need));
    if (alloc_sz < need) alloc_sz = (need + 4095ULL) & ~4095ULL;
    if (alloc_sz > MALUM_MALI_MAX_BO_BYTES) alloc_sz = MALUM_MALI_MAX_BO_BYTES;
    Mali3dBo next{};
    if (!mf_mali_bo_alloc_raw(conn, alloc_sz, 0u, need_map, &next)) return false;
    mf_mali_bo_free_raw(conn, bo);
    *bo = next;
    return true;
}

const Mali3dProg *get_preload_prog_locked(uint32_t conn, enum mf_format fmt, uint32_t rt_idx, bool is_depth) {
    for (uint32_t i = 0; i < g_rp.npreload; ++i) {
        const PreloadCacheEnt &e = g_rp.preload[i];
        if (e.valid && e.is_depth == is_depth && (is_depth || (e.fmt == fmt && e.rt_idx == rt_idx))) return &e.prog;
    }
    if (g_rp.npreload >= kPreloadCacheMax) return nullptr;
    PreloadCacheEnt &slot = g_rp.preload[g_rp.npreload];
    if (!mali_3d_compile_preload(conn, fmt, rt_idx, is_depth, &slot.prog)) return nullptr;
    slot.valid = true;
    slot.is_depth = is_depth;
    slot.fmt = fmt;
    slot.rt_idx = rt_idx;
    ++g_rp.npreload;
    return &slot.prog;
}

uint16_t pack_blend_const_u16(const MaliRecordedDraw *dr) {
    if (!dr->has_blend_color) return 0u;
    float v = dr->blend_color[3];
    for (uint32_t i = 0; i < dr->nrt; ++i) {
        if (dr->rt[i].blend && (dr->rt[i].src_rgb == 10u || dr->rt[i].src_rgb == 11u || dr->rt[i].dst_rgb == 10u ||
                                dr->rt[i].dst_rgb == 11u)) {
            v = dr->blend_color[0];
            break;
        }
    }
    if (v <= 0.0f) return 0u;
    if (v >= 1.0f) return 65535u;
    return static_cast<uint16_t>(v * 65535.0f + 0.5f);
}

/* ---- CSF batch submission helper ---- */

struct CsfBatch {
    MalumMaliCsfSubmit req;
};

void batch_reset(CsfBatch *b) {
    memset(&b->req, 0, sizeof(b->req));
    b->req.flags = MALUM_MALI_SUBMIT_F_SYNC_MASKS;
    b->req.timeout_us = 2500000u;
}

bool batch_add_bo(CsfBatch *b, uint32_t handle, bool is_write, bool skip_pre) {
    if (handle < MALUM_MALI_BO_HANDLE_BASE || handle >= 0xF000u) return true;
    for (uint32_t i = 0; i < b->req.bo_count; ++i) {
        if (b->req.bo_handles[i] == handle) {
            if (is_write) b->req.bo_write_mask |= (1u << i);
            if (!skip_pre) b->req.bo_skip_pre_mask &= ~(1u << i);
            return true;
        }
    }
    if (b->req.bo_count >= MALUM_MALI_MAX_SUBMIT_BOS) return false;
    const uint32_t idx = b->req.bo_count++;
    b->req.bo_handles[idx] = handle;
    if (is_write) b->req.bo_write_mask |= (1u << idx);
    if (skip_pre) b->req.bo_skip_pre_mask |= (1u << idx);
    return true;
}

bool batch_can_fit_bos(const CsfBatch *b, uint32_t extra_bos) {
    return b->req.bo_count + extra_bos <= MALUM_MALI_MAX_SUBMIT_BOS;
}

bool batch_flush(uint32_t conn, CsfBatch *b, uint64_t *elapsed_us) {
    if (b->req.cmd_count == 0u) return true;
    uint64_t out[2] = {0, 0};
    uint32_t out_cnt = 2u;
    const kern_return_t kr = IOConnectCallMethod(conn, MALUM_MALI_SUBMIT_CSF, nullptr, 0, &b->req, sizeof(b->req),
                                                 out, &out_cnt, nullptr, nullptr);
    if (kr != KERN_SUCCESS) {
        mfws_log("[mfrp-mali] SUBMIT_CSF failed (kr=0x%x cmds=%u bos=%u)", kr, b->req.cmd_count, b->req.bo_count);
        return false;
    }
    if (elapsed_us) *elapsed_us += out[1];
    batch_reset(b);
    return true;
}

/* ---- Arena allocator inside g_rp.desc_bo ---- */

struct ArenaAlloc {
    uint8_t *cpu;
    uint64_t gpu_va;
    uint32_t off;
    uint32_t cap;
};

bool arena_alloc(ArenaAlloc *a, uint32_t bytes, uint32_t align, void **out_cpu, uint64_t *out_va) {
    const uint32_t aligned = align_up(a->off, align);
    if (aligned + bytes > a->cap) return false;
    *out_cpu = a->cpu + aligned;
    *out_va = a->gpu_va + aligned;
    memset(*out_cpu, 0, bytes);
    a->off = aligned + bytes;
    return true;
}

/* ---- Execute a recorded Mali 3D render pass ---- */

bool execute_mali_job(MaliJobRec *rec) {
    const uint32_t conn = mf_mali_get_conn();
    if (!conn || !rec || !rec->width || !rec->height) return false;
    mfws_flush();
    pthread_mutex_lock(&g_rp.lock);
    if (!ensure_3d_state_locked(conn)) { pthread_mutex_unlock(&g_rp.lock); return false; }

    const uint32_t rt_count = rec->nrt ? rec->nrt : 1u;

    /* 1. Build optional preload draws for any color/depth attachment with MTLLoadActionLoad. */
    MaliRecordedDraw preloads[MF_MAX_RTS + 1];
    uint32_t npreloads = 0u;
    auto init_preload = [&](MaliRecordedDraw &d, const Mali3dProg *pp, uint64_t base_va, uint32_t stride,
                            uint32_t handle) {
        memset(&d, 0, sizeof(d));
        d.prog = pp; d.is_preload = true; d.preload_base_va = base_va; d.preload_stride = stride;
        d.prim_mode = MALI_DRAW_TRIANGLES; d.vertex_count = 3u; d.instance_count = 1u;
        d.vp_w = static_cast<float>(rec->width); d.vp_h = static_cast<float>(rec->height); d.vp_zmax = 1.0f;
        d.depth_func = MALI_FUNC_ALWAYS; d.nrt = rt_count;
        d.binding_handles[0] = handle; d.binding_count = 1u;
    };
    for (uint32_t i = 0; i < rec->nrt; ++i) {
        const struct mf_rt_target *rt = &rec->rts[i];
        if (!rt->surf.bo || rt->load != MF_LOAD_LOAD) continue;
        const Mali3dProg *pp = get_preload_prog_locked(conn, rt->surf.format, i, false);
        if (!pp) { pthread_mutex_unlock(&g_rp.lock); return false; }
        MaliRecordedDraw &d = preloads[npreloads++];
        init_preload(d, pp, static_cast<uint64_t>(rt->surf.bo->offset) + rt->surf.offset, rt->surf.stride,
                     rt->surf.bo->handle);
        d.preload_srgb_raw = mali_3d_rt_fmt_info(rt->surf.format).srgb;
        d.rt[i].write_mask = 0xFu;
    }
    if (rec->has_zs && rec->zs[0].surf.bo && rec->zs[0].load && rec->zs_fmt == MF_FORMAT_D32F) {
        const Mali3dProg *zp = get_preload_prog_locked(conn, MF_FORMAT_D32F, 0u, true);
        if (zp) {
            MaliRecordedDraw &d = preloads[npreloads++];
            init_preload(d, zp, static_cast<uint64_t>(rec->zs[0].surf.bo->offset) + rec->zs[0].surf.offset,
                         rec->zs[0].surf.stride, rec->zs[0].surf.bo->handle);
            d.depth_enable = true; d.depth_write = true;
        }
    }

    const uint32_t total_draws = npreloads + rec->ndraws;

    /* 2. Size Descriptor Arena & TLS BO for this pass. */
    uint32_t max_tls = 0u;
    for (uint32_t di = 0; di < rec->ndraws; ++di) {
        const Mali3dProg *p = rec->draws[di].prog;
        if (p->vs_tls_size > max_tls) max_tls = p->vs_tls_size;
        if (p->fs_tls_size > max_tls) max_tls = p->fs_tls_size;
    }
    uint64_t tls_va = 0ULL;
    uint32_t tls_log2 = 0u;
    if (max_tls > 0u) {
        const uint32_t units16 = (max_tls + 15u) / 16u;
        const uint32_t per_thread = next_pow2(units16) * 16u;
        tls_log2 = mali_log2_u32(next_pow2(units16));
        const uint64_t need_tls =
            static_cast<uint64_t>(per_thread) * kMaliThreadsPerCore * mf_mali_get_core_id_range();
        if (!ensure_grow_bo_locked(conn, &g_rp.tls_bo, need_tls, false)) {
            pthread_mutex_unlock(&g_rp.lock);
            return false;
        }
        tls_va = g_rp.tls_bo.gpu_va;
    }

    const uint64_t need_desc = 4096ULL + static_cast<uint64_t>(total_draws) * 3072ULL;
    if (!ensure_grow_bo_locked(conn, &g_rp.desc_bo, need_desc, true)) { pthread_mutex_unlock(&g_rp.lock); return false; }
    memset(g_rp.heap_bo.cpu, 0, 64u); /* Reset Tiler Heap 64-byte chunk header */
    ArenaAlloc arena = {g_rp.desc_bo.cpu, g_rp.desc_bo.gpu_va, 0u, static_cast<uint32_t>(g_rp.desc_bo.size)};

    /* 3. Pack Tiler Heap (32 B), Tiler Context (128 B), Shared TSD (32 B), and FBD + ZS + RTs. */
    void *heap_desc_cpu = nullptr, *tiler_ctx_cpu = nullptr, *tsd_cpu = nullptr;
    uint64_t heap_desc_va = 0ULL, tiler_ctx_va = 0ULL, tsd_va = 0ULL;
    if (!arena_alloc(&arena, 64u, 64u, &heap_desc_cpu, &heap_desc_va) ||
        !arena_alloc(&arena, 128u, 64u, &tiler_ctx_cpu, &tiler_ctx_va) ||
        !arena_alloc(&arena, 64u, 64u, &tsd_cpu, &tsd_va)) { pthread_mutex_unlock(&g_rp.lock); return false; }
    mali_pack_tiler_heap(static_cast<uint32_t *>(heap_desc_cpu), g_rp.heap_bo.gpu_va, kTilerHeapBytes);
    mali_pack_tiler_ctx(static_cast<uint32_t *>(tiler_ctx_cpu), rec->width, rec->height,
                        mali_tiler_hierarchy_mask(rec->width, rec->height), heap_desc_va, g_rp.geom_bo.gpu_va,
                        kGeomBufBytes, true /* Metal: first provoking vertex */);
    mali_pack_tsd(static_cast<uint32_t *>(tsd_cpu), tls_log2, tls_va);

    /* Compute per-RT tilebuffer byte budget (16x16 = 256 px tiles, shrink tile if > 32 KiB total). */
    uint32_t total_bpp = 0u;
    for (uint32_t i = 0; i < rt_count; ++i) {
        const struct mf_rt_target *rt = &rec->rts[i];
        const Mali3dRtFmtInfo fi = rt->surf.bo ? mali_3d_rt_fmt_info(rt->surf.format) : mali_3d_rt_fmt_info(MF_FORMAT_BGRA8_UNORM);
        total_bpp += (fi.cpp < 4u) ? 4u : fi.cpp;
    }
    uint32_t tile_px = 256u;
    while (tile_px > 16u && (total_bpp * tile_px) > 32768u) tile_px >>= 1;
    uint32_t rt_tile_off[MF_MAX_RTS] = {};
    uint32_t cur_tb_off = 0u;
    for (uint32_t i = 0; i < rt_count; ++i) {
        rt_tile_off[i] = cur_tb_off;
        const struct mf_rt_target *rt = &rec->rts[i];
        const Mali3dRtFmtInfo fi = rt->surf.bo ? mali_3d_rt_fmt_info(rt->surf.format) : mali_3d_rt_fmt_info(MF_FORMAT_BGRA8_UNORM);
        const uint32_t bpp = (fi.cpp < 4u) ? 4u : fi.cpp;
        cur_tb_off += align_up(bpp * tile_px, 16u);
    }
    const uint32_t color_buf_alloc_B = align_up(cur_tb_off ? cur_tb_off : 1024u, 1024u);

    const bool z_store = rec->has_zs && rec->zs[0].surf.bo && rec->zs[0].store;
    const bool s_store = rec->has_zs && rec->zs[1].surf.bo && rec->zs[1].store;
    const bool has_zs_ext = z_store || s_store;
    const uint32_t fbd_bytes = 128u + (has_zs_ext ? 64u : 0u) + rt_count * 64u;
    void *fbd_cpu = nullptr;
    uint64_t fbd_va = 0ULL;
    if (!arena_alloc(&arena, fbd_bytes, 64u, &fbd_cpu, &fbd_va)) {
        pthread_mutex_unlock(&g_rp.lock);
        return false;
    }

    MaliFbdParams fbdp{};
    fbdp.width = rec->width;
    fbdp.height = rec->height;
    fbdp.bound_min_x = 0u;
    fbdp.bound_min_y = 0u;
    fbdp.bound_max_x = rec->width - 1u;
    fbdp.bound_max_y = rec->height - 1u;
    fbdp.effective_tile_px = tile_px;
    fbdp.rt_count = rt_count;
    fbdp.color_buf_alloc_B = color_buf_alloc_B;
    fbdp.sample_pos_va = g_rp.sample_pos_bo.gpu_va;
    fbdp.tiler_ctx_va = (total_draws > 0u) ? tiler_ctx_va : 0ULL;
    fbdp.has_zs_crc_ext = has_zs_ext;
    /* FBD z/s_write_enable control RAM writeback via the ZS CRC Extension (Mesa pan_fb.c:932,939);
     * on-chip Z/S testing still works when store==DontCare via z_internal_fmt + ZSD depth_write. */
    fbdp.z_write_enable = z_store;
    fbdp.s_write_enable = s_store;
    fbdp.z_internal_fmt = (rec->zs_fmt == MF_FORMAT_D16)    ? MALI_Z_INT_D16
                          : (rec->zs_fmt == MF_FORMAT_D24S8) ? MALI_Z_INT_D24
                                                             : MALI_Z_INT_D32;
    fbdp.z_clear = rec->clear_depth;
    fbdp.s_clear = rec->clear_stencil;
    auto *fbd_w = static_cast<uint32_t *>(fbd_cpu);
    mali_pack_fbd(fbd_w, &fbdp);
    /* Clear bit 15 (point_sprite_coord_origin_max_y = 0 -> LOWER_LEFT) so air2nir's 1-y flip
     * produces Metal top-left [[point_coord]]. */
    fbd_w[11] &= ~(1u << 15);

    uint8_t *cur_ext = static_cast<uint8_t *>(fbd_cpu) + 128u;
    if (has_zs_ext) {
        const uint32_t z_fmt = !z_store                       ? 0u
                               : (rec->zs_fmt == MF_FORMAT_D16) ? MALI_ZS_D16
                               : (rec->zs_fmt == MF_FORMAT_D24S8) ? MALI_ZS_D24S8
                                                                  : MALI_ZS_D32;
        const uint64_t z_va = z_store ? (static_cast<uint64_t>(rec->zs[0].surf.bo->offset) + rec->zs[0].surf.offset)
                                      : 0ULL;
        const uint32_t z_stride = z_store ? rec->zs[0].surf.stride : 0u;
        const uint32_t s_fmt = s_store ? MALI_S_S8 : 0u;
        const uint64_t s_va = s_store ? (static_cast<uint64_t>(rec->zs[1].surf.bo->offset) + rec->zs[1].surf.offset)
                                      : 0ULL;
        const uint32_t s_stride = s_store ? rec->zs[1].surf.stride : 0u;
        mali_pack_zs_linear(reinterpret_cast<uint32_t *>(cur_ext), z_fmt, z_va, z_stride, z_stride * rec->height,
                            true, s_fmt, s_va, s_stride, s_stride * rec->height);
        cur_ext += 64u;
    }

    for (uint32_t i = 0; i < rt_count; ++i) {
        const struct mf_rt_target *rt = &rec->rts[i];
        MaliRgbRtParams rp{};
        rp.internal_buf_off_B = rt_tile_off[i];
        if (rt->surf.bo) {
            const Mali3dRtFmtInfo fi = mali_3d_rt_fmt_info(rt->surf.format);
            rp.internal_fmt = fi.internal_fmt;
            rp.writeback_fmt = fi.writeback_fmt;
            rp.swizzle = fi.swizzle;
            rp.srgb = fi.srgb;
            rp.write_enable = rt->store;
            rp.clean_tile_write = (rt->load == MF_LOAD_CLEAR);
            rp.base_va = static_cast<uint64_t>(rt->surf.bo->offset) + rt->surf.offset;
            rp.row_stride = rt->surf.stride;
            rp.surface_stride = rt->surf.stride * rec->height;
            if (rt->load == MF_LOAD_CLEAR) {
                mali_3d_pack_clear_color(rt->surf.format, rt->clear, rp.clear);
            }
        } else {
            rp.internal_fmt = MALI_CB_INT_R8G8B8A8;
            rp.writeback_fmt = MALI_WB_R8G8B8A8;
            rp.swizzle = MALI_SWIZZLE_RGBA;
            rp.write_enable = false;
        }
        mali_pack_rgb_rt(reinterpret_cast<uint32_t *>(cur_ext + i * 64u), &rp);
    }

    /* 4. Emit draws in multi-batch CSF streams (keeps each submit <= 256 cmds & <= 32 BOs). */
    CsfBatch batch;
    batch_reset(&batch);
    uint64_t pass_elapsed_us = 0ULL;
    uint32_t emitted_draws = 0u;
    bool ok = true;

    auto start_batch_preamble = [&]() -> bool {
        if (batch.req.cmd_count != 0u) return true;
        if (!batch_add_bo(&batch, g_rp.desc_bo.handle, true, false) ||
            !batch_add_bo(&batch, g_rp.heap_bo.handle, true, false) ||
            !batch_add_bo(&batch, g_rp.geom_bo.handle, false, true) ||
            !batch_add_bo(&batch, g_rp.sample_pos_bo.handle, false, false)) {
            return false;
        }
        if (tls_va) batch_add_bo(&batch, g_rp.tls_bo.handle, false, true);
        uint32_t &n = batch.req.cmd_count;
        batch.req.cmds[n++] = mali_cs_req_resource(0xFu);
        batch.req.cmds[n++] = mali_cs_set_sb_entry(0u, 0u);
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_SRT_0, 0ULL);
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_SRT_2, 0ULL);
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_TSD_0, tsd_va);
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_TILER_CTX, tiler_ctx_va);
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_OQ, 0ULL);
        return true;
    };

    for (uint32_t di = 0; di < total_draws && ok; ++di) {
        const MaliRecordedDraw *dr = (di < npreloads) ? &preloads[di] : &rec->draws[di - npreloads];
        const Mali3dProg *prog = dr->prog;

        /* Worst-case per-draw command count is 34 qwords; flush batch cleanly if nearly full. */
        const uint32_t draw_max_bos = 4u + dr->binding_count + dr->nattrs + (dr->indexed ? 1u : 0u);
        if (batch.req.cmd_count > 0u &&
            (batch.req.cmd_count + 42u > MALUM_MALI_MAX_SUBMIT_CMDS || !batch_can_fit_bos(&batch, draw_max_bos))) {
            batch.req.cmds[batch.req.cmd_count++] = mali_cs_wait(1u << 0);
            ok = batch_flush(conn, &batch, &pass_elapsed_us);
            if (!ok) break;
        }
        if (!start_batch_preamble()) {
            ok = false;
            break;
        }

        /* Pin shader BOs + draw bindings/vattrs/IB in this batch's BO list. */
        bool bos_ok = batch_add_bo(&batch, prog->vs_bo.handle, false, false) &&
                      batch_add_bo(&batch, prog->fs_bo.handle, false, false);
        if (dr->indexed) bos_ok = bos_ok && batch_add_bo(&batch, dr->index_handle, false, false);
        for (uint32_t i = 0; i < dr->binding_count && bos_ok; ++i)
            bos_ok = batch_add_bo(&batch, dr->binding_handles[i], dr->binding_write[i], false);
        for (uint32_t i = 0; i < dr->nattrs && bos_ok; ++i)
            bos_ok = batch_add_bo(&batch, dr->vattr_handles[i], false, false);
        if (!bos_ok) {
            /* Single draw exceeded 32 BOs — flush current batch and retry on a fresh batch. */
            if (batch.req.cmd_count > 7u) {
                batch.req.cmds[batch.req.cmd_count++] = mali_cs_wait(1u << 0);
                if (!batch_flush(conn, &batch, &pass_elapsed_us) || !start_batch_preamble()) {
                    ok = false;
                    break;
                }
                bos_ok = batch_add_bo(&batch, prog->vs_bo.handle, false, false) &&
                         batch_add_bo(&batch, prog->fs_bo.handle, false, false);
                if (dr->indexed) bos_ok = bos_ok && batch_add_bo(&batch, dr->index_handle, false, false);
                for (uint32_t i = 0; i < dr->binding_count && bos_ok; ++i)
                    bos_ok = batch_add_bo(&batch, dr->binding_handles[i], dr->binding_write[i], false);
                for (uint32_t i = 0; i < dr->nattrs && bos_ok; ++i)
                    bos_ok = batch_add_bo(&batch, dr->vattr_handles[i], false, false);
            }
            if (!bos_ok) {
                mfws_log("[mfrp-mali] single draw exceeds %u BOs", MALUM_MALI_MAX_SUBMIT_BOS);
                ok = false;
                break;
            }
        }

        /* Allocate per-draw descriptors in arena. */
        void *spd_pos_cpu = nullptr, *spd_var_cpu = nullptr, *spd_fs_cpu = nullptr;
        void *zsd_cpu = nullptr, *blend_cpu = nullptr, *vs_fau_cpu = nullptr, *fs_fau_cpu = nullptr;
        void *tbl_cpu = nullptr, *vattr_cpu = nullptr;
        uint64_t spd_pos_va = 0ULL, spd_var_va = 0ULL, spd_fs_va = 0ULL;
        uint64_t zsd_va = 0ULL, blend_va = 0ULL, vs_fau_va = 0ULL, fs_fau_va = 0ULL;
        uint64_t tbl_va = 0ULL, vattr_va = 0ULL;

        const uint32_t vs_fau_bytes = align_up(prog->vs_fau_slots * 8u, 64u);
        const uint32_t fs_fau_bytes = align_up(prog->fs_fau_slots * 8u, 64u);
        if (!arena_alloc(&arena, 32u, 32u, &spd_pos_cpu, &spd_pos_va) ||
            !arena_alloc(&arena, 32u, 32u, &spd_fs_cpu, &spd_fs_va) ||
            !arena_alloc(&arena, 32u, 32u, &zsd_cpu, &zsd_va) ||
            !arena_alloc(&arena, rt_count * 16u, 64u, &blend_cpu, &blend_va) ||
            !arena_alloc(&arena, vs_fau_bytes ? vs_fau_bytes : 64u, 64u, &vs_fau_cpu, &vs_fau_va) ||
            !arena_alloc(&arena, fs_fau_bytes ? fs_fau_bytes : 64u, 64u, &fs_fau_cpu, &fs_fau_va)) {
            ok = false;
            break;
        }
        if (prog->vs_has_secondary) {
            if (!arena_alloc(&arena, 32u, 32u, &spd_var_cpu, &spd_var_va)) {
                ok = false;
                break;
            }
            mali_pack_spd(static_cast<uint32_t *>(spd_var_cpu), MALI_STAGE_VERTEX,
                          prog->vs_bo.gpu_va + prog->vs_secondary_offset, prog->vs_sec_preload,
                          prog->vs_sec_reg_alloc, false);
        }
        mali_pack_spd(static_cast<uint32_t *>(spd_pos_cpu), MALI_STAGE_VERTEX, prog->vs_bo.gpu_va, prog->vs_preload,
                      prog->vs_reg_alloc, false);
        mali_pack_spd(static_cast<uint32_t *>(spd_fs_cpu), MALI_STAGE_FRAGMENT, prog->fs_bo.gpu_va, prog->fs_preload,
                      prog->fs_reg_alloc, prog->fs_requires_helpers);

        if (!dr->is_preload) {
            if (!arena_alloc(&arena, MALI_3D_MAX_UBOS * sizeof(Mali3dBinding), 64u, &tbl_cpu, &tbl_va) ||
                !arena_alloc(&arena, MALI_3D_MAX_ATTRS * sizeof(Mali3dVattrDesc), 64u, &vattr_cpu, &vattr_va)) {
                ok = false;
                break;
            }
            memcpy(tbl_cpu, dr->bindings, sizeof(dr->bindings));
            memcpy(vattr_cpu, dr->vattrs, sizeof(dr->vattrs));
        }

        /* Fill VS FAU push constants + compiler FAU constants.
         * Metal NDC has +Y UP while Mali framebuffer has +Y DOWN, so negate vp_scale.y! */
        const float vpw = (dr->vp_w != 0.0f) ? dr->vp_w : static_cast<float>(rec->width);
        const float vph = (dr->vp_h != 0.0f) ? dr->vp_h : static_cast<float>(rec->height);
        const float zmin = (dr->vp_zmin == 0.0f && dr->vp_zmax == 0.0f) ? 0.0f : dr->vp_zmin;
        const float zmax = (dr->vp_zmin == 0.0f && dr->vp_zmax == 0.0f) ? 1.0f : dr->vp_zmax;
        Mali3dVsPush vpush{};
        vpush.table_va = tbl_va;
        vpush.vattr_va = vattr_va;
        vpush.vp_scale[0] = vpw * 0.5f;
        vpush.vp_scale[1] = dr->is_preload ? (vph * 0.5f) : (-vph * 0.5f);
        vpush.vp_scale[2] = zmax - zmin;
        vpush.vp_offset[0] = dr->vp_x + vpw * 0.5f;
        vpush.vp_offset[1] = dr->vp_y + vph * 0.5f;
        vpush.vp_offset[2] = zmin;
        vpush.base_vertex = dr->base_vertex;
        vpush.base_instance = dr->first_instance;
        vpush.first_vertex = dr->indexed ? static_cast<uint32_t>(dr->base_vertex) : dr->first_vertex;
        memcpy(vs_fau_cpu, &vpush, sizeof(vpush));
        auto *vs_fau_u32 = static_cast<uint32_t *>(vs_fau_cpu);
        for (uint32_t w = sizeof(Mali3dVsPush) / 4u; w < prog->vs_fau_words; ++w) {
            if (prog->vs_fau_const_mask[w >> 3] & (1u << (w & 7u))) vs_fau_u32[w] = prog->vs_fau_consts[w];
        }

        /* Fill FS FAU push constants + compiler FAU constants. */
        Mali3dFsPush fpush{};
        if (dr->is_preload) {
            fpush.table_va = dr->preload_base_va;
            fpush.pad = static_cast<uint64_t>(dr->preload_stride);
        } else {
            fpush.table_va = tbl_va;
        }
        memcpy(fs_fau_cpu, &fpush, sizeof(fpush));
        auto *fs_fau_u32 = static_cast<uint32_t *>(fs_fau_cpu);
        for (uint32_t w = sizeof(Mali3dFsPush) / 4u; w < prog->fs_fau_words; ++w) {
            if (prog->fs_fau_const_mask[w >> 3] & (1u << (w & 7u))) fs_fau_u32[w] = prog->fs_fau_consts[w];
        }

    MaliDepthStencilParams zsp{};
    zsp.depth_func = dr->depth_enable ? dr->depth_func : MALI_FUNC_ALWAYS;
    zsp.depth_write = dr->depth_enable && dr->depth_write;
    zsp.depth_cull = !dr->depth_clamp;
    zsp.depth_from_shader = prog->fs_writes_depth;
    zsp.depth_bias_enable = dr->depth_bias_enable;
    zsp.depth_units = dr->depth_bias_units; zsp.depth_factor = dr->depth_bias_factor; zsp.depth_bias_clamp = dr->depth_bias_limit;
    zsp.stencil_enable = dr->stencil_enable; zsp.stencil_from_shader = prog->fs_writes_stencil;
    if (dr->stencil_enable) {
        zsp.front_func = dr->stencil_front.func; zsp.front_sfail = mali_3d_v3d_stencil(dr->stencil_front.fail_op);
        zsp.front_dfail = mali_3d_v3d_stencil(dr->stencil_front.depth_fail_op);
        zsp.front_dpass = mali_3d_v3d_stencil(dr->stencil_front.pass_op);
        zsp.front_wmask = dr->stencil_front.write_mask; zsp.front_vmask = dr->stencil_front.compare_mask; zsp.front_ref = dr->stencil_front.ref;
        zsp.back_func = dr->stencil_back.func; zsp.back_sfail = mali_3d_v3d_stencil(dr->stencil_back.fail_op);
        zsp.back_dfail = mali_3d_v3d_stencil(dr->stencil_back.depth_fail_op);
        zsp.back_dpass = mali_3d_v3d_stencil(dr->stencil_back.pass_op);
        zsp.back_wmask = dr->stencil_back.write_mask; zsp.back_vmask = dr->stencil_back.compare_mask; zsp.back_ref = dr->stencil_back.ref;
    }
    mali_pack_depth_stencil_full(static_cast<uint32_t *>(zsd_cpu), &zsp);

        /* Fill Blend descriptor array (SR50). */
        uint8_t rt_write_mask = 0u;
        bool any_blend_reads_dst = prog->fs_reads_outputs;
        const uint16_t bconst = pack_blend_const_u16(dr);
        for (uint32_t i = 0; i < rt_count; ++i) {
            auto *bd = static_cast<uint32_t *>(blend_cpu) + i * 4u;
            const struct mf_rt_target *rt = &rec->rts[i];
            const Mali3dRtFmtInfo fi =
                rt->surf.bo ? mali_3d_rt_fmt_info(rt->surf.format) : mali_3d_rt_fmt_info(MF_FORMAT_BGRA8_UNORM);
            const struct mf_draw_rt *drt = &dr->rt[i];
            if (!rt->surf.bo || drt->write_mask == 0u || dr->discard) {
                mali_pack_blend_off(bd, i, fi.conv_mem_fmt);
                continue;
            }
            rt_write_mask |= static_cast<uint8_t>(1u << i);
            const bool reads_dst = !fi.is_raw && mali_3d_blend_reads_dest(drt);
            if (reads_dst) any_blend_reads_dst = true;
            const bool is_srgb = fi.srgb && !dr->preload_srgb_raw;
            const bool opaque = !reads_dst && !prog->alpha_to_one;
            const uint32_t rgb_fn =
                drt->blend ? mali_3d_pack_v3d_blend_chan(drt->mode_rgb, drt->src_rgb, drt->dst_rgb, false)
                           : mali_pack_blend_fn(MALI_BLEND_A_ZERO, false, MALI_BLEND_B_SRC, false,
                                                MALI_BLEND_C_ZERO, true);
            const uint32_t alpha_fn =
                drt->blend ? mali_3d_pack_v3d_blend_chan(drt->mode_a, drt->src_a, drt->dst_a, true)
                           : mali_pack_blend_fn(MALI_BLEND_A_ZERO, false, MALI_BLEND_B_SRC, false,
                                                MALI_BLEND_C_ZERO, true);
            mali_pack_blend_ff_ex(bd, i, fi.conv_mem_fmt, is_srgb, fi.is_raw, 4u /* panvk: conversion needs 4 */,
                                  (i == 0u) && prog->alpha_to_one, rgb_fn, alpha_fn, drt->write_mask, bconst,
                                  reads_dst, opaque);
        }

        /* Compute scissor box (clamped to framebuffer and intersected with viewport). */
        uint32_t sx0 = 0u, sy0 = 0u, sx1 = rec->width, sy1 = rec->height;
        if (dr->has_scissor) {
            if (dr->sc_x0 > sx0) sx0 = dr->sc_x0;
            if (dr->sc_y0 > sy0) sy0 = dr->sc_y0;
            if (dr->sc_x1 < sx1) sx1 = dr->sc_x1;
            if (dr->sc_y1 < sy1) sy1 = dr->sc_y1;
        }
        if (sx0 >= sx1 || sy0 >= sy1) continue; /* empty scissor */

        /* DCD0 / 1 / 2 + Primitive Flags.
         * Note: With vp_scale.y negated, CW in Metal NDC maps to CW in screen space (+Y down);
         * Mali's front_ccw bit matches screen-space CCW, so pass dr->front_ccw directly. */
        const bool early_zs = prog->fs_can_early_z && !prog->fs_writes_depth && !prog->fs_writes_stencil;
        const uint32_t pkill = early_zs ? MALI_PIXEL_KILL_FORCE_EARLY : MALI_PIXEL_KILL_FORCE_LATE;
        const uint32_t zsu = early_zs ? MALI_PIXEL_KILL_FORCE_EARLY : MALI_PIXEL_KILL_FORCE_LATE;
        const bool allow_fpk = prog->fs_can_fpk && !any_blend_reads_dst && early_zs;
        const bool cull_front = dr->discard || (dr->cull_mode == MF_CULL_FRONT);
        const bool cull_back = dr->discard || (dr->cull_mode == MF_CULL_BACK);
        const uint32_t dcd0 = mali_pack_dcd0(pkill, zsu, allow_fpk, dr->front_ccw, cull_front, cull_back);
        const uint32_t dcd1 = mali_pack_dcd1(0xFFFFu, rt_write_mask);
        const uint32_t dcd2 = mali_pack_dcd2(0u, 0u);
        const uint32_t tflags = mali_pack_primitive_flags_ex(
            dr->prim_mode, dr->indexed ? dr->index_type : MALI_INDEX_NONE, prog->vs_has_secondary, !dr->depth_clamp,
            dr->indexed && dr->primitive_restart,
            (dr->prim_mode == MALI_DRAW_POINTS) && prog->vs_writes_point_size, prog->vs_needs_extended_fifo);

        const uint64_t vs_fau_ptr = vs_fau_va | (static_cast<uint64_t>(prog->vs_fau_slots) << 56);
        const uint64_t fs_fau_ptr = fs_fau_va | (static_cast<uint64_t>(prog->fs_fau_slots) << 56);
        const uint32_t inst_cnt = dr->instance_count ? dr->instance_count : 1u;
        const uint32_t vtx_off = dr->indexed ? static_cast<uint32_t>(dr->base_vertex) : dr->first_vertex;
        const uint32_t idx_off = dr->indexed ? dr->first_vertex : 0u;
        const float psize = (dr->point_size > 0.0f) ? dr->point_size : 1.0f;

        uint32_t &n = batch.req.cmd_count;
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_FAU_0, static_cast<uint32_t>(vs_fau_ptr));
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_FAU_0 + 1u, static_cast<uint32_t>(vs_fau_ptr >> 32));
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_FAU_2, static_cast<uint32_t>(fs_fau_ptr));
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_FAU_2 + 1u, static_cast<uint32_t>(fs_fau_ptr >> 32));
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_SPD_0, spd_pos_va);
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_SPD_1, spd_var_va);
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_SPD_2, spd_fs_va);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_GLOBAL_ATTR_OFF, 0u);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_INDEX_COUNT, dr->vertex_count);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_INSTANCE_COUNT, inst_cnt);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_INDEX_OFFSET, idx_off);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_VERTEX_OFFSET, vtx_off);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_INSTANCE_OFFSET, 0u);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_DCD2, dcd2);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_INDEX_BUFFER_SIZE, dr->indexed ? dr->index_size : 0u);
        const uint64_t sc_box = mali_pack_scissor(static_cast<uint16_t>(sx0), static_cast<uint16_t>(sy0),
                                                  static_cast<uint16_t>(sx1 - 1u), static_cast<uint16_t>(sy1 - 1u));
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_SCISSOR_BOX, static_cast<uint32_t>(sc_box));
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_SCISSOR_BOX + 1u, static_cast<uint32_t>(sc_box >> 32));
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_LOW_DEPTH_CLAMP, mali_f32_bits(zmin < zmax ? zmin : zmax));
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_HIGH_DEPTH_CLAMP, mali_f32_bits(zmin < zmax ? zmax : zmin));
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_VARY_SIZE, prog->vary_size);
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_BLEND_DESC, blend_va | static_cast<uint64_t>(rt_count));
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_ZSD, zsd_va);
        batch.req.cmds[n++] = mali_cs_move48(MALI_IDVS_SR_INDEX_BUFFER, dr->indexed ? dr->index_va : 0ULL);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_TILER_FLAGS, tflags);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_DCD0, dcd0);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_DCD1, dcd1);
        batch.req.cmds[n++] = mali_cs_move32(MALI_IDVS_SR_PRIMITIVE_SIZE, mali_f32_bits(psize));
        batch.req.cmds[n++] = mali_cs_run_idvs(0u, true, true);
        ++emitted_draws;
    }

    /* 5. Finalize tiling (if any draws ran) + execute fragment pass (post-invalidating stored RTs/ZS). */
    if (ok) {
        if (emitted_draws == 0u) {
            /* Clear-only pass (or all draws scissor-culled): clear FBD.tiler and skip FINISH_TILING. */
            fbd_w[14] = 0u;
            fbd_w[15] = 0u;
        }
        if (batch.req.cmd_count > 0u &&
            (batch.req.cmd_count + 16u > MALUM_MALI_MAX_SUBMIT_CMDS || !batch_can_fit_bos(&batch, rt_count + 2u))) {
            batch.req.cmds[batch.req.cmd_count++] = mali_cs_wait(1u << 0);
            ok = batch_flush(conn, &batch, &pass_elapsed_us);
        }
        if (ok && start_batch_preamble()) {
            for (uint32_t i = 0; i < rec->nrt; ++i) {
                const struct mf_rt_target *rt = &rec->rts[i];
                if (rt->surf.bo) batch_add_bo(&batch, rt->surf.bo->handle, rt->store, rt->load != MF_LOAD_LOAD);
            }
            if (rec->has_zs) {
                for (uint32_t i = 0; i < 2u; ++i) {
                    if (rec->zs[i].surf.bo)
                        batch_add_bo(&batch, rec->zs[i].surf.bo->handle, rec->zs[i].store, !rec->zs[i].load);
                }
            }
            uint32_t &n = batch.req.cmd_count;
            if (emitted_draws > 0u) {
                batch.req.cmds[n++] = mali_cs_finish_tiling();
                batch.req.cmds[n++] = mali_cs_wait(1u << 0);
            }
            batch.req.cmds[n++] = mali_cs_set_sb_entry(1u, 0u);
            batch.req.cmds[n++] = mali_cs_move48(MALI_FRAG_SR_FBD_POINTER,
                                                 mali_make_fbd_pointer(fbd_va, rt_count, has_zs_ext));
            batch.req.cmds[n++] = mali_cs_move32(MALI_FRAG_SR_BBOX_MIN, 0u);
            batch.req.cmds[n++] =
                mali_cs_move32(MALI_FRAG_SR_BBOX_MAX, ((rec->width - 1u) & 0xFFFFu) | ((rec->height - 1u) << 16));
            batch.req.cmds[n++] = mali_cs_move48(MALI_FRAG_SR_TEM_POINTER, 0ULL);
            batch.req.cmds[n++] = mali_cs_move32(MALI_FRAG_SR_TEM_ROW_STRIDE, 0u);
            batch.req.cmds[n++] = mali_cs_run_fragment(false, MALI_TILE_ORDER_Z);
            batch.req.cmds[n++] = mali_cs_wait(1u << 1);
            ok = batch_flush(conn, &batch, &pass_elapsed_us);
        } else {
            ok = false;
        }
    }

    if (ok) {
        g_rp.consecutive_fails = 0u;
        g_rp.last_job_us = pass_elapsed_us;
        ++g_rp.total_passes;
        g_rp.total_draws += rec->ndraws;
        if (g_rp.total_passes <= 16ULL || (g_rp.total_passes % 64ULL) == 0ULL) {
            mfws_log("[mfrp-mali] pass #%llu OK (%ux%u rts=%u draws=%u pre=%u %llu us)",
                     (unsigned long long)g_rp.total_passes, rec->width, rec->height, rec->nrt, rec->ndraws,
                     npreloads, (unsigned long long)pass_elapsed_us);
        }
    } else {
        ++g_rp.consecutive_fails;
        mfws_log("[mfrp-mali] pass FAILED (%ux%u rts=%u draws=%u tls=%u rt0=0x%llx fails=%u)", rec->width, rec->height,
                 rec->nrt, rec->ndraws, max_tls,
                 (unsigned long long)((rec->nrt && rec->rts[0].surf.bo)
                                          ? (static_cast<uint64_t>(rec->rts[0].surf.bo->offset) + rec->rts[0].surf.offset)
                                          : 0ULL),
                 g_rp.consecutive_fails);
        if (g_rp.consecutive_fails >= 3u) {
            mfws_log("[mfrp-mali] disabling Mali 3D render after consecutive CSF faults");
            g_rp.disabled = true;
        }
    }

    pthread_mutex_unlock(&g_rp.lock);
    rec->submitted_ok = ok;
    return ok;
}

} // namespace

extern "C" {

bool mf_mali_job_begin_targets_layers(struct mf_device *dev, struct mf_job *job, struct mf_job_pool *pool,
                                      const struct mf_rt_target *rts, uint32_t nrt, uint32_t width, uint32_t height,
                                      uint32_t samples, uint32_t layers) {
    (void)pool;
    memset(job, 0, sizeof(*job));
    job->dev = dev;
    job->width = width;
    job->height = height;
    job->general = true;
    job->nrt = (nrt <= MF_MAX_RTS) ? nrt : MF_MAX_RTS;
    job->msaa = (samples == 4u);
    job->layers = layers;
    if (samples > 1u || layers > 1u || !width || !height || width > 16384u || height > 16384u) {
        job->failed = true;
        return false;
    }
    for (uint32_t i = 0; i < job->nrt; ++i) {
        job->rt[i] = rts[i];
        if (rts[i].surf.bo && !mali_3d_rt_fmt_info(rts[i].surf.format).supported) {
            job->failed = true;
            return false;
        }
    }
    if (job->nrt > 0u && job->rt[0].surf.bo) {
        job->has_color = true;
        job->color = job->rt[0].surf;
    }

    auto *rec = static_cast<MaliJobRec *>(calloc(1, sizeof(MaliJobRec)));
    if (!rec) {
        job->failed = true;
        return false;
    }
    rec->owner = job;
    rec->width = width;
    rec->height = height;
    rec->nrt = job->nrt;
    for (uint32_t i = 0; i < job->nrt; ++i) rec->rts[i] = job->rt[i];
    /* Store MaliJobRec* in job->bcl.base (unused by Mali; freed in mf_mali_job_destroy). */
    job->bcl.base = reinterpret_cast<uint8_t *>(rec);
    return true;
}

void mf_mali_job_set_zs_targets(struct mf_job *job, const struct mf_zs_target targets[2],
                                enum mf_format depth_format, float clear_depth, uint8_t clear_stencil) {
    if (!job) return;
    job->has_zs = true;
    job->zs_format = depth_format;
    job->clear_depth = clear_depth;
    job->clear_stencil = clear_stencil;
    job->zs[0] = targets[0];
    job->zs[1] = targets[1];
    auto *rec = reinterpret_cast<MaliJobRec *>(job->bcl.base);
    if (!rec) return;
    rec->has_zs = true;
    rec->zs_fmt = depth_format;
    rec->clear_depth = clear_depth;
    rec->clear_stencil = clear_stencil;
    rec->zs[0] = targets[0];
    rec->zs[1] = targets[1];
}

bool mf_mali_job_draw(struct mf_job *job, const struct mf_draw *draw) {
    if (!job || !draw || !draw->pipeline || !draw->pipeline->fs.prog_data) return false;
    auto *rec = reinterpret_cast<MaliJobRec *>(job->bcl.base);
    if (!rec) return false;
    const auto *prog = reinterpret_cast<const Mali3dProg *>(draw->pipeline->fs.prog_data);

    const uint32_t prim_mode = mali_3d_v3d_prim(draw->prim_type);
    if (prim_mode == MALI_DRAW_NONE) return false;
    if (rec->ndraws == rec->cap_draws) {
        const uint32_t ncap = rec->cap_draws ? (rec->cap_draws * 2u) : 16u;
        auto *nptr = static_cast<MaliRecordedDraw *>(realloc(rec->draws, ncap * sizeof(MaliRecordedDraw)));
        if (!nptr) return false;
        rec->draws = nptr;
        rec->cap_draws = ncap;
    }

    MaliRecordedDraw &d = rec->draws[rec->ndraws];
    memset(&d, 0, sizeof(d));
    d.prog = prog;
    d.prim_mode = prim_mode;
    d.vertex_count = draw->vertex_count;
    d.first_vertex = draw->first_vertex;
    d.base_vertex = draw->base_vertex;
    d.instance_count = draw->instance_count ? draw->instance_count : 1u;
    d.first_instance = draw->first_instance;
    if (draw->index_bo) {
        d.indexed = true;
        d.index_type = (draw->index_type == MF_INDEX_U32) ? MALI_INDEX_UINT32
                       : (draw->index_type == MF_INDEX_U8) ? MALI_INDEX_UINT8 : MALI_INDEX_UINT16;
        d.index_va = static_cast<uint64_t>(draw->index_bo->offset) + draw->index_offset;
        d.index_size = draw->index_buffer_size
                           ? draw->index_buffer_size
                           : ((draw->index_offset < draw->index_bo->size) ? (draw->index_bo->size - draw->index_offset) : 0u);
        d.index_handle = draw->index_bo->handle;
        d.primitive_restart = draw->primitive_restart;
    }
    d.vp_x = draw->vp_x; d.vp_y = draw->vp_y; d.vp_w = draw->vp_w; d.vp_h = draw->vp_h;
    d.vp_zmin = draw->vp_zmin; d.vp_zmax = draw->vp_zmax;
    d.has_scissor = draw->has_scissor;
    d.sc_x0 = draw->sc_x0; d.sc_y0 = draw->sc_y0; d.sc_x1 = draw->sc_x1; d.sc_y1 = draw->sc_y1;
    d.cull_mode = draw->cull_mode; d.front_ccw = draw->front_ccw; d.discard = draw->discard;
    d.point_size = draw->point_size;
    d.depth_enable = draw->depth_enable; d.depth_write = draw->depth_write; d.depth_func = draw->depth_func;
    d.depth_clamp = draw->depth_clamp; d.depth_bias_enable = draw->depth_bias_enable;
    d.depth_bias_factor = draw->depth_bias_factor; d.depth_bias_units = draw->depth_bias_units;
    d.depth_bias_limit = draw->depth_bias_limit;
    d.stencil_enable = draw->stencil_enable;
    d.stencil_front = draw->stencil_front;
    d.stencil_back = draw->stencil_two_sided ? draw->stencil_back : draw->stencil_front;

    d.nrt = job->nrt ? job->nrt : 1u;
    if (draw->rt) {
        for (uint32_t i = 0; i < d.nrt && i < MF_MAX_RTS; ++i) d.rt[i] = draw->rt[i];
    } else {
        d.rt[0].write_mask = static_cast<uint8_t>((~draw->write_disable) & 0xFu);
    }
    d.has_blend_color = draw->has_blend_color;
    memcpy(d.blend_color, draw->blend_color, sizeof(d.blend_color));

    /* Copy 96-slot UBO/SSBO/texture binding table. */
    const uint32_t ucnt = (draw->ubo_count <= MALI_3D_MAX_UBOS) ? draw->ubo_count : MALI_3D_MAX_UBOS;
    for (uint32_t i = 0; i < ucnt; ++i) {
        const struct mf_bo *b = draw->ubos ? draw->ubos[i] : nullptr;
        if (!b || !b->offset) continue;
        const uint32_t off = draw->ubo_offsets ? draw->ubo_offsets[i] : 0u;
        const uint32_t sz = (off < b->size) ? (b->size - off) : 0u;
        d.bindings[i] = {static_cast<uint64_t>(b->offset) + off, sz, 0u};
        d.binding_handles[d.binding_count] = b->handle;
        d.binding_write[d.binding_count] = !b->shared_read;
        ++d.binding_count;
    }

    /* Copy vertex attributes (mapping attr_vb[i] -> draw->vb / extra_vbs[0..3]). */
    d.nattrs = (prog->nattrs <= MALI_3D_MAX_ATTRS) ? prog->nattrs : MALI_3D_MAX_ATTRS;
    for (uint32_t i = 0; i < d.nattrs; ++i) {
        const uint8_t vbslot = draw->attr_vb[i];
        if (vbslot > 4u) continue;
        const struct mf_vertex_buffer *vb = (vbslot == 0u) ? &draw->vb : &draw->extra_vbs[vbslot - 1u];
        if (!vb->bo || !vb->bo->offset) continue;
        const uint64_t base_off = static_cast<uint64_t>(vb->offset) + draw->attr_offsets[i];
        const uint32_t limit = (base_off < vb->bo->size) ? static_cast<uint32_t>(vb->bo->size - base_off) : 0u;
        d.vattrs[i] = {static_cast<uint64_t>(vb->bo->offset) + base_off, vb->stride, draw->attr_divisor[i], limit};
        d.vattr_handles[i] = vb->bo->handle;
    }

    ++rec->ndraws;
    ++job->draw_count;
    job->last_clip = {static_cast<int>(d.has_scissor ? d.sc_x0 : 0u), static_cast<int>(d.has_scissor ? d.sc_y0 : 0u),
                      static_cast<int>(d.has_scissor ? d.sc_x1 : rec->width),
                      static_cast<int>(d.has_scissor ? d.sc_y1 : rec->height)};
    return true;
}

uint32_t mf_mali_job_draw_new_bos(const struct mf_job *job, const struct mf_draw *draw) {
    (void)job;
    (void)draw;
    return 0u; /* Multi-batch CSF submission handles arbitrary BO counts across draws. */
}

bool mf_mali_job_has_room(const struct mf_job *job, uint32_t bcl_bytes, uint32_t indirect_bytes) {
    (void)bcl_bytes;
    (void)indirect_bytes;
    if (!job || !job->bcl.base) return false;
    const auto *rec = reinterpret_cast<const MaliJobRec *>(job->bcl.base);
    return rec->ndraws < 2048u;
}

bool mf_mali_job_end(struct mf_job *job, struct mf_submit_cl *submit) {
    if (!job || !submit) return false;
    memset(submit, 0, sizeof(*submit));
    auto *rec = reinterpret_cast<MaliJobRec *>(job->bcl.base);
    if (!rec) return false;
    /* Pass MaliJobRec* into submit->bcl_start/end (64-bit pointer) for mf_mali_submit_cl. */
    const uintptr_t ptr = reinterpret_cast<uintptr_t>(rec);
    submit->bcl_start = static_cast<uint32_t>(ptr & 0xFFFFFFFFULL);
    submit->bcl_end = static_cast<uint32_t>(ptr >> 32);
    return true;
}

bool mf_mali_submit_cl(void *ctx, const struct mf_submit_cl *submit) {
    (void)ctx;
    if (!submit) return false;
    const uintptr_t ptr = static_cast<uintptr_t>(submit->bcl_start) |
                          (static_cast<uintptr_t>(submit->bcl_end) << 32);
    auto *rec = reinterpret_cast<MaliJobRec *>(ptr);
    if (!rec) return false;
    return execute_mali_job(rec);
}

void mf_mali_job_destroy(struct mf_job *job) {
    if (!job) return;
    auto *rec = reinterpret_cast<MaliJobRec *>(job->bcl.base);
    if (rec) {
        free(rec->draws);
        free(rec);
        job->bcl.base = nullptr;
    }
}

void mf_mali_job_pool_finish(struct mf_device *dev, struct mf_job_pool *pool) {
    (void)dev;
    (void)pool;
}

uint64_t mf_mali_last_render_us(void) { return g_rp.last_job_us; }

} // extern "C"
