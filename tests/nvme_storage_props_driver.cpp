// SPDX-License-Identifier: MIT
/* Host test: verify MalumPi5NVMe publishes FUA-only IOStorageFeatures ("Force Unit Access" = true,
 * "Barrier" = true, "Unmap") and exact verified IOMaximum{Byte,Block}Count* properties while omitting
 * fabricated Logical/Physical Block Size and speculative IOMaximumSegment* properties. Also compiles
 * the real start_rw, direct_rw, bounced_rw, direct_rw_fast_4k, and blk_doAsyncReadWrite functions from
 * drivers/bcm2712/nvme_bcm2712.cpp to verify actual FUA (NVMe CDW12 bit 30) propagation across direct,
 * fast-4K, multi-chunk split + retry, and bounced paths, as well as unaligned PRP/buffer boundaries.
 * FUA propagates NVMe CDW12 bit 30 only and makes no claim of drive power-loss protection (PLP). */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "nvme_cpu_slayer.hpp"
#include "nvme_tail_chunk.hpp"

namespace malum {

struct OSObject {
    enum class Kind { kDict, kStr, kNum, kBool };
    Kind kind;
    int refcount = 1;
    bool singleton = false;
    std::string str_val;
    uint64_t num_val = 0;
    uint32_t num_bits = 0;
    bool bool_val = false;
    std::map<std::string, OSObject *> dict;
};

} // namespace malum

using malum::OSObject;

namespace {

int g_failures = 0;
int g_live_allocs = 0;
int g_double_frees = 0;
OSObject g_bool_true{OSObject::Kind::kBool, 1, true, "", 0, 0, true, {}};
OSObject g_bool_false{OSObject::Kind::kBool, 1, true, "", 0, 0, false, {}};

struct FakeBlockDevice {
    std::string name;
    std::map<std::string, OSObject *> obj_props;
    std::map<std::string, std::pair<uint64_t, unsigned int>> u64_props;
};

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

void retain_obj(OSObject *o) {
    if (!o || o->singleton) return;
    if (o->refcount <= 0) {
        ++g_double_frees;
        return;
    }
    ++o->refcount;
}

void release_obj(OSObject *o) {
    if (!o || o->singleton) return;
    if (o->refcount <= 0) {
        ++g_double_frees;
        return;
    }
    if (--o->refcount == 0) {
        for (auto &kv : o->dict)
            release_obj(kv.second);
        --g_live_allocs;
        delete o;
    }
}

void clear_device(FakeBlockDevice &dev) {
    for (auto &kv : dev.obj_props)
        release_obj(kv.second);
    dev.obj_props.clear();
    dev.u64_props.clear();
}

} // namespace

void kpi_IORegistryEntry_setName(void *self, const char *name, void *) noexcept {
    if (auto *dev = static_cast<FakeBlockDevice *>(self); dev && name) dev->name = name;
}

OSObject *kpi_OSDictionary_withCapacity(uint32_t) noexcept {
    ++g_live_allocs;
    return new OSObject{OSObject::Kind::kDict, 1, false, "", 0, 0, false, {}};
}

bool kpi_OSDictionary_setObject(OSObject *dict, const char *key, OSObject *val) noexcept {
    if (!dict || dict->kind != OSObject::Kind::kDict || !key || !val) return false;
    auto it = dict->dict.find(key);
    if (it != dict->dict.end()) release_obj(it->second);
    retain_obj(val);
    dict->dict[key] = val;
    return true;
}

OSObject *kpi_OSString_withCString(const char *s) noexcept {
    ++g_live_allocs;
    return new OSObject{OSObject::Kind::kStr, 1, false, s ? s : "", 0, 0, false, {}};
}

OSObject *kpi_OSNumber_withNumber(uint64_t val, uint32_t bits) noexcept {
    ++g_live_allocs;
    return new OSObject{OSObject::Kind::kNum, 1, false, "", val, bits, false, {}};
}

OSObject *kpi_OSBoolean_withBoolean(bool val) noexcept {
    return val ? &g_bool_true : &g_bool_false;
}

void (*g_release_bounce)(const void *) = nullptr;

void kpi_OSObject_release(const OSObject *o) noexcept {
    if (g_release_bounce && o) {
        g_release_bounce(o);
        return;
    }
    release_obj(const_cast<OSObject *>(o));
}

