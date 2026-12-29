/* Radxa ROCK 5B (RK3588) ARM Mali-G610 Milestone B3/B4a: AS1 VM + CSG0/CS0 ring + Valhall Compute.
 *
 * Sets up GPU address space AS1, binds CSG0 + CS0 over CSF_DOORBELL(1), verifies a Mesa-26.3.2
 * assembled Valhall Gen 10 compute shader across 4 workgroups x 16 threads (64 threads) at boot,
 * and exposes live AS1 page-table edit + CS0 circular ring submission helpers for userspace B4a.
 */

#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_fw_proto.hpp"
#include "rk3588_mali_proto.hpp"
#include "rk3588_mali_uapi.h"
#include "vma2_kpi.hpp"

namespace malum::rk3588_mali {

/* Shared AS0/MCU helpers from rk3588_mali_fw.cpp. */
bool map_as0_range(const MmioRegion &gpu, uint64_t va, uint64_t pa, uint32_t bytes, bool wr, bool ex,
                   bool nc) noexcept;
bool enable_as(const MmioRegion &gpu, uint32_t as, uint64_t l0_pa, uint32_t va_bits) noexcept;
bool flush_as_pt(const MmioRegion &gpu, uint32_t as) noexcept;
void ring_glb_doorbell() noexcept;
uint8_t *fw_shared_va(uint32_t &out_size) noexcept;

namespace {

inline constexpr uint32_t kIOMapWriteThruCache = 0x00000200u;
inline constexpr uint32_t kMaxPtChunks = 512u;   /* Up to 512 x 16 KiB = 2048 x 4 KiB extra LPAE tables (~4 GiB VA) */
inline constexpr uint32_t kMaxPtTables = (kMaliAs1PtBytes / kMaliPageSize) + kMaxPtChunks * 4u;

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

struct PtTableEntry {
    uint64_t pa;
    uint64_t *va;
    bool cached;
};

struct As1PtPool {
    uint8_t *low_va = nullptr;
    uint64_t low_pa = 0ULL;
    uint32_t low_max = 0u;
    uint32_t low_used = 0u;

    IOBufferMemoryDescriptor **chunks = nullptr;
    uint32_t chunk_count = 0u;
    uint8_t *chunk_va = nullptr;
    uint64_t chunk_pa = 0ULL;
    uint32_t chunk_sub = 4u; /* 4 x 4 KiB Mali tables per 16 KiB host page */

    PtTableEntry *tables = nullptr;
    uint32_t table_count = 0u;

    bool init(uint8_t *va_base, uint64_t pa_base, uint32_t max_low_pages) noexcept {
        low_va = va_base;
        low_pa = pa_base;
        low_max = max_low_pages;
        low_used = 0u;
        chunk_count = 0u;
        chunk_va = nullptr;
        chunk_pa = 0ULL;
        chunk_sub = 4u;
        table_count = 0u;
        if (!chunks) chunks = static_cast<IOBufferMemoryDescriptor **>(kpi_IOMallocData(sizeof(*chunks) * kMaxPtChunks));
        if (!tables) tables = static_cast<PtTableEntry *>(kpi_IOMallocData(sizeof(*tables) * kMaxPtTables));
        if (!chunks || !tables) return false;
        mem_zero(chunks, sizeof(*chunks) * kMaxPtChunks);
        mem_zero(tables, sizeof(*tables) * kMaxPtTables);
        return true;
    }

    void destroy() noexcept {
        if (chunks) {
            for (uint32_t i = 0u; i < chunk_count; ++i) {
                if (!chunks[i]) continue;
                auto *md = reinterpret_cast<IOMemoryDescriptor *>(chunks[i]);
                kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
                kpi_OSObject_release(reinterpret_cast<const OSObject *>(chunks[i]));
                chunks[i] = nullptr;
            }
            kpi_IOFreeData(chunks, sizeof(*chunks) * kMaxPtChunks);
            chunks = nullptr;
        }
        if (tables) {
            kpi_IOFreeData(tables, sizeof(*tables) * kMaxPtTables);
            tables = nullptr;
        }
        low_va = nullptr;
        low_pa = 0ULL;
        low_max = 0u;
        low_used = 0u;
        chunk_count = 0u;
        chunk_va = nullptr;
        chunk_pa = 0ULL;
        chunk_sub = 4u;
        table_count = 0u;
    }

