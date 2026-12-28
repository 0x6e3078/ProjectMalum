// SPDX-License-Identifier: MIT
/* Adversarial host tests for Task AN NVMe initialization failure safety:
 * Compiles REAL register_nvme, start_controller, quarantine_exposed_driver,
 * enable_controller_and_create_ioq, enable_host_memory, setup_host_memory,
 * nvme_identify_and_smart, cleanup_driver, stop_controller_dma, shutdown_notify,
 * is_online, and query_info from drivers/bcm2712/nvme_bcm2712.cpp. */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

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
            ++g_failures;                                                                                    \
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
std::atomic<int> g_total_driver_allocs{0};
std::atomic<int> g_live_dma_regions{0};
std::atomic<int> g_total_dma_frees{0};

void *kpi_IOMallocData(size_t n) {
    void *p = std::calloc(1, n);
    if (n > 2048u) {
        g_live_drivers.fetch_add(1, std::memory_order_relaxed);
        g_total_driver_allocs.fetch_add(1, std::memory_order_relaxed);
    }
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

bool g_fail_iokit_attach = false;
IOService g_resources_obj{};
IOService *kpi_IOService_getResourceService() {
    return &g_resources_obj;
}
bool kpi_IOService_attach(IOService *, IOService *) {
    return !g_fail_iokit_attach;
}
void kpi_IOService_start(IOService *, IOService *) {}
void kpi_IOService_registerService(IOService *, uint32_t) {}
bool kpi_PE_parse_boot_argn(const char *, void *, int) {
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

struct MockHw {
    std::mutex m;
    bool link = true;
    bool cmd_all_ones = false;
    bool bar0_all_ones = false;
    bool init_rdy_stuck_high = false; /* initial CC.EN=0 never clears CSTS.RDY */
    bool enable_rdy_fails = false;    /* CC.EN=1 never sets CSTS.RDY */
    bool identify_fails = false;
    bool drop_link_on_identify = false;
    bool hmb_times_out = false;
    bool hmb_reset_fails = false; /* after HMB timeout, CC.EN=0 fails to clear CSTS.RDY */
    bool hmb_rejected = false;
    bool bme_enabled = false;
    int cfg_cmd_writes = 0;
    uint32_t cc = 0u;
    bool ready = false;
    uint64_t asq = 0, acq = 0;
    uint16_t admin_tail = 0, admin_cq = 0;
    uint8_t admin_phase = 1;
    int hmb_attempts = 0;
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
    void zero_and_clean() {}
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
    const uint64_t cap = timeout_us > 15000ULL ? 15000ULL : timeout_us;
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
    if (off == 0x00u) return 0xA809144Du; /* Samsung NVMe */
    if (off == 0x08u) return 0x01080200u; /* NVMe class */
    if (off == 0x04u) {
        if (g_hw->cmd_all_ones) return 0xFFFFFFFFu;
        return g_hw->bme_enabled ? 0x00100006u : 0x00100002u;
    }
    if (off == 0x10u || off == 0x14u) {
        if (g_hw->bar0_all_ones) return 0xFFFFFFFFu;
        return off == 0x10u ? 0x20000004u : 0u;
    }
    return 0u;
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) {
    std::lock_guard held(g_hw->m);
    if (off == 0x04u) {
        ++g_hw->cfg_cmd_writes;
        g_hw->bme_enabled = (v & 4u) != 0u;
    }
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
static bool g_publish_deferred = false;
static SmartRefreshPolicy g_smart_policy{};

void wake_done_locked(NvmeDriver &) noexcept {}
void reset_tail_pace_locked(NvmeDriver &) noexcept {}
void wake_offline_waiters_locked(NvmeDriver &) noexcept {}
void drain_io(NvmeDriver &, uint64_t) noexcept {}
void reap_io_locked(NvmeDriver &) noexcept {}
bool sample_health_locked(NvmeDriver &, uint64_t, bool &) noexcept {
    return false;
}
storage::gpt::Partitions probe_nvme_partitions(NvmeDriver &) noexcept {
    return {};
}

#include "nvme_init.inc"

void post_admin_cqe(MockHw &hw, uint16_t cid, uint16_t status) {
    auto *cq = reinterpret_cast<NvmeCqe *>(hw.acq);
    auto &e = cq[hw.admin_cq];
    e.cid = cid;
    e.dw0 = 0u;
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
    if (off == kPcieCapLinkStatusOff) return (3u | (1u << 4)) << 16; /* Gen3 x1 */
    if (off == kRegCapLo) return (1u << 24) | 0x3FFu;                /* TO = 500ms, MQES = 1024 entries */
    if (off == kRegCapHi) return 0u;
    if (off == kRegVs) return 0x00010400u;
    if (off == kRegCc) return g_hw->cc;
    if (off == kRegCsts) {
        if (!g_hw->link) return 0xFFFFFFFFu;
        return g_hw->ready ? 1u : 0u;
    }
    return 0u;
}

void MmioRegion::wr32(uint32_t off, uint32_t v) const {
    std::lock_guard held(g_hw->m);
    if (off == kRegCc) {
        g_hw->cc = v;
        if ((v & 1u) == 0u) {
            if (g_hw->init_rdy_stuck_high) {
                g_hw->ready = true;
                return;
            }
            if (g_hw->hmb_reset_fails && g_hw->hmb_attempts > 0) {
                g_hw->ready = true;
                return;
            }
            g_hw->ready = false;
            g_hw->admin_tail = g_hw->admin_cq = 0u;
            g_hw->admin_phase = 1u;
        } else {
            g_hw->admin_tail = g_hw->admin_cq = 0u;
            g_hw->admin_phase = 1u;
            g_hw->ready = !g_hw->enable_rdy_fails;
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
        if (c.opc == kAdminIdentify) {
            if (g_hw->drop_link_on_identify) {
                g_hw->link = false;
                return;
            }
            if (g_hw->identify_fails) {
                post_admin_cqe(*g_hw, c.cid, 1u);
                return;
            }
            auto *buf = reinterpret_cast<uint8_t *>(c.prp1);
            std::memset(buf, 0, 4096u);
            if (c.cdw10 == 1u) {
                std::memcpy(buf + 24u, "TEST-NVME", 9u);
                buf[77u] = 5u; /* MDTS */
                /* hmpre_pages = 4096 at offset 272 */
                buf[272u] = 0x00u;
                buf[273u] = 0x10u;
            } else {
                /* total_blocks = 1048576 at offset 0, lbads = 12 (4096B) at 128+2 */
                buf[2u] = 0x10u;
                buf[130u] = 12u;
            }
            post_admin_cqe(*g_hw, c.cid, 0u);
        } else if (c.opc == kAdminSetFeatures && c.cdw10 == hmb::kFeatureId) {
            ++g_hw->hmb_attempts;
            if (g_hw->hmb_times_out) return; /* no CQE -> timeout */
            post_admin_cqe(*g_hw, c.cid, g_hw->hmb_rejected ? 1u : 0u);
        } else {
            post_admin_cqe(*g_hw, c.cid, 0u);
        }
    }
}

void reset_globals(const char *name, MockHw &hw) {
    g_case = name;
    g_hw = &hw;
    g_nvme = nullptr;
    g_fail_iokit_attach = false;
    g_live_drivers.store(0, std::memory_order_relaxed);
    g_total_driver_allocs.store(0, std::memory_order_relaxed);
    g_live_dma_regions.store(0, std::memory_order_relaxed);
    g_total_dma_frees.store(0, std::memory_order_relaxed);
}

void test_cmd_reg_all_ones_no_bme_write() {
    MockHw hw{};
    hw.cmd_all_ones = true;
    reset_globals("cmd_reg all-ones aborts before BME write", hw);
    CHECK(!register_nvme());
    CHECK(hw.cfg_cmd_writes == 0);
    CHECK(g_nvme == nullptr);
    CHECK(g_total_driver_allocs.load() == 0);
}

void test_bar0_all_ones_no_bme_write() {
    MockHw hw{};
    hw.bar0_all_ones = true;
    reset_globals("BAR0 all-ones aborts before BME write", hw);
    CHECK(!register_nvme());
    CHECK(hw.cfg_cmd_writes == 0);
    CHECK(g_nvme == nullptr);
}

void test_fail_before_exposure_frees_and_allows_retry() {
    MockHw hw{};
    hw.init_rdy_stuck_high = true;
    hw.ready = true;
    reset_globals("init fail before exposure frees and allows clean retry", hw);
    CHECK(!register_nvme());
    CHECK(g_nvme == nullptr);
    CHECK(g_live_drivers.load() == 0);
    CHECK(g_live_dma_regions.load() == 0);
    CHECK(g_total_dma_frees.load() >= 6);

    /* Now controller becomes responsive -> retry succeeds cleanly */
    hw.init_rdy_stuck_high = false;
    CHECK(register_nvme());
    CHECK(g_nvme != nullptr && is_online());
    CHECK(g_live_drivers.load() == 1);
}

void test_fail_after_asq_acq_exposure_retains_and_blocks_retry() {
    MockHw hw{};
    hw.enable_rdy_fails = true;
    reset_globals("init fail after ASQ/ACQ exposure retains DMA on BME=0 and blocks retry", hw);
    CHECK(!register_nvme());
    CHECK(g_nvme != nullptr);
    CHECK(!is_online());
    CHECK(!hw.bme_enabled); /* BME=0 read back clear, yet allocations MUST be retained */
    CHECK(g_nvme->dma_exposed && g_nvme->dma_quarantined && !g_nvme->dma_stop_pending);
    CHECK(g_live_drivers.load() == 1);
    CHECK(g_live_dma_regions.load() == 6);
    CHECK(g_total_dma_frees.load() == 0);

    NvmeDriver *first = g_nvme;
    const int writes_before = hw.cfg_cmd_writes;
    const int allocs_before = g_total_driver_allocs.load();
    /* Retry MUST fail closed without re-enabling BME or overwriting g_nvme */
    CHECK(!register_nvme());
    CHECK(g_nvme == first);
    CHECK(!hw.bme_enabled);
    CHECK(hw.cfg_cmd_writes == writes_before);
    CHECK(g_total_driver_allocs.load() == allocs_before);
}

void test_fail_identify_link_down_retains_and_blocks_retry() {
    MockHw hw{};
    hw.drop_link_on_identify = true;
    reset_globals("identify fail with link-down retains exposed DMA and blocks retry", hw);
    CHECK(!register_nvme());
    CHECK(g_nvme != nullptr);
    CHECK(!is_online());
    CHECK(g_nvme->dma_exposed && g_nvme->dma_quarantined);
    CHECK(g_live_drivers.load() == 1);
    CHECK(g_live_dma_regions.load() == 6);
    CHECK(g_total_dma_frees.load() == 0);

    NvmeDriver *first = g_nvme;
    const int writes_before = hw.cfg_cmd_writes;
    CHECK(!register_nvme());
    CHECK(g_nvme == first);
    CHECK(hw.cfg_cmd_writes == writes_before);
}

void test_failed_hmb_reset_retains_hmb_and_rings_and_blocks_retry() {
    MockHw hw{};
    hw.hmb_times_out = true;
    hw.hmb_reset_fails = true;
    reset_globals("failed HMB reset retains HMB + rings on BME=0 and blocks retry", hw);
    CHECK(!register_nvme());
    CHECK(g_nvme != nullptr);
    CHECK(!is_online());
    CHECK(!hw.bme_enabled);
    CHECK(g_nvme->dma_exposed && g_nvme->dma_quarantined);
    CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated);
    CHECK(g_live_drivers.load() == 1);
    CHECK(g_live_dma_regions.load() >= 8);
    CHECK(g_total_dma_frees.load() == 0);

    NvmeDriver *first = g_nvme;
    const int writes_before = hw.cfg_cmd_writes;
    CHECK(!register_nvme());
    CHECK(g_nvme == first);
    CHECK(hw.cfg_cmd_writes == writes_before);
}

void test_successful_hmb_reset_frees_hmb_and_succeeds() {
    MockHw hw{};
    hw.hmb_times_out = true;
    hw.hmb_reset_fails = false;
    reset_globals("HMB timeout fails closed, retains exposed HMB DMA, and blocks retry", hw);
    CHECK(!register_nvme());
    CHECK(g_nvme != nullptr && !is_online());
    CHECK(g_nvme->dma_exposed && g_nvme->dma_quarantined);
    CHECK(g_nvme->hmb.list.allocated && g_nvme->hmb.chunks[0].allocated && g_nvme->info.hmb_bytes == 0u);
    CHECK(g_live_drivers.load() == 1);
    CHECK(g_live_dma_regions.load() >= 8);
    CHECK(g_total_dma_frees.load() == 0);
}

void test_iokit_reg_failure_quarantines_no_dup_pub() {
    MockHw hw{};
    reset_globals("IOKit registration failure quarantines without duplicate publication", hw);
    g_fail_iokit_attach = true;
    CHECK(!register_nvme());
    CHECK(g_nvme != nullptr);
    CHECK(!is_online());
    CHECK(g_nvme->dma_quarantined);
    CHECK(g_live_drivers.load() == 1);
    CHECK(g_total_dma_frees.load() == 0);

    NvmeDriver *first = g_nvme;
    const int writes_before = hw.cfg_cmd_writes;
    CHECK(!register_nvme());
    CHECK(g_nvme == first);
    CHECK(!is_online());
    CHECK(hw.cfg_cmd_writes == writes_before);
}

void test_healthy_init_and_idempotent_retry() {
    MockHw hw{};
    reset_globals("healthy init succeeds and second register_nvme is idempotent", hw);
    CHECK(register_nvme());
    CHECK(g_nvme != nullptr && is_online() && !g_publish_deferred);
    CHECK(g_nvme->hmb.enabled && g_nvme->info.hmb_bytes > 0u);
    NvmeDriver *first = g_nvme;
    const int writes_before = hw.cfg_cmd_writes;
    const int allocs_before = g_total_driver_allocs.load();
    CHECK(register_nvme());
    CHECK(g_nvme == first);
    CHECK(hw.cfg_cmd_writes == writes_before);
    CHECK(g_total_driver_allocs.load() == allocs_before);
}

void test_concurrent_observers_and_retry_tsan() {
    MockHw hw{};
    hw.enable_rdy_fails = true;
    reset_globals("concurrent observers and retry during failed init (TSAN)", hw);
    std::atomic<bool> done{false};
    std::thread obs([&] {
        while (!done.load(std::memory_order_acquire)) {
            (void)is_online();
            ControllerInfo ci{};
            (query_info)(ci);
            if (__atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE)) {
                CHECK(!register_nvme());
                (void)shutdown_notify();
            }
            std::this_thread::yield();
        }
    });
    CHECK(!register_nvme());
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    done.store(true, std::memory_order_release);
    obs.join();
    CHECK(g_nvme != nullptr && !is_online() && g_nvme->dma_quarantined);
}

} // namespace

int main() {
    test_cmd_reg_all_ones_no_bme_write();
    test_bar0_all_ones_no_bme_write();
    test_fail_before_exposure_frees_and_allows_retry();
    test_fail_after_asq_acq_exposure_retains_and_blocks_retry();
    test_fail_identify_link_down_retains_and_blocks_retry();
    test_failed_hmb_reset_retains_hmb_and_rings_and_blocks_retry();
    test_successful_hmb_reset_frees_hmb_and_succeeds();
    test_iokit_reg_failure_quarantines_no_dup_pub();
    test_healthy_init_and_idempotent_retry();
    test_concurrent_observers_and_retry_tsan();
    if (g_failures.load()) return 1;
    std::puts("nvme_init_safety: OK");
    return 0;
}