bool kpi_IORegistryEntry_setPropObj(void *self, const char *key, OSObject *val) noexcept {
    auto *dev = static_cast<FakeBlockDevice *>(self);
    if (!dev || !key || !val) return false;
    auto it = dev->obj_props.find(key);
    if (it != dev->obj_props.end()) release_obj(it->second);
    retain_obj(val);
    dev->obj_props[key] = val;
    return true;
}

bool kpi_IORegistryEntry_setPropU64(void *self, const char *key, uint64_t val, unsigned int bits) noexcept {
    auto *dev = static_cast<FakeBlockDevice *>(self);
    if (!dev || !key) return false;
    dev->u64_props[key] = {val, bits};
    return true;
}

#include "storage_props.hpp"

namespace {

using namespace malum;
namespace tail = malum::nvme::tail;
namespace w2 = malum::nvme::w2;

using IOReturn = int32_t;
inline constexpr IOReturn kIOReturnSuccess = 0;
inline constexpr IOReturn kIOReturnIOError = -536870198;
inline constexpr IOReturn kIOReturnNoMemory = -536870211;
inline constexpr IOReturn kIOReturnBadArgument = -536870206;

inline constexpr uint32_t kIODirectionIn = 1u;
inline constexpr uint32_t kIODirectionOut = 2u;
inline constexpr uint32_t kIODirectionInOut = 3u;

inline constexpr uint8_t kIoWrite = 0x01u;
inline constexpr uint8_t kIoRead = 0x02u;
inline constexpr uint32_t kNvmeRwFuaBit = 1u << 30;
inline constexpr uint32_t kIOStorageOptionForceUnitAccess = 0x0001u;

inline constexpr uint32_t kPrpPageSize = 4096u;
inline constexpr uint32_t kMaxPrpListEntries = 512u;
inline constexpr uint64_t kMaxDramPhys = 16ULL << 30;
inline constexpr uint64_t kDmaBaseOffset = 0x1000000000ULL;

struct NvmeInfo {
    char model[41];
    char firmware[9];
    char serial[21];
    uint32_t sector_bytes;
    uint32_t max_transfer_bytes;
    uint64_t total_blocks;
    bool supports_trim;
};

struct NvmeSqe {
    uint8_t opc = 0u;
    uint32_t nsid = 0u;
    uint64_t prp1 = 0ULL;
    uint64_t prp2 = 0ULL;
    uint32_t cdw10 = 0u;
    uint32_t cdw11 = 0u;
    uint32_t cdw12 = 0u;
};

struct RecordedCmd {
    bool fast_path = false;
    uint8_t opc = 0u;
    uint64_t lba = 0ULL;
    uint32_t nblocks_m1 = 0u;
    uint32_t cdw12 = 0u;
    uint64_t prp1 = 0ULL;
    uint64_t prp2 = 0ULL;
    uint32_t prp_list_entries = 0u;
};

struct NvmeDriver {
    NvmeInfo info{};
    bool online = true;
    bool unmap_enabled = true;
    bool zeromap_enabled = true;
    bool fast_4k_enabled = true;
    uint32_t dc_ivac_mode = 0u;
    uint64_t dc_ivac_aligned_hits = 0ULL;
    uint64_t dc_ivac_fallback_hits = 0ULL;
    uint64_t fast_4k_hits = 0ULL;
    uint64_t read_ops = 0ULL;
    uint64_t write_ops = 0ULL;
    uint64_t tail_split_reqs = 0ULL;
    uint64_t tail_split_chunks = 0ULL;
    tail::Config tail_cfg{};
    uint64_t prp_pages[16][kMaxPrpListEntries]{};
    uint32_t slot_last_list_count[16]{};
    bool slot_aborted[16]{};
    int abort_on_issue_index = -1;
    std::vector<RecordedCmd> cmds;
};

NvmeDriver *g_nvme = nullptr;

struct FakeSeg {
    uint64_t pa = 0ULL;
    uint64_t len = 0ULL;
};

struct IOMemoryDescriptor {
    uint32_t direction = kIODirectionOut;
    bool has_segs = true;
    std::vector<FakeSeg> segs;
    std::vector<uint8_t> data;
    uint64_t mapped_va = 0ULL;
};

    /* Track bounce buffers so kpi_OSObject_release(reinterpret_cast<const OSObject *>(own)) frees them. */
    struct IOBufferMemoryDescriptor {
        IOMemoryDescriptor md;
        bool prepared = false;
    };

