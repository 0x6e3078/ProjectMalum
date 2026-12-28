/* Radxa ROCK 5B (RK3588) ARM Mali-G610 MP4 (Valhall Gen 10 / CSF) Runtime Compute Backend (B4c).
 *
 * Compiles lowered Metal AIR compute NIR shaders (from air2nir.c + mfcs.c) via Mesa 26.3.2
 * libpanfrost_compiler directly to Valhall Gen 10 binaries and executes them on Mali-G610 via
 * MALUM_MALI_SUBMIT_CSF. Supports UBOs (0..31), SSBOs (0..63, incl. linear textures), atomics,
 * workgroup shared memory (WLS), thread-local spills (TLS), and sliced workgroup dispatch.
 */

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../malum-kext/rk3588_mali_uapi.h"
#include "mfcs.h"
#include "mfcs_mali_hooks.h"
#include "mfrp_mali_internal.h"
#include "mfv3d.h"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"
extern "C" {
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/model/pan_model.h"
}

extern "C" void mfws_log(const char *fmt, ...);
extern "C" void mfws_flush(void);

namespace {

constexpr uint64_t kMaliG610GpuId = 0xA8670005ULL;
constexpr unsigned kMaliG610Arch = 10u;
constexpr uint32_t kMaliSubgroupSize = 16u;
constexpr uint32_t kMaliThreadsPerCore = 2048u;
constexpr uint32_t kMaliWlsMaxInstances = 4u; /* power-of-two; HW holds extra WGs safely */
constexpr uint32_t kMaliTableSlots = MF_CS_MAX_UBOS + MF_CS_MAX_SSBOS; /* 96 slots */

struct alignas(8) MaliCsBinding {
    uint64_t va;
    uint32_t size;
    uint32_t pad;
};
static_assert(sizeof(MaliCsBinding) == 16u);

struct alignas(8) MaliCsPush {
    uint64_t table_va;
    uint32_t base_x;
    uint32_t base_y;
    uint32_t base_z;
    uint32_t all_x;
    uint32_t all_y;
    uint32_t all_z;
};
static_assert(sizeof(MaliCsPush) == 32u);

struct MaliCsBo {
    uint32_t handle;
    uint64_t gpu_va;
    uint8_t *cpu;
    uint64_t size;
};

struct MaliComputeProg {
    MaliCsBo shader_bo;
    uint32_t qwords;
    uint16_t preload;
    uint16_t work_regs;
    uint32_t tls_size;
    uint32_t wls_size;
    uint32_t fau_slots;
    uint8_t reg_alloc;
    uint32_t local_size[3];
    uint32_t fau_words;
    uint32_t fau_consts[PAN_MAX_PUSH];
    uint8_t fau_const_mask[(PAN_MAX_PUSH + 7u) / 8u];
};

struct MaliCsState {
    pthread_mutex_t lock;
    bool initialized;
    bool ready;
    io_connect_t conn;
    uint32_t core_id_range;
    const struct pan_model *model;
    MaliCsBo desc_bo; /* [0x000: SPD, 0x100: TSD, 0x200: FAU, 0x400: 96x16B binding table] */
    MaliCsBo wls_bo;
    MaliCsBo tls_bo;
    uint64_t last_job_us;
    uint64_t total_compiles;
    uint64_t total_dispatches;
    uint32_t consecutive_fails;
};

MaliCsState g_cs = {PTHREAD_MUTEX_INITIALIZER, false, false, 0, 19u, nullptr, {}, {}, {}, 0, 0, 0, 0};

inline uint64_t cs_move48(uint8_t dst, uint64_t imm) {
    return (1ULL << 56) | ((uint64_t)dst << 48) | (imm & 0x0000FFFFFFFFFFFFULL);
}
inline uint64_t cs_move32(uint8_t dst, uint32_t imm) {
    return (2ULL << 56) | ((uint64_t)dst << 48) | (uint64_t)imm;
}
inline uint64_t cs_req_resource(uint32_t bits) { return (34ULL << 56) | (uint64_t)bits; }
inline uint64_t cs_set_sb_entry(uint8_t ep, uint8_t other) {
    return (23ULL << 56) | (uint64_t)(ep & 7u) | ((uint64_t)(other & 7u) << 4);
}
inline uint64_t cs_run_compute(uint16_t task_inc, uint8_t axis) {
    return (4ULL << 56) | ((uint64_t)(axis & 3u) << 14) | (uint64_t)(task_inc & 0x3FFFu);
}
inline uint32_t pack_wg(uint32_t x, uint32_t y, uint32_t z) {
    return (((x - 1u) & 0x3FFu) << 0) | (((y - 1u) & 0x3FFu) << 10) | (((z - 1u) & 0x3FFu) << 20);
}

inline uint32_t next_pow2(uint32_t v) {
    if (v <= 1u) return 1u;
    return 1u << (32u - (uint32_t)__builtin_clz(v - 1u));
}

inline uint32_t log2_u32(uint32_t v) { return v ? (31u - (uint32_t)__builtin_clz(v)) : 0u; }

inline uint32_t fls64(uint64_t v) { return v ? (64u - (uint32_t)__builtin_clzll(v)) : 1u; }

bool mali_bo_alloc(io_connect_t conn, uint64_t bytes, uint32_t flags, bool need_map, MaliCsBo *out) {
    memset(out, 0, sizeof(*out));
    const uint64_t in[2] = {bytes, flags};
    uint64_t res[3] = {0, 0, 0};
    uint32_t cnt = 3;
    if (IOConnectCallScalarMethod(conn, MALUM_MALI_BO_ALLOC, in, 2, res, &cnt) != KERN_SUCCESS || cnt != 3) {
        return false;
    }
    if (need_map) {
        mach_vm_address_t addr = 0;
        mach_vm_size_t msz = 0;
        const IOOptionBits opts =
            kIOMapAnywhere | ((flags & MALUM_MALI_BO_UNCACHED) ? kIOMapWriteThruCache : kIOMapCopybackCache);
        if (IOConnectMapMemory64(conn, (uint32_t)res[0], mach_task_self(), &addr, &msz, opts) != KERN_SUCCESS ||
            !addr || msz < res[2]) {
            const uint64_t h = res[0];
            IOConnectCallScalarMethod(conn, MALUM_MALI_BO_FREE, &h, 1, nullptr, nullptr);
            return false;
        }
        out->cpu = (uint8_t *)(uintptr_t)addr;
    }
    out->handle = (uint32_t)res[0];
    out->gpu_va = res[1];
    out->size = res[2];
    return true;
}

void mali_bo_free(io_connect_t conn, MaliCsBo *bo) {
    if (!bo || !bo->handle) return;
    if (bo->cpu) {
        IOConnectUnmapMemory64(conn, bo->handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)bo->cpu);
    }
    const uint64_t h = bo->handle;
    IOConnectCallScalarMethod(conn, MALUM_MALI_BO_FREE, &h, 1, nullptr, nullptr);
    memset(bo, 0, sizeof(*bo));
}

