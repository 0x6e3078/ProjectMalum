// SPDX-License-Identifier: MIT
/* Host test: the NVMe driver moves the right bytes for every type of request buffer, and never asks one for
 * its addresses in a way that panics the kernel. It compiles the driver's read/write path (cut out of
 * nvme_bcm2712.cpp by test_request_memory.py). */

#include "fake_descriptors.hpp"
#include "nvme_tail_chunk.hpp"
#if __has_include("request_memory.hpp")
#include "request_memory.hpp"
#endif

namespace malum {
namespace tail = ::malum::nvme::tail;

constexpr uint64_t kDiskBytes = 8ULL << 20;
constexpr uint32_t kPrpPageSize = 4096u, kMaxPrpListEntries = 512u;
constexpr uint32_t kNvmeRwFuaBit = 1u << 30, kIOStorageOptionForceUnitAccess = 0x0001u;
constexpr uint8_t kIoWrite = 1u, kIoRead = 2u;
enum class CacheOp : uint8_t;
uint8_t g_disk[kDiskBytes];
bool g_own_buffer;
uint64_t g_moved;

struct NvmeSqe {
    uint8_t opc;
    uint32_t nsid;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12;
};
struct NvmeDriver {
    struct {
        uint32_t sector_bytes = 512u, max_transfer_bytes = 256u * 1024u;
        uint64_t total_blocks = kDiskBytes / 512u;
    } info;
    bool online = true;
    bool zeromap_enabled = false;
    int lock = 0;
    tail::Config tail_cfg = {};
    uint64_t read_ops = 0u, write_ops = 0u;
    uint64_t tail_split_reqs = 0u, tail_split_chunks = 0u;
    bool ok[4] = {}, taken[4] = {};
} g_drive;
NvmeDriver *g_nvme = &g_drive;
uint64_t g_pages[4][512];

inline bool driver_online(const NvmeDriver &d) {
    return d.online;
}
inline void dsb_ishst() {}
inline bool sync_phys_range_no_barrier(uint64_t, uint64_t, CacheOp) {
    return false;
}
inline bool sync_md_phys(IOMemoryDescriptor *, uint64_t, uint64_t, CacheOp) {
    return false;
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
    return pa + 0x1000000000ULL;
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
    for (int i = 0; i < 4; ++i) {
        if (d.taken[i]) continue;
        d.taken[i] = true;
        return i;
    }
    return -1;
}
int acquire_slot(NvmeDriver &, tail::SlotClass = tail::SlotClass::Bulk, bool = false, bool * = nullptr,
                 bool * = nullptr) {
    return -2;
}
void release_slot(NvmeDriver &d, int i, uint32_t = 0u) {
    d.taken[i] = false;
}
bool await_io(NvmeDriver &d, int i, uint64_t, uint64_t = 0ULL) {
    return d.ok[i];
}
bool aborted(NvmeDriver &, int) {
    return false;
}

/* The drive: walks the PRPs, page by page. */
bool issue_io(NvmeDriver &d, int i, NvmeSqe cmd) {
    uint8_t *medium = g_disk + cmd.cdw10 * 512ULL;
    uint64_t left = (cmd.cdw12 + 1ULL) * 512u, page = cmd.prp1 - 0x1000000000ULL;
    const uint64_t pages = (left + page % kPrpPageSize + kPrpPageSize - 1u) / kPrpPageSize;
    for (uint32_t n = 0u; left > 0u; ++n) {
        if (n == 1u && pages == 2u) page = cmd.prp2 - 0x1000000000ULL;
        if (n >= 1u && pages > 2u) page = g_pages[i][n - 1u] - 0x1000000000ULL;
        uint64_t bytes = kPrpPageSize - page % kPrpPageSize;
        if (bytes > left) bytes = left;
        std::memcpy(cmd.opc == kIoRead ? fake::at(page) : medium,
                    cmd.opc == kIoRead ? medium : fake::at(page), bytes);
        medium += bytes;
        left -= bytes;
    }
    if (fake::g_buffers > 0) g_own_buffer = true;
    d.ok[i] = true;
    return true;
}

void completed(void *, void *, IOReturn status, uint64_t bytes) {
    CHECK(status == kIOReturnSuccess);
    g_moved = bytes;
}

#include "nvme_request.inc"

} // namespace malum

int main() {
    fake::every_type(
        g_disk, kDiskBytes, [](IOMemoryDescriptor *md, uint64_t block, uint64_t bytes, bool &direct) {
            IOStorageCompletion done{};
            done.action = completed;
            g_own_buffer = false;
            g_moved = 0u;
            CHECK(blk_doAsyncReadWrite(nullptr, md, block, bytes / 512u, nullptr, &done) == kIOReturnSuccess);
            direct = !g_own_buffer;
            return g_moved;
        });
    if (g_failures) return 1;
    std::puts("nvme request memory: OK");
    return 0;
}
