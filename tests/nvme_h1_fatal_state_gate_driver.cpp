// SPDX-License-Identifier: MIT
/* Adversarial true-code host tests for Task BW: fatal/invalid CSTS gate on matching success CQEs.
 * Based on Task BN shim: fail-closed W36b H1 init and recovery guards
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
    kReject,           /* Matching CID, status != 0, CFS = 0 */
    kOkWithCfs,        /* Matching CID, status == 0 (SUCCESS), CSTS.CFS = 1 */
    kOkAllOnes,        /* Matching CID, status == 0 (SUCCESS), CSTS = 0xFFFFFFFFu */
    kOkWithCfsDelayed, /* Matching CID, status == 0, CSTS.CFS = 1 + concurrent delayed DMA write */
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

    CmdMode set_nq_mode = CmdMode::kOk;
    CmdMode mk_cq_mode = CmdMode::kOk;
    CmdMode mk_sq_mode = CmdMode::kOk;
    CmdMode id_ctrl_mode = CmdMode::kOk;
    CmdMode id_ns_mode = CmdMode::kOk;
    CmdMode smart_mode = CmdMode::kOk;
    CmdMode apst_mode = CmdMode::kOk;
    CmdMode ps0_mode = CmdMode::kOk;
    CmdMode hmb_mode = CmdMode::kOk;
    CmdMode hmb_mr1_mode = CmdMode::kOk;
    CmdMode hmb_mr0_mode = CmdMode::kOk;

    /* Trigger fatal/invalid on the Nth CSTS read (0 = disabled), used to test pre-online-publish gate. */
    uint32_t csts_reads = 0u;
    uint32_t cfs_on_csts_read = 0u;
    uint32_t all_ones_on_csts_read = 0u;

    uint32_t total_admin_cmds = 0u;
    uint32_t cc_en_zero_writes = 0u;
    uint32_t cc_en_one_writes = 0u;
    uint32_t set_nq_cmds = 0u;
    uint32_t mk_cq_cmds = 0u;
    uint32_t mk_sq_cmds = 0u;
    uint32_t id_ctrl_cmds = 0u;
    uint32_t id_ns_cmds = 0u;
    uint32_t smart_cmds = 0u;
    uint32_t apst_cmds = 0u;
    uint32_t ps0_cmds = 0u;
    uint32_t hmb_cmds = 0u;
    uint32_t hmb_mr1_cmds = 0u;
    uint32_t hmb_mr0_cmds = 0u;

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
        ++g_hw->csts_reads;
        if (g_hw->cfs_on_csts_read && g_hw->csts_reads >= g_hw->cfs_on_csts_read) g_hw->cfs = true;
        if (g_hw->all_ones_on_csts_read && g_hw->csts_reads >= g_hw->all_ones_on_csts_read)
            g_hw->csts_all_ones = true;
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
            g_hw->cfs = false;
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
            } else if (mode == CmdMode::kOkWithCfs) {
                g_hw->cfs = true;
                post_admin_cqe_locked(*g_hw, c.cid, 0u);
            } else if (mode == CmdMode::kOkAllOnes) {
                g_hw->csts_all_ones = true;
                post_admin_cqe_locked(*g_hw, c.cid, 0u);
            } else if (mode == CmdMode::kOkWithCfsDelayed) {
                g_hw->cfs = true;
                post_admin_cqe_locked(*g_hw, c.cid, 0u);
                MockHw *hw_ptr = g_hw;
                g_hw->delayed_thread = std::thread([hw_ptr, dma_ptr, dma_len]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    if (dma_ptr && dma_len) {
                        auto *dst = reinterpret_cast<uint8_t *>(dma_ptr);
                        for (size_t i = 0u; i < dma_len; ++i)
                            dst[i] = 0xD9u;
                    }
                    hw_ptr->delayed_write_ran.store(true, std::memory_order_release);
                });
            }
        };

        if (c.opc == kAdminSetFeatures && c.cdw10 == 0x07u) {
            ++g_hw->set_nq_cmds;
            complete_mode(g_hw->set_nq_mode);
        } else if (c.opc == kAdminCreateIoCq) {
            ++g_hw->mk_cq_cmds;
            complete_mode(g_hw->mk_cq_mode);
        } else if (c.opc == kAdminCreateIoSq) {
            ++g_hw->mk_sq_cmds;
            complete_mode(g_hw->mk_sq_mode);
        } else if (c.opc == kAdminIdentify) {
            auto *buf = reinterpret_cast<uint8_t *>(c.prp1);
            std::memset(buf, 0, 4096u);
            if (c.cdw10 == 1u) {
                ++g_hw->id_ctrl_cmds;
                std::memcpy(buf + 24u, "TEST-NVME-BW", 12u);
                buf[77u] = 5u;
                buf[263u] = g_hw->npss;
                buf[265u] = g_hw->apsta ? 1u : 0u;
                buf[272u] = static_cast<uint8_t>(g_hw->hmpre_pages & 0xFFu);
                buf[273u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 8) & 0xFFu);
                buf[274u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 16) & 0xFFu);
                buf[275u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 24) & 0xFFu);
                buf[276u] = static_cast<uint8_t>(g_hw->hmmin_pages & 0xFFu);
                buf[277u] = static_cast<uint8_t>((g_hw->hmmin_pages >> 8) & 0xFFu);
                buf[336u] = 16u;
                complete_mode(g_hw->id_ctrl_mode, c.prp1, 4096u);
            } else {
                ++g_hw->id_ns_cmds;
                buf[2u] = 0x10u; /* total_blocks = 1048576 */
                buf[130u] = 12u; /* lbads = 12 (4096 B) */
                complete_mode(g_hw->id_ns_mode, c.prp1, 4096u);
            }
        } else if (c.opc == kAdminGetLogPage) {
            ++g_hw->smart_cmds;
            auto *buf = reinterpret_cast<uint8_t *>(c.prp1);
            std::memset(buf, 0x5Au, 512u);
            buf[0u] = 0u;
            complete_mode(g_hw->smart_mode, c.prp1, 512u);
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
    g_smart_policy = SmartRefreshPolicy{};
    g_boot_apst_keep_default = apst_keep_default;
    g_boot_hmb_override = hmb_override;
    g_boot_hmb_mb = hmb_mb;
    g_fail_hmb_list_alloc = false;
    g_fail_hmb_chunk_alloc = false;
    g_cfs_on_hmb_alloc = false;
    g_all_ones_on_hmb_alloc = false;
    g_total_dma_frees.store(0, std::memory_order_relaxed);
    g_live_dma_regions.store(0, std::memory_order_relaxed);
    g_live_drivers.store(0, std::memory_order_relaxed);
}

