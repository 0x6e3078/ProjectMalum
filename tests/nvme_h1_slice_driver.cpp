// SPDX-License-Identifier: MIT
/* Host verification suite for Slice H1 (H1a-H1f) over AU:
 * Compiles REAL H1 functions from drivers/bcm2712/nvme_bcm2712.cpp + MIT headers
 * (nvme_cpu_slayer.hpp, nvme_frontier_opt.hpp, nvme_host_memory.hpp,
 * nvme_io_slots.hpp, irq_wait.hpp) natively and under zero-suppression TSAN. */

#include <atomic>
#include <chrono>
#include <condition_variable>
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
namespace w2 = malum::nvme::w2;
namespace frontier = malum::nvme::frontier;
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

std::atomic<int> g_live_dma{0};
std::atomic<int> g_zero_and_clean_calls{0};

void *kpi_IOMallocData(size_t n) {
    return std::calloc(1, n);
}
void kpi_IOFreeData(void *p, size_t) {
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
void dsb_ishst() {
    std::atomic_thread_fence(std::memory_order_release);
}

struct OSObject {};
struct IOMemoryDescriptor {
    uint64_t pa = 0;
    uint64_t seg_len = 0;
};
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

std::map<std::string, uint64_t> g_u64_props;
std::map<std::string, bool> g_bool_props;
std::map<std::string, uint32_t> g_boot_args;

void kpi_IORegistryEntry_setPropStr(IOService *, const char *, const char *) {}
void kpi_IORegistryEntry_setPropU64(IOService *, const char *k, uint64_t v, uint32_t) {
    g_u64_props[k] = v;
}
void kpi_IORegistryEntry_setPropBool(IOService *, const char *k, bool v) {
    g_bool_props[k] = v;
}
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
bool kpi_PE_parse_boot_argn(const char *name, void *out, int len) {
    auto it = g_boot_args.find(name);
    if (it == g_boot_args.end()) return false;
    if (len >= 4) {
        std::memcpy(out, &it->second, sizeof(uint32_t));
        return true;
    }
    return false;
}
void publish_smart_props(IOService *, const SmartHealth &) noexcept {}

constexpr uint64_t kMaxDramPhys = 0x200000000ULL;
bool g_ptovirt_null = false;
uintptr_t kpi_ml_static_ptovirt(uint64_t pa) {
    if (g_ptovirt_null) return 0u;
    return static_cast<uintptr_t>(pa);
}

namespace request_memory {
uint64_t segment(IOMemoryDescriptor *buf, uint64_t, uint64_t *len) {
    *len = buf->seg_len;
    return buf->pa;
}
} // namespace request_memory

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

constexpr IOReturn kIOReturnSuccess = 0, kIOReturnOffline = -1, kIOReturnIOError = -2;

struct KernelWait {
    std::mutex m;
    std::condition_variable cv;
    bool init() { return true; }
    uint64_t now_us() const { return now_usec(); }
    void pause(uint64_t) const { std::this_thread::yield(); }
    static bool may_sleep() { return true; }
    int lock() {
        m.lock();
        return 0;
    }
    void unlock(int) { m.unlock(); }
    bool prepare(void *, uint32_t) { return true; }
    void block() {
        std::unique_lock<std::mutex> lk(m);
        cv.wait_for(lk, std::chrono::microseconds(200));
    }
    void wake(void *) { cv.notify_all(); }
};
using DeviceInterrupt = malum::InterruptWait<KernelWait>;

struct MockHw {
    std::mutex m;
    bool link = true;
    bool map_posted_fails = false;
    uint32_t cap_mpsmin = 0u;
    uint32_t cap_mqes = 0x3FFu;
    uint8_t mdts = 5u;
    uint8_t npss = 2u;
    uint8_t apsta = 1u;
    bool supports_trim = true;
    uint32_t hmpre_pages = 4096u;
    uint32_t hmmin_pages = 1024u;
    uint32_t hmminds_pages = 16u;
    bool apst_reject = false;
    bool ps0_reject = false;
    bool hmb_mr1_reject = false;
    bool hmb_mr0_reject = false;
    bool hmb_timeout = false;
    bool bme_enabled = false;
    uint32_t cc = 0u;
    bool ready = false;
    uint64_t asq = 0, acq = 0;
    uint16_t admin_tail = 0, admin_cq = 0;
    uint8_t admin_phase = 1;
    int posted_db_writes = 0;
    int nonposted_db_writes = 0;
    int apst_cmds = 0;
    int ps0_cmds = 0;
    int hmb_mr1_cmds = 0;
    int hmb_mr0_cmds = 0;
};
MockHw *g_hw = nullptr;

struct MmioRegion {
    bool mapped = false;
    bool is_posted = false;
    uint32_t base_off = 0u;
    bool map(uint64_t, size_t) {
        mapped = true;
        is_posted = false;
        base_off = 0u;
        return true;
    }
    bool map_posted(uint64_t, size_t) {
        if (g_hw && g_hw->map_posted_fails) {
            mapped = false;
            return false;
        }
        mapped = true;
        is_posted = true;
        base_off = 0x1000u;
        return true;
    }
    bool valid() const { return mapped; }
    uint32_t rd32(uint32_t off) const;
    void wr32(uint32_t off, uint32_t v) const;
    void wr32_posted(uint32_t off, uint32_t v) const {
        if (g_hw) ++g_hw->posted_db_writes;
        wr32(base_off + off, v);
    }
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
        g_live_dma.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    void release() {
        if (!allocated) return;
        allocated = false;
        std::free(reinterpret_cast<void *>(uncached_va));
        uncached_va = 0;
        phys = 0;
        size_bytes = 0;
        g_live_dma.fetch_sub(1, std::memory_order_relaxed);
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
        g_live_dma.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    void zero_and_clean() { g_zero_and_clean_calls.fetch_add(1, std::memory_order_relaxed); }
    void release() {
        if (!allocated) return;
        allocated = false;
        phys = 0;
        g_live_dma.fetch_sub(1, std::memory_order_relaxed);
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
    const uint64_t cap = timeout_us > 10000ULL ? 10000ULL : timeout_us;
    const uint64_t start = now_usec();
    for (;;) {
        if (pred()) return true;
        if (now_usec() - start >= cap) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(20));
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
    if (off == 0x04u) return g_hw->bme_enabled ? 0x00100006u : 0x00100002u;
    if (off == 0x08u) return 0x01080200u; /* NVMe class code */
    if (off == 0x10u) return 0x00000004u; /* 64-bit BAR0 */
    return 0u;
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) {
    std::lock_guard held(g_hw->m);
    if (off == 0x04u) g_hw->bme_enabled = (v & 4u) != 0u;
}
bool setup_pcie1_msi(MmioRegion &, uint32_t, void (*)(void *, uint32_t), void *, uint32_t *, uint64_t *) {
    return false;
}
} // namespace pcie

#include "nvme_h1_types.inc"

static NvmeDriver *g_nvme = nullptr;
static DeviceInterrupt g_irq{};
static CustomMetaClass g_prov_meta{};
static CustomMetaClass g_blk_meta{};
static uint64_t *g_prov_vptr = nullptr;
static uint64_t *g_blk_vptr = nullptr;
static void *g_prov_inst = nullptr;
static void *g_blk_inst = nullptr;
[[maybe_unused]] static bool g_publish_deferred = false;
static SmartRefreshPolicy g_smart_policy{};

void wake_done_locked(NvmeDriver &) noexcept {}
void wake_offline_waiters_locked(NvmeDriver &) noexcept {}
void drain_io(NvmeDriver &, uint64_t) noexcept {}
void reap_io_locked(NvmeDriver &) noexcept;
bool sample_health_locked(NvmeDriver &, uint64_t, bool &) noexcept {
    return false;
}
storage::gpt::Partitions probe_nvme_partitions(NvmeDriver &) noexcept {
    return {};
}

/* Hooks for direct_rw_fast_4k testing */
struct Fast4kHooks {
    int slot_to_return = 0;
    tail::SlotClass last_cls = tail::SlotClass::FgSmallRead;
    bool last_is_bg_write = false;
    uint64_t last_lowqd_read_bytes = 0;
    bool await_ok = true;
    int release_calls = 0;
} g_fast4k;

int try_acquire_slot(NvmeDriver &d, tail::SlotClass cls, bool is_bg_write) noexcept {
    if (!__atomic_load_n(&d.online, __ATOMIC_ACQUIRE)) return -2;
    g_fast4k.last_cls = cls;
    g_fast4k.last_is_bg_write = is_bg_write;
    return g_fast4k.slot_to_return;
}
int acquire_slot(NvmeDriver &d, tail::SlotClass cls, bool is_bg_write) noexcept {
    return try_acquire_slot(d, cls, is_bg_write);
}
bool await_io(NvmeDriver &, int, uint64_t, uint64_t lowqd_read_bytes = 0ULL) noexcept {
    g_fast4k.last_lowqd_read_bytes = lowqd_read_bytes;
    return g_fast4k.await_ok;
}
bool aborted(NvmeDriver &, int) noexcept {
    return false;
}
void reset_tail_pace_locked(NvmeDriver &) noexcept {}
void release_slot(NvmeDriver &, int, uint32_t = 0u) noexcept {
    ++g_fast4k.release_calls;
}

#include "nvme_h1.inc"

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
    if (off == kPcieCapLinkStatusOff) return (3u | (1u << 4)) << 16;
    if (off == kRegCapLo) return (1u << 24) | (g_hw->cap_mqes & 0xFFFFu);
    if (off == kRegCapHi) return (g_hw->cap_mpsmin & 0xFu) << 16;
    if (off == kRegVs) return 0x00010400u;
    if (off == kRegCc) return g_hw->cc;
    if (off == kRegCsts) return g_hw->ready ? 1u : 0u;
    return 0u;
}

void MmioRegion::wr32(uint32_t off, uint32_t v) const {
    std::lock_guard held(g_hw->m);
    if (!is_posted && off >= kRegDoorbellBase) ++g_hw->nonposted_db_writes;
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
        if (c.opc == kAdminIdentify) {
            auto *buf = reinterpret_cast<uint8_t *>(c.prp1);
            std::memset(buf, 0, 4096u);
            if (c.cdw10 == 1u) {
                std::memcpy(buf + 24u, "H1-TEST-NVME", 12u);
                buf[77u] = g_hw->mdts;
                buf[263u] = g_hw->npss;
                buf[265u] = g_hw->apsta;
                std::memcpy(buf + 272u, &g_hw->hmpre_pages, 4u);
                std::memcpy(buf + 276u, &g_hw->hmmin_pages, 4u);
                uint16_t hmmaxd = 16u;
                std::memcpy(buf + 340u, &hmmaxd, 2u);
                std::memcpy(buf + 332u, &g_hw->hmminds_pages, 4u);
                uint16_t oncs = g_hw->supports_trim ? 4u : 0u;
                std::memcpy(buf + 520u, &oncs, 2u);
            } else {
                uint64_t nsze = 1048576ULL;
                std::memcpy(buf, &nsze, 8u);
                buf[130u] = 12u; /* 4096B sector */
            }
            post_admin_cqe(*g_hw, c.cid, 0u);
        } else if (c.opc == kAdminSetFeatures && c.cdw10 == hmb::kFeatureId) {
            if (g_hw->hmb_timeout) return;
            const bool mr = (c.cdw11 & 2u) != 0u; /* NVMe HMB Memory Return (MR) bit 1 */
            if (mr) {
                ++g_hw->hmb_mr1_cmds;
                post_admin_cqe(*g_hw, c.cid, g_hw->hmb_mr1_reject ? 1u : 0u);
            } else {
                ++g_hw->hmb_mr0_cmds;
                post_admin_cqe(*g_hw, c.cid, g_hw->hmb_mr0_reject ? 1u : 0u);
            }
        } else if (c.opc == kAdminSetFeatures && c.cdw10 == kFeatApst) {
            ++g_hw->apst_cmds;
            post_admin_cqe(*g_hw, c.cid, g_hw->apst_reject ? 1u : 0u);
        } else if (c.opc == kAdminSetFeatures && c.cdw10 == kFeatPowerManagement) {
            ++g_hw->ps0_cmds;
            post_admin_cqe(*g_hw, c.cid, g_hw->ps0_reject ? 1u : 0u);
        } else {
            post_admin_cqe(*g_hw, c.cid, 0u);
        }
    }
}

