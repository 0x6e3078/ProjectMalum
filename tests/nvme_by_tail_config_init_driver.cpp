// SPDX-License-Identifier: MIT
/* True-code host & TSAN tests for Task BY: explicit tail::Config initialization in register_nvme().
 *
 * Compiles REAL register_nvme() (including mem_zero(drv, sizeof(NvmeDriver)), tail::Config init,
 * boot-arg parsing, tail_pace.reset, klog, and IORegistry publishing) AND REAL slot admission /
 * fairness functions (reset_tail_pace_locked, wake_offline_waiters_locked, tail_state_locked,
 * try_acquire_slot_locked, try_acquire_slot, unlock_and_sleep, acquire_slot, release_slot)
 * directly from drivers/bcm2712/nvme_bcm2712.cpp.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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

/* Kernel sleep / wakeup primitives backing real unlock_and_sleep(), acquire_slot(), release_slot(). */
std::mutex g_sleep_m;
std::condition_variable g_sleep_cv;
std::atomic<uint64_t> g_sleep_gen{0ULL};
thread_local uint64_t t_prepared_gen = 0ULL;
thread_local uint64_t t_deadline_ns = 0ULL;

constexpr int kThreadUnint = 0;
constexpr int kThreadWaiting = -1;
constexpr int kThreadAwakened = 0;

void kpi_clock_get_uptime(uint64_t *out) noexcept {
    *out = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs_out) noexcept {
    *abs_out = ns;
}
int kpi_assert_wait_deadline(void *, int, uint64_t deadline) noexcept {
    t_prepared_gen = g_sleep_gen.load(std::memory_order_acquire);
    t_deadline_ns = deadline;
    return kThreadWaiting;
}
int kpi_thread_block(void *) noexcept {
    std::unique_lock<std::mutex> ul(g_sleep_m);
    const uint64_t gen = t_prepared_gen;
    uint64_t now_ns = 0ULL;
    kpi_clock_get_uptime(&now_ns);
    if (t_deadline_ns > now_ns) {
        g_sleep_cv.wait_for(ul, std::chrono::nanoseconds(t_deadline_ns - now_ns),
                            [gen]() { return g_sleep_gen.load(std::memory_order_acquire) != gen; });
    }
    return kThreadAwakened;
}
int kpi_thread_wakeup_prim(void *, bool, int) noexcept {
    {
        std::lock_guard<std::mutex> lg(g_sleep_m);
        g_sleep_gen.fetch_add(1ULL, std::memory_order_release);
    }
    g_sleep_cv.notify_all();
    return 0;
}

/* Poisoned vs zeroed allocator toggle for kpi_IOMallocData. */
bool g_poison_alloc = true;
uint8_t g_poison_byte = 0xA5u;

void *kpi_IOMallocData(size_t n) {
    void *p = std::malloc(n ? n : 1u);
    if (p && n) std::memset(p, g_poison_alloc ? g_poison_byte : 0, n);
    return p;
}
void kpi_IOFreeData(void *p, size_t) {
    std::free(p);
}

std::mutex g_log_m;
std::vector<std::string> g_klogs;

void klog(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lg(g_log_m);
    g_klogs.emplace_back(buf);
}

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

std::map<std::string, uint64_t> g_ioreg_u64;
void kpi_IORegistryEntry_setPropU64(IOService *, const char *key, uint64_t val, uint32_t) {
    if (key) g_ioreg_u64[key] = val;
}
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

std::map<std::string, uint32_t> g_boot_args;

bool kpi_PE_parse_boot_argn(const char *name, void *out, int len) {
    auto it = g_boot_args.find(name);
    if (it == g_boot_args.end()) return false;
    if (len == sizeof(uint32_t)) {
        *static_cast<uint32_t *>(out) = it->second;
        return true;
    }
    return false;
}
void publish_smart_props(IOService *, const SmartHealth &) noexcept {}

