// SPDX-License-Identifier: MIT
/* Adversarial true-code host tests for Task BO: minimal BF fail-closed init guard
 * integrated into BK hardened adaptive pacing (without BD power probe).
 *
 * Compiles REAL submit_sync_cmd, enable_controller_and_create_ioq, enable_host_memory,
 * setup_host_memory, nvme_identify_and_smart, stop_controller_dma, quarantine_exposed_driver,
 * start_controller, and register_nvme from drivers/bcm2712/nvme_bcm2712.cpp.
 *
 * Verifies:
 *  1. Normal SMART OK + HMB enabled succeeds with zero Get/Set Features power/APST commands.
 *  2. Definite CQE rejection (matching CID, non-zero status, CFS=0) on optional SMART remains
 *     non-fatal across HMB enabled, HMB disabled (pi5_nvme_hmb_mb=0), and no-HMB (hmpre=0).
 *  3. SMART uncertain (timeout, stale/mismatched CID, CSTS.CFS=1, link-down 0xFFFFFFFF) fails
 *     closed across HMB enabled, HMB disabled, and no-HMB:
 *     - 0 subsequent admin commands (0 HMB Set Features, 0 power/APST commands).
 *     - 0 scratch_dma reuse/zeroing after SMART timeout (sentinel verified).
 *     - AN quarantine preserved (dma_exposed, dma_quarantined, 0 DMA frees, retry blocked).
 *     - Never publishes online=true or g_publish_deferred.
 *  4. SMART timeout with concurrent delayed DMA write to scratch_dma + late CQE (TSAN-clean).
 *  5. Belt-and-suspenders setup_host_memory() needs_reset guard on HMB-enabled, HMB-disabled,
 *     and no-HMB paths (0 admin commands, returns false).
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "device_memory.hpp"
#include "irq_wait.hpp"
#include "nvme_bcm2712.hpp"
#include "nvme_cpu_slayer.hpp"
#include "nvme_host_memory.hpp"
#include "nvme_io_slots.hpp"
#include "nvme_lowqd_spin.hpp"
#include "nvme_msix.hpp"
#include "nvme_smart.hpp"
#include "nvme_smart_uc.hpp"
#include "nvme_tail_chunk.hpp"
#include "quiesce_policy.hpp"
#include "rp1_msi.hpp"

namespace hmb = malum::nvme::hmb;
namespace msix = malum::nvme::msix;
namespace slots = malum::nvme::slots;
namespace lowqd = malum::nvme::lowqd;
namespace smart = malum::nvme::smart;
namespace tail = malum::nvme::tail;
namespace quiesce = malum::quiesce;
using malum::DeviceDone;
using malum::nvme::ControllerInfo;
using malum::nvme::decode_smart_log;
using malum::nvme::SmartHealth;
using malum::nvme::SmartRefreshPolicy;
using malum::nvme::temperature_c;
using IOReturn = int32_t;

namespace malum {
struct IOService {};
} // namespace malum
namespace malum::nvme::smart {
bool init_metaclass() noexcept {
    return true;
}
bool publish(malum::IOService *, uint64_t *, const Backend &) noexcept {
    return true;
}
} // namespace malum::nvme::smart

namespace {

using Clock = std::chrono::steady_clock;
std::atomic<int> g_failures{0};
const char *g_case = "";

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            g_failures.fetch_add(1, std::memory_order_relaxed);                                              \
        }                                                                                                    \
    } while (0)

uint64_t now_usec() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

struct IOLock {
    std::mutex m;
};
IOLock *kpi_IOLockAlloc() {
    return new IOLock();
}
void kpi_IOLockFree(IOLock *l) {
    delete l;
}
void kpi_IOLockLock(IOLock *l) {
    l->m.lock();
}
void kpi_IOLockUnlock(IOLock *l) {
    l->m.unlock();
}

std::atomic<int> g_live_drivers{0};
std::atomic<int> g_live_dma_regions{0};
std::atomic<int> g_total_dma_frees{0};

void *kpi_IOMallocData(size_t n) {
    void *p = std::calloc(1, n);
    if (n > 2048u) g_live_drivers.fetch_add(1, std::memory_order_relaxed);
    return p;
}
void kpi_IOFreeData(void *p, size_t n) {
    if (!p) return;
    if (n > 2048u) g_live_drivers.fetch_sub(1, std::memory_order_relaxed);
    std::free(p);
}

template <typename... A> void klog(const char *, A...) {}
void mem_copy(void *to, const void *from, size_t n) {
    std::memcpy(to, from, n);
}
void mem_zero(void *to, size_t n) {
    std::memset(to, 0, n);
}
uint8_t memory_attribute(const void *) {
    return 0x44u;
}

struct OSObject {};
using malum::IOService;
struct OSMetaClass {};
struct CustomMetaClass {
    bool init(const char *, const void *, uint32_t, void *) { return true; }
    const OSMetaClass *as_meta() const { return nullptr; }
};
int kpi_gMetaClass_IOService = 0;
int kpi_gMetaClass_IOBlockStorageDevice = 0;
uint64_t kpi_vtable_IOService[64]{};
uint64_t kpi_vtable_IOBlockStorageDevice[64]{};
namespace kpi {
constexpr size_t kVtableSlotsIOService = 64u;
constexpr size_t kVtableSlotsIOBlockStorageDevice = 64u;
constexpr size_t kSlotDtorD1 = 0u, kSlotDtorD0 = 1u, kSlotGetMetaClass = 2u;
constexpr size_t kSlotBlkDoEjectMedia = 3u, kSlotBlkDoFormatMedia = 4u, kSlotBlkDoGetFormatCapacities = 5u;
constexpr size_t kSlotBlkDoLockUnlockMedia = 6u, kSlotBlkDoSynchronizeCache = 7u,
                 kSlotBlkGetVendorString = 8u;
constexpr size_t kSlotBlkGetProductString = 9u, kSlotBlkGetRevisionString = 10u,
                 kSlotBlkGetAdditionalInfo = 11u;
constexpr size_t kSlotBlkReportBlockSize = 12u, kSlotBlkReportEjectability = 13u,
                 kSlotBlkReportLockability = 14u;
constexpr size_t kSlotBlkReportMaxValidBlock = 15u, kSlotBlkReportMediaState = 16u;
constexpr size_t kSlotBlkReportPollRequirements = 17u, kSlotBlkReportRemovability = 18u;
constexpr size_t kSlotBlkReportWriteProtection = 19u, kSlotBlkGetWriteCacheState = 20u;
constexpr size_t kSlotBlkSetWriteCacheState = 21u, kSlotBlkDoAsyncReadWrite = 22u;
constexpr size_t kSlotBlkDoSynchronize = 23u, kSlotBlkDoDiscard = 24u, kSlotBlkDoUnmap = 25u;
} // namespace kpi

void *meta_alloc_null = nullptr;
void dtor_noop() {}
void prov_getMetaClass() {}
void blk_getMetaClass() {}
void blk_doEjectMedia() {}
void blk_doFormatMedia() {}
void blk_doGetFormatCapacities() {}
void blk_doLockUnlockMedia() {}
void blk_doSynchronizeCache() {}
void blk_getVendor() {}
void blk_getProduct() {}
void blk_getRevision() {}
void blk_getInfo() {}
void blk_reportBlockSize() {}
void blk_reportEjectability() {}
void blk_reportLockability() {}
void blk_reportMaxValidBlock() {}
void blk_reportMediaState() {}
void blk_reportPollReqs() {}
void blk_reportRemovability() {}
void blk_reportWriteProtection() {}
void blk_getWriteCache() {}
void blk_setWriteCache() {}
void blk_doAsyncReadWrite() {}
void blk_doSynchronize() {}
void blk_doDiscard() {}
void blk_doUnmap() {}

uint64_t *clone_vtable(const uint64_t *, size_t n) {
    return static_cast<uint64_t *>(std::calloc(n, sizeof(uint64_t)));
}
template <typename F> void set_vslot(uint64_t *, size_t, F) {}
void install_vptr(IOService *, uint64_t *) {}
void *kpi_OSMetaClass_preModLoad(const char *) {
    return nullptr;
}
void kpi_OSMetaClass_postModLoad(void *) {}
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *) {}
void kpi_IOService_ctor(IOService *, const OSMetaClass *) {}
void kpi_IOBlockStorageDevice_ctor(IOService *, const OSMetaClass *) {}
bool kpi_IOService_init(IOService *, void *) {
    return true;
}
bool kpi_IOBlockStorageDevice_init(IOService *, void *) {
    return true;
}
void kpi_IORegistryEntry_setName(IOService *, const char *, void *) {}
void kpi_IORegistryEntry_setPropStr(IOService *, const char *, const char *) {}
void kpi_IORegistryEntry_setPropU64(IOService *, const char *, uint64_t, uint32_t) {}
void kpi_IORegistryEntry_setPropBool(IOService *, const char *, bool) {}
void kpi_IORegistryEntry_setPropObj(IOService *, const char *, OSObject *) {}
OSObject *kpi_OSDictionary_withCapacity(uint32_t) {
    return nullptr;
}
OSObject *kpi_OSBoolean_withBoolean(bool) {
    return nullptr;
}
void kpi_OSDictionary_setObject(OSObject *, const char *, OSObject *) {}
void kpi_OSObject_release(const OSObject *) {}

IOService g_resources_obj{};
IOService *kpi_IOService_getResourceService() {
    return &g_resources_obj;
}
bool kpi_IOService_attach(IOService *, IOService *) {
    return true;
}
void kpi_IOService_start(IOService *, IOService *) {}
void kpi_IOService_registerService(IOService *, uint32_t) {}

bool g_boot_hmb_override = false;
uint32_t g_boot_hmb_mb = 128u;

bool kpi_PE_parse_boot_argn(const char *name, void *out, int len) {
    if (std::strcmp(name, "pi5_nvme_hmb_mb") == 0 && g_boot_hmb_override && len == sizeof(uint32_t)) {
        *static_cast<uint32_t *>(out) = g_boot_hmb_mb;
        return true;
    }
    return false;
}
void publish_smart_props(IOService *, const SmartHealth &) noexcept {}

namespace bootdev {
enum class Transport { Nvme };
uint32_t pcie1_link_speed() {
    return 2u;
}
bool publish_before_root(Transport, bool, bool, const char *) {
    return true;
}
} // namespace bootdev

namespace storage::gpt {
struct Partitions {
    bool hasApfs = true;
    bool hasRoot = true;
};
} // namespace storage::gpt

namespace storage_props {
struct Props {
    const char *a, *b, *c, *d, *e, *f, *g;
    uint32_t h = 0, i = 0;
};
void publish(IOService *, Props) {}
} // namespace storage_props

constexpr int kIOReturnSuccess = 0, kIOReturnOffline = -1, kIOReturnIOError = -2;

struct KernelWait {
    bool init() { return true; }
    uint64_t now_us() const { return now_usec(); }
    void pause(uint64_t) const { std::this_thread::yield(); }
    static bool may_sleep() { return true; }
    int lock() { return 0; }
    void unlock(int) {}
    bool prepare(void *, uint32_t) { return false; }
    void block() {}
    void wake(void *) {}
};
using DeviceInterrupt = malum::InterruptWait<KernelWait>;

enum class CmdMode {
    kOk,
    kReject,         /* definite CQE completion: matching CID, non-zero status, CFS=0 */
    kRejectWithCfs,  /* CQE completion with CSTS.CFS=1 */
    kRejectLinkDown, /* CQE completion after PCIe link drop (CSTS=0xFFFFFFFF) */
    kTimeout,        /* no CQE -> submit_sync_cmd times out and sets needs_reset */
    kStaleCid,       /* CQE arrives with mismatched CID -> sets needs_reset */
    kTimeoutDelayed, /* no CQE in time; background thread writes scratch_dma + late CQE later */
};

