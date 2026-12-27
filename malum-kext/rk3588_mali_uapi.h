#pragma once
/* Shared Radxa ROCK 5B (RK3588) ARM Mali-G610 MP4 (Valhall / CSF) IOKit UserClient ABI.
 *
 * Used by both the freestanding C++20 kernel extension (rk3588_mali_vm.cpp / rk3588_gpu_sw.cpp)
 * and macOS arm64 userspace clients (RavynRk3588Metal / rk3588_mali_probe).
 * Selectors occupy 0x100..0x106 so they never collide with VideoCore VII selectors (0..22).
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MALUM_MALI_ABI_VERSION = 1u,
    MALUM_MALI_MAX_SUBMIT_BOS = 32u,
    MALUM_MALI_MAX_SUBMIT_CMDS = 256u,
    MALUM_MALI_MAX_BO_BYTES = 64u * 1024u * 1024u,
    MALUM_MALI_MAX_TIMEOUT_US = 5000000u,
    MALUM_MALI_BO_HANDLE_BASE = 0x1000u,
};

/* Mali-G610 IOKit externalMethod selectors on RavynRk3588Accelerator. */
enum MalumMaliMethod {
    /* structOut = MalumMaliInfo */
    MALUM_MALI_GET_INFO = 0x100u,
    /* scalarIn = { size_bytes, flags } -> scalarOut = { handle, gpu_va, aligned_size } */
    MALUM_MALI_BO_ALLOC = 0x101u,
    /* scalarIn = { iosurface_id, flags } -> scalarOut = { handle, gpu_va, aligned_size } */
    MALUM_MALI_BO_IMPORT_IOSURFACE = 0x102u,
    /* scalarIn = { handle } */
    MALUM_MALI_BO_FREE = 0x103u,
    /* scalarIn = { handle, offset, length, sync_op } */
    MALUM_MALI_BO_SYNC = 0x104u,
    /* structIn = MalumMaliCsfSubmit -> scalarOut = { seqno, elapsed_us } */
    MALUM_MALI_SUBMIT_CSF = 0x105u,
    /* Privileged scanout only -> scalarOut = { fb_gpu_va, fb_size, fb_width, fb_height, fb_stride } */
    MALUM_MALI_GET_FB_VA = 0x106u,
};

enum MalumMaliInfoFlags {
    MALUM_MALI_FLAG_ONLINE = 1u << 0,
    MALUM_MALI_FLAG_L2_READY = 1u << 1,
    MALUM_MALI_FLAG_FW_BOOTED = 1u << 2,
    MALUM_MALI_FLAG_FW_PING_OK = 1u << 3,
    MALUM_MALI_FLAG_COMPUTE_VERIFIED = 1u << 4,
};

enum MalumMaliBoFlags {
    /* GPU executable (mapped GPU RX; CPU writes require MALUM_MALI_BO_SYNC clean before submit). */
    MALUM_MALI_BO_EXEC = 1u << 0,
    /* GPU/CPU non-cacheable mapping (Write-Through / Non-Cacheable). */
    MALUM_MALI_BO_UNCACHED = 1u << 1,
    MALUM_MALI_BO_VALID_FLAGS = MALUM_MALI_BO_EXEC | MALUM_MALI_BO_UNCACHED,
};

enum MalumMaliSyncOp {
    MALUM_MALI_SYNC_CLEAN_FOR_GPU = 0u,
    MALUM_MALI_SYNC_INV_FOR_CPU = 1u,
    MALUM_MALI_SYNC_CLEAN_INV = 2u,
};

typedef struct {
    uint32_t abi_version;
    uint32_t flags;
    uint32_t gpu_id;
    uint32_t csf_id;
    uint32_t fw_version;
    uint32_t l2_bytes;
    uint32_t va_bits;
    uint32_t pa_bits;
    uint32_t shader_cores;
    uint32_t reserved0;
    uint64_t shader_present;
    uint64_t submit_count;
    uint64_t fault_count;
} MalumMaliInfo;