void check_quarantined_and_retry_blocked(MockHw &hw) {
    CHECK(!is_online());
    CHECK(g_nvme != nullptr);
    CHECK(__atomic_load_n(&g_nvme->dma_quarantined, __ATOMIC_ACQUIRE));
    CHECK(!g_nvme->info.online);
    CHECK(g_total_dma_frees.load() == 0);
    CHECK(hw.cc_en_one_writes == 1u);
    const uint32_t cmds_before = hw.total_admin_cmds;
    const uint32_t cc1_before = hw.cc_en_one_writes;
    CHECK(!register_nvme());
    CHECK(hw.total_admin_cmds == cmds_before);
    CHECK(hw.cc_en_one_writes == cc1_before);
}

void test_ordinary_success_unchanged() {
    /* 1. Ordinary init with HMB enabled: exact admin command counts, no extra Set Features */
    {
        MockHw hw{};
        reset_globals("ordinary success with HMB", hw);
        CHECK(register_nvme());
        CHECK(is_online());
        CHECK(g_nvme != nullptr && g_nvme->info.online && !g_publish_deferred);
        CHECK(g_nvme->apst_disabled);
        CHECK(g_nvme->hmb.enabled && g_nvme->info.hmb_bytes == 65536ULL);
        CHECK(g_nvme->health.available);
        CHECK(hw.set_nq_cmds == 1u && hw.mk_cq_cmds == 1u && hw.mk_sq_cmds == 1u);
        CHECK(hw.id_ctrl_cmds == 1u && hw.id_ns_cmds == 1u && hw.smart_cmds == 1u);
        CHECK(hw.apst_cmds == 1u && hw.ps0_cmds == 1u && hw.hmb_cmds == 1u);
        CHECK(hw.total_admin_cmds == 9u);
    }

    /* 2. Ordinary init without HMB (hmpre_pages=0 and malum_nvme_hmb_mb=0) */
    {
        MockHw hw{};
        hw.hmpre_pages = 0u;
        reset_globals("ordinary success no-HMB (hmpre=0)", hw);
        CHECK(register_nvme());
        CHECK(is_online());
        CHECK(g_nvme->info.hmb_bytes == 0ULL && hw.hmb_cmds == 0u);
        CHECK(hw.total_admin_cmds == 8u);
    }
    {
        MockHw hw{};
        reset_globals("ordinary success no-HMB (boot-arg=0)", hw, false, true, 0u);
        CHECK(register_nvme());
        CHECK(is_online());
        CHECK(g_nvme->info.hmb_bytes == 0ULL && hw.hmb_cmds == 0u);
        CHECK(hw.total_admin_cmds == 8u);
    }

    /* 3. Ordinary reset recovery with HMB MR=1 success and MR=1 reject -> MR=0 success */
    {
        MockHw hw{};
        reset_globals("ordinary reset recovery MR=1 success", hw);
        CHECK(register_nvme());
        __atomic_store_n(&g_nvme->needs_reset, true, __ATOMIC_RELEASE);
        CHECK(nvme_recover_controller_locked(*g_nvme));
        CHECK(is_online() && g_nvme->hmb.enabled);
        CHECK(hw.hmb_mr1_cmds == 1u && hw.hmb_mr0_cmds == 0u);
        CHECK(hw.apst_cmds == 2u && hw.ps0_cmds == 2u);
    }
    {
        MockHw hw{};
        hw.hmb_mr1_mode = CmdMode::kReject;
        reset_globals("ordinary reset recovery MR=1 reject -> MR=0 success", hw);
        CHECK(register_nvme());
        __atomic_store_n(&g_nvme->needs_reset, true, __ATOMIC_RELEASE);
        CHECK(nvme_recover_controller_locked(*g_nvme));
        CHECK(is_online() && g_nvme->hmb.enabled);
        CHECK(hw.hmb_mr1_cmds == 1u && hw.hmb_mr0_cmds == 1u);
        CHECK(hw.apst_cmds == 2u && hw.ps0_cmds == 2u);
    }
}