bool ensure_grow_bo(io_connect_t conn, MaliCsBo *bo, uint64_t needed) {
    if (needed == 0ULL) return true;
    if (bo->handle && bo->size >= needed) return true;
    if (needed > MALUM_MALI_MAX_BO_BYTES) return false;
    MaliCsBo next{};
    if (!mali_bo_alloc(conn, needed, 0u, false, &next)) return false;
    mali_bo_free(conn, bo);
    *bo = next;
    return true;
}

/* ---- mf_backend_ops implementation for mfcs.c scratch / buffer management ---- */

bool mali_ops_bo_alloc_ex(void *ctx, uint32_t size, const char *name, bool need_map, struct mf_bo *out) {
    (void)name;
    auto *st = static_cast<MaliCsState *>(ctx);
    MaliCsBo bo{};
    if (!st || !st->conn || !mali_bo_alloc(st->conn, size, 0u, need_map, &bo)) return false;
    memset(out, 0, sizeof(*out));
    out->handle = bo.handle;
    out->offset = (uint32_t)bo.gpu_va;
    out->size = (uint32_t)bo.size;
    out->map = bo.cpu;
    return true;
}

bool mali_ops_bo_alloc(void *ctx, uint32_t size, const char *name, struct mf_bo *out) {
    return mali_ops_bo_alloc_ex(ctx, size, name, true, out);
}

void mali_ops_bo_free(void *ctx, struct mf_bo *bo) {
    auto *st = static_cast<MaliCsState *>(ctx);
    if (!st || !bo || !bo->handle) return;
    MaliCsBo tmp = {bo->handle, bo->offset, static_cast<uint8_t *>(bo->map), bo->size};
    mali_bo_free(st->conn, &tmp);
    bo->handle = 0;
    bo->offset = 0;
    bo->map = nullptr;
}

bool mali_ops_bo_sync(void *ctx, const struct mf_bo *bo) {
    auto *st = static_cast<MaliCsState *>(ctx);
    if (!st || !bo || !bo->handle) return true;
    const uint64_t in[4] = {bo->handle, 0ULL, 0ULL, MALUM_MALI_SYNC_CLEAN_INV};
    return IOConnectCallScalarMethod(st->conn, MALUM_MALI_BO_SYNC, in, 4, nullptr, nullptr) == KERN_SUCCESS;
}

bool mali_ops_wait_idle(void *ctx) {
    (void)ctx;
    return true; /* MALUM_MALI_SUBMIT_CSF is synchronous */
}

const struct mf_backend_ops k_mali_ops = {
    .bo_alloc = mali_ops_bo_alloc,
    .bo_alloc_ex = mali_ops_bo_alloc_ex,
    .bo_free = mali_ops_bo_free,
    .bo_sync = mali_ops_bo_sync,
    .submit_cl = mf_mali_submit_cl,
    .submit_tfu = nullptr,
    .submit_csd = nullptr,
    .wait_idle = mali_ops_wait_idle,
    .get_param = nullptr,
};

/* ---- NIR lowering pass: mfcs UBO/SSBO/workgroup intrinsics -> Valhall 64-bit global ---- */

nir_def *load_push_u32(nir_builder *b, uint32_t byte_off) {
    return nir_load_push_constant(b, 1, 32, nir_imm_int(b, static_cast<int>(byte_off)), .base = 0, .range = 0);
}

nir_def *load_push_u64(nir_builder *b, uint32_t byte_off) {
    nir_def *lo = load_push_u32(b, byte_off);
    nir_def *hi = load_push_u32(b, byte_off + 4u);
    return nir_pack_64_2x32_split(b, lo, hi);
}