enum MalumMaliSubmitFlags {
    /* Honor bo_write_mask (post-invalidate written BOs) and bo_skip_pre_mask (skip pre-clean). */
    MALUM_MALI_SUBMIT_F_SYNC_MASKS = 1u << 0,
    MALUM_MALI_SUBMIT_VALID_FLAGS = MALUM_MALI_SUBMIT_F_SYNC_MASKS,
};

typedef struct {
    uint32_t flags;
    uint32_t timeout_us;
    uint32_t bo_count;
    uint32_t cmd_count;
    uint32_t bo_write_mask;    /* bit i: GPU writes bo_handles[i] -> post-invalidate for CPU */
    uint32_t bo_skip_pre_mask; /* bit i: bo_handles[i] already GPU-clean -> skip pre-clean */
    uint32_t bo_handles[MALUM_MALI_MAX_SUBMIT_BOS];
    uint64_t cmds[MALUM_MALI_MAX_SUBMIT_CMDS];
} MalumMaliCsfSubmit;

/* Strict Valhall v10 CSF opcode allowlist for validated kernel CS0 ring submission.
 * Control-flow redirects (CALL/JUMP/BRANCH), arbitrary memory ops (LOAD/STORE_MULTIPLE),
 * sync-object mutations (SYNC_ADD/SET/WAIT), and protected-mode ops are rejected; the
 * kernel itself appends FLUSH_CACHE2 + SYNC_ADD64 on the private sync fence page. */
static inline int malum_mali_csf_op_allowed(uint64_t insn) {
    const uint32_t op = (uint32_t)((insn >> 56) & 0xFFu);
    switch (op) {
    case 0u:  /* NOP */
    case 1u:  /* MOVE48 */
    case 2u:  /* MOVE32 */
    case 4u:  /* RUN_COMPUTE */
    case 5u:  /* RUN_TILING */
    case 6u:  /* RUN_IDVS */
    case 7u:  /* RUN_FRAGMENT */
    case 8u:  /* RUN_FULLSCREEN */
    case 9u:  /* FINISH_TILING */
    case 11u: /* FINISH_FRAGMENT */
    case 34u: /* REQ_RESOURCE */
        return 1;
    case 3u:  /* WAIT: Valhall v10 has 8 scoreboard slots (bits [23:16] only) */
        return ((insn >> 24) & 0xFFu) == 0ULL;
    case 23u: /* SET_SB_ENTRY: ep_slot [3:0] and other_slot [7:4] must be < 8 */
        return ((insn & 0xFu) < 8ULL) && (((insn >> 4) & 0xFu) < 8ULL);
    case 36u: /* FLUSH_CACHE2: wait_mask [23:16] only and signal_slot [51:48] < 8 */
        return (((insn >> 24) & 0xFFu) == 0ULL) && (((insn >> 48) & 0xFu) < 8ULL);
    default:
        return 0;
    }
}

#ifdef __cplusplus
#define MALUM_MALI_CHECK static_assert
#else
#define MALUM_MALI_CHECK _Static_assert
#endif
MALUM_MALI_CHECK(sizeof(MalumMaliInfo) == 64u, "MalumMaliInfo ABI size");
MALUM_MALI_CHECK(__builtin_offsetof(MalumMaliInfo, shader_present) == 40u, "MalumMaliInfo shader_present offset");
MALUM_MALI_CHECK(sizeof(MalumMaliCsfSubmit) == 2200u, "MalumMaliCsfSubmit ABI size");
MALUM_MALI_CHECK(__builtin_offsetof(MalumMaliCsfSubmit, bo_handles) == 24u, "MalumMaliCsfSubmit bo_handles offset");
MALUM_MALI_CHECK(__builtin_offsetof(MalumMaliCsfSubmit, cmds) == 152u, "MalumMaliCsfSubmit cmds offset");
#undef MALUM_MALI_CHECK

#ifdef __cplusplus
}
#endif
