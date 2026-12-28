// SPDX-License-Identifier: MIT
/* Comprehensive host + adversarial concurrency test for adaptive 256 KiB write chunking.
 * Compiles the real slot-admission, start_rw, blk_doSynchronizeCache, direct_rw, bounced_rw,
 * blk_doAsyncReadWrite, and tail_stats functions cut directly from drivers/bcm2712/nvme_bcm2712.cpp. */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nvme_io_slots.hpp"
#include "nvme_tail_chunk.hpp"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

namespace slots = malum::nvme::slots;
namespace tail = malum::nvme::tail;

namespace {

using IOReturn = int32_t;
inline constexpr IOReturn kIOReturnSuccess = 0;
inline constexpr IOReturn kIOReturnIOError = -536870198;
inline constexpr IOReturn kIOReturnBadArgument = -536870206;
inline constexpr IOReturn kIOReturnNoMemory = -536870211;
inline constexpr IOReturn kIOReturnNotReady = -536870184;

inline constexpr uint32_t kIODirectionIn = 1u;
inline constexpr uint32_t kIODirectionOut = 2u;
inline constexpr uint32_t kIODirectionInOut = 3u;
inline constexpr int kThreadAwakened = 0;

inline constexpr uint8_t kIoFlush = 0x00u;
inline constexpr uint8_t kIoWrite = 0x01u;
inline constexpr uint8_t kIoRead = 0x02u;
inline constexpr uint32_t kNvmeRwFuaBit = 1u << 30;
inline constexpr uint32_t kIOStorageOptionForceUnitAccess = 0x0001u;

inline constexpr uint32_t kIoSlots = 63u;
inline constexpr uint32_t kPrpPageSize = 4096u;
inline constexpr uint32_t kMaxPrpListEntries = 512u;

struct IOStorageAttributes {
    uint32_t options;
    uint32_t reserved0;
    uint64_t reserved[4];
};

using IOStorageCompletionAction = void (*)(void *target, void *parameter, IOReturn status,
                                           uint64_t actualByteCount);
struct IOStorageCompletion {
    void *target;
    IOStorageCompletionAction action;
    void *parameter;
};

struct OSObject {};
struct IOMemoryDescriptor {
    uint32_t direction = kIODirectionIn;
    uint8_t *buf = nullptr;
    uint64_t len = 0ULL;
    uint64_t fake_pa_base = 0x10000000ULL;
    bool has_segs = true;
    bool allow_zeromap = true;
    bool allow_map = true;
    std::atomic<uint32_t> active_dma{0u};
    bool freed = false;
};

struct IOBufferMemoryDescriptor {
    IOMemoryDescriptor md;
    std::vector<uint8_t> storage;
};

struct IOLock {
    std::mutex mu;
};

void kpi_IOLockLock(IOLock *l) noexcept {
    l->mu.lock();
}
void kpi_IOLockUnlock(IOLock *l) noexcept {
    l->mu.unlock();
}

namespace platform {
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lk) noexcept : l(lk) { kpi_IOLockLock(l); }
    ~ScopedIoLock() noexcept { kpi_IOLockUnlock(l); }
};
inline uint64_t phys_to_bcm2712_dma(uint64_t pa) noexcept {
    return pa;
}
inline void dsb_sy() noexcept {
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
inline void dsb_st() noexcept {
    std::atomic_thread_fence(std::memory_order_release);
}
} // namespace platform

inline void dsb_ishst() noexcept {
    std::atomic_thread_fence(std::memory_order_release);
}

namespace led {
inline void activity() noexcept {}
} // namespace led

enum class CacheOp : uint8_t { Clean, CleanInvalidate };

struct BufferMapping {
    uint64_t va = 0ULL;
    IOMemoryDescriptor *md = nullptr;
    bool ensure_mapped(IOMemoryDescriptor *m) noexcept {
        if (!m || !m->allow_map) return false;
        md = m;
        va = m->fake_pa_base;
        return true;
    }
    void sync(uint64_t, uint64_t, CacheOp) noexcept {}
};

thread_local IOMemoryDescriptor *tl_dma_md = nullptr;

namespace request_memory {
inline bool has_segments(IOMemoryDescriptor *md) noexcept {
    return md && md->has_segs;
}
inline uint64_t segment(IOMemoryDescriptor *md, uint64_t off, uint64_t *seg_len) noexcept {
    tl_dma_md = md;
    if (!md || !md->has_segs || off >= md->len) {
        if (seg_len) *seg_len = 0ULL;
        return 0ULL;
    }
    if (seg_len) *seg_len = md->len - off;
    return md->fake_pa_base + off;
}
} // namespace request_memory

/* Controlled virtual + real clock so deterministic tests can jump time cleanly. */
std::atomic<bool> g_use_fake_clock{true};
std::atomic<uint64_t> g_fake_now_us{1000000ULL};

uint64_t now_usec() noexcept {
    if (g_use_fake_clock.load(std::memory_order_relaxed)) {
        return g_fake_now_us.load(std::memory_order_relaxed);
    }
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

struct WaitHub {
    std::mutex mu;
    std::condition_variable cv;
    std::unordered_map<void *, uint64_t> gen;
};
WaitHub g_wait_hub;

void kpi_thread_wakeup_prim(void *chan, bool one_thread, int) noexcept {
    std::lock_guard<std::mutex> lk(g_wait_hub.mu);
    ++g_wait_hub.gen[chan];
    if (one_thread)
        g_wait_hub.cv.notify_one();
    else
        g_wait_hub.cv.notify_all();
}

uint32_t kpi_IOMemoryDescriptor_getDirection(IOMemoryDescriptor *md) noexcept {
    return md ? md->direction : 0u;
}

uint64_t kpi_IOMemoryDescriptor_readBytes(IOMemoryDescriptor *md, uint64_t off, void *dst,
                                          uint64_t len) noexcept {
    if (!md || !md->buf || off + len > md->len) return 0ULL;
    std::memcpy(dst, md->buf + off, len);
    return len;
}

uint64_t kpi_IOMemoryDescriptor_writeBytes(IOMemoryDescriptor *md, uint64_t off, const void *src,
                                           uint64_t len) noexcept {
    if (!md || !md->buf || off + len > md->len) return 0ULL;
    std::memcpy(md->buf + off, src, len);
    return len;
}

std::atomic<bool> g_bounce_alloc_fail{false};
std::atomic<uint64_t> g_bounce_live_count{0ULL};

IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(uint32_t dir, uint64_t len,
                                                                   uint64_t) noexcept {
    if (g_bounce_alloc_fail.load(std::memory_order_relaxed)) return nullptr;
    auto *b = new IOBufferMemoryDescriptor();
    b->storage.resize(len, 0u);
    b->md.direction = dir;
    b->md.buf = b->storage.data();
    b->md.len = len;
    b->md.fake_pa_base = 0x20000000ULL;
    b->md.has_segs = true;
    b->md.allow_zeromap = true;
    b->md.allow_map = true;
    g_bounce_live_count.fetch_add(1ULL, std::memory_order_relaxed);
    return b;
}

void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *b) noexcept {
    return b ? b->storage.data() : nullptr;
}

IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *, uint32_t) noexcept {
    return kIOReturnSuccess;
}

IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *md, uint32_t) noexcept {
    /* CRITICAL INVARIANT: DMA must be completely drained before bounce buffer complete/release! */
    CHECK(md->active_dma.load(std::memory_order_seq_cst) == 0u);
    return kIOReturnSuccess;
}

void kpi_OSObject_release(const OSObject *obj) noexcept {
    auto *b = const_cast<IOBufferMemoryDescriptor *>(reinterpret_cast<const IOBufferMemoryDescriptor *>(obj));
    CHECK(b->md.active_dma.load(std::memory_order_seq_cst) == 0u);
    g_bounce_live_count.fetch_sub(1ULL, std::memory_order_relaxed);
    delete b;
}

struct NvmeSqe {
    uint8_t opc;
    uint8_t flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t rsvd2;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
};

struct RecordedCmd {
    uint8_t opc;
    uint64_t lba;
    uint32_t nblocks;
    bool fua;
    uint64_t prp1;
    uint64_t prp2;
    bool is_retry;
};

struct TailStats {
    uint32_t chunk_bytes;
    uint32_t fg_grace_us;
    uint32_t bg_fg_window;
    uint64_t split_reqs;
    uint64_t split_chunks;
    uint64_t fg_read_signals;
    uint64_t bg_throttled;
    uint64_t bg_promoted;
};

struct ControllerInfo {
    bool online = true;
    uint32_t sector_bytes = 512u;
    uint64_t total_blocks = 8ULL * 1024ULL * 1024ULL;
    uint32_t max_transfer_bytes = 1024u * 1024u; /* 1 MiB MDTS */
};

struct NvmeDriver {
    bool online = true;
    bool zeromap_enabled = true;
    IOLock *lock = nullptr;
    slots::Table<kIoSlots> io{};
    uint32_t io_free_waiters = 0u;
    uint8_t tail_slot_class[kIoSlots]{};
    uint32_t tail_fg_reads_in_flight = 0u;
    uint32_t tail_fg_in_flight = 0u;
    uint32_t tail_bg_in_flight = 0u;
    uint32_t tail_bg_writes_in_flight = 0u;
    uint32_t tail_fg_waiters = 0u;
    uint32_t tail_fg_read_waiters = 0u;
    uint32_t tail_bg_waiters = 0u;
    uint32_t tail_bg_other_waiters = 0u;
    uint64_t tail_last_fg_read_us = 0ULL;
    uint64_t tail_oldest_bg_wait_us = 0ULL;
    uint64_t tail_slot_start_us[kIoSlots]{};
    uint64_t tail_oldest_fg_read_start_us = 0ULL;
    tail::Config tail_cfg{};
    tail::PaceState tail_pace{};
    uint64_t tail_split_reqs = 0ULL;
    uint64_t tail_split_chunks = 0ULL;
    uint64_t tail_fg_read_signals = 0ULL;
    uint64_t tail_bg_throttled = 0ULL;
    uint64_t tail_bg_promoted = 0ULL;
    uint64_t tail_bg_paced = 0ULL;
    ControllerInfo info{};
    uint64_t read_ops = 0ULL;
    uint64_t write_ops = 0ULL;

    /* Test mock state */
    uint64_t prp_pages[kIoSlots][kMaxPrpListEntries]{};
    std::mutex mock_mu;
    std::vector<uint8_t> disk;
    std::vector<RecordedCmd> history;
    NvmeSqe slot_cmd[kIoSlots]{};
    IOMemoryDescriptor *slot_md[kIoSlots]{};
    bool slot_aborted[kIoSlots]{};
    int fail_write_chunk_idx = -1;       /* permanent media error on Nth write chunk */
    int abort_once_write_chunk_idx = -1; /* reset-abort once on Nth write chunk */
    int write_chunk_counter = 0;
    uint32_t io_delay_us = 0u;
    std::atomic<uint32_t> active_dma_global{0u};
};

NvmeDriver *g_nvme = nullptr;

inline volatile uint64_t *slot_page(NvmeDriver &d, int i) noexcept {
    return d.prp_pages[i];
}
inline uint64_t slot_page_dma(const NvmeDriver &d, int i) noexcept {
    return reinterpret_cast<uint64_t>(d.prp_pages[i]);
}

bool sync_phys_range_no_barrier(uint64_t, uint64_t, CacheOp) noexcept {
    return true;
}
bool sync_md_phys(IOMemoryDescriptor *md, uint64_t, uint64_t, CacheOp) noexcept {
    return md && md->allow_zeromap;
}

void unlock_and_sleep(NvmeDriver &d, void *chan, uint64_t sleep_us = 1000ULL) noexcept {
    uint64_t gen_before = 0ULL;
    {
        std::lock_guard<std::mutex> lk(g_wait_hub.mu);
        gen_before = g_wait_hub.gen[chan];
    }
    kpi_IOLockUnlock(d.lock);
    std::unique_lock<std::mutex> lk(g_wait_hub.mu);
    const uint64_t wait_us = sleep_us < 50ULL ? 50ULL : (sleep_us > 1000ULL ? 1000ULL : sleep_us);
    g_wait_hub.cv.wait_for(lk, std::chrono::microseconds(wait_us),
                           [&]() { return g_wait_hub.gen[chan] != gen_before; });
}

bool issue_io(NvmeDriver &d, int i, NvmeSqe cmd) noexcept {
    std::lock_guard<std::mutex> lk(d.mock_mu);
    if (!d.online) return false;
    d.slot_cmd[i] = cmd;
    d.slot_aborted[i] = false;
    d.slot_md[i] = (cmd.opc == kIoFlush) ? nullptr : tl_dma_md;
    if (d.slot_md[i]) {
        CHECK(!d.slot_md[i]->freed);
        d.slot_md[i]->active_dma.fetch_add(1u, std::memory_order_seq_cst);
    }
    d.active_dma_global.fetch_add(1u, std::memory_order_seq_cst);
    const uint64_t lba = static_cast<uint64_t>(cmd.cdw10) | (static_cast<uint64_t>(cmd.cdw11) << 32);
    const uint32_t nblocks = (cmd.cdw12 & 0xFFFFu) + 1u;
    const bool fua = (cmd.cdw12 & kNvmeRwFuaBit) != 0u;
    d.history.push_back(RecordedCmd{cmd.opc, lba, nblocks, fua, cmd.prp1, cmd.prp2, false});
    return true;
}

