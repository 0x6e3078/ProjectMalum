/* Radxa ROCK 5B (RK3588) ARM Mali-G610 MP4 (Valhall Gen 10 / CSF) Milestone B1 bring-up.
 *
 * Powers up RK3588_PD_GPU and GPU CRU clocks/resets, probes Mali-G610 @ 0xFB000000,
 * executes GPU_SOFT_RESET, configures non-coherent AXI mode, powers on the L2 cache,
 * and verifies GPU_TIMESTAMP ticking on silicon.
 *
 * Milestone B1 does NOT execute shaders or boot CSF firmware (mali_csffw.bin) yet;
 * RavynRk3588Accelerator continues reporting ver=0 / software rendering until B3.
 */

#include "rk3588_mali_proto.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_mali {
bool boot_csf_firmware(const MmioRegion &gpu, MaliHardwareInfo &info) noexcept;

namespace {

/* B1 maps 0x0000..0x3FFF (GPU_CONTROL + JOB_CONTROL + MMU_CONTROL); B2 will expand for CSF doorbells. */
constexpr size_t kMaliB1MapSize = 0x4000u;

MaliHardwareInfo g_info{};

uint64_t read_u64_pair(const MmioRegion &m, uint32_t lo_off, uint32_t hi_off) noexcept {
    return static_cast<uint64_t>(m.rd32(lo_off)) | (static_cast<uint64_t>(m.rd32(hi_off)) << 32);
}

uint64_t read_gpu_timestamp(const MmioRegion &m) noexcept {
    for (uint32_t tries = 0u; tries < 8u; ++tries) {
        const uint32_t hi0 = m.rd32(kGpuTimestampHi);
        const uint32_t lo = m.rd32(kGpuTimestampLo);
        const uint32_t hi1 = m.rd32(kGpuTimestampHi);
        if (hi0 == hi1) {
            return (static_cast<uint64_t>(hi0) << 32) | static_cast<uint64_t>(lo);
        }
    }
    return read_u64_pair(m, kGpuTimestampLo, kGpuTimestampHi);
}

bool power_on_pd_gpu(const MmioRegion &pmu) noexcept {
    if ((pmu.rd32(kPmuRepairStOff) & kPdGpuRepairStMask) != 0u &&
        (pmu.rd32(kPmuAckOff) & kPdGpuIdleMask) == 0u && (pmu.rd32(kPmuIdleOff) & kPdGpuIdleMask) == 0u) {
        klog("[RK3588-MALI] PMU PD_GPU already ON\n");
        return true;
    }

    pmu.wr32(kPmuPwrOff, hiword_update(0u, kPdGpuPwrMask));
    __asm__ volatile("dsb sy" ::: "memory");

    bool pwr_ok = false;
    for (uint32_t i = 0u; i < 1000u; ++i) {
        if ((pmu.rd32(kPmuRepairStOff) & kPdGpuRepairStMask) != 0u) {
            pwr_ok = true;
            break;
        }
        kpi_IODelay(10u);
    }
    if (!pwr_ok) {
        klog("[RK3588-MALI] PMU PD_GPU power-on timeout (repair=0x%08x)\n", pmu.rd32(kPmuRepairStOff));
        return false;
    }

    /* Release GPU NIU bus idle request so AXI/APB transactions reach 0xFB000000. */
    pmu.wr32(kPmuReqOff, hiword_update(0u, kPdGpuReqMask));
    __asm__ volatile("dsb sy" ::: "memory");

    bool idle_ok = false;
    for (uint32_t i = 0u; i < 1000u; ++i) {
        if ((pmu.rd32(kPmuAckOff) & kPdGpuIdleMask) == 0u &&
            (pmu.rd32(kPmuIdleOff) & kPdGpuIdleMask) == 0u) {
            idle_ok = true;
            break;
        }
        kpi_IODelay(10u);
    }
    if (!idle_ok) {
        klog("[RK3588-MALI] PMU PD_GPU bus idle clear timeout (ack=0x%08x idle=0x%08x)\n",
             pmu.rd32(kPmuAckOff), pmu.rd32(kPmuIdleOff));
        return false;
    }

    klog("[RK3588-MALI] PMU PD_GPU powered ON\n");
    return true;
}

uint32_t enable_gpu_clocks_and_resets(const MmioRegion &cru) noexcept {
    /* Default 594 MHz (GPLL / 2, within 675 mV baseline OPP); optional malum_mali_mhz= boot-arg
     * selects 198/297/396/594/702/750 MHz (702/750 MHz require 750 mV RK806 BUCK1 supply). */
    uint32_t req_mhz = 594u;
    (void)kpi_PE_parse_boot_argn("malum_mali_mhz", &req_mhz, sizeof(req_mhz));
    const GpuOppConfig opp = select_gpu_opp(req_mhz);
    cru.wr32(kCruClkSel158, gpu_clksel158_mux_div(opp.mux, opp.div));
    cru.wr32(kCruClkSel159, gpu_clksel159_stacks_div(1u));
    cru.wr32(kCruClkGate66, hiword_update(0u, kGpuClkGate66Mask));
    /* Ensure all GPU core, BIU, and GRF soft resets are deasserted. */
    cru.wr32(kCruSoftRst66, hiword_update(0u, kGpuSoftRst66Mask));
    cru.wr32(kCruSoftRst67, hiword_update(0u, kGpuSoftRst67Mask));
    __asm__ volatile("dsb sy" ::: "memory");
    kpi_IODelay(50u);
    return opp.mhz;
}

bool soft_reset_gpu(const MmioRegion &gpu) noexcept {
    gpu.wr32(kGpuIntMask, 0u);
    gpu.wr32(kJobIntMask, 0u);
    gpu.wr32(kMmuIntMask, 0u);
    gpu.wr32(kGpuIntClear, 0xFFFFFFFFu);
    gpu.wr32(kJobIntClear, 0xFFFFFFFFu);
    gpu.wr32(kMmuIntClear, 0xFFFFFFFFu);

    gpu.wr32(kGpuCmd, kGpuCmdSoftReset);
    __asm__ volatile("dsb sy" ::: "memory");

    for (uint32_t i = 0u; i < 1000u; ++i) {
        if ((gpu.rd32(kGpuIntRawstat) & kGpuIrqResetCompleted) != 0u) {
            gpu.wr32(kGpuIntClear, kGpuIrqResetCompleted);
            return true;
        }
        kpi_IODelay(100u);
    }

    klog("[RK3588-MALI] GPU_SOFT_RESET timeout (rawstat=0x%08x status=0x%08x)\n",
         gpu.rd32(kGpuIntRawstat), gpu.rd32(kGpuStatus));
    return false;
}

bool power_on_l2_cache(const MmioRegion &gpu) noexcept {
    /* Non-coherent RK3588 AXI interconnect: must be programmed before L2 power-on. */
    gpu.wr32(kGpuCoherencyProtocol, kGpuCoherencyNone);

    for (uint32_t i = 0u; i < 200u; ++i) {
        if ((gpu.rd32(kL2PwrTransLo) & 1u) == 0u) break;
        kpi_IODelay(100u);
    }

    gpu.wr32(kL2PwrOnLo, 1u);
    __asm__ volatile("dsb sy" ::: "memory");

    for (uint32_t i = 0u; i < 200u; ++i) {
        if ((gpu.rd32(kL2ReadyLo) & 1u) != 0u && (gpu.rd32(kL2PwrTransLo) & 1u) == 0u) {
            return true;
        }
        kpi_IODelay(100u);
    }

    klog("[RK3588-MALI] L2 power-on timeout (ready=0x%08x trans=0x%08x)\n",
         gpu.rd32(kL2ReadyLo), gpu.rd32(kL2PwrTransLo));
    return false;
}

} // namespace