namespace bootdev {
enum class Transport { Nvme };
uint32_t pcie1_link_speed() {
    return 3u;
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

struct MockHw {
    std::mutex m;
    bool link = true;
    bool bme_enabled = false;
    bool ready = false;
    uint32_t cc = 0u;
    uint64_t asq = 0u, acq = 0u;
    uint16_t admin_tail = 0u, admin_cq = 0u;
    uint8_t admin_phase = 1u;
    uint32_t hmpre_pages = 4096u;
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
        return true;
    }
    void release() {
        if (!allocated) return;
        allocated = false;
        std::free(reinterpret_cast<void *>(uncached_va));
        uncached_va = 0;
        phys = 0;
        size_bytes = 0;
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
        return true;
    }
    void release() {
        allocated = false;
        phys = 0;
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
    std::lock_guard<std::mutex> held(g_hw->m);
    if (off == 0x00u) return 0xA809144Du;
    if (off == 0x08u) return 0x01080200u;
    if (off == 0x04u) return g_hw->bme_enabled ? 0x00100006u : 0x00100002u;
    if (off == 0x10u) return 0x20000004u;
    return 0u;
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) {
    std::lock_guard<std::mutex> held(g_hw->m);
    if (off == 0x04u) g_hw->bme_enabled = (v & 4u) != 0u;
}
} // namespace pcie

#include "nvme_init_types.inc"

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
void drain_io(NvmeDriver &, uint64_t) noexcept {}
void reap_io_locked(NvmeDriver &) noexcept {}
bool sample_health_locked(NvmeDriver &, uint64_t, bool &) noexcept {
    return false;
}
storage::gpt::Partitions probe_nvme_partitions(NvmeDriver &) noexcept {
    return {};
}

#include "nvme_by_real.inc"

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
    std::lock_guard<std::mutex> held(g_hw->m);
    if (off == platform::kPcieMiscPcieStatus)
        return g_hw->link ? (kPcieStatusPhylinkup | kPcieStatusDlActive) : 0u;
    if (off == kPcieCapLinkStatusOff) return (3u | (1u << 4)) << 16;
    if (off == kRegCapLo) return (1u << 24) | 0x3Fu;
    if (off == kRegCapHi) return 0u;
    if (off == kRegVs) return 0x00010400u;
    if (off == kRegCc) return g_hw->cc;
    if (off == kRegCsts) return g_hw->ready ? 1u : 0u;
    return 0u;
}

void MmioRegion::wr32(uint32_t off, uint32_t v) const {
    std::lock_guard<std::mutex> held(g_hw->m);
    if (off == kRegCc) {
        g_hw->cc = v;
        g_hw->admin_tail = g_hw->admin_cq = 0u;
        g_hw->admin_phase = 1u;
        g_hw->ready = (v & 1u) != 0u;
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
            auto *buf = reinterpret_cast<uint8_t *>(c.prp1);
            std::memset(buf, 0, 4096u);
            if (c.cdw10 == 1u) {
                std::memcpy(buf + 24u, "TEST-NVME-BY", 12u);
                buf[77u] = 8u; /* MDTS = 2^8 * 4KiB = 1 MiB */
                buf[272u] = static_cast<uint8_t>(g_hw->hmpre_pages & 0xFFu);
                buf[273u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 8) & 0xFFu);
                buf[274u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 16) & 0xFFu);
                buf[275u] = static_cast<uint8_t>((g_hw->hmpre_pages >> 24) & 0xFFu);
            } else {
                buf[2u] = 0x10u; /* NSZE != 0 */
                buf[130u] = 9u;  /* 512 B sectors (PM991 geometry) */
            }
            post_admin_cqe_locked(*g_hw, c.cid, 0u);
        } else if (c.opc == kAdminGetLogPage) {
            auto *buf = reinterpret_cast<uint8_t *>(c.prp1);
            std::memset(buf, 0, 512u);
            buf[1u] = 0x35u;
            buf[2u] = 0x01u; /* 309 K = 36 C */
            post_admin_cqe_locked(*g_hw, c.cid, 0u);
        } else {
            post_admin_cqe_locked(*g_hw, c.cid, 0u);
        }
    }
}

