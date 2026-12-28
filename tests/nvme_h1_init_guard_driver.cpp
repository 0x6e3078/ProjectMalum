// SPDX-License-Identifier: MIT
/* Adversarial true-code host tests for Task BN: fail-closed W36b H1 init and recovery guards
 * on uncertain SMART, APST (FID 0x0C), PS0 (FID 0x02), and HMB (FID 0x0D) admin completions.
 *
 * Compiles REAL submit_sync_cmd, enable_controller_and_create_ioq, enable_host_memory,
 * setup_host_memory, configure_power_management, recover_host_memory_locked,
 * nvme_identify_and_smart, stop_controller_dma, quarantine_exposed_driver,
 * start_controller, and register_nvme from drivers/bcm2712/nvme_bcm2712.cpp.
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
#include "nvme_frontier_opt.hpp"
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
void publish_smart_props(IOService *, const SmartHealth &) noexcept {}

bool g_boot_apst_keep_default = false;
bool g_boot_hmb_override = false;
uint32_t g_boot_hmb_mb = 64u;
bool g_fail_hmb_list_alloc = false;
bool g_fail_hmb_chunk_alloc = false;
bool g_cfs_on_hmb_alloc = false;
bool g_all_ones_on_hmb_alloc = false;

bool kpi_PE_parse_boot_argn(const char *name, void *out, int len) {
    if (std::strcmp(name, "malum_nvme_apst") == 0 && len == static_cast<int>(sizeof(uint32_t))) {
        if (!g_boot_apst_keep_default) return false;
        const uint32_t v = 1u;
        std::memcpy(out, &v, sizeof(v));
        return true;
    }
    if (g_boot_hmb_override && std::strcmp(name, "malum_nvme_hmb_mb") == 0 &&
        len == static_cast<int>(sizeof(uint32_t))) {
        std::memcpy(out, &g_boot_hmb_mb, sizeof(g_boot_hmb_mb));
        return true;
    }
    return false;
}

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

namespace smart_stub {
bool init_metaclass() {
    return true;
}
} // namespace smart_stub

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

enum class CmdMode : uint8_t {
    kOk = 0,
    kReject,         /* Matching CID, status != 0, CFS = 0 (definitive CQE rejection) */
    kRejectWithCfs,  /* Matching CID, status != 0, CSTS.CFS = 1 */
    kRejectAllOnes,  /* Matching CID, status != 0, CSTS = 0xFFFFFFFFu (link down) */
    kStaleCid,       /* Wrong CID in CQE -> needs_reset = true */
    kTimeout,        /* No CQE -> timeout -> needs_reset = true */
    kTimeoutDelayed, /* No CQE in time; background thread writes DMA + posts late CQE */
};

struct MockHw {
    std::mutex m;
    bool link = true;
    bool cfs = false;
    bool csts_all_ones = false;
    bool bme_enabled = false;
    uint32_t cc = 0u;
    bool ready = false;
    uint64_t asq = 0u, acq = 0u;
    uint16_t admin_tail = 0u, admin_cq = 0u;
    uint8_t admin_phase = 1u;

    bool apsta = true;
    uint8_t npss = 4u;
    uint32_t hmpre_pages = 16u; /* 64 KiB HMB for fast host alloc */
    uint32_t hmmin_pages = 4u;

    CmdMode smart_mode = CmdMode::kOk;
    CmdMode apst_mode = CmdMode::kOk;
    CmdMode ps0_mode = CmdMode::kOk;
    CmdMode hmb_mode = CmdMode::kOk;
    CmdMode hmb_mr1_mode = CmdMode::kOk;
    CmdMode hmb_mr0_mode = CmdMode::kOk;

    uint32_t total_admin_cmds = 0u;
    uint32_t cc_en_zero_writes = 0u;
    uint32_t cc_en_one_writes = 0u;
    uint32_t smart_cmds = 0u;
    uint32_t apst_cmds = 0u;
    uint32_t ps0_cmds = 0u;
    uint32_t hmb_cmds = 0u;
    uint32_t hmb_mr1_cmds = 0u;
    uint32_t hmb_mr0_cmds = 0u;
    uint64_t last_smart_prp1 = 0u;

