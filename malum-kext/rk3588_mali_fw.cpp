/* Radxa ROCK 5B (RK3588) ARM Mali-G610 Milestone B2: AS0 LPAE MMU + CSF MCU boot + GLB_PING.
 *
 * Maps U-Boot-staged arm/mali/arch10.8/mali_csffw.bin (PA 0x55000000) into Mali-G610 AS0
 * via a 4-level AArch64 4 KiB LPAE page table, boots the Cortex-M7 CSF MCU, validates the
 * shared global control interface at VA 0x04000000, configures shader core allocation, and
 * verifies a live GLB_PING doorbell round-trip on silicon.
 */

#include "rk3588_mali_fw_proto.hpp"
#include "rk3588_mali_proto.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_mali {

bool run_compute_selftest(const MmioRegion &gpu, MaliHardwareInfo &info) noexcept;

namespace {

inline constexpr uint32_t kIOMapWriteThruCache = 0x00000200u;

struct PhysMapping {
    IOMemoryDescriptor *md = nullptr;
    IOMemoryMap *map = nullptr;
    uint8_t *va = nullptr;
    uint64_t pa = 0ULL;
    uint32_t size = 0u;

    bool init(uint64_t phys, uint32_t bytes) noexcept {
        md = kpi_IOMemoryDescriptor_withPhysicalAddress(phys, bytes, kIODirectionInOut);
        if (!md) return false;
        map = kpi_IOMemoryDescriptor_map(md, kIOMapWriteThruCache);
        if (!map) return false;
        const uintptr_t addr = kpi_IOMemoryMap_getVirtualAddress(map);
        if (!addr) return false;
        va = reinterpret_cast<uint8_t *>(addr);
        pa = phys;
        size = bytes;
        return true;
    }
};

/* Persistent kernel mappings for MCU firmware memory, AS0 page tables, and CSF doorbell 0. */
PhysMapping g_fw_mem{};
PhysMapping g_pt_mem{};
MmioRegion g_doorbell0{};
uint8_t *g_shared_va = nullptr;
uint32_t g_shared_size = 0u;
uint64_t *g_as0_l0 = nullptr;

struct PtPool {
    uint8_t *va_base;
    uint64_t pa_base;
    uint32_t max_pages;
    uint32_t used_pages;

    uint64_t *alloc_table(uint64_t &out_pa) noexcept {
        if (used_pages >= max_pages) return nullptr;
        const uint32_t idx = used_pages++;
        out_pa = pa_base + static_cast<uint64_t>(idx) * kMaliPageSize;
        auto *tbl = reinterpret_cast<uint64_t *>(va_base + static_cast<size_t>(idx) * kMaliPageSize);
        for (uint32_t i = 0u; i < 512u; ++i) tbl[i] = 0ULL;
        return tbl;
    }

    uint64_t *pa_to_table(uint64_t pa) const noexcept {
        if (pa < pa_base) return nullptr;
        const uint64_t off = pa - pa_base;
        if (off >= static_cast<uint64_t>(max_pages) * kMaliPageSize || (off & (kMaliPageSize - 1u)) != 0ULL) {
            return nullptr;
        }
        return reinterpret_cast<uint64_t *>(va_base + static_cast<size_t>(off));
    }