void teardown_driver() {
    if (g_nvme) {
        cleanup_driver(g_nvme, DeviceDone::never_given());
        g_nvme = nullptr;
    }
    if (g_hw) {
        delete g_hw;
        g_hw = nullptr;
    }
    if (g_prov_vptr) {
        std::free(g_prov_vptr);
        g_prov_vptr = nullptr;
    }
    if (g_blk_vptr) {
        std::free(g_blk_vptr);
        g_blk_vptr = nullptr;
    }
    if (g_prov_inst) {
        std::free(g_prov_inst);
        g_prov_inst = nullptr;
    }
    if (g_blk_inst) {
        std::free(g_blk_inst);
        g_blk_inst = nullptr;
    }
    g_publish_deferred = false;
    g_ioreg_u64.clear();
    {
        std::lock_guard<std::mutex> lg(g_log_m);
        g_klogs.clear();
    }
}

std::string find_chunk_klog() {
    std::lock_guard<std::mutex> lg(g_log_m);
    for (const auto &line : g_klogs) {
        if (line.find("adaptive write chunking enabled:") != std::string::npos) return line;
    }
    return {};
}

bool boot_with(const std::map<std::string, uint32_t> &args, bool poison_alloc) {
    teardown_driver();
    g_boot_args = args;
    g_poison_alloc = poison_alloc;
    g_hw = new MockHw();
    const bool ok = register_nvme();
    CHECK(!g_publish_deferred);
    return ok;
}

#ifdef EXPECT_BS_BASELINE_DEFECT
void verify_baseline_bs_defect() {
    g_case = "baseline_bo_bs_defect_pace0";
    CHECK(boot_with({{"malum_nvme_bg_chunk_kb", 256u}, {"malum_nvme_lowqd_spin_us", 1u}}, true));
    CHECK(g_nvme != nullptr);
    CHECK(g_nvme->tail_cfg.bg_chunk_bytes == 256u * 1024u);
    CHECK(g_nvme->tail_cfg.bg_fg_window == 0u);
    CHECK(g_nvme->tail_cfg.fg_reserve == 0u);
    CHECK(g_nvme->tail_cfg.fg_grace_us == 0u);
    CHECK(g_nvme->tail_cfg.bg_starve_us == 0u);
    CHECK(g_nvme->tail_cfg.bg_pace_us == 0u);
    CHECK(g_nvme->tail_cfg.bg_credit_bytes == 0u);
    CHECK(g_nvme->tail_cfg.bg_credit_min_bytes == 0u);
    CHECK(g_nvme->tail_cfg.fg_target_us == 0u);
    CHECK(g_nvme->tail_cfg.fg_recover_us == 0u);
    CHECK(g_nvme->tail_cfg.fg_recover_streak == 0u);
    CHECK(g_nvme->tail_cfg.congested_hold_us == 0u);
    CHECK(g_nvme->tail_cfg.bg_debt_max_us == 0u);
    CHECK(find_chunk_klog().find(
              "chunk=256KiB bg_win=0 fg_res=0 grace=0us starve=0us pace=0us credit=0KiB min_chunk=0KiB "
              "fg_tgt=0us max_debt=0us") != std::string::npos);

    g_case = "baseline_bo_bs_defect_pace80";
    CHECK(boot_with(
        {{"malum_nvme_bg_chunk_kb", 256u}, {"malum_nvme_lowqd_spin_us", 1u}, {"malum_nvme_bg_pace_us", 80u}},
        true));
    CHECK(g_nvme != nullptr);
    CHECK(g_nvme->tail_cfg.bg_pace_us == 80u);
    CHECK(g_nvme->tail_cfg.bg_debt_max_us == 80u);
    CHECK(g_nvme->tail_cfg.fg_target_us == 0u);
    CHECK(g_nvme->tail_cfg.bg_credit_bytes == 0u);
    CHECK(g_nvme->tail_cfg.bg_credit_min_bytes == 0u);
    CHECK(g_nvme->tail_cfg.bg_starve_us == 0u);
    CHECK(g_nvme->tail_cfg.congested_hold_us == 0u);
    CHECK(find_chunk_klog().find(
              "chunk=256KiB bg_win=0 fg_res=0 grace=0us starve=0us pace=80us credit=0KiB min_chunk=0KiB "
              "fg_tgt=0us max_debt=80us") != std::string::npos);
    teardown_driver();
}
#else

