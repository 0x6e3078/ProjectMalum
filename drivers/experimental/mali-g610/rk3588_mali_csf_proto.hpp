// SPDX-License-Identifier: MIT
#pragma once
/* CSF request fields from Panthor v6.14's panthor_fw.h, the order of a job's instructions from its
 * panthor_sched.c (both MIT option; see panthor.txt), instructions from Mesa 26.3.2 v10.xml. */
#include <stddef.h>
#include <stdint.h>

namespace malum::rk3588_mali {
inline constexpr uint32_t kMaxClientAs = 128u;

/* Client AS GPU VAs: this driver reserves [0, 1<<47) for userspace VM_BIND, so all kernel-managed
 * objects (ring, sync fence, tiler heap contexts and chunks) live in the upper half
 * [0x0000800000000000, 0x0001000000000000) of the 48-bit LPAE VA space. */
inline constexpr uint64_t kPanthorUserVaRange = 1ULL << 47; /* 128 TiB userspace VA aperture */
inline constexpr uint64_t kGpuCs0RingVa = 0x0000800000000000ULL;
inline constexpr uint32_t kGpuCs0RingBytes = 0x00001000u; /* 4 KiB = 512 CSF instructions */
inline constexpr uint64_t kGpuSyncVa = 0x0000800000100000ULL;

/* CSG & CS request bits (panthor_fw.h). */
inline constexpr uint32_t kCsgStateMask = 0x7u;
inline constexpr uint32_t kCsgStateTerminate = 0u;
inline constexpr uint32_t kCsgStateStart = 1u;
inline constexpr uint32_t kCsgStateSuspend = 2u;
inline constexpr uint32_t kCsgStateResume = 3u;
inline constexpr uint32_t kCsgEndpointConfig = 1u << 4;
inline constexpr uint32_t kCsgSyncUpdate = 1u << 28;
inline constexpr uint32_t kCsgIdle = 1u << 29;
inline constexpr uint32_t kCsgProgressTimerEvent = 1u << 31;

constexpr bool csg_progress_timeout_pending(uint32_t req, uint32_t ack) noexcept {
    return ((req ^ ack) & kCsgProgressTimerEvent) != 0u;
}

constexpr uint32_t make_csg_ep_req(uint32_t compute_cores, uint32_t frag_cores, uint32_t tiler_cores,
                                   uint32_t prio) noexcept {
    return (compute_cores & 0xFFu) | ((frag_cores & 0xFFu) << 8) | ((tiler_cores & 0xFu) << 16) |
           ((prio & 0xFu) << 28);
}

inline constexpr uint32_t kCsStateStart = 1u;
inline constexpr uint32_t kCsExtractEvent = 1u << 4;
inline constexpr uint32_t kCsIdleSyncWait = 1u << 8;
inline constexpr uint32_t kCsIdleEmpty = 1u << 10;
/* Events: the firmware flips the bit in ack, and it is pending until req has the same value. */
inline constexpr uint32_t kCsTilerOom = 1u << 26;
inline constexpr uint32_t kCsProtmPending = 1u << 27;
inline constexpr uint32_t kCsFatal = 1u << 30;
inline constexpr uint32_t kCsFault = 1u << 31;
inline constexpr uint32_t kCsEventMask = kCsTilerOom | kCsProtmPending | kCsFatal | kCsFault;

constexpr bool cs_fault_pending(uint32_t req, uint32_t ack) noexcept {
    return ((req ^ ack) & (kCsFatal | kCsFault)) != 0u;
}

constexpr bool cs_tiler_oom_pending(uint32_t req, uint32_t ack) noexcept {
    return ((req ^ ack) & kCsTilerOom) != 0u;
}

/* What starts a stream or a group without raising or losing an event. `ack` is the firmware's word before it. */
constexpr uint32_t make_cs_start_req(uint32_t ack) noexcept {
    return kCsStateStart | kCsIdleSyncWait | kCsIdleEmpty | kCsExtractEvent | (ack & kCsEventMask);
}

constexpr uint32_t make_csg_start_req(uint32_t ack) noexcept {
    return kCsgStateStart | ((ack & ~kCsgStateMask) ^ kCsgEndpointConfig);
}

constexpr uint32_t make_csg_resume_req(uint32_t ack) noexcept {
    return kCsgStateResume | ((ack & ~kCsgStateMask) ^ kCsgEndpointConfig);
}

/* Room for `bytes` more in the ring? The positions only grow. */
constexpr bool ring_has_room(uint64_t insert, uint64_t extract, uint32_t bytes) noexcept {
    return extract <= insert && insert - extract + bytes <= kGpuCs0RingBytes;
}

constexpr uint32_t make_cs_config(uint32_t prio, uint32_t doorbell_id) noexcept {
    return (prio & 0xFu) | ((doorbell_id & 0xFFu) << 8);
}

/* Valhall v10 CSF 64-bit instruction encoders (mesa/src/panfrost/genxml/v10.xml). */
inline constexpr uint8_t kCsOpMove48 = 1u;
inline constexpr uint8_t kCsOpMove32 = 2u;
inline constexpr uint8_t kCsOpWait = 3u;
inline constexpr uint8_t kCsOpCall = 32u;
inline constexpr uint8_t kCsOpReqResource = 34u;
inline constexpr uint8_t kCsOpFlushCache2 = 36u;
inline constexpr uint8_t kCsOpErrorBarrier = 47u;
inline constexpr uint8_t kCsOpSyncAdd64 = 51u;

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

/* CS CALL: calls client command stream at [addr_reg:addr_reg+1] of length len_reg bytes. */
constexpr uint64_t cs_call(uint8_t addr_reg, uint8_t len_reg) noexcept {
    return (static_cast<uint64_t>(kCsOpCall) << 56) | (static_cast<uint64_t>(addr_reg) << 40) |
           (static_cast<uint64_t>(len_reg) << 32);
}

constexpr uint64_t cs_error_barrier() noexcept {
    return static_cast<uint64_t>(kCsOpErrorBarrier) << 56;
}

/* CS SYNC_ADD64: scope 0=System, 2=CSG; error_propagate=true propagates deferred CS errors. */
constexpr uint64_t cs_sync_add64(uint8_t scope, uint16_t wait_mask, uint8_t data_reg, uint8_t addr_reg,
                                 uint8_t signal_slot, bool error_propagate = false) noexcept {
    return (static_cast<uint64_t>(kCsOpSyncAdd64) << 56) | (static_cast<uint64_t>(signal_slot & 0xFu) << 48) |
           (static_cast<uint64_t>(addr_reg) << 40) | (static_cast<uint64_t>(data_reg) << 32) |
           (static_cast<uint64_t>(wait_mask) << 16) | (static_cast<uint64_t>(scope & 3u) << 1) |
           (error_propagate ? 1ULL : 0ULL);
}

/* Both inline streams and CALL use this tail before the kernel fence. */
struct CsJobEpilogue {
    uint64_t words[10];
};

constexpr CsJobEpilogue cs_job_epilogue(uint8_t addr, uint8_t value) noexcept {
    return {{cs_wait(0xffu), cs_move32(value, 0u), cs_flush_cache2(3u, 3u, 2u, 0u, value, 1u),
             // Experimental: drop cross-batch grants only after the last flush has retired.
             cs_wait(1u << 1), cs_req_resource(false, false, false, false), cs_move48(addr, kGpuSyncVa),
             cs_move32(value, 1u), cs_move32(static_cast<uint8_t>(value + 1u), 0u),
             cs_sync_add64(0u, 0u, value, addr, 0u, true), cs_error_barrier()}};
}

inline constexpr uint32_t kCallPrefixWords = 6u;
inline constexpr uint32_t kEpilogueWords = sizeof(CsJobEpilogue) / sizeof(uint64_t);

constexpr uint32_t cs_padded_bytes(uint32_t payload_words) noexcept {
    return ((payload_words + kEpilogueWords + 7u) & ~7u) * 8u;
}

} // namespace malum::rk3588_mali