void load_binding_entry(nir_builder *b, nir_def *slot_idx, uint32_t slot_base, nir_def **out_va, nir_def **out_sz) {
    nir_def *table_va = load_push_u64(b, offsetof(MaliCsPush, table_va));
    nir_def *idx = slot_base ? nir_iadd_imm(b, slot_idx, static_cast<int>(slot_base)) : slot_idx;
    nir_def *entry_va = nir_iadd(b, table_va, nir_ishl_imm(b, nir_u2u64(b, idx), 4));
    nir_def *va_words = nir_load_global(b, 2, 32, entry_va, .align_mul = 8);
    *out_va = nir_pack_64_2x32_split(b, nir_channel(b, va_words, 0), nir_channel(b, va_words, 1));
    *out_sz = nir_load_global(b, 1, 32, nir_iadd_imm(b, entry_va, 8), .align_mul = 4);
}

glsl_base_type uint_base_type(unsigned bits) {
    switch (bits) {
    case 8: return GLSL_TYPE_UINT8;
    case 16: return GLSL_TYPE_UINT16;
    case 64: return GLSL_TYPE_UINT64;
    default: return GLSL_TYPE_UINT;
    }
}

bool lower_mfcs_io_instr(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    (void)data;
    switch (in->intrinsic) {
    case nir_intrinsic_load_workgroup_id: {
        b->cursor = nir_after_instr(&in->instr);
        nir_def *base = nir_vec3(b, load_push_u32(b, offsetof(MaliCsPush, base_x)),
                                 load_push_u32(b, offsetof(MaliCsPush, base_y)),
                                 load_push_u32(b, offsetof(MaliCsPush, base_z)));
        if (in->def.bit_size == 64) base = nir_u2u64(b, base);
        nir_def *sum = nir_iadd(b, &in->def, base);
        nir_def_rewrite_uses_after(&in->def, sum);
        return true;
    }
    case nir_intrinsic_load_num_workgroups: {
        b->cursor = nir_before_instr(&in->instr);
        nir_def *all = nir_vec3(b, load_push_u32(b, offsetof(MaliCsPush, all_x)),
                                load_push_u32(b, offsetof(MaliCsPush, all_y)),
                                load_push_u32(b, offsetof(MaliCsPush, all_z)));
        if (in->def.bit_size == 64) all = nir_u2u64(b, all);
        nir_def_replace(&in->def, all);
        return true;
    }
    case nir_intrinsic_get_ssbo_size: {
        b->cursor = nir_before_instr(&in->instr);
        nir_def *va = nullptr, *sz = nullptr;
        load_binding_entry(b, in->src[0].ssa, MF_CS_MAX_UBOS, &va, &sz);
        nir_def_replace(&in->def, sz);
        return true;
    }
    case nir_intrinsic_load_ubo:
    case nir_intrinsic_load_ssbo: {
        const uint32_t base = (in->intrinsic == nir_intrinsic_load_ubo) ? 0u : MF_CS_MAX_UBOS;
        const unsigned ncomp = in->def.num_components;
        const unsigned bsz = in->def.bit_size;
        const unsigned align = nir_intrinsic_align_mul(in) ? nir_intrinsic_align_mul(in) : (bsz / 8u);
        b->cursor = nir_before_instr(&in->instr);
        nir_def *va = nullptr, *sz = nullptr;
        load_binding_entry(b, in->src[0].ssa, base, &va, &sz);
        nir_def *off32 = in->src[1].ssa;
        nir_def *ok = nir_iand(b, nir_ine_imm(b, va, 0), nir_ult(b, off32, sz));
        nir_def *addr = nir_iadd(b, va, nir_u2u64(b, off32));
        nir_variable *res =
            nir_local_variable_create(b->impl, glsl_vector_type(uint_base_type(bsz), ncomp), "mali_ld");
        nir_push_if(b, ok);
        {
            nir_def *val = nir_load_global(b, ncomp, bsz, addr, .align_mul = align);
            nir_store_var(b, res, val, (1u << ncomp) - 1u);
        }
        nir_push_else(b, nullptr);
        {
            nir_store_var(b, res, nir_imm_zero(b, ncomp, bsz), (1u << ncomp) - 1u);
        }
        nir_pop_if(b, nullptr);
        nir_def_replace(&in->def, nir_load_var(b, res));
        return true;
    }
    case nir_intrinsic_store_ssbo: {
        nir_def *val = in->src[0].ssa;
        const unsigned bsz = val->bit_size;
        const unsigned wmask = nir_intrinsic_write_mask(in);
        const unsigned align = nir_intrinsic_align_mul(in) ? nir_intrinsic_align_mul(in) : (bsz / 8u);
        b->cursor = nir_before_instr(&in->instr);
        nir_def *va = nullptr, *sz = nullptr;
        load_binding_entry(b, in->src[1].ssa, MF_CS_MAX_UBOS, &va, &sz);
        nir_def *off32 = in->src[2].ssa;
        nir_def *ok = nir_iand(b, nir_ine_imm(b, va, 0), nir_ult(b, off32, sz));
        nir_def *addr = nir_iadd(b, va, nir_u2u64(b, off32));
        nir_push_if(b, ok);
        {
            nir_store_global(b, val, addr, .write_mask = wmask, .align_mul = align);
        }
        nir_pop_if(b, nullptr);
        nir_instr_remove(&in->instr);
        return true;
    }
    case nir_intrinsic_ssbo_atomic:
    case nir_intrinsic_ssbo_atomic_swap: {
        const bool is_swap = (in->intrinsic == nir_intrinsic_ssbo_atomic_swap);
        const unsigned bsz = in->def.bit_size;
        const nir_atomic_op aop = nir_intrinsic_atomic_op(in);
        b->cursor = nir_before_instr(&in->instr);
        nir_def *va = nullptr, *sz = nullptr;
        load_binding_entry(b, in->src[0].ssa, MF_CS_MAX_UBOS, &va, &sz);
        nir_def *off32 = in->src[1].ssa;
        nir_def *ok = nir_iand(b, nir_ine_imm(b, va, 0), nir_ult(b, off32, sz));
        nir_def *addr = nir_iadd(b, va, nir_u2u64(b, off32));
        nir_variable *res =
            nir_local_variable_create(b->impl, glsl_scalar_type(uint_base_type(bsz)), "mali_atom");
        nir_push_if(b, ok);
        {
            nir_def *r = is_swap ? nir_global_atomic_swap(b, bsz, addr, in->src[2].ssa, in->src[3].ssa,
                                                          .atomic_op = aop)
                                 : nir_global_atomic(b, bsz, addr, in->src[2].ssa, .atomic_op = aop);
            nir_store_var(b, res, r, 1u);
        }
        nir_push_else(b, nullptr);
        {
            nir_store_var(b, res, nir_imm_zero(b, 1, bsz), 1u);
        }
        nir_pop_if(b, nullptr);
        nir_def_replace(&in->def, nir_load_var(b, res));
        return true;
    }
    default:
        return false;
    }
}