void test_disabled_and_default() {
    for (bool poison : {true, false}) {
        g_case = poison ? "default_poison" : "default_zero";
        CHECK(boot_with({}, poison));
        CHECK(g_nvme != nullptr);
        CHECK(g_nvme->tail_cfg.enabled());
        CHECK(!g_nvme->tail_cfg.pace_enabled());
        CHECK(g_nvme->tail_cfg.bg_chunk_bytes == 256u * 1024u);
        CHECK(g_nvme->lowqd_spin.configured_us() == 1u);
        CHECK(g_nvme->dc_ivac_mode == 2u);
        CHECK(g_nvme->irq_wanted);

        g_case = poison ? "disabled_poison" : "disabled_zero";
        CHECK(boot_with({{"malum_nvme_bg_chunk_kb", 0u}}, poison));
        CHECK(g_nvme != nullptr);
        CHECK(!g_nvme->tail_cfg.enabled());
        CHECK(!g_nvme->tail_cfg.pace_enabled());
        CHECK(g_nvme->tail_cfg.hw_slots == kIoSlots);
        CHECK(g_nvme->tail_cfg.bg_chunk_bytes == 0u);
        CHECK(g_ioreg_u64["TailChunkBytes"] == 0ULL);
        CHECK(g_ioreg_u64["TailFgGraceUs"] == 0ULL);
        CHECK(g_ioreg_u64["TailBgFgWindow"] == 0ULL);
        CHECK(find_chunk_klog().empty());

        tail::State st{};
        st.free_slots = 1u;
        st.fg_reads_in_flight = 1u;
        CHECK(tail::can_admit(g_nvme->tail_cfg, st, tail::SlotClass::BgWrite, true, 0ULL));
        CHECK(tail::effective_cmd_max_blocks(g_nvme->tail_cfg, st, true, 512u, 1024u * 1024u) == 2048u);
        CHECK(tail::effective_window(g_nvme->tail_cfg, st, true, 8u) == 8u);

        g_case =
            poison ? "disabled_explicit_zero_with_pace80_poison" : "disabled_explicit_zero_with_pace80_zero";
        CHECK(boot_with({{"malum_nvme_bg_chunk_kb", 0u}, {"malum_nvme_bg_pace_us", 80u}}, poison));
        CHECK(!g_nvme->tail_cfg.enabled());
        CHECK(!g_nvme->tail_cfg.pace_enabled());
        CHECK(g_nvme->tail_cfg.bg_pace_us == 0u);
        CHECK(g_ioreg_u64["TailChunkBytes"] == 0ULL);
        CHECK(g_ioreg_u64["TailFgGraceUs"] == 0ULL);
        CHECK(g_ioreg_u64["TailBgFgWindow"] == 0ULL);
        CHECK(find_chunk_klog().empty());
    }
    teardown_driver();
}