    uint64_t *alloc_table(uint64_t &out_pa, bool &out_cached) noexcept {
        if (table_count >= kMaxPtTables) return nullptr;
        uint64_t *tbl = nullptr;
        if (low_used < low_max) {
            const uint32_t idx = low_used++;
            out_pa = low_pa + static_cast<uint64_t>(idx) * kMaliPageSize;
            tbl = reinterpret_cast<uint64_t *>(low_va + static_cast<size_t>(idx) * kMaliPageSize);
            out_cached = false;
        } else {
            if (chunk_sub >= 4u) {
                if (chunk_count >= kMaxPtChunks) return nullptr;
                auto *bmd = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
                if (!bmd) return nullptr;
                auto *md = reinterpret_cast<IOMemoryDescriptor *>(bmd);
                if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) {
                    kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
                    return nullptr;
                }
                IOByteCount seg_len = 0u;
                const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &seg_len, 0u);
                void *kv = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd);
                if (!pa || !kv || seg_len < kHostPageSize || (pa & (kHostPageSize - 1u)) != 0ULL) {
                    kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
                    kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
                    return nullptr;
                }
                chunks[chunk_count++] = bmd;
                chunk_va = static_cast<uint8_t *>(kv);
                chunk_pa = pa;
                chunk_sub = 0u;
            }
            const uint32_t sub = chunk_sub++;
            out_pa = chunk_pa + static_cast<uint64_t>(sub) * kMaliPageSize;
            tbl = reinterpret_cast<uint64_t *>(chunk_va + static_cast<size_t>(sub) * kMaliPageSize);
            out_cached = true;
        }
        for (uint32_t i = 0u; i < 512u; ++i) tbl[i] = 0ULL;
        if (out_cached) cpu_cache_clean_inv(tbl, kMaliPageSize);
        tables[table_count++] = {out_pa, tbl, out_cached};
        return tbl;
    }

    bool find_table(uint64_t pa, uint64_t *&out_va, bool &out_cached) const noexcept {
        if (pa >= low_pa && pa < low_pa + static_cast<uint64_t>(low_used) * kMaliPageSize) {
            const uint64_t off = pa - low_pa;
            if ((off & (kMaliPageSize - 1u)) != 0ULL) return false;
            out_va = reinterpret_cast<uint64_t *>(low_va + static_cast<size_t>(off));
            out_cached = false;
            return true;
        }
        for (uint32_t i = low_used; i < table_count; ++i) {
            if (tables[i].pa == pa) {
                out_va = tables[i].va;
                out_cached = tables[i].cached;
                return true;
            }
        }
        return false;
    }

    static void store_pte(uint64_t *slot, uint64_t val, bool cached) noexcept {
        *slot = val;
        if (cached) cpu_cache_clean_inv(slot, sizeof(uint64_t));
    }

    bool map_page_4k(uint64_t *l0, bool l0_cached, uint64_t va, uint64_t pa, bool wr, bool ex, bool nc) noexcept {
        uint64_t *tbl = l0;
        bool tbl_cached = l0_cached;
        for (uint32_t lvl = 0u; lvl < 3u; ++lvl) {
            const uint32_t idx = lpae_level_index(va, lvl);
            const uint64_t entry = tbl[idx];
            if ((entry & 0x3ULL) != 0x3ULL) {
                uint64_t next_pa = 0ULL;
                bool next_cached = false;
                uint64_t *next_tbl = alloc_table(next_pa, next_cached);
                if (!next_tbl) return false;
                store_pte(&tbl[idx], lpae_table_desc(next_pa), tbl_cached);
                tbl = next_tbl;
                tbl_cached = next_cached;
            } else {
                uint64_t *next_tbl = nullptr;
                bool next_cached = false;
                if (!find_table(entry & 0x0000FFFFFFFFF000ULL, next_tbl, next_cached)) return false;
                tbl = next_tbl;
                tbl_cached = next_cached;
            }
        }
        store_pte(&tbl[lpae_level_index(va, 3u)], lpae_page_desc(pa, wr, ex, nc), tbl_cached);
        return true;
    }

    void unmap_page_4k(uint64_t *l0, bool l0_cached, uint64_t va) noexcept {
        uint64_t *tbl = l0;
        bool tbl_cached = l0_cached;
        for (uint32_t lvl = 0u; lvl < 3u; ++lvl) {
            const uint32_t idx = lpae_level_index(va, lvl);
            const uint64_t entry = tbl[idx];
            if ((entry & 0x3ULL) != 0x3ULL) return;
            uint64_t *next_tbl = nullptr;
            bool next_cached = false;
            if (!find_table(entry & 0x0000FFFFFFFFF000ULL, next_tbl, next_cached)) return;
            tbl = next_tbl;
            tbl_cached = next_cached;
        }
        store_pte(&tbl[lpae_level_index(va, 3u)], 0ULL, tbl_cached);
    }
};

PhysMapping g_as1_pt_mem{};
PhysMapping g_csg0_suspend{};
PhysMapping g_cs0_io{};
PhysMapping g_work{};
MmioRegion g_doorbell1{};

inline constexpr uint32_t kMaxClientAs = 128u;

struct ClientAsEntry {
    bool used;
    uintptr_t owner;
    As1PtPool pool;
    uint64_t *l0_va;
    uint64_t l0_pa;
    bool l0_cached;
};