bool aborted(const NvmeDriver &d, int i) noexcept {
    return d.slot_aborted[i];
}

bool await_io(NvmeDriver &d, int i, uint64_t, uint64_t = 0ULL) noexcept {
    if (d.io_delay_us > 0u) {
        std::this_thread::sleep_for(std::chrono::microseconds(d.io_delay_us));
    }
    std::lock_guard<std::mutex> lk(d.mock_mu);
    const NvmeSqe cmd = d.slot_cmd[i];
    IOMemoryDescriptor *md = d.slot_md[i];
    d.slot_md[i] = nullptr;
    if (md) {
        CHECK(!md->freed);
        md->active_dma.fetch_sub(1u, std::memory_order_seq_cst);
    }
    d.active_dma_global.fetch_sub(1u, std::memory_order_seq_cst);

    if (cmd.opc == kIoFlush) return d.online;

    const uint64_t lba = static_cast<uint64_t>(cmd.cdw10) | (static_cast<uint64_t>(cmd.cdw11) << 32);
    const uint32_t nblocks = (cmd.cdw12 & 0xFFFFu) + 1u;
    const uint64_t bytes = static_cast<uint64_t>(nblocks) * d.info.sector_bytes;
    const uint64_t disk_off = lba * d.info.sector_bytes;

    if (cmd.opc == kIoWrite) {
        const int idx = d.write_chunk_counter++;
        if (d.abort_once_write_chunk_idx == idx) {
            d.abort_once_write_chunk_idx = -1;
            d.slot_aborted[i] = true;
            return false;
        }
        if (d.fail_write_chunk_idx == idx) {
            d.slot_aborted[i] = false;
            return false;
        }
        if (md && md->buf && disk_off + bytes <= d.disk.size()) {
            const uint64_t buf_off = cmd.prp1 - md->fake_pa_base;
            CHECK(buf_off + bytes <= md->len);
            std::memcpy(d.disk.data() + disk_off, md->buf + buf_off, bytes);
        }
    } else if (cmd.opc == kIoRead) {
        if (md && md->buf && disk_off + bytes <= d.disk.size()) {
            const uint64_t buf_off = cmd.prp1 - md->fake_pa_base;
            CHECK(buf_off + bytes <= md->len);
            std::memcpy(md->buf + buf_off, d.disk.data() + disk_off, bytes);
        }
    }
    return d.online;
}

/* ---- Include real driver functions cut from drivers/bcm2712/nvme_bcm2712.cpp ---- */
#include "nvme_tail_driver.inc"

struct CompletionRecord {
    std::atomic<int> calls{0};
    IOReturn status = kIOReturnIOError;
    uint64_t actual = 0ULL;
    IOMemoryDescriptor *md = nullptr;
};

void record_completion(void *target, void *, IOReturn status, uint64_t actual) noexcept {
    auto *r = static_cast<CompletionRecord *>(target);
    /* CRITICAL INVARIANT: DMA must be completely finished before completion callback fires! */
    if (r->md) CHECK(r->md->active_dma.load(std::memory_order_seq_cst) == 0u);
    r->calls.fetch_add(1, std::memory_order_seq_cst);
    r->status = status;
    r->actual = actual;
}

void reset_driver(NvmeDriver &d, IOLock &lock, uint32_t chunk_kb, uint32_t grace_us = 50000u) {
    d.online = true;
    d.zeromap_enabled = true;
    d.lock = &lock;
    d.io = slots::Table<kIoSlots>{};
    d.io_free_waiters = 0u;
    std::memset(d.tail_slot_class, 0, sizeof(d.tail_slot_class));
    d.tail_fg_reads_in_flight = 0u;
    d.tail_fg_in_flight = 0u;
    d.tail_bg_in_flight = 0u;
    d.tail_bg_writes_in_flight = 0u;
    d.tail_fg_waiters = 0u;
    d.tail_fg_read_waiters = 0u;
    d.tail_bg_waiters = 0u;
    d.tail_bg_other_waiters = 0u;
    d.tail_last_fg_read_us = 0ULL;
    d.tail_oldest_bg_wait_us = 0ULL;
    d.tail_cfg = tail::Config{};
    d.tail_cfg.hw_slots = kIoSlots;
    d.tail_cfg.bg_chunk_bytes =
        tail::sanitize_chunk_bytes(chunk_kb, d.info.sector_bytes, d.info.max_transfer_bytes);
    d.tail_cfg.fg_grace_us = grace_us;
    d.tail_split_reqs = 0ULL;
    d.tail_split_chunks = 0ULL;
    d.tail_fg_read_signals = 0ULL;
    d.tail_bg_throttled = 0ULL;
    d.tail_bg_promoted = 0ULL;
    d.read_ops = 0ULL;
    d.write_ops = 0ULL;
    d.history.clear();
    d.fail_write_chunk_idx = -1;
    d.abort_once_write_chunk_idx = -1;
    d.write_chunk_counter = 0;
    d.io_delay_us = 0u;
    d.active_dma_global.store(0u);
    g_nvme = &d;
}