    std::map<const void *, IOBufferMemoryDescriptor *> g_bounce_bufs;


struct IOStorageAttributes {
    uint32_t options = 0u;
};

using IOStorageCompletionAction = void (*)(void *target, void *param, IOReturn status, uint64_t actual);
struct IOStorageCompletion {
    void *target = nullptr;
    IOStorageCompletionAction action = nullptr;
    void *parameter = nullptr;
};

enum class CacheOp : uint8_t { Clean = 0u, CleanInvalidate = 1u, Invalidate = 2u };

struct BufferMapping {
    uint64_t va = 0ULL;
    bool ensure_mapped(IOMemoryDescriptor *md) noexcept {
        if (!md) return false;
        va = md->mapped_va ? md->mapped_va : 0xFFFF000010000000ULL;
        return true;
    }
    void sync(uint64_t, uint64_t, CacheOp) noexcept {}
};

namespace platform {
inline uint64_t phys_to_bcm2712_dma(uint64_t pa) noexcept { return kDmaBaseOffset + pa; }
inline void dsb_sy() noexcept {}
inline void dsb_st() noexcept {}
} // namespace platform

namespace led {
inline void activity() noexcept {}
} // namespace led

inline void dsb_ishst() noexcept {}

inline bool sync_phys_range_no_barrier(uint64_t pa, uint64_t len, CacheOp) noexcept {
    return pa < kMaxDramPhys && len <= (kMaxDramPhys - pa);
}
[[maybe_unused]] inline bool sync_md_phys(IOMemoryDescriptor *, uint64_t, uint64_t, CacheOp) noexcept {
    return true;
}
inline bool sync_md_phys_read(NvmeDriver &, IOMemoryDescriptor *, uint64_t, uint64_t) noexcept { return true; }

inline uintptr_t kpi_ml_static_ptovirt(uint64_t pa) noexcept {
    return (pa != 0ULL && pa < kMaxDramPhys) ? static_cast<uintptr_t>(0xFFFF000000000000ULL | pa) : 0u;
}

namespace request_memory {
inline bool has_segments(const IOMemoryDescriptor *md) noexcept { return md && md->has_segs; }
inline uint64_t segment(IOMemoryDescriptor *md, uint64_t offset, uint64_t *len_out) noexcept {
    if (!md || !md->has_segs) return 0ULL;
    uint64_t cur = 0ULL;
    for (const auto &s : md->segs) {
        if (offset < cur + s.len) {
            const uint64_t delta = offset - cur;
            if (len_out) *len_out = s.len - delta;
            return s.pa + delta;
        }
        cur += s.len;
    }
    return 0ULL;
}
} // namespace request_memory

inline uint32_t kpi_IOMemoryDescriptor_getDirection(IOMemoryDescriptor *md) noexcept {
    return md ? md->direction : 0u;
}

void release_bounce_or_osobj(const void *p) {
    auto it = g_bounce_bufs.find(p);
    if (it != g_bounce_bufs.end()) {
        delete it->second;
        g_bounce_bufs.erase(it);
        --g_live_allocs;
        return;
    }
    release_obj(const_cast<OSObject *>(static_cast<const OSObject *>(p)));
}

inline IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(uint32_t dir, uint64_t cap,
                                                                          uint64_t) noexcept {
    g_release_bounce = release_bounce_or_osobj;
    auto *b = new IOBufferMemoryDescriptor{};
    ++g_live_allocs;
    g_bounce_bufs[b] = b;
    b->md.direction = dir;
    b->md.has_segs = true;
    b->md.data.resize(static_cast<size_t>(cap), 0u);
    /* Page-aligned bounce physical address. */
    b->md.segs.push_back({0x40000000ULL, cap});
    b->md.mapped_va = 0xFFFF000040000000ULL;
    return b;
}

inline void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *b) noexcept {
    return b ? b->md.data.data() : nullptr;
}

inline IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *md, uint32_t) noexcept {
    return md ? kIOReturnSuccess : kIOReturnBadArgument;
}

inline IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *, uint32_t) noexcept {
    return kIOReturnSuccess;
}

inline uint64_t kpi_IOMemoryDescriptor_readBytes(IOMemoryDescriptor *md, uint64_t off, void *dst,
                                                 uint64_t len) noexcept {
    if (!md || off + len > md->data.size()) return 0ULL;
    std::memcpy(dst, md->data.data() + off, static_cast<size_t>(len));
    return len;
}

