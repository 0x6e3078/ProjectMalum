// SPDX-License-Identifier: MIT
/* Host test for the order of unmap and completion in the SD and NVMe drivers. It compiles the drivers' own
 * request functions (cut out of the .cpp files by test_storage_completion.py) against a mock kernel.
 *
 * Once a completion runs, the owner may free the buffer's pages. A kernel mapping that is still there then
 * panics XNU: "pmap_recycle_page: page ... is referenced". */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include "nvme_tail_chunk.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

const char *g_case = "";

using IOReturn = int32_t;
using IODirection = uint32_t;
using IOByteCount = uint64_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnOffline = 2,
                   kIOReturnLockedWrite = 3, kIOReturnIOError = 4, kIOReturnNoMemory = 5;
constexpr IODirection kIODirectionIn = 1u, kIODirectionOut = 2u;
constexpr size_t kHostPageSize = 16384u;

struct OSObject {};
struct IOMemoryMap {};
struct IOStorageAttributes {
    uint32_t options;
};
struct IOLock {};
struct IOMemoryDescriptor {
    IODirection dir;
    uint64_t length;
};
struct IOStorageCompletion {
    void *target;
    void (*action)(void *target, void *parameter, IOReturn status, uint64_t bytes);
    void *parameter;
};

/* The mock kernel: how many mappings of the buffer exist, and what the completion saw. */
IOMemoryMap g_map;
alignas(64) uint8_t g_page[64];
int g_mapped, g_map_calls, g_locked, g_completions, g_mapped_at_completion, g_locked_at_completion;
IOReturn g_status;
uint64_t g_bytes;
bool g_io_ok = true, g_map_ok = true;
int g_io_calls, g_mapped_during_io;

void on_complete(void *, void *, IOReturn status, uint64_t bytes) {
    ++g_completions;
    g_mapped_at_completion = g_mapped;
    g_locked_at_completion = g_locked;
    g_status = status;
    g_bytes = bytes;
}

IOMemoryMap *kpi_IOMemoryDescriptor_map(IOMemoryDescriptor *, uint32_t) {
    if (!g_map_ok) return nullptr;
    ++g_mapped;
    ++g_map_calls;
    return &g_map;
}
void kpi_OSObject_release(const OSObject *) {
    --g_mapped;
}
uintptr_t kpi_IOMemoryMap_getVirtualAddress(IOMemoryMap *) {
    return reinterpret_cast<uintptr_t>(g_page);
}
IODirection kpi_IOMemoryDescriptor_getDirection(IOMemoryDescriptor *md) {
    return md->dir;
}
IOByteCount kpi_IOMemoryDescriptor_getLength(IOMemoryDescriptor *md) {
    return md->length;
}

namespace led {
void activity() {}
} // namespace led

void reset(const char *name, bool io_ok) {
    g_case = name;
    g_mapped = g_map_calls = g_locked = g_completions = g_io_calls = g_mapped_during_io = 0;
    g_mapped_at_completion = g_locked_at_completion = -1;
    g_io_ok = io_ok;
}

/* What every request that got as far as the device must satisfy. */
void check_done(int maps, IOReturn status) {
    CHECK(g_completions == 1);
    CHECK(g_status == status);
    CHECK(g_map_calls == maps);
    CHECK(g_io_calls > 0 && g_mapped_during_io == maps); /* not unmapped too early either */
    CHECK(g_mapped_at_completion == 0);
    CHECK(g_locked_at_completion == 0);
    CHECK(g_mapped == 0);
}

namespace sd {

constexpr uint32_t kBlockSize = 512u, kMaxChunkSectors = 1024u;
constexpr size_t kDmaBufBytes = kMaxChunkSectors * kBlockSize;
struct PhysSeg {
    uint64_t pa;
    uint32_t len;
};
struct {
    IOLock *lock;
    uint64_t block_count;
    bool online, read_only, use_adma2, direct_read, direct_write;
    uint8_t *bounce;
} g_ctl;

void kpi_IOLockLock(IOLock *) {
    ++g_locked;
}
void kpi_IOLockUnlock(IOLock *) {
    --g_locked;
}
template <typename... Args> void klog(const char *, Args...) {}
bool is_active_instance(void *) {
    return true;
}
void complete_storage(IOStorageCompletion *c, IOReturn status, uint64_t bytes) {
    c->action(c->target, c->parameter, status, bytes);
}
namespace request_memory {
bool has_segments(const IOMemoryDescriptor *) {
    return true;
}
uint64_t segment(IOMemoryDescriptor *md, IOByteCount off, IOByteCount *len) {
    *len = md->length - off;
    return 0x40000000u + off;
}
} // namespace request_memory
IOByteCount kpi_IOMemoryDescriptor_readBytes(IOMemoryDescriptor *, IOByteCount, void *, IOByteCount n) {
    return n;
}
IOByteCount kpi_IOMemoryDescriptor_writeBytes(IOMemoryDescriptor *, IOByteCount, const void *,
                                              IOByteCount n) {
    return n;
}
bool transfer(uint64_t, uint32_t, bool, uint8_t *, const PhysSeg * = nullptr, uint32_t = 0u) {
    ++g_io_calls;
    g_mapped_during_io = g_mapped;
    return g_io_ok;
}

#include "sd_request.inc"

void run() {
    static IOLock lock;
    static uint8_t bounce[64];
    g_ctl = {&lock, 1u << 20, true, false, true, true, true, bounce};
    IOStorageCompletion done{nullptr, on_complete, nullptr};
    constexpr uint64_t kBlocks = 2048u; /* two chunks */
    for (const IODirection dir : {kIODirectionIn, kIODirectionOut}) {
        for (const bool direct : {true, false}) {
            for (const bool io_ok : {true, false}) {
                /* The other direction is set the other way round: each switch must only affect its own. */
                g_ctl.direct_read = (dir == kIODirectionIn) == direct;
                g_ctl.direct_write = (dir == kIODirectionOut) == direct;
                IOMemoryDescriptor md{dir, kBlocks * kBlockSize};
                reset(direct ? "sd direct" : "sd bounce", io_ok);
                CHECK(blk_doAsyncReadWrite(nullptr, &md, 8u, kBlocks, nullptr, &done) == kIOReturnSuccess);
                check_done(direct ? 1 : 0, io_ok ? kIOReturnSuccess : kIOReturnIOError);
                CHECK(g_bytes == (io_ok ? md.length : 0u));
            }
        }
    }
}

} // namespace sd

