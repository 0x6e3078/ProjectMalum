/* Radxa ROCK 5B (RK3588) ARM Mali-G610 Milestone B3: AS1 VM + CSG0/CS0 ring + Valhall Compute.
 *
 * Sets up GPU address space AS1, binds CSG0 + CS0 over CSF_DOORBELL(1), dispatches a Mesa-26.3.2
 * assembled Valhall Gen 10 compute shader across 4 workgroups x 16 threads (64 threads), flushes
 * L2/LSC caches, awaits the SYNC_ADD64 fence, and verifies every output word read back from RAM.
 */

#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_fw_proto.hpp"
#include "rk3588_mali_proto.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::rk3588_mali {

/* Shared AS0/MCU helpers from rk3588_mali_fw.cpp. */
bool map_as0_range(const MmioRegion &gpu, uint64_t va, uint64_t pa, uint32_t bytes, bool wr, bool ex,
                   bool nc) noexcept;
bool enable_as(const MmioRegion &gpu, uint32_t as, uint64_t l0_pa, uint32_t va_bits) noexcept;
void ring_glb_doorbell() noexcept;
uint8_t *fw_shared_va(uint32_t &out_size) noexcept;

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

PhysMapping g_as1_pt{};
PhysMapping g_csg0_suspend{};
PhysMapping g_cs0_io{};
PhysMapping g_work{};
MmioRegion g_doorbell1{};

struct As1PtPool {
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
            const uint64_t entry = tbl[idx];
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

inline void nc_wr64(volatile uint32_t *lo, volatile uint32_t *hi, uint64_t v) noexcept {
    __asm__ volatile("dsb st" ::: "memory");
    *lo = static_cast<uint32_t>(v & 0xFFFFFFFFULL);
    *hi = static_cast<uint32_t>(v >> 32);
    __asm__ volatile("dsb sy" ::: "memory");
}

void log_cs_diag(const MmioRegion &gpu, const volatile CsgOutputIface *csg_out,
                 const volatile CsOutputIface *cs_out, const volatile RingbufOutputIface *rb_out) noexcept {
    const uint64_t as1_fa = static_cast<uint64_t>(gpu.rd32(mmu_as_reg(1u, kAsFaultaddrLo))) |
                            (static_cast<uint64_t>(gpu.rd32(mmu_as_reg(1u, kAsFaultaddrHi))) << 32);
    const uint64_t cmd_ptr = static_cast<uint64_t>(nc_rd32(&cs_out->status_cmd_ptr_lo)) |
                             (static_cast<uint64_t>(nc_rd32(&cs_out->status_cmd_ptr_hi)) << 32);
    klog("[RK3588-MALI] B3 diag: csg_ack=0x%x csg_st=0x%x cs_ack=0x%x cmd_ptr=0x%llx blk=0x%x "
         "fault=0x%x fatal=0x%x ext=%u act=%u mmu_raw=0x%x as1_fst=0x%x as1_fa=0x%llx\n",
         nc_rd32(&csg_out->ack), nc_rd32(&csg_out->status_state), nc_rd32(&cs_out->ack),
         static_cast<unsigned long long>(cmd_ptr), nc_rd32(&cs_out->status_blocked_reason),
         nc_rd32(&cs_out->fault), nc_rd32(&cs_out->fatal), nc_rd32(&rb_out->extract_lo),
         nc_rd32(&rb_out->active), gpu.rd32(kMmuIntRawstat), gpu.rd32(mmu_as_reg(1u, kAsFaultstatus)),
         static_cast<unsigned long long>(as1_fa));
}

} // namespace