inline uint64_t kpi_IOMemoryDescriptor_writeBytes(IOMemoryDescriptor *md, uint64_t off, const void *src,
                                                  uint64_t len) noexcept {
    if (!md || off + len > md->data.size()) return 0ULL;
    std::memcpy(md->data.data() + off, src, static_cast<size_t>(len));
    return len;
}

inline bool driver_online(const NvmeDriver &d) noexcept { return d.online; }

inline uint64_t *slot_page(NvmeDriver &d, int i) noexcept { return d.prp_pages[i & 15]; }
inline uint64_t slot_page_dma(const NvmeDriver &, int i) noexcept {
    return kDmaBaseOffset + 0x80000000ULL + static_cast<uint64_t>(i & 15) * kPrpPageSize;
}

int g_next_slot = 0;

inline int try_acquire_slot(NvmeDriver &, tail::SlotClass, bool, bool *fg_active_out = nullptr,
                            bool *congested_out = nullptr) noexcept {
    if (fg_active_out) *fg_active_out = false;
    if (congested_out) *congested_out = false;
    return (g_next_slot++) & 15;
}

inline int acquire_slot(NvmeDriver &d, tail::SlotClass cls, bool is_bg_write, bool *fg_active_out = nullptr,
                        bool *congested_out = nullptr) noexcept {
    return try_acquire_slot(d, cls, is_bg_write, fg_active_out, congested_out);
}

inline void release_slot(NvmeDriver &, int, uint32_t = 0u) noexcept {}

inline void tail_limits(NvmeDriver &d, bool, uint32_t hw_window, uint32_t &max_blks_out,
                        uint32_t &win_out) noexcept {
    max_blks_out = d.info.max_transfer_bytes / d.info.sector_bytes;
    win_out = hw_window;
}

inline bool issue_io(NvmeDriver &d, int i, const NvmeSqe &io) noexcept {
    const int idx = static_cast<int>(d.cmds.size());
    uint32_t list_entries = 0u;
    if (io.prp2 != 0ULL) {
        if (io.prp2 == slot_page_dma(d, i)) {
            /* Count non-zero entries written into slot_page for this command. */
            const uint64_t nblks = static_cast<uint64_t>(io.cdw12 & 0xFFFFu) + 1ULL;
            const uint64_t total_bytes = nblks * d.info.sector_bytes;
            const uint64_t first_off = (io.prp1 - kDmaBaseOffset) & (kPrpPageSize - 1u);
            const uint64_t rem = total_bytes > (kPrpPageSize - first_off)
                                     ? (total_bytes - (kPrpPageSize - first_off))
                                     : 0ULL;
            list_entries = static_cast<uint32_t>((rem + kPrpPageSize - 1ULL) / kPrpPageSize);
        } else {
            list_entries = 1u;
        }
    }
    RecordedCmd rc{};
    rc.fast_path = false;
    rc.opc = io.opc;
    rc.lba = static_cast<uint64_t>(io.cdw10) | (static_cast<uint64_t>(io.cdw11) << 32);
    rc.nblocks_m1 = io.cdw12 & 0xFFFFu;
    rc.cdw12 = io.cdw12;
    rc.prp1 = io.prp1;
    rc.prp2 = io.prp2;
    rc.prp_list_entries = list_entries;
    d.cmds.push_back(rc);
    d.slot_aborted[i & 15] = (idx == d.abort_on_issue_index);
    return true;
}

inline bool issue_io_rw_fast(NvmeDriver &d, int i, bool is_write, uint64_t prp1_dma, uint64_t block,
                             uint32_t nblocks_minus_1, bool fua) noexcept {
    const int idx = static_cast<int>(d.cmds.size());
    RecordedCmd rc{};
    rc.fast_path = true;
    rc.opc = is_write ? kIoWrite : kIoRead;
    rc.lba = block;
    rc.nblocks_m1 = nblocks_minus_1;
    rc.cdw12 = (nblocks_minus_1 & 0xFFFFu) | (fua ? kNvmeRwFuaBit : 0u);
    rc.prp1 = prp1_dma;
    rc.prp2 = 0ULL;
    rc.prp_list_entries = 0u;
    d.cmds.push_back(rc);
    d.slot_aborted[i & 15] = (idx == d.abort_on_issue_index);
    return true;
}

