#pragma once
/* Pure Radxa ROCK 5B (RK3588) ARM Mali-G610 MP4 (Valhall Gen 10 / CSF) hardware definitions.
 * Shared by rk3588_mali.cpp and C++20 host unit tests.
 *
 * Register offsets, power-domain bits, and CRU clocks/resets verified against upstream Linux v6.14:
 *   - drivers/gpu/drm/panthor/panthor_regs.h & panthor_gpu.c (GPL-2.0 or MIT)
 *   - drivers/pmdomain/rockchip/pm-domains.c (RK3588_PD_GPU = 12)
 *   - drivers/clk/rockchip/clk-rk3588.c & rst-rk3588.c
 * and ROCK 5B DTB (u-boot-inindev-v2025.10-rock5b.bin):
 *   - gpu@fb000000 (reg 0xfb000000..0xfb200000, SPI 92/93/94 -> INTID 124/125/126)
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::rk3588_mali {

/* Verified RK3588 physical MMIO bases and GIC-600 SPI INTIDs (ROCK 5B DTB). */
inline constexpr uint64_t kMaliPhys = 0xFB000000ULL;
inline constexpr uint32_t kMaliSize = 0x00200000u; /* 2 MiB */
inline constexpr uint64_t kCruPhys = 0xFD7C0000ULL;
inline constexpr uint64_t kPmuPhys = 0xFD8D8000ULL;

inline constexpr uint32_t kIrqJobIntid = 32u + 92u; /* GIC_SPI 0x5c -> INTID 124 */
inline constexpr uint32_t kIrqMmuIntid = 32u + 93u; /* GIC_SPI 0x5d -> INTID 125 */
inline constexpr uint32_t kIrqGpuIntid = 32u + 94u; /* GIC_SPI 0x5e -> INTID 126 */

/* Rockchip HIWORD_UPDATE encoding: upper 16 bits are write-enable mask. */
constexpr uint32_t hiword_update(uint16_t val, uint16_t mask) noexcept {
    return (static_cast<uint32_t>(mask) << 16) | static_cast<uint32_t>(val & mask);
}

/* RK3588 CRU registers for Mali-G610 (drivers/clk/rockchip/clk-rk3588.c & rst-rk3588.c). */
inline constexpr uint32_t kCruClkSel158 = 0x0300u + 158u * 4u; /* CLK_GPU_SRC: mux [7:5], div [4:0] */
inline constexpr uint32_t kCruClkSel159 = 0x0300u + 159u * 4u; /* CLK_GPU_STACKS: div [4:0] */
inline constexpr uint32_t kCruClkGate66 = 0x0800u + 66u * 4u;  /* bits 1,4,6,7 = src/gpu/cg/stacks */
inline constexpr uint32_t kCruClkGate67 = 0x0800u + 67u * 4u;  /* bits 0,1 = pvtm */
inline constexpr uint32_t kCruSoftRst66 = 0x0A00u + 66u * 4u;  /* bits 4,5,8..12,14,15 */
inline constexpr uint32_t kCruSoftRst67 = 0x0A00u + 67u * 4u;  /* bits 0,2,3 */

inline constexpr uint16_t kGpuClkGate66Mask = (1u << 1) | (1u << 4) | (1u << 6) | (1u << 7);
inline constexpr uint16_t kGpuSoftRst66Mask =
    (1u << 4) | (1u << 5) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 14) | (1u << 15);
inline constexpr uint16_t kGpuSoftRst67Mask = (1u << 0) | (1u << 2) | (1u << 3);

/* RK3588 CLK_GPU_SRC (CLKSEL_CON158): mux [7:5], div [4:0] (clk-rk3588.c).
 *   mux=0: GPLL 1188 MHz (/6=198, /4=297, /3=396, /2=594 MHz; 675 mV baseline OPP)
 *   mux=4: SPLL  702 MHz (/1=702 MHz; 750 mV OPP)
 *   mux=1: CPLL 1500 MHz (/2=750 MHz; 750 mV OPP) */
constexpr uint32_t gpu_clksel158_mux_div(uint32_t mux, uint32_t div) noexcept {
    const uint32_t enc_div = (div > 0u && div <= 32u) ? (div - 1u) : 5u;
    const uint16_t val = static_cast<uint16_t>(((mux & 7u) << 5) | (enc_div & 0x1Fu));
    return hiword_update(val, 0x00FFu);
}

constexpr uint32_t gpu_clksel158_gpll_div(uint32_t div) noexcept {
    return gpu_clksel158_mux_div(0u, div);
}

struct GpuOppConfig {
    uint32_t mhz;
    uint32_t mux;
    uint32_t div;
};