bool run_compute_selftest(const MmioRegion &gpu, MaliHardwareInfo &info) noexcept {
    if (!info.fw_booted || !info.fw_ping_ok) return false;

    uint32_t shared_size = 0u;
    uint8_t *shared = fw_shared_va(shared_size);
    if (!shared || shared_size < kCsfGroupControlOffset + kCsfStreamControlOffset + sizeof(CsControlIface)) {
        return false;
    }

    const auto *glb_ctrl = reinterpret_cast<const volatile GlbControlIface *>(shared);
    const uint32_t glb_in_va = nc_rd32(&glb_ctrl->input_va);
    const uint32_t glb_out_va = nc_rd32(&glb_ctrl->output_va);
    if (glb_in_va < kCsfMcuSharedVa || glb_out_va < kCsfMcuSharedVa) return false;
    auto *glb_in = reinterpret_cast<volatile GlbInputIface *>(shared + (glb_in_va - kCsfMcuSharedVa));
    const auto *glb_out = reinterpret_cast<const volatile GlbOutputIface *>(shared + (glb_out_va - kCsfMcuSharedVa));

    const auto *csg0_ctrl = reinterpret_cast<const volatile CsgControlIface *>(shared + kCsfGroupControlOffset);
    const uint32_t csg0_in_va = nc_rd32(&csg0_ctrl->input_va);
    const uint32_t csg0_out_va = nc_rd32(&csg0_ctrl->output_va);
    const uint32_t suspend_sz = nc_rd32(&csg0_ctrl->suspend_size);
    const uint32_t stream_num = nc_rd32(&csg0_ctrl->stream_num);
    if (stream_num == 0u || suspend_sz == 0u || suspend_sz > kMaliCsg0SuspendMaxBytes) {
        klog("[RK3588-MALI] B3 invalid CSG0 params (streams=%u suspend=%u)\n", stream_num, suspend_sz);
        return false;
    }
    if (csg0_in_va < kCsfMcuSharedVa || csg0_out_va < kCsfMcuSharedVa ||
        (csg0_in_va - kCsfMcuSharedVa) + sizeof(CsgInputIface) > shared_size ||
        (csg0_out_va - kCsfMcuSharedVa) + sizeof(CsgOutputIface) > shared_size) {
        return false;
    }
    auto *csg0_in = reinterpret_cast<volatile CsgInputIface *>(shared + (csg0_in_va - kCsfMcuSharedVa));
    const auto *csg0_out = reinterpret_cast<const volatile CsgOutputIface *>(shared + (csg0_out_va - kCsfMcuSharedVa));

    const auto *cs0_ctrl =
        reinterpret_cast<const volatile CsControlIface *>(shared + kCsfGroupControlOffset + kCsfStreamControlOffset);
    const uint32_t cs0_in_va = nc_rd32(&cs0_ctrl->input_va);
    const uint32_t cs0_out_va = nc_rd32(&cs0_ctrl->output_va);
    if (cs0_in_va < kCsfMcuSharedVa || cs0_out_va < kCsfMcuSharedVa ||
        (cs0_in_va - kCsfMcuSharedVa) + sizeof(CsInputIface) > shared_size ||
        (cs0_out_va - kCsfMcuSharedVa) + sizeof(CsOutputIface) > shared_size) {
        return false;
    }
    auto *cs0_in = reinterpret_cast<volatile CsInputIface *>(shared + (cs0_in_va - kCsfMcuSharedVa));
    const auto *cs0_out = reinterpret_cast<const volatile CsOutputIface *>(shared + (cs0_out_va - kCsfMcuSharedVa));

    const uint32_t susp_aligned = (suspend_sz + kMaliPageSize - 1u) & ~(kMaliPageSize - 1u);
    if (!g_as1_pt.init(kMaliAs1PtPhys, kMaliAs1PtBytes) || !g_csg0_suspend.init(kMaliCsg0SuspendPhys, susp_aligned) ||
        !g_cs0_io.init(kMaliCs0IoPhys, kMaliCs0IoBytes) || !g_work.init(kMaliWorkPhys, kMaliWorkBytes) ||
        !g_doorbell1.map(kMaliPhys + kCsfDoorbell1Offset, kMaliPageSize)) {
        klog("[RK3588-MALI] B3 failed to map AS1/CSG0/CS0/doorbell1 apertures\n");
        return false;
    }

    for (uint32_t i = 0u; i < susp_aligned; ++i) g_csg0_suspend.va[i] = 0u;
    for (uint32_t i = 0u; i < kMaliCs0IoBytes; ++i) g_cs0_io.va[i] = 0u;
    for (uint32_t i = 0u; i < kMaliWorkBytes; ++i) g_work.va[i] = 0u;

    /* Map CSG0 suspend buffer and CS0 ringbuf input/output into MCU AS0 and flush AS0 PT. */
    if (!map_as0_range(gpu, kMcuCsg0SuspendVa, kMaliCsg0SuspendPhys, susp_aligned, true, false, true) ||
        !map_as0_range(gpu, kMcuCs0InputVa, kMaliCs0IoPhys, kMaliCs0IoBytes, true, false, true)) {
        klog("[RK3588-MALI] B3 failed to map CSG0/CS0 buffers into AS0\n");
        return false;
    }

    /* Populate shader binary, descriptors (SPD/TSD), and FAU uniform buffer (out VA). */
    auto *shader_dst = reinterpret_cast<volatile uint64_t *>(g_work.va + kWorkShaderOff);
    for (size_t i = 0u; i < 8u; ++i) shader_dst[i] = kValhallTestComputeShader[i];

    const auto spd = make_compute_spd(kGpuShaderVa, static_cast<uint16_t>(1u << 12));
    auto *spd_dst = reinterpret_cast<volatile uint32_t *>(g_work.va + kWorkDescOff + kDescSpdOff);
    for (size_t i = 0u; i < 8u; ++i) spd_dst[i] = spd.words[i];

    const auto tsd = make_empty_tsd();
    auto *tsd_dst = reinterpret_cast<volatile uint32_t *>(g_work.va + kWorkDescOff + kDescTsdOff);
    for (size_t i = 0u; i < 8u; ++i) tsd_dst[i] = tsd.words[i];

    auto *fau_dst = reinterpret_cast<volatile uint32_t *>(g_work.va + kWorkDescOff + kDescFauOff);
    nc_wr64(&fau_dst[0], &fau_dst[1], kGpuOutVa);

    /* Build AS1 4-level LPAE page table and enable AS1. */
    As1PtPool pt{g_as1_pt.va, g_as1_pt.pa, kMaliAs1PtBytes / kMaliPageSize, 0u};
    uint64_t as1_l0_pa = 0ULL;
    uint64_t *as1_l0 = pt.alloc_table(as1_l0_pa);
    if (!as1_l0) return false;
    if (!pt.map_page_4k(as1_l0, kGpuCs0RingVa, kMaliWorkPhys + kWorkRingOff, true, false, true) ||
        !pt.map_page_4k(as1_l0, kGpuSyncVa, kMaliWorkPhys + kWorkSyncOff, true, false, true) ||
        !pt.map_page_4k(as1_l0, kGpuShaderVa, kMaliWorkPhys + kWorkShaderOff, false, true, false) ||
        !pt.map_page_4k(as1_l0, kGpuDescVa, kMaliWorkPhys + kWorkDescOff, true, false, true) ||
        !pt.map_page_4k(as1_l0, kGpuOutVa, kMaliWorkPhys + kWorkOutOff, true, false, true)) {
        klog("[RK3588-MALI] B3 failed to build AS1 page table\n");
        return false;
    }
    __asm__ volatile("dsb sy" ::: "memory");

    if (!enable_as(gpu, 1u, as1_l0_pa, mmu_va_bits(info.mmu_features))) {
        klog("[RK3588-MALI] B3 failed to enable AS1\n");
        return false;
    }

    /* Program CS0 & CSG0 and start them via GLB_DOORBELL(0). */
    nc_wr64(&cs0_in->ringbuf_base_lo, &cs0_in->ringbuf_base_hi, kGpuCs0RingVa);
    nc_wr32(&cs0_in->ringbuf_size, kGpuCs0RingBytes);
    nc_wr64(&cs0_in->ringbuf_input_lo, &cs0_in->ringbuf_input_hi, kMcuCs0InputVa);
    nc_wr64(&cs0_in->ringbuf_output_lo, &cs0_in->ringbuf_output_hi, kMcuCs0OutputVa);
    nc_wr32(&cs0_in->config, make_cs_config(0u, 1u));
    nc_wr32(&cs0_in->ack_irq_mask, 0xFFFFFFFFu);
    nc_wr32(&cs0_in->req, kCsStateStart | kCsIdleSyncWait | kCsIdleEmpty | kCsExtractEvent);

    const uint32_t core_count = popcount64(info.shader_present);
    nc_wr64(&csg0_in->allow_compute_lo, &csg0_in->allow_compute_hi, info.shader_present);
    nc_wr64(&csg0_in->allow_fragment_lo, &csg0_in->allow_fragment_hi, info.shader_present);
    nc_wr32(&csg0_in->allow_other, static_cast<uint32_t>(info.tiler_present & 0xFFFFFFFFULL));
    nc_wr32(&csg0_in->endpoint_req, make_csg_ep_req(core_count, core_count, 1u, 0u));
    nc_wr32(&csg0_in->config, 1u); /* AS1 */
    nc_wr64(&csg0_in->suspend_buf_lo, &csg0_in->suspend_buf_hi, kMcuCsg0SuspendVa);
    nc_wr64(&csg0_in->protm_suspend_buf_lo, &csg0_in->protm_suspend_buf_hi, 0ULL);
    nc_wr32(&csg0_in->ack_irq_mask, 0xFFFFFFFFu);
    nc_wr32(&csg0_in->doorbell_req, nc_rd32(&csg0_out->doorbell_ack) ^ 1u);

    const uint32_t csg0_ack0 = nc_rd32(&csg0_out->ack);
    const uint32_t csg0_req = kCsgStateStart | ((csg0_ack0 ^ kCsgEndpointConfig) & kCsgEndpointConfig);
    nc_wr32(&csg0_in->req, csg0_req);

    nc_wr32(&glb_in->doorbell_req, nc_rd32(&glb_out->doorbell_ack) ^ 1u);
    ring_glb_doorbell();

    auto *rb_in = reinterpret_cast<volatile RingbufInputIface *>(g_cs0_io.va);
    const auto *rb_out = reinterpret_cast<const volatile RingbufOutputIface *>(g_cs0_io.va + kMaliPageSize);

    bool csg_started = false;
    for (uint32_t i = 0u; i < 5000u; ++i) {
        const uint32_t g_ack = nc_rd32(&csg0_out->ack);
        const uint32_t s_ack = nc_rd32(&cs0_out->ack);
        if ((g_ack & kCsgStateMask) == kCsgStateStart && ((g_ack ^ csg0_req) & kCsgEndpointConfig) == 0u &&
            (s_ack & kCsStateMask) == kCsStateStart) {
            csg_started = true;
            break;
        }
        kpi_IODelay(100u);
    }
    if (!csg_started) {
        klog("[RK3588-MALI] B3 CSG0/CS0 start timeout!\n");
        log_cs_diag(gpu, csg0_out, cs0_out, rb_out);
        return false;
    }

    /* Emit Valhall v10 compute command stream into CS0 ringbuf. */
    const uint64_t fau_ptr = (kGpuDescVa + kDescFauOff) | (1ULL << 56); /* 1 x 64-bit FAU slot */
    const uint64_t cmds[] = {
        cs_req_resource(true, false, false, false),
        cs_set_sb_entry(0u, 0u),
        cs_move48(kSrSrt0, 0ULL),
        cs_move32(kSrFau0, static_cast<uint32_t>(fau_ptr & 0xFFFFFFFFULL)),
        cs_move32(kSrFau0 + 1u, static_cast<uint32_t>(fau_ptr >> 32)),
        cs_move48(kSrSpd0, kGpuDescVa + kDescSpdOff),
        cs_move48(kSrTsd0, kGpuDescVa + kDescTsdOff),
        cs_move32(kSrGlobalAttrOff, 0u),
        cs_move32(kSrWgSize, pack_wg_size(kB3TestWgX, 1u, 1u)),
        cs_move32(kSrJobOffX, 0u),
        cs_move32(kSrJobOffY, 0u),
        cs_move32(kSrJobOffZ, 0u),
        cs_move32(kSrJobSizeX, kB3TestJobsX),
        cs_move32(kSrJobSizeY, 1u),
        cs_move32(kSrJobSizeZ, 1u),
        cs_run_compute(1u, 0u), /* task_inc=1, axis=X -> signals EP scoreboard 0 */
        cs_move32(40u, 0u),     /* latest_flush_id = 0 -> unconditional flush */
        cs_flush_cache2(3u, 3u, 2u, 1u << 0, 40u, 1u), /* waits slot 0, signals slot 1 */
        cs_wait(1u << 1),
        cs_move48(42u, kGpuSyncVa),
        cs_move32(44u, 1u),
        cs_move32(45u, 0u),
        /* wait_mask == 0 executes synchronously; signal_slot must be 0 (Mesa cs_builder.h). */
        cs_sync_add64(0u, 0u, 44u, 42u, 0u),
    };
    const uint32_t cmd_bytes = static_cast<uint32_t>(sizeof(cmds));
    auto *ring_dst = reinterpret_cast<volatile uint64_t *>(g_work.va + kWorkRingOff);
    for (size_t i = 0u; i < sizeof(cmds) / sizeof(cmds[0]); ++i) ring_dst[i] = cmds[i];

    nc_wr64(&rb_in->insert_lo, &rb_in->insert_hi, cmd_bytes);
    g_doorbell1.wr32(0u, 1u);
    __asm__ volatile("dsb sy" ::: "memory");

    const auto *sync_lo = reinterpret_cast<const volatile uint32_t *>(g_work.va + kWorkSyncOff);
    uint32_t elapsed_us = 0u;
    bool done = false;
    for (uint32_t i = 0u; i < 5000u; ++i) {
        if (nc_rd32(sync_lo) == 1u) {
            done = true;
            elapsed_us = i * 100u;
            break;
        }
        kpi_IODelay(100u);
    }
    if (!done) {
        klog("[RK3588-MALI] B3 compute dispatch timeout!\n");
        log_cs_diag(gpu, csg0_out, cs0_out, rb_out);
        return false;
    }

    const auto *out_words = reinterpret_cast<const volatile uint32_t *>(g_work.va + kWorkOutOff);
    uint32_t matched = 0u;
    uint32_t first_bad_idx = 0xFFFFFFFFu;
    uint32_t first_bad_val = 0u;
    for (uint32_t tid = 0u; tid < kB3TestThreads; ++tid) {
        const uint32_t got = nc_rd32(&out_words[tid]);
        if (got == kB3TestMagicBase + tid) {
            ++matched;
        } else if (first_bad_idx == 0xFFFFFFFFu) {
            first_bad_idx = tid;
            first_bad_val = got;
        }
    }
    const uint32_t guard_word = nc_rd32(&out_words[kB3TestThreads]);
    const bool ok = (matched == kB3TestThreads) && (guard_word == 0u);
    info.compute_verified = ok;

    if (ok) {
        klog("[RK3588-MALI] COMPUTE SELF-TEST PASSED (B3)! %u/%u Valhall threads verified "
             "(0x%08x..0x%08x) extract=%u/%u ~%u us\n",
             matched, kB3TestThreads, nc_rd32(&out_words[0]), nc_rd32(&out_words[kB3TestThreads - 1u]),
             nc_rd32(&rb_out->extract_lo), cmd_bytes, elapsed_us);
    } else {
        klog("[RK3588-MALI] COMPUTE SELF-TEST MISMATCH (B3): %u/%u matched (first bad [%u]=0x%08x guard=0x%08x)\n",
             matched, kB3TestThreads, first_bad_idx, first_bad_val, guard_word);
        log_cs_diag(gpu, csg0_out, cs0_out, rb_out);
    }
    return ok;
}

} // namespace ravyn::rk3588_mali