void test_policy_unit() {
    /* 1. sanitize_chunk_bytes */
    CHECK(tail::sanitize_chunk_bytes(0u, 512u, 1048576u) == 0u);
    CHECK(tail::sanitize_chunk_bytes(16u, 512u, 1048576u) == 65536u);
    CHECK(tail::sanitize_chunk_bytes(256u, 512u, 1048576u) == 262144u);
    CHECK(tail::sanitize_chunk_bytes(4096u, 512u, 1048576u) == 1048576u);
    CHECK(tail::sanitize_chunk_bytes(256u, 4096u, 1048576u) == 262144u);
    CHECK(tail::sanitize_chunk_bytes(256u, 0u, 1048576u) == 0u);
    CHECK(tail::sanitize_chunk_bytes(256u, 8192u, 1048576u) % 8192u == 0u);

    /* 2. classify_rw */
    CHECK(tail::classify_rw(false, false, 4096u) == tail::SlotClass::FgSmallRead);
    CHECK(tail::classify_rw(false, false, 16384u) == tail::SlotClass::FgSmallRead);
    CHECK(tail::classify_rw(false, false, 32768u) == tail::SlotClass::Bulk);
    CHECK(tail::classify_rw(true, true, 4096u) == tail::SlotClass::FgPriority);
    CHECK(tail::classify_rw(true, false, 4096u) == tail::SlotClass::BgWrite);
    CHECK(tail::classify_rw(true, true, 262144u) == tail::SlotClass::BgWrite);

    /* 3. fg_read_active & effective limits */
    tail::Config cfg{};
    cfg.bg_chunk_bytes = 262144u;
    cfg.fg_grace_us = 50000u;
    tail::State st{};
    st.now_us = 100000ULL;
    CHECK(!tail::fg_read_active(cfg, st));
    CHECK(tail::effective_cmd_max_blocks(cfg, st, true, 512u, 1048576u) == 2048u);

    /* FG FUA/Flush in flight alone (fg_reads_in_flight == 0) must NOT trigger write chunking */
    st.fg_in_flight = 1u;
    st.fg_reads_in_flight = 0u;
    CHECK(!tail::fg_read_active(cfg, st));

    /* Quiet sequential read (no FG small read active) keeps full 1 MiB MDTS and full window */
    CHECK(tail::effective_cmd_max_blocks(cfg, st, false, 512u, 1048576u) == 2048u);
    CHECK(tail::effective_window(cfg, st, false, 16u) == 16u);

    /* FG small read active -> both BG write and large BG read split to 256 KiB (512 blks), window 1 */
    st.fg_reads_in_flight = 1u;
    CHECK(tail::fg_read_active(cfg, st));
    CHECK(tail::effective_cmd_max_blocks(cfg, st, true, 512u, 1048576u) == 512u);
    CHECK(tail::effective_cmd_max_blocks(cfg, st, false, 512u, 1048576u) == 512u);
    CHECK(tail::effective_window(cfg, st, true, 16u) == 1u);
    CHECK(tail::effective_window(cfg, st, false, 16u) == 1u);

    /* Grace boundary */
    st.fg_reads_in_flight = 0u;
    st.last_fg_read_us = 100000ULL;
    st.now_us = 149999ULL;
    CHECK(tail::fg_read_active(cfg, st));
    st.now_us = 150000ULL;
    CHECK(!tail::fg_read_active(cfg, st));

    /* 4. Anti-starvation admission & wakeup */
    st.now_us = 200000ULL;
    st.last_fg_read_us = 199000ULL;
    st.free_slots = 8u; /* == fg_reserve */
    st.bg_in_flight = 0u;
    bool promoted = false, throttled = false;
    CHECK(!tail::can_admit(cfg, st, tail::SlotClass::Bulk, true, 195000ULL, &promoted, &throttled));
    CHECK(!promoted && throttled);
    CHECK(tail::can_admit(cfg, st, tail::SlotClass::Bulk, true, 179000ULL, &promoted, &throttled));
    CHECK(promoted && !throttled);

    /* When FG waiter exists and only 1 slot free: 1 overdue BG with bg_in_flight==0 makes progress
     * (leaving 62/63 slots FG), while a 2nd BG (bg_in_flight>=1) leaves the last slot for FG. */
    st.free_slots = 1u;
    st.fg_waiters = 1u;
    st.bg_in_flight = 0u;
    CHECK(tail::can_admit(cfg, st, tail::SlotClass::BgWrite, true, 179000ULL, &promoted, &throttled));
    st.bg_in_flight = 1u;
    CHECK(!tail::can_admit(cfg, st, tail::SlotClass::BgWrite, true, 179000ULL, &promoted, &throttled));
    CHECK(tail::can_admit(cfg, st, tail::SlotClass::FgSmallRead, false, 0ULL));

    /* 5. SplitAggregator contiguous prefix */
    tail::SplitAggregator agg{};
    agg.init(2048u, 512u);
    agg.record_issued();
    agg.record_issued();
    agg.record_issued();
    agg.record_issued();
    agg.record_completed(0u, true);
    agg.record_completed(1024u, false);
    agg.record_completed(512u, false);
    agg.record_completed(1536u, true);
    CHECK(agg.all_drained() && !agg.succeeded());
    CHECK(agg.moved_bytes() == 512ULL * 512ULL);
}

