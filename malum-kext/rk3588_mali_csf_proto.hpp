#pragma once
/* Pure Radxa ROCK 5B (RK3588) ARM Mali-G610 (Valhall v10) CSF Command Stream & Compute protocol.
 * Shared by rk3588_mali_csf.cpp and C++20 host unit tests.
 *
 * Verified against upstream Linux v6.14 (GPL-2.0 or MIT) and Mesa 26.3.2 (MIT):
 *   - linux/drivers/gpu/drm/panthor/panthor_fw.h & panthor_sched.c
 *   - mesa/src/panfrost/genxml/v10.xml & cs_builder.h
 *   - mesa/src/panfrost/compiler/bifrost/valhall/asm.py (ISA.xml)
 */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::rk3588_mali {

/* Dedicated Low-DRAM aperture for AS1 page tables, CSG0/CS0 rings, and B3 compute buffers.
 * Sits cleanly after AS0 page tables [0x55200000..0x55240000). */
inline constexpr uint64_t kMaliAs1PtPhys = 0x55240000ULL;
inline constexpr uint32_t kMaliAs1PtBytes = 0x00040000u;      /* 256 KiB (64 x 4 KiB LPAE tables) */
inline constexpr uint64_t kMaliCsg0SuspendPhys = 0x55280000ULL;
inline constexpr uint32_t kMaliCsg0SuspendMaxBytes = 0x00040000u; /* 256 KiB */
inline constexpr uint64_t kMaliCs0IoPhys = 0x552C0000ULL;
inline constexpr uint32_t kMaliCs0IoBytes = 0x00002000u;      /* 4 KiB input + 4 KiB output (AS0) */
inline constexpr uint64_t kMaliWorkPhys = 0x552C4000ULL;
inline constexpr uint32_t kMaliWorkBytes = 0x00005000u;       /* 5 x 4 KiB pages (AS1) */

/* AS0 MCU VAs for CSG0 suspend buffer & CS0 ringbuf input/output interfaces. */
inline constexpr uint32_t kMcuCsg0SuspendVa = 0x05000000u;
inline constexpr uint32_t kMcuCs0InputVa = 0x05100000u;
inline constexpr uint32_t kMcuCs0OutputVa = 0x05101000u;

/* AS1 GPU VAs for B3 compute command stream, sync, shader, descriptors, and output buffer. */
inline constexpr uint64_t kGpuCs0RingVa = 0x10000000ULL;
inline constexpr uint32_t kGpuCs0RingBytes = 0x00001000u; /* 4 KiB = 512 CSF instructions */
inline constexpr uint64_t kGpuSyncVa = 0x10100000ULL;
inline constexpr uint64_t kGpuShaderVa = 0x10200000ULL;
inline constexpr uint64_t kGpuDescVa = 0x10210000ULL;
inline constexpr uint64_t kGpuOutVa = 0x10300000ULL;

/* Page offsets inside kMaliWorkPhys [0x552C4000..0x552C9000). */
inline constexpr uint32_t kWorkRingOff = 0x0000u;
inline constexpr uint32_t kWorkSyncOff = 0x1000u;
inline constexpr uint32_t kWorkShaderOff = 0x2000u;
inline constexpr uint32_t kWorkDescOff = 0x3000u;
inline constexpr uint32_t kWorkOutOff = 0x4000u;

/* Descriptor offsets inside kGpuDescVa page. */
inline constexpr uint32_t kDescSpdOff = 0x000u; /* 32 B, 32 B aligned */
inline constexpr uint32_t kDescTsdOff = 0x040u; /* 32 B, 64 B aligned */
inline constexpr uint32_t kDescFauOff = 0x080u; /*  8 B, 64 B aligned */

inline constexpr uint32_t kCsfGroupControlOffset = 0x1000u;
inline constexpr uint32_t kCsfStreamControlOffset = 0x0040u;
inline constexpr uint32_t kCsfDoorbell1Offset = 0x90000u; /* CSF_DOORBELL(1) = 0x80000 + 1*0x10000 */

/* CSG & CS shared memory interface layouts (panthor_fw.h).
 * Access with plain volatile 32-bit loads/stores + DSB on NC mappings (never atomics). */
struct CsgControlIface {
    uint32_t features;
    uint32_t input_va;
    uint32_t output_va;
    uint32_t suspend_size;
    uint32_t protm_suspend_size;
    uint32_t stream_num;
    uint32_t stream_stride;
};

struct CsgInputIface {
    uint32_t req;
    uint32_t ack_irq_mask;
    uint32_t doorbell_req;
    uint32_t cs_irq_ack;
    uint32_t reserved1[4];
    uint32_t allow_compute_lo;
    uint32_t allow_compute_hi;
    uint32_t allow_fragment_lo;
    uint32_t allow_fragment_hi;
    uint32_t allow_other;
    uint32_t endpoint_req;
    uint32_t reserved2[2];
    uint32_t suspend_buf_lo;
    uint32_t suspend_buf_hi;
    uint32_t protm_suspend_buf_lo;
    uint32_t protm_suspend_buf_hi;
    uint32_t config;
    uint32_t iter_trace_config;
};
static_assert(offsetof(CsgInputIface, config) == 0x50u);

struct CsgOutputIface {
    uint32_t ack;
    uint32_t reserved1;
    uint32_t doorbell_ack;
    uint32_t cs_irq_req;
    uint32_t status_endpoint_current;
    uint32_t status_endpoint_req;
    uint32_t status_state;
    uint32_t resource_dep;
};

struct CsControlIface {
    uint32_t features;
    uint32_t input_va;
    uint32_t output_va;
};

struct CsInputIface {
    uint32_t req;
    uint32_t config;
    uint32_t reserved1;
    uint32_t ack_irq_mask;
    uint32_t ringbuf_base_lo;
    uint32_t ringbuf_base_hi;
    uint32_t ringbuf_size;
    uint32_t reserved2;
    uint32_t heap_start_lo;
    uint32_t heap_start_hi;
    uint32_t heap_end_lo;
    uint32_t heap_end_hi;
    uint32_t ringbuf_input_lo;
    uint32_t ringbuf_input_hi;
    uint32_t ringbuf_output_lo;
    uint32_t ringbuf_output_hi;
    uint32_t instr_config;
    uint32_t instrbuf_size;
    uint32_t instrbuf_base_lo;
    uint32_t instrbuf_base_hi;
    uint32_t instrbuf_offset_ptr_lo;
    uint32_t instrbuf_offset_ptr_hi;
};
static_assert(offsetof(CsInputIface, ringbuf_output_hi) == 0x3Cu);

struct CsOutputIface {
    uint32_t ack;
    uint32_t reserved1[15];
    uint32_t status_cmd_ptr_lo;
    uint32_t status_cmd_ptr_hi;
    uint32_t status_wait;
    uint32_t status_req_resource;
    uint32_t status_wait_sync_ptr_lo;
    uint32_t status_wait_sync_ptr_hi;
    uint32_t status_wait_sync_value;
    uint32_t status_scoreboards;
    uint32_t status_blocked_reason;
    uint32_t status_wait_sync_value_hi;
    uint32_t reserved2[6];
    uint32_t fault;
    uint32_t fatal;
    uint32_t fault_info_lo;
    uint32_t fault_info_hi;
    uint32_t fatal_info_lo;
    uint32_t fatal_info_hi;
};
static_assert(offsetof(CsOutputIface, fault) == 0x80u);

struct RingbufInputIface {
    uint32_t insert_lo;
    uint32_t insert_hi;
    uint32_t extract_lo;
    uint32_t extract_hi;
};

struct RingbufOutputIface {
    uint32_t extract_lo;
    uint32_t extract_hi;
    uint32_t active;
};

/* CSG & CS request bits (panthor_fw.h). */
inline constexpr uint32_t kCsgStateMask = 0x7u;
inline constexpr uint32_t kCsgStateStart = 1u;
inline constexpr uint32_t kCsgEndpointConfig = 1u << 4;

constexpr uint32_t make_csg_ep_req(uint32_t compute_cores, uint32_t frag_cores, uint32_t tiler_cores,
                                   uint32_t prio) noexcept {
    return (compute_cores & 0xFFu) | ((frag_cores & 0xFFu) << 8) | ((tiler_cores & 0xFu) << 16) |
           ((prio & 0xFu) << 28);
}

inline constexpr uint32_t kCsStateMask = 0x7u;
inline constexpr uint32_t kCsStateStart = 1u;
inline constexpr uint32_t kCsExtractEvent = 1u << 4;
inline constexpr uint32_t kCsIdleSyncWait = 1u << 8;
inline constexpr uint32_t kCsIdleEmpty = 1u << 10;

constexpr uint32_t make_cs_config(uint32_t prio, uint32_t doorbell_id) noexcept {
    return (prio & 0xFu) | ((doorbell_id & 0xFFu) << 8);
}

/* Valhall v10 CSF 64-bit instruction encoders (mesa/src/panfrost/genxml/v10.xml). */
inline constexpr uint8_t kCsOpMove48 = 1u;
inline constexpr uint8_t kCsOpMove32 = 2u;
inline constexpr uint8_t kCsOpWait = 3u;
inline constexpr uint8_t kCsOpRunCompute = 4u;
inline constexpr uint8_t kCsOpSetSbEntry = 23u;
inline constexpr uint8_t kCsOpReqResource = 34u;
inline constexpr uint8_t kCsOpFlushCache2 = 36u;
inline constexpr uint8_t kCsOpSyncAdd64 = 51u;

/* COMPUTE SR register indices (v10.xml). */
inline constexpr uint8_t kSrSrt0 = 0u;
inline constexpr uint8_t kSrFau0 = 8u;
inline constexpr uint8_t kSrSpd0 = 16u;
inline constexpr uint8_t kSrTsd0 = 24u;
inline constexpr uint8_t kSrGlobalAttrOff = 32u;
inline constexpr uint8_t kSrWgSize = 33u;
inline constexpr uint8_t kSrJobOffX = 34u;
inline constexpr uint8_t kSrJobOffY = 35u;
inline constexpr uint8_t kSrJobOffZ = 36u;
inline constexpr uint8_t kSrJobSizeX = 37u;
inline constexpr uint8_t kSrJobSizeY = 38u;
inline constexpr uint8_t kSrJobSizeZ = 39u;

constexpr uint64_t cs_move48(uint8_t dst_reg, uint64_t imm48) noexcept {
    return (static_cast<uint64_t>(kCsOpMove48) << 56) | (static_cast<uint64_t>(dst_reg) << 48) |
           (imm48 & 0x0000FFFFFFFFFFFFULL);
}

constexpr uint64_t cs_move32(uint8_t dst_reg, uint32_t imm32) noexcept {
    return (static_cast<uint64_t>(kCsOpMove32) << 56) | (static_cast<uint64_t>(dst_reg) << 48) |
           static_cast<uint64_t>(imm32);
}

constexpr uint64_t cs_req_resource(bool compute, bool fragment, bool tiler, bool idvs) noexcept {
    uint64_t bits = 0ULL;
    if (compute) bits |= 1ULL << 0;
    if (fragment) bits |= 1ULL << 1;
    if (tiler) bits |= 1ULL << 2;
    if (idvs) bits |= 1ULL << 3;
    return (static_cast<uint64_t>(kCsOpReqResource) << 56) | bits;
}

constexpr uint64_t cs_set_sb_entry(uint8_t ep_slot, uint8_t other_slot) noexcept {
    return (static_cast<uint64_t>(kCsOpSetSbEntry) << 56) | (static_cast<uint64_t>(ep_slot & 0xFu)) |
           (static_cast<uint64_t>(other_slot & 0xFu) << 4);
}

constexpr uint64_t cs_run_compute(uint16_t task_inc, uint8_t task_axis, uint8_t srt = 0u, uint8_t spd = 0u,
                                  uint8_t tsd = 0u, uint8_t fau = 0u) noexcept {
    return (static_cast<uint64_t>(kCsOpRunCompute) << 56) |
           (static_cast<uint64_t>(fau & 3u) << 46) | (static_cast<uint64_t>(tsd & 3u) << 44) |
           (static_cast<uint64_t>(spd & 3u) << 42) | (static_cast<uint64_t>(srt & 3u) << 40) |
           (static_cast<uint64_t>(task_axis & 3u) << 14) | static_cast<uint64_t>(task_inc & 0x3FFFu);
}

constexpr uint64_t cs_wait(uint16_t wait_mask) noexcept {
    return (static_cast<uint64_t>(kCsOpWait) << 56) | (static_cast<uint64_t>(wait_mask) << 16);
}

/* CS FLUSH_CACHE2: l2/lsc 0=None, 1=Clean, 3=Clean+Inv; other 0=None, 2=Inv. */
constexpr uint64_t cs_flush_cache2(uint8_t l2_mode, uint8_t lsc_mode, uint8_t other_mode, uint16_t wait_mask,
                                   uint8_t latest_flush_reg, uint8_t signal_slot) noexcept {
    return (static_cast<uint64_t>(kCsOpFlushCache2) << 56) |
           (static_cast<uint64_t>(signal_slot & 0xFu) << 48) |
           (static_cast<uint64_t>(latest_flush_reg) << 40) | (static_cast<uint64_t>(wait_mask) << 16) |
           (static_cast<uint64_t>(other_mode & 0xFu) << 8) | (static_cast<uint64_t>(lsc_mode & 0xFu) << 4) |
           static_cast<uint64_t>(l2_mode & 0xFu);
}

/* CS SYNC_ADD64: scope 0=System, 2=CSG. */
constexpr uint64_t cs_sync_add64(uint8_t scope, uint16_t wait_mask, uint8_t data_reg, uint8_t addr_reg,
                                 uint8_t signal_slot) noexcept {
    return (static_cast<uint64_t>(kCsOpSyncAdd64) << 56) |
           (static_cast<uint64_t>(signal_slot & 0xFu) << 48) | (static_cast<uint64_t>(addr_reg) << 40) |
           (static_cast<uint64_t>(data_reg) << 32) | (static_cast<uint64_t>(wait_mask) << 16) |
           (static_cast<uint64_t>(scope & 3u) << 1);
}

/* Valhall v10 Compute descriptors (mesa/src/panfrost/genxml/v10.xml). */
constexpr uint32_t pack_wg_size(uint32_t x, uint32_t y, uint32_t z, bool merge = false) noexcept {
    return (((x - 1u) & 0x3FFu) << 0) | (((y - 1u) & 0x3FFu) << 10) | (((z - 1u) & 0x3FFu) << 20) |
           (merge ? (1u << 31) : 0u);
}

struct ShaderProgramDesc {
    uint32_t words[8];
};

constexpr ShaderProgramDesc make_compute_spd(uint64_t binary_va, uint16_t preload_r48_r63) noexcept {
    /* Type = Shader (8), Stage = Compute (1), Register allocation = 64 Per Thread (0). */
    return {{
        8u | (1u << 4),
        static_cast<uint32_t>(preload_r48_r63),
        static_cast<uint32_t>(binary_va & 0xFFFFFFFFULL),
        static_cast<uint32_t>(binary_va >> 32),
        0u,
        0u,
        0u,
        0u,
    }};
}

struct LocalStorageDesc {
    uint32_t words[8];
};

constexpr LocalStorageDesc make_empty_tsd() noexcept {
    /* TLS Size = 0, WLS Instances = log2(0x80000000) = 31 (MALI_LOCAL_STORAGE_NO_WORKGROUP_MEM). */
    return {{0u, 31u, 0u, 0u, 0u, 0u, 0u, 0u}};
}

/* Verified 8-instruction Valhall Gen 10 Compute self-test shader (assembled with Mesa 26.3.2
 * src/panfrost/compiler/bifrost/valhall/asm.py).
 *   FAU u0.w0:u0.w1 = 64-bit output buffer VA (AS1)
 *   Preload r60     = global_invocation_id.x (Preload bit 12 = 0x1000)
 *   Effect          = out[tid] = 0x524B0000u + tid */
inline constexpr uint32_t kB3TestMagicBase = 0x524B0000u;
inline constexpr uint32_t kB3TestWgX = 16u;
inline constexpr uint32_t kB3TestJobsX = 4u;
inline constexpr uint32_t kB3TestThreads = kB3TestWgX * kB3TestJobsX; /* 64 threads across 4 shader cores */

inline constexpr uint64_t kValhallTestComputeShader[8] = {
    0x00a0c20000003c3cULL, /* IADD.u32 r2, r60, r60                  */
    0x00a0c20000000202ULL, /* IADD.u32 r2, r2, r2                    */
    0x0110c0524b00003cULL, /* IADD_IMM.i32 r0, r60, #0x524B0000      */
    0x00a0c40000000280ULL, /* IADD.u32 r4, u0.w0, r2                 */
    0x0091c50000000081ULL, /* MOV.i32 r5, u0.w1                      */
    0x0061400218000004ULL, /* STORE.i32.slot0 @r0, [r4:r5], offset:0 */
    0x0800c00000000000ULL, /* NOP.wait0                              */
    0x7800c00000000000ULL, /* NOP.end                                */
};

} // namespace ravyn::rk3588_mali
