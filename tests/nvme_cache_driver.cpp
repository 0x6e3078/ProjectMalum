// SPDX-License-Identifier: MIT
/* Host test: the NVMe driver's cache maintenance, on a model of a CPU cache that the drive doesn't see, as on the
 * Pi. It compiles the driver's read/write paths (cut out of nvme_bcm2712.cpp and nvme_cpu_slayer.hpp by
 * test_nvme_cache.py) and runs the same random mix of reads and writes through the mapped path, the zero-map
 * physical-aperture path, and the fast 4 KiB path.
 *
 * While commands are in flight the model does what hardware and other threads may do at any time: it reads lines of
 * the buffer into the cache, writes dirty lines back, and other code writes the bytes next to the buffer. The drive
 * moves each command's data in random pieces, commands finish in any order, and some fail or are cut short by a
 * reset. At the end the CPU has to see exactly the disk's bytes after a read, the disk has to hold exactly the CPU's
 * bytes after a write, and the neighbours have to be untouched. */
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <vector>

extern "C" {
void model_dc_cvac(uintptr_t va);
void model_dc_ivac(uintptr_t va);
void model_dc_civac(uintptr_t va);
}

#include "nvme_cpu_slayer.hpp"
#include "nvme_tail_chunk.hpp"
#include "request_memory.hpp"
#include "vma2_kpi.hpp"

using namespace malum;

namespace {
int g_failures;
char g_case[160];
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            if (g_failures < 5) std::fprintf(stderr, "FAIL line %d: %s [%s]\n", __LINE__, #cond, g_case);    \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

std::mt19937 g_random(1);
uint32_t below(uint32_t n) {
    return static_cast<uint32_t>(g_random() % n);
}

/* ---- Memory: RAM, and a write-back cache of 64-byte lines in front of it ---- */
constexpr uint64_t kLine = 64u, kPage = 4096u, kPhys = 0x40000000ULL;
constexpr uint64_t kVirt =
    0x7000000000ULL; /* mapped virtual addresses; the driver never dereferences them, it only maintains them */
constexpr uint64_t kPhysVirt =
    0x8000000000ULL; /* linear physical aperture returned by kpi_ml_static_ptovirt() */
constexpr uint64_t kRam = 512u * 1024u;

std::vector<uint8_t> g_ram(kRam);
struct Line {
    uint8_t bytes[kLine];
    bool dirty;
};
std::map<uint64_t, Line> g_cache; /* by offset in RAM */

Line &load(uint64_t at) {
    const uint64_t line = at / kLine * kLine;
    auto found = g_cache.find(line);
    if (found == g_cache.end()) {
        found = g_cache.emplace(line, Line{}).first;
        std::memcpy(found->second.bytes, &g_ram[line], kLine);
    }
    return found->second;
}
uint8_t cpu_read(uint64_t at) {
    return load(at).bytes[at % kLine];
}
void cpu_write(uint64_t at, uint8_t v) {
    Line &l = load(at);
    l.bytes[at % kLine] = v;
    l.dirty = true;
}
void clean(uint64_t at) { /* write back if dirty, keep in cache */
    const auto found = g_cache.find(at / kLine * kLine);
    if (found == g_cache.end() || !found->second.dirty) return;
    std::memcpy(&g_ram[found->first], found->second.bytes, kLine);
    found->second.dirty = false;
}
void invalidate_only(uint64_t at) { /* forget without writing back */
    const auto found = g_cache.find(at / kLine * kLine);
    if (found == g_cache.end()) return;
    g_cache.erase(found);
}
void drop(uint64_t at) { /* write back if dirty, then forget */
    const auto found = g_cache.find(at / kLine * kLine);
    if (found == g_cache.end()) return;
    if (found->second.dirty) std::memcpy(&g_ram[found->first], found->second.bytes, kLine);
    g_cache.erase(found);
}

/* ---- The request's buffer: contiguous for the CPU, one physical page here and one there ---- */
struct Buffer {
    void *const *vtable;
    IODirection direction;
    uint64_t start, length;     /* bytes into the first page */
    std::vector<uint32_t> page; /* index of each physical page */
    uint64_t at(uint64_t offset) const {
        offset += start;
        return page[offset / kPage] * kPage + offset % kPage;
    }
};
uint64_t g_own_virt = kVirt + (1ULL << 32);
Buffer *g_request, *g_own;

uint64_t segment(Buffer *b, uint64_t offset, uint64_t *length, uint32_t) {
    *length = 0u;
    if (offset >= b->length) return 0u;
    const uint64_t base = b->at(offset);
    uint64_t got = kPage - (b->start + offset) % kPage;
    if (got > b->length - offset) got = b->length - offset;
    while (offset + got < b->length && b->at(offset + got) == base + got) {
        uint64_t more = kPage;
        if (more > b->length - offset - got) more = b->length - offset - got;
        got += more;
    }
    *length = got;
    return kPhys + base;
}
void *const *vtable() {
    static void *slots[128];
    slots[kpi::kSlotMdGetPhysicalSegment] = reinterpret_cast<void *>(&segment);
    return slots;
}

/* ---- The drive ---- */
constexpr uint64_t kDiskBytes = 1u << 20;
uint8_t g_disk[kDiskBytes];
void step(unsigned times = 1u);
} // namespace

namespace malum {
namespace tail = ::malum::nvme::tail;
namespace w2 = ::malum::nvme::w2;
constexpr uint32_t kPrpPageSize = 4096u, kMaxPrpListEntries = 512u, kSlots = 8u;
constexpr uint32_t kNvmeRwFuaBit = 1u << 30, kIOStorageOptionForceUnitAccess = 0x0001u;
constexpr uint8_t kIoWrite = 1u, kIoRead = 2u;
enum class CacheOp : uint8_t;

struct NvmeSqe {
    uint8_t opc;
    uint32_t nsid;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12;
};
struct Command {
    bool taken, issued, ok, aborted, write, again;
    std::vector<std::pair<uint64_t, uint64_t>> pieces; /* offset in RAM, offset on the disk; 4 bytes each */
    unsigned fail_after;
};
struct NvmeDriver {
    struct {
        uint32_t sector_bytes = 512u, max_transfer_bytes = 8192u;
        uint64_t total_blocks = kDiskBytes / 512u;
    } info;
    bool online = true;
    bool zeromap_enabled = false;
    bool fast_4k_enabled = false;
    uint8_t dc_ivac_mode = 0u;
    int lock = 0;
    tail::Config tail_cfg = {};
    uint64_t read_ops = 0u, write_ops = 0u;
    uint64_t fast_4k_hits = 0u;
    uint64_t dc_ivac_aligned_hits = 0u, dc_ivac_fallback_hits = 0u;
    uint64_t tail_split_reqs = 0u, tail_split_chunks = 0u;
    Command slot[kSlots] = {};