namespace nvme {
namespace tail = ::malum::nvme::tail;

constexpr uint32_t kIOStorageOptionForceUnitAccess = 0x0001u;
enum class CacheOp : uint8_t;
struct BufferMapping;

struct NvmeDriver {
    bool online;
    bool zeromap_enabled;
    IOLock *lock;
    struct {
        uint32_t max_transfer_bytes, sector_bytes;
    } info;
    tail::Config tail_cfg;
    uint64_t read_ops, write_ops;
    uint64_t tail_split_reqs, tail_split_chunks;
};
NvmeDriver *g_nvme;

bool driver_online(const NvmeDriver &d) {
    return d.online;
}
bool sync_phys_range_no_barrier(uint64_t, uint64_t, CacheOp) {
    return false;
}
bool sync_md_phys(IOMemoryDescriptor *, uint64_t, uint64_t, CacheOp) {
    return false;
}
void tail_limits(NvmeDriver &d, bool, uint32_t hw_window, uint32_t &max_blks, uint32_t &win) {
    max_blks = d.info.max_transfer_bytes / d.info.sector_bytes;
    win = hw_window;
}

namespace platform {
struct ScopedIoLock {
    explicit ScopedIoLock(IOLock *) { ++g_locked; }
    ~ScopedIoLock() { --g_locked; }
};
void dsb_sy() {}
} // namespace platform

void cpu_cache_clean(void *, size_t) {
    CHECK(g_mapped == 1);
}
void cpu_cache_clean_inv(void *, size_t) {
    CHECK(g_mapped == 1);
}
int try_acquire_slot(NvmeDriver &, tail::SlotClass = tail::SlotClass::Bulk, bool = false, bool * = nullptr,
                     bool * = nullptr) {
    return 0;
}
int acquire_slot(NvmeDriver &, tail::SlotClass = tail::SlotClass::Bulk, bool = false, bool * = nullptr,
                 bool * = nullptr) {
    return 0;
}
void release_slot(NvmeDriver &, int, uint32_t = 0u) {}
bool aborted(const NvmeDriver &, int) {
    return false;
}
bool await_io(NvmeDriver &, int, uint64_t, uint64_t = 0ULL) {
    return g_io_ok;
}
IOReturn start_rw(NvmeDriver &, int, IOMemoryDescriptor *, uint64_t, uint64_t, uint64_t, bool, bool, bool,
                  bool &, BufferMapping &, uint64_t, uint64_t, uint64_t &contig_pa_out) {
    contig_pa_out = 0ULL;
    ++g_io_calls;
    g_mapped_during_io = g_mapped;
    return kIOReturnSuccess;
}

namespace request_memory {
bool has_segments(const IOMemoryDescriptor *) {
    return true;
}
uint64_t segment(IOMemoryDescriptor *md, IOByteCount off, IOByteCount *len) {
    *len = md->length - off;
    return 0x40000000u + off;
}
} // namespace request_memory
/* Its own buffer needs memory too: here there is none. */
IOReturn bounced_rw(NvmeDriver &, IOMemoryDescriptor *, uint64_t, uint64_t, bool, bool, uint64_t &) {
    return kIOReturnNoMemory;
}

#include "nvme_request.inc"

void run() {
    static IOLock lock;
    static NvmeDriver d{true, false, &lock, {128u * 1024u, 512u}, {}, 0u, 0u, 0u, 0u};
    g_nvme = &d;
    IOStorageCompletion done{nullptr, on_complete, nullptr};
    constexpr uint64_t kBlocks = 2048u;
    for (const IODirection dir : {kIODirectionIn, kIODirectionOut}) {
        for (const bool io_ok : {true, false}) {
            IOMemoryDescriptor md{dir, kBlocks * 512u};
            reset("nvme", io_ok);
            CHECK(blk_doAsyncReadWrite(nullptr, &md, 8u, kBlocks, nullptr, &done) == kIOReturnSuccess);
            check_done(1, io_ok ? kIOReturnSuccess : kIOReturnIOError);
            CHECK(g_bytes == (io_ok ? md.length : 0u));
        }
        /* No mapping, no cache maintenance: the transfer must not start. */
        IOMemoryDescriptor md{dir, kBlocks * 512u};
        reset("nvme, no mapping", true);
        g_map_ok = false;
        CHECK(blk_doAsyncReadWrite(nullptr, &md, 8u, kBlocks, nullptr, &done) == kIOReturnNoMemory);
        CHECK(g_io_calls == 0 && g_completions == 0);
        g_map_ok = true;
    }
}

} // namespace nvme

} // namespace

int main() {
    sd::run();
    nvme::run();
    if (g_failures) return 1;
    std::puts("storage completion order: OK");
    return 0;
}