void emit_tsd_v10(uint32_t *tsd, uint32_t tls_size, uint64_t tls_ptr, uint32_t wls_size, uint32_t wls_instances,
                  uint64_t wls_ptr) {
    memset(tsd, 0, 32u);
    if (tls_size > 0u && tls_ptr != 0ULL) {
        const uint32_t units16 = (tls_size + 15u) / 16u;
        const uint32_t shift = log2_u32(next_pow2(units16));
        const uint64_t shifted_ptr = tls_ptr >> 8; /* v10.xml: packed TLS base pointer >> 8 */
        tsd[0] = shift & 0x1Fu;
        tsd[2] = (uint32_t)(shifted_ptr & 0xFFFFFFFFULL);
        tsd[3] = ((uint32_t)((shifted_ptr >> 32) & 0xFFFFULL)) | (1u << 28); /* MALI_ADDRESS_MODE_PACKED = 1 */
    }
    if (wls_size > 0u && wls_instances > 0u && wls_ptr != 0ULL) {
        const uint32_t adj = next_pow2(wls_size < 128u ? 128u : wls_size);
        const uint32_t scale = log2_u32(adj) + 1u;
        const uint32_t inst_log2 = log2_u32(next_pow2(wls_instances));
        tsd[1] = (inst_log2 & 0x1Fu) | ((scale & 0x1Fu) << 8);
        tsd[4] = (uint32_t)(wls_ptr & 0xFFFFFFFFULL);
        tsd[5] = (uint32_t)(wls_ptr >> 32);
    } else {
        tsd[1] = 31u; /* MALI_LOCAL_STORAGE_NO_WORKGROUP_MEM */
    }
}

bool add_submit_bo(MalumMaliCsfSubmit *req, uint32_t handle, bool is_write, bool skip_pre) {
    if (handle < MALUM_MALI_BO_HANDLE_BASE || handle >= 0xF000u) return true;
    for (uint32_t i = 0; i < req->bo_count; ++i) {
        if (req->bo_handles[i] == handle) {
            if (is_write) req->bo_write_mask |= (1u << i);
            if (!skip_pre) req->bo_skip_pre_mask &= ~(1u << i);
            return true;
        }
    }
    if (req->bo_count >= MALUM_MALI_MAX_SUBMIT_BOS) return false;
    const uint32_t idx = req->bo_count++;
    req->bo_handles[idx] = handle;
    if (is_write) req->bo_write_mask |= (1u << idx);
    if (skip_pre) req->bo_skip_pre_mask |= (1u << idx);
    return true;
}