    bool can_pre_ivac(uint64_t pa, uint64_t len) const noexcept {
        return w2::can_use_pre_read_dc_ivac(dc_ivac_mode >= 2u, true, pa, len);
    }
    bool can_post_ivac(uint64_t pa, uint64_t len) const noexcept {
        return w2::can_use_post_read_dc_ivac(dc_ivac_mode >= 1u, true, pa, len);
    }
} g_drive;
NvmeDriver *g_nvme = &g_drive;
uint64_t g_pages[kSlots][512];
unsigned g_retries, g_bounced, g_map_calls, g_ptovirt_calls, g_phys_cache_ops;

inline bool driver_online(const NvmeDriver &d) {
    return d.online;
}
inline void tail_limits(NvmeDriver &d, bool, uint32_t hw_window, uint32_t &max_blks, uint32_t &win) {
    max_blks = d.info.max_transfer_bytes / d.info.sector_bytes;
    win = hw_window;
}

namespace led {
void activity() {}
} // namespace led
namespace platform {
struct ScopedIoLock {
    explicit ScopedIoLock(int &) {}
    ~ScopedIoLock() {}
};
void dsb_st() {}
void dsb_sy() {}
uint64_t phys_to_bcm2712_dma(uint64_t pa) {
    return pa;
}
} // namespace platform

uint64_t *slot_page(NvmeDriver &, int i) {
    return g_pages[i];
}
uint64_t slot_page_dma(NvmeDriver &, int i) {
    return static_cast<uint64_t>(i) + 1u;
}
int try_acquire_slot(NvmeDriver &d, tail::SlotClass = tail::SlotClass::Bulk, bool = false, bool * = nullptr,
                     bool * = nullptr) {
    for (uint32_t i = 0; i < kSlots; ++i) {
        if (d.slot[i].taken) continue;
        d.slot[i].taken = true;
        return static_cast<int>(i);
    }
    return -1;
}
int acquire_slot(NvmeDriver &, tail::SlotClass = tail::SlotClass::Bulk, bool = false, bool * = nullptr,
                 bool * = nullptr) {
    return -2;
}
void release_slot(NvmeDriver &d, int i, uint32_t = 0u) {
    CHECK(!d.slot[i].issued);
    d.slot[i].taken = false;
}
bool aborted(NvmeDriver &d, int i) {
    return d.slot[i].aborted;
}
bool issue_io(NvmeDriver &d, int i, NvmeSqe cmd) {
    Command &c = d.slot[i];
    CHECK(cmd.prp1 % 4u == 0u); /* a drive may ignore the lowest two bits */
    c.issued = true;
    c.write = cmd.opc == kIoWrite;
    c.pieces.clear();
    const uint64_t sb = d.info.sector_bytes;
    const uint64_t lba = static_cast<uint64_t>(cmd.cdw10) | (static_cast<uint64_t>(cmd.cdw11) << 32);
    uint64_t left = ((cmd.cdw12 & 0xFFFFu) + 1ULL) * sb, page = cmd.prp1, disk = lba * sb;
    const uint64_t pages = (left + page % kPage + kPage - 1u) / kPage;
    for (uint32_t n = 0u; left > 0u; ++n) {
        if (n == 1u && pages == 2u) page = cmd.prp2;
        if (n >= 1u && pages > 2u) page = g_pages[i][n - 1u];
        uint64_t bytes = kPage - page % kPage;
        if (bytes > left) bytes = left;
        for (uint64_t b = 0; b < bytes; b += 4u)
            c.pieces.push_back({page - kPhys + b, disk + b});
        disk += bytes;
        left -= bytes;
    }
    std::shuffle(c.pieces.begin(), c.pieces.end(), g_random);
    /* Some first tries stop halfway: an error for reads, a reset for both. */
    c.fail_after = !c.again && below(12u) == 0u ? static_cast<unsigned>(below(c.pieces.size())) : ~0u;
    step(below(8u));
    return true;
}
bool issue_io_rw_fast(NvmeDriver &d, int i, bool is_write, uint64_t prp1_dma, uint64_t block,
                      uint32_t nblocks_minus_1, bool fua) noexcept {
    NvmeSqe io{};
    io.opc = is_write ? kIoWrite : kIoRead;
    io.nsid = 1u;
    io.prp1 = prp1_dma;
    io.prp2 = 0ULL;
    io.cdw10 = static_cast<uint32_t>(block & 0xFFFFFFFFULL);
    io.cdw11 = static_cast<uint32_t>(block >> 32);
    io.cdw12 = nblocks_minus_1 | (fua ? kNvmeRwFuaBit : 0u);
    return issue_io(d, i, io);
}
bool await_io(NvmeDriver &d, int i, uint64_t, uint64_t = 0ULL) {
    while (d.slot[i].issued)
        step();
    d.slot[i].again = !d.slot[i].ok; /* the second try works */
    g_retries += d.slot[i].again;
    return d.slot[i].ok;
}
} // namespace malum

namespace {
/* The bytes next to the buffer, which other code may write at any time: those that share its first and last line. */
std::vector<uint64_t> g_neighbours;
std::map<uint64_t, uint8_t> g_neighbour_value;

void step(unsigned times) {
    while (times--) {
        const uint32_t what = below(16u);
        Buffer *b = g_own && below(2u) ? g_own : g_request;
        if (what < 3u) {
            (void)load(b->at(below(static_cast<uint32_t>(b->length)))); /* prefetch */
        } else if (what < 6u && !g_cache.empty()) {
            auto l = g_cache.lower_bound(below(kRam));
            if (l != g_cache.end()) drop(l->first);
        } else if (what == 6u && !g_neighbours.empty()) {
            const uint64_t at = g_neighbours[below(static_cast<uint32_t>(g_neighbours.size()))];
            const auto v = static_cast<uint8_t>(below(256u));
            cpu_write(at, v);
            g_neighbour_value[at] = v;
        } else {
            Command &c = g_drive.slot[below(kSlots)];
            if (!c.issued) continue;
            for (unsigned n = 1u + below(200u); n && !c.pieces.empty() && c.fail_after; --n, --c.fail_after) {
                const auto [ram, disk] = c.pieces.back();
                c.pieces.pop_back();
                if (c.write)
                    std::memcpy(&g_disk[disk], &g_ram[ram], 4u);
                else
                    std::memcpy(&g_ram[ram], &g_disk[disk], 4u);
            }
            if (c.pieces.empty() || !c.fail_after) {
                c.ok = c.pieces.empty();
                c.aborted = !c.ok && (c.write || below(2u));
                c.issued = false;
            }
        }
    }
}

/* What the driver calls on the mapped path; each line may be interleaved with everything above. */
void model_clean(void *vaddr, size_t bytes) {
    const auto va = reinterpret_cast<uint64_t>(vaddr);
    Buffer *b = va >= g_own_virt ? g_own : g_request;
    const uint64_t base = (va >= g_own_virt ? g_own_virt : kVirt) + b->start;
    CHECK(bytes && va >= base && va + bytes <= base + b->length);
    for (uint64_t line = va / kLine * kLine; line < va + bytes; line += kLine) {
        const uint64_t inside = line < va ? va : line;
        clean(b->at(inside - base));
        if (below(8u) == 0u) step();
    }
}
void model_clean_inv(void *vaddr, size_t bytes) {
    const auto va = reinterpret_cast<uint64_t>(vaddr);
    Buffer *b = va >= g_own_virt ? g_own : g_request;
    const uint64_t base = (va >= g_own_virt ? g_own_virt : kVirt) + b->start;
    CHECK(bytes && va >= base && va + bytes <= base + b->length);
    for (uint64_t line = va / kLine * kLine; line < va + bytes; line += kLine) {
        const uint64_t inside = line < va ? va : line;
        drop(b->at(inside - base));
        if (below(8u) == 0u) step();
    }
}

IOReturn g_status;
uint64_t g_moved;
void completed(void *, void *, IOReturn status, uint64_t bytes) {
    g_status = status;
    g_moved = bytes;
}
} // namespace

extern "C" {
/* Single cache-line instructions executed through the physical aperture. */
void model_dc_cvac(uintptr_t va) {
    CHECK((va & (kLine - 1u)) == 0u && va >= kPhysVirt && va < kPhysVirt + kRam);
    if ((va & (kLine - 1u)) != 0u || va < kPhysVirt || va >= kPhysVirt + kRam) return;
    ++g_phys_cache_ops;
    clean(va - kPhysVirt);
    if (below(8u) == 0u) step();
}
void model_dc_ivac(uintptr_t va) {
    CHECK((va & (kLine - 1u)) == 0u && va >= kPhysVirt && va < kPhysVirt + kRam);
    if ((va & (kLine - 1u)) != 0u || va < kPhysVirt || va >= kPhysVirt + kRam) return;
    ++g_phys_cache_ops;
    invalidate_only(va - kPhysVirt);
    if (below(8u) == 0u) step();
}
void model_dc_civac(uintptr_t va) {
    CHECK((va & (kLine - 1u)) == 0u && va >= kPhysVirt && va < kPhysVirt + kRam);
    if ((va & (kLine - 1u)) != 0u || va < kPhysVirt || va >= kPhysVirt + kRam) return;
    ++g_phys_cache_ops;
    drop(va - kPhysVirt);
    if (below(8u) == 0u) step();
}
}

namespace malum {
#define cpu_cache_clean model_clean
#define cpu_cache_clean_inv model_clean_inv
#include "nvme_request.inc"
#undef cpu_cache_clean_inv
#undef cpu_cache_clean
} // namespace malum

extern "C" {
void malum_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
uintptr_t kpi_ml_static_ptovirt(uint64_t paddr) {
    ++g_ptovirt_calls;
    if (paddr < kPhys || paddr >= kPhys + kRam) return 0u;
    return static_cast<uintptr_t>(kPhysVirt + (paddr - kPhys));
}
const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *self, const char *name) {
    return std::strcmp(name, "IOGeneralMemoryDescriptor") ? nullptr : self;
}
int g_own_refs;
IOMemoryMap *kpi_IOMemoryDescriptor_map(IOMemoryDescriptor *self, IOOptionBits) {
    ++g_map_calls;
    if (reinterpret_cast<Buffer *>(self) == g_own) ++g_own_refs; /* the map holds one until it is released */
    return reinterpret_cast<IOMemoryMap *>(self);
}
uintptr_t kpi_IOMemoryMap_getVirtualAddress(IOMemoryMap *map) {
    auto *b = reinterpret_cast<Buffer *>(map);
    return static_cast<uintptr_t>((b == g_own ? g_own_virt : kVirt) + b->start);
}
void kpi_OSObject_release(const OSObject *self) {
    if (reinterpret_cast<const Buffer *>(self) != g_own || --g_own_refs) return;
    delete g_own;
    g_own = nullptr;
}
IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(IOOptionBits, size_t length, size_t) {
    g_own = new Buffer{vtable(), kIODirectionInOut, 0u, length, {}};
    for (uint32_t i = 0; i * kPage < length; ++i)
        g_own->page.push_back(100u + i); /* pages the request never uses */
    g_own_refs = 1;
    ++g_bounced;
    return reinterpret_cast<IOBufferMemoryDescriptor *>(g_own);
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *) {
    return reinterpret_cast<void *>(g_own_virt);
}
IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *, IODirection) {
    return kIOReturnSuccess;
}
IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *, IODirection) {
    return kIOReturnSuccess;
}
IODirection kpi_IOMemoryDescriptor_getDirection(const IOMemoryDescriptor *self) {
    return reinterpret_cast<const Buffer *>(self)->direction;
}
IOByteCount kpi_IOMemoryDescriptor_getLength(const IOMemoryDescriptor *self) {
    return reinterpret_cast<const Buffer *>(self)->length;
}
/* The CPU copies between the request and our own buffer, through the cache. */
IOByteCount kpi_IOMemoryDescriptor_readBytes(IOMemoryDescriptor *self, IOByteCount offset, void *,
                                             IOByteCount n) {
    for (uint64_t i = 0; i < n; ++i)
        cpu_write(g_own->at(i), cpu_read(reinterpret_cast<Buffer *>(self)->at(offset + i)));
    return n;
}
IOByteCount kpi_IOMemoryDescriptor_writeBytes(IOMemoryDescriptor *self, IOByteCount offset, const void *,
                                              IOByteCount n) {
    for (uint64_t i = 0; i < n; ++i)
        cpu_write(reinterpret_cast<Buffer *>(self)->at(offset + i), cpu_read(g_own->at(i)));
    return n;
}
}