void test_pace0_and_pace80_and_arm3_defaults() {
    for (bool poison : {true, false}) {
        /* Arm 1: 256K pace0 default policy */
        g_case = poison ? "arm1_pace0_poison" : "arm1_pace0_zero";
        CHECK(boot_with({{"malum_nvme_bg_chunk_kb", 256u}, {"malum_nvme_lowqd_spin_us", 1u}}, poison));
        const auto &c0 = g_nvme->tail_cfg;
        CHECK(c0.enabled());
        CHECK(!c0.pace_enabled());
        CHECK(c0.hw_slots == kIoSlots);
        CHECK(c0.bg_chunk_bytes == 256u * 1024u);
        CHECK(c0.bg_fg_window == tail::kDefaultBgFgWindow);
        CHECK(c0.fg_reserve == tail::kDefaultFgReserve);
        CHECK(c0.fg_grace_us == tail::kDefaultFgGraceUs);
        CHECK(c0.bg_starve_us == tail::kDefaultBgStarveUs);
        CHECK(c0.bg_pace_us == 0u);
        CHECK(c0.bg_credit_bytes == tail::kDefaultBgCreditKb * 1024u);
        CHECK(c0.bg_credit_min_bytes == tail::kDefaultBgCreditMinKb * 1024u);
        CHECK(c0.fg_target_us == tail::kDefaultFgTargetUs);
        CHECK(c0.fg_recover_us == tail::kDefaultFgRecoverUs);
        CHECK(c0.fg_recover_streak == tail::kDefaultFgRecoverStreak);
        CHECK(c0.congested_hold_us == tail::kDefaultCongestedHoldUs);
        CHECK(c0.bg_debt_max_us == tail::kDefaultBgDebtMaxUs);
        CHECK(g_nvme->tail_pace.bg_credit_rem_bytes == tail::kDefaultBgCreditKb * 1024u);
        CHECK(g_ioreg_u64["TailChunkBytes"] == 262144ULL);
        CHECK(g_ioreg_u64["TailFgGraceUs"] == 50000ULL);
        CHECK(g_ioreg_u64["TailBgFgWindow"] == 1ULL);
        CHECK(find_chunk_klog().find("chunk=256KiB bg_win=1 fg_res=8 grace=50000us starve=10000us pace=0us "
                                     "credit=2048KiB min_chunk=128KiB fg_tgt=350us max_debt=500us") !=
              std::string::npos);

        /* Arm 2: 256K pace80 default policy */
        g_case = poison ? "arm2_pace80_poison" : "arm2_pace80_zero";
        CHECK(boot_with({{"malum_nvme_bg_chunk_kb", 256u},
                         {"malum_nvme_lowqd_spin_us", 1u},
                         {"malum_nvme_bg_pace_us", 80u}},
                        poison));
        const auto &c80 = g_nvme->tail_cfg;
        CHECK(c80.enabled());
        CHECK(c80.pace_enabled());
        CHECK(c80.hw_slots == kIoSlots);
        CHECK(c80.bg_chunk_bytes == 256u * 1024u);
        CHECK(c80.bg_fg_window == 1u);
        CHECK(c80.fg_reserve == 8u);
        CHECK(c80.fg_grace_us == 50000u);
        CHECK(c80.bg_starve_us == tail::kDefaultBgStarveUs);
        CHECK(c80.bg_pace_us == 80u);
        CHECK(c80.bg_credit_bytes == 2048u * 1024u);
        CHECK(c80.bg_credit_min_bytes == 128u * 1024u);
        CHECK(c80.fg_target_us == 350u);
        CHECK(c80.fg_recover_us == 220u);
        CHECK(c80.fg_recover_streak == 4u);
        CHECK(c80.congested_hold_us == 5000u);
        CHECK(c80.bg_debt_max_us == 500u);
        CHECK(g_nvme->tail_pace.bg_credit_rem_bytes == 2048u * 1024u);
        CHECK(find_chunk_klog().find("chunk=256KiB bg_win=1 fg_res=8 grace=50000us starve=10000us pace=80us "
                                     "credit=2048KiB min_chunk=128KiB fg_tgt=350us max_debt=500us") !=
              std::string::npos);

        /* Arm 3: 256K pace0 explicit valid historical zero overrides (fg_reserve=0, fg_grace_us=0;
         * preserves safe bg_fg_window=1 and anti-starvation bg_starve_us=10000). */
        g_case = poison ? "arm3_pace0_zgrace_poison" : "arm3_pace0_zgrace_zero";
        CHECK(boot_with({{"malum_nvme_bg_chunk_kb", 256u},
                         {"malum_nvme_lowqd_spin_us", 1u},
                         {"malum_nvme_fg_reserve", 0u},
                         {"malum_nvme_fg_grace_us", 0u}},
                        poison));
        const auto &cz = g_nvme->tail_cfg;
        CHECK(cz.enabled());
        CHECK(!cz.pace_enabled());
        CHECK(cz.bg_chunk_bytes == 256u * 1024u);
        CHECK(cz.bg_fg_window == 1u);
        CHECK(cz.fg_reserve == 0u);
        CHECK(cz.fg_grace_us == 0u);
        CHECK(cz.bg_starve_us == tail::kDefaultBgStarveUs);
        CHECK(cz.bg_pace_us == 0u);
        CHECK(g_ioreg_u64["TailChunkBytes"] == 262144ULL);
        CHECK(g_ioreg_u64["TailFgGraceUs"] == 0ULL);
        CHECK(g_ioreg_u64["TailBgFgWindow"] == 1ULL);
        CHECK(find_chunk_klog().find("chunk=256KiB bg_win=1 fg_res=0 grace=0us starve=10000us pace=0us "
                                     "credit=2048KiB min_chunk=128KiB fg_tgt=350us max_debt=500us") !=
              std::string::npos);
    }
    teardown_driver();
}