inline bool await_io(NvmeDriver &d, int i, uint64_t, uint64_t = 0ULL) noexcept {
    return !d.slot_aborted[i & 15];
}

inline bool aborted(const NvmeDriver &d, int i) noexcept { return d.slot_aborted[i & 15]; }

void run_nvme_block_publish(void *blk, NvmeDriver *drv) noexcept {
#include "nvme_publish_block_props.inc"
}

#include "nvme_fua_rw.inc"

void check_u64_prop(const FakeBlockDevice &dev, const char *key, uint64_t expected, unsigned int bits = 64u) {
    auto it = dev.u64_props.find(key);
    CHECK(it != dev.u64_props.end());
    if (it != dev.u64_props.end()) {
        CHECK(it->second.first == expected);
        CHECK(it->second.second == bits);
    }
}

void check_u64_absent(const FakeBlockDevice &dev, const char *key) {
    CHECK(dev.u64_props.find(key) == dev.u64_props.end());
}

void check_dict_str(const OSObject *dict, const char *key, const char *expected) {
    CHECK(dict && dict->kind == OSObject::Kind::kDict);
    if (!dict) return;
    auto it = dict->dict.find(key);
    CHECK(it != dict->dict.end());
    if (it != dict->dict.end()) {
        CHECK(it->second->kind == OSObject::Kind::kStr);
        CHECK(it->second->str_val == expected);
        CHECK(it->second->refcount == 1);
    }
}

void check_dict_bool(const OSObject *dict, const char *key, bool expected) {
    CHECK(dict && dict->kind == OSObject::Kind::kDict);
    if (!dict) return;
    auto it = dict->dict.find(key);
    CHECK(it != dict->dict.end());
    if (it != dict->dict.end()) {
        CHECK(it->second->kind == OSObject::Kind::kBool);
        CHECK(it->second->bool_val == expected);
        CHECK(it->second->singleton);
    }
}

void check_no_speculative_segment_or_geometry_props(const FakeBlockDevice &blk) {
    auto dev_it = blk.obj_props.find("Device Characteristics");
    CHECK(dev_it != blk.obj_props.end());
    if (dev_it != blk.obj_props.end()) {
        const OSObject *dev = dev_it->second;
        CHECK(dev->dict.find("Logical Block Size") == dev->dict.end());
        CHECK(dev->dict.find("Physical Block Size") == dev->dict.end());
    }
    check_u64_absent(blk, "IOMaximumSegmentCountRead");
    check_u64_absent(blk, "IOMaximumSegmentCountWrite");
    check_u64_absent(blk, "IOMaximumSegmentByteCountRead");
    check_u64_absent(blk, "IOMaximumSegmentByteCountWrite");
    check_u64_absent(blk, "IOMaximumSegmentAddressableBitCount");
}

void test_pm991_512b_fua_only_props() {
    FakeBlockDevice blk;
    NvmeDriver drv{};
    std::strcpy(drv.info.model, "SAMSUNG MZVLQ256HAJD-00000");
    std::strcpy(drv.info.firmware, "FXM7201Q");
    std::strcpy(drv.info.serial, "S4VYNE0R123456");
    drv.info.sector_bytes = 512u;
    drv.info.max_transfer_bytes = 1024u * 1024u;
    drv.info.total_blocks = 500118192ULL;
    drv.info.supports_trim = true;
    drv.unmap_enabled = true;

    run_nvme_block_publish(&blk, &drv);
    CHECK(blk.name == "MalumPi5NVMe");
    check_no_speculative_segment_or_geometry_props(blk);

    const OSObject *dev = blk.obj_props["Device Characteristics"];
    check_dict_str(dev, "Product Name", "SAMSUNG MZVLQ256HAJD-00000");
    check_dict_str(dev, "Product Revision Level", "FXM7201Q");
    check_dict_str(dev, "Serial Number", "S4VYNE0R123456");
    check_dict_str(dev, "Medium Type", "Solid State");

    const OSObject *proto = blk.obj_props["Protocol Characteristics"];
    check_dict_str(proto, "Physical Interconnect", "PCI-Express");
    check_dict_str(proto, "Physical Interconnect Location", "Internal");

    /* Exact IOStorageFeatures: Unmap, Barrier, Force Unit Access (no fabricated PLP keys). */
    const OSObject *feat = blk.obj_props["IOStorageFeatures"];
    CHECK(feat && feat->dict.size() == 3u);
    check_dict_bool(feat, "Force Unit Access", true);
    check_dict_bool(feat, "Barrier", true);
    check_dict_bool(feat, "Unmap", true);

    check_u64_prop(blk, "IOMaximumByteCountRead", 1048576ULL);
    check_u64_prop(blk, "IOMaximumByteCountWrite", 1048576ULL);
    check_u64_prop(blk, "IOMaximumBlockCountRead", 2048ULL);
    check_u64_prop(blk, "IOMaximumBlockCountWrite", 2048ULL);
    CHECK(blk.u64_props.size() == 4u);

    clear_device(blk);
    CHECK(g_live_allocs == 0);
    CHECK(g_double_frees == 0);
}