As1PtPool g_as1_pool{};
uint64_t *g_as1_l0 = nullptr;
uint64_t g_as1_l0_pa = 0ULL;
bool g_as1_l0_cached = false;
uint32_t g_as1_va_bits = 48u;
uint64_t g_active_as1_l0_pa = 0ULL;
uint32_t g_as1_pt_dirty = 0u;
ClientAsEntry *g_client_as = nullptr;
MmioRegion g_gpu_mmio{};
volatile GlbInputIface *g_glb_in = nullptr;
const volatile GlbOutputIface *g_glb_out = nullptr;
volatile CsgInputIface *g_csg0_in = nullptr;
const volatile CsgOutputIface *g_csg0_out = nullptr;
volatile CsInputIface *g_cs0_in = nullptr;
const volatile CsOutputIface *g_cs0_out = nullptr;
volatile RingbufInputIface *g_rb_in = nullptr;
const volatile RingbufOutputIface *g_rb_out = nullptr;
uint64_t g_shader_present = 0ULL;
uint64_t g_tiler_present = 0ULL;
IOLock *g_cs0_lock = nullptr;
uint64_t g_ring_insert = 0ULL;
uint64_t g_sync_seq = 0ULL;
uint64_t g_submit_count = 0ULL;
uint64_t g_fault_count = 0ULL;
bool g_csf_ready = false;

