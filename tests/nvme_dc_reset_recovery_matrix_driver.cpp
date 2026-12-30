// SPDX-License-Identifier: MIT
/* Clean-room adversarial reset/recovery matrix host harness for Task DC.
 * Compiles the REAL sliced functions from drivers/bcm2712/nvme_bcm2712.cpp and headers
 * against a multi-threaded NVMe controller model with fault/edge injection:
 *   Axis A: CP fatal-state guards (runtime admin matching success + CSTS.CFS/all-ones)
 *   Axis B: Dynamic CAP.MQES/MPSMIN/DSTRD/TO, HMB 3-stage, and MDTS shrink after reset
 *   Axis C: Incomplete DMA / corrupt/stray/duplicate/stale CQEs and multi-chunk partial failures
 *   Axis D: Timeout with unrelated progress (kIoMaxWaitUs hard cap vs io_progress_us, stray CQEs)
 *   Axis E: FUA / Flush / DSM persistence semantics across controller resets
 *   Axis G: a reset that fails is tried again, and what must not be
 *   Axis F: Normal-path hot-path cost audit (zero BAR0 CSTS reads on normal I/O + ns/op timing)
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <mutex>
#include <thread>
#include <vector>

#include "device_memory.hpp"
#include "irq_wait.hpp"
#include "nvme_drive.hpp"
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

namespace msix = malum::nvme::msix;
namespace slots = malum::nvme::slots;
namespace lowqd = malum::nvme::lowqd;
namespace smart = malum::nvme::smart;
namespace tail = malum::nvme::tail;
namespace quiesce = malum::quiesce;
namespace hmb = malum::nvme::hmb;
namespace w2 = malum::nvme::w2;
using malum::DeviceDone;
using malum::nvme::ControllerInfo;
using malum::nvme::decode_smart_log;
using malum::nvme::SmartHealth;
using malum::nvme::SmartRefreshPolicy;
using malum::nvme::temperature_c;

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

std::atomic<uint64_t> g_clock_offset_us{0};

uint64_t real_now_ns() {
    return static_cast<uint64_t>(std::chrono::nanoseconds(Clock::now().time_since_epoch()).count());
}
uint64_t now_usec() {
    return (real_now_ns() / 1000ULL) + g_clock_offset_us.load(std::memory_order_relaxed);
}
void advance_clock_us(uint64_t delta_us) {
    g_clock_offset_us.fetch_add(delta_us, std::memory_order_relaxed);
}

using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnIOError = -5;
constexpr IOReturn kIOReturnNoMemory = -12;
constexpr IOReturn kIOReturnNotReady = -19;
constexpr IOReturn kIOReturnBadArgument = -22;
constexpr IOReturn kIOReturnUnsupported = -95;
constexpr uint32_t kHostPageSize = 16384u;
constexpr int kThreadUnint = 0, kThreadWaiting = -1, kThreadAwakened = 0;

struct OSObject {};
struct IOMemoryMap {
    uintptr_t va;
    uint64_t len;
};
struct IOMemoryDescriptor {
    uint8_t *buf;
    uint64_t phys_base;
    uint64_t len;
};

struct IOLock {
    std::mutex m;
};

void mem_zero(void *p, size_t n) {
    std::memset(p, 0, n);
}
void mem_copy(void *dst, const void *src, size_t n) {
    std::memcpy(dst, src, n);
}
void klog(const char *, ...) {}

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
void *kpi_IOMallocData(size_t n) {
    return std::calloc(1, n);
}
void kpi_IOFreeData(void *p, size_t) {
    std::free(p);
}
void cpu_cache_clean(void *, size_t) {}
void cpu_cache_clean_inv(void *, size_t) {}

struct Waiter {
    void *event;
    uint64_t deadline;
    bool woken;
    std::condition_variable cv;
};
std::mutex g_wait_mtx;
std::list<Waiter *> g_waiters;
thread_local Waiter t_waiter;

int kpi_assert_wait_deadline(void *event, int, uint64_t deadline) {
    std::lock_guard held(g_wait_mtx);
    t_waiter.event = event;
    t_waiter.deadline = deadline;
    t_waiter.woken = false;
    g_waiters.push_back(&t_waiter);
    return kThreadWaiting;
}
int kpi_thread_block(void *) {
    std::unique_lock held(g_wait_mtx);
    const auto until = Clock::time_point(std::chrono::nanoseconds(t_waiter.deadline));
    t_waiter.cv.wait_until(held, until, [] { return t_waiter.woken; });
    g_waiters.remove(&t_waiter);
    return 0;
}
int kpi_thread_wakeup_prim(void *event, bool one, int) {
    std::lock_guard held(g_wait_mtx);
    for (Waiter *w : g_waiters) {
        if (w->event != event || w->woken) continue;
        w->woken = true;
        w->cv.notify_one();
        if (one) break;
    }
    return 0;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = real_now_ns();
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns;
}

bool kpi_PE_parse_boot_argn(const char *, void *, int) {
    return false;
}

/* Physical-to-virtual linear aperture table for test DMA buffers */
struct PhysMap {
    uint64_t phys;
    uint8_t *va;
    uint64_t len;
};
std::mutex g_pmap_mtx;
std::vector<PhysMap> g_pmaps;

void register_phys_map(uint64_t phys, uint8_t *va, uint64_t len) {
    std::lock_guard held(g_pmap_mtx);
    g_pmaps.push_back({phys, va, len});
}
void clear_phys_maps() {
    std::lock_guard held(g_pmap_mtx);
    g_pmaps.clear();
}
uintptr_t kpi_ml_static_ptovirt(uint64_t pa) {
    std::lock_guard held(g_pmap_mtx);
    for (const auto &m : g_pmaps) {
        if (pa >= m.phys && pa < m.phys + m.len) {
            return reinterpret_cast<uintptr_t>(m.va + (pa - m.phys));
        }
    }
    return 0u;
}
uint8_t *dma_to_host_ptr(uint64_t dma_addr) {
    return reinterpret_cast<uint8_t *>(kpi_ml_static_ptovirt(dma_addr));
}

IOMemoryMap *kpi_IOMemoryDescriptor_map(IOMemoryDescriptor *md, uint32_t) {
    if (!md) return nullptr;
    return new IOMemoryMap{reinterpret_cast<uintptr_t>(md->buf), md->len};
}
uintptr_t kpi_IOMemoryMap_getVirtualAddress(IOMemoryMap *m) {
    return m ? m->va : 0u;
}
uint64_t kpi_IOMemoryDescriptor_getLength(IOMemoryDescriptor *md) {
    return md ? md->len : 0ULL;
}
void kpi_OSObject_release(const OSObject *o) {
    delete reinterpret_cast<const IOMemoryMap *>(o);
}

namespace request_memory {
uint64_t segment(IOMemoryDescriptor *md, uint64_t offset, uint64_t *len_out) noexcept {
    if (!md || offset >= md->len) {
        if (len_out) *len_out = 0ULL;
        return 0ULL;
    }
    if (len_out) *len_out = md->len - offset;
    return md->phys_base + offset;
}
} // namespace request_memory

/* Mock DMA allocations with release/zero-and-clean tracking */
std::atomic<uint32_t> g_hmb_chunk_frees{0};
std::atomic<uint32_t> g_hmb_zero_cleans{0};
std::atomic<uint64_t> g_next_phys{0x10000000ULL};

namespace platform {
inline constexpr uint32_t kPcieMiscPcieStatus = 0x4068u;
inline void dsb_sy() noexcept {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
inline void dsb_st() noexcept {
    __atomic_thread_fence(__ATOMIC_RELEASE);
}
inline void dsb_ld() noexcept {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}
inline uint64_t phys_to_bcm2712_dma(uint64_t pa) noexcept {
    return pa;
}

template <typename Pred> bool wait_us_until(uint64_t timeout_us, uint64_t, Pred &&pred) noexcept {
    const uint64_t start = now_usec();
    for (int iter = 0; iter < 50000; ++iter) {
        if (pred()) return true;
        if (now_usec() - start >= timeout_us) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    return pred();
}

struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lk) noexcept : l(lk) { kpi_IOLockLock(l); }
    ~ScopedIoLock() noexcept { kpi_IOLockUnlock(l); }
};

struct UncachedDmaRegion {
    uint8_t *raw = nullptr;
    uintptr_t uncached_va = 0u;
    uint64_t phys = 0ULL;
    size_t size_bytes = 0u;