void test_4kn_and_unaligned_max_transfer_truncation() {
    FakeBlockDevice blk;
    NvmeDriver drv{};
    std::strcpy(drv.info.model, "Pi5 NVMe 4Kn");
    std::strcpy(drv.info.firmware, "1.0");
    std::strcpy(drv.info.serial, "SN4KN");
    drv.info.sector_bytes = 4096u;
    /* Non-sector-multiple max_transfer_bytes must truncate to exact whole blocks. */
    drv.info.max_transfer_bytes = 256u * 1024u + 123u;
    drv.info.supports_trim = true;
    drv.unmap_enabled = false;

    run_nvme_block_publish(&blk, &drv);
    check_no_speculative_segment_or_geometry_props(blk);

    const OSObject *feat = blk.obj_props["IOStorageFeatures"];
    check_dict_bool(feat, "Force Unit Access", true);
    check_dict_bool(feat, "Barrier", true);
    check_dict_bool(feat, "Unmap", false);

    check_u64_prop(blk, "IOMaximumByteCountRead", 262144ULL);
    check_u64_prop(blk, "IOMaximumByteCountWrite", 262144ULL);
    check_u64_prop(blk, "IOMaximumBlockCountRead", 64ULL);
    check_u64_prop(blk, "IOMaximumBlockCountWrite", 64ULL);

    clear_device(blk);

    /* Zero / sub-sector max_transfer_bytes omits IOMaximum* cleanly. */
    drv.info.max_transfer_bytes = 512u;
    run_nvme_block_publish(&blk, &drv);
    CHECK(blk.u64_props.empty());
    clear_device(blk);
    CHECK(g_live_allocs == 0);
    CHECK(g_double_frees == 0);
}

void test_legacy_7field_storage_props_omits_block_sizes() {
    FakeBlockDevice blk;
    storage_props::publish(&blk, {"Malum", "USB Disk", "1.0", nullptr, nullptr, "USB", "External"});
    const OSObject *dev = blk.obj_props["Device Characteristics"];
    CHECK(dev && dev->dict.find("Logical Block Size") == dev->dict.end());
    CHECK(dev && dev->dict.find("Physical Block Size") == dev->dict.end());
    clear_device(blk);
    CHECK(g_live_allocs == 0);
    CHECK(g_double_frees == 0);
}

struct CompletionCapture {
    int calls = 0;
    IOReturn status = kIOReturnIOError;
    uint64_t actual = 0ULL;
};

void capture_completion(void *target, void *, IOReturn st, uint64_t actual) {
    auto *cap = static_cast<CompletionCapture *>(target);
    ++cap->calls;
    cap->status = st;
    cap->actual = actual;
}

NvmeDriver make_pm991_driver(uint32_t max_transfer_bytes = 1024u * 1024u) {
    NvmeDriver d{};
    d.info.sector_bytes = 512u;
    d.info.max_transfer_bytes = max_transfer_bytes;
    d.info.total_blocks = 1000000ULL;
    d.online = true;
    d.zeromap_enabled = true;
    d.fast_4k_enabled = true;
    return d;
}