bool bring_up() noexcept {
    if (g_info.online) return true;

    MmioRegion cru;
    MmioRegion pmu;
    MmioRegion gpu;
    if (!cru.map(kCruPhys, 0x1000u) || !pmu.map(kPmuPhys, 0x1000u) || !gpu.map(kMaliPhys, kMaliB1MapSize)) {
        klog("[RK3588-MALI] failed to map CRU/PMU/GPU MMIO\n");
        return false;
    }

    /* Ungate GPU clocks before transitioning PD_GPU (matches Linux rockchip_pd_power). */
    const uint32_t gpu_mhz = enable_gpu_clocks_and_resets(cru);
    if (!power_on_pd_gpu(pmu)) {
        return false;
    }
    /* Re-ensure resets are deasserted after PD_GPU power-on. */
    cru.wr32(kCruSoftRst66, hiword_update(0u, kGpuSoftRst66Mask));
    cru.wr32(kCruSoftRst67, hiword_update(0u, kGpuSoftRst67Mask));
    __asm__ volatile("dsb sy" ::: "memory");
    kpi_IODelay(50u);

    const uint32_t gpu_id = gpu.rd32(kGpuId);
    if (!is_mali_g610(gpu_id)) {
        klog("[RK3588-MALI] unexpected GPU_ID=0x%08x (expected Mali-G610 arch=10 prod=7)\n", gpu_id);
        return false;
    }

    if (!soft_reset_gpu(gpu)) {
        return false;
    }

    const uint32_t csf_id = gpu.rd32(kGpuCsfId);
    const uint32_t l2_feat = gpu.rd32(kGpuL2Features);
    const uint32_t tiler_feat = gpu.rd32(kGpuTilerFeatures);
    const uint32_t mem_feat = gpu.rd32(kGpuMemFeatures);
    const uint32_t mmu_feat = gpu.rd32(kGpuMmuFeatures);
    const uint32_t as_pres = gpu.rd32(kGpuAsPresent);
    const uint32_t coh_feat = gpu.rd32(kGpuCoherencyFeatures);
    const uint32_t max_threads = gpu.rd32(kGpuThreadMaxThreads);
    const uint32_t max_wg = gpu.rd32(kGpuThreadMaxWorkgroup);
    const uint64_t shader_pres = read_u64_pair(gpu, kGpuShaderPresentLo, kGpuShaderPresentHi);
    const uint64_t tiler_pres = read_u64_pair(gpu, kGpuTilerPresentLo, kGpuTilerPresentHi);
    const uint64_t l2_pres = read_u64_pair(gpu, kGpuL2PresentLo, kGpuL2PresentHi);

    const bool l2_ok = power_on_l2_cache(gpu);

    const uint64_t ts0 = read_gpu_timestamp(gpu);
    kpi_IODelay(200u);
    const uint64_t ts1 = read_gpu_timestamp(gpu);
    const uint64_t ts_delta = (ts1 >= ts0) ? (ts1 - ts0) : 0ULL;

    g_info = {};
    g_info.online = true;
    g_info.l2_ready = l2_ok;
    g_info.timestamp_ticking = (ts_delta > 0ULL);
    g_info.gpu_id = gpu_id;
    g_info.csf_id = csf_id;
    g_info.l2_features = l2_feat;
    g_info.tiler_features = tiler_feat;
    g_info.mem_features = mem_feat;
    g_info.mmu_features = mmu_feat;
    g_info.as_present = as_pres;
    g_info.coherency_features = coh_feat;
    g_info.max_threads = max_threads;
    g_info.max_workgroup_size = max_wg;
    g_info.shader_present = shader_pres;
    g_info.tiler_present = tiler_pres;
    g_info.l2_present = l2_pres;
    g_info.ts_delta = ts_delta;

    const auto d = decode_gpu_id(gpu_id);
    klog("[RK3588-MALI] ONLINE (B1 probe)! Mali-G610 id=0x%08x (arch %u.%u.%u r%up%u) csf=0x%08x\n",
         gpu_id, d.arch_major, d.arch_minor, d.arch_rev, d.ver_major, d.ver_minor, csf_id);
    klog("[RK3588-MALI] cores=%u (shader=0x%llx tiler=0x%llx l2=0x%llx) L2=%uKiB VA=%ub PA=%ub AS=0x%x "
         "L2_READY=%u clk=%uMHz ts_delta=%llu\n",
         popcount64(shader_pres), static_cast<unsigned long long>(shader_pres),
         static_cast<unsigned long long>(tiler_pres), static_cast<unsigned long long>(l2_pres),
         l2_cache_bytes(l2_feat) / 1024u, mmu_va_bits(mmu_feat), mmu_pa_bits(mmu_feat), as_pres,
         l2_ok ? 1u : 0u, gpu_mhz, static_cast<unsigned long long>(ts_delta));
    if (l2_ok) {
        (void)boot_csf_firmware(gpu, g_info);
    }
    return true;
}

const MaliHardwareInfo &hardware_info() noexcept { return g_info; }

} // namespace malum::rk3588_mali