void test_driver_scenarios() {
    IOLock lock;
    NvmeDriver d;
    d.disk.assign(8u * 1024u * 1024u, 0xAAu);

    auto run_rw = [&](bool is_write, bool fua, uint64_t lba, std::vector<uint8_t> &buf,
                      uint64_t fake_pa = 0x10000000ULL, bool has_segs = true) {
        IOMemoryDescriptor md{};
        md.direction = is_write ? kIODirectionOut : kIODirectionIn;
        md.buf = buf.data();
        md.len = buf.size();
        md.fake_pa_base = fake_pa;
        md.has_segs = has_segs;
        IOStorageAttributes attr{};
        attr.options = fua ? kIOStorageOptionForceUnitAccess : 0u;
        CompletionRecord rec{};
        rec.md = &md;
        IOStorageCompletion comp{&rec, record_completion, nullptr};
        tl_dma_md = &md;
        const IOReturn ret =
            blk_doAsyncReadWrite(nullptr, &md, lba, buf.size() / d.info.sector_bytes, &attr, &comp);
        tl_dma_md = nullptr;
        CHECK(md.active_dma.load(std::memory_order_seq_cst) == 0u);
        md.freed = true;
        return std::make_pair(ret, std::make_tuple(rec.calls.load(), rec.status, rec.actual));
    };

    /* Scenario 1: Default OFF (bg_chunk_kb=0) -> 1 MiB write stays 1 single command even right after 4K read */
    g_use_fake_clock.store(true);
    g_fake_now_us.store(1000000ULL);
    reset_driver(d, lock, 0u);
    std::vector<uint8_t> r4k(4096u, 0u);
    std::vector<uint8_t> w1m(1048576u, 0x5Au);
    auto [ret_r0, c_r0] = run_rw(false, false, 0u, r4k);
    CHECK(ret_r0 == kIOReturnSuccess && std::get<0>(c_r0) == 1 && std::get<1>(c_r0) == kIOReturnSuccess);
    auto [ret_w0, c_w0] = run_rw(true, false, 100u, w1m);
    CHECK(ret_w0 == kIOReturnSuccess && std::get<0>(c_w0) == 1 && std::get<2>(c_w0) == 1048576ULL);
    CHECK(d.history.size() == 2u && d.history[1].nblocks == 2048u);
    TailStats ts0 = tail_stats();
    CHECK(ts0.chunk_bytes == 0u && ts0.split_reqs == 0u && ts0.split_chunks == 0u &&
          ts0.fg_read_signals == 0u);

    /* Scenario 2: Enabled (256 KiB), QUIET sequential write -> 1 single 1 MiB command (no penalty!) */
    reset_driver(d, lock, 256u, 50000u);
    auto [ret_wq, c_wq] = run_rw(true, false, 0u, w1m);
    CHECK(ret_wq == kIOReturnSuccess && std::get<2>(c_wq) == 1048576ULL);
    CHECK(d.history.size() == 1u && d.history[0].nblocks == 2048u);
    CHECK(tail_stats().split_reqs == 0u && tail_stats().split_chunks == 0u);

    /* Scenario 3: Flush + small FUA write must NOT trigger BG write splitting */
    CHECK(blk_doSynchronizeCache(nullptr) == kIOReturnSuccess);
    std::vector<uint8_t> w4k(4096u, 0x33u);
    auto [ret_wfua, c_wfua] = run_rw(true, true, 8u, w4k);
    CHECK(ret_wfua == kIOReturnSuccess && d.history.back().fua);
    d.history.clear();
    auto [ret_wq2, c_wq2] = run_rw(true, false, 2048u, w1m);
    CHECK(ret_wq2 == kIOReturnSuccess && d.history.size() == 1u && d.history[0].nblocks == 2048u);
    CHECK(tail_stats().fg_read_signals == 0u && tail_stats().split_reqs == 0u);

    /* Scenario 4: Large read (512 KiB) neither triggers splitting nor gets split itself */
    std::vector<uint8_t> r512k(524288u, 0u);
    d.history.clear();
    auto [ret_rlg, c_rlg] = run_rw(false, false, 0u, r512k);
    CHECK(ret_rlg == kIOReturnSuccess && d.history.size() == 1u && d.history[0].nblocks == 1024u);
    CHECK(tail_stats().fg_read_signals == 0u);

    /* Scenario 5: Recent 4 KiB FG read -> 1 MiB BG write splits into 4 exact 256 KiB chunks,
     * data verified byte-for-byte, large read still unsplit, grace expiry returns to 1 MiB! */
    for (size_t i = 0; i < w1m.size(); ++i)
        w1m[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
    d.history.clear();
    auto [ret_fg, c_fg] = run_rw(false, false, 0u, r4k);
    CHECK(ret_fg == kIOReturnSuccess && tail_stats().fg_read_signals == 1u);
    d.history.clear();
    auto [ret_ws, c_ws] = run_rw(true, false, 4096u, w1m);
    CHECK(ret_ws == kIOReturnSuccess && std::get<0>(c_ws) == 1 && std::get<1>(c_ws) == kIOReturnSuccess &&
          std::get<2>(c_ws) == 1048576ULL);
    CHECK(d.history.size() == 4u);
    for (uint32_t c = 0; c < 4u; ++c) {
        CHECK(d.history[c].opc == kIoWrite);
        CHECK(d.history[c].lba == 4096ULL + c * 512ULL);
        CHECK(d.history[c].nblocks == 512u);
        CHECK(!d.history[c].fua);
    }
    CHECK(std::memcmp(d.disk.data() + 4096ULL * 512ULL, w1m.data(), w1m.size()) == 0);
    TailStats ts5 = tail_stats();
    CHECK(ts5.split_reqs == 1u && ts5.split_chunks == 4u && ts5.fg_read_signals == 1u);

    /* Large BG read (512 KiB and 1 MiB) while FG is active splits into exact 256 KiB chunks */
    d.history.clear();
    auto [ret_rlg2, c_rlg2] = run_rw(false, false, 4096u, r512k);
    CHECK(ret_rlg2 == kIOReturnSuccess && std::get<2>(c_rlg2) == 524288ULL);
    CHECK(d.history.size() == 2u && d.history[0].opc == kIoRead && d.history[0].lba == 4096ULL &&
          d.history[0].nblocks == 512u && d.history[1].lba == 4608ULL && d.history[1].nblocks == 512u);
    CHECK(std::memcmp(r512k.data(), w1m.data(), r512k.size()) == 0);

    std::vector<uint8_t> r1m(1048576u, 0u);
    d.history.clear();
    auto [ret_r1m, c_r1m] = run_rw(false, false, 4096u, r1m);
    CHECK(ret_r1m == kIOReturnSuccess && std::get<2>(c_r1m) == 1048576ULL);
    CHECK(d.history.size() == 4u);
    for (uint32_t c = 0; c < 4u; ++c) {
        CHECK(d.history[c].opc == kIoRead);
        CHECK(d.history[c].lba == 4096ULL + c * 512ULL);
        CHECK(d.history[c].nblocks == 512u);
    }
    CHECK(std::memcmp(r1m.data(), w1m.data(), r1m.size()) == 0);
    TailStats ts5_bgread = tail_stats();
    CHECK(ts5_bgread.split_reqs == 3u && ts5_bgread.split_chunks == 10u);

    /* Advance past 50 ms grace -> next 1 MiB write and 1 MiB read return to 1 single 1 MiB command */
    g_fake_now_us.fetch_add(60000ULL);
    d.history.clear();
    auto [ret_wexp, c_wexp] = run_rw(true, false, 6144u, w1m);
    CHECK(ret_wexp == kIOReturnSuccess && d.history.size() == 1u && d.history[0].nblocks == 2048u);
    d.history.clear();
    auto [ret_rexp, c_rexp] = run_rw(false, false, 6144u, r1m);
    CHECK(ret_rexp == kIOReturnSuccess && d.history.size() == 1u && d.history[0].nblocks == 2048u);

    /* Scenario 6: Odd non-multiple size (513 sectors = 256.5 KiB) & sub-page 512B-aligned PA */
    (void)run_rw(false, false, 0u, r4k); /* refresh FG */
    std::vector<uint8_t> w_odd(513u * 512u);
    for (size_t i = 0; i < w_odd.size(); ++i)
        w_odd[i] = static_cast<uint8_t>((i * 29u + 3u) & 0xFFu);
    d.history.clear();
    auto [ret_odd, c_odd] = run_rw(true, false, 1000u, w_odd, 0x10000200ULL);
    CHECK(ret_odd == kIOReturnSuccess && std::get<0>(c_odd) == 1 && std::get<2>(c_odd) == 513ULL * 512ULL);
    CHECK(d.history.size() == 2u && d.history[0].nblocks == 512u && d.history[1].nblocks == 1u);
    CHECK(std::memcmp(d.disk.data() + 1000ULL * 512ULL, w_odd.data(), w_odd.size()) == 0);

    /* Scenario 7: FUA preserved on ALL 4 split chunks AND on reset-abort retry of chunk #2 */
    d.history.clear();
    d.write_chunk_counter = 0;
    d.abort_once_write_chunk_idx = 2; /* abort 3rd chunk once -> must retry with FUA intact */
    auto [ret_fua, c_fua] = run_rw(true, true, 2000u, w1m);
    CHECK(ret_fua == kIOReturnSuccess && std::get<0>(c_fua) == 1 && std::get<1>(c_fua) == kIOReturnSuccess &&
          std::get<2>(c_fua) == 1048576ULL);
    CHECK(d.history.size() == 5u); /* 4 chunks + 1 retry */
    for (const auto &cmd : d.history) {
        CHECK(cmd.opc == kIoWrite && cmd.fua);
    }

    /* Scenario 8: Mid-chain permanent media failure (chunk #2 fails) -> callback once with exact
     * contiguous prefix (512 KiB = 2 * 256 KiB), all DMA drained before return */
    d.history.clear();
    d.write_chunk_counter = 0;
    d.fail_write_chunk_idx = 2;
    auto [ret_fail, c_fail] = run_rw(true, false, 2000u, w1m);
    CHECK(ret_fail == kIOReturnSuccess);
    CHECK(std::get<0>(c_fail) == 1); /* callback fired EXACTLY once */
    CHECK(std::get<1>(c_fail) == kIOReturnIOError);
    CHECK(std::get<2>(c_fail) == 524288ULL); /* exact 2 * 256 KiB prefix */
    CHECK(d.history.size() == 3u);           /* X1: zero chunks issued after chunk #2 fails */
    CHECK(d.active_dma_global.load() == 0u);

    /* Chunk #0 fails -> moved == 0 and zero subsequent chunks issued (X1) */
    d.history.clear();
    d.write_chunk_counter = 0;
    d.fail_write_chunk_idx = 0;
    auto [ret_fail0, c_fail0] = run_rw(true, false, 2000u, w1m);
    CHECK(ret_fail0 == kIOReturnSuccess && std::get<0>(c_fail0) == 1 &&
          std::get<1>(c_fail0) == kIOReturnIOError && std::get<2>(c_fail0) == 0ULL);
    CHECK(d.history.size() == 1u);
    d.fail_write_chunk_idx = -1;

    /* Scenario 9: Bounced path (has_segments=false) splits, preserves FUA, frees bounce cleanly */
    d.history.clear();
    auto [ret_bnc, c_bnc] = run_rw(true, true, 3000u, w_odd, 0x10000001ULL, false);
    CHECK(ret_bnc == kIOReturnSuccess && std::get<0>(c_bnc) == 1 && std::get<1>(c_bnc) == kIOReturnSuccess &&
          std::get<2>(c_bnc) == 513ULL * 512ULL);
    CHECK(d.history.size() == 2u && d.history[0].fua && d.history[1].fua);
    CHECK(g_bounce_live_count.load() == 0ULL);

    /* Bounce alloc failure with moved == 0 -> synchronous kIOReturnNoMemory, ZERO callbacks */
    g_bounce_alloc_fail.store(true);
    auto [ret_oom, c_oom] = run_rw(true, false, 3000u, w_odd, 0x10000001ULL, false);
    g_bounce_alloc_fail.store(false);
    CHECK(ret_oom == kIOReturnNoMemory && std::get<0>(c_oom) == 0);
}

void test_concurrent_stress_and_starvation() {
    IOLock lock;
    NvmeDriver d;
    d.disk.assign(8u * 1024u * 1024u, 0xCCu);
    g_use_fake_clock.store(false); /* real monotonic clock for multi-thread stress */
    reset_driver(d, lock, 256u, 50000u);
    d.tail_cfg.bg_starve_us = 3000u; /* 3 ms for fast deterministic starvation test */
    d.io_delay_us = 50u;

    /* Part A: Multi-threaded FG + BG + Flush concurrency stress */
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;

    for (int t = 0; t < 2; ++t) {
        threads.emplace_back([&, t]() {
            std::vector<uint8_t> buf(1048576u, static_cast<uint8_t>(0x40 + t));
            for (int iter = 0; iter < 15; ++iter) {
                IOMemoryDescriptor md{};
                md.direction = kIODirectionOut;
                md.buf = buf.data();
                md.len = buf.size();
                md.fake_pa_base = 0x30000000ULL + static_cast<uint64_t>(t) * 0x200000ULL;
                CompletionRecord rec{};
                rec.md = &md;
                IOStorageCompletion comp{&rec, record_completion, nullptr};
                tl_dma_md = &md;
                const IOReturn ret = blk_doAsyncReadWrite(nullptr, &md, static_cast<uint64_t>(t * 4096),
                                                          2048u, nullptr, &comp);
                tl_dma_md = nullptr;
                CHECK(ret == kIOReturnSuccess && rec.calls.load() == 1 && rec.status == kIOReturnSuccess &&
                      rec.actual == 1048576ULL);
                CHECK(md.active_dma.load() == 0u);
            }
        });
    }

    for (int t = 0; t < 2; ++t) {
        threads.emplace_back([&, t]() {
            std::vector<uint8_t> buf(4096u, 0u);
            while (!stop.load(std::memory_order_relaxed)) {
                IOMemoryDescriptor md{};
                md.direction = kIODirectionIn;
                md.buf = buf.data();
                md.len = buf.size();
                md.fake_pa_base = 0x40000000ULL + static_cast<uint64_t>(t) * 0x10000ULL;
                CompletionRecord rec{};
                rec.md = &md;
                IOStorageCompletion comp{&rec, record_completion, nullptr};
                tl_dma_md = &md;
                const IOReturn ret = blk_doAsyncReadWrite(nullptr, &md, 0u, 8u, nullptr, &comp);
                tl_dma_md = nullptr;
                CHECK(ret == kIOReturnSuccess && rec.calls.load() == 1 && rec.status == kIOReturnSuccess &&
                      rec.actual == 4096ULL);
            }
        });
    }

    std::thread flusher([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            CHECK(blk_doSynchronizeCache(nullptr) == kIOReturnSuccess);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    threads[0].join();
    threads[1].join();
    stop.store(true, std::memory_order_relaxed);
    threads[2].join();
    threads[3].join();
    flusher.join();

    CHECK(d.tail_fg_in_flight == 0u && d.tail_fg_reads_in_flight == 0u && d.tail_bg_in_flight == 0u);
    CHECK(d.tail_fg_waiters == 0u && d.tail_bg_waiters == 0u);
    CHECK(d.active_dma_global.load() == 0u);
    TailStats ts = tail_stats();
    CHECK(ts.fg_read_signals > 0u && ts.split_reqs > 0u && ts.split_chunks >= ts.split_reqs * 2u);

    /* Part B: Anti-starvation age-promotion proof under sustained FG slot pressure */
    reset_driver(d, lock, 256u, 50000u);
    d.tail_cfg.fg_reserve = 8u;
    d.tail_cfg.bg_starve_us = 3000u; /* 3 ms */
    /* Hold 55 FG slots so free_slots == 8 == fg_reserve (normal BG denied, promoted BG allowed!) */
    std::vector<int> held;
    for (int k = 0; k < 55; ++k) {
        int s = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(s >= 0);
        held.push_back(s);
    }
    std::atomic<int> bg_slot{-1};
    std::thread bg_waiter(
        [&]() { bg_slot.store(acquire_slot(d, tail::SlotClass::Bulk, true), std::memory_order_seq_cst); });
    bg_waiter.join();
    CHECK(bg_slot.load() >= 0);
    CHECK(tail_stats().bg_throttled > 0u);
    CHECK(tail_stats().bg_promoted >= 1u);
    release_slot(d, bg_slot.load());
    for (int s : held)
        release_slot(d, s);
    CHECK(d.tail_fg_in_flight == 0u && d.tail_bg_in_flight == 0u && d.tail_bg_waiters == 0u);

    /* Part C: Offline wakeup terminates blocked waiters cleanly */
    reset_driver(d, lock, 256u, 50000u);
    held.clear();
    for (int k = 0; k < static_cast<int>(kIoSlots); ++k) {
        int s = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(s >= 0);
        held.push_back(s);
    }
    std::atomic<int> offline_res{99};
    std::thread waiter([&]() {
        offline_res.store(acquire_slot(d, tail::SlotClass::Bulk, true), std::memory_order_seq_cst);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    {
        platform::ScopedIoLock guard(d.lock);
        d.online = false;
        kpi_thread_wakeup_prim(&d.tail_bg_waiters, false, kThreadAwakened);
    }
    waiter.join();
    CHECK(offline_res.load() == -1);
    for (int s : held)
        release_slot(d, s);
}

} // namespace

void test_v_adversarial_regressions() {
    IOLock lock{};
    NvmeDriver d{};
    g_nvme = &d;
    g_use_fake_clock.store(true);

    /* V1: Stale clock / now_us <= last_fg_read_us must stay ACTIVE, and release_slot must not regress
     * tail_last_fg_read_us backwards under lock contention. */
    {
        tail::Config cfg{};
        cfg.bg_chunk_bytes = 256u * 1024u;
        cfg.fg_grace_us = 50000u;
        tail::State st{};
        st.last_fg_read_us = 5000ULL;
        st.now_us = 4990ULL; /* pre-lock stale timestamp < last_fg_read_us */
        CHECK(tail::fg_read_active(cfg, st));
        st.now_us = 5000ULL;
        CHECK(tail::fg_read_active(cfg, st));
        st.now_us = 55000ULL;
        CHECK(!tail::fg_read_active(cfg, st));

        /* Monotonic last_fg_read_us on release_slot even if pre-seeded higher */
        reset_driver(d, lock, 256u, 50000u);
        g_fake_now_us.store(100000ULL);
        int fg = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(fg >= 0);
        {
            platform::ScopedIoLock g(d.lock);
            d.tail_last_fg_read_us = 105000ULL; /* newer FG read arrived while fg held */
        }
        g_fake_now_us.store(101000ULL);
        release_slot(d, fg);
        CHECK(d.tail_last_fg_read_us == 105000ULL); /* must NOT regress to 101000 */
    }

    /* V2: On-the-fly mixed policy TOCTOU: a BG writer that blocks in acquire_slot() when quiet
     * (or transitions quiet->mixed right as FG arrives) must receive atomic 256 KiB max_blks_per_cmd
     * on slot grant rather than issuing a stale 1 MiB write into active FG reads. */
    {
        reset_driver(d, lock, 256u, 50000u);
        g_fake_now_us.store(200000ULL);
        d.tail_cfg.bg_starve_us = 2000u;
        /* Hold 1 BG write slot so a second BG write blocks inside acquire_slot(). */
        int bg1 = acquire_slot(d, tail::SlotClass::BgWrite, true);
        CHECK(bg1 >= 0);
        /* Activate FG read AFTER bg1 is held, BEFORE bg2 gets its slot. */
        int fg = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(fg >= 0);
        bool fg_active_at_grant = false;
        std::atomic<int> bg2_slot{-1};
        std::thread bg2([&]() {
            bg2_slot.store(acquire_slot(d, tail::SlotClass::BgWrite, true, &fg_active_at_grant),
                           std::memory_order_seq_cst);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        release_slot(d, bg1);
        bg2.join();
        CHECK(bg2_slot.load() >= 0);
        /* Must see FG active atomically on slot grant -> 256 KiB (512 sectors), NOT stale 1 MiB! */
        CHECK(fg_active_at_grant);
        CHECK(tail::chunk_blocks(d.tail_cfg, d.info.sector_bytes, d.info.max_transfer_bytes) ==
              (256u * 1024u) / 512u);
        release_slot(d, bg2_slot.load());
        release_slot(d, fg);
        CHECK(d.tail_fg_in_flight == 0u && d.tail_bg_in_flight == 0u && d.tail_bg_writes_in_flight == 0u);
    }

    /* V3: Anti-starvation under full 63-slot FG saturation (free_slots == 1 with fg_waiters > 0):
     * an overdue BG thread with bg_in_flight == 0 must be woken and admitted instead of starving forever. */
    {
        tail::Config cfg{};
        cfg.hw_slots = 63u;
        cfg.bg_chunk_bytes = 256u * 1024u;
        cfg.bg_starve_us = 20000u;
        tail::State st{};
        st.now_us = 100000ULL;
        st.last_fg_read_us = 99000ULL;
        st.oldest_bg_wait_us = 70000ULL; /* overdue by 30 ms */
        st.free_slots = 1u;              /* 62 FG slots in flight */
        st.fg_in_flight = 62u;
        st.fg_reads_in_flight = 62u;
        st.bg_in_flight = 0u;
        st.bg_writes_in_flight = 0u;
        st.fg_waiters = 3u;
        st.fg_read_waiters = 3u;
        st.bg_waiters = 1u;
        CHECK(tail::choose_wake_target(cfg, st) == tail::WakeTarget::BulkOne);
        bool promoted = false, throttled = false;
        CHECK(tail::can_admit(cfg, st, tail::SlotClass::BgWrite, true, 70000ULL, &promoted, &throttled));
        CHECK(promoted && !throttled);
        /* Once 1 BG is in flight, a 2nd BG must NOT take the last slot from waiting FG. */
        st.bg_in_flight = 1u;
        st.bg_writes_in_flight = 1u;
        CHECK(tail::choose_wake_target(cfg, st) == tail::WakeTarget::ForegroundOne);
        CHECK(!tail::can_admit(cfg, st, tail::SlotClass::BgWrite, true, 70000ULL, &promoted, &throttled));
    }

    /* V4: Large reads / TRIM (SlotClass::Bulk) do NOT throttle BG writes under bg_fg_window=1,
     * and waiting large reads are woken via BulkAll even when a BG write is in flight. */
    {
        reset_driver(d, lock, 256u, 50000u);
        g_fake_now_us.store(300000ULL);
        int fg = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(fg >= 0);
        int big_rd = acquire_slot(d, tail::SlotClass::Bulk, false);
        CHECK(big_rd >= 0);
        CHECK(d.tail_bg_in_flight == 1u && d.tail_bg_writes_in_flight == 0u);
        /* BG write must STILL be admitted because bg_writes_in_flight == 0 < bg_fg_window (1)! */
        int bg_wr = try_acquire_slot(d, tail::SlotClass::BgWrite, true);
        CHECK(bg_wr >= 0);
        CHECK(d.tail_bg_in_flight == 2u && d.tail_bg_writes_in_flight == 1u);
        /* A 2nd BG write IS throttled, while a 2nd large read IS admitted. */
        CHECK(try_acquire_slot(d, tail::SlotClass::BgWrite, true) == -1);
        int big_rd2 = try_acquire_slot(d, tail::SlotClass::Bulk, false);
        CHECK(big_rd2 >= 0);
        release_slot(d, big_rd2);
        release_slot(d, bg_wr);
        release_slot(d, big_rd);
        release_slot(d, fg);
        CHECK(d.tail_bg_in_flight == 0u && d.tail_bg_writes_in_flight == 0u);

        /* choose_wake_target returns BulkAll when bg_other_waiters > 0 and BG writes are capped. */
        tail::Config cfg{};
        cfg.bg_chunk_bytes = 256u * 1024u;
        cfg.bg_fg_window = 1u;
        tail::State st{};
        st.now_us = 300000ULL;
        st.last_fg_read_us = 299000ULL;
        st.free_slots = 20u;
        st.bg_in_flight = 1u;
        st.bg_writes_in_flight = 1u;
        st.bg_waiters = 2u;
        st.bg_other_waiters = 1u;
        CHECK(tail::choose_wake_target(cfg, st) == tail::WakeTarget::BulkAll);
    }

    /* V5: Waiting Flush/small-FUA (FgPriority) must NOT trigger fg_read_active() chunking. */
    {
        tail::Config cfg{};
        cfg.bg_chunk_bytes = 256u * 1024u;
        tail::State st{};
        st.now_us = 400000ULL;
        st.fg_waiters = 2u;      /* Flush/FUA waiting */
        st.fg_read_waiters = 0u; /* zero small reads waiting */
        CHECK(!tail::fg_read_active(cfg, st));
        st.fg_read_waiters = 1u;
        CHECK(tail::fg_read_active(cfg, st));
    }

    /* V6b: Large bounced read (1 MiB + 4 KiB) must NOT trigger FgSmallRead on its 4 KiB remainder. */
    {
        reset_driver(d, lock, 256u, 50000u);
        g_fake_now_us.store(500000ULL);
        const size_t total_len = 1048576u + 4096u;
        std::vector<uint8_t> buf(total_len, 0u);
        IOMemoryDescriptor md{};
        md.direction = kIODirectionIn;
        md.buf = buf.data();
        md.len = buf.size();
        md.has_segs = false; /* force bounced_rw */
        CompletionRecord rec{};
        rec.md = &md;
        IOStorageCompletion comp{&rec, record_completion, nullptr};
        tl_dma_md = &md;
        const IOReturn ret = blk_doAsyncReadWrite(nullptr, &md, 0u, total_len / 512u, nullptr, &comp);
        tl_dma_md = nullptr;
        CHECK(ret == kIOReturnSuccess && rec.calls.load() == 1 && rec.status == kIOReturnSuccess &&
              rec.actual == total_len);
        /* Zero FG read signals! A 1 MiB + 4 KiB bounced read is a Bulk read, not a 4 KiB FG read. */
        CHECK(tail_stats().fg_read_signals == 0u);
        CHECK(d.tail_last_fg_read_us == 0ULL);
    }

    /* X2: Shutdown / failed-reset offline transition via wake_offline_waiters_locked() must immediately
     * unblock waiters across all 4 classes (FgSmallRead, FgPriority, BgWrite, Bulk) with -1 and zero
     * leaked waiter counts. */
    {
        reset_driver(d, lock, 256u, 50000u);
        g_fake_now_us.store(600000ULL);
        std::vector<int> held;
        for (uint32_t k = 0; k < kIoSlots; ++k) {
            int s = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
            CHECK(s >= 0);
            held.push_back(s);
        }
        std::atomic<int> r_fgrd{99}, r_fgpri{99}, r_bgwr{99}, r_bulk{99};
        std::thread t1([&]() { r_fgrd.store(acquire_slot(d, tail::SlotClass::FgSmallRead, false)); });
        std::thread t2([&]() { r_fgpri.store(acquire_slot(d, tail::SlotClass::FgPriority, false)); });
        std::thread t3([&]() { r_bgwr.store(acquire_slot(d, tail::SlotClass::BgWrite, true)); });
        std::thread t4([&]() { r_bulk.store(acquire_slot(d, tail::SlotClass::Bulk, false)); });
        for (int spin = 0; spin < 200; ++spin) {
            {
                platform::ScopedIoLock g(d.lock);
                if (d.tail_fg_waiters == 2u && d.tail_fg_read_waiters == 1u && d.tail_bg_waiters == 2u &&
                    d.tail_bg_other_waiters == 1u) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        {
            platform::ScopedIoLock g(d.lock);
            CHECK(d.tail_fg_waiters == 2u && d.tail_fg_read_waiters == 1u && d.tail_bg_waiters == 2u &&
                  d.tail_bg_other_waiters == 1u);
            d.online = false;
            d.info.online = false;
            wake_offline_waiters_locked(d);
        }
        t1.join();
        t2.join();
        t3.join();
        t4.join();
        CHECK(r_fgrd.load() == -1 && r_fgpri.load() == -1 && r_bgwr.load() == -1 && r_bulk.load() == -1);
        CHECK(d.tail_fg_waiters == 0u && d.tail_fg_read_waiters == 0u && d.tail_bg_waiters == 0u &&
              d.tail_bg_other_waiters == 0u && d.tail_oldest_bg_wait_us == 0ULL);
        for (int s : held)
            release_slot(d, s);
        CHECK(d.tail_fg_in_flight == 0u && d.tail_fg_reads_in_flight == 0u && d.tail_bg_in_flight == 0u &&
              d.tail_bg_writes_in_flight == 0u);
    }
}

int main() {
    test_policy_unit();
    test_driver_scenarios();
    test_concurrent_stress_and_starvation();
    test_v_adversarial_regressions();
    std::printf("nvme_tail_chunk: OK\n");
    return 0;
}