    bool valid() const noexcept { return uncached_va != 0u; }
    bool alloc_combined(size_t sz, size_t align) noexcept {
        if (align < 4096u) align = 4096u;
        size_t alloc_sz = ((sz + align - 1u) / align) * align;
        if (alloc_sz == 0u) alloc_sz = align;
        raw = static_cast<uint8_t *>(std::aligned_alloc(align, alloc_sz));
        if (!raw) return false;
        std::memset(raw, 0, alloc_sz);
        uncached_va = reinterpret_cast<uintptr_t>(raw);
        phys = g_next_phys.fetch_add(alloc_sz + 4096ULL, std::memory_order_relaxed);
        size_bytes = sz;
        register_phys_map(phys, raw, alloc_sz);
        return true;
    }
    void release() noexcept {
        if (raw) {
            std::free(raw);
            raw = nullptr;
        }
        uncached_va = 0u;
        phys = 0ULL;
        size_bytes = 0u;
    }
    template <typename T> T *as() const noexcept { return reinterpret_cast<T *>(uncached_va); }
};

struct DeviceDmaRegion {
    uint8_t *raw = nullptr;
    uint64_t phys = 0ULL;
    size_t size_bytes = 0u;

    bool alloc(size_t sz, size_t align) noexcept {
        if (align < 4096u) align = 4096u;
        size_t alloc_sz = ((sz + align - 1u) / align) * align;
        raw = static_cast<uint8_t *>(std::aligned_alloc(align, alloc_sz));
        if (!raw) return false;
        std::memset(raw, 0, alloc_sz);
        phys = g_next_phys.fetch_add(alloc_sz + 4096ULL, std::memory_order_relaxed);
        size_bytes = sz;
        register_phys_map(phys, raw, alloc_sz);
        return true;
    }
    void zero_and_clean() noexcept {
        if (raw && size_bytes) std::memset(raw, 0, size_bytes);
        g_hmb_zero_cleans.fetch_add(1u, std::memory_order_relaxed);
    }
    void release() noexcept {
        if (raw) {
            g_hmb_chunk_frees.fetch_add(1u, std::memory_order_relaxed);
            std::free(raw);
            raw = nullptr;
        }
        phys = 0ULL;
        size_bytes = 0u;
    }
};
} // namespace platform

struct MmioRegion;
namespace pcie {
uint32_t ep_rd32(MmioRegion &rc, uint16_t off) noexcept;
void ep_wr32(MmioRegion &rc, uint16_t off, uint32_t v) noexcept;
} // namespace pcie

struct MockHw;
MockHw *g_hw = nullptr;

struct MmioRegion {
    bool is_posted = false;
    bool is_valid = false;
    bool valid() const noexcept { return is_valid; }
    uint32_t rd32(uint32_t off) const noexcept;
    void wr32(uint32_t off, uint32_t v) const noexcept;
    void wr32_posted(uint32_t off, uint32_t v) const noexcept;
};

struct DeviceInterrupt {
    struct Limits {
        uint32_t spin_us;
        uint32_t nap_us;
        uint32_t total_us;
    };
    struct Stats {
        uint64_t sleeps;
    };
    std::atomic<uint32_t> tkt{0};
    bool enabled() const noexcept { return false; }
    void disable() noexcept {}
    void signal() noexcept { tkt.fetch_add(1u, std::memory_order_release); }
    uint32_t ticket() const noexcept { return tkt.load(std::memory_order_acquire); }
    Stats stats() const noexcept { return {0u}; }
    template <typename Pred, typename A, typename B> bool until(Limits, Pred &&p, A &&, B &&) noexcept {
        return p();
    }
};

/* Include real types from nvme_bcm2712.cpp */
#include "nvme_dc_types.inc"

NvmeDriver *g_nvme = nullptr;
DeviceInterrupt g_irq{};
SmartRefreshPolicy g_smart_policy{};

/* =========================================================================
 * Adversarial NVMe Controller Model
 * ========================================================================= */
struct MockHw {
    std::mutex m;
    bool link_up = true;
    uint32_t cfg_cmd = 0x0006u;
    bool cfg_all_ones = false;

    uint32_t cap_mqes = 0x3Fu; /* 64 entries */
    uint32_t cap_mpsmin = 0u;
    uint32_t cap_dstrd = 0u;
    uint32_t cap_to = 1u; /* 500 ms */
    bool cap_all_ones = false;
    bool cap_lo_all_ones = false;
    std::atomic<bool> pause_on_cc_disable{false};
    std::atomic<bool> cc_disable_entered{false};
    std::atomic<bool> cc_disable_release{false};

    uint32_t cc = 0u;
    uint32_t csts = 0u;
    bool csts_all_ones = false;
    bool hang_csts_ready = false;

    uint32_t aqa = 0u;
    uint64_t asq_dma = 0ULL;
    uint64_t acq_dma = 0ULL;
    uint32_t admin_sq_head = 0u;
    uint32_t admin_cq_tail = 0u;
    uint8_t admin_cq_phase = 1u;

    uint64_t io_sq_dma = 0ULL;
    uint64_t io_cq_dma = 0ULL;
    uint32_t io_q_depth = 0u;
    uint32_t io_sq_head = 0u;
    uint32_t io_cq_tail = 0u;
    uint8_t io_cq_phase = 1u;

    /* Fault injection knobs */
    bool admin_next_success_sets_cfs = false;
    bool admin_next_success_sets_all_ones = false;
    bool admin_next_definitive_reject = false;
    bool hmb_reject_mr1 = false;
    bool hmb_reject_mr0 = false;
    bool hmb_mr1_cfs = false;
    bool hmb_mr0_cfs = false;
    uint32_t max_accepted_io_bytes = 1024u * 1024u;
    bool io_drop_next_flush_trigger_reset = false;
    bool io_drop_next_write_trigger_reset = false;
    bool io_drop_next_dsm_trigger_reset = false;
    bool io_fail_second_chunk_definitive = false;
    bool io_abort_second_chunk_via_reset = false;
    bool io_suppress_completions = false;
    bool io_delayed_dma_read_thread = false;
    uint32_t io_chunk_seen = 0u;
    /* Axis G. AQA reads as 0 without the first, as in a drive that has restarted: then nothing is tried again. */
    bool keeps_aqa = false;
    uint32_t admin_lost = 0u; /* so many admin commands never get an answer */
    uint64_t lost_us = 1100000ULL;
    bool restarts_when_lost = false;

    /* Counters / telemetry */
    std::atomic<uint64_t> csts_reads{0};
    std::atomic<uint32_t> sq_overflow_detected{0};
    std::atomic<uint32_t> flush_cmds_seen{0};
    std::atomic<uint32_t> fua_writes_seen{0};
    std::atomic<uint32_t> non_fua_writes_seen{0};
    std::atomic<uint32_t> dsm_cmds_seen{0};
    std::atomic<uint32_t> admin_cmds_seen{0};
    std::atomic<uint32_t> io_cmds_seen{0};
    std::atomic<uint32_t> create_ioq_cmds_seen{0};
    std::atomic<uint32_t> cc_disables{0};
    std::atomic<uint32_t> hmb_returned{0};
    std::vector<std::thread> bg_threads;