inline uint32_t nc_rd32(const volatile uint32_t *p) noexcept {
    const uint32_t v = *p;
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

inline uint64_t nc_rd64(const volatile uint32_t *lo, const volatile uint32_t *hi) noexcept {
    const uint32_t l = *lo;
    const uint32_t h = *hi;
    __asm__ volatile("dsb ld" ::: "memory");
    return static_cast<uint64_t>(l) | (static_cast<uint64_t>(h) << 32);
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
    const uint64_t cmd_ptr = nc_rd64(&cs_out->status_cmd_ptr_lo, &cs_out->status_cmd_ptr_hi);
    klog("[RK3588-MALI] CSF diag: csg_ack=0x%x csg_st=0x%x cs_ack=0x%x cmd_ptr=0x%llx blk=0x%x "
         "fault=0x%x fatal=0x%x ext=%llu ins=%llu act=%u mmu_raw=0x%x as1_fst=0x%x as1_fa=0x%llx\n",
         nc_rd32(&csg_out->ack), nc_rd32(&csg_out->status_state), nc_rd32(&cs_out->ack),
         static_cast<unsigned long long>(cmd_ptr), nc_rd32(&cs_out->status_blocked_reason),
         nc_rd32(&cs_out->fault), nc_rd32(&cs_out->fatal),
         static_cast<unsigned long long>(nc_rd64(&rb_out->extract_lo, &rb_out->extract_hi)),
         static_cast<unsigned long long>(g_ring_insert), nc_rd32(&rb_out->active),
         gpu.rd32(kMmuIntRawstat), gpu.rd32(mmu_as_reg(1u, kAsFaultstatus)),
         static_cast<unsigned long long>(as1_fa));
}

void write_ring_qword(uint64_t byte_pos, uint64_t insn) noexcept {
    const uint32_t off = static_cast<uint32_t>(byte_pos & (kGpuCs0RingBytes - 1u));
    auto *slot = reinterpret_cast<volatile uint64_t *>(g_work.va + kWorkRingOff + off);
    *slot = insn;
}

uint64_t now_us() noexcept {
    uint64_t ns = 0ULL;
    kpi_absolutetime_to_nanoseconds(kpi_mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

bool wait_sync_seq_locked(uint64_t target_seq, uint32_t timeout_us, uint32_t &out_elapsed_us) noexcept {
    const auto *sync_lo = reinterpret_cast<const volatile uint32_t *>(g_work.va + kWorkSyncOff);
    const auto *sync_hi = sync_lo + 1;
    const uint64_t t0 = now_us();
    uint32_t waited_fallback = 0u;
    for (;;) {
        if (nc_rd64(sync_lo, sync_hi) >= target_seq) {
            const uint64_t dt = now_us() - t0;
            out_elapsed_us = (dt <= 0xFFFFFFFFULL) ? static_cast<uint32_t>(dt) : 0xFFFFFFFFu;
            return true;
        }
        /* Fail fast if hardware reported an AS1 page fault (bit 1) or CS0 fatal error so recovery runs immediately.
         * Note: on Mali-G610 (arch 10.8) silicon, enable_as(0/1) sets MMU_INT_RAWSTAT bits 16/17 (0x30000) with
         * AS1_FAULTSTATUS=0, so bits 16..31 must NOT be treated as an AS1 fault trigger. */
        if ((g_gpu_mmio.rd32(kMmuIntRawstat) & (1u << 1)) != 0u ||
            (g_cs0_out && nc_rd32(&g_cs0_out->fatal) != 0u)) {
            const uint64_t dt = now_us() - t0;
            out_elapsed_us = (dt <= 0xFFFFFFFFULL) ? static_cast<uint32_t>(dt) : 0xFFFFFFFFu;
            return false;
        }
        const uint64_t dt = now_us() - t0;
        if (dt >= timeout_us || waited_fallback >= timeout_us) {
            out_elapsed_us = timeout_us;
            return false;
        }
        kpi_IODelay(20u);
        waited_fallback += 20u;
    }
}

bool flush_gpu_caches_locked() noexcept {
    g_gpu_mmio.wr32(kGpuIntClear, kGpuIrqCleanCachesCompleted);
    g_gpu_mmio.wr32(kGpuCmd, kGpuCmdCleanInvCaches);
    for (uint32_t i = 0u; i < 10000u; ++i) {
        if ((g_gpu_mmio.rd32(kGpuIntRawstat) & kGpuIrqCleanCachesCompleted) != 0u) return true;
        kpi_IODelay(10u);
    }
    return false;
}

bool wait_as1_idle_locked() noexcept {
    for (uint32_t i = 0u; i < 10000u; ++i) {
        if ((g_gpu_mmio.rd32(mmu_as_reg(1u, kAsStatus)) & kAsStatusActive) == 0u) return true;
        kpi_IODelay(10u);
    }
    return false;
}

/* Recover CS0/CSG0/AS1 after an AS1 MMU fault or CS0 timeout without stalling other GPU clients.
 * Caller holds g_cs0_lock. Follows Panthor (GPL-2.0 or MIT) fault recovery: unmap AS1 + GPU
 * L2/LSC cache flush so stalled transactions abort, terminate CSG0, clear AS1 fault IRQ,
 * reprogram AS1 + cache flush, reset CS0 ring pointers, and restart CS0+CSG0 cleanly. */
bool recover_cs0_after_fault_locked() noexcept {
    if (!g_gpu_mmio.valid() || !g_glb_in || !g_glb_out || !g_csg0_in || !g_csg0_out || !g_cs0_in || !g_cs0_out ||
        !g_rb_in || !g_rb_out || !g_as1_l0_pa) {
        return false;
    }

    /* 1. Unmap AS1 (ADRMODE_UNMAPPED=1) + UPDATE + L2/LSC cache flush so stalled cores unblock. */
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsTranstabLo), 0u);
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsTranstabHi), 0u);
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsMemattrLo), 0u);
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsMemattrHi), 0u);
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsTranscfgLo), 1u /* ADRMODE_UNMAPPED */);
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsTranscfgHi), 0u);
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsCommand), kAsCmdUpdate);
    const bool unmap_ok = wait_as1_idle_locked();
    const bool flush1_ok = flush_gpu_caches_locked();

    /* 2. Terminate CSG0 while preserving non-state request toggle bits, then stop CS0. */
    nc_wr32(&g_csg0_in->req, nc_rd32(&g_csg0_in->req) & ~kCsgStateMask /* CSG_STATE_TERMINATE */);
    nc_wr32(&g_glb_in->doorbell_req, nc_rd32(&g_glb_out->doorbell_ack) ^ 1u);
    __asm__ volatile("dsb sy" ::: "memory");
    ring_glb_doorbell();

    bool terminated = false;
    for (uint32_t i = 0u; i < 5000u; ++i) {
        if ((nc_rd32(&g_csg0_out->ack) & kCsgStateMask) == 0u) {
            terminated = true;
            break;
        }
        kpi_IODelay(100u);
    }
    nc_wr32(&g_cs0_in->req, nc_rd32(&g_cs0_in->req) & ~kCsStateMask /* CS_STATE_STOP */);

    /* 3. Clear AS1 fault IRQ after terminate, then reprogram boot AS1 + flush GPU caches. */
    g_gpu_mmio.wr32(kMmuIntClear, (1u << 1) | (1u << 17));
    const uint64_t transcfg = make_as_transcfg_aarch64_4k(g_as1_va_bits, false);
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsTranstabLo), static_cast<uint32_t>(g_as1_l0_pa & 0xFFFFFFFFULL));
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsTranstabHi), static_cast<uint32_t>(g_as1_l0_pa >> 32));
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsMemattrLo), static_cast<uint32_t>(kAsMemattrNonCoherent & 0xFFFFFFFFULL));
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsMemattrHi), static_cast<uint32_t>(kAsMemattrNonCoherent >> 32));
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsTranscfgLo), static_cast<uint32_t>(transcfg & 0xFFFFFFFFULL));
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsTranscfgHi), static_cast<uint32_t>(transcfg >> 32));
    g_gpu_mmio.wr32(mmu_as_reg(1u, kAsCommand), kAsCmdUpdate);
    const bool as1_ok = wait_as1_idle_locked();
    const bool flush2_ok = as1_ok && flush_gpu_caches_locked();
    if (!as1_ok || !flush2_ok) {
        klog("[RK3588-MALI] CS0 fault recovery failed (unmap=%u f1=%u term=%u as1=%u f2=%u)\n", unmap_ok ? 1u : 0u,
             flush1_ok ? 1u : 0u, terminated ? 1u : 0u, as1_ok ? 1u : 0u, flush2_ok ? 1u : 0u);
        return false;
    }
    g_active_as1_l0_pa = g_as1_l0_pa;
    __atomic_store_n(&g_as1_pt_dirty, 0u, __ATOMIC_RELEASE);

    /* 3. Reset CS0 ring pointers and sync counter baseline, then restart CS0 + CSG0. */
    g_ring_insert = 0ULL;
    nc_wr64(&g_rb_in->insert_lo, &g_rb_in->insert_hi, 0ULL);
    nc_wr64(&g_rb_in->extract_lo, &g_rb_in->extract_hi, 0ULL);

    nc_wr64(&g_cs0_in->ringbuf_base_lo, &g_cs0_in->ringbuf_base_hi, kGpuCs0RingVa);
    nc_wr32(&g_cs0_in->ringbuf_size, kGpuCs0RingBytes);
    nc_wr64(&g_cs0_in->ringbuf_input_lo, &g_cs0_in->ringbuf_input_hi, kMcuCs0InputVa);
    nc_wr64(&g_cs0_in->ringbuf_output_lo, &g_cs0_in->ringbuf_output_hi, kMcuCs0OutputVa);
    nc_wr32(&g_cs0_in->config, make_cs_config(0u, 1u));
    nc_wr32(&g_cs0_in->ack_irq_mask, 0xFFFFFFFFu);
    nc_wr32(&g_cs0_in->req, kCsStateStart | kCsIdleSyncWait | kCsIdleEmpty | kCsExtractEvent);

    const uint32_t core_count = popcount64(g_shader_present);
    nc_wr64(&g_csg0_in->allow_compute_lo, &g_csg0_in->allow_compute_hi, g_shader_present);
    nc_wr64(&g_csg0_in->allow_fragment_lo, &g_csg0_in->allow_fragment_hi, g_shader_present);
    nc_wr32(&g_csg0_in->allow_other, static_cast<uint32_t>(g_tiler_present & 0xFFFFFFFFULL));
    nc_wr32(&g_csg0_in->endpoint_req, make_csg_ep_req(core_count, core_count, 1u, 0u));
    nc_wr32(&g_csg0_in->config, 1u);
    nc_wr64(&g_csg0_in->suspend_buf_lo, &g_csg0_in->suspend_buf_hi, kMcuCsg0SuspendVa);
    nc_wr64(&g_csg0_in->protm_suspend_buf_lo, &g_csg0_in->protm_suspend_buf_hi, 0ULL);
    nc_wr32(&g_csg0_in->ack_irq_mask, 0xFFFFFFFFu);
    nc_wr32(&g_csg0_in->doorbell_req, nc_rd32(&g_csg0_out->doorbell_ack) ^ 1u);

    const uint32_t csg0_ack0 = nc_rd32(&g_csg0_out->ack);
    const uint32_t csg0_req = kCsgStateStart | ((csg0_ack0 ^ kCsgEndpointConfig) & kCsgEndpointConfig);
    nc_wr32(&g_csg0_in->req, csg0_req);
    nc_wr32(&g_glb_in->doorbell_req, nc_rd32(&g_glb_out->doorbell_ack) ^ 1u);
    ring_glb_doorbell();

    bool restarted = false;
    for (uint32_t i = 0u; i < 3000u; ++i) {
        const uint32_t g_ack = nc_rd32(&g_csg0_out->ack);
        const uint32_t s_ack = nc_rd32(&g_cs0_out->ack);
        if ((g_ack & kCsgStateMask) == kCsgStateStart && ((g_ack ^ csg0_req) & kCsgEndpointConfig) == 0u &&
            (s_ack & kCsStateMask) == kCsStateStart) {
            restarted = true;
            break;
        }
        kpi_IODelay(100u);
    }
    klog("[RK3588-MALI] CS0/AS1 fault recovery %s (term=%u restarted=%u)\n", restarted ? "OK" : "FAILED",
         terminated ? 1u : 0u, restarted ? 1u : 0u);
    return restarted;
}