void reset_env(const char *name, MockHw &hw) {
    g_case = name;
    g_hw = &hw;
    g_nvme = nullptr;
    g_u64_props.clear();
    g_bool_props.clear();
    g_boot_args.clear();
    g_zero_and_clean_calls.store(0, std::memory_order_relaxed);
    g_ptovirt_null = false;
    g_fast4k = {};
}

/* 1. H1a: VptrCache hit/miss/fallback + concurrent TSAN safety */
void test_vptr_cache_tsan() {
    g_case = "H1a VptrCache hit/miss/TSAN";
    w2::VptrCache cache{};
    CHECK(!cache.matches(0x1000u));
    cache.record(0x1000u);
    CHECK(cache.matches(0x1000u));
    CHECK(!cache.matches(0x2000u));

    std::atomic<bool> stop{false};
    std::thread writer([&] {
        for (uint64_t i = 1; i <= 5000; ++i) {
            cache.record(0x1000u + (i & 3u) * 8u);
        }
        stop.store(true, std::memory_order_release);
    });
    uint64_t hits = 0;
    while (!stop.load(std::memory_order_acquire)) {
        if (cache.matches(0x1000u)) ++hits;
    }
    writer.join();
    CHECK(hits > 0 || cache.matches(0x1000u) || cache.matches(0x1008u) || cache.matches(0x1010u) ||
          cache.matches(0x1018u));
}