struct MockHw {
    std::mutex m;
    bool link = true;
    bool bme_enabled = false;
    bool ready = false;
    bool cfs = false;
    uint32_t cc = 0u;
    uint64_t asq = 0u, acq = 0u;
    uint16_t admin_tail = 0u, admin_cq = 0u;
    uint8_t admin_phase = 1u;

    uint32_t hmpre_pages = 4096u;
    CmdMode smart_mode = CmdMode::kOk;

    uint32_t total_admin_cmds = 0u;
    uint32_t smart_cmds = 0u;
    uint32_t get_features_cmds = 0u;
    uint32_t power_apst_set_features_cmds = 0u;
    uint32_t hmb_cmds = 0u;
    uint64_t last_smart_prp1 = 0u;

    std::atomic<bool> delayed_write_ran{false};
    std::thread delayed_thread;

    void join_delayed() {
        if (delayed_thread.joinable()) delayed_thread.join();
    }
    ~MockHw() { join_delayed(); }
};
MockHw *g_hw = nullptr;

struct MmioRegion {
    bool mapped = false;
    bool map(uint64_t, size_t) {
        mapped = true;
        return true;
    }
    bool map_posted(uint64_t, size_t) {
        mapped = true;
        return true;
    }
    bool valid() const { return mapped; }
    uint32_t rd32(uint32_t off) const;
    void wr32(uint32_t off, uint32_t v) const;
};