ClientAsEntry *find_client_as(uintptr_t owner) noexcept {
    if (!g_client_as || !owner) return nullptr;
    for (uint32_t i = 0u; i < kMaxClientAs; ++i) {
        if (g_client_as[i].used && g_client_as[i].owner == owner) return &g_client_as[i];
    }
    return nullptr;
}

ClientAsEntry *ensure_client_as(uintptr_t owner) noexcept {
    if (!owner) return nullptr;
    if (!g_client_as) {
        auto *arr = static_cast<ClientAsEntry *>(kpi_IOMallocData(sizeof(ClientAsEntry) * kMaxClientAs));
        if (!arr) return nullptr;
        mem_zero(arr, sizeof(ClientAsEntry) * kMaxClientAs);
        g_client_as = arr;
    }
    if (auto *existing = find_client_as(owner)) return existing;
    for (uint32_t i = 0u; i < kMaxClientAs; ++i) {
        if (g_client_as[i].used) continue;
        auto &e = g_client_as[i];
        mem_zero(&e, sizeof(e));
        if (!e.pool.init(nullptr, 0ULL, 0u)) {
            e.pool.destroy();
            return nullptr;
        }
        e.l0_va = e.pool.alloc_table(e.l0_pa, e.l0_cached);
        if (!e.l0_va ||
            !e.pool.map_page_4k(e.l0_va, e.l0_cached, kGpuCs0RingVa, kMaliWorkPhys + kWorkRingOff, true, false, true) ||
            !e.pool.map_page_4k(e.l0_va, e.l0_cached, kGpuSyncVa, kMaliWorkPhys + kWorkSyncOff, true, false, true)) {
            e.pool.destroy();
            mem_zero(&e, sizeof(e));
            return nullptr;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        e.owner = owner;
        e.used = true;
        return &e;
    }
    return nullptr;
}

} // namespace