void test_fua_propagation_fast_4k_and_retry() {
    NvmeDriver d = make_pm991_driver();
    g_nvme = &d;

    IOMemoryDescriptor md{};
    md.direction = kIODirectionOut;
    md.segs.push_back({0x10000000ULL, 4096ULL});

    /* FUA enabled + reset-abort retry on fast 4K path. */
    d.abort_on_issue_index = 0;
    IOStorageAttributes attr{kIOStorageOptionForceUnitAccess};
    CompletionCapture cap{};
    IOStorageCompletion comp{&cap, capture_completion, nullptr};
    CHECK(blk_doAsyncReadWrite(nullptr, &md, 100ULL, 8ULL, &attr, &comp) == kIOReturnSuccess);
    CHECK(cap.calls == 1 && cap.status == kIOReturnSuccess && cap.actual == 4096ULL);
    CHECK(d.cmds.size() == 2u);
    for (const auto &c : d.cmds) {
        CHECK(c.fast_path);
        CHECK(c.opc == kIoWrite);
        CHECK(c.lba == 100ULL);
        CHECK(c.nblocks_m1 == 7u);
        CHECK((c.cdw12 & kNvmeRwFuaBit) != 0u);
    }

    /* FUA disabled (attributes == nullptr) must clear CDW12 bit 30. */
    d.cmds.clear();
    d.abort_on_issue_index = -1;
    cap = {};
    CHECK(blk_doAsyncReadWrite(nullptr, &md, 200ULL, 8ULL, nullptr, &comp) == kIOReturnSuccess);
    CHECK(cap.calls == 1 && cap.status == kIOReturnSuccess && cap.actual == 4096ULL);
    CHECK(d.cmds.size() == 1u);
    CHECK((d.cmds[0].cdw12 & kNvmeRwFuaBit) == 0u);
    g_nvme = nullptr;
}

void test_fua_unaligned_1mib_and_2mib_prp_boundaries() {
    /* 1 MiB transfer starting 512 bytes into a 4 KiB page spans 257 physical pages (1 PRP1 + 256 list). */
    NvmeDriver d = make_pm991_driver(1024u * 1024u);
    g_nvme = &d;

    IOMemoryDescriptor md1{};
    md1.direction = kIODirectionOut;
    md1.segs.push_back({0x10000200ULL, 1024ULL * 1024ULL});
    IOStorageAttributes attr{kIOStorageOptionForceUnitAccess};
    CompletionCapture cap{};
    IOStorageCompletion comp{&cap, capture_completion, nullptr};
    CHECK(blk_doAsyncReadWrite(nullptr, &md1, 512ULL, 2048ULL, &attr, &comp) == kIOReturnSuccess);
    CHECK(cap.calls == 1 && cap.status == kIOReturnSuccess && cap.actual == 1048576ULL);
    CHECK(d.cmds.size() == 1u);
    CHECK(!d.cmds[0].fast_path);
    CHECK(d.cmds[0].prp1 == kDmaBaseOffset + 0x10000200ULL);
    CHECK(d.cmds[0].prp_list_entries == 256u); /* 257 pages total -> 1 in PRP1 + 256 in PRP list */
    CHECK((d.cmds[0].cdw12 & kNvmeRwFuaBit) != 0u);

    /* 2 MiB transfer starting 3584 bytes into a 4 KiB page spans 513 pages (1 PRP1 + 512 list == exact cap). */
    NvmeDriver d2 = make_pm991_driver(2048u * 1024u);
    g_nvme = &d2;
    IOMemoryDescriptor md2{};
    md2.direction = kIODirectionOut;
    md2.segs.push_back({0x20000E00ULL, 2048ULL * 1024ULL});
    cap = {};
    CHECK(blk_doAsyncReadWrite(nullptr, &md2, 1024ULL, 4096ULL, &attr, &comp) == kIOReturnSuccess);
    CHECK(cap.calls == 1 && cap.status == kIOReturnSuccess && cap.actual == 2097152ULL);
    CHECK(d2.cmds.size() == 1u);
    CHECK(d2.cmds[0].prp_list_entries == kMaxPrpListEntries);
    CHECK((d2.cmds[0].cdw12 & kNvmeRwFuaBit) != 0u);

    /* Unaligned intermediate physical segment ending mid-page before total_bytes must fail cleanly. */
    IOMemoryDescriptor bad_seg{};
    bad_seg.direction = kIODirectionOut;
    bad_seg.segs.push_back({0x10000000ULL, 2048ULL});
    bad_seg.segs.push_back({0x10002000ULL, 2048ULL});
    d2.cmds.clear();
    bool use_zm = true;
    BufferMapping mapping{};
    uint64_t contig_pa = 0ULL;
    CHECK(start_rw(d2, 0, &bad_seg, 0ULL, 0ULL, 4096ULL, true, true, true, use_zm, mapping, 0ULL, 0ULL,
                   contig_pa) == kIOReturnIOError);
    CHECK(d2.cmds.empty());
    g_nvme = nullptr;
}