namespace platform {
constexpr uint32_t kPcieMiscPcieStatus = 0x4068u;
constexpr uint64_t kPcie1RcBase = 0x10000000ULL;
constexpr uint64_t kPcie1MemBase = 0x20000000ULL;
void configure_bcm2712_inbound_dma(MmioRegion &) {}
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lock) : l(lock) { kpi_IOLockLock(l); }
    ~ScopedIoLock() { kpi_IOLockUnlock(l); }
};
struct UncachedDmaRegion {
    uint64_t phys = 0;
    uintptr_t uncached_va = 0;
    size_t size_bytes = 0;
    bool allocated = false;
    bool alloc_combined(size_t sz, size_t) {
        void *p = std::calloc(1, sz ? sz : 4096u);
        if (!p) return false;
        uncached_va = reinterpret_cast<uintptr_t>(p);
        phys = uncached_va;
        size_bytes = sz;
        allocated = true;
        g_live_dma_regions.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    void release() {
        if (!allocated) return;
        allocated = false;
        std::free(reinterpret_cast<void *>(uncached_va));
        uncached_va = 0;
        phys = 0;
        size_bytes = 0;
        g_live_dma_regions.fetch_sub(1, std::memory_order_relaxed);
        g_total_dma_frees.fetch_add(1, std::memory_order_relaxed);
    }
    bool valid() const { return allocated && uncached_va != 0u; }
    template <typename T> T *as() const { return reinterpret_cast<T *>(uncached_va); }
};
struct DeviceDmaRegion {
    uint64_t phys = 0;
    bool allocated = false;
    bool alloc(size_t, size_t) {
        phys = 0x80000000ULL;
        allocated = true;
        g_live_dma_regions.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    void release() {
        if (!allocated) return;
        allocated = false;
        phys = 0;
        g_live_dma_regions.fetch_sub(1, std::memory_order_relaxed);
        g_total_dma_frees.fetch_add(1, std::memory_order_relaxed);
    }
};
void dsb_ld() {
    std::atomic_thread_fence(std::memory_order_acquire);
}
void dsb_st() {
    std::atomic_thread_fence(std::memory_order_release);
}
void dsb_sy() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
uint64_t phys_to_bcm2712_dma(uint64_t pa) {
    return pa;
}
template <typename Pred> bool wait_us_until(uint64_t timeout_us, uint32_t, Pred &&pred) {
    const uint64_t cap = timeout_us > 12000ULL ? 12000ULL : timeout_us;
    const uint64_t start = now_usec();
    for (;;) {
        if (pred()) return true;
        if (now_usec() - start >= cap) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
}
} // namespace platform

namespace pcie {
struct LinkTuning {
    uint16_t mps_bytes = 256u, mrrs_bytes = 512u;
    bool ext_tag = false, aspm = false;
};
bool nvme_enabled(bool, uint32_t) {
    return true;
}
bool bring_up_pcie1(MmioRegion &, uint8_t) {
    return g_hw->link;
}
bool tune_pcie1_link(MmioRegion &, LinkTuning &) {
    return true;
}
uint32_t ep_rd32(MmioRegion &, uint16_t off) {
    std::lock_guard held(g_hw->m);
    if (off == 0x00u) return 0xA809144Du;
    if (off == 0x08u) return 0x01080200u;
    if (off == 0x04u) return g_hw->bme_enabled ? 0x00100006u : 0x00100002u;
    if (off == 0x10u) return 0x20000004u;
    return 0u;
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) {
    std::lock_guard held(g_hw->m);
    if (off == 0x04u) g_hw->bme_enabled = (v & 4u) != 0u;
}
} // namespace pcie

#include "nvme_init_types.inc"

struct NvmeDriver;
static NvmeDriver *g_nvme = nullptr;
static DeviceInterrupt g_irq{};
static CustomMetaClass g_prov_meta{};
static CustomMetaClass g_blk_meta{};
static uint64_t *g_prov_vptr = nullptr;
static uint64_t *g_blk_vptr = nullptr;
static void *g_prov_inst = nullptr;
static void *g_blk_inst = nullptr;
bool g_publish_deferred = false;
static SmartRefreshPolicy g_smart_policy{};

void wake_done_locked(NvmeDriver &) noexcept {}
void wake_offline_waiters_locked(NvmeDriver &) noexcept {}
void reset_tail_pace_locked(NvmeDriver &) noexcept {}
void drain_io(NvmeDriver &, uint64_t) noexcept {}
void reap_io_locked(NvmeDriver &) noexcept {}
bool sample_health_locked(NvmeDriver &, uint64_t, bool &) noexcept {
    return false;
}
storage::gpt::Partitions probe_nvme_partitions(NvmeDriver &) noexcept {
    return {};
}

#include "nvme_init.inc"

void post_admin_cqe_locked(MockHw &hw, uint16_t cid, uint16_t status, uint32_t dw0 = 0u) {
    auto *cq = reinterpret_cast<NvmeCqe *>(hw.acq);
    auto &e = cq[hw.admin_cq];
    e.cid = cid;
    e.dw0 = dw0;
    __atomic_store_n(&e.status, static_cast<uint16_t>((status << 1) | hw.admin_phase), __ATOMIC_RELEASE);
    if (++hw.admin_cq == kAdminQDepth) {
        hw.admin_cq = 0u;
        hw.admin_phase ^= 1u;
    }
}

uint32_t MmioRegion::rd32(uint32_t off) const {
    std::lock_guard held(g_hw->m);
    if (off == platform::kPcieMiscPcieStatus)
        return g_hw->link ? (kPcieStatusPhylinkup | kPcieStatusDlActive) : 0u;
    if (off == kPcieCapLinkStatusOff) return (3u | (1u << 4)) << 16;
    if (off == kRegCapLo) return (1u << 24) | 0x3Fu;
    if (off == kRegCapHi) return 0u;
    if (off == kRegVs) return 0x00010400u;
    if (off == kRegCc) return g_hw->cc;
    if (off == kRegCsts) {
        if (!g_hw->link) return 0xFFFFFFFFu;
        return (g_hw->ready ? 1u : 0u) | (g_hw->cfs ? (1u << 1) : 0u);
    }
    return 0u;
}

void MmioRegion::wr32(uint32_t off, uint32_t v) const {
    std::lock_guard held(g_hw->m);
    if (off == kRegCc) {
        g_hw->cc = v;
        if ((v & 1u) == 0u) {
            g_hw->ready = false;
            g_hw->admin_tail = g_hw->admin_cq = 0u;
            g_hw->admin_phase = 1u;
        } else {
            g_hw->admin_tail = g_hw->admin_cq = 0u;
            g_hw->admin_phase = 1u;
            g_hw->ready = true;
        }
    } else if (off == kRegAsqLo) {
        g_hw->asq = (g_hw->asq & ~0xFFFFFFFFULL) | v;
    } else if (off == kRegAsqHi) {
        g_hw->asq = (g_hw->asq & 0xFFFFFFFFULL) | (uint64_t(v) << 32);
    } else if (off == kRegAcqLo) {
        g_hw->acq = (g_hw->acq & ~0xFFFFFFFFULL) | v;
    } else if (off == kRegAcqHi) {
        g_hw->acq = (g_hw->acq & 0xFFFFFFFFULL) | (uint64_t(v) << 32);
    } else if (off == kRegDoorbellBase) {
        const auto &c = reinterpret_cast<NvmeSqe *>(g_hw->asq)[g_hw->admin_tail];
        g_hw->admin_tail = static_cast<uint16_t>((g_hw->admin_tail + 1u) % kAdminQDepth);
        ++g_hw->total_admin_cmds;

        if (c.opc == kAdminIdentify) {
            auto *buf = reinterpret_cast<uint8_t *>(c.prp1);
            std::memset(buf, 0, 4096u);
            if (c.cdw10 == 1u) {
                std::memcpy(buf + 24u, "TEST-NVME-BO", 12u);
                buf[77u] = 5u;
                buf[272u] = static_cast<uint8_t>(g_hw->hmpre_pages & 0xFFu);
                buf[273u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 8) & 0xFFu);
                buf[274u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 16) & 0xFFu);
                buf[275u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 24) & 0xFFu);
            } else {
                buf[2u] = 0x10u;
                buf[130u] = 12u;
                std::memset(buf + 32u, 0xA5, 64u);
            }
            post_admin_cqe_locked(*g_hw, c.cid, 0u);
        } else if (c.opc == kAdminGetLogPage) {
            ++g_hw->smart_cmds;
            g_hw->last_smart_prp1 = c.prp1;
            auto *buf = reinterpret_cast<uint8_t *>(c.prp1);
            if (g_hw->smart_mode == CmdMode::kOk) {
                std::memset(buf, 0x5Au, 512u);
                buf[0u] = 0u;
                post_admin_cqe_locked(*g_hw, c.cid, 0u);
            } else if (g_hw->smart_mode == CmdMode::kReject) {
                post_admin_cqe_locked(*g_hw, c.cid, 2u);
            } else if (g_hw->smart_mode == CmdMode::kRejectWithCfs) {
                g_hw->cfs = true;
                post_admin_cqe_locked(*g_hw, c.cid, 2u);
            } else if (g_hw->smart_mode == CmdMode::kRejectLinkDown) {
                g_hw->link = false;
                post_admin_cqe_locked(*g_hw, c.cid, 2u);
            } else if (g_hw->smart_mode == CmdMode::kStaleCid) {
                post_admin_cqe_locked(*g_hw, static_cast<uint16_t>(c.cid ^ 0x55u), 0u);
            } else if (g_hw->smart_mode == CmdMode::kTimeout) {
                std::memset(buf, 0xC3u, 256u);
            } else if (g_hw->smart_mode == CmdMode::kTimeoutDelayed) {
                const uint64_t prp1 = c.prp1;
                const uint16_t cid = c.cid;
                MockHw *hw_ptr = g_hw;
                g_hw->delayed_thread = std::thread([hw_ptr, prp1, cid]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    auto *dst = reinterpret_cast<uint8_t *>(prp1);
                    for (uint32_t i = 0u; i < 512u; ++i)
                        dst[i] = 0xE7u;
                    {
                        std::lock_guard held_inner(hw_ptr->m);
                        post_admin_cqe_locked(*hw_ptr, cid, 0u);
                    }
                    hw_ptr->delayed_write_ran.store(true, std::memory_order_release);
                });
            }
        } else if (c.opc == kAdminGetFeatures) {
            ++g_hw->get_features_cmds;
            post_admin_cqe_locked(*g_hw, c.cid, 0u);
        } else if (c.opc == kAdminSetFeatures && c.cdw10 == hmb::kFeatureId) {
            ++g_hw->hmb_cmds;
            post_admin_cqe_locked(*g_hw, c.cid, 0u);
        } else if (c.opc == kAdminSetFeatures) {
            const uint8_t fid = static_cast<uint8_t>(c.cdw10 & 0xFFu);
            if (fid == 0x02u || fid == 0x0Cu) ++g_hw->power_apst_set_features_cmds;
            post_admin_cqe_locked(*g_hw, c.cid, 0u);
        } else {
            post_admin_cqe_locked(*g_hw, c.cid, 0u);
        }
    }
}