/* 2. H1e: DC IVAC 64B alignment + zero-map gate + DC CIVAC fallback */
void test_dc_ivac_gate() {
    g_case = "H1e DC IVAC alignment + zero-map gate";
    CHECK(!w2::can_use_post_read_dc_ivac(false, true, 0x1000u, 4096u));
    CHECK(!w2::can_use_post_read_dc_ivac(true, false, 0x1000u, 4096u));
    CHECK(w2::can_use_post_read_dc_ivac(true, true, 0x1000u, 4096u));
    CHECK(w2::can_use_post_read_dc_ivac(true, true, 0x1040u, 64u));
    CHECK(!w2::can_use_post_read_dc_ivac(true, true, 0x1020u, 64u));   /* unaligned PA */
    CHECK(!w2::can_use_post_read_dc_ivac(true, true, 0x1000u, 96u));   /* unaligned len */
    CHECK(!w2::can_use_post_read_dc_ivac(true, true, 0x1000u, 0u));    /* zero len */
    CHECK(!w2::can_use_pre_read_dc_ivac(false, true, 0x1000u, 4096u)); /* mode 1: pre-read off */
    CHECK(w2::can_use_pre_read_dc_ivac(true, true, 0x1000u, 4096u));   /* mode 2: pre-read on */
    CHECK(!w2::can_use_pre_read_dc_ivac(true, true, 0x1001u, 4096u));  /* unaligned fallback */
}