bool compile_nir_internal(struct nir_shader *cs, uint32_t *out_code_qwords, uint16_t *out_preload,
                          uint16_t *out_work_regs, uint32_t *out_tls_size, uint32_t *out_wls_size,
                          uint32_t *out_fau_slots, uint8_t *out_reg_alloc, uint64_t **out_code,
                          uint32_t *out_fau_words, uint32_t *out_fau_consts, uint8_t *out_fau_mask, FILE *log) {
    if (!cs) return false;
    const struct pan_model *model = pan_get_model(kMaliG610GpuId, 0u, 4u, 0ULL);
    if (!model) return false;

    cs->options = pan_get_nir_shader_compiler_options(kMaliG610Arch, MESA_SHADER_COMPUTE, false);
    cs->info.separate_shader = true;

    if (!cs->info.shared_memory_explicit_layout) {
        NIR_PASS(_, cs, nir_lower_vars_to_explicit_types, nir_var_mem_shared, glsl_get_natural_size_align_bytes);
    }
    NIR_PASS(_, cs, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
    if (cs->info.shared_size > 0 && !cs->info.workgroup_size_variable &&
        cs->info.workgroup_size[0] * cs->info.workgroup_size[1] * cs->info.workgroup_size[2] > 0) {
        cs->info.shared_size = (cs->info.shared_size + 15u) & ~15u;
        NIR_PASS(_, cs, nir_zero_initialize_shared_memory, cs->info.shared_size, 16u);
    }

    const struct nir_lower_compute_system_values_options cs_opts = {
        .has_base_workgroup_id = false,
    };
    NIR_PASS(_, cs, nir_lower_compute_system_values, &cs_opts);

    const nir_lower_subgroups_options sg_opts = {
        .subgroup_size = kMaliSubgroupSize,
        .ballot_bit_size = 32,
        .ballot_components = 1,
        .lower_to_scalar = true,
        .lower_vote_trivial = false,
        .lower_subgroup_masks = true,
    };
    NIR_PASS(_, cs, nir_lower_subgroups, &sg_opts);

    /* Rewrite UBO/SSBO/workgroup intrinsics to Valhall 64-bit global + FAU push constants. */
    NIR_PASS(_, cs, nir_shader_intrinsics_pass, lower_mfcs_io_instr, nir_metadata_none, nullptr);
    NIR_PASS(_, cs, nir_lower_vars_to_ssa);
    NIR_PASS(_, cs, nir_lower_system_values);

    struct pan_compile_inputs inputs{};
    inputs.arch = kMaliG610Arch;
    inputs.model = model;
    inputs.fau.reserved = sizeof(MaliCsPush) / 4u;
    inputs.fau.pushable_ubos = 0u;
    inputs.fau.promote_immediates = false;

    struct pan_shader_info info{};
    struct util_dynarray binary = UTIL_DYNARRAY_INIT;

    pan_preprocess_nir(cs, kMaliG610Arch);
    pan_postprocess_nir(cs, &inputs, &info);
    pan_shader_compile(cs, &inputs, &binary, &info);

    if (binary.size == 0 || (binary.size % 8u) != 0u) {
        if (log) fprintf(log, "[mfcs-mali] pan_shader_compile produced empty/unaligned binary (%u B)\n", binary.size);
        util_dynarray_fini(&binary);
        return false;
    }

    uint64_t *code_copy = static_cast<uint64_t *>(malloc(binary.size));
    if (!code_copy) {
        util_dynarray_fini(&binary);
        return false;
    }
    memcpy(code_copy, binary.data, binary.size);

    const uint32_t total_words = (info.fau.count > inputs.fau.reserved) ? info.fau.count : inputs.fau.reserved;
    if (out_fau_words && out_fau_consts && out_fau_mask) {
        const uint32_t n = total_words < PAN_MAX_PUSH ? total_words : PAN_MAX_PUSH;
        *out_fau_words = n;
        memset(out_fau_consts, 0, sizeof(uint32_t) * PAN_MAX_PUSH);
        memset(out_fau_mask, 0, (PAN_MAX_PUSH + 7u) / 8u);
        for (uint32_t w = inputs.fau.reserved; w < n; ++w) {
            if (BITSET_TEST(info.fau.is_const, w)) {
                out_fau_consts[w] = info.fau.words[w].constant;
                out_fau_mask[w >> 3] |= static_cast<uint8_t>(1u << (w & 7u));
            }
        }
    }
    *out_code = code_copy;
    *out_code_qwords = binary.size / 8u;
    *out_preload = static_cast<uint16_t>((info.preload >> 48) & 0xFFFFULL);
    *out_work_regs = static_cast<uint16_t>(info.work_reg_count);
    *out_tls_size = info.tls_size;
    *out_wls_size = info.wls_size ? info.wls_size : cs->info.shared_size;
    *out_fau_slots = (total_words + 1u) / 2u;
    *out_reg_alloc = (info.work_reg_count <= 32u) ? 2u : 0u;

    util_dynarray_fini(&binary);
    return true;
}

} // namespace