void reset_globals(const char *name, MockHw &hw, bool hmb_override = false, uint32_t hmb_mb = 128u) {
    g_case = name;
    g_hw = &hw;
    g_nvme = nullptr;
    g_publish_deferred = false;
    g_boot_hmb_override = hmb_override;
    g_boot_hmb_mb = hmb_mb;
    g_live_drivers.store(0, std::memory_order_relaxed);
    g_live_dma_regions.store(0, std::memory_order_relaxed);
    g_total_dma_frees.store(0, std::memory_order_relaxed);
}

void check_quarantined_and_retry_blocked(MockHw &hw) {
    CHECK(g_nvme != nullptr);
    CHECK(!is_online());
    CHECK(g_nvme->dma_exposed);
    CHECK(g_nvme->dma_quarantined);
    CHECK(!g_publish_deferred);
    CHECK(g_total_dma_frees.load() == 0);
    CHECK(g_live_drivers.load() == 1);
    const uint32_t cmds_before = hw.total_admin_cmds;
    CHECK(!register_nvme());
    CHECK(hw.total_admin_cmds == cmds_before);
    CHECK(!is_online());
}

void test_normal_and_definite_smart_rejections() {
    /* 1. Normal SMART OK + HMB enabled: zero Get Features / non-HMB Set Features */
    {
        MockHw hw{};
        reset_globals("normal SMART OK + HMB", hw);
        CHECK(register_nvme());
        CHECK(is_online());
        CHECK(hw.smart_cmds == 1u);
        CHECK(hw.hmb_cmds == 1u);
        CHECK(hw.get_features_cmds == 0u);
        CHECK(hw.power_apst_set_features_cmds == 0u);
        CHECK(g_nvme->health.available);
        CHECK(!g_nvme->needs_reset);
    }
    /* 2. Definite CQE rejection on SMART (CFS=0, matching CID): non-fatal across all HMB modes */
    for (int hmb_cfg = 0; hmb_cfg < 3; ++hmb_cfg) {
        MockHw hw{};
        hw.smart_mode = CmdMode::kReject;
        if (hmb_cfg == 2) hw.hmpre_pages = 0u;
        const bool hmb_override = (hmb_cfg == 1);
        reset_globals("definite SMART rejection non-fatal", hw, hmb_override, 0u);
        CHECK(register_nvme());
        CHECK(is_online());
        CHECK(hw.smart_cmds == 1u);
        CHECK(hw.hmb_cmds == (hmb_cfg == 0 ? 1u : 0u));
        CHECK(hw.get_features_cmds == 0u);
        CHECK(hw.power_apst_set_features_cmds == 0u);
        CHECK(!g_nvme->health.available);
        CHECK(!g_nvme->needs_reset);
    }
}