void test_explicit_overrides_and_invalid_options() {
    g_case = "explicit_valid_overrides";
    CHECK(boot_with({{"malum_nvme_bg_chunk_kb", 512u},
                     {"malum_nvme_bg_fg_window", 2u},
                     {"malum_nvme_fg_reserve", 4u},
                     {"malum_nvme_fg_grace_us", 10000u},
                     {"malum_nvme_bg_starve_us", 15000u},
                     {"malum_nvme_bg_pace_us", 120u},
                     {"malum_nvme_bg_credit_kb", 1024u},
                     {"malum_nvme_bg_credit_min_kb", 64u},
                     {"malum_nvme_fg_target_us", 180u},
                     {"malum_nvme_bg_debt_max_us", 400u}},
                    true));
    const auto &ov = g_nvme->tail_cfg;
    CHECK(ov.bg_chunk_bytes == 512u * 1024u);
    CHECK(ov.bg_fg_window == 2u);
    CHECK(ov.fg_reserve == 4u);
    CHECK(ov.fg_grace_us == 10000u);
    CHECK(ov.bg_starve_us == 15000u);
    CHECK(ov.bg_pace_us == 120u);
    CHECK(ov.bg_credit_bytes == 1024u * 1024u);
    CHECK(ov.bg_credit_min_bytes == 64u * 1024u);
    CHECK(ov.fg_target_us == 180u);
    CHECK(ov.fg_recover_us == 90u); /* 220 > 180 -> clamped to target / 2 */
    CHECK(ov.fg_recover_streak == 4u);
    CHECK(ov.congested_hold_us == 5000u);
    CHECK(ov.bg_debt_max_us == 400u);
    CHECK(g_nvme->tail_pace.bg_credit_rem_bytes == 1024u * 1024u);

    g_case = "explicit_credit_zero_valid";
    CHECK(boot_with(
        {{"malum_nvme_bg_chunk_kb", 256u}, {"malum_nvme_bg_pace_us", 80u}, {"malum_nvme_bg_credit_kb", 0u}},
        true));
    CHECK(g_nvme->tail_cfg.bg_credit_bytes == 0u);
    CHECK(g_nvme->tail_pace.bg_credit_rem_bytes == 0u);
    CHECK(g_nvme->tail_cfg.fg_target_us == 350u);
    CHECK(g_nvme->tail_cfg.bg_debt_max_us == 500u);

    g_case = "invalid_low_options_rejected_preserve_defaults";
    CHECK(boot_with({{"malum_nvme_bg_chunk_kb", 256u},
                     {"malum_nvme_bg_fg_window", 0u},
                     {"malum_nvme_fg_reserve", 16u},
                     {"malum_nvme_fg_grace_us", 500001u},
                     {"malum_nvme_bg_starve_us", 0u},
                     {"malum_nvme_bg_pace_us", 5u}, /* sanitized -> 20 */
                     {"malum_nvme_bg_credit_kb", 128u},
                     {"malum_nvme_bg_credit_min_kb", 32u},
                     {"malum_nvme_fg_target_us", 50u},
                     {"malum_nvme_bg_debt_max_us", 10u}},
                    true));
    const auto &inv_lo = g_nvme->tail_cfg;
    CHECK(inv_lo.bg_fg_window == tail::kDefaultBgFgWindow);
    CHECK(inv_lo.fg_reserve == tail::kDefaultFgReserve);
    CHECK(inv_lo.fg_grace_us == tail::kDefaultFgGraceUs);
    CHECK(inv_lo.bg_starve_us == tail::kDefaultBgStarveUs);
    CHECK(inv_lo.bg_pace_us == tail::kMinBgPaceUs);
    CHECK(inv_lo.bg_credit_bytes == tail::kDefaultBgCreditKb * 1024u);
    CHECK(inv_lo.bg_credit_min_bytes == tail::kDefaultBgCreditMinKb * 1024u);
    CHECK(inv_lo.fg_target_us == tail::kDefaultFgTargetUs);
    CHECK(inv_lo.fg_recover_us == tail::kDefaultFgRecoverUs);
    CHECK(inv_lo.bg_debt_max_us == tail::kDefaultBgDebtMaxUs);

    g_case = "invalid_high_options_rejected_preserve_defaults";
    CHECK(boot_with({{"malum_nvme_bg_chunk_kb", 256u},
                     {"malum_nvme_bg_fg_window", 5u},
                     {"malum_nvme_bg_starve_us", 250001u},
                     {"malum_nvme_bg_pace_us", 999u}, /* sanitized -> 500 */
                     {"malum_nvme_bg_credit_kb", 9000u},
                     {"malum_nvme_bg_credit_min_kb", 512u},
                     {"malum_nvme_fg_target_us", 3000u},
                     {"malum_nvme_bg_debt_max_us", 3000u}},
                    true));
    const auto &inv_hi = g_nvme->tail_cfg;
    CHECK(inv_hi.bg_fg_window == tail::kDefaultBgFgWindow);
    CHECK(inv_hi.bg_starve_us == tail::kDefaultBgStarveUs);
    CHECK(inv_hi.bg_pace_us == tail::kMaxBgPaceUs);
    CHECK(inv_hi.bg_credit_bytes == tail::kDefaultBgCreditKb * 1024u);
    CHECK(inv_hi.bg_credit_min_bytes == tail::kDefaultBgCreditMinKb * 1024u);
    CHECK(inv_hi.fg_target_us == tail::kDefaultFgTargetUs);
    CHECK(inv_hi.bg_debt_max_us == tail::kDefaultBgDebtMaxUs);
    teardown_driver();
}