namespace {
void fill_random(uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; i += 4u) {
        const uint32_t w = g_random();
        std::memcpy(buf + i, &w, 4u);
    }
}

void run_mode(const char *mode, bool zeromap, bool fast_4k) {
    g_random.seed(1);
    g_drive.zeromap_enabled = zeromap;
    g_drive.fast_4k_enabled = fast_4k;
    g_drive.dc_ivac_mode = 0u;
    g_drive.fast_4k_hits = 0u;
    g_drive.read_ops = 0u;
    g_drive.write_ops = 0u;
    g_retries = 0u;
    g_bounced = 0u;
    g_map_calls = 0u;
    g_ptovirt_calls = 0u;
    g_phys_cache_ops = 0u;

    unsigned reads = 0u, writes = 0u, edges = 0u, sec512 = 0u, sec4k = 0u;
    for (int round = 0; round < 3000 && !g_failures; ++round) {
        static const uint64_t kStarts[] = {0u, 0u, 0u, 64u, 512u, 4u, 60u, 100u, 2052u, 4092u, 2050u, 7u};
        static const uint64_t kSectors512[] = {1u, 7u, 8u, 16u, 17u, 100u, 256u};
        static const uint64_t kSectors4k[] = {1u, 1u, 2u, 3u, 8u, 16u, 32u};
        const bool use_4k_sec = below(2u) != 0u;
        const uint32_t sb = use_4k_sec ? 4096u : 512u;
        g_drive.info.sector_bytes = sb;
        g_drive.info.total_blocks = kDiskBytes / sb;
        g_drive.info.max_transfer_bytes = (round % 8 == 0) ? 24576u : 8192u;
        const uint64_t nblks = use_4k_sec ? kSectors4k[below(7u)] : kSectors512[below(7u)];
        const bool write = below(2u) != 0u;
        Buffer b{vtable(), write ? kIODirectionOut : kIODirectionIn, kStarts[below(12u)], nblks * sb, {}};
        const uint64_t need_pages = (b.start + b.length + kPage - 1u) / kPage;
        if (round % 8 == 0) {
            const uint32_t first_page = below(64u - static_cast<uint32_t>(need_pages) + 1u);
            for (uint64_t i = 0; i < need_pages; ++i)
                b.page.push_back(first_page + static_cast<uint32_t>(i));
        } else {
            std::vector<uint32_t> pages(64u);
            for (uint32_t i = 0; i < 64u; ++i)
                pages[i] = i;
            std::shuffle(pages.begin(), pages.end(), g_random);
            for (uint64_t i = 0; i < need_pages; ++i)
                b.page.push_back(pages[i]);
        }
        const uint64_t block = below(static_cast<uint32_t>(g_drive.info.total_blocks - nblks + 1u));
        std::snprintf(g_case, sizeof(g_case),
                      "%s round %d: %s of %llu bytes (%uB sector), buffer %llu bytes into a page", mode,
                      round, write ? "write" : "read", static_cast<unsigned long long>(b.length), sb,
                      static_cast<unsigned long long>(b.start));

        g_cache.clear();
        fill_random(g_ram.data(), g_ram.size());
        fill_random(g_disk, sizeof(g_disk));
        g_request = &b;
        g_neighbours.clear();
        g_neighbour_value.clear();
        for (uint64_t i = 1; i <= b.start % kLine; ++i)
            g_neighbours.push_back(b.at(0u) - i);
        const uint64_t end = b.at(b.length - 1u) + 1u;
        for (uint64_t i = 0; (end + i) % kLine; ++i)
            g_neighbours.push_back(end + i);
        edges += !g_neighbours.empty();
        std::vector<uint8_t> data(b.length), before(g_disk, g_disk + kDiskBytes);
        for (uint64_t i = 0; i < b.length;
             ++i) { /* the CPU used the buffer just now: dirty lines everywhere */
            data[i] = static_cast<uint8_t>(g_random());
            cpu_write(b.at(i), data[i]);
        }

        IOStorageCompletion done{};
        done.action = completed;
        g_status = kIOReturnError;
        g_moved = 0u;
        CHECK(blk_doAsyncReadWrite(nullptr, reinterpret_cast<IOMemoryDescriptor *>(&b), block, nblks, nullptr,
                                   &done) == kIOReturnSuccess);
        CHECK(g_status == kIOReturnSuccess && g_moved == b.length);
        CHECK(!g_own);
        for (const auto &c : g_drive.slot)
            CHECK(!c.taken && !c.issued);
        step(50u);

        bool same = true;
        for (uint64_t i = 0; i < b.length; ++i)
            same &= write ? g_disk[block * sb + i] == data[i] : cpu_read(b.at(i)) == before[block * sb + i];
        CHECK(same);
        same = true;
        for (const auto &[at, v] : g_neighbour_value)
            same &= cpu_read(at) == v;
        CHECK(same);
        if (write) {
            std::memcpy(&before[block * sb], data.data(), b.length);
            ++writes;
        } else {
            ++reads;
        }
        if (use_4k_sec)
            ++sec4k;
        else
            ++sec512;
        CHECK(!std::memcmp(before.data(), g_disk, kDiskBytes)); /* nothing else on the disk changed */
    }
    CHECK(reads > 1000u && writes > 1000u && edges > 1000u && g_retries > 1000u && g_bounced > 100u);
    CHECK(sec512 > 1000u && sec4k > 1000u);
    if (!zeromap) {
        CHECK(g_map_calls > 1000u && g_ptovirt_calls == 0u && g_phys_cache_ops == 0u &&
              g_drive.fast_4k_hits == 0u);
    } else if (!fast_4k) {
        CHECK(g_map_calls == 0u && g_ptovirt_calls > 1000u && g_phys_cache_ops > 1000u &&
              g_drive.fast_4k_hits == 0u);
    } else {
        CHECK(g_map_calls == 0u && g_ptovirt_calls > 1000u && g_phys_cache_ops > 1000u &&
              g_drive.fast_4k_hits > 100u);
    }
    if (!g_failures) {
        std::printf("nvme cache (%s): OK, %u reads, %u writes, %u 512B, %u 4K, %u shared lines, %u retries, "
                    "%u bounced, %llu fast4k\n",
                    mode, reads, writes, sec512, sec4k, edges, g_retries, g_bounced,
                    static_cast<unsigned long long>(g_drive.fast_4k_hits));
    }
}
} // namespace

int main(int argc, char **argv) {
    const char *only = argc > 1 ? argv[1] : nullptr;
    if (!only || std::strcmp(only, "mapped") == 0) run_mode("mapped", false, false);
    if (!g_failures && (!only || std::strcmp(only, "zeromap") == 0)) run_mode("zeromap", true, false);
    if (!g_failures && (!only || std::strcmp(only, "fast4k") == 0)) run_mode("fast4k", true, true);
    return g_failures ? 1 : 0;
}