bool csf_ready() noexcept { return g_csf_ready; }
uint64_t csf_submit_count() noexcept { return __atomic_load_n(&g_submit_count, __ATOMIC_RELAXED); }
uint64_t csf_fault_count() noexcept { return __atomic_load_n(&g_fault_count, __ATOMIC_RELAXED); }

void drain_cs0() noexcept {
    if (!g_cs0_lock) return;
    kpi_IOLockLock(g_cs0_lock);
    kpi_IOLockUnlock(g_cs0_lock);
}

/* Per-client AS1 LPAE page table operations (caller holds g_vm_lock; never acquires g_cs0_lock). */
bool as1_client_map_page_4k(uintptr_t owner, uint64_t va, uint64_t pa, bool wr, bool ex, bool nc) noexcept {
    if ((va & (kMaliPageSize - 1u)) != 0ULL || (pa & (kMaliPageSize - 1u)) != 0ULL) return false;
    auto *c = ensure_client_as(owner);
    if (!c) return false;
    const bool ok = c->pool.map_page_4k(c->l0_va, c->l0_cached, va, pa, wr, ex, nc);
    if (ok) __atomic_store_n(&g_as1_pt_dirty, 1u, __ATOMIC_RELEASE);
    return ok;
}

void as1_client_unmap_page_4k(uintptr_t owner, uint64_t va) noexcept {
    if ((va & (kMaliPageSize - 1u)) != 0ULL) return;
    auto *c = find_client_as(owner);
    if (!c) return;
    c->pool.unmap_page_4k(c->l0_va, c->l0_cached, va);
    __atomic_store_n(&g_as1_pt_dirty, 1u, __ATOMIC_RELEASE);
}

uint64_t as1_client_l0_pa(uintptr_t owner) noexcept {
    auto *c = ensure_client_as(owner);
    return c ? c->l0_pa : 0ULL;
}

/* Detaches the client's AS slot under g_vm_lock and returns an opaque handle to destroy after unlock. */
void *as1_client_detach_locked(uintptr_t owner, uint64_t &out_l0_pa) noexcept {
    out_l0_pa = 0ULL;
    auto *c = find_client_as(owner);
    if (!c) return nullptr;
    auto *detached = static_cast<ClientAsEntry *>(kpi_IOMallocData(sizeof(ClientAsEntry)));
    if (!detached) return nullptr;
    *detached = *c;
    out_l0_pa = detached->l0_pa;
    mem_zero(c, sizeof(*c));
    return detached;
}

/* Must be called OUTSIDE g_vm_lock: switches hardware AS1 away if needed, then frees PT memory. */
void as1_client_destroy_detached(void *opaque, uint64_t l0_pa) noexcept {
    if (!opaque) return;
    if (g_cs0_lock) kpi_IOLockLock(g_cs0_lock);
    if (g_gpu_mmio.valid() && l0_pa != 0ULL && g_active_as1_l0_pa == l0_pa && g_as1_l0_pa != 0ULL) {
        if (enable_as(g_gpu_mmio, 1u, g_as1_l0_pa, g_as1_va_bits)) {
            g_active_as1_l0_pa = g_as1_l0_pa;
        }
    }
    if (g_cs0_lock) kpi_IOLockUnlock(g_cs0_lock);

    auto *detached = static_cast<ClientAsEntry *>(opaque);
    detached->pool.destroy();
    kpi_IOFreeData(detached, sizeof(ClientAsEntry));
}