void test_fua_multi_chunk_split_retry_and_bounced_unaligned() {
    NvmeDriver d = make_pm991_driver(1024u * 1024u);
    g_nvme = &d;

    /* 2.5 MiB write splits into 3 chunks (1 MiB, 1 MiB, 512 KiB); abort chunk 1 to test retry FUA. */
    const uint64_t total_bytes = 2560ULL * 1024ULL;
    IOMemoryDescriptor md{};
    md.direction = kIODirectionOut;
    md.segs.push_back({0x30000200ULL, total_bytes}); /* page-unaligned multi-chunk */
    d.abort_on_issue_index = 1;
    IOStorageAttributes attr{kIOStorageOptionForceUnitAccess};
    CompletionCapture cap{};
    IOStorageCompletion comp{&cap, capture_completion, nullptr};
    CHECK(blk_doAsyncReadWrite(nullptr, &md, 4096ULL, total_bytes / 512ULL, &attr, &comp) == kIOReturnSuccess);
    CHECK(cap.calls == 1 && cap.status == kIOReturnSuccess && cap.actual == total_bytes);
    CHECK(d.cmds.size() == 4u); /* 3 chunks + 1 retry of chunk 1 */
    for (const auto &c : d.cmds) {
        CHECK(c.opc == kIoWrite);
        CHECK((c.cdw12 & kNvmeRwFuaBit) != 0u);
    }

    /* Sub-4-byte unaligned write forces bounced_rw fallback and must preserve FUA bit. */
    d.cmds.clear();
    d.abort_on_issue_index = -1;
    IOMemoryDescriptor unaligned_wr{};
    unaligned_wr.direction = kIODirectionOut;
    unaligned_wr.segs.push_back({0x10000002ULL, 4096ULL}); /* (pa & 3) != 0 -> direct_rw returns NoMemory */
    unaligned_wr.data.assign(4096u, 0x5Au);
    cap = {};
    CHECK(blk_doAsyncReadWrite(nullptr, &unaligned_wr, 8192ULL, 8ULL, &attr, &comp) == kIOReturnSuccess);
    CHECK(cap.calls == 1 && cap.status == kIOReturnSuccess && cap.actual == 4096ULL);
    CHECK(d.cmds.size() == 1u);
    CHECK(d.cmds[0].prp1 == kDmaBaseOffset + 0x40000000ULL); /* bounce buffer PA */
    CHECK((d.cmds[0].cdw12 & kNvmeRwFuaBit) != 0u);

    /* Sub-64-byte unaligned read forces bounced_rw fallback and clears FUA when option is unset. */
    d.cmds.clear();
    IOMemoryDescriptor unaligned_rd{};
    unaligned_rd.direction = kIODirectionIn;
    unaligned_rd.segs.push_back({0x10000020ULL, 4096ULL}); /* (pa & 63) != 0 -> bounced_rw */
    unaligned_rd.data.assign(4096u, 0u);
    IOStorageAttributes no_fua{0u};
    cap = {};
    CHECK(blk_doAsyncReadWrite(nullptr, &unaligned_rd, 8200ULL, 8ULL, &no_fua, &comp) == kIOReturnSuccess);
    CHECK(cap.calls == 1 && cap.status == kIOReturnSuccess && cap.actual == 4096ULL);
    CHECK(d.cmds.size() == 1u);
    CHECK(d.cmds[0].opc == kIoRead);
    CHECK(d.cmds[0].prp1 == kDmaBaseOffset + 0x40000000ULL);
    CHECK((d.cmds[0].cdw12 & kNvmeRwFuaBit) == 0u);

    g_nvme = nullptr;
}

} // namespace

int main() {
    test_pm991_512b_fua_only_props();
    test_4kn_and_unaligned_max_transfer_truncation();
    test_legacy_7field_storage_props_omits_block_sizes();
    test_fua_propagation_fast_4k_and_retry();
    test_fua_unaligned_1mib_and_2mib_prp_boundaries();
    test_fua_multi_chunk_split_retry_and_bounced_unaligned();
    if (g_failures) {
        std::fprintf(stderr, "nvme_storage_props_driver: %d failures\n", g_failures);
        return 1;
    }
    std::printf("nvme_storage_props_driver: OK\n");
    return 0;
}