    void schedule_clock_advance(uint64_t delta_us) {
        bg_threads.emplace_back([delta_us]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            advance_clock_us(delta_us);
        });
    }

    void join_bg() {
        for (auto &t : bg_threads) {
            if (t.joinable()) t.join();
        }
        bg_threads.clear();
    }

    ~MockHw() { join_bg(); }

    void post_admin_cqe(uint16_t cid, uint16_t status_code, uint32_t dw0 = 0u) {
        auto *cq = reinterpret_cast<volatile NvmeCqe *>(dma_to_host_ptr(acq_dma));
        const uint32_t depth = ((aqa >> 16) & 0xFFFu) + 1u;
        const uint32_t idx = admin_cq_tail;
        cq[idx].dw0 = dw0;
        cq[idx].dw1 = 0u;
        cq[idx].sq_head = static_cast<uint16_t>(admin_sq_head);
        cq[idx].sq_id = 0u;
        cq[idx].cid = cid;
        const uint16_t st = static_cast<uint16_t>((status_code << 1) | (admin_cq_phase & 1u));
        __atomic_store_n(&cq[idx].status, st, __ATOMIC_RELEASE);
        if (++admin_cq_tail >= depth) {
            admin_cq_tail = 0u;
            admin_cq_phase ^= 1u;
        }
    }

    void post_io_cqe_locked(uint16_t cid, uint16_t status_code) {
        auto *cq = reinterpret_cast<volatile NvmeCqe *>(dma_to_host_ptr(io_cq_dma));
        if (!cq || io_q_depth == 0u) return;
        const uint32_t idx = io_cq_tail;
        cq[idx].dw0 = 0u;
        cq[idx].dw1 = 0u;
        cq[idx].sq_head = static_cast<uint16_t>(io_sq_head);
        cq[idx].sq_id = 1u;
        cq[idx].cid = cid;
        const uint16_t st = static_cast<uint16_t>((status_code << 1) | (io_cq_phase & 1u));
        __atomic_store_n(&cq[idx].status, st, __ATOMIC_RELEASE);
        if (++io_cq_tail >= io_q_depth) {
            io_cq_tail = 0u;
            io_cq_phase ^= 1u;
        }
    }

    void handle_admin_doorbell(uint32_t new_tail) {
        auto *sq = reinterpret_cast<const NvmeSqe *>(dma_to_host_ptr(asq_dma));
        const uint32_t depth = (aqa & 0xFFFu) + 1u;
        while (admin_sq_head != new_tail) {
            const NvmeSqe cmd = sq[admin_sq_head];
            admin_sq_head = (admin_sq_head + 1u) % depth;
            admin_cmds_seen.fetch_add(1u, std::memory_order_relaxed);
            if (admin_lost != 0u) {
                --admin_lost;
                if (restarts_when_lost) aqa = 0u;
                schedule_clock_advance(lost_us);
                return;
            }

            uint16_t sc = 0u;
            uint32_t dw0 = 0u;

            if (admin_next_definitive_reject) {
                admin_next_definitive_reject = false;
                sc = 0x0002u; /* Invalid Field */
            } else if (cmd.opc == kAdminCreateIoCq) {
                create_ioq_cmds_seen.fetch_add(1u, std::memory_order_relaxed);
                io_cq_dma = cmd.prp1;
                io_q_depth = ((cmd.cdw10 >> 16) & 0xFFFFu) + 1u;
                io_cq_tail = 0u;
                io_cq_phase = 1u;
            } else if (cmd.opc == kAdminCreateIoSq) {
                io_sq_dma = cmd.prp1;
                io_sq_head = 0u;
            } else if (cmd.opc == kAdminSetFeatures && (cmd.cdw10 & 0xFFu) == hmb::kFeatureId) {
                const bool mr = (cmd.cdw11 & hmb::kReturn) != 0u;
                if (mr) hmb_returned.fetch_add(1u, std::memory_order_relaxed);
                if (mr && hmb_mr1_cfs) {
                    hmb_mr1_cfs = false;
                    csts |= (1u << 1); /* CFS */
                } else if (!mr && hmb_mr0_cfs) {
                    hmb_mr0_cfs = false;
                    csts |= (1u << 1); /* CFS */
                } else if (mr && hmb_reject_mr1) {
                    sc = 0x0002u;
                } else if (!mr && hmb_reject_mr0) {
                    sc = 0x0002u;
                }
            } else if (cmd.opc == kAdminGetFeatures && (cmd.cdw10 & 0xFFu) == kFeatVolatileWc) {
                dw0 = 1u; /* VWC enabled */
            } else if (cmd.opc == kAdminGetLogPage) {
                if (uint8_t *p = dma_to_host_ptr(cmd.prp1)) {
                    std::memset(p, 0, 512u);
                    p[1] = 0x30u;
                    p[2] = 0x01u; /* 304 K = 31 C */
                    p[3] = 100u;  /* avail spare */
                }
            }

            if (sc == 0u && admin_next_success_sets_cfs) {
                admin_next_success_sets_cfs = false;
                csts |= (1u << 1); /* CSTS.CFS */
            }
            if (sc == 0u && admin_next_success_sets_all_ones) {
                admin_next_success_sets_all_ones = false;
                csts_all_ones = true;
            }

            post_admin_cqe(cmd.cid, sc, dw0);
        }
    }

    void handle_io_doorbell(uint32_t new_tail) {
        if (io_suppress_completions || io_q_depth == 0u) return;
        auto *sq = reinterpret_cast<const NvmeSqe *>(dma_to_host_ptr(io_sq_dma));
        if (!sq) return;
        if (new_tail == io_sq_head) {
            /* Wrapped onto head -> SQ ring overflow! */
            sq_overflow_detected.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        while (io_sq_head != new_tail) {
            const NvmeSqe cmd = sq[io_sq_head];
            io_sq_head = (io_sq_head + 1u) % io_q_depth;
            io_cmds_seen.fetch_add(1u, std::memory_order_relaxed);

            if (cmd.opc == kIoFlush) {
                flush_cmds_seen.fetch_add(1u, std::memory_order_relaxed);
                if (io_drop_next_flush_trigger_reset) {
                    io_drop_next_flush_trigger_reset = false;
                    /* Drop Flush CQE; advance virtual clock so await_io times out & resets */
                    schedule_clock_advance(6000000ULL);
                    continue;
                }
                post_io_cqe_locked(cmd.cid, 0u);
                continue;
            }

            if (cmd.opc == kIoDsm) {
                dsm_cmds_seen.fetch_add(1u, std::memory_order_relaxed);
                if (io_drop_next_dsm_trigger_reset) {
                    io_drop_next_dsm_trigger_reset = false;
                    schedule_clock_advance(16000000ULL);
                    continue;
                }
                post_io_cqe_locked(cmd.cid, 0u);
                continue;
            }

            if (cmd.opc == kIoWrite) {
                if (cmd.cdw12 & kNvmeRwFuaBit)
                    fua_writes_seen.fetch_add(1u, std::memory_order_relaxed);
                else
                    non_fua_writes_seen.fetch_add(1u, std::memory_order_relaxed);

                if (io_drop_next_write_trigger_reset) {
                    io_drop_next_write_trigger_reset = false;
                    schedule_clock_advance(6000000ULL);
                    continue;
                }
            }

            const uint32_t nblks = (cmd.cdw12 & 0xFFFFu) + 1u;
            const uint32_t bytes = nblks * 512u;
            if (bytes > max_accepted_io_bytes) {
                post_io_cqe_locked(cmd.cid, 0x0002u); /* Invalid Field in Command */
                continue;
            }

            ++io_chunk_seen;
            if (io_fail_second_chunk_definitive && io_chunk_seen == 2u) {
                io_fail_second_chunk_definitive = false;
                post_io_cqe_locked(cmd.cid, 0x0081u); /* Unrecovered Error */
                continue;
            }
            if (io_abort_second_chunk_via_reset && io_chunk_seen == 2u) {
                io_abort_second_chunk_via_reset = false;
                schedule_clock_advance(6000000ULL);
                continue;
            }

            if (cmd.opc == kIoRead && io_delayed_dma_read_thread) {
                const uint64_t prp1 = cmd.prp1;
                const uint16_t cid = cmd.cid;
                const uint32_t len = bytes < 4096u ? bytes : 4096u;
                bg_threads.emplace_back([this, prp1, cid, len]() {
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                    if (uint8_t *dst = dma_to_host_ptr(prp1)) {
                        std::memset(dst, 0xA5, len);
                    }
                    std::lock_guard held(m);
                    post_io_cqe_locked(cid, 0u);
                });
                continue;
            }

            if (cmd.opc == kIoRead) {
                if (uint8_t *dst = dma_to_host_ptr(cmd.prp1)) {
                    std::memset(dst, 0x5A, bytes < 4096u ? bytes : 4096u);
                }
            }
            post_io_cqe_locked(cmd.cid, 0u);
        }
    }
};

uint32_t MmioRegion::rd32(uint32_t off) const noexcept {
    std::lock_guard held(g_hw->m);
    if (off == platform::kPcieMiscPcieStatus) {
        return g_hw->link_up ? (kPcieStatusPhylinkup | kPcieStatusDlActive) : 0u;
    }
    if (off == kRegCapLo) {
        if (g_hw->cap_all_ones || g_hw->cap_lo_all_ones) return 0xFFFFFFFFu;
        return (g_hw->cap_to << 24) | (g_hw->cap_mqes & 0xFFFFu);
    }
    if (off == kRegCapHi) {
        if (g_hw->cap_all_ones) return 0xFFFFFFFFu;
        return ((g_hw->cap_mpsmin & 0xFu) << 16) | (g_hw->cap_dstrd & 0xFu);
    }
    if (off == kRegCc) return g_hw->cc;
    if (off == kRegAqa) return g_hw->keeps_aqa ? g_hw->aqa : 0u;
    if (off == kRegCsts) {
        g_hw->csts_reads.fetch_add(1u, std::memory_order_relaxed);
        if (g_hw->csts_all_ones) return 0xFFFFFFFFu;
        return g_hw->csts;
    }
    return 0u;
}