/* 3. H1d: direct_rw_fast_4k + FUA bit 30 + AE lowqd_read_bytes + X FG signal + AN quarantine */
void test_direct_rw_fast_4k() {
    MockHw hw{};
    reset_env("H1d direct_rw_fast_4k + FUA + AE + X + AN", hw);
    CHECK(register_nvme());
    NvmeDriver &d = *g_nvme;
    d.dc_ivac_mode = 2u;

    alignas(4096) uint8_t page_buf[4096]{};
    IOMemoryDescriptor md{reinterpret_cast<uint64_t>(page_buf), 4096u};
    if (md.pa >= kMaxDramPhys) {
        /* Host ASLR virtual addresses can exceed 8 GiB; use a synthetic PA below kMaxDramPhys */
        md.pa = 0x10000000ULL;
    }

    /* Aligned 4 KiB read with FUA=true */
    uint64_t moved = 0;
    bool fell_back = false;
    g_fast4k = {};
    CHECK(direct_rw_fast_4k(d, &md, 100u, 1u, false, true, moved, fell_back) == kIOReturnSuccess);
    CHECK(!fell_back);
    CHECK(moved == 4096u);
    CHECK(g_fast4k.last_cls == tail::SlotClass::FgSmallRead);
    CHECK(!g_fast4k.last_is_bg_write);
    CHECK(g_fast4k.last_lowqd_read_bytes == 4096u);
    CHECK(g_fast4k.release_calls == 1);
    CHECK(d.fast_4k_hits == 1u);
    CHECK(d.dc_ivac_aligned_hits == 2u); /* pre + post IVAC */
    const NvmeSqe &sqe_r = d.io_q.sq_dma.as<NvmeSqe>()[0];
    CHECK(sqe_r.opc == kIoRead);
    CHECK(sqe_r.nsid == 1u);
    CHECK(sqe_r.cdw10 == 100u);
    CHECK((sqe_r.cdw12 & kNvmeRwFuaBit) != 0u); /* FUA bit 30 preserved */

    /* Aligned 4 KiB write with FUA=true */
    moved = 0;
    fell_back = false;
    g_fast4k = {};
    CHECK(direct_rw_fast_4k(d, &md, 200u, 1u, true, true, moved, fell_back) == kIOReturnSuccess);
    CHECK(!fell_back);
    CHECK(moved == 4096u);
    CHECK(g_fast4k.last_lowqd_read_bytes == 0u);
    const NvmeSqe &sqe_w = d.io_q.sq_dma.as<NvmeSqe>()[1];
    CHECK(sqe_w.opc == kIoWrite);
    CHECK(sqe_w.cdw10 == 200u);
    CHECK((sqe_w.cdw12 & kNvmeRwFuaBit) != 0u);

    /* Unaligned PA -> clean fallback */
    IOMemoryDescriptor unaligned{0x10000040ULL, 4096u};
    fell_back = false;
    CHECK(direct_rw_fast_4k(d, &unaligned, 10u, 1u, false, false, moved, fell_back) == kIOReturnSuccess);
    CHECK(fell_back);

    /* Short segment -> clean fallback */
    IOMemoryDescriptor short_seg{0x10000000ULL, 2048u};
    fell_back = false;
    CHECK(direct_rw_fast_4k(d, &short_seg, 10u, 1u, false, false, moved, fell_back) == kIOReturnSuccess);
    CHECK(fell_back);

    /* AN quarantine/offline -> kIOReturnIOError without issuing */
    __atomic_store_n(&d.online, false, __ATOMIC_RELEASE);
    fell_back = false;
    CHECK(direct_rw_fast_4k(d, &md, 10u, 1u, false, false, moved, fell_back) == kIOReturnIOError);
    CHECK(!fell_back);
}