void audit_fairness_arm(const char *label, const std::map<std::string, uint32_t> &args, bool expect_pace) {
    g_case = label;
    CHECK(boot_with(args, true));
    NvmeDriver &d = *g_nvme;

    /* 1. Quiet BG write phase (no FG reads): must NEVER spuriously throttle or pace! */
    for (int i = 0; i < 64; ++i) {
        int s = acquire_slot(d, tail::SlotClass::BgWrite, true);
        CHECK(s >= 0);
        if (s >= 0) release_slot(d, s, 256u * 1024u);
    }
    CHECK(d.tail_bg_throttled == 0ULL);
    CHECK(d.tail_bg_paced == 0ULL);

    /* 2. 6-thread mixed contention fairness audit on the REAL register_nvme()-initialized driver. */
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> fg_done{0}, bg1_done{0}, bg2_done{0}, fl_done{0}, bulk_done{0};
    std::atomic<uint64_t> max_bg_wait_us{0};

    auto run_fg = [&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(120));
            release_slot(d, s);
            fg_done.fetch_add(1ULL, std::memory_order_relaxed);
        }
    };
    auto run_bg = [&](std::atomic<uint64_t> &cnt) {
        while (!stop.load(std::memory_order_acquire)) {
            const uint64_t t0 = now_usec();
            int s = acquire_slot(d, tail::SlotClass::BgWrite, true);
            const uint64_t wait_us = now_usec() - t0;
            uint64_t prev = max_bg_wait_us.load(std::memory_order_relaxed);
            while (wait_us > prev && !max_bg_wait_us.compare_exchange_weak(prev, wait_us)) {
            }
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            release_slot(d, s, 256u * 1024u);
            cnt.fetch_add(1ULL, std::memory_order_relaxed);
        }
    };
    auto run_flush = [&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::FgPriority, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(80));
            release_slot(d, s);
            fl_done.fetch_add(1ULL, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    };
    auto run_bulk = [&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::Bulk, false);
            if (s < 0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(150));
            release_slot(d, s);
            bulk_done.fetch_add(1ULL, std::memory_order_relaxed);
        }
    };

    std::thread t_fg1(run_fg), t_fg2(run_fg), t_bg1(run_bg, std::ref(bg1_done)),
        t_bg2(run_bg, std::ref(bg2_done)), t_fl(run_flush), t_bulk(run_bulk);
    std::this_thread::sleep_for(std::chrono::milliseconds(160));
    stop.store(true, std::memory_order_release);
    /* Exercise mid-flight offline wakeup under contention. */
    {
        platform::ScopedIoLock guard(d.lock);
        __atomic_store_n(&d.online, false, __ATOMIC_RELEASE);
        wake_offline_waiters_locked(d);
    }
    t_fg1.join();
    t_fg2.join();
    t_bg1.join();
    t_bg2.join();
    t_fl.join();
    t_bulk.join();

    CHECK(fg_done.load() > 20ULL);
    CHECK(bg1_done.load() > 10ULL);
    CHECK(bg2_done.load() > 10ULL);
    CHECK(fl_done.load() > 5ULL);
    CHECK(bulk_done.load() > 20ULL);
    CHECK(max_bg_wait_us.load() < 16700ULL);
    if (!expect_pace) {
        CHECK(d.tail_bg_paced == 0ULL);
    }
    std::printf(
        "fairness[%s]: fg=%llu bg1=%llu bg2=%llu fl=%llu bulk=%llu max_bg_wait_us=%llu "
        "throt=%llu paced=%llu promo=%llu\n",
        label, static_cast<unsigned long long>(fg_done.load()),
        static_cast<unsigned long long>(bg1_done.load()), static_cast<unsigned long long>(bg2_done.load()),
        static_cast<unsigned long long>(fl_done.load()), static_cast<unsigned long long>(bulk_done.load()),
        static_cast<unsigned long long>(max_bg_wait_us.load()),
        static_cast<unsigned long long>(d.tail_bg_throttled),
        static_cast<unsigned long long>(d.tail_bg_paced),
        static_cast<unsigned long long>(d.tail_bg_promoted));
    teardown_driver();
}