void test_success_cqe_with_fatal_or_all_ones_init_gates() {
    for (CmdMode mode : {CmdMode::kOkWithCfs, CmdMode::kOkAllOnes}) {
        /* 1. set_nq success + CFS/all-ones -> stops before mk_cq / mk_sq */
        {
            MockHw hw{};
            hw.set_nq_mode = mode;
            reset_globals("set_nq success + CFS/all-ones", hw);
            CHECK(!register_nvme());
            CHECK(hw.set_nq_cmds == 1u && hw.mk_cq_cmds == 0u && hw.mk_sq_cmds == 0u);
            CHECK(hw.id_ctrl_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }

        /* 2. mk_cq success + CFS/all-ones -> stops before mk_sq */
        {
            MockHw hw{};
            hw.mk_cq_mode = mode;
            reset_globals("mk_cq success + CFS/all-ones", hw);
            CHECK(!register_nvme());
            CHECK(hw.set_nq_cmds == 1u && hw.mk_cq_cmds == 1u && hw.mk_sq_cmds == 0u);
            CHECK(hw.id_ctrl_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }

        /* 3. mk_sq success + CFS/all-ones -> stops before Identify Controller */
        {
            MockHw hw{};
            hw.mk_sq_mode = mode;
            reset_globals("mk_sq success + CFS/all-ones", hw);
            CHECK(!register_nvme());
            CHECK(hw.set_nq_cmds == 1u && hw.mk_cq_cmds == 1u && hw.mk_sq_cmds == 1u);
            CHECK(hw.id_ctrl_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }

        /* 4. Identify Controller success + CFS/all-ones -> stops before scratch reuse & Identify NS */
        {
            MockHw hw{};
            hw.id_ctrl_mode = mode;
            reset_globals("Identify Controller success + CFS/all-ones", hw);
            CHECK(!register_nvme());
            CHECK(hw.id_ctrl_cmds == 1u && hw.id_ns_cmds == 0u && hw.smart_cmds == 0u);
            CHECK(hw.apst_cmds == 0u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
            CHECK(g_nvme->info.model[0] == '\0');
            check_quarantined_and_retry_blocked(hw);
        }

        /* 5. Identify Namespace success + CFS/all-ones -> stops before scratch reuse & SMART */
        {
            MockHw hw{};
            hw.id_ns_mode = mode;
            reset_globals("Identify Namespace success + CFS/all-ones", hw);
            CHECK(!register_nvme());
            CHECK(hw.id_ctrl_cmds == 1u && hw.id_ns_cmds == 1u && hw.smart_cmds == 0u);
            CHECK(hw.apst_cmds == 0u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
            CHECK(g_nvme->info.total_blocks == 0ULL);
            check_quarantined_and_retry_blocked(hw);
        }

        /* 6. SMART success + CFS/all-ones (with HMB AND no-HMB + apst_keep_default) */
        {
            MockHw hw{};
            hw.smart_mode = mode;
            reset_globals("SMART success + CFS/all-ones (HMB)", hw);
            CHECK(!register_nvme());
            CHECK(hw.smart_cmds == 1u && hw.apst_cmds == 0u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
            CHECK(!g_nvme->health.available);
            check_quarantined_and_retry_blocked(hw);
        }
        {
            MockHw hw{};
            hw.hmpre_pages = 0u;
            hw.smart_mode = mode;
            reset_globals("SMART success + CFS/all-ones (no-HMB + apst_keep_default)", hw, true);
            CHECK(!register_nvme());
            CHECK(hw.smart_cmds == 1u && hw.apst_cmds == 0u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
            CHECK(!g_nvme->health.available);
            check_quarantined_and_retry_blocked(hw);
        }

        /* 7. APST success + CFS/all-ones -> stops before PS0 & HMB */
        {
            MockHw hw{};
            hw.apst_mode = mode;
            reset_globals("APST success + CFS/all-ones", hw);
            CHECK(!register_nvme());
            CHECK(hw.apst_cmds == 1u && hw.ps0_cmds == 0u && hw.hmb_cmds == 0u);
            CHECK(!g_nvme->apst_disabled);
            check_quarantined_and_retry_blocked(hw);
        }

        /* 8. PS0 success + CFS/all-ones (both HMB enabled AND no-HMB!) */
        {
            MockHw hw{};
            hw.ps0_mode = mode;
            reset_globals("PS0 success + CFS/all-ones (HMB)", hw);
            CHECK(!register_nvme());
            CHECK(hw.apst_cmds == 1u && hw.ps0_cmds == 1u && hw.hmb_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }
        {
            MockHw hw{};
            hw.hmpre_pages = 0u;
            hw.ps0_mode = mode;
            reset_globals("PS0 success + CFS/all-ones (no-HMB)", hw);
            CHECK(!register_nvme());
            CHECK(hw.apst_cmds == 1u && hw.ps0_cmds == 1u && hw.hmb_cmds == 0u);
            check_quarantined_and_retry_blocked(hw);
        }

        /* 9. HMB success + CFS/all-ones -> NO publish online, retain HMB DMA, NO reset/release */
        {
            MockHw hw{};
            hw.hmb_mode = mode;
            reset_globals("HMB success + CFS/all-ones", hw);
            CHECK(!register_nvme());
            CHECK(hw.hmb_cmds == 1u);
            CHECK(!g_nvme->hmb.enabled);
            CHECK(g_nvme->info.hmb_bytes == 0ULL);
            CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
            check_quarantined_and_retry_blocked(hw);
        }
    }
}

void test_pre_online_publication_gate() {
    /* First measure exact CSTS read count during healthy init (with HMB and without HMB),
     * then inject CFS/all-ones on the final CSTS read right before register_nvme publishes online. */
    for (bool with_hmb : {true, false}) {
        uint32_t healthy_reads = 0u;
        {
            MockHw hw{};
            if (!with_hmb) hw.hmpre_pages = 0u;
            reset_globals("measure healthy CSTS reads", hw);
            CHECK(register_nvme());
            healthy_reads = hw.csts_reads;
            CHECK(healthy_reads > 0u);
        }
        for (bool all_ones : {false, true}) {
            MockHw hw{};
            if (!with_hmb) hw.hmpre_pages = 0u;
            if (all_ones)
                hw.all_ones_on_csts_read = healthy_reads;
            else
                hw.cfs_on_csts_read = healthy_reads;
            reset_globals("pre-online-publication CSTS fatal/invalid gate", hw);
            CHECK(!register_nvme());
            check_quarantined_and_retry_blocked(hw);
            if (with_hmb) CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
        }
    }
}

void test_hmb_reset_recovery_success_cqe_with_fatal() {
    for (CmdMode mode : {CmdMode::kOkWithCfs, CmdMode::kOkAllOnes}) {
        /* 1. Reset recovery: HMB MR=1 returns success CQE + CFS/all-ones -> stops before PM, retains DMA */
        {
            MockHw hw{};
            hw.hmb_mr1_mode = mode;
            reset_globals("reset recovery MR=1 success + CFS/all-ones", hw);
            CHECK(register_nvme());
            CHECK(is_online() && g_nvme->hmb.count > 0u);
            const int frees_before = g_total_dma_frees.load();
            __atomic_store_n(&g_nvme->needs_reset, true, __ATOMIC_RELEASE);
            CHECK(!nvme_recover_controller_locked(*g_nvme));
            CHECK(!is_online());
            CHECK(hw.hmb_mr1_cmds == 1u && hw.hmb_mr0_cmds == 0u);
            CHECK(hw.apst_cmds == 1u && hw.ps0_cmds == 1u); /* No post-reset PM commands */
            CHECK(!g_nvme->hmb.enabled);
            CHECK(g_total_dma_frees.load() == frees_before);
            CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
        }

        /* 2. Reset recovery: MR=1 definitively rejected -> MR=0 returns success CQE + CFS/all-ones -> stops before PM, retains DMA */
        {
            MockHw hw{};
            hw.hmb_mr1_mode = CmdMode::kReject;
            hw.hmb_mr0_mode = mode;
            reset_globals("reset recovery MR=0 success + CFS/all-ones", hw);
            CHECK(register_nvme());
            CHECK(is_online() && g_nvme->hmb.count > 0u);
            const int frees_before = g_total_dma_frees.load();
            __atomic_store_n(&g_nvme->needs_reset, true, __ATOMIC_RELEASE);
            CHECK(!nvme_recover_controller_locked(*g_nvme));
            CHECK(!is_online());
            CHECK(hw.hmb_mr1_cmds == 1u && hw.hmb_mr0_cmds == 1u);
            CHECK(hw.apst_cmds == 1u && hw.ps0_cmds == 1u); /* No post-reset PM commands */
            CHECK(!g_nvme->hmb.enabled);
            CHECK(g_total_dma_frees.load() == frees_before);
            CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
        }

        /* 3. Reset recovery: MR=1 succeeds -> APST returns success CQE + CFS/all-ones -> stops before PS0 */
        {
            MockHw hw{};
            reset_globals("reset recovery APST success + CFS/all-ones", hw);
            CHECK(register_nvme());
            hw.apst_mode = mode;
            const int frees_before = g_total_dma_frees.load();
            __atomic_store_n(&g_nvme->needs_reset, true, __ATOMIC_RELEASE);
            CHECK(!nvme_recover_controller_locked(*g_nvme));
            CHECK(!is_online());
            CHECK(hw.hmb_mr1_cmds == 1u && hw.apst_cmds == 2u && hw.ps0_cmds == 1u);
            CHECK(g_total_dma_frees.load() == frees_before);
            CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
        }

        /* 4. Reset recovery: MR=1 + APST succeed -> PS0 returns success CQE + CFS/all-ones -> fails closed offline */
        {
            MockHw hw{};
            reset_globals("reset recovery PS0 success + CFS/all-ones", hw);
            CHECK(register_nvme());
            hw.ps0_mode = mode;
            const int frees_before = g_total_dma_frees.load();
            __atomic_store_n(&g_nvme->needs_reset, true, __ATOMIC_RELEASE);
            CHECK(!nvme_recover_controller_locked(*g_nvme));
            CHECK(!is_online());
            CHECK(hw.hmb_mr1_cmds == 1u && hw.apst_cmds == 2u && hw.ps0_cmds == 2u);
            CHECK(g_total_dma_frees.load() == frees_before);
            CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
        }

        /* 5. No-HMB reset recovery: PS0 returns success CQE + CFS/all-ones -> fails closed offline */
        {
            MockHw hw{};
            hw.hmpre_pages = 0u;
            reset_globals("no-HMB reset recovery PS0 success + CFS/all-ones", hw);
            CHECK(register_nvme());
            CHECK(is_online() && g_nvme->hmb.count == 0u);
            hw.ps0_mode = mode;
            __atomic_store_n(&g_nvme->needs_reset, true, __ATOMIC_RELEASE);
            CHECK(!nvme_recover_controller_locked(*g_nvme));
            CHECK(!is_online());
            CHECK(hw.hmb_mr1_cmds == 0u && hw.apst_cmds == 2u && hw.ps0_cmds == 2u);
        }
    }
}

void test_adversarial_tsan_delayed_dma_on_success_cqe_with_cfs() {
    /* 1. Identify Controller success CQE + CFS with concurrent delayed DMA write into scratch_dma */
    {
        MockHw hw{};
        hw.id_ctrl_mode = CmdMode::kOkWithCfsDelayed;
        reset_globals("TSAN delayed DMA on Identify Controller success + CFS", hw);
        CHECK(!register_nvme());
        CHECK(hw.id_ctrl_cmds == 1u && hw.id_ns_cmds == 0u);
        check_quarantined_and_retry_blocked(hw);
        if (hw.delayed_thread.joinable()) hw.delayed_thread.join();
        CHECK(hw.delayed_write_ran.load(std::memory_order_acquire));
        CHECK(g_total_dma_frees.load() == 0);
    }

    /* 2. Initial HMB enable success CQE + CFS with concurrent delayed DMA write into HMB chunk */
    {
        MockHw hw{};
        hw.hmb_mode = CmdMode::kOkWithCfsDelayed;
        reset_globals("TSAN delayed DMA on HMB success + CFS", hw);
        CHECK(!register_nvme());
        CHECK(hw.hmb_cmds == 1u);
        check_quarantined_and_retry_blocked(hw);
        if (hw.delayed_thread.joinable()) hw.delayed_thread.join();
        CHECK(hw.delayed_write_ran.load(std::memory_order_acquire));
        CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
        CHECK(g_total_dma_frees.load() == 0);
    }
}

} // namespace

int main() {
    test_ordinary_success_unchanged();
    test_success_cqe_with_fatal_or_all_ones_init_gates();
    test_pre_online_publication_gate();
    test_hmb_reset_recovery_success_cqe_with_fatal();
    test_adversarial_tsan_delayed_dma_on_success_cqe_with_cfs();

    if (g_failures.load() != 0) {
        std::fprintf(stderr, "nvme_h1_fatal_state_gate: %d failure(s)\n", g_failures.load());
        return 1;
    }
    std::printf("nvme_h1_fatal_state_gate: OK\n");
    return 0;
}