/* 4. H1c: reap_fast + PackedCqHeadPhase + Dekker zero-waiter wakeup under TSAN */
void test_fast_barriers_and_dekker_tsan() {
    g_case = "H1c reap_fast + PackedCqHeadPhase + Dekker TSAN";
    slots::Table<8> tbl{};
    NvmeCqe cq[16]{};
    uint16_t head = 0;
    uint8_t phase = 1;
    frontier::PackedCqHeadPhase packed{};
    packed.store_release(head, phase != 0u);

    /* Issue 3 slots and post CQEs */
    for (int i = 0; i < 3; ++i) {
        int s = tbl.try_acquire();
        CHECK(s == i);
        uint16_t cid = tbl.issue(s);
        cq[i].cid = cid;
        __atomic_store_n(&cq[i].status, static_cast<uint16_t>(phase), __ATOMIC_RELEASE);
    }
    {
        const auto hp = packed.load_acquire();
        const uint16_t st = __atomic_load_n(&cq[hp.head].status, __ATOMIC_ACQUIRE);
        CHECK((st & 1u) == (hp.phase ? 1u : 0u));
    }
    uint32_t strays = 0u;
    uint64_t completed_mask = 0ULL;
    uint32_t reaped = slots::reap_fast(
        cq, 16u, head, phase, tbl, strays,
        []() noexcept { std::atomic_thread_fence(std::memory_order_acquire); },
        []() noexcept { std::atomic_thread_fence(std::memory_order_acquire); }, &completed_mask);
    CHECK(reaped == 3u && head == 3u && phase == 1u && strays == 0u && completed_mask == 0x7ULL);
    packed.store_release(head, phase != 0u);
    {
        const auto hp = packed.load_acquire();
        const uint16_t st = __atomic_load_n(&cq[hp.head].status, __ATOMIC_ACQUIRE);
        CHECK((st & 1u) != (hp.phase ? 1u : 0u));
    }

    /* Dekker zero-waiter wakeup stress under TSAN: 0 lost wakeups */
    DeviceInterrupt irq{};
    CHECK(irq.enable());
    std::atomic<uint32_t> counter{0};
    constexpr uint32_t kIters = 1000u;

    /* Zero-waiter fast path should not deadlock or race */
    for (int i = 0; i < 100; ++i)
        irq.signal();

    std::thread producer([&] {
        for (uint32_t i = 1; i <= kIters; ++i) {
            counter.store(i, std::memory_order_release);
            irq.signal();
        }
    });
    for (uint32_t target = 1; target <= kIters; ++target) {
        while (counter.load(std::memory_order_acquire) < target) {
            const uint32_t t = irq.ticket();
            if (counter.load(std::memory_order_acquire) >= target) break;
            (void)irq.sleep(t, 50000u);
        }
        CHECK(counter.load(std::memory_order_acquire) >= target);
    }
    producer.join();
    CHECK(irq.sleeping_waiters() == 0u);
}