extern "C" {

bool mf_mali_lower_and_compile_nir(struct nir_shader *cs, uint32_t *out_code_qwords, uint16_t *out_preload,
                                   uint16_t *out_work_regs, uint32_t *out_tls_size, uint32_t *out_wls_size,
                                   uint32_t *out_fau_slots, uint8_t *out_reg_alloc, uint64_t **out_code,
                                   FILE *log) {
    return compile_nir_internal(cs, out_code_qwords, out_preload, out_work_regs, out_tls_size, out_wls_size,
                                out_fau_slots, out_reg_alloc, out_code, nullptr, nullptr, nullptr, log);
}

bool mf_mali_device_init(struct mf_device *dev, const struct mf_backend_ops *ops, void *backend) {
    memset(dev, 0, sizeof(*dev));
    dev->ops = ops;
    dev->backend = backend;
    glsl_type_singleton_init_or_ref();
    return true;
}

int mfcs_mali_init(uint32_t conn) {
    pthread_mutex_lock(&g_cs.lock);
    if (g_cs.initialized) {
        const int ok = g_cs.ready ? 1 : 0;
        pthread_mutex_unlock(&g_cs.lock);
        return ok;
    }
    g_cs.initialized = true;
    g_cs.ready = false;
    if (!conn) {
        pthread_mutex_unlock(&g_cs.lock);
        return 0;
    }

    MalumMaliInfo info{};
    size_t isz = sizeof(info);
    if (IOConnectCallStructMethod(conn, MALUM_MALI_GET_INFO, nullptr, 0, &info, &isz) != KERN_SUCCESS ||
        isz != sizeof(info) || (info.flags & MALUM_MALI_FLAG_COMPUTE_VERIFIED) == 0u) {
        pthread_mutex_unlock(&g_cs.lock);
        return 0;
    }

    g_cs.model = pan_get_model(kMaliG610GpuId, 0u, 4u, 0ULL);
    if (!g_cs.model || !mali_bo_alloc(conn, 16384u, 0u, true, &g_cs.desc_bo)) {
        pthread_mutex_unlock(&g_cs.lock);
        return 0;
    }
    g_cs.conn = conn;
    g_cs.core_id_range = fls64(info.shader_present);
    if (g_cs.core_id_range < 1u) g_cs.core_id_range = 19u;
    g_cs.ready = true;
    pthread_mutex_unlock(&g_cs.lock);

    if (!mfcs_init_backend(&k_mali_ops, &g_cs)) {
        pthread_mutex_lock(&g_cs.lock);
        mali_bo_free(conn, &g_cs.desc_bo);
        g_cs.ready = false;
        pthread_mutex_unlock(&g_cs.lock);
        return 0;
    }
    mfws_log("[mfcs-mali] ONLINE! AIR->NIR->Valhall v10 compute ready (core_id_range=%u)", g_cs.core_id_range);
    return 1;
}

bool mf_mali_compute_compile(struct mf_device *dev, struct nir_shader *cs, uint32_t tex_32bit_mask,
                             struct mf_compute_pipeline *out, FILE *log) {
    (void)tex_32bit_mask;
    memset(out, 0, sizeof(*out));
    auto *st = dev ? static_cast<MaliCsState *>(dev->backend) : nullptr;
    if (!st || !st->ready || !cs) {
        if (cs) ralloc_free(cs);
        return false;
    }

    const uint32_t lx = cs->info.workgroup_size[0] ? cs->info.workgroup_size[0] : 1u;
    const uint32_t ly = cs->info.workgroup_size[1] ? cs->info.workgroup_size[1] : 1u;
    const uint32_t lz = cs->info.workgroup_size[2] ? cs->info.workgroup_size[2] : 1u;

    auto *prog = static_cast<MaliComputeProg *>(calloc(1, sizeof(MaliComputeProg)));
    if (!prog) {
        ralloc_free(cs);
        return false;
    }
    uint32_t qwords = 0, tls_size = 0, wls_size = 0, fau_slots = 0;
    uint16_t preload = 0, work_regs = 0;
    uint8_t reg_alloc = 0;
    uint64_t *code = nullptr;
    const bool ok = compile_nir_internal(cs, &qwords, &preload, &work_regs, &tls_size, &wls_size, &fau_slots,
                                         &reg_alloc, &code, &prog->fau_words, prog->fau_consts,
                                         prog->fau_const_mask, log);
    ralloc_free(cs);
    if (!ok || !code) {
        free(prog);
        return false;
    }
    const uint64_t code_bytes = (uint64_t)qwords * 8ULL;
    const uint64_t alloc_bytes = (code_bytes + 4095ULL) & ~4095ULL;
    if (!mali_bo_alloc(st->conn, alloc_bytes ? alloc_bytes : 4096ULL, MALUM_MALI_BO_EXEC, true, &prog->shader_bo)) {
        free(code);
        free(prog);
        return false;
    }
    memcpy(prog->shader_bo.cpu, code, code_bytes);
    free(code);

    prog->qwords = qwords;
    prog->preload = preload;
    prog->work_regs = work_regs;
    prog->tls_size = tls_size;
    prog->wls_size = wls_size;
    prog->fau_slots = fau_slots;
    prog->reg_alloc = reg_alloc;
    prog->local_size[0] = lx;
    prog->local_size[1] = ly;
    prog->local_size[2] = lz;

    out->local_size[0] = lx;
    out->local_size[1] = ly;
    out->local_size[2] = lz;
    out->shared_size = wls_size;
    out->cs.qpu_count = qwords;
    out->cs.prog_data = reinterpret_cast<struct v3d_prog_data *>(prog);

    const uint64_t n = __atomic_add_fetch(&st->total_compiles, 1ULL, __ATOMIC_RELAXED);
    if (n <= 16ULL || (n % 32ULL) == 0ULL) {
        mfws_log("[mfcs-mali] compiled #%llu: %u Valhall insns (%u regs, tls=%u B, wls=%u B, wg=%ux%ux%u)",
                 (unsigned long long)n, qwords, work_regs, tls_size, wls_size, lx, ly, lz);
    }
    return true;
}

bool mf_mali_compute_run(struct mf_device *dev, const struct mf_compute_dispatch *disp) {
    auto *st = dev ? static_cast<MaliCsState *>(dev->backend) : nullptr;
    if (!st || !st->ready || !disp || !disp->pipeline || !disp->pipeline->cs.prog_data) return false;
    const auto *prog = reinterpret_cast<const MaliComputeProg *>(disp->pipeline->cs.prog_data);
    if (!disp->wg_x || !disp->wg_y || !disp->wg_z) return true;

    /* Flush any pending Mali compositor draws before running compute on shared BOs. */
    mfws_flush();

    pthread_mutex_lock(&st->lock);

    uint64_t tls_ptr = 0ULL;
    if (prog->tls_size > 0u) {
        const uint32_t per_thread = next_pow2((prog->tls_size + 15u) & ~15u);
        const uint64_t need_tls = (uint64_t)per_thread * kMaliThreadsPerCore * st->core_id_range;
        if (!ensure_grow_bo(st->conn, &st->tls_bo, need_tls)) {
            pthread_mutex_unlock(&st->lock);
            return false;
        }
        tls_ptr = st->tls_bo.gpu_va;
    }

    uint64_t wls_ptr = 0ULL;
    uint32_t wls_inst = 0u;
    if (prog->wls_size > 0u) {
        wls_inst = kMaliWlsMaxInstances;
        const uint32_t adj = next_pow2(prog->wls_size < 128u ? 128u : prog->wls_size);
        const uint64_t need_wls = (uint64_t)adj * wls_inst * st->core_id_range;
        if (!ensure_grow_bo(st->conn, &st->wls_bo, need_wls)) {
            pthread_mutex_unlock(&st->lock);
            return false;
        }
        wls_ptr = st->wls_bo.gpu_va;
    }

    uint8_t *desc = st->desc_bo.cpu;
    memset(desc, 0, 0x400u + kMaliTableSlots * sizeof(MaliCsBinding));

    /* 1. Shader Program Descriptor (SPD @ +0x000) */
    auto *spd = reinterpret_cast<uint32_t *>(desc + 0x000u);
    spd[0] = 8u | (1u << 4) | ((uint32_t)(prog->reg_alloc & 3u) << 30);
    spd[1] = prog->preload;
    spd[2] = (uint32_t)(prog->shader_bo.gpu_va & 0xFFFFFFFFULL);
    spd[3] = (uint32_t)(prog->shader_bo.gpu_va >> 32);

    /* 2. Local Storage Descriptor (TSD @ +0x100) */
    emit_tsd_v10(reinterpret_cast<uint32_t *>(desc + 0x100u), prog->tls_size, tls_ptr, prog->wls_size, wls_inst,
                 wls_ptr);

    /* 3. FAU Push Constants (@ +0x200) */
    const uint64_t table_va = st->desc_bo.gpu_va + 0x400u;
    const MaliCsPush push = {
        table_va,
        disp->base_x,
        disp->base_y,
        disp->base_z,
        disp->all_x ? disp->all_x : disp->wg_x,
        disp->all_y ? disp->all_y : disp->wg_y,
        disp->all_z ? disp->all_z : disp->wg_z,
    };
    memcpy(desc + 0x200u, &push, sizeof(push));
    auto *fau_u32 = reinterpret_cast<uint32_t *>(desc + 0x200u);
    for (uint32_t w = sizeof(MaliCsPush) / 4u; w < prog->fau_words && w < PAN_MAX_PUSH; ++w) {
        if (prog->fau_const_mask[w >> 3] & (1u << (w & 7u))) {
            fau_u32[w] = prog->fau_consts[w];
        }
    }

    /* 4. 96-entry UBO/SSBO Binding Table (@ +0x400) + BO handle list with per-BO sync masks.
     * shader_bo is cleaned once on first submit (MALUM_MALI_BO_EXEC); desc_bo/UBOs are GPU-RO;
     * tls_bo/wls_bo are GPU-private scratch (zero CPU pre/post cache maintenance). */
    MalumMaliCsfSubmit req{};
    req.flags = MALUM_MALI_SUBMIT_F_SYNC_MASKS;
    req.timeout_us = 2000000u;
    bool bos_ok = add_submit_bo(&req, prog->shader_bo.handle, false, false) &&
                  add_submit_bo(&req, st->desc_bo.handle, false, false);
    if (prog->tls_size > 0u) bos_ok = bos_ok && add_submit_bo(&req, st->tls_bo.handle, false, true);
    if (prog->wls_size > 0u) bos_ok = bos_ok && add_submit_bo(&req, st->wls_bo.handle, false, true);

    auto *table = reinterpret_cast<MaliCsBinding *>(desc + 0x400u);
    for (uint32_t i = 0; i < MF_CS_MAX_UBOS; ++i) {
        const struct mf_bo *b = disp->ubo_bo[i];
        if (!b || !b->offset) continue;
        /* Match mfv3d_job.c: ubo_size is already the slice size from ubo_offset (b->size may be the slice span). */
        uint32_t sz = disp->ubo_size[i]
                          ? disp->ubo_size[i]
                          : ((disp->ubo_offset[i] < b->size) ? (b->size - disp->ubo_offset[i]) : 0u);
        if (sz > MALUM_MALI_MAX_BO_BYTES) sz = MALUM_MALI_MAX_BO_BYTES;
        table[i] = {(uint64_t)b->offset + disp->ubo_offset[i], sz, 0u};
        bos_ok = bos_ok && add_submit_bo(&req, b->handle, false, false);
    }
    for (uint32_t i = 0; i < MF_CS_MAX_SSBOS; ++i) {
        const struct mf_bo *b = disp->ssbo_bo[i];
        if (!b || !b->offset) continue;
        /* Match mfv3d_job.c: ssbo_size is already the exact texture/buffer span from ssbo_offset. */
        uint32_t sz = disp->ssbo_size[i]
                          ? disp->ssbo_size[i]
                          : ((disp->ssbo_offset[i] < b->size) ? (b->size - disp->ssbo_offset[i]) : 0u);
        if (sz > MALUM_MALI_MAX_BO_BYTES) sz = MALUM_MALI_MAX_BO_BYTES;
        table[MF_CS_MAX_UBOS + i] = {(uint64_t)b->offset + disp->ssbo_offset[i], sz, 0u};
        bos_ok = bos_ok && add_submit_bo(&req, b->handle, true, false);
    }
    if (!bos_ok) {
        pthread_mutex_unlock(&st->lock);
        return false;
    }

    /* 5. CSF v10 compute command stream */
    const uint64_t fau_ptr = (st->desc_bo.gpu_va + 0x200u) | ((uint64_t)prog->fau_slots << 56);
    uint32_t n = 0;
    req.cmds[n++] = cs_req_resource(1u);
    req.cmds[n++] = cs_set_sb_entry(0u, 0u);
    req.cmds[n++] = cs_move48(0u, 0ULL);
    req.cmds[n++] = cs_move32(8u, (uint32_t)(fau_ptr & 0xFFFFFFFFULL));
    req.cmds[n++] = cs_move32(9u, (uint32_t)(fau_ptr >> 32));
    req.cmds[n++] = cs_move48(16u, st->desc_bo.gpu_va + 0x000u);
    req.cmds[n++] = cs_move48(24u, st->desc_bo.gpu_va + 0x100u);
    req.cmds[n++] = cs_move32(32u, 0u);
    req.cmds[n++] = cs_move32(33u, pack_wg(prog->local_size[0], prog->local_size[1], prog->local_size[2]));
    req.cmds[n++] = cs_move32(34u, 0u);
    req.cmds[n++] = cs_move32(35u, 0u);
    req.cmds[n++] = cs_move32(36u, 0u);
    req.cmds[n++] = cs_move32(37u, disp->wg_x);
    req.cmds[n++] = cs_move32(38u, disp->wg_y);
    req.cmds[n++] = cs_move32(39u, disp->wg_z);
    req.cmds[n++] = cs_run_compute(1u, 0u);
    req.cmd_count = n;

    uint64_t out[2] = {0, 0};
    uint32_t out_cnt = 2;
    const kern_return_t kr = IOConnectCallMethod(st->conn, MALUM_MALI_SUBMIT_CSF, nullptr, 0, &req, sizeof(req), out,
                                                 &out_cnt, nullptr, nullptr);
    if (kr == KERN_SUCCESS) {
        st->consecutive_fails = 0u;
        st->last_job_us = out[1];
        ++st->total_dispatches;
        if (st->total_dispatches <= 8ULL || (st->total_dispatches % 64ULL) == 0ULL) {
            mfws_log("[mfcs-mali] dispatch #%llu OK (wg=%ux%ux%u bos=%u %llu us)",
                     (unsigned long long)st->total_dispatches, disp->wg_x, disp->wg_y, disp->wg_z, req.bo_count,
                     (unsigned long long)out[1]);
        }
    } else {
        ++st->consecutive_fails;
        mfws_log("[mfcs-mali] SUBMIT_CSF failed (kr=0x%x wg=%ux%ux%u bos=%u tls=%u wls=%u fails=%u)", kr, disp->wg_x,
                 disp->wg_y, disp->wg_z, req.bo_count, prog->tls_size, prog->wls_size, st->consecutive_fails);
        if (st->consecutive_fails >= 2u) {
            mfws_log("[mfcs-mali] disabling Mali compute after consecutive CSF timeouts to avoid GUI stall");
            st->ready = false;
        }
    }
    pthread_mutex_unlock(&st->lock);
    return kr == KERN_SUCCESS;
}

void mf_mali_compute_destroy(struct mf_device *dev, struct mf_compute_pipeline *p) {
    if (!p) return;
    auto *st = dev ? static_cast<MaliCsState *>(dev->backend) : nullptr;
    auto *prog = reinterpret_cast<MaliComputeProg *>(p->cs.prog_data);
    if (prog) {
        if (st && st->conn) mali_bo_free(st->conn, &prog->shader_bo);
        free(prog);
    }
    memset(p, 0, sizeof(*p));
}

uint64_t mf_mali_last_job_us(void) {
    const uint64_t r = mf_mali_last_render_us();
    return r ? r : g_cs.last_job_us;
}

uint32_t mf_mali_get_conn(void) { return g_cs.ready ? g_cs.conn : 0u; }

uint32_t mf_mali_get_core_id_range(void) { return g_cs.core_id_range ? g_cs.core_id_range : 19u; }

bool mf_mali_bo_alloc_raw(uint32_t conn, uint64_t bytes, uint32_t flags, bool need_map, Mali3dBo *out) {
    MaliCsBo bo{};
    if (!mali_bo_alloc(conn, bytes, flags, need_map, &bo)) return false;
    out->handle = bo.handle;
    out->gpu_va = bo.gpu_va;
    out->cpu = bo.cpu;
    out->size = bo.size;
    return true;
}

void mf_mali_bo_free_raw(uint32_t conn, Mali3dBo *bo) {
    if (!bo || !bo->handle) return;
    MaliCsBo tmp = {bo->handle, bo->gpu_va, bo->cpu, bo->size};
    mali_bo_free(conn, &tmp);
    memset(bo, 0, sizeof(*bo));
}

} // extern "C"