/* Select verified RK3588 GPU OPP from requested MHz (defaults to 594 MHz @ 675 mV baseline). */
constexpr GpuOppConfig select_gpu_opp(uint32_t req_mhz) noexcept {
    switch (req_mhz) {
    case 198u: return {198u, 0u, 6u};
    case 297u: return {297u, 0u, 4u};
    case 396u: return {396u, 0u, 3u};
    case 594u: return {594u, 0u, 2u};
    case 702u: return {702u, 4u, 1u};
    case 750u: return {750u, 1u, 2u};
    default: return {594u, 0u, 2u};
    }
}

constexpr uint32_t gpu_clksel159_stacks_div(uint32_t div) noexcept {
    const uint32_t enc = (div > 0u && div <= 32u) ? (div - 1u) : 0u;
    return hiword_update(static_cast<uint16_t>(enc & 0x1Fu), 0x001Fu);
}

/* RK3588 PMU registers for RK3588_PD_GPU (domain 12, pm-domains.c). */
inline constexpr uint32_t kPmuReqOff = 0x10Cu;
inline constexpr uint32_t kPmuAckOff = 0x118u;
inline constexpr uint32_t kPmuIdleOff = 0x120u;
inline constexpr uint32_t kPmuPwrOff = 0x14Cu;
inline constexpr uint32_t kPmuRepairStOff = 0x290u;

inline constexpr uint16_t kPdGpuPwrMask = 1u << 0;      /* PMU_PWR_CON0 bit 0 (0=ON, 1=OFF) */
inline constexpr uint32_t kPdGpuRepairStMask = 1u << 1; /* PMU_REPAIR_ST bit 1 (1=ON) */
inline constexpr uint16_t kPdGpuReqMask = 1u << 0;      /* PMU_BIU_IDLE_REQ0 bit 0 (0=active) */
inline constexpr uint32_t kPdGpuIdleMask = 1u << 0;     /* PMU_BIU_IDLE_ACK/ST bit 0 (0=active) */

/* Mali-G610 (Valhall / CSF) GPU control registers (panthor_regs.h). */
inline constexpr uint32_t kGpuId = 0x0000u;
inline constexpr uint32_t kGpuL2Features = 0x0004u;
inline constexpr uint32_t kGpuCoreFeatures = 0x0008u;
inline constexpr uint32_t kGpuTilerFeatures = 0x000Cu;
inline constexpr uint32_t kGpuMemFeatures = 0x0010u;
inline constexpr uint32_t kGpuMmuFeatures = 0x0014u;
inline constexpr uint32_t kGpuAsPresent = 0x0018u;
inline constexpr uint32_t kGpuCsfId = 0x001Cu;

inline constexpr uint32_t kGpuIntRawstat = 0x0020u;
inline constexpr uint32_t kGpuIntClear = 0x0024u;
inline constexpr uint32_t kGpuIntMask = 0x0028u;
inline constexpr uint32_t kGpuIntStat = 0x002Cu;
inline constexpr uint32_t kGpuCmd = 0x0030u;
inline constexpr uint32_t kGpuStatus = 0x0034u;
inline constexpr uint32_t kGpuFaultStatus = 0x003Cu;
inline constexpr uint32_t kGpuFaultAddrLo = 0x0040u;
inline constexpr uint32_t kGpuFaultAddrHi = 0x0044u;

inline constexpr uint32_t kGpuTimestampLo = 0x0098u;
inline constexpr uint32_t kGpuTimestampHi = 0x009Cu;
inline constexpr uint32_t kGpuThreadMaxThreads = 0x00A0u;
inline constexpr uint32_t kGpuThreadMaxWorkgroup = 0x00A4u;

inline constexpr uint32_t kGpuShaderPresentLo = 0x0100u;
inline constexpr uint32_t kGpuShaderPresentHi = 0x0104u;
inline constexpr uint32_t kGpuTilerPresentLo = 0x0110u;
inline constexpr uint32_t kGpuTilerPresentHi = 0x0114u;
inline constexpr uint32_t kGpuL2PresentLo = 0x0120u;
inline constexpr uint32_t kGpuL2PresentHi = 0x0124u;

inline constexpr uint32_t kShaderReadyLo = 0x0140u;
inline constexpr uint32_t kShaderReadyHi = 0x0144u;
inline constexpr uint32_t kTilerReadyLo = 0x0150u;
inline constexpr uint32_t kTilerReadyHi = 0x0154u;
inline constexpr uint32_t kL2ReadyLo = 0x0160u;
inline constexpr uint32_t kL2ReadyHi = 0x0164u;

inline constexpr uint32_t kShaderPwrOnLo = 0x0180u;
inline constexpr uint32_t kTilerPwrOnLo = 0x0190u;
inline constexpr uint32_t kL2PwrOnLo = 0x01A0u;
inline constexpr uint32_t kL2PwrOnHi = 0x01A4u;

inline constexpr uint32_t kL2PwrOffLo = 0x01E0u;
inline constexpr uint32_t kL2PwrTransLo = 0x0220u;
inline constexpr uint32_t kL2PwrTransHi = 0x0224u;