/* 5. H1f: HMMINDS rounding, 64 MiB cap, 3-stage HMB recovery, MDTS==0, CAP.MPSMIN/MQES, APSTA/NPSS, 1:1 props */
void test_h1f_facts_and_ioreg_binding() {
    /* FACT-02: HMMINDS rounding */
    g_case = "FACT-02 HMMINDS round_down_multiple";
    CHECK(hmb::round_down_multiple(100u, 16u) == 96u);
    CHECK(hmb::round_down_multiple(16u, 16u) == 16u);
    CHECK(hmb::round_down_multiple(15u, 16u) == 0u);
    CHECK(hmb::round_down_multiple(100u, 0u) == 0u);

    /* FACT-05: CAP.MPSMIN != 0 aborts cleanly before DMA ring allocation/exposure */
    {
        MockHw hw{};
        hw.cap_mpsmin = 1u;
        reset_env("FACT-05 CAP.MPSMIN != 0 aborts", hw);
        const int live_before = g_live_dma.load();
        CHECK(!register_nvme());
        CHECK(g_nvme == nullptr);
        CHECK(g_live_dma.load() == live_before);
    }

    /* FACT-05: CAP.MQES + 1 clamps I/O queue depth */
    {
        MockHw hw{};
        hw.cap_mqes = 15u; /* 16 entries < kIoQDepth (64) */
        reset_env("FACT-05 CAP.MQES clamp", hw);
        CHECK(register_nvme());
        CHECK(g_nvme->io_q.depth == 16u);
    }

    /* FACT-04: MDTS == 0 -> bounded malum_nvme_mdts_kb (default 1024 KiB, custom 512 KiB) */
    {
        MockHw hw{};
        hw.mdts = 0u;
        reset_env("FACT-04 MDTS==0 default 1024 KiB + boot-arg override", hw);
        CHECK(register_nvme());
        CHECK(g_nvme->info.max_transfer_bytes == 1024u * 1024u);
        CHECK(g_u64_props["MalumMdtsEffectiveBytes"] == 1024u * 1024u);

        reset_env("FACT-04 MDTS==0 custom 512 KiB", hw);
        g_boot_args["malum_nvme_mdts_kb"] = 512u;
        CHECK(register_nvme());
        CHECK(g_nvme->info.max_transfer_bytes == 512u * 1024u);
        CHECK(g_u64_props["MalumMdtsEffectiveBytes"] == 512u * 1024u);
    }

    /* FACT-06: APSTA & 1 / NPSS > 0 gating + non-fatal rejection + malum_nvme_apst=1 bypass */
    {
        MockHw hw{};
        hw.apsta = 1u;
        hw.npss = 2u;
        reset_env("FACT-06 APST disable + PS0 pin", hw);
        CHECK(register_nvme());
        CHECK(hw.apst_cmds == 1 && hw.ps0_cmds == 1);
        CHECK(g_bool_props["MalumApstDisabled"] == true);

        /* Non-fatal on CQE rejection */
        MockHw hw2{};
        hw2.apsta = 1u;
        hw2.npss = 2u;
        hw2.apst_reject = true;
        hw2.ps0_reject = true;
        reset_env("FACT-06 APST/PS0 rejection non-fatal", hw2);
        CHECK(register_nvme());
        CHECK(g_bool_props["MalumApstDisabled"] == false);

        /* Gated off when APSTA==0 and NPSS==0 */
        MockHw hw3{};
        hw3.apsta = 0u;
        hw3.npss = 0u;
        reset_env("FACT-06 APSTA==0 NPSS==0 skips commands", hw3);
        CHECK(register_nvme());
        CHECK(hw3.apst_cmds == 0 && hw3.ps0_cmds == 0);

        /* malum_nvme_apst=1 keeps default */
        MockHw hw4{};
        hw4.apsta = 1u;
        hw4.npss = 2u;
        reset_env("FACT-06 malum_nvme_apst=1 bypass", hw4);
        g_boot_args["malum_nvme_apst"] = 1u;
        CHECK(register_nvme());
        CHECK(hw4.apst_cmds == 0 && hw4.ps0_cmds == 0);
        CHECK(g_bool_props["MalumApstDisabled"] == false);
    }

    /* FACT-03: 3-stage non-fatal HMB reset recovery (MR=1 -> zero_and_clean + MR=0 -> HMB-off) */
    {
        MockHw hw{};
        reset_env("FACT-03 3-stage HMB recovery: MR=1 fails -> MR=0 succeeds", hw);
        CHECK(register_nvme());
        CHECK(g_nvme->hmb.enabled);
        hw.hmb_mr1_reject = true;
        hw.hmb_mr0_reject = false;
        g_zero_and_clean_calls.store(0, std::memory_order_relaxed);
        CHECK(nvme_recover_controller_locked(*g_nvme));
        CHECK(hw.hmb_mr1_cmds == 1);
        CHECK(g_zero_and_clean_calls.load() >= 1);
        CHECK(hw.hmb_mr0_cmds == 2); /* 1 initial + 1 recovery */
        CHECK(g_nvme->hmb.enabled);

        /* Both MR=1 and MR=0 rejected -> HMB-off, drive stays online, HMB freed */
        hw.hmb_mr0_reject = true;
        CHECK(nvme_recover_controller_locked(*g_nvme));
        CHECK(!g_nvme->hmb.enabled);
        CHECK(g_nvme->info.hmb_bytes == 0u);
        CHECK(!g_nvme->hmb.list.allocated);
    }

    /* 1:1 boot-arg -> IORegistry binding + posted doorbell fallback */
    {
        MockHw hw{};
        reset_env("1:1 boot-arg -> IORegistry defaults", hw);
        CHECK(register_nvme());
        CHECK(hw.posted_db_writes > 0);
        CHECK(g_bool_props["MalumVptrCache"] == true);
        CHECK(g_bool_props["MalumPostedDoorbell"] == true);
        CHECK(g_bool_props["MalumFastBarriers"] == true);
        CHECK(g_bool_props["MalumFast4kActive"] == true);
        CHECK(g_u64_props["MalumDcIvacMode"] == 2u);
        CHECK(g_u64_props["MalumHmbActiveBytes"] == 4096ULL * 4096ULL);
        CHECK(g_u64_props["MalumUnmapMaxRanges"] == 64u);

        MockHw hw2{};
        hw2.map_posted_fails = true;
        reset_env("1:1 boot-arg -> IORegistry overrides + posted_db fallback", hw2);
        g_boot_args["malum_nvme_vptr_cache"] = 0u;
        g_boot_args["malum_nvme_fast_barriers"] = 0u;
        g_boot_args["malum_nvme_fast_4k"] = 0u;
        g_boot_args["malum_nvme_dc_ivac"] = 1u;
        g_boot_args["malum_nvme_hmb_mb"] = 0u;
        g_boot_args["malum_nvme_unmap"] = 0u;
        CHECK(register_nvme());
        CHECK(hw2.posted_db_writes == 0 && hw2.nonposted_db_writes > 0);
        CHECK(g_bool_props["MalumVptrCache"] == false);
        CHECK(g_bool_props["MalumPostedDoorbell"] == false);
        CHECK(g_bool_props["MalumFastBarriers"] == false);
        CHECK(g_bool_props["MalumFast4kActive"] == false);
        CHECK(g_u64_props["MalumDcIvacMode"] == 1u);
        CHECK(g_u64_props["MalumHmbActiveBytes"] == 0u);
        CHECK(g_u64_props["MalumUnmapMaxRanges"] == 0u);
    }
}

} // namespace

int main() {
    test_vptr_cache_tsan();
    test_dc_ivac_gate();
    test_direct_rw_fast_4k();
    test_fast_barriers_and_dekker_tsan();
    test_h1f_facts_and_ioreg_binding();
    if (g_failures.load() != 0) {
        std::fprintf(stderr, "nvme_h1_slice: %d failure(s)\n", g_failures.load());
        return 1;
    }
    std::printf("nvme_h1_slice: OK\n");
    return 0;
}