    bool map_page_4k(uint64_t *l0, uint64_t va, uint64_t pa, bool wr, bool ex, bool nc) noexcept {
        uint64_t *tbl = l0;
        for (uint32_t lvl = 0u; lvl < 3u; ++lvl) {
            const uint32_t idx = lpae_level_index(va, lvl);
            uint64_t entry = tbl[idx];
            if ((entry & 0x3ULL) != 0x3ULL) {
                uint64_t next_pa = 0ULL;
                uint64_t *next_tbl = alloc_table(next_pa);
                if (!next_tbl) return false;
                tbl[idx] = lpae_table_desc(next_pa);
                tbl = next_tbl;
            } else {
                tbl = pa_to_table(entry & 0x0000FFFFFFFFF000ULL);
                if (!tbl) return false;
            }
        }
        tbl[lpae_level_index(va, 3u)] = lpae_page_desc(pa, wr, ex, nc);
        return true;
    }
};

PtPool g_as0_pt{};

void wr64_pair(const MmioRegion &gpu, uint32_t lo_off, uint32_t hi_off, uint64_t val) noexcept {
    gpu.wr32(lo_off, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
    gpu.wr32(hi_off, static_cast<uint32_t>(val >> 32));
}

bool wait_as_ready(const MmioRegion &gpu, uint32_t as) noexcept {
    for (uint32_t i = 0u; i < 1000u; ++i) {
        if ((gpu.rd32(mmu_as_reg(as, kAsStatus)) & kAsStatusActive) == 0u) return true;
        kpi_IODelay(50u);
    }
    return false;
}

bool write_as_cmd(const MmioRegion &gpu, uint32_t as, uint32_t cmd) noexcept {
    if (!wait_as_ready(gpu, as)) return false;
    gpu.wr32(mmu_as_reg(as, kAsCommand), cmd);
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}

inline uint32_t nc_rd32(const volatile uint32_t *p) noexcept {
    const uint32_t v = *p;
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

inline void nc_wr32(volatile uint32_t *p, uint32_t v) noexcept {
    __asm__ volatile("dsb st" ::: "memory");
    *p = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

void log_mmu_fault_state(const MmioRegion &gpu, const uint8_t *shared_va) noexcept {
    const uint64_t faddr = static_cast<uint64_t>(gpu.rd32(mmu_as_reg(0u, kAsFaultaddrLo))) |
                           (static_cast<uint64_t>(gpu.rd32(mmu_as_reg(0u, kAsFaultaddrHi))) << 32);
    const uint64_t tt = static_cast<uint64_t>(gpu.rd32(mmu_as_reg(0u, kAsTranstabLo))) |
                        (static_cast<uint64_t>(gpu.rd32(mmu_as_reg(0u, kAsTranstabHi))) << 32);
    const uint64_t tc = static_cast<uint64_t>(gpu.rd32(mmu_as_reg(0u, kAsTranscfgLo))) |
                        (static_cast<uint64_t>(gpu.rd32(mmu_as_reg(0u, kAsTranscfgHi))) << 32);
    uint32_t sh_ver = 0u, sh_in = 0u, sh_out = 0u;
    if (shared_va) {
        const auto *ctrl = reinterpret_cast<const volatile GlbControlIface *>(shared_va);
        sh_ver = nc_rd32(&ctrl->version);
        sh_in = nc_rd32(&ctrl->input_va);
        sh_out = nc_rd32(&ctrl->output_va);
    }
    klog("[RK3588-MALI] fault diag: mcu_st=%u gpu_st=0x%x gpu_raw=0x%x job_raw=0x%x mmu_raw=0x%x "
         "as0_st=0x%x as0_fst=0x%x as0_fa=0x%llx tt=0x%llx tc=0x%llx sh=(ver=0x%x in=0x%x out=0x%x)\n",
         gpu.rd32(kMcuStatus), gpu.rd32(kGpuStatus), gpu.rd32(kGpuIntRawstat), gpu.rd32(kJobIntRawstat),
         gpu.rd32(kMmuIntRawstat), gpu.rd32(mmu_as_reg(0u, kAsStatus)),
         gpu.rd32(mmu_as_reg(0u, kAsFaultstatus)), static_cast<unsigned long long>(faddr),
         static_cast<unsigned long long>(tt), static_cast<unsigned long long>(tc), sh_ver, sh_in, sh_out);
}

} // namespace

bool flush_gpu_caches(const MmioRegion &gpu) noexcept {
    gpu.wr32(kGpuIntClear, kGpuIrqCleanCachesCompleted);
    __asm__ volatile("dsb sy" ::: "memory");
    gpu.wr32(kGpuCmd, kGpuCmdCleanInvCaches);
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t i = 0u; i < 10000u; ++i) {
        if ((gpu.rd32(kGpuIntRawstat) & kGpuIrqCleanCachesCompleted) != 0u) {
            gpu.wr32(kGpuIntClear, kGpuIrqCleanCachesCompleted);
            return true;
        }
        kpi_IODelay(10u);
    }
    klog("[RK3588-MALI] GPU_CMD_CLEAN_INV_CACHES timeout (raw=0x%x)\n", gpu.rd32(kGpuIntRawstat));
    return false;
}

bool flush_as_pt(const MmioRegion &gpu, uint32_t as) noexcept {
    /* Panthor (GPL-2.0 or MIT) Valhall CSF MMU flush: AS_LOCK -> GPU_CMD_CLEAN_INV_CACHES -> AS_UNLOCK.
     * Legacy AS_COMMAND_FLUSH_PT/FLUSH_MEM are deprecated on Valhall CSF and leave stale TLB/L2 entries. */
    if (!wait_as_ready(gpu, as)) return false;
    wr64_pair(gpu, mmu_as_reg(as, kAsLockaddrLo), mmu_as_reg(as, kAsLockaddrHi), kAsLockFullSpace);
    if (!write_as_cmd(gpu, as, kAsCmdLock) || !wait_as_ready(gpu, as)) return false;
    const bool flushed = flush_gpu_caches(gpu);
    const bool unlocked = write_as_cmd(gpu, as, kAsCmdUnlock) && wait_as_ready(gpu, as);
    return flushed && unlocked;
}

bool enable_as(const MmioRegion &gpu, uint32_t as, uint64_t l0_pa, uint32_t va_bits) noexcept {
    if (!flush_as_pt(gpu, as)) {
        klog("[RK3588-MALI] AS%u pre-switch flush timeout\n", as);
        return false;
    }

    const uint64_t transcfg = make_as_transcfg_aarch64_4k(va_bits, false);
    wr64_pair(gpu, mmu_as_reg(as, kAsTranstabLo), mmu_as_reg(as, kAsTranstabHi), l0_pa);
    wr64_pair(gpu, mmu_as_reg(as, kAsMemattrLo), mmu_as_reg(as, kAsMemattrHi), kAsMemattrNonCoherent);
    wr64_pair(gpu, mmu_as_reg(as, kAsTranscfgLo), mmu_as_reg(as, kAsTranscfgHi), transcfg);
    if (!write_as_cmd(gpu, as, kAsCmdUpdate) || !wait_as_ready(gpu, as)) {
        klog("[RK3588-MALI] AS%u UPDATE timeout\n", as);
        return false;
    }
    return flush_gpu_caches(gpu);
}

bool map_as0_range(const MmioRegion &gpu, uint64_t va, uint64_t pa, uint32_t bytes, bool wr, bool ex,
                   bool nc) noexcept {
    if (!g_as0_l0 || bytes == 0u || (va & (kMaliPageSize - 1u)) != 0ULL || (pa & (kMaliPageSize - 1u)) != 0ULL ||
        (bytes & (kMaliPageSize - 1u)) != 0u) {
        return false;
    }
    for (uint32_t off = 0u; off < bytes; off += kMaliPageSize) {
        if (!g_as0_pt.map_page_4k(g_as0_l0, va + off, pa + off, wr, ex, nc)) return false;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return flush_as_pt(gpu, 0u);
}

void ring_glb_doorbell() noexcept {
    g_doorbell0.wr32(0u, 1u);
    __asm__ volatile("dsb sy" ::: "memory");
}

uint8_t *fw_shared_va(uint32_t &out_size) noexcept {
    out_size = g_shared_size;
    return g_shared_va;
}

bool boot_csf_firmware(const MmioRegion &gpu, MaliHardwareInfo &info) noexcept {
    if (!info.online || !info.l2_ready) return false;

    PhysMapping stage{};
    if (!stage.init(kMaliFwStagePhys, kMaliFwStageMaxBytes)) {
        klog("[RK3588-MALI] failed to map CSF firmware stage @ 0x%llx\n",
             static_cast<unsigned long long>(kMaliFwStagePhys));
        return false;
    }
    if (read_le32(stage.va, 0u) != kCsfFwMagic) {
        klog("[RK3588-MALI] no mali_csffw.bin staged @ 0x%llx (magic=0x%08x); staying in B1 probe mode\n",
             static_cast<unsigned long long>(kMaliFwStagePhys), read_le32(stage.va, 0u));
        return false;
    }

    CsfFwParsed parsed{};
    if (!parse_csf_fw_image(stage.va, kMaliFwStageMaxBytes, parsed)) {
        klog("[RK3588-MALI] invalid mali_csffw.bin header/sections @ 0x%llx\n",
             static_cast<unsigned long long>(kMaliFwStagePhys));
        return false;
    }

    if (!g_fw_mem.init(kMaliFwMemPhys, kMaliFwMemBytes) || !g_pt_mem.init(kMaliAs0PtPhys, kMaliAs0PtBytes) ||
        !g_doorbell0.map(kMaliPhys + kCsfDoorbell0Offset, kMaliPageSize)) {
        klog("[RK3588-MALI] failed to map MCU memory/page-table/doorbell apertures\n");
        return false;
    }

    g_as0_pt = {g_pt_mem.va, g_pt_mem.pa, kMaliAs0PtBytes / kMaliPageSize, 0u};
    uint64_t l0_pa = 0ULL;
    g_as0_l0 = g_as0_pt.alloc_table(l0_pa);
    if (!g_as0_l0) return false;

    uint32_t mem_cursor = 0u;
    uint8_t *shared_va = nullptr;
    uint32_t shared_size = 0u;

    for (uint32_t i = 0u; i < parsed.section_count; ++i) {
        const auto &sec = parsed.sections[i];
        const uint32_t sec_sz = sec.va_end - sec.va_start;
        if (sec_sz == 0u) continue;
        if (sec_sz > kMaliFwMemBytes - mem_cursor) {
            klog("[RK3588-MALI] CSF firmware sections exceed %u KiB aperture\n", kMaliFwMemBytes / 1024u);
            return false;
        }
        uint8_t *dst = g_fw_mem.va + mem_cursor;
        const uint64_t sec_pa = g_fw_mem.pa + mem_cursor;
        mem_cursor += sec_sz;

        const uint32_t data_sz = sec.data_end - sec.data_start;
        for (uint32_t b = 0u; b < data_sz; ++b) dst[b] = stage.va[sec.data_start + b];
        for (uint32_t b = data_sz; b < sec_sz; ++b) dst[b] = 0u;

        const bool wr = (sec.flags & kFwIfaceWr) != 0u;
        const bool ex = (sec.flags & kFwIfaceEx) != 0u;
        const bool nc = (sec.flags & kFwIfaceCacheModeMask) != kFwIfaceCacheCached;
        for (uint32_t off = 0u; off < sec_sz; off += kMaliPageSize) {
            if (!g_as0_pt.map_page_4k(g_as0_l0, static_cast<uint64_t>(sec.va_start) + off, sec_pa + off, wr, ex, nc)) {
                klog("[RK3588-MALI] AS0 page-table pool exhausted at VA 0x%x\n", sec.va_start + off);
                return false;
            }
        }
        if (static_cast<int32_t>(i) == parsed.shared_index) {
            shared_va = dst;
            shared_size = sec_sz;
        }
    }
    if (!shared_va || shared_size < sizeof(GlbControlIface)) return false;
    g_shared_va = shared_va;
    g_shared_size = shared_size;

    __asm__ volatile("dsb sy" ::: "memory");

    const uint32_t va_bits = mmu_va_bits(info.mmu_features);
    if (!enable_as(gpu, 0u, l0_pa, va_bits)) return false;

    gpu.wr32(kMmuIntClear, 0xFFFFFFFFu);
    gpu.wr32(kJobIntClear, 0xFFFFFFFFu);
    gpu.wr32(kJobIntMask, 0xFFFFFFFFu);
    gpu.wr32(kMcuControl, kMcuCtrlAuto);
    __asm__ volatile("dsb sy" ::: "memory");

    bool booted = false;
    for (uint32_t i = 0u; i < 10000u; ++i) {
        if ((gpu.rd32(kJobIntRawstat) & kJobIntGlobalIf) != 0u) {
            booted = true;
            break;
        }
        kpi_IODelay(100u);
    }
    if (!booted) {
        klog("[RK3588-MALI] CSF MCU boot timeout!\n");
        log_mmu_fault_state(gpu, shared_va);
        return false;
    }
    gpu.wr32(kJobIntClear, kJobIntGlobalIf);

    const auto *ctrl = reinterpret_cast<const volatile GlbControlIface *>(shared_va);
    const uint32_t iface_ver = nc_rd32(&ctrl->version);
    const uint32_t iface_feat = nc_rd32(&ctrl->features);
    const uint32_t input_va = nc_rd32(&ctrl->input_va);
    const uint32_t output_va = nc_rd32(&ctrl->output_va);
    const uint32_t group_num = nc_rd32(&ctrl->group_num);
    const uint32_t group_stride = nc_rd32(&ctrl->group_stride);

    if (iface_ver == 0u || group_num < 3u || input_va < kCsfMcuSharedVa || output_va < kCsfMcuSharedVa) {
        klog("[RK3588-MALI] invalid CSF global control iface (ver=0x%08x groups=%u in=0x%x out=0x%x)\n",
             iface_ver, group_num, input_va, output_va);
        return false;
    }
    const uint32_t in_off = input_va - kCsfMcuSharedVa;
    const uint32_t out_off = output_va - kCsfMcuSharedVa;
    if (in_off + sizeof(GlbInputIface) > shared_size || out_off + sizeof(GlbOutputIface) > shared_size) {
        klog("[RK3588-MALI] CSF global in/out VA outside shared section\n");
        return false;
    }

    auto *glb_in = reinterpret_cast<volatile GlbInputIface *>(shared_va + in_off);
    const auto *glb_out = reinterpret_cast<const volatile GlbOutputIface *>(shared_va + out_off);

    /* Configure all 4 shader cores, timers, and issue GLB_PING via CSF_DOORBELL(0). */
    nc_wr32(&glb_in->core_en_mask_lo, static_cast<uint32_t>(info.shader_present & 0xFFFFFFFFULL));
    nc_wr32(&glb_in->core_en_mask_hi, static_cast<uint32_t>(info.shader_present >> 32));
    nc_wr32(&glb_in->progress_timer, static_cast<uint32_t>((5ULL * 500ULL * 1024ULL * 1024ULL) >> 10));
    nc_wr32(&glb_in->poweroff_timer, 240u); /* ~10 ms hysteresis at 24 MHz >> 10 */
    nc_wr32(&glb_in->idle_timer, 20u);      /* ~800 us idle hysteresis at 24 MHz >> 10 */
    nc_wr32(&glb_in->ack_irq_mask,
            kGlbCfgAllocEn | kGlbPing | kGlbCfgProgressTimer | kGlbCfgPoweroffTimer | kGlbIdleEn | kGlbIdle);

    const uint32_t cur_ack = nc_rd32(&glb_out->ack);
    const uint32_t toggle_bits = kGlbCfgAllocEn | kGlbCfgPoweroffTimer | kGlbCfgProgressTimer | kGlbPing;
    const uint32_t next_req = (cur_ack ^ toggle_bits) | kGlbIdleEn;
    nc_wr32(&glb_in->req, next_req);
    g_doorbell0.wr32(0u, 1u);
    __asm__ volatile("dsb sy" ::: "memory");

    bool ping_ok = false;
    uint32_t final_ack = cur_ack;
    for (uint32_t i = 0u; i < 5000u; ++i) {
        final_ack = nc_rd32(&glb_out->ack);
        if (((final_ack ^ next_req) & (toggle_bits | kGlbIdleEn)) == 0u) {
            ping_ok = true;
            break;
        }
        kpi_IODelay(100u);
    }

    info.fw_booted = true;
    info.fw_ping_ok = ping_ok;
    info.fw_version = iface_ver;
    info.fw_features = iface_feat;
    info.fw_groups = group_num;

    klog("[RK3588-MALI] CSF MCU BOOTED (B2)! bin=v%u.%u(%u secs, %uKiB, %u pt pgs) iface=v%u.%u.%u "
         "groups=%u stride=0x%x feat=0x%x GLB_PING=%s (req=0x%x ack=0x%x mcu_st=%u)\n",
         parsed.major, parsed.minor, parsed.section_count, mem_cursor / 1024u, g_as0_pt.used_pages,
         (iface_ver >> 24) & 0xFFu, (iface_ver >> 16) & 0xFFu, iface_ver & 0xFFFFu, group_num, group_stride,
         iface_feat, ping_ok ? "OK" : "TIMEOUT", next_req, final_ack, gpu.rd32(kMcuStatus));
    if (!ping_ok) {
        log_mmu_fault_state(gpu, shared_va);
        return false;
    }
    (void)run_compute_selftest(gpu, info);
    return true;
}

} // namespace malum::rk3588_mali