inline constexpr uint32_t kGpuRevId = 0x0280u;
inline constexpr uint32_t kGpuCoherencyFeatures = 0x0300u;
inline constexpr uint32_t kGpuCoherencyProtocol = 0x0304u;
inline constexpr uint32_t kMcuControl = 0x0700u;
inline constexpr uint32_t kMcuStatus = 0x0704u;

inline constexpr uint32_t kJobIntClear = 0x1004u;
inline constexpr uint32_t kJobIntMask = 0x1008u;
inline constexpr uint32_t kMmuIntClear = 0x2004u;
inline constexpr uint32_t kMmuIntMask = 0x2008u;

/* GPU_INT bits, GPU_CMD commands, and coherency modes. */
inline constexpr uint32_t kGpuIrqFault = 1u << 0;
inline constexpr uint32_t kGpuIrqProtmFault = 1u << 1;
inline constexpr uint32_t kGpuIrqResetCompleted = 1u << 8;
inline constexpr uint32_t kGpuIrqPowerChanged = 1u << 9;
inline constexpr uint32_t kGpuIrqPowerChangedAll = 1u << 10;
inline constexpr uint32_t kGpuIrqCleanCachesCompleted = 1u << 17;
inline constexpr uint32_t kGpuIrqMcuStatusChanged = 1u << 19;

inline constexpr uint32_t kGpuCmdSoftReset = 1u | (1u << 8);
inline constexpr uint32_t kGpuCmdHardReset = 1u | (2u << 8);
inline constexpr uint32_t kGpuCmdCleanInvCaches =
    0x23304u; /* L2=CLEAN_INV(3), LSC=CLEAN_INV(3), OTHER=INV(2) (Panthor MIT) */
inline constexpr uint32_t kGpuCoherencyNone = 31u;

/* Mali-G610 identity constants (panthor_gpu.c: GPU_MODEL(g610, 10, 7)). */
inline constexpr uint32_t kMaliArchValhallGen10 = 10u;
inline constexpr uint32_t kMaliProdG610 = 7u;

struct GpuIdDecoded {
    uint8_t arch_major;
    uint8_t arch_minor;
    uint8_t arch_rev;
    uint8_t prod_major;
    uint8_t ver_major;
    uint8_t ver_minor;
    uint8_t ver_status;
};

constexpr GpuIdDecoded decode_gpu_id(uint32_t raw) noexcept {
    return {
        static_cast<uint8_t>((raw >> 28) & 0xFu),
        static_cast<uint8_t>((raw >> 24) & 0xFu),
        static_cast<uint8_t>((raw >> 20) & 0xFu),
        static_cast<uint8_t>((raw >> 16) & 0xFu),
        static_cast<uint8_t>((raw >> 12) & 0xFu),
        static_cast<uint8_t>((raw >> 4) & 0xFFu),
        static_cast<uint8_t>(raw & 0xFu),
    };
}

constexpr bool is_mali_g610(uint32_t raw) noexcept {
    if (raw == 0u || raw == 0xFFFFFFFFu) return false;
    const auto d = decode_gpu_id(raw);
    return d.arch_major == kMaliArchValhallGen10 && d.prod_major == kMaliProdG610;
}

constexpr uint32_t mmu_va_bits(uint32_t mmu_features) noexcept { return mmu_features & 0xFFu; }
constexpr uint32_t mmu_pa_bits(uint32_t mmu_features) noexcept { return (mmu_features >> 8) & 0xFFu; }

constexpr uint32_t l2_cache_bytes(uint32_t l2_features) noexcept {
    const uint32_t cache_shift = (l2_features >> 16) & 0xFFu;
    if (cache_shift < 10u || cache_shift > 30u) return 0u;
    return 1u << cache_shift;
}

constexpr uint32_t popcount64(uint64_t mask) noexcept {
    uint32_t n = 0u;
    while (mask != 0ULL) {
        n += static_cast<uint32_t>(mask & 1ULL);
        mask >>= 1;
    }
    return n;
}

/* Snapshot populated by rk3588_mali::bring_up() after real silicon verification. */
struct MaliHardwareInfo {
    bool online;
    bool l2_ready;
    bool timestamp_ticking;
    bool fw_booted;
    bool fw_ping_ok;
    bool compute_verified;
    uint32_t gpu_id;
    uint32_t csf_id;
    uint32_t l2_features;
    uint32_t tiler_features;
    uint32_t mem_features;
    uint32_t mmu_features;
    uint32_t as_present;
    uint32_t coherency_features;
    uint32_t max_threads;
    uint32_t max_workgroup_size;
    uint32_t fw_version;
    uint32_t fw_features;
    uint32_t fw_groups;
    uint64_t shader_present;
    uint64_t tiler_present;
    uint64_t l2_present;
    uint64_t ts_delta;
};

} // namespace malum::rk3588_mali