void MmioRegion::wr32(uint32_t off, uint32_t v) const noexcept {
    if (off == kRegCc && (v & 1u) == 0u &&
        g_hw->pause_on_cc_disable.exchange(false, std::memory_order_acq_rel)) {
        g_hw->cc_disable_entered.store(true, std::memory_order_release);
        for (int spin = 0; spin < 10000 && !g_hw->cc_disable_release.load(std::memory_order_acquire);
             ++spin) {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
    std::lock_guard held(g_hw->m);
    if (off == kRegCc) {
        g_hw->cc = v;
        if ((v & 1u) == 0u) {
            g_hw->cc_disables.fetch_add(1u, std::memory_order_relaxed);
            if (!g_hw->hang_csts_ready) g_hw->csts = 0u;
            g_hw->admin_sq_head = 0u;
            g_hw->admin_cq_tail = 0u;
            g_hw->admin_cq_phase = 1u;
            g_hw->io_sq_head = 0u;
            g_hw->io_cq_tail = 0u;
            g_hw->io_cq_phase = 1u;
        } else {
            if (!g_hw->hang_csts_ready) g_hw->csts = 1u;
        }
        return;
    }
    if (off == kRegAqa) {
        g_hw->aqa = v;
        return;
    }
    if (off == kRegAsqLo) {
        g_hw->asq_dma = (g_hw->asq_dma & 0xFFFFFFFF00000000ULL) | v;
        return;
    }
    if (off == kRegAsqHi) {
        g_hw->asq_dma = (g_hw->asq_dma & 0x00000000FFFFFFFFULL) | (uint64_t(v) << 32);
        return;
    }
    if (off == kRegAcqLo) {
        g_hw->acq_dma = (g_hw->acq_dma & 0xFFFFFFFF00000000ULL) | v;
        return;
    }
    if (off == kRegAcqHi) {
        g_hw->acq_dma = (g_hw->acq_dma & 0x00000000FFFFFFFFULL) | (uint64_t(v) << 32);
        return;
    }
    if (off == kRegDoorbellBase) {
        g_hw->handle_admin_doorbell(v);
        return;
    }
    const uint32_t stride = 4u << (g_hw->cap_dstrd & 0xFu);
    if (off == kRegDoorbellBase + 2u * stride) {
        g_hw->handle_io_doorbell(v);
        return;
    }
}

void MmioRegion::wr32_posted(uint32_t off, uint32_t v) const noexcept {
    wr32(kRegDoorbellBase + off, v);
}

namespace pcie {
uint32_t ep_rd32(MmioRegion &, uint16_t off) noexcept {
    std::lock_guard held(g_hw->m);
    if (off == 0x04u) return g_hw->cfg_all_ones ? 0xFFFFFFFFu : g_hw->cfg_cmd;
    return 0u;
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) noexcept {
    std::lock_guard held(g_hw->m);
    if (off == 0x04u && !g_hw->cfg_all_ones) g_hw->cfg_cmd = v;
}
} // namespace pcie

inline void pause_io() noexcept {
    std::this_thread::yield();
}

/* Include real sliced functions from nvme_bcm2712.cpp */
#include "nvme_dc_funcs.inc"

/* Helper to bootstrap a clean NvmeDriver bound to g_hw */
struct Rig {
    MockHw hw;
    NvmeDriver *d = nullptr;

    explicit Rig(uint32_t mqes = 0x3Fu, bool with_hmb = false) {
        clear_phys_maps();
        g_hmb_chunk_frees.store(0u);
        g_hmb_zero_cleans.store(0u);
        hw.cap_mqes = mqes;
        g_hw = &hw;

        d = static_cast<NvmeDriver *>(kpi_IOMallocData(sizeof(NvmeDriver)));
        mem_zero(d, sizeof(NvmeDriver));
        d->lock = kpi_IOLockAlloc();
        d->bar0.is_valid = true;
        d->bar0_db.is_valid = true;
        d->bar0_db.is_posted = true;
        d->db_stride_bytes = 4u;
        d->timeout_ms = 500u;
        d->io_poller_max = 1u;
        d->zeromap_enabled = true;
        d->posted_db_enabled = true;
        d->fast_barriers_enabled = true;
        d->fast_4k_enabled = true;
        d->unmap_enabled = true;
        d->mdts_cap_kb = 1024u;
        d->info.sector_bytes = 512u;
        d->info.total_blocks = 1024ULL * 1024ULL;
        d->info.max_transfer_bytes = 1024u * 1024u;
        d->info.supports_trim = true;
        d->info.supports_vwc = true;
        d->info.apsta = 1u;
        d->info.npss = 2u;

        const uint32_t io_depth = (mqes + 1u) < kIoQDepth ? (mqes + 1u) : kIoQDepth;
        CHECK(d->scratch_dma.alloc_combined(4096u, 4096u));
        CHECK(d->slot_pages.alloc_combined(kIoSlots * kPrpPageSize, 4096u));
        CHECK(init_queue_pair(d->admin_q, 0u, kAdminQDepth));
        CHECK(init_queue_pair(d->io_q, 1u, io_depth));
        [&](auto &io) noexcept {
            if constexpr (requires { io.set_limit(0u); }) io.set_limit(io_depth - 1u);
        }(d->io);
        d->tail_cfg = tail::Config{};
        d->tail_cfg.hw_slots = io_depth - 1u;

        CHECK(enable_controller_and_create_ioq(*d));

        if (with_hmb) {
            d->info.hmpre_pages = 16u; /* 64 KiB */
            d->info.hmmin_pages = 8u;
            d->info.hmminds_pages = 2u;
            d->info.hmmaxd = 16u;
            CHECK(setup_host_memory(*d));
            CHECK(d->hmb.enabled && d->hmb.count > 0u);
        }

        __atomic_store_n(&d->online, true, __ATOMIC_RELEASE);
        d->info.online = true;
        g_nvme = d;
    }

    ~Rig() {
        hw.join_bg();
        g_nvme = nullptr;
        cleanup_driver(d, DeviceDone::when(true));
        g_hw = nullptr;
        clear_phys_maps();
    }
};

struct TestBuf {
    uint8_t *raw = nullptr;
    uint64_t phys = 0ULL;
    size_t len = 0u;
    IOMemoryDescriptor md{};

    explicit TestBuf(size_t n) : len(n) {
        size_t alloc_sz = ((n + 4095u) / 4096u) * 4096u;
        raw = static_cast<uint8_t *>(std::aligned_alloc(4096u, alloc_sz));
        std::memset(raw, 0x33, alloc_sz);
        phys = g_next_phys.fetch_add(alloc_sz + 4096ULL, std::memory_order_relaxed);
        register_phys_map(phys, raw, alloc_sz);
        md = {raw, phys, n};
    }
    ~TestBuf() { std::free(raw); }
};

/* =========================================================================
 * Axis A: CP Fatal-State Guards (Runtime Admin Matching Success + CFS/All-1s)
 * ========================================================================= */
void test_axis_a_runtime_admin_fatal_guards() {
    g_case = "A1_admin_matching_success_cfs";
    {
        Rig rig;
        rig.hw.admin_next_success_sets_cfs = true;
        bool wc = false;
        const IOReturn st = blk_getWriteCache(nullptr, &wc);
        CHECK(st == kIOReturnIOError);
        CHECK(rig.d->resets == 1u);
        CHECK(driver_online(*rig.d));
    }

    g_case = "A2_admin_matching_success_all_ones_offline";
    {
        Rig rig;
        rig.hw.admin_next_success_sets_all_ones = true;
        rig.d->timeout_ms = 20u;
        rig.hw.hang_csts_ready = true;
        const IOReturn st = blk_setWriteCache(nullptr, true);
        CHECK(st == kIOReturnIOError);
        CHECK(!driver_online(*rig.d));
    }

    g_case = "A3_admin_definitive_reject_no_spurious_reset";
    {
        Rig rig;
        rig.hw.admin_next_definitive_reject = true;
        const IOReturn st = blk_setWriteCache(nullptr, true);
        CHECK(st == kIOReturnIOError);
        CHECK(rig.d->resets == 0u);
        CHECK(driver_online(*rig.d));
    }

    g_case = "A4_sample_health_matching_success_cfs_blocks_snapshot";
    {
        Rig rig;
        rig.d->health.next_us = 0ULL;
        rig.d->health.available = false;
        rig.hw.admin_next_success_sets_cfs = true;
        bool refreshed = false;
        bool ok = false;
        {
            platform::ScopedIoLock guard(rig.d->lock);
            ok = sample_health_locked(*rig.d, 1000000ULL, refreshed);
        }
        CHECK(!ok);
        CHECK(!refreshed);
        CHECK(!rig.d->health.available);
        CHECK(rig.d->resets == 1u);
    }
}

/* =========================================================================
 * Axis B: Dynamic CAP.MQES / MPSMIN / DSTRD / TO, HMB, MDTS
 * ========================================================================= */
void test_axis_b_dynamic_cap_hmb_mdts() {
    g_case = "B1_small_initial_cap_mqes_enforces_slot_limit";
    {
        /* CAP.MQES = 15 => 16 entries => max 15 slots in flight */
        Rig rig(15u);
        CHECK(rig.d->io_q.depth == 16u);
        std::vector<int> held;
        for (int k = 0; k < 20; ++k) {
            int s = try_acquire_slot(*rig.d);
            if (s >= 0) held.push_back(s);
        }
        CHECK(held.size() == 15u);
        for (int s : held)
            release_slot(*rig.d, s);

        /* Concurrent 16-thread I/O storm against 16-entry SQ/CQ ring: zero SQ overflow */
        std::vector<std::thread> ths;
        std::atomic<uint32_t> ok_cnt{0};
        for (int t = 0; t < 16; ++t) {
            ths.emplace_back([&, t]() {
                TestBuf tb(4096u);
                for (int r = 0; r < 20; ++r) {
                    uint64_t moved = 0ULL;
                    bool fell_back = false;
                    const IOReturn st = direct_rw_fast_4k(*rig.d, &tb.md, static_cast<uint64_t>(t * 100 + r),
                                                          8u, (r & 1) != 0, false, moved, fell_back);
                    if (st == kIOReturnSuccess && !fell_back && moved == 4096u) {
                        ok_cnt.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (auto &t : ths)
            t.join();
        CHECK(ok_cnt.load() == 320u);
        CHECK(rig.hw.sq_overflow_detected.load() == 0u);
    }

    g_case = "B2_post_reset_cap_mqes_shrink_fails_closed";
    {
        Rig rig(0x3Fu);
        const uint32_t before_mk = rig.hw.create_ioq_cmds_seen.load();
        rig.hw.cap_mqes = 15u; /* shrank from 64 to 16 entries */
        bool ok = false;
        {
            platform::ScopedIoLock guard(rig.d->lock);
            ok = nvme_recover_controller_locked(*rig.d);
        }
        CHECK(!ok);
        CHECK(!driver_online(*rig.d));
        CHECK(rig.hw.create_ioq_cmds_seen.load() == before_mk); /* never submitted invalid QSIZE */
    }

    g_case = "B3_post_reset_cap_mpsmin_dstrd_all_ones_fail_closed";
    {
        for (int mode = 0; mode < 3; ++mode) {
            Rig rig(0x3Fu);
            if (mode == 0) rig.hw.cap_mpsmin = 1u;
            if (mode == 1) rig.hw.cap_dstrd = 2u;
            if (mode == 2) rig.hw.cap_all_ones = true;
            bool ok = false;
            {
                platform::ScopedIoLock guard(rig.d->lock);
                ok = nvme_recover_controller_locked(*rig.d);
            }
            CHECK(!ok);
            CHECK(!driver_online(*rig.d));
        }
    }

    g_case = "B4_post_reset_cap_to_increase_updates_timeout";
    {
        Rig rig(0x3Fu);
        rig.hw.cap_to = 4u; /* 2000 ms */
        bool ok = false;
        {
            platform::ScopedIoLock guard(rig.d->lock);
            ok = nvme_recover_controller_locked(*rig.d);
        }
        CHECK(ok);
        CHECK(rig.d->timeout_ms == 2000u);
        CHECK(driver_online(*rig.d));
    }

    g_case = "B5_post_reset_hmb_3stage_and_uncertain_quarantine";
    {
        /* MR=1 reject -> zero_and_clean -> MR=0 success */
        Rig rig(0x3Fu, true);
        rig.hw.hmb_reject_mr1 = true;
        bool ok = false;
        {
            platform::ScopedIoLock guard(rig.d->lock);
            ok = nvme_recover_controller_locked(*rig.d);
        }
        CHECK(ok);
        CHECK(rig.d->hmb.enabled);
        CHECK(g_hmb_zero_cleans.load() > 0u);
        CHECK(g_hmb_chunk_frees.load() == 0u);

        /* MR=1 reject -> MR=0 reject -> release HMB & stay online */
        rig.hw.hmb_reject_mr0 = true;
        {
            platform::ScopedIoLock guard(rig.d->lock);
            ok = nvme_recover_controller_locked(*rig.d);
        }
        CHECK(ok);
        CHECK(!rig.d->hmb.enabled);
        CHECK(rig.d->hmb.count == 0u);
        CHECK(rig.d->info.hmb_bytes == 0ULL);
        CHECK(g_hmb_chunk_frees.load() > 0u);
    }
    {
        /* MR=1 CFS -> fail closed offline, 0 HMB frees */
        Rig rig(0x3Fu, true);
        rig.hw.hmb_mr1_cfs = true;
        bool ok = false;
        {
            platform::ScopedIoLock guard(rig.d->lock);
            ok = nvme_recover_controller_locked(*rig.d);
        }
        CHECK(!ok);
        CHECK(!driver_online(*rig.d));
        CHECK(!rig.d->hmb.enabled);
        CHECK(g_hmb_chunk_frees.load() == 0u);
    }

    g_case = "B6_post_reset_mdts_shrink_boundary";
    {
        Rig rig(0x3Fu);
        /* Controller shrinks accepted transfer size to 128 KiB after reset */
        rig.hw.max_accepted_io_bytes = 128u * 1024u;
        {
            platform::ScopedIoLock guard(rig.d->lock);
            CHECK(nvme_recover_controller_locked(*rig.d));
        }
        TestBuf big(256u * 1024u);
        uint64_t moved = 0ULL;
        const IOReturn st_big = direct_rw(*rig.d, &big.md, 0ULL, 512u, true, false, moved);
        CHECK(st_big == kIOReturnIOError);
        CHECK(moved == 0ULL);
        CHECK(rig.d->resets == 1u); /* definitive CQE reject: no spurious second reset */

        TestBuf small_buf(64u * 1024u);
        moved = 0ULL;
        const IOReturn st_ok = direct_rw(*rig.d, &small_buf.md, 0ULL, 128u, true, false, moved);
        CHECK(st_ok == kIOReturnSuccess);
        CHECK(moved == 64u * 1024u);
    }

    g_case = "B7_impossible_cap_torn_lo_and_dstrd_oob_fail_closed";
    {
        /* Torn 32-bit CAP_LO == 0xFFFFFFFF with CAP_HI == 0 must fail closed. */
        Rig rig1(0x3Fu);
        const uint32_t before1 = rig1.hw.create_ioq_cmds_seen.load();
        rig1.hw.cap_lo_all_ones = true;
        bool ok1 = false;
        {
            platform::ScopedIoLock guard(rig1.d->lock);
            ok1 = nvme_recover_controller_locked(*rig1.d);
        }
        CHECK(!ok1);
        CHECK(!driver_online(*rig1.d));
        CHECK(rig1.hw.create_ioq_cmds_seen.load() == before1);

        /* Impossible CAP.DSTRD == 13 (stride 32768 -> I/O CQ DB at 0x19000 > kBar0Bytes) must fail closed. */
        Rig rig2(0x3Fu);
        const uint32_t before2 = rig2.hw.create_ioq_cmds_seen.load();
        rig2.hw.cap_dstrd = 13u;
        rig2.d->db_stride_bytes = 0u;
        bool ok2 = false;
        {
            platform::ScopedIoLock guard(rig2.d->lock);
            ok2 = nvme_recover_controller_locked(*rig2.d);
        }
        CHECK(!ok2);
        CHECK(!driver_online(*rig2.d));
        CHECK(rig2.hw.create_ioq_cmds_seen.load() == before2);
    }
}

/* =========================================================================
 * Axis C: Incomplete DMA / Corrupt / Stray / Stale CQEs & Multi-Chunk
 * ========================================================================= */
void test_axis_c_incomplete_dma_and_corrupt_cqes() {
    g_case = "C1_stray_cqe_does_not_advance_progress_or_credit_slot";
    {
        Rig rig(0x3Fu);
        rig.hw.io_suppress_completions = true;
        const int s = acquire_slot(*rig.d);
        CHECK(s >= 0);
        NvmeSqe cmd{};
        cmd.opc = kIoRead;
        cmd.nsid = 1u;
        CHECK(issue_io(*rig.d, s, cmd));
        const uint64_t initial_progress = __atomic_load_n(&rig.d->io_progress_us, __ATOMIC_RELAXED);

        /* Advance clock by 2s and inject 3 stray CQEs (wrong gen, out-of-range slot, bogus CID) */
        advance_clock_us(2000000ULL);
        {
            std::lock_guard held(rig.hw.m);
            rig.hw.post_io_cqe_locked(static_cast<uint16_t>(rig.d->io.slots[s].cid ^ 0x0040u), 0u);
            rig.hw.post_io_cqe_locked(0x003Fu, 0u); /* slot 63 >= kIoSlots (63) */
            rig.hw.post_io_cqe_locked(0xBEEFu, 0u);
        }
        {
            platform::ScopedIoLock guard(rig.d->lock);
            reap_io_locked(*rig.d);
        }
        CHECK(!rig.d->io.done(s));
        CHECK(__atomic_load_n(&rig.d->needs_reset, __ATOMIC_ACQUIRE));
        CHECK(__atomic_load_n(&rig.d->io_progress_us, __ATOMIC_RELAXED) == initial_progress);

        /* Advance another 3.5s (total 5.5s > 5s timeout): must be stalled despite stray CQEs at t=2s */
        advance_clock_us(3500000ULL);
        CHECK(stalled(*rig.d, initial_progress, 5000000ULL));

        /* Clean up slot via recovery */
        rig.hw.io_suppress_completions = false;
        {
            platform::ScopedIoLock guard(rig.d->lock);
            CHECK(nvme_recover_controller_locked(*rig.d));
        }
        release_slot(*rig.d, s);
    }

    g_case = "C2_stale_pre_reset_cid_rejected";
    {
        Rig rig(0x3Fu);
        rig.hw.io_suppress_completions = true;
        const int s = acquire_slot(*rig.d);
        NvmeSqe cmd{};
        cmd.opc = kIoRead;
        cmd.nsid = 1u;
        CHECK(issue_io(*rig.d, s, cmd));
        const uint16_t old_cid = rig.d->io.slots[s].cid;
        {
            platform::ScopedIoLock guard(rig.d->lock);
            CHECK(nvme_recover_controller_locked(*rig.d));
        }
        CHECK(aborted(*rig.d, s));
        /* Re-issue on same slot -> new generation CID */
        CHECK(issue_io(*rig.d, s, cmd));
        const uint16_t new_cid = rig.d->io.slots[s].cid;
        CHECK(new_cid != old_cid);
        /* Late pre-reset CQE arrives -> rejected as stray */
        {
            std::lock_guard held(rig.hw.m);
            rig.hw.post_io_cqe_locked(old_cid, 0u);
        }
        {
            platform::ScopedIoLock guard(rig.d->lock);
            reap_io_locked(*rig.d);
        }
        CHECK(!rig.d->io.done(s));
        CHECK(__atomic_load_n(&rig.d->needs_reset, __ATOMIC_ACQUIRE));
        /* Complete real new_cid */
        {
            std::lock_guard held(rig.hw.m);
            rig.hw.post_io_cqe_locked(new_cid, 0u);
        }
        {
            platform::ScopedIoLock guard(rig.d->lock);
            reap_io_locked(*rig.d);
        }
        CHECK(rig.d->io.done(s));
        release_slot(*rig.d, s);
    }

    g_case = "C3_multichunk_write_definitive_fail_vs_reset_abort";
    {
        /* 2 chunks of 1 MiB each; chunk 2 fails definitively -> no retry, moved == 1 MiB */
        Rig rig(0x3Fu);
        rig.hw.io_fail_second_chunk_definitive = true;
        TestBuf tb(2u * 1024u * 1024u);
        uint64_t moved = 0ULL;
        const IOReturn st = direct_rw(*rig.d, &tb.md, 0ULL, 4096u, true, false, moved);
        CHECK(st == kIOReturnIOError);
        CHECK(moved == 1024u * 1024u);
        CHECK(rig.hw.io_cmds_seen.load() == 2u); /* no retry on definitive write error */
    }
    {
        /* 2 chunks of 1 MiB each; chunk 2 aborted by reset -> retried once -> succeeds */
        Rig rig(0x3Fu);
        rig.hw.io_abort_second_chunk_via_reset = true;
        TestBuf tb(2u * 1024u * 1024u);
        uint64_t moved = 0ULL;
        const IOReturn st = direct_rw(*rig.d, &tb.md, 0ULL, 4096u, true, false, moved);
        CHECK(st == kIOReturnSuccess);
        CHECK(moved == 2u * 1024u * 1024u);
        CHECK(rig.d->resets == 1u);
    }

    g_case = "C4_delayed_dma_read_ordering_tsan";
    {
        Rig rig(0x3Fu);
        rig.hw.io_delayed_dma_read_thread = true;
        TestBuf tb(4096u);
        uint64_t moved = 0ULL;
        bool fell_back = false;
        const IOReturn st = direct_rw_fast_4k(*rig.d, &tb.md, 16ULL, 8u, false, false, moved, fell_back);
        CHECK(st == kIOReturnSuccess && !fell_back && moved == 4096u);
        CHECK(tb.raw[0] == 0xA5 && tb.raw[4095] == 0xA5);
    }

    g_case = "C5_out_of_range_cid_wrong_phase_and_seq_wrap";
    {
        Rig rig(0x0Fu); /* 16 entries -> 15 active slots (0..14) */
        rig.hw.io_suppress_completions = true;
        const int s0 = acquire_slot(*rig.d);
        CHECK(s0 == 0);
        NvmeSqe cmd{};
        cmd.opc = kIoRead;
        cmd.nsid = 1u;
        CHECK(issue_io(*rig.d, s0, cmd));
        const uint64_t prog0 = __atomic_load_n(&rig.d->io_progress_us, __ATOMIC_RELAXED);
        advance_clock_us(5000ULL);

        /* Wrong phase CQE at cq_head must not be consumed or advance progress */
        {
            auto *cq = rig.d->io_q.cq_dma.as<volatile NvmeCqe>();
            const uint16_t head = rig.d->io_q.cq_head;
            const uint8_t wrong_phase = static_cast<uint8_t>(rig.d->io_q.cq_phase ^ 1u);
            cq[head].cid = rig.d->io.slots[s0].cid;
            __atomic_store_n(&cq[head].status, static_cast<uint16_t>(wrong_phase), __ATOMIC_RELEASE);
            platform::ScopedIoLock guard(rig.d->lock);
            reap_io_locked(*rig.d);
            CHECK(rig.d->io_q.cq_head == head);
            CHECK(!rig.d->io.done(s0));
            CHECK(__atomic_load_n(&rig.d->io_progress_us, __ATOMIC_RELAXED) == prog0);
        }

        /* Out-of-range CIDs (0x003F == kIoSlots, 0xFFFF, and slot 20 outside MQES limit) */
        {
            std::lock_guard held(rig.hw.m);
            rig.hw.post_io_cqe_locked(0x003Fu, 0u);
            rig.hw.post_io_cqe_locked(0xFFFFu, 0u);
            rig.hw.post_io_cqe_locked(static_cast<uint16_t>((1u << 6) | 20u), 0u);
        }
        {
            platform::ScopedIoLock guard(rig.d->lock);
            reap_io_locked(*rig.d);
            CHECK(!rig.d->io.done(s0));
            CHECK(__atomic_load_n(&rig.d->needs_reset, __ATOMIC_ACQUIRE));
            CHECK(__atomic_load_n(&rig.d->io_progress_us, __ATOMIC_RELAXED) == prog0);
        }

        /* Complete slot 0, then test 10-bit seq wraparound (0x3FF -> 0x000) */
        {
            std::lock_guard held(rig.hw.m);
            rig.hw.post_io_cqe_locked(rig.d->io.slots[s0].cid, 0u);
        }
        {
            platform::ScopedIoLock guard(rig.d->lock);
            reap_io_locked(*rig.d);
            CHECK(rig.d->io.done(s0));
        }
        release_slot(*rig.d, s0);

        __atomic_store_n(&rig.d->needs_reset, false, __ATOMIC_RELEASE);
        rig.d->io.seq = 0x3FFu;
        const int s1 = acquire_slot(*rig.d);
        CHECK(s1 == 0);
        CHECK(issue_io(*rig.d, s1, cmd));
        const uint16_t wrapped_cid = rig.d->io.slots[s1].cid;
        CHECK((wrapped_cid >> 6) == 0u); /* wrapped 10-bit seq */
        const uint16_t stale_prewrap_cid = static_cast<uint16_t>((0x3FFu << 6) | static_cast<uint16_t>(s1));
        {
            std::lock_guard held(rig.hw.m);
            rig.hw.post_io_cqe_locked(stale_prewrap_cid, 0u);
        }
        {
            platform::ScopedIoLock guard(rig.d->lock);
            reap_io_locked(*rig.d);
            CHECK(!rig.d->io.done(s1));
            CHECK(__atomic_load_n(&rig.d->needs_reset, __ATOMIC_ACQUIRE));
        }
        {
            std::lock_guard held(rig.hw.m);
            rig.hw.post_io_cqe_locked(wrapped_cid, 0u);
        }
        {
            platform::ScopedIoLock guard(rig.d->lock);
            reap_io_locked(*rig.d);
            CHECK(rig.d->io.done(s1));
        }
        release_slot(*rig.d, s1);
    }
}

/* =========================================================================
 * Axis D: Timeout With Unrelated Progress
 * ========================================================================= */
void test_axis_d_timeout_with_unrelated_progress() {
    g_case = "D1_unrelated_progress_prevents_premature_timeout_under_max";
    {
        Rig rig(0x3Fu);
        const uint64_t start = now_usec();
        advance_clock_us(10000000ULL); /* +10s (> 5s timeout, < 30s kIoMaxWaitUs) */
        __atomic_store_n(&rig.d->io_progress_us, now_usec() - 1000ULL, __ATOMIC_RELAXED);
        CHECK(!stalled(*rig.d, start, 5000000ULL));
    }

    g_case = "D2_max_wait_cap_fires_even_when_progress_ge_now";
    {
        Rig rig(0x3Fu);
        const uint64_t start = now_usec();
        advance_clock_us(kIoMaxWaitUs + 1000ULL);
        const uint64_t now = now_usec();
        /* Unrelated completion recorded at progress == now and progress > now */
        __atomic_store_n(&rig.d->io_progress_us, now, __ATOMIC_RELAXED);
        CHECK(stalled(*rig.d, start, 5000000ULL));
        __atomic_store_n(&rig.d->io_progress_us, now + 500ULL, __ATOMIC_RELAXED);
        CHECK(stalled(*rig.d, start, 5000000ULL));
    }

    g_case = "D3_reset_fires_in_await_io_while_unrelated_completions_progress";
    {
        Rig rig(0x3Fu);
        rig.hw.io_suppress_completions = true;
        const int hung_slot = acquire_slot(*rig.d);
        CHECK(hung_slot >= 0);
        NvmeSqe hung_cmd{};
        hung_cmd.opc = kIoRead;
        hung_cmd.nsid = 1u;
        CHECK(issue_io(*rig.d, hung_slot, hung_cmd));

        /* Unrelated completions keep arriving and advancing io_progress_us while virtual clock passes kIoMaxWaitUs */
        std::atomic<bool> stop_bg{false};
        std::thread bg([&]() {
            for (int step = 0; step < 8 && !stop_bg.load(std::memory_order_acquire); ++step) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                advance_clock_us(5000000ULL); /* 8 * 5s = 40s > kIoMaxWaitUs (30s) */
                const int other = try_acquire_slot(*rig.d);
                if (other >= 0) {
                    NvmeSqe ok_cmd{};
                    ok_cmd.opc = kIoRead;
                    ok_cmd.nsid = 1u;
                    if (issue_io(*rig.d, other, ok_cmd)) {
                        const uint16_t other_cid = rig.d->io.slots[other].cid;
                        {
                            std::lock_guard held(rig.hw.m);
                            rig.hw.post_io_cqe_locked(other_cid, 0u);
                        }
                        platform::ScopedIoLock guard(rig.d->lock);
                        reap_io_locked(*rig.d);
                    }
                    release_slot(*rig.d, other);
                }
            }
        });

        const bool ok = await_io(*rig.d, hung_slot, 10000000ULL);
        stop_bg.store(true, std::memory_order_release);
        bg.join();
        CHECK(!ok);
        CHECK(aborted(*rig.d, hung_slot));
        CHECK(rig.d->resets >= 1u);
        CHECK(driver_online(*rig.d));
        release_slot(*rig.d, hung_slot);
    }
}

/* =========================================================================
 * Axis E: FUA / Flush / Persistence Semantics
 * ========================================================================= */
void test_axis_e_fua_flush_persistence() {
    g_case = "E1_fua_bit_propagated_on_fast_4k_and_direct_rw";
    {
        Rig rig(0x3Fu);
        TestBuf tb(4096u);
        uint64_t moved = 0ULL;
        bool fell_back = false;
        CHECK(direct_rw_fast_4k(*rig.d, &tb.md, 0ULL, 8u, true, true, moved, fell_back) == kIOReturnSuccess);
        CHECK(!fell_back && moved == 4096u);
        CHECK(rig.hw.fua_writes_seen.load() == 1u);

        CHECK(direct_rw_fast_4k(*rig.d, &tb.md, 8ULL, 8u, true, false, moved, fell_back) == kIOReturnSuccess);
        CHECK(rig.hw.non_fua_writes_seen.load() == 1u);

        TestBuf tb8k(8192u);
        CHECK(direct_rw(*rig.d, &tb8k.md, 16ULL, 16u, true, true, moved) == kIOReturnSuccess);
        CHECK(rig.hw.fua_writes_seen.load() == 2u);
    }

    g_case = "E2_flush_normal_path_succeeds";
    {
        Rig rig(0x3Fu);
        CHECK(blk_doSynchronizeCache(nullptr) == kIOReturnSuccess);
        CHECK(rig.hw.flush_cmds_seen.load() == 1u);
        CHECK(rig.d->resets == 0u);
    }

    g_case = "E3_flush_aborted_by_reset_must_fail_no_silent_retry";
    {
        Rig rig(0x3Fu);
        rig.hw.io_drop_next_flush_trigger_reset = true;
        const IOReturn st = blk_doSynchronizeCache(nullptr);
        CHECK(st == kIOReturnIOError);
        CHECK(rig.d->resets == 1u);
        CHECK(rig.hw.flush_cmds_seen.load() == 1u); /* MUST NOT silently retry Flush after reset */
    }

    g_case = "E4_flush_with_pending_needs_reset_and_vwc_must_fail";
    {
        Rig rig(0x3Fu);
        __atomic_store_n(&rig.d->needs_reset, true, __ATOMIC_RELEASE);
        const IOReturn st = blk_doSynchronizeCache(nullptr);
        CHECK(st == kIOReturnIOError);
        CHECK(rig.d->resets == 1u);
    }

    g_case = "E5_fua_write_aborted_by_reset_retries_with_fua_preserved";
    {
        Rig rig(0x3Fu);
        rig.hw.io_drop_next_write_trigger_reset = true;
        TestBuf tb(4096u);
        uint64_t moved = 0ULL;
        bool fell_back = false;
        const IOReturn st = direct_rw_fast_4k(*rig.d, &tb.md, 0ULL, 8u, true, true, moved, fell_back);
        CHECK(st == kIOReturnSuccess && !fell_back && moved == 4096u);
        CHECK(rig.d->resets == 1u);
        CHECK(rig.hw.fua_writes_seen.load() == 2u); /* initial dropped + retry with FUA=1 */
    }

    g_case = "E6_dsm_unmap_aborted_by_reset_retries_and_succeeds";
    {
        Rig rig(0x3Fu);
        rig.hw.io_drop_next_dsm_trigger_reset = true;
        IOBlockStorageDeviceExtent ext{0ULL, 64ULL};
        const IOReturn st = blk_doUnmap(nullptr, &ext, 1u, 0u);
        CHECK(st == kIOReturnSuccess);
        CHECK(rig.d->resets == 1u);
        CHECK(rig.hw.dsm_cmds_seen.load() == 2u);
    }

    g_case = "E7_flush_entering_during_in_progress_reset_must_fail_vwc";
    {
        Rig rig(0x3Fu);
        rig.d->info.supports_vwc = true;
        rig.hw.pause_on_cc_disable.store(true, std::memory_order_release);

        bool recover_ok = false;
        std::thread resetter([&]() {
            platform::ScopedIoLock guard(rig.d->lock);
            recover_ok = nvme_recover_controller_locked(*rig.d);
        });

        /* Wait until resetter has incremented d.resets and entered CC.EN=0 disable */
        for (int spin = 0; spin < 10000 && !rig.hw.cc_disable_entered.load(std::memory_order_acquire);
             ++spin) {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        CHECK(rig.hw.cc_disable_entered.load(std::memory_order_acquire));
        CHECK(__atomic_load_n(&rig.d->resets, __ATOMIC_ACQUIRE) == 1u);

        /* Flush enters while reset is in progress (resets is ALREADY 1, but reset has not completed!) */
        IOReturn flush_st = kIOReturnSuccess;
        std::thread flusher([&]() { flush_st = blk_doSynchronizeCache(nullptr); });

        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        rig.hw.cc_disable_release.store(true, std::memory_order_release);

        resetter.join();
        flusher.join();
        CHECK(recover_ok);
        CHECK(flush_st == kIOReturnIOError); /* MUST NOT falsely succeed after VWC-wiping reset */
    }
}

/* =========================================================================
 * Axis F: Normal-Path Performance & Zero BAR0 CSTS Read Audit
 * ========================================================================= */
void test_axis_f_normal_path_perf_audit() {
    g_case = "F1_normal_io_zero_csts_reads_and_timing";
    {
        Rig rig(0x3Fu);
        TestBuf tb(4096u);
        const uint64_t csts_before = rig.hw.csts_reads.load();
#if defined(__SANITIZE_THREAD__) || (defined(__has_feature) && __has_feature(thread_sanitizer))
        constexpr uint32_t kOps = 1000u;
#else
        constexpr uint32_t kOps = 10000u;
#endif
        const auto t0 = Clock::now();
        for (uint32_t k = 0; k < kOps; ++k) {
            uint64_t moved = 0ULL;
            bool fell_back = false;
            const IOReturn st = direct_rw_fast_4k(*rig.d, &tb.md, k, 8u, false, false, moved, fell_back);
            if (st != kIOReturnSuccess || fell_back || moved != 4096u) {
                CHECK(false);
                break;
            }
        }
        const auto t1 = Clock::now();
        const uint64_t csts_after = rig.hw.csts_reads.load();
        const double ns_per_op =
            static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) /
            static_cast<double>(kOps);
        CHECK(csts_after == csts_before); /* 0 BAR0 CSTS reads on normal I/O success */
        std::printf("DC_NORMAL_PATH_PERF: ops=%u ns_per_op=%.1f csts_reads_delta=%llu\n", kOps, ns_per_op,
                    static_cast<unsigned long long>(csts_after - csts_before));
    }
}

/* =========================================================================
 * Axis G: Repeated Resets
 * ========================================================================= */
struct Again {
    Rig rig;
    uint32_t disables;

    explicit Again(uint32_t lost, bool with_hmb = false) : rig(0x3Fu, with_hmb) {
        rig.hw.keeps_aqa = true;
        rig.hw.admin_lost = lost;
        disables = rig.hw.cc_disables.load();
    }
    bool recover() {
        platform::ScopedIoLock guard(rig.d->lock);
        return nvme_recover_controller_locked(*rig.d);
    }
    /* How often the drive was reset. Taking it offline disables it once more. */
    uint32_t tries() const {
        return rig.hw.cc_disables.load() - disables - (driver_online(*rig.d) ? 0u : 1u);
    }
};

void test_axis_g_repeated_resets() {
    g_case = "G1_write_survives_resets_that_fail_once_or_twice";
    for (uint32_t lost = 1u; lost <= 2u; ++lost) {
        Again a(lost);
        a.rig.hw.io_drop_next_write_trigger_reset = true;
        TestBuf tb(4096u);
        uint64_t moved = 0ULL;
        bool fell_back = false;
        const IOReturn st = direct_rw_fast_4k(*a.rig.d, &tb.md, 0ULL, 8u, true, true, moved, fell_back);
        CHECK(st == kIOReturnSuccess && !fell_back && moved == 4096u);
        CHECK(a.rig.hw.fua_writes_seen.load() ==
              2u); /* it worked because the drive has answered the second */
        CHECK(a.tries() == lost + 1u && a.rig.d->resets == 1u && driver_online(*a.rig.d));
        CHECK(a.rig.d->io.in_flight() == 0u && !a.rig.d->needs_reset);
    }

    g_case = "G2_offline_after_the_third_and_the_write_fails";
    {
        Again a(100u);
        a.rig.hw.io_drop_next_write_trigger_reset = true;
        TestBuf tb(4096u);
        uint64_t moved = 0ULL;
        bool fell_back = false;
        const IOReturn st = direct_rw_fast_4k(*a.rig.d, &tb.md, 0ULL, 8u, true, true, moved, fell_back);
        CHECK(st == kIOReturnIOError && moved == 0u);
        CHECK(a.rig.hw.fua_writes_seen.load() == 1u);
        CHECK(a.tries() == 3u && !driver_online(*a.rig.d) && a.rig.d->io.in_flight() == 0u);
    }

    g_case = "G3_flush_fails_although_the_second_reset_works";
    {
        Again a(1u);
        a.rig.hw.io_drop_next_flush_trigger_reset = true;
        CHECK(blk_doSynchronizeCache(nullptr) == kIOReturnIOError);
        CHECK(a.rig.hw.flush_cmds_seen.load() == 1u && a.tries() == 2u && driver_online(*a.rig.d));
        CHECK(blk_doSynchronizeCache(nullptr) == kIOReturnSuccess);
    }

    /* It has lost its cache, and with it writes that it had confirmed. It must not come back as if nothing was. */
    g_case = "G4_no_second_reset_for_a_drive_that_restarted_before";
    {
        Again a(1u);
        a.rig.hw.aqa = 0u;
        CHECK(!a.recover() && a.tries() == 1u && !driver_online(*a.rig.d));
    }
    g_case = "G5_no_second_reset_for_a_drive_that_restarted_during_the_first";
    {
        Again a(1u);
        a.rig.hw.restarts_when_lost = true;
        CHECK(!a.recover() && a.tries() == 1u && !driver_online(*a.rig.d));
    }

    g_case = "G6_no_second_reset_when_the_first_took_long";
    {
        Again a(1u);
        a.rig.hw.lost_us = 6000000ULL;
        CHECK(!a.recover() && a.tries() == 1u && !driver_online(*a.rig.d));
    }

    /* The first reset may have changed the host memory buffer, so the drive must not take it for its own. */
    g_case = "G7_second_reset_gives_an_empty_host_memory_buffer";
    {
        Again a(0u, true);
        a.rig.hw.hmb_mr1_cfs = true;
        CHECK(a.recover() && a.tries() == 2u && driver_online(*a.rig.d));
        CHECK(a.rig.hw.hmb_returned.load() == 1u && g_hmb_zero_cleans.load() > 0u);
        CHECK(a.rig.d->hmb.enabled && g_hmb_chunk_frees.load() == 0u);
    }
}

} // namespace

int main() {
    test_axis_a_runtime_admin_fatal_guards();
    test_axis_b_dynamic_cap_hmb_mdts();
    test_axis_c_incomplete_dma_and_corrupt_cqes();
    test_axis_d_timeout_with_unrelated_progress();
    test_axis_e_fua_flush_persistence();
    test_axis_f_normal_path_perf_audit();
    test_axis_g_repeated_resets();

    if (g_failures.load() != 0) {
        std::fprintf(stderr, "nvme_dc_reset_recovery_matrix: FAILED (%d failures)\n", g_failures.load());
        return 1;
    }
    std::printf("nvme_dc_reset_recovery_matrix: OK\n");
    return 0;
}