/* Lock order: callers in rk3588_mali_vm.cpp must NOT hold g_vm_lock across submit_cs0_commands(). */
bool submit_cs0_commands(uint64_t client_l0_pa, const uint64_t *cmds, uint32_t cmd_count, uint32_t timeout_us,
                         uint64_t &out_seqno, uint32_t &out_elapsed_us) noexcept {
    if (!g_csf_ready || !g_cs0_lock || !g_gpu_mmio.valid() || !client_l0_pa || !cmds || cmd_count == 0u ||
        cmd_count > MALUM_MALI_MAX_SUBMIT_CMDS) {
        return false;
    }
    if (timeout_us == 0u || timeout_us > MALUM_MALI_MAX_TIMEOUT_US) timeout_us = 1000000u;

    kpi_IOLockLock(g_cs0_lock);

    /* Atomically switch hardware AS1 page table to this client's isolated LPAE root (or flush TLB). */
    __asm__ volatile("dsb sy" ::: "memory");
    if (client_l0_pa != g_active_as1_l0_pa) {
        if (!enable_as(g_gpu_mmio, 1u, client_l0_pa, g_as1_va_bits)) {
            if (g_cs0_lock) kpi_IOLockUnlock(g_cs0_lock);
            return false;
        }
        g_active_as1_l0_pa = client_l0_pa;
        __atomic_store_n(&g_as1_pt_dirty, 0u, __ATOMIC_RELEASE);
    } else if (__atomic_exchange_n(&g_as1_pt_dirty, 0u, __ATOMIC_ACQ_REL) != 0u) {
        if (!flush_as_pt(g_gpu_mmio, 1u)) {
            if (g_cs0_lock) kpi_IOLockUnlock(g_cs0_lock);
            return false;
        }
    }

    /* Epilogue drains all 8 Valhall v10 scoreboards (CS_MAX_SB_COUNT=8), flushes L2/LSC, and
     * increments kGpuSyncVa synchronously (wait_mask=0 -> signal_slot=0). */
    const uint64_t epilogue[8] = {
        cs_wait(0x00FFu),
        cs_move32(40u, 0u),
        cs_flush_cache2(3u, 3u, 2u, 0u, 40u, 1u),
        cs_wait(1u << 1),
        cs_move48(42u, kGpuSyncVa),
        cs_move32(44u, 1u),
        cs_move32(45u, 0u),
        cs_sync_add64(0u, 0u, 44u, 42u, 0u),
    };

    const uint32_t raw_insns = cmd_count + 8u;
    const uint32_t padded_insns = (raw_insns + 7u) & ~7u; /* 64-byte cache-line multiple */
    const uint32_t total_bytes = padded_insns * 8u;

    uint64_t pos = g_ring_insert;
    for (uint32_t i = 0u; i < cmd_count; ++i) {
        write_ring_qword(pos, cmds[i]);
        pos += 8u;
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        write_ring_qword(pos, epilogue[i]);
        pos += 8u;
    }
    for (uint32_t i = raw_insns; i < padded_insns; ++i) {
        write_ring_qword(pos, 0ULL); /* CSF NOP */
        pos += 8u;
    }

    g_gpu_mmio.wr32(kMmuIntClear, (1u << 1) | (1u << 17));
    const uint64_t target_seq = g_sync_seq + 1ULL;
    const uint64_t next_insert = g_ring_insert + total_bytes;

    __asm__ volatile("dsb st" ::: "memory");
    const uint64_t cur_ext = nc_rd64(&g_rb_out->extract_lo, &g_rb_out->extract_hi);
    nc_wr64(&g_rb_in->extract_lo, &g_rb_in->extract_hi, cur_ext);
    nc_wr64(&g_rb_in->insert_lo, &g_rb_in->insert_hi, next_insert);
    g_ring_insert = next_insert;
    g_doorbell1.wr32(0u, 1u);
    __asm__ volatile("dsb sy" ::: "memory");

    uint32_t elapsed_us = 0u;
    const bool ok = wait_sync_seq_locked(target_seq, timeout_us, elapsed_us);
    if (ok) {
        g_sync_seq = target_seq;
        __atomic_add_fetch(&g_submit_count, 1ULL, __ATOMIC_RELAXED);
        out_seqno = target_seq;
        out_elapsed_us = elapsed_us;
    } else {
        __atomic_add_fetch(&g_fault_count, 1ULL, __ATOMIC_RELAXED);
        klog("[RK3588-MALI] CS0 submit timeout/fault (seq=%llu, cmds=%u, timeout=%uus)\n",
             static_cast<unsigned long long>(target_seq), cmd_count, timeout_us);
        log_cs_diag(g_gpu_mmio, g_csg0_out, g_cs0_out, g_rb_out);
        if (!recover_cs0_after_fault_locked()) {
            g_csf_ready = false;
        }
    }

    if (g_cs0_lock) kpi_IOLockUnlock(g_cs0_lock);
    return ok;
}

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
    if (!g_as1_pt_mem.init(kMaliAs1PtPhys, kMaliAs1PtBytes) ||
        !g_csg0_suspend.init(kMaliCsg0SuspendPhys, susp_aligned) ||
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

    /* Build kernel boot AS1 4-level LPAE page table and enable AS1 for B3 self-test. */
    if (!g_as1_pool.init(g_as1_pt_mem.va, g_as1_pt_mem.pa, kMaliAs1PtBytes / kMaliPageSize)) return false;
    uint64_t as1_l0_pa = 0ULL;
    g_as1_l0 = g_as1_pool.alloc_table(as1_l0_pa, g_as1_l0_cached);
    if (!g_as1_l0) return false;
    g_as1_l0_pa = as1_l0_pa;
    g_as1_va_bits = mmu_va_bits(info.mmu_features);
    if (!g_as1_pool.map_page_4k(g_as1_l0, g_as1_l0_cached, kGpuCs0RingVa, kMaliWorkPhys + kWorkRingOff, true, false,
                                true) ||
        !g_as1_pool.map_page_4k(g_as1_l0, g_as1_l0_cached, kGpuSyncVa, kMaliWorkPhys + kWorkSyncOff, true, false,
                                true) ||
        !g_as1_pool.map_page_4k(g_as1_l0, g_as1_l0_cached, kGpuShaderVa, kMaliWorkPhys + kWorkShaderOff, false, true,
                                false) ||
        !g_as1_pool.map_page_4k(g_as1_l0, g_as1_l0_cached, kGpuDescVa, kMaliWorkPhys + kWorkDescOff, true, false,
                                true) ||
        !g_as1_pool.map_page_4k(g_as1_l0, g_as1_l0_cached, kGpuOutVa, kMaliWorkPhys + kWorkOutOff, true, false, true)) {
        klog("[RK3588-MALI] B3 failed to build AS1 page table\n");
        return false;
    }
    __asm__ volatile("dsb sy" ::: "memory");

    if (!enable_as(gpu, 1u, as1_l0_pa, g_as1_va_bits)) {
        klog("[RK3588-MALI] B3 failed to enable AS1\n");
        return false;
    }
    g_active_as1_l0_pa = as1_l0_pa;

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

    /* Persist live CS0 state by value so g_gpu_mmio outlives rk3588_mali::bring_up(). */
    g_gpu_mmio = gpu;
    g_glb_in = glb_in;
    g_glb_out = glb_out;
    g_csg0_in = csg0_in;
    g_csg0_out = csg0_out;
    g_cs0_in = cs0_in;
    g_cs0_out = cs0_out;
    g_rb_in = rb_in;
    g_rb_out = rb_out;
    g_shader_present = info.shader_present;
    g_tiler_present = info.tiler_present;
    if (!g_cs0_lock) g_cs0_lock = kpi_IOLockAlloc();
    if (!g_cs0_lock) return false;
    g_ring_insert = 0ULL;
    g_sync_seq = 0ULL;
    g_csf_ready = true;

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
        cs_run_compute(1u, 0u),
    };

    uint64_t seqno = 0ULL;
    uint32_t elapsed_us = 0u;
    if (!submit_cs0_commands(g_as1_l0_pa, cmds, static_cast<uint32_t>(sizeof(cmds) / sizeof(cmds[0])), 500000u, seqno,
                             elapsed_us)) {
        g_csf_ready = false;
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
    if (!ok) g_csf_ready = false;

    if (ok) {
        klog("[RK3588-MALI] COMPUTE SELF-TEST PASSED (B3)! %u/%u Valhall threads verified "
             "(0x%08x..0x%08x) extract=%llu/%llu ~%u us\n",
             matched, kB3TestThreads, nc_rd32(&out_words[0]), nc_rd32(&out_words[kB3TestThreads - 1u]),
             static_cast<unsigned long long>(nc_rd64(&rb_out->extract_lo, &rb_out->extract_hi)),
             static_cast<unsigned long long>(g_ring_insert), elapsed_us);
    } else {
        klog("[RK3588-MALI] COMPUTE SELF-TEST MISMATCH (B3): %u/%u matched (first bad [%u]=0x%08x guard=0x%08x)\n",
             matched, kB3TestThreads, first_bad_idx, first_bad_val, guard_word);
        log_cs_diag(gpu, csg0_out, cs0_out, rb_out);
    }
    return ok;
}

} // namespace malum::rk3588_mali