    std::atomic<bool> delayed_write_ran{false};
    std::thread delayed_thread;

    ~MockHw() {
        if (delayed_thread.joinable()) delayed_thread.join();
    }
};
MockHw *g_hw = nullptr;

struct MmioRegion {
    bool mapped = false;
    uint32_t base_off = 0u;
    bool map(uint64_t, size_t) {
        mapped = true;
        base_off = 0u;
        return true;
    }
    bool map_posted(uint64_t, size_t) {
        mapped = true;
        base_off = 0x1000u;
        return true;
    }
    bool valid() const { return mapped; }
    uint32_t rd32(uint32_t off) const;
    void wr32(uint32_t off, uint32_t v) const;
    void wr32_posted(uint32_t off, uint32_t v) const { wr32(base_off + off, v); }
};

namespace platform {
constexpr uint32_t kPcieMiscPcieStatus = 0x4068u;
constexpr uint64_t kPcie1RcBase = 0x10000000ULL;
constexpr uint64_t kPcie1MemBase = 0x1800000000ULL;

struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lock) : l(lock) {
        if (l) kpi_IOLockLock(l);
    }
    ~ScopedIoLock() {
        if (l) kpi_IOLockUnlock(l);
    }
};

struct UncachedDmaRegion {
    bool allocated = false;
    void *buf = nullptr;
    size_t size_bytes = 0u;
    uintptr_t uncached_va = 0u;
    uint64_t phys = 0u;
    bool valid() const { return allocated; }
    bool alloc_combined(size_t n, size_t) {
        if (g_fail_hmb_list_alloc && n == 4096u && g_live_dma_regions.load(std::memory_order_relaxed) >= 6) {
            if (g_cfs_on_hmb_alloc && g_hw) {
                std::lock_guard held(g_hw->m);
                g_hw->cfs = true;
            }
            if (g_all_ones_on_hmb_alloc && g_hw) {
                std::lock_guard held(g_hw->m);
                g_hw->csts_all_ones = true;
            }
            return false;
        }
        buf = std::calloc(1, n);
        if (!buf) return false;
        size_bytes = n;
        uncached_va = reinterpret_cast<uintptr_t>(buf);
        phys = reinterpret_cast<uint64_t>(buf);
        allocated = true;
        g_live_dma_regions.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    void release() {
        if (!allocated) return;
        allocated = false;
        g_live_dma_regions.fetch_sub(1, std::memory_order_relaxed);
        g_total_dma_frees.fetch_add(1, std::memory_order_relaxed);
        std::free(buf);
        buf = nullptr;
        uncached_va = 0u;
        phys = 0u;
        size_bytes = 0u;
    }
    template <typename T> T *as() const { return reinterpret_cast<T *>(buf); }
};

struct DeviceDmaRegion {
    bool allocated = false;
    void *buf = nullptr;
    size_t sz = 0u;
    uint64_t phys = 0u;
    bool alloc(size_t n, size_t) {
        if (g_fail_hmb_chunk_alloc) {
            if (g_cfs_on_hmb_alloc && g_hw) {
                std::lock_guard held(g_hw->m);
                g_hw->cfs = true;
            }
            if (g_all_ones_on_hmb_alloc && g_hw) {
                std::lock_guard held(g_hw->m);
                g_hw->csts_all_ones = true;
            }
            return false;
        }
        buf = std::calloc(1, n);
        if (!buf) return false;
        sz = n;
        phys = reinterpret_cast<uint64_t>(buf);
        allocated = true;
        g_live_dma_regions.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    void release() {
        if (!allocated) return;
        allocated = false;
        g_live_dma_regions.fetch_sub(1, std::memory_order_relaxed);
        g_total_dma_frees.fetch_add(1, std::memory_order_relaxed);
        std::free(buf);
        buf = nullptr;
        phys = 0u;
        sz = 0u;
    }
    void zero_and_clean() {
        if (buf && sz) std::memset(buf, 0, sz);
    }
    template <typename T> T *as() const { return reinterpret_cast<T *>(buf); }
};

uint64_t phys_to_bcm2712_dma(uint64_t pa) {
    return pa;
}
void configure_bcm2712_inbound_dma(MmioRegion &) {}
void dsb_st() {
    std::atomic_thread_fence(std::memory_order_release);
}
void dsb_ld() {
    std::atomic_thread_fence(std::memory_order_acquire);
}
void dsb_sy() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

template <typename Pred> bool wait_us_until(uint64_t timeout_us, uint64_t, Pred &&pred) {
    /* Cap host test timeout to 10ms so timeout/delayed-DMA tests remain fast and deterministic. */
    const uint64_t host_limit = timeout_us > 10000ULL ? 10000ULL : timeout_us;
    const uint64_t start = now_usec();
    while (true) {
        if (pred()) return true;
        if (now_usec() - start >= host_limit) return false;
        std::this_thread::yield();
    }
}
} // namespace platform

namespace pcie {
struct LinkTuning {
    uint16_t mps_bytes = 256u;
    uint16_t mrrs_bytes = 512u;
    bool ext_tag = false;
    uint8_t aspm = 0u;
};
bool nvme_enabled(bool, uint32_t) {
    return true;
}
bool bring_up_pcie1(MmioRegion &, uint8_t) {
    return true;
}
bool tune_pcie1_link(MmioRegion &, LinkTuning &, uint16_t = 0u) {
    return true;
}
uint32_t ep_rd32(MmioRegion &, uint16_t off) {
    std::lock_guard held(g_hw->m);
    if (!g_hw->link) return 0xFFFFFFFFu;
    if (off == 0x00u) return 0xA809144Du;
    if (off == 0x08u) return 0x01080200u;
    if (off == 0x04u) return g_hw->bme_enabled ? 0x00000006u : 0x00000002u;
    if (off == 0x10u) return 0x00000004u;
    if (off == 0x14u) return 0x00000018u;
    return 0u;
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) {
    std::lock_guard held(g_hw->m);
    if (off == 0x04u) g_hw->bme_enabled = (v & 0x0004u) != 0u;
}
} // namespace pcie

namespace rp1_msi {
bool register_pcie1_handler(void (*)(void *), void *, uint64_t *, uint32_t *) {
    return false;
}
} // namespace rp1_msi

void nvme_irq_handler(void *) noexcept {}
void sync_nvme_vptr_cache() noexcept {}
void register_nvme_block_device(struct NvmeDriver *) noexcept {}

#include "nvme_init_types.inc"

NvmeDriver *g_nvme = nullptr;
bool g_publish_deferred = false;
SmartRefreshPolicy g_smart_policy{};
DeviceInterrupt g_irq{};
CustomMetaClass g_prov_meta{};
CustomMetaClass g_blk_meta{};
uint64_t *g_prov_vptr = nullptr;
uint64_t *g_blk_vptr = nullptr;
void *g_prov_inst = nullptr;
void *g_blk_inst = nullptr;

void wake_done_locked(NvmeDriver &) noexcept {}
void wake_offline_waiters_locked(NvmeDriver &) noexcept {}
void reap_io_locked(NvmeDriver &) noexcept {}
void drain_io(NvmeDriver &, uint64_t) noexcept {}
bool sample_health_locked(NvmeDriver &, uint64_t, bool &) noexcept {
    return false;
}
storage::gpt::Partitions probe_nvme_partitions(NvmeDriver &) noexcept {
    return {};
}
void publish_nvme_device() noexcept {}
void probe_and_publish_nvme(NvmeDriver &) noexcept {}

void post_admin_cqe_locked(MockHw &hw, uint16_t cid, uint16_t status_code, uint32_t dw0 = 0u) {
    auto *cq = reinterpret_cast<NvmeCqe *>(hw.acq);
    auto &e = cq[hw.admin_cq];
    e.dw0 = dw0;
    e.dw1 = 0u;
    e.sq_head = hw.admin_tail;
    e.sq_id = 0u;
    e.cid = cid;
    const uint16_t st = static_cast<uint16_t>((status_code << 1) | (hw.admin_phase & 1u));
    __atomic_store_n(&e.status, st, __ATOMIC_RELEASE);
    hw.admin_cq = static_cast<uint16_t>((hw.admin_cq + 1u) % kAdminQDepth);
    if (hw.admin_cq == 0u) hw.admin_phase ^= 1u;
}

uint32_t MmioRegion::rd32(uint32_t off) const {
    std::lock_guard held(g_hw->m);
    if (off == platform::kPcieMiscPcieStatus)
        return g_hw->link ? (kPcieStatusPhylinkup | kPcieStatusDlActive) : 0u;
    if (off == kPcieCapLinkStatusOff) return (3u | (1u << 4)) << 16;
    if (off == kRegCapLo) return (1u << 24) | 0x3FFu;
    if (off == kRegCapHi) return 0u;
    if (off == kRegVs) return 0x00010400u;
    if (off == kRegCc) return g_hw->cc;
    if (off == kRegCsts) {
        if (!g_hw->link || g_hw->csts_all_ones) return 0xFFFFFFFFu;
        uint32_t v = g_hw->ready ? 1u : 0u;
        if (g_hw->cfs) v |= (1u << 1);
        return v;
    }
    return 0u;
}

void MmioRegion::wr32(uint32_t off, uint32_t v) const {
    std::lock_guard held(g_hw->m);
    if (off == kRegCc) {
        g_hw->cc = v;
        if ((v & 1u) == 0u) {
            ++g_hw->cc_en_zero_writes;
            g_hw->ready = false;
            g_hw->admin_tail = g_hw->admin_cq = 0u;
            g_hw->admin_phase = 1u;
        } else {
            ++g_hw->cc_en_one_writes;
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

        auto complete_mode = [&](CmdMode mode, uint64_t dma_ptr = 0u, size_t dma_len = 0u) {
            if (mode == CmdMode::kOk) {
                post_admin_cqe_locked(*g_hw, c.cid, 0u);
            } else if (mode == CmdMode::kReject) {
                post_admin_cqe_locked(*g_hw, c.cid, 2u);
            } else if (mode == CmdMode::kRejectWithCfs) {
                g_hw->cfs = true;
                post_admin_cqe_locked(*g_hw, c.cid, 2u);
            } else if (mode == CmdMode::kRejectAllOnes) {
                g_hw->csts_all_ones = true;
                post_admin_cqe_locked(*g_hw, c.cid, 2u);
            } else if (mode == CmdMode::kStaleCid) {
                post_admin_cqe_locked(*g_hw, static_cast<uint16_t>(c.cid ^ 0x55u), 0u);
            } else if (mode == CmdMode::kTimeoutDelayed) {
                const uint16_t cid = c.cid;
                MockHw *hw_ptr = g_hw;
                g_hw->delayed_thread = std::thread([hw_ptr, dma_ptr, dma_len, cid]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    if (dma_ptr && dma_len) {
                        auto *dst = reinterpret_cast<uint8_t *>(dma_ptr);
                        for (size_t i = 0u; i < dma_len; ++i)
                            dst[i] = 0xE7u;
                    }
                    {
                        std::lock_guard held_inner(hw_ptr->m);
                        post_admin_cqe_locked(*hw_ptr, cid, 0u);
                    }
                    hw_ptr->delayed_write_ran.store(true, std::memory_order_release);
                });
            }
            /* kTimeout: omit CQE */
        };

        if (c.opc == kAdminIdentify) {
            auto *buf = reinterpret_cast<uint8_t *>(c.prp1);
            std::memset(buf, 0, 4096u);
            if (c.cdw10 == 1u) {
                std::memcpy(buf + 24u, "TEST-NVME-BN", 12u);
                buf[77u] = 5u;
                buf[263u] = g_hw->npss;
                buf[265u] = g_hw->apsta ? 1u : 0u;
                buf[272u] = static_cast<uint8_t>(g_hw->hmpre_pages & 0xFFu);
                buf[273u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 8) & 0xFFu);
                buf[274u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 16) & 0xFFu);
                buf[275u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 24) & 0xFFu);
                buf[276u] = static_cast<uint8_t>(g_hw->hmmin_pages & 0xFFu);
                buf[277u] = static_cast<uint8_t>((g_hw->hmmin_pages >> 8) & 0xFFu);
                buf[336u] = 16u; /* HMMINDS=0, HMMAXD=16 */
            } else {
                buf[2u] = 0x10u; /* total_blocks = 1048576 */
                buf[130u] = 12u; /* lbads = 12 (4096 B) */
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
            } else if (g_hw->smart_mode == CmdMode::kTimeout) {
                std::memset(buf, 0xC3u, 256u);
            } else {
                complete_mode(g_hw->smart_mode, c.prp1, 512u);
            }
        } else if (c.opc == kAdminSetFeatures && c.cdw10 == kFeatApst) {
            ++g_hw->apst_cmds;
            complete_mode(g_hw->apst_mode);
        } else if (c.opc == kAdminSetFeatures && c.cdw10 == kFeatPowerManagement) {
            ++g_hw->ps0_cmds;
            complete_mode(g_hw->ps0_mode);
        } else if (c.opc == kAdminSetFeatures && c.cdw10 == hmb::kFeatureId) {
            ++g_hw->hmb_cmds;
            const bool mr = (c.cdw11 & hmb::kReturn) != 0u;
            uint64_t chunk_dma = 0u;
            const uint64_t list_addr =
                static_cast<uint64_t>(c.cdw13) | (static_cast<uint64_t>(c.cdw14) << 32);
            if (list_addr && c.cdw15 > 0u) {
                const auto *entries = reinterpret_cast<const hmb::Entry *>(list_addr);
                chunk_dma = entries[0].address;
            }
            if (mr) {
                ++g_hw->hmb_mr1_cmds;
                complete_mode(g_hw->hmb_mr1_mode, chunk_dma, 4096u);
            } else if (g_hw->hmb_mr1_cmds > 0u) {
                ++g_hw->hmb_mr0_cmds;
                complete_mode(g_hw->hmb_mr0_mode, chunk_dma, 4096u);
            } else {
                complete_mode(g_hw->hmb_mode, chunk_dma, 4096u);
            }
        } else {
            post_admin_cqe_locked(*g_hw, c.cid, 0u);
        }
    }
}