void test_smart_uncertain_fails_closed() {
    const CmdMode modes[] = {
        CmdMode::kTimeout,
        CmdMode::kStaleCid,
        CmdMode::kRejectWithCfs,
        CmdMode::kRejectLinkDown,
    };
    for (CmdMode mode : modes) {
        for (int hmb_cfg = 0; hmb_cfg < 3; ++hmb_cfg) {
            MockHw hw{};
            hw.smart_mode = mode;
            if (hmb_cfg == 2) hw.hmpre_pages = 0u;
            const bool hmb_override = (hmb_cfg == 1);
            reset_globals("SMART uncertain fails closed", hw, hmb_override, 0u);
            CHECK(!register_nvme());
            CHECK(hw.smart_cmds == 1u);
            CHECK(hw.hmb_cmds == 0u);
            CHECK(hw.get_features_cmds == 0u);
            CHECK(hw.power_apst_set_features_cmds == 0u);
            if (mode == CmdMode::kTimeout) {
                const auto *buf = reinterpret_cast<const uint8_t *>(hw.last_smart_prp1);
                CHECK(buf != nullptr && buf[0] == 0xC3u && buf[255] == 0xC3u);
            }
            check_quarantined_and_retry_blocked(hw);
        }
    }
}

void test_smart_timeout_delayed_dma_write() {
    for (int hmb_cfg = 0; hmb_cfg < 3; ++hmb_cfg) {
        MockHw hw{};
        hw.smart_mode = CmdMode::kTimeoutDelayed;
        if (hmb_cfg == 2) hw.hmpre_pages = 0u;
        const bool hmb_override = (hmb_cfg == 1);
        reset_globals("SMART timeout delayed DMA write", hw, hmb_override, 0u);
        CHECK(!register_nvme());
        CHECK(hw.smart_cmds == 1u);
        CHECK(hw.hmb_cmds == 0u);
        CHECK(hw.get_features_cmds == 0u);
        CHECK(hw.power_apst_set_features_cmds == 0u);
        check_quarantined_and_retry_blocked(hw);
        hw.join_delayed();
        CHECK(hw.delayed_write_ran.load(std::memory_order_acquire));
        const auto *buf = reinterpret_cast<const uint8_t *>(hw.last_smart_prp1);
        CHECK(buf != nullptr && buf[0] == 0xE7u && buf[511] == 0xE7u);
    }
}

void test_setup_host_memory_needs_reset_guard() {
    for (int hmb_cfg = 0; hmb_cfg < 3; ++hmb_cfg) {
        MockHw hw{};
        const bool hmb_override = (hmb_cfg == 1);
        reset_globals("setup_host_memory rejects needs_reset", hw, hmb_override, 0u);
        NvmeDriver d{};
        d.info.hmpre_pages = (hmb_cfg == 2) ? 0u : 4096u;
        __atomic_store_n(&d.needs_reset, true, __ATOMIC_RELEASE);
        CHECK(!setup_host_memory(d));
        CHECK(hw.hmb_cmds == 0u);
        CHECK(hw.total_admin_cmds == 0u);
    }
}

} // namespace

int main() {
    test_normal_and_definite_smart_rejections();
    test_smart_uncertain_fails_closed();
    test_smart_timeout_delayed_dma_write();
    test_setup_host_memory_needs_reset_guard();
    if (g_failures.load() != 0) {
        std::fprintf(stderr, "nvme_bf_smart_gate: %d failure(s)\n", g_failures.load());
        return 1;
    }
    std::printf("nvme_bf_smart_gate: OK\n");
    return 0;
}