void test_fairness_all_three_arms() {
    audit_fairness_arm("arm1_pace0", {{"malum_nvme_bg_chunk_kb", 256u}, {"malum_nvme_lowqd_spin_us", 1u}},
                       false);
    audit_fairness_arm(
        "arm2_pace80",
        {{"malum_nvme_bg_chunk_kb", 256u}, {"malum_nvme_lowqd_spin_us", 1u}, {"malum_nvme_bg_pace_us", 80u}},
        true);
    audit_fairness_arm("arm3_pace0_zgrace",
                       {{"malum_nvme_bg_chunk_kb", 256u},
                        {"malum_nvme_lowqd_spin_us", 1u},
                        {"malum_nvme_fg_reserve", 0u},
                        {"malum_nvme_fg_grace_us", 0u}},
                       false);
}
#endif

} // namespace

int main() {
#ifdef EXPECT_BS_BASELINE_DEFECT
    verify_baseline_bs_defect();
    if (g_failures.load() != 0) return 1;
    std::printf("nvme_by_baseline_defect_reproduced: OK\n");
#else
    test_disabled_and_default();
    test_pace0_and_pace80_and_arm3_defaults();
    test_explicit_overrides_and_invalid_options();
    test_fairness_all_three_arms();
    if (g_failures.load() != 0) return 1;
    std::printf("nvme_by_tail_config_init: OK\n");
#endif
    return 0;
}