void reset_tail_pace_locked(NvmeDriver &) noexcept {}

#include "nvme_init.inc"

void reset_globals(const char *name, MockHw &hw, bool apst_keep_default = false, bool hmb_override = false,
                   uint32_t hmb_mb = 64u) {
    g_case = name;
    g_hw = &hw;
    g_nvme = nullptr;
    g_publish_deferred = false;
    g_boot_apst_keep_default = apst_keep_default;
    g_boot_hmb_override = hmb_override;
    g_boot_hmb_mb = hmb_mb;
    g_fail_hmb_list_alloc = false;
    g_fail_hmb_chunk_alloc = false;
    g_cfs_on_hmb_alloc = false;
    g_all_ones_on_hmb_alloc = false;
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

void test_definitive_rejections_nonfatal() {
    /* 1. Healthy baseline: SMART + APST + PS0 + HMB all succeed */
    {
        MockHw hw{};
        reset_globals("healthy baseline", hw);
        CHECK(register_nvme());
        CHECK(is_online());
        CHECK(hw.smart_cmds == 1u && hw.apst_cmds == 1u && hw.ps0_cmds == 1u && hw.hmb_cmds == 1u);
        CHECK(g_nvme->apst_disabled);
        CHECK(g_nvme->info.hmb_bytes > 0ULL);
    }
    /* 2. Definitive CQE rejections on SMART + APST + PS0 + HMB (CFS=0, matching CID): non-fatal, HMB freed */
    {
        MockHw hw{};
        hw.smart_mode = CmdMode::kReject;
        hw.apst_mode = CmdMode::kReject;
        hw.ps0_mode = CmdMode::kReject;
        hw.hmb_mode = CmdMode::kReject;
        reset_globals("definitive rejections SMART+APST+PS0+HMB", hw);
        CHECK(register_nvme());
        CHECK(is_online());
        CHECK(!g_nvme->needs_reset);
        CHECK(!g_nvme->health.available);
        CHECK(!g_nvme->apst_disabled);
        CHECK(g_nvme->info.hmb_bytes == 0ULL);
        CHECK(!g_nvme->hmb.list.allocated && g_nvme->hmb.count == 0u);
        CHECK(g_total_dma_frees.load() >= 2);
    }
    /* 3. Definitive rejections with apst_keep_default=1 and absent HMB (hmpre_pages=0) */
    {
        MockHw hw{};
        hw.hmpre_pages = 0u;
        hw.smart_mode = CmdMode::kReject;
        reset_globals("definitive SMART rejection with keep-default + absent HMB", hw, true);
        CHECK(register_nvme());
        CHECK(is_online());
        CHECK(hw.apst_cmds == 0u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
    }
    /* 4. HMB allocation failure when healthy: non-fatal, unexposed list released */
    {
        MockHw hw{};
        reset_globals("HMB chunk alloc failure healthy", hw);
        g_fail_hmb_chunk_alloc = true;
        CHECK(register_nvme());
        CHECK(is_online());
        CHECK(hw.hmb_cmds == 0u);
        CHECK(!g_nvme->hmb.list.allocated && g_nvme->info.hmb_bytes == 0ULL);
        CHECK(g_total_dma_frees.load() == 1); /* only unexposed h.list freed */
    }
}

void test_uncertain_smart_fails_closed() {
    const CmdMode modes[] = {CmdMode::kTimeout, CmdMode::kStaleCid, CmdMode::kRejectWithCfs,
                             CmdMode::kRejectAllOnes};
    for (CmdMode mode : modes) {
        /* 1. HMB enabled */
        {
            MockHw hw{};
            hw.smart_mode = mode;
            reset_globals("uncertain SMART with HMB", hw);
            CHECK(!register_nvme());
            CHECK(hw.smart_cmds == 1u && hw.apst_cmds == 0u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }
        /* 2. apst_keep_default=1 + absent HMB (hmpre_pages=0): must NOT publish online */
        {
            MockHw hw{};
            hw.hmpre_pages = 0u;
            hw.smart_mode = mode;
            reset_globals("uncertain SMART with keep-default + absent HMB", hw, true);
            CHECK(!register_nvme());
            CHECK(hw.smart_cmds == 1u && hw.apst_cmds == 0u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }
        /* 3. HMB disabled via boot-arg (malum_nvme_hmb_mb=0) */
        {
            MockHw hw{};
            hw.smart_mode = mode;
            reset_globals("uncertain SMART with HMB cap=0", hw, false, true, 0u);
            CHECK(!register_nvme());
            CHECK(hw.smart_cmds == 1u && hw.apst_cmds == 0u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }
    }
}

void test_uncertain_apst_and_ps0_fail_closed() {
    const CmdMode modes[] = {CmdMode::kTimeout, CmdMode::kStaleCid, CmdMode::kRejectWithCfs,
                             CmdMode::kRejectAllOnes};
    for (CmdMode mode : modes) {
        /* APST uncertain -> must NOT issue PS0 or HMB, even with absent HMB */
        {
            MockHw hw{};
            hw.hmpre_pages = 0u;
            hw.apst_mode = mode;
            reset_globals("uncertain APST absent HMB", hw);
            CHECK(!register_nvme());
            CHECK(hw.apst_cmds == 1u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }
        /* PS0 uncertain -> must NOT issue HMB, even with HMB disabled or alloc failure */
        {
            MockHw hw{};
            hw.ps0_mode = mode;
            reset_globals("uncertain PS0 with HMB cap=0", hw, false, true, 0u);
            CHECK(!register_nvme());
            CHECK(hw.apst_cmds == 1u && hw.ps0_cmds == 1u && hw.hmb_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }
        {
            MockHw hw{};
            hw.ps0_mode = mode;
            reset_globals("uncertain PS0 with HMB enabled", hw);
            CHECK(!register_nvme());
            CHECK(hw.apst_cmds == 1u && hw.ps0_cmds == 1u && hw.hmb_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }
    }
}

void test_uncertain_initial_hmb_fails_closed_no_reset_no_free() {
    const CmdMode modes[] = {CmdMode::kTimeout, CmdMode::kStaleCid, CmdMode::kRejectWithCfs,
                             CmdMode::kRejectAllOnes};
    for (CmdMode mode : modes) {
        MockHw hw{};
        hw.hmb_mode = mode;
        reset_globals("uncertain initial HMB fails closed without reset/free", hw);
        CHECK(!register_nvme());
        CHECK(hw.hmb_cmds == 1u);
        /* Must NOT call enable_controller_and_create_ioq() again (only initial CC.EN=1 once). */
        CHECK(hw.cc_en_one_writes == 1u);
        /* Exposed HMB DMA must be retained under quarantine (0 DMA frees). */
        CHECK(g_nvme != nullptr);
        CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
        CHECK(g_nvme->info.hmb_bytes == 0ULL);
        check_quarantined_and_retry_blocked(hw);
    }

    /* HMB allocation failure when controller enters CFS or all-ones during alloc -> fail closed */
    {
        MockHw hw{};
        reset_globals("HMB list alloc fail with CFS", hw);
        g_fail_hmb_list_alloc = true;
        g_cfs_on_hmb_alloc = true;
        CHECK(!register_nvme());
        CHECK(hw.hmb_cmds == 0u);
        check_quarantined_and_retry_blocked(hw);
    }
    {
        MockHw hw{};
        reset_globals("HMB chunk alloc fail with all-ones", hw);
        g_fail_hmb_chunk_alloc = true;
        g_all_ones_on_hmb_alloc = true;
        CHECK(!register_nvme());
        CHECK(hw.hmb_cmds == 0u);
        check_quarantined_and_retry_blocked(hw);
    }
}

void test_direct_entry_guards_and_recovery_cfs() {
    /* 1. Direct entry guards on configure_power_management, setup_host_memory, nvme_identify_and_smart */
    for (int kind = 0; kind < 3; ++kind) {
        MockHw hw{};
        reset_globals("direct entry guards", hw, true);
        NvmeDriver drv{};
        drv.bar0.mapped = true;
        drv.apst_keep_default = true;
        drv.info.hmpre_pages = 0u;
        if (kind == 0) drv.needs_reset = true;
        if (kind == 1) hw.cfs = true;
        if (kind == 2) hw.csts_all_ones = true;

        CHECK(!nvme_identify_and_smart(drv));
        CHECK(!configure_power_management(drv));
        CHECK(!setup_host_memory(drv));
        CHECK(!recover_host_memory_locked(drv));
        CHECK(hw.total_admin_cmds == 0u);
    }

    /* 2. recover_host_memory_locked: CFS/all-ones on MR=1 rejection stops before MR=0 & zero_and_clean */
    for (CmdMode mode : {CmdMode::kRejectWithCfs, CmdMode::kRejectAllOnes}) {
        MockHw hw{};
        hw.hmb_mr1_mode = mode;
        reset_globals("recover_host_memory_locked MR=1 rejection+CFS/all-ones", hw);
        CHECK(register_nvme());
        CHECK(is_online() && g_nvme->hmb.count > 0u);
        /* Plant sentinel byte in HMB chunk[0] to prove zero_and_clean() did NOT run */
        auto *chunk0 = g_nvme->hmb.chunks[0].as<uint8_t>();
        chunk0[0] = 0xABu;
        const int frees_before = g_total_dma_frees.load();
        CHECK(!recover_host_memory_locked(*g_nvme));
        CHECK(hw.hmb_mr1_cmds == 1u && hw.hmb_mr0_cmds == 0u);
        CHECK(chunk0[0] == 0xABu);
        CHECK(g_total_dma_frees.load() == frees_before);
        CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
    }

    /* 3. recover_host_memory_locked: CFS/all-ones on MR=0 rejection stops before hmb.release() */
    for (CmdMode mode : {CmdMode::kRejectWithCfs, CmdMode::kRejectAllOnes}) {
        MockHw hw{};
        hw.hmb_mr1_mode = CmdMode::kReject;
        hw.hmb_mr0_mode = mode;
        reset_globals("recover_host_memory_locked MR=0 rejection+CFS/all-ones", hw);
        CHECK(register_nvme());
        CHECK(is_online() && g_nvme->hmb.count > 0u);
        const int frees_before = g_total_dma_frees.load();
        CHECK(!recover_host_memory_locked(*g_nvme));
        CHECK(hw.hmb_mr1_cmds == 1u && hw.hmb_mr0_cmds == 1u);
        CHECK(g_total_dma_frees.load() == frees_before);
        CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
    }

    /* 4. recover_host_memory_locked: definitive MR=1 + MR=0 rejection (CFS=0) frees HMB and returns true */
    {
        MockHw hw{};
        hw.hmb_mr1_mode = CmdMode::kReject;
        hw.hmb_mr0_mode = CmdMode::kReject;
        reset_globals("recover_host_memory_locked definitive MR=1+MR=0 rejection", hw);
        CHECK(register_nvme());
        CHECK(is_online() && g_nvme->hmb.count > 0u);
        CHECK(recover_host_memory_locked(*g_nvme));
        CHECK(hw.hmb_mr1_cmds == 1u && hw.hmb_mr0_cmds == 1u);
        CHECK(!g_nvme->hmb.list.allocated && g_nvme->hmb.count == 0u && g_nvme->info.hmb_bytes == 0ULL);
    }
}

void test_adversarial_delayed_dma_tsan() {
    /* 1. SMART timeout with concurrent delayed DMA write to scratch_dma + late CQE (keep-default + no-HMB) */
    {
        MockHw hw{};
        hw.hmpre_pages = 0u;
        hw.smart_mode = CmdMode::kTimeoutDelayed;
        reset_globals("adversarial delayed DMA on SMART timeout", hw, true);
        CHECK(!register_nvme());
        CHECK(hw.apst_cmds == 0u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
        check_quarantined_and_retry_blocked(hw);
        if (hw.delayed_thread.joinable()) hw.delayed_thread.join();
        CHECK(hw.delayed_write_ran.load(std::memory_order_acquire));
        CHECK(g_total_dma_frees.load() == 0);
    }
    /* 2. APST timeout with concurrent late CQE */
    {
        MockHw hw{};
        hw.apst_mode = CmdMode::kTimeoutDelayed;
        reset_globals("adversarial delayed CQE on APST timeout", hw);
        CHECK(!register_nvme());
        CHECK(hw.apst_cmds == 1u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
        check_quarantined_and_retry_blocked(hw);
        if (hw.delayed_thread.joinable()) hw.delayed_thread.join();
        CHECK(hw.delayed_write_ran.load(std::memory_order_acquire));
        CHECK(g_total_dma_frees.load() == 0);
    }
    /* 3. Initial HMB timeout with concurrent delayed DMA write into HMB chunk buffer + late CQE */
    {
        MockHw hw{};
        hw.hmb_mode = CmdMode::kTimeoutDelayed;
        reset_globals("adversarial delayed DMA write into HMB chunk on timeout", hw);
        CHECK(!register_nvme());
        CHECK(hw.hmb_cmds == 1u && hw.cc_en_one_writes == 1u);
        check_quarantined_and_retry_blocked(hw);
        if (hw.delayed_thread.joinable()) hw.delayed_thread.join();
        CHECK(hw.delayed_write_ran.load(std::memory_order_acquire));
        CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
        CHECK(g_total_dma_frees.load() == 0);
    }
}

} // namespace

int main() {
    test_definitive_rejections_nonfatal();
    test_uncertain_smart_fails_closed();
    test_uncertain_apst_and_ps0_fail_closed();
    test_uncertain_initial_hmb_fails_closed_no_reset_no_free();
    test_direct_entry_guards_and_recovery_cfs();
    test_adversarial_delayed_dma_tsan();

    if (g_failures.load() != 0) {
        std::fprintf(stderr, "nvme_h1_init_guard: %d failure(s)\n", g_failures.load());
        return 1;
    }
    std::printf("nvme_h1_init_guard: OK\n");
    return 0;
}
