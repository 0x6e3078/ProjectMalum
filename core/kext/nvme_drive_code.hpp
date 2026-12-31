#pragma once
/* NVMe 1.4+ storage driver, the part that is the same on every chip: admin and I/O queues, Identify/SMART telemetry,
 * PRP1/PRP2/PRP-List 64-bit DMA with explicit ARM64 cache maintenance, TRIM/DSM, Flush, CSTS.CFS/timeout reset recovery,
 * and macOS IOBlockStorageDevice registration. nvme_drive.hpp has what the rest of the kernel extension may call.
 *
 * This is code and not an interface: the NVMe driver of a chip includes it, once, and is compiled as one piece with it.
 * That file has the PCIe link, the drive's configuration space, and the interrupt. Before the include it has:
 *   - malum_platform.hpp, with phys_to_dma(): the address at which the drive reaches a physical address
 *   - MALUM_NVME_LOG, the start of every line in the log
 *   - malum::nvme::chip: kControllerClass, kDriveClass, kProduct, kInfo (names in IOKit's registry), kHmbBootArg,
 *     busy(), called for every request, for a light on the board; kMaxDramPhys, where the RAM ends at most; and
 *     kReadOnly: true when nothing on the drive may change. Then macOS sees a write-protected drive, and only the
 *     commands of nvme_read_only.hpp get to it, unless may_write() says yes to the drive's serial number
 *   - malum::nvme::DriveConfig, made from the driver's `rc`: read() and write() for the drive's configuration space
 * and after it the three functions that are declared here and are the chip's: find_drive(), stop_controller_dma() and
 * setup_interrupt(). */

#include "nvme_drive.hpp"
#include "boot_device.hpp"
#include "device_memory.hpp"
#include "irq_kernel.hpp"
#include "nvme_cpu_slayer.hpp"
#include "nvme_frontier_opt.hpp"
#include "nvme_host_memory.hpp"
#include "nvme_io_slots.hpp"
#include "nvme_lowqd_spin.hpp"
#include "nvme_msix.hpp"
#include "nvme_read_only.hpp"
#include "nvme_smart_uc.hpp"
#include "nvme_tail_chunk.hpp"
#include "partition_map.hpp"
#include "platform_helpers.hpp"
#include "quiesce_policy.hpp"
#include "request_memory.hpp"
#include "storage_props.hpp"
#include "vma2_kpi.hpp"

namespace malum::nvme {

namespace {

/* NVMe Controller Registers (BAR0) */
inline constexpr uint32_t kRegCapLo = 0x0000u;
inline constexpr uint32_t kRegCapHi = 0x0004u;
inline constexpr uint32_t kRegVs = 0x0008u;
inline constexpr uint32_t kRegIntms = 0x000Cu;
inline constexpr uint32_t kRegIntmc = 0x0010u;
inline constexpr uint32_t kRegCc = 0x0014u;
inline constexpr uint32_t kRegCsts = 0x001Cu;
inline constexpr uint32_t kRegAqa = 0x0024u;
inline constexpr uint32_t kRegAsqLo = 0x0028u;
inline constexpr uint32_t kRegAsqHi = 0x002Cu;
inline constexpr uint32_t kRegAcqLo = 0x0030u;
inline constexpr uint32_t kRegAcqHi = 0x0034u;
inline constexpr uint32_t kRegDoorbellBase = 0x1000u;

/* NVMe Opcodes */
inline constexpr uint8_t kAdminCreateIoSq = 0x01u;
inline constexpr uint8_t kAdminGetLogPage = 0x02u;
inline constexpr uint8_t kAdminCreateIoCq = 0x05u;
inline constexpr uint8_t kAdminIdentify = 0x06u;
/* Linux include/linux/nvme.h: nvme_admin_set_features=0x09, nvme_admin_get_features=0x0a,
 * NVME_FEAT_VOLATILE_WC=0x06 (bit 0 of CDW11/CQE DW0 = WCE). */
inline constexpr uint8_t kAdminSetFeatures = 0x09u;
inline constexpr uint8_t kAdminGetFeatures = 0x0Au;
inline constexpr uint32_t kFeatPowerManagement = 0x02u;
inline constexpr uint32_t kFeatVolatileWc = 0x06u;
inline constexpr uint32_t kFeatApst = 0x0Cu;
inline constexpr uint32_t kMinMdtsCapKb = 256u;
inline constexpr uint32_t kDefaultMdtsCapKb = 1024u;
inline constexpr uint32_t kMaxMdtsCapKb = 2048u;

inline constexpr uint8_t kIoFlush = 0x00u;
inline constexpr uint8_t kIoWrite = 0x01u;
inline constexpr uint8_t kIoRead = 0x02u;
inline constexpr uint8_t kIoDsm = 0x09u;
inline constexpr uint32_t kDsmMaxRanges = 64u;
inline constexpr uint32_t kNvmeRwFuaBit = 1u << 30;
inline constexpr uint32_t kIOStorageOptionForceUnitAccess = 0x0001u;

inline constexpr uint32_t kAdminQDepth = 32u;
inline constexpr uint32_t kAqaValue = (kAdminQDepth - 1u) | ((kAdminQDepth - 1u) << 16);
inline constexpr uint32_t kIoQDepth = 64u;
inline constexpr uint32_t kPrpPageSize = 4096u;
inline constexpr uint32_t kMaxPrpListEntries = 512u;
/* I/O commands in flight at once: an SQ of N entries holds N - 1. */
inline constexpr uint32_t kIoSlots = kIoQDepth - 1u;
inline constexpr uint32_t kBlkInstanceSize = 0x400u;
inline constexpr uint32_t kProvInstanceSize = 0x200u;

inline constexpr uint32_t kBar0Bytes = 0x10000u;

struct alignas(64) NvmeSqe {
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
static_assert(sizeof(NvmeSqe) == 64u, "NVMe SQE must be 64 bytes");

struct alignas(16) NvmeCqe {
    uint32_t dw0;
    uint32_t dw1;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status;
};
static_assert(sizeof(NvmeCqe) == 16u, "NVMe CQE must be 16 bytes");

struct NvmeDsmRange {
    uint32_t cattr;
    uint32_t nlb;
    uint64_t slba;
};
static_assert(sizeof(NvmeDsmRange) == 16u, "NVMe DSM range must be 16 bytes");

struct QueuePair {
    platform::UncachedDmaRegion sq_dma;
    platform::UncachedDmaRegion cq_dma;
    uint32_t depth;
    uint16_t qid;
    uint16_t sq_tail;
    uint16_t cq_head;
    uint16_t next_cid;
    uint8_t cq_phase;
    ::malum::nvme::frontier::PackedCqHeadPhase
        cq_hint; /* atomic lockless torn-free (cq_phase << 16) | cq_head */
};

/* Host memory buffer chunks stay allocated for the life of the driver (heap, inside
 * NvmeDriver: ~6 KiB, no static RW). Free them only while the controller is not using them. */
struct HostMemory {
    platform::UncachedDmaRegion list;
    platform::DeviceDmaRegion chunks[hmb::kMaxEntries];
    uint32_t count;
    uint64_t bytes;
    bool enabled;

    void zero_and_clean() noexcept {
        for (uint32_t i = 0; i < count; ++i) {
            [](auto &c) noexcept {
                if constexpr (requires { c.zero_and_clean(); }) c.zero_and_clean();
            }(chunks[i]);
        }
    }

    void release() noexcept {
        for (uint32_t i = 0; i < count; ++i)
            chunks[i].release();
        list.release();
        count = 0u;
        bytes = 0ULL;
        enabled = false;
    }
};

struct NvmeDriver {
    bool online;
    bool needs_reset; /* a command timed out or completed out of order: queues are out of sync */
    IOLock *lock;
    MmioRegion rc;
    MmioRegion bar0;
    MmioRegion bar0_db; /* Device-nGnRE posted doorbell aperture (BAR0 + 0x1000) */
    uint32_t db_stride_bytes;
    uint32_t timeout_ms;
    QueuePair admin_q;
    QueuePair io_q;
    platform::UncachedDmaRegion scratch_dma;
    platform::UncachedDmaRegion slot_pages; /* one 4 KiB page per I/O slot: its PRP list, or its DSM ranges */
    slots::Table<kIoSlots> io;
    /* When the last I/O completion was reaped, or the queue last went from idle to busy. */
    uint64_t io_progress_us;
    /* Up to io_poller_max waiters poll the CQ; the others sleep on their slot's entry here until a reap finds
     * their command done. Threads waiting for a free slot sleep on io_free_waiters. All under the lock. */
    uint32_t io_pollers;
    /* 1 by default, so a 4-core Pi keeps one core busy however many threads wait. Boot-arg
     * malum_nvme_pollers=N (1..kIoSlots) lets more poll, for machines where an XNU thread wakeup is slow. */
    uint32_t io_poller_max;
    uint8_t io_sleeping[kIoSlots];
    uint32_t io_free_waiters;
    uint8_t tail_slot_class[kIoSlots];
    uint32_t tail_fg_reads_in_flight;
    uint32_t tail_fg_in_flight;
    uint32_t tail_bg_in_flight;
    uint32_t tail_bg_writes_in_flight;
    uint32_t tail_fg_waiters;
    uint32_t tail_fg_read_waiters;
    uint32_t tail_bg_waiters;
    uint32_t tail_bg_other_waiters;
    uint64_t tail_last_fg_read_us;
    uint64_t tail_oldest_bg_wait_us;
    uint64_t tail_slot_start_us[kIoSlots];
    uint64_t tail_oldest_fg_read_start_us;
    tail::Config tail_cfg;
    tail::PaceState tail_pace;
    uint64_t tail_split_reqs;
    uint64_t tail_split_chunks;
    uint64_t tail_fg_read_signals;
    uint64_t tail_bg_throttled;
    uint64_t tail_bg_promoted;
    uint64_t tail_bg_paced;
    bool irq_wanted;      /* malum_nvme_irq=1: the I/O CQ may interrupt */
    bool msix;            /* every completion raises MSI-X vector 0; under the lock */
    bool zeromap_enabled; /* malum_nvme_zeromap=0 disables physical-aperture cache maintenance */
    ::malum::nvme::w2::VptrCache vptr_cache;
    bool vptr_cache_enabled;    /* malum_nvme_vptr_cache=1 (default ON) */
    bool posted_db_enabled;     /* malum_nvme_posted_db=1 (default ON) */
    bool fast_barriers_enabled; /* malum_nvme_fast_barriers=1 (default ON) */
    bool fast_4k_enabled;       /* malum_nvme_fast_4k=1 (default ON) */
    uint8_t dc_ivac_mode;       /* malum_nvme_dc_ivac=0, 1=post, 2=pre+post (default) */
    uint32_t mdts_cap_kb;       /* malum_nvme_mdts_kb (default 1024, 256..2048) */
    bool apst_keep_default;     /* malum_nvme_apst=0 disables APST (default), 1 keeps drive default */
    bool apst_disabled;         /* live state: true when FID 0x0C APSTE=0 succeeded */
    bool unmap_enabled;         /* malum_nvme_unmap=1 (default ON) */
    uint64_t fast_4k_hits;
    uint64_t dc_ivac_aligned_hits;
    uint64_t dc_ivac_fallback_hits;
    lowqd::AdaptiveSpin lowqd_spin;
    bool dma_exposed;      /* ASQ/ACQ or HMB physical addresses have been exposed to controller */
    bool dma_quarantined;  /* failed init/reset/shutdown: the memory the drive was given is never freed */
    bool dma_stop_pending; /* the drive may still reach memory, so its I/O commands must not end */
    uint64_t dma_stop_next_us;
    msix::Place msix_place;
    HostMemory hmb;
    ControllerInfo info;
    uint8_t controller_id[smart::kIdentifySize];
    uint8_t namespace_id[smart::kIdentifySize];
    smart::HealthLog health;
    uint64_t read_ops;
    uint64_t write_ops;
    uint64_t trim_ops;
    uint64_t io_errors;
    uint32_t resets;
    uint32_t reset_complete_gen; /* incremented under lock only when reset recovery completes */

    bool can_pre_ivac(uint64_t pa, uint64_t len) const noexcept {
        return ::malum::nvme::w2::can_use_pre_read_dc_ivac(dc_ivac_mode >= 2u, true, pa, len);
    }
    bool can_post_ivac(uint64_t pa, uint64_t len) const noexcept {
        return ::malum::nvme::w2::can_use_post_read_dc_ivac(dc_ivac_mode >= 1u, true, pa, len);
    }
};

NvmeDriver *g_nvme = nullptr;
bool g_may_write = false; /* only looked at with chip::kReadOnly; what chip::may_write() said */
DeviceInterrupt g_irq{}; /* the drive's completion interrupt; until enable_interrupt() every wait polls */
CustomMetaClass g_prov_meta{};
CustomMetaClass g_blk_meta{};
uint64_t *g_prov_vptr = nullptr;
uint64_t *g_blk_vptr = nullptr;
void *g_prov_inst = nullptr;
void *g_blk_inst = nullptr;
bool g_publish_deferred = false;
bool g_has_root = false; /* macOS started from this drive */
bool g_lost_thread_started = false;
SmartRefreshPolicy g_smart_policy{};

inline void trim_ascii(char *dst, const uint8_t *src, size_t len) noexcept {
    size_t end = len;
    while (end > 0u && (src[end - 1u] == ' ' || src[end - 1u] == '\0'))
        --end;
    for (size_t i = 0; i < end; ++i) {
        const uint8_t ch = src[i];
        dst[i] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : ' ';
    }
    dst[end] = 0;
}

inline uint64_t read_le64(const uint8_t *p) noexcept {
    uint64_t v = 0ULL;
    for (uint32_t i = 0; i < 8u; ++i)
        v |= static_cast<uint64_t>(p[i]) << (i * 8u);
    return v;
}

inline bool driver_online(const NvmeDriver &d) noexcept {
    return __atomic_load_n(&d.online, __ATOMIC_ACQUIRE);
}

inline uint32_t read_le32(const uint8_t *p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint16_t read_le16(const uint8_t *p) noexcept {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}

inline void ring_sq_doorbell(NvmeDriver &d, const QueuePair &q) noexcept {
    const uint32_t off = kRegDoorbellBase + static_cast<uint32_t>(2u * q.qid) * d.db_stride_bytes;
    const bool posted = [&](auto &drv) noexcept -> bool {
        if constexpr (requires {
                          drv.posted_db_enabled;
                          drv.bar0_db.valid();
                          drv.bar0_db.wr32_posted(0u, 0u);
                      }) {
            const auto route = ::malum::nvme::frontier::resolve_doorbell_route(drv.posted_db_enabled,
                                                                               drv.bar0_db.valid(), off);
            if (route.use_posted) {
                ::malum::nvme::frontier::posted_doorbell_barrier();
                drv.bar0_db.wr32_posted(route.offset, q.sq_tail);
                return true;
            }
        }
        return false;
    }(d);
    if (posted) return;
    d.bar0.wr32(off, q.sq_tail);
}

inline void ring_cq_doorbell(NvmeDriver &d, const QueuePair &q) noexcept {
    const uint32_t off = kRegDoorbellBase + static_cast<uint32_t>(2u * q.qid + 1u) * d.db_stride_bytes;
    const bool posted = [&](auto &drv) noexcept -> bool {
        if constexpr (requires {
                          drv.posted_db_enabled;
                          drv.bar0_db.valid();
                          drv.bar0_db.wr32_posted(0u, 0u);
                      }) {
            const auto route = ::malum::nvme::frontier::resolve_doorbell_route(drv.posted_db_enabled,
                                                                               drv.bar0_db.valid(), off);
            if (route.use_posted) {
                ::malum::nvme::frontier::posted_doorbell_barrier();
                drv.bar0_db.wr32_posted(route.offset, q.cq_head);
                return true;
            }
        }
        return false;
    }(d);
    if (posted) return;
    d.bar0.wr32(off, q.cq_head);
}

void reset_queue_indices(QueuePair &q) noexcept {
    if (q.sq_dma.valid()) mem_zero(reinterpret_cast<void *>(q.sq_dma.uncached_va), q.sq_dma.size_bytes);
    if (q.cq_dma.valid()) {
        auto *cq = q.cq_dma.as<volatile NvmeCqe>();
        for (uint32_t i = 0; i < q.depth; ++i) {
            cq[i].dw0 = 0u;
            cq[i].dw1 = 0u;
            cq[i].sq_head = 0u;
            cq[i].sq_id = 0u;
            cq[i].cid = 0u;
            __atomic_store_n(&cq[i].status, static_cast<uint16_t>(0u), __ATOMIC_RELEASE);
        }
    }
    q.sq_tail = 0u;
    q.cq_head = 0u;
    q.next_cid = 1u;
    q.cq_phase = 1u;
    platform::dsb_sy();
    q.cq_hint.reset(0u, true);
}

bool init_queue_pair(QueuePair &q, uint16_t qid, uint32_t depth) noexcept {
    if (!q.sq_dma.alloc_combined(depth * sizeof(NvmeSqe), 4096u)) return false;
    if (!q.cq_dma.alloc_combined(depth * sizeof(NvmeCqe), 4096u)) {
        q.sq_dma.release();
        return false;
    }
    q.qid = qid;
    q.depth = depth;
    reset_queue_indices(q);
    return true;
}

void release_queue_pair(QueuePair &q) noexcept {
    q.sq_dma.release();
    q.cq_dma.release();
    q.depth = 0u;
}

/* Frees everything, or nothing if the controller may still write to it. */
void cleanup_driver(NvmeDriver *drv, DeviceDone done) noexcept {
    if (!drv) return;
    if (!done) {
        klog(MALUM_NVME_LOG " the controller cannot be stopped, keeping its memory\n");
        return;
    }
    release_queue_pair(drv->io_q);
    release_queue_pair(drv->admin_q);
    drv->slot_pages.release();
    drv->scratch_dma.release();
    drv->hmb.release();
    if (drv->lock) {
        kpi_IOLockFree(drv->lock);
        drv->lock = nullptr;
    }
    kpi_IOFreeData(drv, sizeof(NvmeDriver));
}

/* Why the driver resets the drive, for the log. All of it is printed when it happens, and the reason once more before the
 * panic: macOS can't save its log when the startup drive is gone, and what it prints after the loss is far more than a
 * serial console keeps. */
namespace diag {

struct Reason {
    const char *what; /* nullptr: nothing yet */
    uint32_t detail, waited_ms;
    uint32_t csts, cc, in_flight, silent_ms;
    uint64_t reset_us;
    bool resetting; /* what fails now is printed, but the reason was before it */
} g_reason{};

#ifdef MALUM_NVME_LINK_LOG
/* The chip's: what PCIe noticed at both ends of the link. `again` prints what was read last and leaves the hardware alone. */
void link(NvmeDriver &d, bool again) noexcept;
void poll_link(NvmeDriver &d) noexcept; /* once a minute */
#else
inline void link(NvmeDriver &, bool) noexcept {}
inline void poll_link(NvmeDriver &) noexcept {}
#endif

void note(const char *what, uint32_t detail, uint64_t waited_us) noexcept {
    if (g_reason.resetting) return;
    g_reason.what = what;
    g_reason.detail = detail;
    g_reason.waited_ms = static_cast<uint32_t>(waited_us / 1000ULL);
}

void no_answer(NvmeDriver &d, bool admin, uint32_t opcode, uint64_t waited_us) noexcept {
    note(admin ? "no answer to admin command" : "no answer to I/O command", opcode, waited_us);
    klog(MALUM_NVME_LOG " no answer to %s command 0x%02x in %u ms, CSTS=0x%08x\n", admin ? "admin" : "I/O",
         opcode, static_cast<uint32_t>(waited_us / 1000ULL), d.bar0.rd32(kRegCsts));
}

void not_ready(NvmeDriver &d, bool expect_ready) noexcept {
    klog(MALUM_NVME_LOG " the drive doesn't %s: CSTS=0x%08x, limit %u ms\n",
         expect_ready ? "get ready" : "stop", d.bar0.rd32(kRegCsts), d.timeout_ms);
}

void print_reason() noexcept {
    const Reason &r = g_reason;
    klog(MALUM_NVME_LOG
         " why: %s 0x%x, waited %u ms; CSTS=0x%08x CC=0x%08x, %u I/O commands in flight, last answer to one "
         "%u ms ago\n",
         r.what ? r.what : "the drive's status alone,", r.detail, r.waited_ms, r.csts, r.cc, r.in_flight,
         r.silent_ms);
}

void reset_begins(NvmeDriver &d) noexcept {
    g_reason.reset_us = now_usec();
    g_reason.csts = d.bar0.rd32(kRegCsts);
    g_reason.cc = d.bar0.rd32(kRegCc);
    g_reason.in_flight = d.io.in_flight();
    g_reason.silent_ms = static_cast<uint32_t>(
        (g_reason.reset_us - __atomic_load_n(&d.io_progress_us, __ATOMIC_RELAXED)) / 1000ULL);
    print_reason();
    link(d, false);
    g_reason.resetting = true;
}

void reset_ends(NvmeDriver &d, bool ok) noexcept {
    g_reason.resetting = false;
    klog(MALUM_NVME_LOG " the reset %s after %u ms\n", ok ? "worked" : "failed",
         static_cast<uint32_t>((now_usec() - g_reason.reset_us) / 1000ULL));
    if (ok)
        g_reason.what = nullptr; /* the next reset has its own reason */
    else
        link(d, false);
}

void before_panic() noexcept {
    print_reason();
    link(*g_nvme, true);
}

} // namespace diag

bool submit_sync_cmd(NvmeDriver &d, QueuePair &q, NvmeSqe cmd, uint64_t timeout_us,
                     uint32_t *dw0_out = nullptr) noexcept {
    if constexpr (chip::kReadOnly) {
        if (!g_may_write && !read_only::may_run(q.qid == 0u, cmd.opc, cmd.cdw10)) return false;
    }
    auto *sq = q.sq_dma.as<volatile NvmeSqe>();
    auto *cq = q.cq_dma.as<volatile NvmeCqe>();
    const uint16_t cid = q.next_cid++;
    if (q.next_cid == 0u) q.next_cid = 1u;
    cmd.cid = cid;

    const uint16_t slot = q.sq_tail;
    mem_copy(const_cast<NvmeSqe *>(&sq[slot]), &cmd, sizeof(NvmeSqe));
    platform::dsb_st();

    q.sq_tail = static_cast<uint16_t>((q.sq_tail + 1u) % q.depth);
    ring_sq_doorbell(d, q);

    auto read_status = []<typename T>(const volatile T &s) noexcept -> uint16_t {
        if constexpr (__is_same(T, uint16_t)) {
            return __atomic_load_n(&s, __ATOMIC_ACQUIRE);
        } else {
            return static_cast<uint16_t>(s);
        }
    };
    const bool got_cqe = platform::wait_us_until(timeout_us, 1u, [&]() noexcept {
        platform::dsb_ld();
        return (read_status(cq[q.cq_head].status) & 1u) == q.cq_phase;
    });
    if (!got_cqe) {
        /* The command is still outstanding: its late CQE would be consumed by the next command,
         * leaving every later completion off by one. Only a controller reset resynchronizes. */
        (void)__atomic_add_fetch(&d.io_errors, 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&d.needs_reset, true, __ATOMIC_RELEASE);
        diag::no_answer(d, q.qid == 0u, cmd.opc, timeout_us);
        return false;
    }
    /* The barrier in the loop comes before the phase bit is read. Without one after it, the CPU may have
     * read the rest of the entry, or the data the command returned, before the controller wrote them. */
    platform::dsb_ld();

    const uint32_t dw0 = cq[q.cq_head].dw0;
    const uint16_t cqe_cid = cq[q.cq_head].cid;
    const uint16_t status_code = static_cast<uint16_t>(read_status(cq[q.cq_head].status) >> 1);

    q.cq_head = static_cast<uint16_t>(q.cq_head + 1u);
    if (q.cq_head >= q.depth) {
        q.cq_head = 0u;
        q.cq_phase ^= 1u;
    }
    ring_cq_doorbell(d, q);

    if (dw0_out) *dw0_out = dw0;
    if (cqe_cid != cid) {
        diag::note("an answer to another command, ID", cqe_cid, 0ULL);
        __atomic_store_n(&d.needs_reset, true, __ATOMIC_RELEASE);
    }
    if (cqe_cid != cid || status_code != 0u) {
        (void)__atomic_add_fetch(&d.io_errors, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    return true;
}

bool wait_csts_ready(NvmeDriver &d, bool expect_ready) noexcept {
    const uint64_t wait_us = static_cast<uint64_t>(d.timeout_ms) * 1000ULL;
    quiesce::NvmeGone gone;
    bool reached = false;
    (void)platform::wait_us_until(wait_us, 100u, [&]() noexcept {
        const uint32_t csts = d.bar0.rd32(kRegCsts);
        if (gone(csts, now_usec())) return true;
        if (expect_ready && (csts & (1u << 1))) return false; /* CSTS.CFS */
        reached = ((csts & 1u) != 0u) == expect_ready;
        return reached;
    });
    return reached;
}

/* Ends the controller's access to host memory. Needed before memory it knows about is freed when it did not
 * confirm a reset or a command: it may still be working on what it was given. A hung controller can ignore
 * CC.EN, so the endpoint loses Bus Master as well. The read back completes only after the writes the drive
 * had already sent. With the link down the drive cannot reach memory, and there is nothing to access. */
DeviceDone stop_controller_dma(NvmeDriver &d) noexcept;

/* Admin commands have completed since the ticket, and each raises the interrupt. Without it, back to polling. */
bool check_interrupt(NvmeDriver &d, uint32_t ticket) noexcept {
    if (platform::wait_us_until(20000ULL, 50u, [&]() noexcept { return g_irq.ticket() != ticket; }))
        return true;
    g_irq.disable();
    DriveConfig drive{d.rc};
    msix::disable(drive, d.msix_place);
    d.msix = false;
    klog(MALUM_NVME_LOG " no interrupt arrived, polling for completions\n");
    return false;
}

bool enable_controller_and_create_ioq(NvmeDriver &d) noexcept {
    const uint32_t ticket = g_irq.ticket();
    /* With MSI-X on, the mask registers must be left alone. */
    if (!d.msix) d.bar0.wr32(kRegIntms, 0xFFFFFFFFu);
    d.bar0.wr32(kRegCc, 0u);
    if (!wait_csts_ready(d, false)) {
        diag::not_ready(d, false);
        return false;
    }

    const uint32_t cap_lo = d.bar0.rd32(kRegCapLo);
    const uint32_t cap_hi = d.bar0.rd32(kRegCapHi);
    const uint64_t cap = static_cast<uint64_t>(cap_lo) | (static_cast<uint64_t>(cap_hi) << 32);
    const uint32_t mpsmin = static_cast<uint32_t>((cap >> 48) & 0xFu);
    const uint32_t mqes_entries = static_cast<uint32_t>(cap & 0xFFFFu) + 1u;
    const uint32_t cap_dstrd = static_cast<uint32_t>((cap >> 32) & 0xFu);
    const uint32_t cap_stride = 4u << cap_dstrd;
    const uint32_t req_io_depth = d.io_q.depth ? d.io_q.depth : kIoQDepth;
    if (cap_lo == 0xFFFFFFFFu || cap_hi == 0xFFFFFFFFu || mpsmin != 0u || req_io_depth < 2u ||
        mqes_entries < req_io_depth || cap_dstrd > 12u ||
        kRegDoorbellBase + 3u * cap_stride + 4u > kBar0Bytes ||
        (d.db_stride_bytes != 0u && cap_stride != d.db_stride_bytes)) {
        return false;
    }
    const uint32_t to_500ms = static_cast<uint32_t>((cap >> 24) & 0xFFu);
    if (to_500ms != 0u) d.timeout_ms = to_500ms * 500u;

    reset_queue_indices(d.admin_q);
    const uint64_t asq_dma = platform::phys_to_dma(d.admin_q.sq_dma.phys);
    const uint64_t acq_dma = platform::phys_to_dma(d.admin_q.cq_dma.phys);
    __atomic_store_n(&d.dma_exposed, true, __ATOMIC_RELEASE);
    d.bar0.wr32(kRegAqa, kAqaValue);
    d.bar0.wr32(kRegAsqLo, static_cast<uint32_t>(asq_dma));
    d.bar0.wr32(kRegAsqHi, static_cast<uint32_t>(asq_dma >> 32));
    d.bar0.wr32(kRegAcqLo, static_cast<uint32_t>(acq_dma));
    d.bar0.wr32(kRegAcqHi, static_cast<uint32_t>(acq_dma >> 32));
    platform::dsb_st();
    d.bar0.wr32(kRegCc, 1u | (6u << 16) | (4u << 20));
    if (!wait_csts_ready(d, true)) {
        diag::not_ready(d, true);
        return false;
    }

    auto ctrl_fatal = [&]() noexcept -> bool { return (d.bar0.rd32(kRegCsts) & (1u << 1)) != 0u; };

    NvmeSqe set_nq{};
    set_nq.opc = kAdminSetFeatures;
    set_nq.cdw10 = 0x07u;
    set_nq.cdw11 = 0u;
    if (!submit_sync_cmd(d, d.admin_q, set_nq, 1000000ULL) || ctrl_fatal()) return false;

    reset_queue_indices(d.io_q);
    const uint32_t io_depth = d.io_q.depth ? d.io_q.depth : kIoQDepth;
    NvmeSqe mk_cq{};
    mk_cq.opc = kAdminCreateIoCq;
    mk_cq.prp1 = platform::phys_to_dma(d.io_q.cq_dma.phys);
    mk_cq.cdw10 = 1u | ((io_depth - 1u) << 16);
    mk_cq.cdw11 = d.irq_wanted ? 3u : 1u; /* contiguous; interrupts on vector 0, as the admin CQ's */
    if (!submit_sync_cmd(d, d.admin_q, mk_cq, 1000000ULL) || ctrl_fatal()) return false;

    NvmeSqe mk_sq{};
    mk_sq.opc = kAdminCreateIoSq;
    mk_sq.prp1 = platform::phys_to_dma(d.io_q.sq_dma.phys);
    mk_sq.cdw10 = 1u | ((io_depth - 1u) << 16);
    mk_sq.cdw11 = 1u | (1u << 16);
    if (!submit_sync_cmd(d, d.admin_q, mk_sq, 1000000ULL) || ctrl_fatal()) return false;
    if (d.msix) (void)check_interrupt(d, ticket);
    if (ctrl_fatal()) return false;
    __atomic_store_n(&d.needs_reset, false, __ATOMIC_RELEASE);
    return true;
}

/* Offer the allocated host memory buffer (Set Features 0Dh). After a controller reset, MR tells
 * the controller that the same buffer returns with its contents intact. */
bool enable_host_memory(NvmeDriver &d, bool returning) noexcept {
    auto &h = d.hmb;
    if (!h.count) return false;
    NvmeSqe cmd{};
    cmd.opc = kAdminSetFeatures;
    cmd.cdw10 = hmb::kFeatureId;
    cmd.cdw11 = hmb::kEnable | (returning ? hmb::kReturn : 0u);
    cmd.cdw12 = static_cast<uint32_t>(h.bytes / hmb::kPageSize); /* HSIZE */
    const uint64_t list = platform::phys_to_dma(h.list.phys);
    cmd.cdw13 = static_cast<uint32_t>(list);
    cmd.cdw14 = static_cast<uint32_t>(list >> 32);
    cmd.cdw15 = h.count; /* HMDLEC */
    h.enabled = submit_sync_cmd(d, d.admin_q, cmd, 1000000ULL);
    return h.enabled;
}

/* Allocate up to the planned size in the largest chunks available, halving the chunk size when
 * contiguous memory runs short. Boot-arg malum_nvme_hmb_mb=<MiB> (0..256) changes the 64 MiB default
 * cap (0 = off); pi5_nvme_hmb_mb is honored as a fallback when malum_nvme_hmb_mb is absent.
 * Every chunk is rounded down to an exact multiple of HMMINDS (FACT-02).
 * The drive works without the buffer. False means that the controller no longer answers. */
bool setup_host_memory(NvmeDriver &d) noexcept {
    auto admin_uncertain = [&]() noexcept -> bool {
        return __atomic_load_n(&d.needs_reset, __ATOMIC_ACQUIRE) || (d.bar0.rd32(kRegCsts) & (1u << 1)) != 0u;
    };
    if (admin_uncertain()) return false;
    const auto &info = d.info;
    uint32_t cap_mb = static_cast<uint32_t>(hmb::kDefaultCapBytes >> 20);
    if (!kpi_PE_parse_boot_argn("malum_nvme_hmb_mb", &cap_mb, sizeof(cap_mb))) {
        (void)kpi_PE_parse_boot_argn(chip::kHmbBootArg, &cap_mb, sizeof(cap_mb));
    }
    if (cap_mb > 256u) cap_mb = 256u;
    const auto plan = hmb::plan(info.hmpre_pages, info.hmmin_pages, info.hmminds_pages, info.hmmaxd,
                                uint64_t(cap_mb) << 20);
    if (!plan.target) {
        if (info.hmpre_pages)
            klog(MALUM_NVME_LOG " HMB not offered (preferred %u pages, minimum %u, cap %u MiB)\n",
                 info.hmpre_pages, info.hmmin_pages, cap_mb);
        return !admin_uncertain();
    }
    auto &h = d.hmb;
    if (!h.list.alloc_combined(hmb::kPageSize, hmb::kPageSize)) return !admin_uncertain();
    auto *entries = h.list.as<volatile hmb::Entry>();
    for (uint64_t chunk = plan.largest; chunk >= plan.smallest; chunk /= 2u) {
        const uint64_t aligned_chunk = hmb::round_down_multiple(chunk, plan.smallest);
        if (aligned_chunk < plan.smallest) break;
        while (h.bytes < plan.target && h.count < plan.entries) {
            const uint64_t remaining = plan.target - h.bytes;
            const uint64_t size = hmb::round_down_multiple(
                remaining < aligned_chunk ? remaining : aligned_chunk, plan.smallest);
            if (size < plan.smallest) break;
            auto &region = h.chunks[h.count];
            if (!region.alloc(static_cast<size_t>(size), hmb::kPageSize)) break;
            entries[h.count].address = platform::phys_to_dma(region.phys);
            entries[h.count].pages = static_cast<uint32_t>(size / hmb::kPageSize);
            entries[h.count].reserved = 0u;
            h.bytes += size;
            ++h.count;
        }
        if (h.bytes >= plan.target || hmb::usable(h.bytes, plan)) break;
        for (uint32_t i = 0; i < h.count; ++i)
            h.chunks[i].release();
        h.count = 0u;
        h.bytes = 0ULL;
    }
    platform::dsb_st();
    if (!hmb::usable(h.bytes, plan)) {
        klog(MALUM_NVME_LOG " HMB unavailable (%llu of %llu MiB allocated)\n", h.bytes >> 20,
             plan.target >> 20);
        if (admin_uncertain()) return false;
        h.release();
        return true;
    }
    if (admin_uncertain()) return false;
    if (!enable_host_memory(d, false)) {
        klog(MALUM_NVME_LOG " HMB unavailable (%llu of %llu MiB allocated)\n", h.bytes >> 20,
             plan.target >> 20);
        /* Fail closed without releasing exposed HMB DMA on uncertain completion (timeout, CID mismatch,
         * CSTS.CFS, or all-ones); only a definitive CQE rejection proves the controller does not own HMB. */
        if (admin_uncertain()) return false;
        h.release();
        return true;
    }
    if (admin_uncertain()) {
        h.enabled = false;
        return false;
    }
    d.info.hmb_bytes = h.bytes;
    klog(MALUM_NVME_LOG " HMB enabled: %llu MiB in %u descriptors (preferred %llu MiB)\n", h.bytes >> 20,
         h.count, (uint64_t(info.hmpre_pages) * hmb::kPageSize) >> 20);
    return true;
}

/* FACT-06: Spec-probed APST disable (FID 0x0C) + PS0 pin (FID 0x02), strictly gated on APSTA[0] / NPSS > 0.
 * Non-fatal on definitive CQE rejection; fails closed on uncertain completion (needs_reset, CSTS.CFS, or all-ones). */
bool configure_power_management(NvmeDriver &d) noexcept {
    auto admin_uncertain = [&]() noexcept -> bool {
        return __atomic_load_n(&d.needs_reset, __ATOMIC_ACQUIRE) || (d.bar0.rd32(kRegCsts) & (1u << 1)) != 0u;
    };
    if (admin_uncertain()) return false;
    if (d.apst_keep_default) {
        d.apst_disabled = false;
        return true;
    }
    d.apst_disabled = false;
    if ((d.info.apsta & 1u) != 0u) {
        NvmeSqe apst{};
        apst.opc = kAdminSetFeatures;
        apst.cdw10 = kFeatApst;
        apst.cdw11 = 0u; /* APSTE = 0 */
        if (submit_sync_cmd(d, d.admin_q, apst, 1000000ULL)) {
            if (admin_uncertain()) return false;
            d.apst_disabled = true;
        } else if (admin_uncertain()) {
            return false;
        } else {
            klog(MALUM_NVME_LOG " APST disable (FID 0x0C) rejected by controller; continuing\n");
        }
    }
    if (d.info.npss > 0u) {
        if (admin_uncertain()) return false;
        NvmeSqe ps0{};
        ps0.opc = kAdminSetFeatures;
        ps0.cdw10 = kFeatPowerManagement;
        ps0.cdw11 = 0u; /* PS = 0, WH = 0 */
        if (!submit_sync_cmd(d, d.admin_q, ps0, 1000000ULL)) {
            if (admin_uncertain()) return false;
            klog(MALUM_NVME_LOG " PS0 pin (FID 0x02) rejected by controller; continuing\n");
        } else if (admin_uncertain()) {
            return false;
        }
    }
    return !admin_uncertain();
}

/* FACT-03: 3-stage non-fatal HMB reset recovery (MR=1 -> zero/clean + MR=0 -> HMB-off).
 * Safety invariant (AN): free HMB DMA buffers ONLY on definitive CQE rejection; uncertain completion
 * (needs_reset, CSTS.CFS, or all-ones) returns false so caller quarantines without freeing DMA. */
bool recover_host_memory_locked(NvmeDriver &d, bool returning = true) noexcept {
    auto admin_uncertain = [&]() noexcept -> bool {
        return __atomic_load_n(&d.needs_reset, __ATOMIC_ACQUIRE) || (d.bar0.rd32(kRegCsts) & (1u << 1)) != 0u;
    };
    if (admin_uncertain()) return false;
    if (!d.hmb.count) return true;
    if (returning) {
        if (enable_host_memory(d, true)) {
            if (admin_uncertain()) {
                d.hmb.enabled = false;
                return false;
            }
            return true;
        }
        if (admin_uncertain()) return false;
        klog(MALUM_NVME_LOG " HMB MR=1 rejected after reset; retrying fresh MR=0\n");
    }
    d.hmb.zero_and_clean();
    if (admin_uncertain()) return false;
    if (enable_host_memory(d, false)) {
        if (admin_uncertain()) {
            d.hmb.enabled = false;
            return false;
        }
        return true;
    }
    if (admin_uncertain()) return false;
    klog(MALUM_NVME_LOG " HMB MR=0 rejected after reset; releasing HMB and continuing online\n");
    d.hmb.release();
    d.info.hmb_bytes = 0ULL;
    return true;
}

/* Wakes every sleeping waiter whose command is done. The one that polls may be asleep until the interrupt while
 * another thread reaped its command, or reset the controller. */
void wake_done_locked(NvmeDriver &d) noexcept {
    for (uint32_t j = 0; j < kIoSlots; ++j) {
        if (__atomic_load_n(&d.io_sleeping[j], __ATOMIC_ACQUIRE) && d.io.done(static_cast<int>(j))) {
            __atomic_store_n(&d.io_sleeping[j], 0u, __ATOMIC_RELEASE);
            (void)kpi_thread_wakeup_prim(&d.io_sleeping[j], true, kThreadAwakened);
        }
    }
    g_irq.signal();
}

void reset_tail_pace_locked(NvmeDriver &d) noexcept {
    d.tail_pace.reset(d.tail_cfg.bg_credit_bytes);
    d.tail_oldest_fg_read_start_us = 0ULL;
    for (uint32_t s = 0u; s < kIoSlots; ++s)
        d.tail_slot_start_us[s] = 0ULL;
}

void wake_offline_waiters_locked(NvmeDriver &d) noexcept {
    (void)kpi_thread_wakeup_prim(&d.io_free_waiters, false, kThreadAwakened);
    (void)kpi_thread_wakeup_prim(&d.tail_fg_waiters, false, kThreadAwakened);
    (void)kpi_thread_wakeup_prim(&d.tail_bg_waiters, false, kThreadAwakened);
}

/* For a drive that is offline: takes its access to memory away and then ends every I/O command in flight with
 * kAborted, so that the callers get an error and can have their buffers back. If the drive can't be stopped it may
 * still write to those buffers. Then nothing ends, and await_io() and shutdown_notify() try again. */
bool stop_dma_and_end_io_locked(NvmeDriver &d) noexcept {
    /* The Pi's PCIe controller may still be handing the drive's last writes to memory. */
    constexpr uint64_t kDmaSettleUs = 10000ULL;
    const bool stopped = static_cast<bool>(stop_controller_dma(d));
    __atomic_store_n(&d.dma_stop_pending, !stopped, __ATOMIC_RELEASE);
    if (d.io.in_flight() == 0u) return stopped;
    __atomic_store_n(&d.dma_quarantined, true, __ATOMIC_RELEASE);
    if (!stopped) return false;
    (void)platform::wait_us_until(kDmaSettleUs, 1000u, []() noexcept { return false; });
    d.io.fail_issued();
    wake_done_locked(d);
    return true;
}

/* A reset that fails is tried again, up to three times and only in the first 5 s: a drive that is dead must not keep
 * everybody waiting much longer. Until one works no command in flight ends, so none counts as done.
 *
 * A drive that has restarted by itself doesn't get a second one. It may have lost writes from its cache that it had
 * confirmed, and nobody would notice. AQA tells: a controller reset keeps it, a restart makes it 0. */
bool nvme_recover_controller_locked(NvmeDriver &d) noexcept {
    constexpr uint32_t kTries = 3u;
    constexpr uint64_t kPauseUs = 100000ULL, kNoneAfterUs = 5000000ULL;
    const uint32_t reset_seq = __atomic_add_fetch(&d.resets, 1u, __ATOMIC_RELEASE);
    klog(MALUM_NVME_LOG " Controller timeout/CFS detected; executing reset recovery #%u\n", reset_seq);
    diag::reset_begins(d);
    /* A controller reset disables the host memory buffer and resets power state/APST. */
    auto reset = [](auto &drv, bool first) noexcept -> bool {
        if (!enable_controller_and_create_ioq(drv)) return false;
        bool done = false;
        if constexpr (requires {
                          drv.hmb.zero_and_clean();
                          drv.hmb.release();
                          drv.apst_keep_default;
                      }) {
            /* The reset before this one may have changed the buffer: not returned, but given as a new one */
            done = recover_host_memory_locked(drv, first) && configure_power_management(drv);
        } else {
            done = !drv.hmb.count || enable_host_memory(drv, first);
        }
        return done && !__atomic_load_n(&drv.needs_reset, __ATOMIC_ACQUIRE) &&
               (drv.bar0.rd32(kRegCsts) & (1u << 1)) == 0u;
    };
    const uint64_t start = now_usec();
    bool same_run = d.bar0.rd32(kRegAqa) == kAqaValue;
    bool ok = reset(d, true);
    for (uint32_t tries = 1u; !ok && same_run && tries < kTries; ++tries) {
        (void)platform::wait_us_until(kPauseUs, 1000u, []() noexcept { return false; });
        same_run = d.bar0.rd32(kRegAqa) == kAqaValue;
        if (!same_run || now_usec() - start >= kNoneAfterUs) break;
        klog(MALUM_NVME_LOG " The reset failed, trying again (%u of %u)\n", tries + 1u, kTries);
        ok = reset(d, false);
    }
    diag::reset_ends(d, ok);
    /* After a controller reset (CSTS.RDY == 0 in enable_controller_and_create_ioq) nothing in flight can touch
     * memory any more. Without one, the drive has to be stopped before its commands may end. */
    reset_tail_pace_locked(d);
    if (ok) {
        d.io.fail_issued();
        wake_done_locked(d);
        [](auto &drv) noexcept {
            if constexpr (requires { drv.reset_complete_gen; }) {
                (void)__atomic_add_fetch(&drv.reset_complete_gen, 1u, __ATOMIC_RELEASE);
            }
        }(d);
        return true;
    }
    __atomic_store_n(&d.online, false, __ATOMIC_RELEASE); /* first, so that no ended command is retried */
    d.info.online = false;
    const bool stopped = stop_dma_and_end_io_locked(d);
    klog(MALUM_NVME_LOG " Controller reset recovery failed; marking offline%s\n",
         stopped ? "" : " (the drive can't be stopped, holding its requests)");
    wake_offline_waiters_locked(d);
    return false;
}

/* ---- I/O commands, several in flight. The lock covers slot state, the SQ tail and the CQ head, never a
 * wait: each caller polls for its own commands and reaps every completion it finds, so the I/O path needs
 * no interrupt and the drive sees up to kIoSlots commands at once. With malum_nvme_irq=1 the caller that polls
 * sleeps until the drive's interrupt instead. The interrupt only wakes it: all else is the same. ---- */

void reap_io_locked(NvmeDriver &d) noexcept {
    QueuePair &q = d.io_q;
    uint32_t strays = 0u;
    const uint32_t n = [&](auto &drv) noexcept -> uint32_t {
        if constexpr (requires { drv.fast_barriers_enabled; }) {
            if (drv.fast_barriers_enabled) {
                return slots::reap_fast(
                    q.cq_dma.as<volatile NvmeCqe>(), q.depth, q.cq_head, q.cq_phase, drv.io, strays,
                    [] { ::malum::nvme::frontier::cqe_batch_load_barrier(); }, [] { platform::dsb_ld(); });
            }
        }
        return slots::reap(q.cq_dma.as<volatile NvmeCqe>(), q.depth, q.cq_head, q.cq_phase, drv.io, strays,
                           [] { platform::dsb_ld(); });
    }(d);
    if (strays) {
        (void)__atomic_add_fetch(&d.io_errors, strays, __ATOMIC_RELAXED);
        diag::note("answers to commands that nobody sent, number", strays, 0ULL);
        __atomic_store_n(&d.needs_reset, true, __ATOMIC_RELEASE);
    }
    if (n) {
        q.cq_hint.store_release(q.cq_head, q.cq_phase != 0u);
        ring_cq_doorbell(d, q);
        if (n > strays) __atomic_store_n(&d.io_progress_us, now_usec(), __ATOMIC_RELAXED);
        wake_done_locked(d);
    }
}

/* The next CQE looks posted. Without the lock this is only a hint. */
bool cqe_posted(const NvmeDriver &d) noexcept {
    const QueuePair &q = d.io_q;
    const ::malum::nvme::frontier::CqHeadPhase hp = q.cq_hint.load_acquire();
    const bool fast_barriers = [](const auto &drv) noexcept -> bool {
        if constexpr (requires { drv.fast_barriers_enabled; }) return drv.fast_barriers_enabled;
        return false;
    }(d);
    if (!fast_barriers) platform::dsb_ld();
    return (__atomic_load_n(&q.cq_dma.as<volatile NvmeCqe>()[hp.head].status, __ATOMIC_ACQUIRE) & 1u) ==
           (hp.phase ? 1u : 0u);
}

void poll_io(NvmeDriver &d) noexcept {
    if (!cqe_posted(d)) return;
    platform::ScopedIoLock guard(d.lock);
    reap_io_locked(d);
}

inline void pause_io() noexcept {
    for (int i = 0; i < 32; ++i)
        __asm__ volatile("yield" ::: "memory");
}

tail::State tail_state_locked(const NvmeDriver &d, uint64_t now) noexcept {
    const uint32_t owned = d.tail_fg_in_flight + d.tail_bg_in_flight;
    tail::State st{};
    st.now_us = now;
    st.last_fg_read_us = d.tail_last_fg_read_us;
    const uint64_t wr_oldest =
        d.tail_pace.bg_write_wait_head ? d.tail_pace.bg_write_wait_head->wait_start_us : 0ULL;
    const uint64_t other_oldest =
        d.tail_pace.bg_other_wait_head ? d.tail_pace.bg_other_wait_head->wait_start_us : 0ULL;
    st.oldest_bg_write_wait_us =
        (wr_oldest != 0ULL) ? wr_oldest
                            : ((d.tail_bg_waiters > d.tail_bg_other_waiters && d.tail_bg_other_waiters == 0u)
                                   ? d.tail_oldest_bg_wait_us
                                   : 0ULL);
    st.oldest_bg_wait_us = (wr_oldest != 0ULL || other_oldest != 0ULL)
                               ? tail::min_nonzero_u64(wr_oldest, other_oldest)
                               : d.tail_oldest_bg_wait_us;
    if (d.tail_fg_reads_in_flight > 0u && d.tail_oldest_fg_read_start_us != 0ULL &&
        now > d.tail_oldest_fg_read_start_us) {
        st.fg_oldest_age_us = now - d.tail_oldest_fg_read_start_us;
    }
    st.bg_debt_until_us = d.tail_pace.bg_debt_until_us;
    const uint32_t max_slots = d.tail_cfg.hw_slots ? d.tail_cfg.hw_slots : kIoSlots;
    st.free_slots = owned < max_slots ? (max_slots - owned) : 0u;
    st.fg_reads_in_flight = d.tail_fg_reads_in_flight;
    st.fg_in_flight = d.tail_fg_in_flight;
    st.bg_in_flight = d.tail_bg_in_flight;
    st.bg_writes_in_flight = d.tail_bg_writes_in_flight;
    st.fg_waiters = d.tail_fg_waiters;
    st.fg_read_waiters = d.tail_fg_read_waiters;
    st.bg_waiters = d.tail_bg_waiters;
    st.bg_other_waiters = d.tail_bg_other_waiters;
    st.congested = tail::is_congested(d.tail_cfg, st, d.tail_pace);
    return st;
}

void tail_limits(NvmeDriver &d, bool is_write, uint32_t hw_window, uint32_t &max_blks_out,
                 uint32_t &win_out) noexcept {
    const uint32_t hw_max = d.info.max_transfer_bytes / d.info.sector_bytes;
    if (!d.tail_cfg.enabled()) {
        max_blks_out = hw_max;
        win_out = hw_window;
        return;
    }
    platform::ScopedIoLock guard(d.lock);
    const uint64_t now = now_usec();
    const tail::State st = tail_state_locked(d, now);
    max_blks_out = tail::effective_cmd_max_blocks(d.tail_cfg, st, is_write, d.info.sector_bytes,
                                                  d.info.max_transfer_bytes);
    win_out = tail::effective_window(d.tail_cfg, st, is_write, hw_window);
}

int try_acquire_slot_locked(NvmeDriver &d, tail::SlotClass cls, bool is_bg_write, uint64_t wait_start_us,
                            uint64_t now, bool *fg_active_out = nullptr,
                            bool *congested_out = nullptr) noexcept {
    if (!d.online) return -2;
    const bool bg_wr = is_bg_write || tail::is_bg_write_class(cls);
    const tail::State st = tail_state_locked(d, now);
    bool promoted = false;
    bool throttled = false;
    bool paced = false;
    if (!tail::can_admit(d.tail_cfg, st, cls, bg_wr, wait_start_us, &promoted, &throttled, &paced)) {
        if (throttled) __atomic_add_fetch(&d.tail_bg_throttled, 1ULL, __ATOMIC_RELAXED);
        if (paced) __atomic_add_fetch(&d.tail_bg_paced, 1ULL, __ATOMIC_RELAXED);
        return -1;
    }
    const int i = d.io.try_acquire();
    if (i < 0) return -1;
    const tail::SlotClass stored_cls = (!tail::is_fg_priority(cls) && bg_wr) ? tail::SlotClass::BgWrite : cls;
    d.tail_slot_class[i] = static_cast<uint8_t>(stored_cls);
    d.tail_slot_start_us[i] = 0ULL;
    const bool fg_active = tail::fg_read_active(d.tail_cfg, st);
    if (tail::is_fg_priority(stored_cls)) {
        ++d.tail_fg_in_flight;
        if (tail::is_fg_read_signal(stored_cls)) {
            ++d.tail_fg_reads_in_flight;
            if (now > d.tail_last_fg_read_us) d.tail_last_fg_read_us = now;
            if (d.tail_cfg.pace_enabled()) {
                const uint64_t slot_ts = (now != 0ULL) ? now : 1ULL;
                d.tail_slot_start_us[i] = slot_ts;
                if (d.tail_oldest_fg_read_start_us == 0ULL || slot_ts < d.tail_oldest_fg_read_start_us)
                    d.tail_oldest_fg_read_start_us = slot_ts;
            }
            __atomic_add_fetch(&d.tail_fg_read_signals, 1ULL, __ATOMIC_RELAXED);
        } else if (d.tail_cfg.pace_enabled()) {
            tail::on_flush_or_fua(d.tail_cfg, d.tail_pace, now, fg_active);
        }
    } else {
        ++d.tail_bg_in_flight;
        if (tail::is_bg_write_class(stored_cls)) ++d.tail_bg_writes_in_flight;
        if (promoted) __atomic_add_fetch(&d.tail_bg_promoted, 1ULL, __ATOMIC_RELAXED);
        /* Recompute oldest_bg_wait_us from still-sleeping intrusive waiter lists when active so
         * admitting the oldest waiter immediately exposes the next-oldest waiter's exact timestamp. */
        if (d.tail_pace.bg_write_wait_head || d.tail_pace.bg_other_wait_head) {
            d.tail_oldest_bg_wait_us = tail::min_nonzero_u64(
                d.tail_pace.bg_write_wait_head ? d.tail_pace.bg_write_wait_head->wait_start_us : 0ULL,
                d.tail_pace.bg_other_wait_head ? d.tail_pace.bg_other_wait_head->wait_start_us : 0ULL);
        } else if (d.tail_bg_waiters == 0u ||
                   (wait_start_us != 0ULL && wait_start_us <= d.tail_oldest_bg_wait_us)) {
            d.tail_oldest_bg_wait_us = 0ULL;
        }
    }
    if (fg_active_out) *fg_active_out = fg_active;
    if (congested_out) *congested_out = st.congested;
    return i;
}

/* A free slot; -1 if none is free (or bulk throttled under FG), -2 once the drive is offline. */
int try_acquire_slot(NvmeDriver &d, tail::SlotClass cls = tail::SlotClass::Bulk, bool is_bg_write = false,
                     bool *fg_active_out = nullptr, bool *congested_out = nullptr) noexcept {
    if (!d.tail_cfg.enabled()) {
        if (fg_active_out) *fg_active_out = false;
        if (congested_out) *congested_out = false;
        platform::ScopedIoLock guard(d.lock);
        if (!d.online) return -2;
        return d.io.try_acquire();
    }
    platform::ScopedIoLock guard(d.lock);
    const uint64_t now = now_usec();
    return try_acquire_slot_locked(d, cls, is_bg_write, 0ULL, now, fg_active_out, congested_out);
}

/* Called with the lock held; drops it and sleeps on chan for at most 1 ms, so a missed wakeup costs no more.
 * The wait is queued before the lock is dropped, so a wakeup sent under the lock is never lost, and the
 * woken thread doesn't take the lock again, as IOLockSleep would. */
void unlock_and_sleep(NvmeDriver &d, void *chan, uint64_t sleep_us = 1000ULL) noexcept {
    if (sleep_us == 0ULL) sleep_us = 1ULL;
    if (sleep_us > 100000ULL) sleep_us = 100000ULL;
    uint64_t now_abs = 0ULL, delta_abs = 0ULL;
    kpi_clock_get_uptime(&now_abs);
    kpi_nanoseconds_to_absolutetime(sleep_us * 1000ULL, &delta_abs);
    const int w = kpi_assert_wait_deadline(chan, kThreadUnint, tail::sat_add_u64(now_abs, delta_abs));
    kpi_IOLockUnlock(d.lock);
    if (w == kThreadWaiting) (void)kpi_thread_block(nullptr);
}

/* Only for a caller that holds no other slot, so the ones it waits for are released by others. */
int acquire_slot(NvmeDriver &d, tail::SlotClass cls = tail::SlotClass::Bulk, bool is_bg_write = false,
                 bool *fg_active_out = nullptr, bool *congested_out = nullptr) noexcept {
    if (!d.tail_cfg.enabled()) {
        if (fg_active_out) *fg_active_out = false;
        if (congested_out) *congested_out = false;
        for (;;) {
            kpi_IOLockLock(d.lock);
            if (!d.online) {
                kpi_IOLockUnlock(d.lock);
                return -1;
            }
            const int i = d.io.try_acquire();
            if (i >= 0) {
                kpi_IOLockUnlock(d.lock);
                return i;
            }
            __atomic_add_fetch(&d.io_free_waiters, 1u, __ATOMIC_RELAXED);
            unlock_and_sleep(d, &d.io_free_waiters);
            __atomic_sub_fetch(&d.io_free_waiters, 1u, __ATOMIC_RELAXED);
        }
    }
    uint64_t wait_start_us = 0ULL;
    bool waiting = false;
    bool kicked_older = false;
    tail::BgWaitNode wait_node{};
    const bool fg_pri = tail::is_fg_priority(cls);
    const bool fg_rd = tail::is_fg_read_signal(cls);
    const bool bg_wr = !fg_pri && (is_bg_write || tail::is_bg_write_class(cls));
    for (;;) {
        kpi_IOLockLock(d.lock);
        const uint64_t now = now_usec();
        if (waiting) {
            if (fg_pri) {
                if (d.tail_fg_waiters > 0u) --d.tail_fg_waiters;
                if (fg_rd && d.tail_fg_read_waiters > 0u) --d.tail_fg_read_waiters;
            } else {
                if (d.tail_bg_waiters > 0u) --d.tail_bg_waiters;
                if (bg_wr) {
                    tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &wait_node);
                } else {
                    if (d.tail_bg_other_waiters > 0u) --d.tail_bg_other_waiters;
                    tail::bg_wait_remove(d.tail_pace.bg_other_wait_head, &wait_node);
                }
                d.tail_oldest_bg_wait_us = tail::min_nonzero_u64(
                    d.tail_pace.bg_write_wait_head ? d.tail_pace.bg_write_wait_head->wait_start_us : 0ULL,
                    d.tail_pace.bg_other_wait_head ? d.tail_pace.bg_other_wait_head->wait_start_us : 0ULL);
            }
            waiting = false;
        }
        if (!d.online) {
            kpi_IOLockUnlock(d.lock);
            return -1;
        }
        const int i =
            try_acquire_slot_locked(d, cls, bg_wr, wait_start_us, now, fg_active_out, congested_out);
        if (i >= 0) {
            kpi_IOLockUnlock(d.lock);
            return i;
        }
        const bool first_wait = (wait_start_us == 0ULL);
        if (first_wait) wait_start_us = (now != 0ULL) ? now : 1ULL;
        if (fg_pri) {
            ++d.tail_fg_waiters;
            if (fg_rd) ++d.tail_fg_read_waiters;
            waiting = true;
            unlock_and_sleep(d, &d.tail_fg_waiters);
        } else {
            if (!kicked_older && bg_wr && d.tail_bg_waiters > d.tail_bg_other_waiters) {
                const uint32_t bg_cap = d.tail_cfg.bg_fg_window < 1u ? 1u : d.tail_cfg.bg_fg_window;
                const tail::State st_yield = tail_state_locked(d, now);
                if (d.tail_bg_writes_in_flight < bg_cap &&
                    tail::has_older_bg_write_waiter(d.tail_cfg, st_yield,
                                                    first_wait ? 0ULL : wait_start_us)) {
                    (void)kpi_thread_wakeup_prim(&d.tail_bg_waiters, false, kThreadAwakened);
                    kicked_older = true;
                }
            }
            wait_node.wait_start_us = wait_start_us;
            if (bg_wr) {
                tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &wait_node);
            } else {
                tail::bg_wait_insert(d.tail_pace.bg_other_wait_head, &wait_node);
                ++d.tail_bg_other_waiters;
            }
            ++d.tail_bg_waiters;
            d.tail_oldest_bg_wait_us = tail::min_nonzero_u64(
                d.tail_pace.bg_write_wait_head ? d.tail_pace.bg_write_wait_head->wait_start_us : 0ULL,
                d.tail_pace.bg_other_wait_head ? d.tail_pace.bg_other_wait_head->wait_start_us : 0ULL);
            waiting = true;
            const uint64_t sleep_us =
                (bg_wr && d.tail_cfg.pace_enabled())
                    ? tail::bg_sleep_us(d.tail_cfg, tail_state_locked(d, now), wait_start_us)
                    : tail::kDefaultWaitSleepUs;
            unlock_and_sleep(d, &d.tail_bg_waiters, sleep_us);
        }
    }
}

void release_slot(NvmeDriver &d, int i, uint32_t completed_bytes = 0u) noexcept {
    if (!d.tail_cfg.enabled()) {
        platform::ScopedIoLock guard(d.lock);
        d.io.release(i);
        if (__atomic_load_n(&d.io_free_waiters, __ATOMIC_RELAXED))
            (void)kpi_thread_wakeup_prim(&d.io_free_waiters, true, kThreadAwakened);
        return;
    }
    platform::ScopedIoLock guard(d.lock);
    const uint64_t now = now_usec();
    const auto cls = static_cast<tail::SlotClass>(d.tail_slot_class[i]);
    const uint64_t slot_start_us = d.tail_slot_start_us[i];
    d.tail_slot_start_us[i] = 0ULL;
    if (tail::is_fg_priority(cls)) {
        if (d.tail_fg_in_flight > 0u) --d.tail_fg_in_flight;
        if (tail::is_fg_read_signal(cls)) {
            if (d.tail_fg_reads_in_flight > 0u) --d.tail_fg_reads_in_flight;
            if (now > d.tail_last_fg_read_us) d.tail_last_fg_read_us = now;
            if (d.tail_cfg.pace_enabled()) {
                if (slot_start_us != 0ULL) {
                    const uint64_t lat_us = (now >= slot_start_us) ? (now - slot_start_us) : 0ULL;
                    tail::on_fg_read_complete(d.tail_cfg, d.tail_pace, lat_us, now);
                }
                if (d.tail_fg_reads_in_flight == 0u) {
                    d.tail_oldest_fg_read_start_us = 0ULL;
                } else if (slot_start_us == d.tail_oldest_fg_read_start_us) {
                    uint64_t oldest = 0ULL;
                    for (uint32_t s = 0u; s < kIoSlots; ++s) {
                        const uint64_t ts = d.tail_slot_start_us[s];
                        if (ts != 0ULL && (oldest == 0ULL || ts < oldest)) oldest = ts;
                    }
                    d.tail_oldest_fg_read_start_us = oldest;
                }
            }
        }
    } else {
        if (d.tail_bg_in_flight > 0u) --d.tail_bg_in_flight;
        if (tail::is_bg_write_class(cls)) {
            if (d.tail_bg_writes_in_flight > 0u) --d.tail_bg_writes_in_flight;
            if (d.tail_cfg.pace_enabled()) {
                const tail::State st_now = tail_state_locked(d, now);
                tail::on_bg_write_complete(d.tail_cfg, d.tail_pace, completed_bytes, now,
                                           tail::fg_read_active(d.tail_cfg, st_now));
            }
        }
    }
    d.tail_slot_class[i] = static_cast<uint8_t>(tail::SlotClass::Bulk);
    d.io.release(i);
    const tail::State st = tail_state_locked(d, now);
    const tail::WakeTarget target = tail::choose_wake_target(d.tail_cfg, st);
    if (target == tail::WakeTarget::ForegroundOne) {
        (void)kpi_thread_wakeup_prim(&d.tail_fg_waiters, true, kThreadAwakened);
    } else if (target == tail::WakeTarget::BulkOne) {
        (void)kpi_thread_wakeup_prim(&d.tail_bg_waiters, true, kThreadAwakened);
    } else if (target == tail::WakeTarget::BulkAll) {
        (void)kpi_thread_wakeup_prim(&d.tail_bg_waiters, false, kThreadAwakened);
    }
}

/* The page slot i owns, for its PRP list or DSM ranges. */
inline volatile uint64_t *slot_page(NvmeDriver &d, int i) noexcept {
    return reinterpret_cast<volatile uint64_t *>(d.slot_pages.uncached_va +
                                                 static_cast<uintptr_t>(i) * kPrpPageSize);
}
inline uint64_t slot_page_dma(const NvmeDriver &d, int i) noexcept {
    return platform::phys_to_dma(d.slot_pages.phys + static_cast<uint64_t>(i) * kPrpPageSize);
}

bool issue_io(NvmeDriver &d, int i, NvmeSqe cmd) noexcept {
    if constexpr (chip::kReadOnly) {
        if (!g_may_write && !read_only::may_run(false, cmd.opc, cmd.cdw10)) return false;
    }
    platform::ScopedIoLock guard(d.lock);
    /* The drive can have gone offline since the caller got its slot, with needs_reset still set. Another reset
     * would only keep every other request waiting, or undo the shutdown notification. */
    if (!driver_online(d) ||
        (__atomic_load_n(&d.needs_reset, __ATOMIC_ACQUIRE) && !nvme_recover_controller_locked(d)))
        return false;
    QueuePair &q = d.io_q;
    if (d.io.in_flight() == 0u) __atomic_store_n(&d.io_progress_us, now_usec(), __ATOMIC_RELAXED);
    cmd.cid = d.io.issue(i);
    mem_copy(const_cast<NvmeSqe *>(&q.sq_dma.as<volatile NvmeSqe>()[q.sq_tail]), &cmd, sizeof(NvmeSqe));
    platform::dsb_st();
    q.sq_tail = static_cast<uint16_t>((q.sq_tail + 1u) % q.depth);
    ring_sq_doorbell(d, q);
    return true;
}

/* Waits for slot i's command; true if it succeeded. It times out only after timeout_us with no I/O completion
 * at all, so time spent queued behind other commands doesn't count, or after kIoMaxWaitUs in total. A timeout
 * resets the controller, which ends every command in flight with kAborted. */
inline constexpr uint64_t kIoMaxWaitUs = 30000000ULL;

bool stalled(const NvmeDriver &d, uint64_t start, uint64_t timeout_us) noexcept {
    const uint64_t now = now_usec();
    if (now > start && now - start >= kIoMaxWaitUs) return true;
    const uint64_t progress = __atomic_load_n(&d.io_progress_us, __ATOMIC_RELAXED);
    const uint64_t since = progress > start ? progress : start;
    if (since >= now) return false; /* another waiter reaped after this one read the clock */
    return now - since >= timeout_us;
}

/* The caller that polls waits here before it looks at the CQ again. A small read takes about as long as the spin
 * and a wake-up, so it still polls that long. A lost interrupt costs one nap. */
inline constexpr DeviceInterrupt::Limits kPollerWait = {20u, 10000u, 10000u};

void await_cqe(NvmeDriver &d, int i, uint32_t spin_us = kPollerWait.spin_us, bool *measured_out = nullptr,
               bool *slept_out = nullptr, uint64_t *elapsed_out = nullptr) noexcept {
    if (!g_irq.enabled()) {
        if (measured_out) *measured_out = false;
        return pause_io();
    }
    const bool measure = measured_out != nullptr && slept_out != nullptr && elapsed_out != nullptr;
    const DeviceInterrupt::Limits limits = {spin_us, kPollerWait.nap_us, kPollerWait.total_us};
    const uint64_t t0 = measure ? now_usec() : 0ULL;
    const uint64_t sleeps_before = measure ? g_irq.stats().sleeps : 0ULL;
    (void)g_irq.until(
        limits, [&]() noexcept { return cqe_posted(d) || d.io.done(i); }, []() noexcept {}, []() noexcept {});
    if (measure) {
        const uint64_t now = now_usec();
        *slept_out = g_irq.stats().sleeps != sleeps_before;
        *elapsed_out = now >= t0 ? (now - t0) : 0ULL;
        *measured_out = true;
    }
}

bool await_io(NvmeDriver &d, int i, uint64_t timeout_us, uint64_t lowqd_read_bytes = 0ULL) noexcept {
    const uint64_t start = now_usec();
    bool polling = false; /* this thread is the one that polls the CQ */
    bool used_lowqd_spin = false;
    bool next_lowqd_eligible = false;
    uint32_t next_spin_us = kPollerWait.spin_us;
    bool pending_outcome = false;
    uint32_t pending_spin_us = kPollerWait.spin_us;
    bool pending_slept = false;
    uint64_t pending_elapsed_us = 0ULL;
    while (!d.io.done(i)) {
        if (!driver_online(d)) {
            pending_outcome = false;
            next_lowqd_eligible = false;
            next_spin_us = kPollerWait.spin_us;
            kpi_IOLockLock(d.lock);
            reap_io_locked(d);
            if (d.io.done(i)) {
                kpi_IOLockUnlock(d.lock);
                break;
            }
            const bool quarantined = __atomic_load_n(&d.dma_quarantined, __ATOMIC_ACQUIRE);
            __atomic_store_n(&d.io_sleeping[i], 1u, __ATOMIC_RELEASE);
            unlock_and_sleep(d, &d.io_sleeping[i], quarantined ? 10000ULL : 1000ULL);
            __atomic_store_n(&d.io_sleeping[i], 0u, __ATOMIC_RELEASE);
            if (d.io.done(i)) break;
            if (__atomic_load_n(&d.dma_stop_pending, __ATOMIC_ACQUIRE) &&
                now_usec() >= __atomic_load_n(&d.dma_stop_next_us, __ATOMIC_RELAXED)) {
                platform::ScopedIoLock guard(d.lock);
                reap_io_locked(d);
                if (d.io.done(i)) break;
                const uint64_t now = now_usec();
                if (__atomic_load_n(&d.dma_stop_pending, __ATOMIC_ACQUIRE) &&
                    now >= __atomic_load_n(&d.dma_stop_next_us, __ATOMIC_RELAXED)) {
                    if (!stop_dma_and_end_io_locked(d))
                        __atomic_store_n(&d.dma_stop_next_us, now + 10000ULL, __ATOMIC_RELAXED);
                }
            }
            continue;
        }
        if (polling) {
            poll_io(d);
            if (pending_outcome) {
                pending_outcome = false;
                if (d.io.done(i))
                    d.lowqd_spin.record_outcome(pending_spin_us, pending_slept, pending_elapsed_us);
            }
            if (d.io.done(i)) break;
        } else {
            kpi_IOLockLock(d.lock);
            reap_io_locked(d);
            if (d.io.done(i)) {
                kpi_IOLockUnlock(d.lock);
                break;
            }
            if (d.io_pollers < d.io_poller_max) {
                ++d.io_pollers;
                polling = true;
                if (d.io_poller_max == 1u && lowqd_read_bytes != 0ULL && !used_lowqd_spin &&
                    d.lowqd_spin.eligible(true, lowqd_read_bytes, d.io.in_flight(), d.io_pollers,
                                          __atomic_load_n(&d.io_free_waiters, __ATOMIC_RELAXED))) {
                    next_spin_us = d.lowqd_spin.spin_budget_us_eligible();
                    next_lowqd_eligible = true;
                }
                kpi_IOLockUnlock(d.lock);
            } else {
                __atomic_store_n(&d.io_sleeping[i], 1u, __ATOMIC_RELEASE);
                unlock_and_sleep(d, &d.io_sleeping[i]);
                __atomic_store_n(&d.io_sleeping[i], 0u, __ATOMIC_RELEASE);
                if (d.io.done(i)) break;
            }
        }
        if (stalled(d, start, timeout_us)) {
            platform::ScopedIoLock guard(d.lock);
            reap_io_locked(d);
            if (d.io.done(i)) break;
            if (!driver_online(d)) {
                /* Offline or shutdown in progress: do not reset the controller and do not fail/release
                 * in-flight buffers while DMA may still be active. */
                continue;
            }
            if (!stalled(d, start, timeout_us)) continue; /* another waiter reaped some just now */
            (void)__atomic_add_fetch(&d.io_errors, 1ULL, __ATOMIC_RELAXED);
            diag::note("no answer to the I/O command with ID", d.io.slots[i].cid, now_usec() - start);
            klog(MALUM_NVME_LOG " I/O command 0x%x timed out\n", d.io.slots[i].cid);
            (void)nvme_recover_controller_locked(d);
            d.lowqd_spin.reset_runtime();
            pending_outcome = false;
            next_lowqd_eligible = false;
            next_spin_us = kPollerWait.spin_us;
            if (d.io.done(i)) break;
            continue;
        }
        if (polling) {
            const uint32_t spin_us = next_spin_us;
            const bool eligible = next_lowqd_eligible;
            next_spin_us = kPollerWait.spin_us;
            next_lowqd_eligible = false;
            if (eligible) {
                used_lowqd_spin = true;
                pending_spin_us = spin_us;
                await_cqe(d, i, spin_us, &pending_outcome, &pending_slept, &pending_elapsed_us);
            } else {
                await_cqe(d, i, spin_us);
            }
        }
    }
    if (polling) { /* hand the CQ to a waiter whose command is still in flight */
        platform::ScopedIoLock guard(d.lock);
        --d.io_pollers;
        for (uint32_t j = 0; j < kIoSlots; ++j) {
            if (__atomic_load_n(&d.io_sleeping[j], __ATOMIC_ACQUIRE) && !d.io.done(static_cast<int>(j))) {
                (void)kpi_thread_wakeup_prim(&d.io_sleeping[j], true, kThreadAwakened);
                break;
            }
        }
    }
    const uint16_t st = d.io.slots[i].status;
    if (st != 0u && st != slots::kAborted) {
        (void)__atomic_add_fetch(&d.io_errors, 1ULL, __ATOMIC_RELAXED);
        if ((d.bar0.rd32(kRegCsts) & (1u << 1)) != 0u) {
            diag::note("I/O error with CSTS.CFS set, status", st, 0ULL);
            __atomic_store_n(&d.needs_reset, true, __ATOMIC_RELEASE); /* CFS */
        }
    }
    return st == 0u;
}

/* A controller reset ended slot i's command before it completed. */
inline bool aborted(const NvmeDriver &d, int i) noexcept {
    return d.io.slots[i].status == slots::kAborted;
}

/* One command without data in its own slot: flush, or DSM with ranges written by fill(page). Both are
 * idempotent, so one a reset aborted is issued once more. */
template <typename Fill>
bool run_io(NvmeDriver &d, NvmeSqe cmd, uint64_t timeout_us, Fill &&fill,
            tail::SlotClass cls = tail::SlotClass::Bulk, bool retry_on_abort = true) noexcept {
    const int i = acquire_slot(d, cls, false);
    if (i < 0) return false;
    fill(slot_page(d, i), slot_page_dma(d, i), cmd);
    bool ok = issue_io(d, i, cmd) && await_io(d, i, timeout_us);
    if (!ok && retry_on_abort && aborted(d, i) && driver_online(d))
        ok = issue_io(d, i, cmd) && await_io(d, i, timeout_us);
    release_slot(d, i);
    return ok;
}

/* Waits until no I/O command is in flight, as before a shutdown notification. */
void drain_io(NvmeDriver &d, uint64_t timeout_us) noexcept {
    const uint64_t start = now_usec();
    for (;;) {
        {
            platform::ScopedIoLock guard(d.lock);
            reap_io_locked(d);
            if (d.io.in_flight() == 0u || now_usec() - start >= timeout_us) return;
        }
        pause_io();
    }
}

bool submit_admin_cmd_locked(NvmeDriver &d, const NvmeSqe &cmd, uint64_t timeout_us,
                             uint32_t *dw0_out = nullptr) noexcept {
    if (!driver_online(d)) return false;
    if (__atomic_load_n(&d.needs_reset, __ATOMIC_ACQUIRE) && !nvme_recover_controller_locked(d)) return false;
    const bool ok = submit_sync_cmd(d, d.admin_q, cmd, timeout_us, dw0_out);
    if (__atomic_load_n(&d.needs_reset, __ATOMIC_ACQUIRE) || (d.bar0.rd32(kRegCsts) & (1u << 1)) != 0u) {
        __atomic_store_n(&d.needs_reset, true, __ATOMIC_RELEASE);
        (void)nvme_recover_controller_locked(d);
        return false;
    }
    return ok;
}

bool nvme_identify_and_smart(NvmeDriver &d) noexcept {
    auto admin_uncertain = [&]() noexcept -> bool {
        return __atomic_load_n(&d.needs_reset, __ATOMIC_ACQUIRE) || (d.bar0.rd32(kRegCsts) & (1u << 1)) != 0u;
    };
    if (admin_uncertain()) return false;
    NvmeSqe id_ctrl{};
    id_ctrl.opc = kAdminIdentify;
    id_ctrl.prp1 = platform::phys_to_dma(d.scratch_dma.phys);
    id_ctrl.cdw10 = 1u;
    if (!submit_sync_cmd(d, d.admin_q, id_ctrl, 2000000ULL) || admin_uncertain()) return false;

    smart::snapshot(d.controller_id, d.scratch_dma.as<const volatile uint8_t>());
    const auto *ctrl = d.controller_id;
    trim_ascii(d.info.serial, ctrl + 4u, 20u);
    if constexpr (chip::kReadOnly) {
        g_may_write = chip::may_write(d.info.serial);
    }
    trim_ascii(d.info.model, ctrl + 24u, 40u);
    trim_ascii(d.info.firmware, ctrl + 64u, 8u);
    const uint8_t mdts = ctrl[77u];
    d.info.npss = ctrl[263u];
    d.info.apsta = ctrl[265u];
    d.info.hmpre_pages = read_le32(ctrl + 272u);
    d.info.hmmin_pages = read_le32(ctrl + 276u);
    d.info.hmminds_pages = read_le32(ctrl + 332u);
    d.info.hmmaxd = read_le16(ctrl + 336u);
    const uint16_t oncs = read_le16(ctrl + 520u);
    const uint8_t vwc = ctrl[525u];
    d.info.supports_trim = (!chip::kReadOnly || g_may_write) && (oncs & (1u << 2)) != 0u;
    d.info.supports_vwc = (vwc & 1u) != 0u;

    NvmeSqe id_ns{};
    id_ns.opc = kAdminIdentify;
    id_ns.nsid = 1u;
    id_ns.prp1 = platform::phys_to_dma(d.scratch_dma.phys);
    id_ns.cdw10 = 0u;
    if (!submit_sync_cmd(d, d.admin_q, id_ns, 2000000ULL) || admin_uncertain()) return false;

    smart::snapshot(d.namespace_id, d.scratch_dma.as<const volatile uint8_t>());
    const auto *ns = d.namespace_id;
    d.info.total_blocks = read_le64(ns + 0u);
    const uint8_t flbas = ns[26u] & 0x0Fu;
    const uint32_t lbaf = read_le32(ns + 128u + static_cast<size_t>(flbas) * 4u);
    const uint8_t lbads = static_cast<uint8_t>((lbaf >> 16) & 0xFFu);
    if (lbads < 9u || lbads > 16u || d.info.total_blocks == 0ULL) return false;
    d.info.sector_bytes = 1u << lbads;

    /* FACT-04: MDTS == 0 means unlimited -> clamp to bounded host/PRP/NLB ceiling. */
    const uint32_t host_cap_kb = (d.mdts_cap_kb >= kMinMdtsCapKb && d.mdts_cap_kb <= kMaxMdtsCapKb)
                                     ? d.mdts_cap_kb
                                     : kDefaultMdtsCapKb;
    const uint64_t host_cap = static_cast<uint64_t>(host_cap_kb) * 1024ULL;
    const uint64_t prp_cap = static_cast<uint64_t>(kMaxPrpListEntries) * kPrpPageSize;
    const uint64_t nlb_cap = 65536ULL * d.info.sector_bytes;
    uint64_t eff_mdts = host_cap < prp_cap ? host_cap : prp_cap;
    if (nlb_cap < eff_mdts) eff_mdts = nlb_cap;
    if (mdts > 0u && mdts < 12u) {
        const uint64_t drive_mdts = static_cast<uint64_t>(kPrpPageSize) << mdts;
        if (drive_mdts < eff_mdts) eff_mdts = drive_mdts;
    }
    if (eff_mdts < d.info.sector_bytes) eff_mdts = d.info.sector_bytes;
    d.info.max_transfer_bytes = static_cast<uint32_t>(eff_mdts);

    NvmeSqe smart_cmd{};
    smart_cmd.opc = kAdminGetLogPage;
    smart_cmd.nsid = 0xFFFFFFFFu;
    smart_cmd.prp1 = platform::phys_to_dma(d.scratch_dma.phys);
    smart_cmd.cdw10 = 0x02u | (127u << 16);
    if (submit_sync_cmd(d, d.admin_q, smart_cmd, smart::kHealthTimeoutUs)) {
        if (admin_uncertain()) return false;
        platform::dsb_ld();
        smart::snapshot(d.health.bytes, d.scratch_dma.as<const volatile uint8_t>());
        d.health.available = true;
        d.health.next_us = now_usec() + smart::kRefreshIntervalUs;
        d.info.smart = decode_smart_log(d.health.bytes);
        uint8_t prev_warn = 0u;
        if (g_smart_policy.warning_changed(d.info.smart.critical_warning, prev_warn)) {
            klog(MALUM_NVME_LOG " SMART critical warning at init: 0x%02x (temp=%uC spare=%u%% used=%u%%)\n",
                 d.info.smart.critical_warning, temperature_c(d.info.smart.temperature_k),
                 d.info.smart.avail_spare, d.info.smart.pct_used);
        }
    } else if (admin_uncertain()) {
        return false;
    }
    return !admin_uncertain();
}

bool sample_health_locked(NvmeDriver &d, uint64_t timeout_us, bool &refreshed_out) noexcept {
    refreshed_out = false;
    if (__atomic_load_n(&d.needs_reset, __ATOMIC_ACQUIRE)) return false;
    const uint64_t now = now_usec();
    const bool will_refresh = (now >= d.health.next_us);
    const bool ok = d.health.sample(
        now, d.info.smart, [&]() noexcept -> const volatile uint8_t * {
            NvmeSqe smart_cmd{};
            smart_cmd.opc = kAdminGetLogPage;
            smart_cmd.nsid = 0xFFFFFFFFu;
            smart_cmd.prp1 = platform::phys_to_dma(d.scratch_dma.phys);
            smart_cmd.cdw10 = 0x02u | (127u << 16);
            if (!submit_admin_cmd_locked(d, smart_cmd, timeout_us)) return nullptr;
            platform::dsb_ld();
            return d.scratch_dma.as<const volatile uint8_t>();
        });
    refreshed_out = ok && will_refresh;
    return ok;
}

void publish_smart_props(IOService *prov, const SmartHealth &s) noexcept {
    if (!prov || !s.valid) return;
    kpi_IORegistryEntry_setPropU64(prov, "SMARTCriticalWarning", s.critical_warning, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTTemperatureC", temperature_c(s.temperature_k), 32u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTAvailableSpare", s.avail_spare, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTAvailableSpareThreshold", s.avail_spare_thresh, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTPercentUsed", s.pct_used, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTDataUnitsRead", s.data_units_read, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTDataUnitsWritten", s.data_units_written, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTPowerCycles", s.power_cycles, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTPowerOnHours", s.power_on_hours, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTUnsafeShutdowns", s.unsafe_shutdowns, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTMediaErrors", s.media_errors, 64u);
}

inline constexpr uint64_t kMaxDramPhys = chip::kMaxDramPhys;

enum class CacheOp : uint8_t { Clean, CleanInvalidate, Invalidate };

inline void dcache_range_no_barrier(uintptr_t va, size_t len, CacheOp op) noexcept {
    if (len == 0u) return;
#if defined(__aarch64__)
    uintptr_t p = va & ~63ULL;
    const uintptr_t end = va + len;
    if (op == CacheOp::Clean) {
        for (; p < end; p += 64u)
            __asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");
    } else if (op == CacheOp::Invalidate) {
        for (; p < end; p += 64u)
            __asm__ volatile("dc ivac, %0" ::"r"(p) : "memory");
    } else {
        for (; p < end; p += 64u)
            __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    }
#else
    (void)va;
    (void)op;
#endif
}

inline void dsb_ishst() noexcept {
#if defined(__aarch64__)
    __asm__ volatile("dsb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

/* Maintains [pa, pa + len) through XNU's linear physical aperture without IOMemoryDescriptor::map().
 * XNU's ptov_table can remap sub-ranges at different virtual offsets, so translate at most one 16 KiB
 * host page at a time. Returns false if any chunk lies outside DRAM or is unmapped in the aperture.
 * Caller issues the enclosing barriers once per command. */
bool sync_phys_range_no_barrier(uint64_t pa, uint64_t len, CacheOp op) noexcept {
    if (len == 0ULL) return true;
    if (pa == 0ULL || pa >= kMaxDramPhys || len > kMaxDramPhys - pa) return false;
    while (len != 0ULL) {
        const uint64_t page_rem = kHostPageSize - (pa & (kHostPageSize - 1u));
        const uint64_t chunk = len < page_rem ? len : page_rem;
        const uintptr_t kva = kpi_ml_static_ptovirt(pa);
        if (kva == 0u) return false;
        dcache_range_no_barrier(kva, static_cast<size_t>(chunk), op);
        pa += chunk;
        len -= chunk;
    }
    return true;
}

[[maybe_unused]] bool sync_md_phys(IOMemoryDescriptor *md, uint64_t md_offset, uint64_t total_bytes,
                                   CacheOp op) noexcept {
    uint64_t done = 0ULL;
    while (done < total_bytes) {
        uint64_t seg_len = 0ULL;
        const uint64_t pa = request_memory::segment(md, md_offset + done, &seg_len);
        if (pa == 0ULL || seg_len == 0ULL) return false;
        const uint64_t chunk = seg_len < (total_bytes - done) ? seg_len : (total_bytes - done);
        if (!sync_phys_range_no_barrier(pa, chunk, op)) return false;
        done += chunk;
    }
    platform::dsb_sy();
    return true;
}

bool sync_md_phys_read(NvmeDriver &d, IOMemoryDescriptor *md, uint64_t md_offset,
                       uint64_t total_bytes) noexcept {
    uint64_t done = 0ULL;
    while (done < total_bytes) {
        uint64_t seg_len = 0ULL;
        const uint64_t pa = request_memory::segment(md, md_offset + done, &seg_len);
        if (pa == 0ULL || seg_len == 0ULL) return false;
        const uint64_t chunk = seg_len < (total_bytes - done) ? seg_len : (total_bytes - done);
        const bool use_ivac = w2::can_use_post_read_dc_ivac(d.dc_ivac_mode >= 1u, true, pa, chunk);
        const CacheOp seg_op = use_ivac ? CacheOp::Invalidate : CacheOp::CleanInvalidate;
        if (!sync_phys_range_no_barrier(pa, chunk, seg_op)) return false;
        if (use_ivac) {
            (void)__atomic_add_fetch(&d.dc_ivac_aligned_hits, 1ULL, __ATOMIC_RELAXED);
        } else if (d.dc_ivac_mode >= 1u) {
            (void)__atomic_add_fetch(&d.dc_ivac_fallback_hits, 1ULL, __ATOMIC_RELAXED);
        }
        done += chunk;
    }
    platform::dsb_sy();
    return true;
}

/* Fallback kernel mapping of a block request's buffer for ARM64 cache maintenance when zero-map is
 * disabled (`malum_nvme_zeromap=0`) or a physical segment lies outside XNU's linear physical aperture.
 * Mapped lazily at most once per request, and unmapped before completion so XNU never sees a freed
 * page still mapped (`pmap_recycle_page`). */
struct BufferMapping {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0u;
    uint64_t length = 0ULL;

    BufferMapping() = default;
    ~BufferMapping() { unmap(); }

    bool ensure_mapped(IOMemoryDescriptor *md) noexcept {
        if (va) return true;
        if (!md || !(map = kpi_IOMemoryDescriptor_map(md, 0u))) return false;
        va = kpi_IOMemoryMap_getVirtualAddress(map);
        length = va ? kpi_IOMemoryDescriptor_getLength(md) : 0ULL;
        if (!va) {
            unmap();
            return false;
        }
        return true;
    }

    void unmap() noexcept {
        if (map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(map));
        map = nullptr;
        va = 0u;
        length = 0ULL;
    }
    BufferMapping(const BufferMapping &) = delete;
    BufferMapping &operator=(const BufferMapping &) = delete;

    /* Clean dirty lines before DMA WRITE (`DC CVAC`), or clean+invalidate around DMA READ (`DC CIVAC`). */
    void sync(uint64_t offset, uint64_t bytes, CacheOp op) const noexcept {
        if (!va || bytes == 0ULL || offset >= length) return;
        const uint64_t avail = length - offset;
        void *addr = reinterpret_cast<void *>(va + static_cast<uintptr_t>(offset));
        const size_t n = static_cast<size_t>(bytes < avail ? bytes : avail);
        if (op == CacheOp::Clean)
            cpu_cache_clean(addr, n);
        else
            cpu_cache_clean_inv(addr, n);
    }
};

/* Builds the PRP1/PRP2/PRP-list in slot i's page, performs pre-DMA cache maintenance (fused with the
 * segment walk in zero-map mode so single-segment 4 KiB I/Os call getPhysicalSegment() only once), and
 * issues the command. If any physical segment is outside the linear aperture, falls back transparently
 * to BufferMapping. Sets contig_pa_out to the single contiguous PA if the entire command fit in one
 * segment, or 0 for scatter-gather transfers. */
IOReturn start_rw(NvmeDriver &d, int i, IOMemoryDescriptor *md, uint64_t md_offset, uint64_t lba,
                  uint64_t total_bytes, bool is_write, bool fua, bool do_cache_sync, bool &use_zeromap,
                  BufferMapping &mapping, uint64_t hint_pa, uint64_t hint_seg_len,
                  uint64_t &contig_pa_out) noexcept {
    contig_pa_out = 0ULL;
    const uint64_t nblocks = total_bytes / d.info.sector_bytes;
    if (nblocks == 0u || lba >= d.info.total_blocks || nblocks > (d.info.total_blocks - lba))
        return kIOReturnIOError;
    if (total_bytes > d.info.max_transfer_bytes) return kIOReturnIOError;

    const CacheOp pre_op = is_write ? CacheOp::Clean : CacheOp::CleanInvalidate;
    bool synced_via_map = false;
    if (do_cache_sync && use_zeromap) {
        /* Drain any local store-buffer entries written through another VA alias before maintaining
         * through XNU's physical-aperture alias. */
        dsb_ishst();
    }

    auto *prp_list = slot_page(d, i);
    uint64_t prp1 = 0ULL;
    uint64_t prp2 = 0ULL;
    uint32_t list_count = 0u;
    uint64_t done = 0ULL;

    while (done < total_bytes) {
        uint64_t seg_len = 0ULL;
        uint64_t pa = 0ULL;
        if (done == 0ULL && hint_pa != 0ULL && hint_seg_len != 0ULL) {
            pa = hint_pa;
            seg_len = hint_seg_len;
        } else {
            pa = request_memory::segment(md, md_offset + done, &seg_len);
        }
        if (pa == 0ULL || seg_len == 0ULL) return kIOReturnIOError;

        const uint64_t seg_used = seg_len < (total_bytes - done) ? seg_len : (total_bytes - done);
        if (done == 0ULL && seg_used == total_bytes) contig_pa_out = pa;

        if (do_cache_sync && use_zeromap) {
            CacheOp seg_pre_op = pre_op;
            bool pre_ivac = false;
            if (!is_write) {
                [&]<typename OpT>(auto &drv, OpT &op_var) noexcept {
                    if constexpr (requires {
                                      drv.can_pre_ivac(pa, seg_used);
                                      OpT::Invalidate;
                                  }) {
                        pre_ivac = drv.can_pre_ivac(pa, seg_used);
                        if (pre_ivac) op_var = OpT::Invalidate;
                    }
                }(d, seg_pre_op);
            }
            if (!sync_phys_range_no_barrier(pa, seg_used, seg_pre_op)) {
                use_zeromap = false;
                if (!mapping.ensure_mapped(md)) return kIOReturnNoMemory;
                mapping.sync(md_offset, total_bytes, pre_op);
                synced_via_map = true;
            } else if (!is_write) {
                [&](auto &drv) noexcept {
                    if constexpr (requires {
                                      drv.dc_ivac_mode;
                                      drv.dc_ivac_aligned_hits;
                                      drv.dc_ivac_fallback_hits;
                                  }) {
                        if (pre_ivac) {
                            (void)__atomic_add_fetch(&drv.dc_ivac_aligned_hits, 1ULL, __ATOMIC_RELAXED);
                        } else if (drv.dc_ivac_mode >= 2u) {
                            (void)__atomic_add_fetch(&drv.dc_ivac_fallback_hits, 1ULL, __ATOMIC_RELAXED);
                        }
                    }
                }(d);
            }
        }

        uint64_t rem_seg = seg_used;
        uint64_t cur_pa = pa;
        while (rem_seg > 0ULL && done < total_bytes) {
            const uint64_t page_off = cur_pa & (kPrpPageSize - 1u);
            uint64_t chunk = kPrpPageSize - page_off;
            if (chunk > rem_seg) chunk = rem_seg;
            /* PRP entries describe whole pages: every chunk but the last must end on a page
             * boundary, or the controller would read/write past it into the wrong memory. */
            if (done + chunk < total_bytes && ((cur_pa + chunk) & (kPrpPageSize - 1u)) != 0ULL)
                return kIOReturnIOError;

            const uint64_t dma_addr = platform::phys_to_dma(cur_pa);
            if (done == 0ULL) {
                prp1 = dma_addr;
            } else {
                if (page_off != 0ULL) return kIOReturnIOError;
                if (list_count >= kMaxPrpListEntries) return kIOReturnIOError;
                prp_list[list_count++] = dma_addr;
            }
            cur_pa += chunk;
            rem_seg -= chunk;
            done += chunk;
        }
    }

    if (do_cache_sync) {
        if (use_zeromap) {
            platform::dsb_sy();
        } else if (!synced_via_map) {
            mapping.sync(md_offset, total_bytes, pre_op);
        }
    }

    if (list_count == 1u) {
        prp2 = prp_list[0];
    } else if (list_count > 1u) {
        platform::dsb_st();
        prp2 = slot_page_dma(d, i);
    }

    NvmeSqe io{};
    io.opc = is_write ? kIoWrite : kIoRead;
    io.nsid = 1u;
    io.prp1 = prp1;
    io.prp2 = prp2;
    io.cdw10 = static_cast<uint32_t>(lba & 0xFFFFFFFFULL);
    io.cdw11 = static_cast<uint32_t>(lba >> 32);
    io.cdw12 = static_cast<uint32_t>(nblocks - 1u) | (fua ? kNvmeRwFuaBit : 0u);
    return issue_io(d, i, io) ? kIOReturnSuccess : kIOReturnIOError;
}

/* =========================================================================
 * IOBlockStorageDevice virtual methods (`MalumPi5NVMe`)
 * ========================================================================= */
const OSMetaClass *prov_getMetaClass(const void *) noexcept {
    return g_prov_meta.as_meta();
}
const OSMetaClass *blk_getMetaClass(const void *) noexcept {
    return g_blk_meta.as_meta();
}
OSObject *meta_alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {}

IOReturn blk_doEjectMedia(void *) noexcept {
    return kIOReturnUnsupported;
}
IOReturn blk_doFormatMedia(void *, uint64_t) noexcept {
    return kIOReturnUnsupported;
}
uint32_t blk_doGetFormatCapacities(void *, uint64_t *caps, uint32_t max_caps) noexcept {
    if (caps && max_caps > 0u && g_nvme) {
        caps[0] = g_nvme->info.total_blocks * g_nvme->info.sector_bytes;
        return 1u;
    }
    return 0u;
}
IOReturn blk_doLockUnlockMedia(void *, bool) noexcept {
    return kIOReturnSuccess;
}
IOReturn blk_doSynchronizeCache(void *) noexcept {
    if (!g_nvme || !driver_online(*g_nvme)) return kIOReturnNotReady;
    const uint32_t resets_before = [](const auto &drv) noexcept -> uint32_t {
        if constexpr (requires { drv.resets; }) return __atomic_load_n(&drv.resets, __ATOMIC_ACQUIRE);
        return 0u;
    }(*g_nvme);
    const uint32_t reset_done_before = [](const auto &drv) noexcept -> uint32_t {
        if constexpr (requires { drv.reset_complete_gen; })
            return __atomic_load_n(&drv.reset_complete_gen, __ATOMIC_ACQUIRE);
        return 0u;
    }(*g_nvme);
    NvmeSqe fl{};
    fl.opc = kIoFlush;
    fl.nsid = 1u;
    const bool ok = run_io(
        *g_nvme, fl, 5000000ULL, [](volatile uint64_t *, uint64_t, NvmeSqe &) noexcept {},
        tail::SlotClass::FgPriority, false);
    if (!ok) return kIOReturnIOError;
    const bool vwc_reset = [&](const auto &drv) noexcept -> bool {
        if constexpr (requires {
                          drv.info.supports_vwc;
                          drv.resets;
                      }) {
            if (!drv.info.supports_vwc) return false;
            if (__atomic_load_n(&drv.resets, __ATOMIC_ACQUIRE) != resets_before) return true;
            if constexpr (requires { drv.reset_complete_gen; }) {
                if (__atomic_load_n(&drv.reset_complete_gen, __ATOMIC_ACQUIRE) != reset_done_before)
                    return true;
            }
        }
        return false;
    }(*g_nvme);
    if (vwc_reset) return kIOReturnIOError;
    return kIOReturnSuccess;
}
const char *blk_getVendor(void *) noexcept {
    return "NVMe";
}
const char *blk_getProduct(void *) noexcept {
    return (g_nvme && g_nvme->info.model[0]) ? g_nvme->info.model : chip::kProduct;
}
const char *blk_getRevision(void *) noexcept {
    return (g_nvme && g_nvme->info.firmware[0]) ? g_nvme->info.firmware : "1.4";
}
const char *blk_getInfo(void *) noexcept {
    return chip::kInfo;
}
IOReturn blk_reportBlockSize(void *, uint64_t *bs) noexcept {
    if (!bs || !g_nvme) return kIOReturnBadArgument;
    *bs = g_nvme->info.sector_bytes;
    return kIOReturnSuccess;
}
IOReturn blk_reportEjectability(void *, bool *ej) noexcept {
    if (ej) *ej = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportLockability(void *, bool *lk) noexcept {
    if (lk) *lk = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportMaxValidBlock(void *, uint64_t *mb) noexcept {
    if (!mb || !g_nvme || g_nvme->info.total_blocks == 0ULL) return kIOReturnBadArgument;
    *mb = g_nvme->info.total_blocks - 1ULL;
    return kIOReturnSuccess;
}
IOReturn blk_reportMediaState(void *, bool *pres, bool *chg) noexcept {
    if (pres) *pres = (g_nvme && driver_online(*g_nvme));
    if (chg) *chg = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportPollReqs(void *, bool *pr, bool *pe) noexcept {
    if (pr) *pr = false;
    if (pe) *pe = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportRemovability(void *, bool *rm) noexcept {
    if (rm) *rm = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportWriteProtection(void *, bool *wp) noexcept {
    if (wp) *wp = chip::kReadOnly && !g_may_write;
    return kIOReturnSuccess;
}
IOReturn blk_getWriteCache(void *, bool *en) noexcept {
    if (!en) return kIOReturnBadArgument;
    if (!g_nvme || !driver_online(*g_nvme)) {
        *en = false;
        return kIOReturnNotReady;
    }
    if (!g_nvme->info.supports_vwc) {
        *en = false;
        return kIOReturnSuccess;
    }
    NvmeSqe cmd{};
    cmd.opc = kAdminGetFeatures;
    cmd.cdw10 = kFeatVolatileWc; /* SEL=0: current value */
    uint32_t dw0 = 0u;
    bool ok = false;
    {
        platform::ScopedIoLock guard(g_nvme->lock);
        ok = submit_admin_cmd_locked(*g_nvme, cmd, 1000000ULL, &dw0);
    }
    if (!ok) return kIOReturnIOError;
    *en = (dw0 & 1u) != 0u;
    return kIOReturnSuccess;
}
IOReturn blk_setWriteCache(void *, bool enable) noexcept {
    if constexpr (chip::kReadOnly) {
        if (!g_may_write) return kIOReturnNotWritable;
    }
    if (!g_nvme || !driver_online(*g_nvme)) return kIOReturnNotReady;
    if (!g_nvme->info.supports_vwc) return kIOReturnUnsupported;
    NvmeSqe cmd{};
    cmd.opc = kAdminSetFeatures;
    cmd.cdw10 = kFeatVolatileWc;
    cmd.cdw11 = enable ? 1u : 0u;
    bool ok = false;
    {
        platform::ScopedIoLock guard(g_nvme->lock);
        ok = submit_admin_cmd_locked(*g_nvme, cmd, 1000000ULL);
    }
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}
IOReturn blk_doSynchronize(void *self, uint64_t, uint64_t, uint32_t) noexcept {
    return blk_doSynchronizeCache(self);
}

/* =========================================================================
 * TRIM: Dataset Management, Deallocate. IOBlockStorageDriver calls doUnmap
 * only when the device publishes IOStorageFeatures { Unmap = true }.
 * ========================================================================= */
struct IOBlockStorageDeviceExtent {
    uint64_t blockStart;
    uint64_t blockCount;
};

/* FACT-08: Conservative 64-range DSM batch cap and 15 s timeout across all drives. */
inline constexpr uint64_t kDsmTimeoutUs = 15000000ULL;
inline constexpr uint64_t kDsmMaxRangeBlocks = 0xFFFFFFFFULL;

/* Pack every extent into as few DSM commands as possible (Pectin issues one per extent). Each command's
 * ranges go straight into its slot's own page. */
IOReturn blk_doUnmap(void *, IOBlockStorageDeviceExtent *extents, uint32_t extentsCount, uint32_t) noexcept {
    if (!g_nvme || !driver_online(*g_nvme)) return kIOReturnNotReady;
    if (!g_nvme->info.supports_trim || !g_nvme->unmap_enabled) return kIOReturnUnsupported;
    if (!extents || extentsCount == 0u) return kIOReturnSuccess;
    NvmeDriver &d = *g_nvme;
    const uint64_t total = d.info.total_blocks;
    for (uint32_t i = 0u; i < extentsCount; ++i) {
        const uint64_t start = extents[i].blockStart;
        const uint64_t count = extents[i].blockCount;
        if (start >= total || count > total - start) return kIOReturnBadArgument;
    }

    uint32_t e = 0u;
    uint64_t lba = extents[0].blockStart, left = extents[0].blockCount;
    for (;;) {
        while (left == 0ULL && ++e < extentsCount) { /* empty extents send nothing */
            lba = extents[e].blockStart;
            left = extents[e].blockCount;
        }
        if (e >= extentsCount) break;
        uint32_t used = 0u;
        NvmeSqe dsm{};
        dsm.opc = kIoDsm;
        dsm.nsid = 1u;
        dsm.cdw11 = (1u << 2); /* AD: attribute - deallocate */
        const bool ok = run_io(
            d, dsm, kDsmTimeoutUs, [&](volatile uint64_t *page, uint64_t page_dma, NvmeSqe &cmd) noexcept {
                auto *ranges = reinterpret_cast<volatile NvmeDsmRange *>(page);
                while (e < extentsCount && used < kDsmMaxRanges) {
                    if (left == 0ULL) {
                        if (++e < extentsCount) {
                            lba = extents[e].blockStart;
                            left = extents[e].blockCount;
                        }
                        continue;
                    }
                    const uint64_t n = left > kDsmMaxRangeBlocks ? kDsmMaxRangeBlocks : left;
                    ranges[used].cattr = 0u;
                    ranges[used].nlb = static_cast<uint32_t>(n); /* range length is not 0's based */
                    ranges[used].slba = lba;
                    ++used;
                    lba += n;
                    left -= n;
                }
                platform::dsb_st();
                cmd.prp1 = page_dma;
                cmd.cdw10 = used - 1u; /* NR is 0's based; used >= 1, since left > 0 on entry */
            });
        if (!ok) return kIOReturnIOError;
        platform::ScopedIoLock guard(d.lock);
        ++d.trim_ops;
    }
    return kIOReturnSuccess;
}

IOReturn blk_doDiscard(void *self, uint64_t block, uint64_t nblks) noexcept {
    IOBlockStorageDeviceExtent extent{block, nblks};
    return blk_doUnmap(self, &extent, 1u, 0u);
}

/* Reads or writes nblks blocks at block straight from or into buffer. moved is what the drive transferred. */
IOReturn direct_rw(NvmeDriver &d, IOMemoryDescriptor *buffer, uint64_t block, uint64_t nblks, bool is_write,
                   bool fua, uint64_t &moved, uint64_t req_total_bytes = 0ULL) noexcept {
    if (nblks == 0u) {
        moved = 0ULL;
        return kIOReturnSuccess;
    }
    const uint32_t hw_max_blks = d.info.max_transfer_bytes / d.info.sector_bytes;
    /* Up to kWindow commands of this request in flight. Cache maintenance runs per command through XNU's
     * physical aperture (`kpi_ml_static_ptovirt`) with zero IOMemoryDescriptor::map() / TLB shootdown
     * overhead, falling back lazily to BufferMapping if disabled or if any PA lies outside the aperture:
     *   - WRITE: pre-DMA DC CVAC + DSB SY (clean only; preserves warm lines, safe on 4B-aligned edges),
     *            zero post-DMA maintenance.
     *   - READ:  pre-DMA DC CIVAC + DSB SY (prevents Cortex-A76 dirty-line eviction clobbering DMA) AND
     *            post-DMA DC CIVAC + DSB SY (evicts speculatively prefetched stale clean lines). */
    constexpr uint32_t kWindow = 16u;
    const uint64_t sb = d.info.sector_bytes;
    const uint64_t classify_bytes = req_total_bytes != 0ULL ? req_total_bytes : (nblks * sb);
    const tail::SlotClass slot_cls = tail::classify_rw(is_write, fua, classify_bytes);
    const bool is_bg_write = tail::is_bg_write_class(slot_cls);
    const bool is_bg_chunkable = is_bg_write || (!is_write && slot_cls == tail::SlotClass::Bulk);
    bool use_zeromap = d.zeromap_enabled;
    BufferMapping mapping;
    uint64_t first_pa = 0ULL, first_seg_len = 0ULL;
    if (use_zeromap) {
        first_pa = request_memory::segment(buffer, 0ULL, &first_seg_len);
        if (first_pa == 0ULL || first_seg_len == 0ULL) return kIOReturnNoMemory;
        /* Low 12 bits of PA equal low 12 bits of VA: enforce 64-byte alignment on reads (no false sharing
         * of a cache line with unrelated CPU writes) and 4-byte alignment on writes (NVMe PRP1 rule). */
        if ((first_pa & (is_write ? 3u : 63u)) != 0u) return kIOReturnNoMemory;
    } else {
        if (!mapping.ensure_mapped(buffer)) return kIOReturnNoMemory;
        if ((mapping.va & (is_write ? 3u : 63u)) != 0u) return kIOReturnNoMemory;
    }

    int win_slot[kWindow];
    uint64_t win_blk[kWindow], win_cnt[kWindow], win_pa[kWindow];
    uint32_t head = 0u, used = 0u;
    uint64_t next = 0ULL, good_until = nblks; /* blocks before the first failed command */
    bool no_memory = false;
    auto finish_oldest = [&]() noexcept {
        const uint32_t k = head;
        head = (head + 1u) % kWindow;
        --used;
        const uint64_t lowqd_read_bytes = (!is_write && used == 0u) ? (win_cnt[k] * sb) : 0ULL;
        bool ok = await_io(d, win_slot[k], 5000000ULL, lowqd_read_bytes);
        /* Retry once: a read after any error, a write only when a reset aborted it, as it then never completed. */
        if (!ok && driver_online(d) && (!is_write || aborted(d, win_slot[k]))) {
            uint64_t retry_pa = 0ULL;
            ok = start_rw(d, win_slot[k], buffer, win_blk[k] * sb, block + win_blk[k], win_cnt[k] * sb,
                          is_write, fua, false, use_zeromap, mapping, 0ULL, 0ULL,
                          retry_pa) == kIOReturnSuccess &&
                 await_io(d, win_slot[k], 5000000ULL);
        }
        platform::dsb_sy(); /* the completion was seen before the cache is touched */
        if (!is_write) {
            const uint64_t off = win_blk[k] * sb;
            const uint64_t bytes = win_cnt[k] * sb;
            bool post_ok = false;
            if (use_zeromap) {
                if (win_pa[k] != 0ULL) {
                    CacheOp post_op = CacheOp::CleanInvalidate;
                    bool use_ivac = false;
                    [&]<typename OpT>(auto &drv, OpT &op_var) noexcept {
                        if constexpr (requires {
                                          drv.can_post_ivac(win_pa[k], bytes);
                                          OpT::Invalidate;
                                      }) {
                            use_ivac = drv.can_post_ivac(win_pa[k], bytes);
                            if (use_ivac) op_var = OpT::Invalidate;
                        }
                    }(d, post_op);
                    post_ok = sync_phys_range_no_barrier(win_pa[k], bytes, post_op);
                    if (post_ok) {
                        platform::dsb_sy();
                        [&](auto &drv) noexcept {
                            if constexpr (requires {
                                              drv.dc_ivac_mode;
                                              drv.dc_ivac_aligned_hits;
                                              drv.dc_ivac_fallback_hits;
                                          }) {
                                if (use_ivac) {
                                    (void)__atomic_add_fetch(&drv.dc_ivac_aligned_hits, 1ULL,
                                                             __ATOMIC_RELAXED);
                                } else if (drv.dc_ivac_mode >= 1u) {
                                    (void)__atomic_add_fetch(&drv.dc_ivac_fallback_hits, 1ULL,
                                                             __ATOMIC_RELAXED);
                                }
                            }
                        }(d);
                    }
                } else {
                    post_ok = [&](auto &drv) noexcept -> bool {
                        if constexpr (requires { drv.dc_ivac_mode; }) {
                            return sync_md_phys_read(drv, buffer, off, bytes);
                        } else {
                            return sync_md_phys(buffer, off, bytes, CacheOp::CleanInvalidate);
                        }
                    }(d);
                }
                if (!post_ok) use_zeromap = false;
            }
            if (!post_ok) {
                if (mapping.ensure_mapped(buffer)) {
                    mapping.sync(off, bytes, CacheOp::CleanInvalidate);
                    [&](auto &drv) noexcept {
                        if constexpr (requires {
                                          drv.dc_ivac_mode;
                                          drv.dc_ivac_fallback_hits;
                                      }) {
                            if (drv.dc_ivac_mode >= 1u)
                                (void)__atomic_add_fetch(&drv.dc_ivac_fallback_hits, 1ULL, __ATOMIC_RELAXED);
                        }
                    }(d);
                } else {
                    ok = false;
                }
            }
        }
        release_slot(d, win_slot[k], static_cast<uint32_t>(win_cnt[k] * sb));
        if (ok) {
            if (is_write)
                (void)__atomic_add_fetch(&d.write_ops, 1ULL, __ATOMIC_RELAXED);
            else
                (void)__atomic_add_fetch(&d.read_ops, 1ULL, __ATOMIC_RELAXED);
        } else if (win_blk[k] < good_until) {
            good_until = win_blk[k];
        }
    };
    uint32_t split_chunks_this_req = 0u;
    bool req_was_split = false;
    while (next < nblks && good_until == nblks) {
        uint32_t max_blks_per_cmd = hw_max_blks, win_limit = kWindow;
        if (used > 0u && is_bg_chunkable && d.tail_cfg.enabled())
            tail_limits(d, is_write, kWindow, max_blks_per_cmd, win_limit);
        while (used >= win_limit)
            finish_oldest();
        if (good_until != nblks) break;
        bool fg_active_at_grant = false;
        bool congested_at_grant = false;
        bool *fg_active_ptr = (is_bg_chunkable && d.tail_cfg.enabled()) ? &fg_active_at_grant : nullptr;
        bool *congested_ptr = (is_bg_write && d.tail_cfg.pace_enabled()) ? &congested_at_grant : nullptr;
        int i = try_acquire_slot(d, slot_cls, is_bg_write, fg_active_ptr, congested_ptr);
        if (i == -1) { /* none free or bulk throttled: finish one of ours, or wait for others */
            if (used > 0u) {
                finish_oldest();
                continue;
            }
            i = acquire_slot(d, slot_cls, is_bg_write, fg_active_ptr, congested_ptr);
        }
        if (is_bg_chunkable && d.tail_cfg.enabled()) {
            max_blks_per_cmd =
                fg_active_at_grant
                    ? (is_bg_write
                           ? tail::adaptive_chunk_blocks(d.tail_cfg, d.info.sector_bytes,
                                                         d.info.max_transfer_bytes, congested_at_grant)
                           : tail::chunk_blocks(d.tail_cfg, d.info.sector_bytes, d.info.max_transfer_bytes))
                    : hw_max_blks;
        }
        const uint64_t rem = nblks - next;
        const uint64_t cnt = rem > max_blks_per_cmd ? max_blks_per_cmd : rem;
        const bool chunked_now = is_bg_chunkable && (max_blks_per_cmd < hw_max_blks);
        const uint64_t hint_pa = (next == 0ULL) ? first_pa : 0ULL;
        const uint64_t hint_len = (next == 0ULL) ? first_seg_len : 0ULL;
        uint64_t contig_pa = 0ULL;
        const IOReturn st = (i < 0) ? kIOReturnIOError
                                    : start_rw(d, i, buffer, next * sb, block + next, cnt * sb, is_write, fua,
                                               true, use_zeromap, mapping, hint_pa, hint_len, contig_pa);
        if (st == kIOReturnSuccess && chunked_now && (rem > max_blks_per_cmd || req_was_split)) {
            req_was_split = true;
            ++split_chunks_this_req;
        }
        if (st != kIOReturnSuccess) {
            if (i >= 0) release_slot(d, i);
            if (st == kIOReturnNoMemory && next == 0ULL) no_memory = true;
            good_until = next;
            break;
        }
        const uint32_t k = (head + used) % kWindow;
        win_slot[k] = i;
        win_blk[k] = next;
        win_cnt[k] = cnt;
        win_pa[k] = contig_pa;
        ++used;
        next += cnt;
    }
    while (used > 0u)
        finish_oldest();

    if (req_was_split && split_chunks_this_req > 0u) {
        __atomic_add_fetch(&d.tail_split_reqs, 1ULL, __ATOMIC_RELAXED);
        __atomic_add_fetch(&d.tail_split_chunks, split_chunks_this_req, __ATOMIC_RELAXED);
    }

    moved = good_until * sb;
    if (no_memory && moved == 0ULL) return kIOReturnNoMemory;
    return good_until == nblks ? kIOReturnSuccess : kIOReturnIOError;
}

/* The same through a buffer of our own, for a request whose memory the drive can't be pointed at, or can't read
 * into without risk to the data. */
IOReturn bounced_rw(NvmeDriver &d, IOMemoryDescriptor *buffer, uint64_t block, uint64_t nblks, bool is_write,
                    bool fua, uint64_t &moved) noexcept {
    const uint64_t sb = d.info.sector_bytes;
    const uint64_t total = nblks * sb;
    const uint64_t step = total < d.info.max_transfer_bytes ? total : d.info.max_transfer_bytes / sb * sb;
    auto *own = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, step, 4096u);
    if (!own) return kIOReturnNoMemory;
    auto *md = reinterpret_cast<IOMemoryDescriptor *>(own);
    void *bytes = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(own);
    IOReturn st = kIOReturnNoMemory;
    if (bytes && kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) == kIOReturnSuccess) {
        st = kIOReturnSuccess;
        while (moved < total && st == kIOReturnSuccess) {
            const uint64_t n = total - moved < step ? total - moved : step;
            uint64_t part = 0ULL;
            if (is_write && kpi_IOMemoryDescriptor_readBytes(buffer, moved, bytes, n) != n) {
                st = kIOReturnIOError;
                break;
            }
            st = direct_rw(d, md, block + moved / sb, n / sb, is_write, fua, part, total);
            if (!is_write && kpi_IOMemoryDescriptor_writeBytes(buffer, moved, bytes, part) != part) {
                st = kIOReturnIOError;
                break;
            }
            moved += part;
        }
        kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(own));
    return st;
}

/* H1a: Lock-free 2-slot vptr cache for IOMemoryDescriptor::has_segments(). */
inline bool has_segments_cached(NvmeDriver &d, const IOMemoryDescriptor *md) noexcept {
    if (!md) return false;
    const uintptr_t vptr = d.vptr_cache_enabled ? *reinterpret_cast<const uintptr_t *>(md) : 0u;
    if (vptr != 0u && d.vptr_cache.matches(vptr)) return true;
    const bool ok = request_memory::has_segments(md);
    if (ok && vptr != 0u) d.vptr_cache.record(vptr);
    return ok;
}

/* H1d: Direct 8x64-bit QWORD SQE submission for single-page 4 KiB fast path. */
bool issue_io_rw_fast(NvmeDriver &d, int i, bool is_write, uint64_t prp1_dma, uint64_t block,
                      uint32_t nblocks_minus_1, bool fua) noexcept {
    if constexpr (chip::kReadOnly) {
        if (is_write && !g_may_write) return false;
    }
    platform::ScopedIoLock guard(d.lock);
    if (!driver_online(d) ||
        (__atomic_load_n(&d.needs_reset, __ATOMIC_ACQUIRE) && !nvme_recover_controller_locked(d)))
        return false;
    QueuePair &q = d.io_q;
    if (d.io.in_flight() == 0u) __atomic_store_n(&d.io_progress_us, now_usec(), __ATOMIC_RELAXED);
    const uint16_t cid = d.io.issue(i);
    w2::write_rw_sqe_qwords(&q.sq_dma.as<volatile NvmeSqe>()[q.sq_tail], is_write ? kIoWrite : kIoRead, cid,
                            prp1_dma, 0ULL, block, nblocks_minus_1, fua ? kNvmeRwFuaBit : 0u);
    platform::dsb_st();
    q.sq_tail = static_cast<uint16_t>((q.sq_tail + 1u) % q.depth);
    ring_sq_doorbell(d, q);
    return true;
}

/* H1d: Single-page 4 KiB aligned fast path. Preserves AN quarantine/parked waiter semantics (via
 * issue_io_rw_fast + await_io), X tail-chunk FG read signal (cls, is_bg_write), AE lowqd_read_bytes,
 * H1e DC IVAC gate, and FUA bit 30 unconditionally. Sets fell_back = true to fall back to
 * direct_rw() whenever the buffer is not a single 4 KiB-aligned page in the zero-map aperture. */
IOReturn direct_rw_fast_4k(NvmeDriver &d, IOMemoryDescriptor *buffer, uint64_t block, uint64_t nblks,
                           bool is_write, bool fua, uint64_t &moved, bool &fell_back) noexcept {
    fell_back = false;
    if (block >= d.info.total_blocks || nblks == 0u || nblks > (d.info.total_blocks - block))
        return kIOReturnIOError;
    uint64_t seg_len = 0ULL;
    const uint64_t pa = request_memory::segment(buffer, 0ULL, &seg_len);
    if (!w2::is_fast_4k_aligned(w2::kFast4kBytes, pa, seg_len)) {
        fell_back = true;
        return kIOReturnSuccess;
    }
    if (pa >= kMaxDramPhys || w2::kFast4kBytes > kMaxDramPhys - pa) {
        fell_back = true;
        return kIOReturnSuccess;
    }
    const uintptr_t kva = kpi_ml_static_ptovirt(pa);
    if (kva == 0u) {
        fell_back = true;
        return kIOReturnSuccess;
    }

    const tail::SlotClass slot_cls = tail::classify_rw(is_write, fua, w2::kFast4kBytes);
    const bool is_bg_write = tail::is_bg_write_class(slot_cls);
    int i = try_acquire_slot(d, slot_cls, is_bg_write);
    if (i == -1) i = acquire_slot(d, slot_cls, is_bg_write);
    if (i < 0) return kIOReturnIOError;

    dsb_ishst();
    if (is_write) {
        w2::dcache_4k_aligned_unrolled(kva, w2::CacheSyncOp::Clean);
    } else {
        const bool pre_ivac = w2::can_use_pre_read_dc_ivac(d.dc_ivac_mode >= 2u, true, pa, w2::kFast4kBytes);
        w2::dcache_4k_aligned_unrolled(kva, pre_ivac ? w2::CacheSyncOp::Invalidate
                                                     : w2::CacheSyncOp::CleanInvalidate);
        if (pre_ivac) (void)__atomic_add_fetch(&d.dc_ivac_aligned_hits, 1ULL, __ATOMIC_RELAXED);
    }
    platform::dsb_sy();

    const uint64_t prp1_dma = platform::phys_to_dma(pa);
    const uint32_t nblocks_m1 = static_cast<uint32_t>(nblks - 1u);
    const uint64_t lowqd_read_bytes = !is_write ? w2::kFast4kBytes : 0ULL;
    bool ok = issue_io_rw_fast(d, i, is_write, prp1_dma, block, nblocks_m1, fua) &&
              await_io(d, i, 5000000ULL, lowqd_read_bytes);
    if (!ok && driver_online(d) && (!is_write || aborted(d, i))) {
        ok = issue_io_rw_fast(d, i, is_write, prp1_dma, block, nblocks_m1, fua) && await_io(d, i, 5000000ULL);
    }

    platform::dsb_sy();
    if (!is_write) {
        const bool post_ivac =
            w2::can_use_post_read_dc_ivac(d.dc_ivac_mode >= 1u, true, pa, w2::kFast4kBytes);
        w2::dcache_4k_aligned_unrolled(kva, post_ivac ? w2::CacheSyncOp::Invalidate
                                                      : w2::CacheSyncOp::CleanInvalidate);
        platform::dsb_sy();
        if (post_ivac) (void)__atomic_add_fetch(&d.dc_ivac_aligned_hits, 1ULL, __ATOMIC_RELAXED);
    }

    release_slot(d, i, is_write ? static_cast<uint32_t>(w2::kFast4kBytes) : 0u);
    if (ok) {
        (void)__atomic_add_fetch(&d.fast_4k_hits, 1ULL, __ATOMIC_RELAXED);
        if (is_write)
            (void)__atomic_add_fetch(&d.write_ops, 1ULL, __ATOMIC_RELAXED);
        else
            (void)__atomic_add_fetch(&d.read_ops, 1ULL, __ATOMIC_RELAXED);
        moved = w2::kFast4kBytes;
        return kIOReturnSuccess;
    }
    moved = 0ULL;
    return kIOReturnIOError;
}

IOReturn blk_doAsyncReadWrite(void *, IOMemoryDescriptor *buffer, uint64_t block, uint64_t nblks,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) noexcept {
    if (!g_nvme || !driver_online(*g_nvme) || !buffer) return kIOReturnBadArgument;
    NvmeDriver &d = *g_nvme;
    const bool is_write = kpi_IOMemoryDescriptor_getDirection(buffer) == kIODirectionOut;
    if constexpr (chip::kReadOnly) {
        if (is_write && !g_may_write) return kIOReturnNotWritable;
    }
    const bool fua = attributes && ((attributes->options & kIOStorageOptionForceUnitAccess) != 0u);
    if (d.info.max_transfer_bytes < d.info.sector_bytes) return kIOReturnIOError;

    chip::busy();
    uint64_t moved = 0ULL;
    IOReturn st = kIOReturnNoMemory;
    const bool has_segs = [&](auto &drv) noexcept -> bool {
        if constexpr (requires { drv.vptr_cache_enabled; }) {
            return has_segments_cached(drv, buffer);
        } else {
            return request_memory::has_segments(buffer);
        }
    }(d);
    if (has_segs) {
        st = [&](auto &drv) noexcept -> IOReturn {
            if constexpr (requires { drv.fast_4k_enabled; }) {
                if (drv.fast_4k_enabled && drv.zeromap_enabled && nblks * drv.info.sector_bytes == 4096ULL &&
                    drv.info.max_transfer_bytes >= 4096u) {
                    bool fell_back = false;
                    const IOReturn fast_st =
                        direct_rw_fast_4k(drv, buffer, block, nblks, is_write, fua, moved, fell_back);
                    if (!fell_back) return fast_st;
                }
            }
            return direct_rw(drv, buffer, block, nblks, is_write, fua, moved);
        }(d);
    }
    if (st == kIOReturnNoMemory && nblks != 0u)
        st = bounced_rw(d, buffer, block, nblks, is_write, fua, moved);
    if (st == kIOReturnNoMemory && moved == 0ULL) return st;
    if (completion && completion->action)
        completion->action(completion->target, completion->parameter, st, moved);
    return kIOReturnSuccess;
}

storage::gpt::Partitions probe_nvme_partitions(NvmeDriver &d) noexcept {
    if (!d.online || !d.info.sector_bytes || d.info.sector_bytes > 4096u || !d.scratch_dma.valid()) return {};
    const uint32_t batch = 4096u / d.info.sector_bytes;
    return storage::gpt::probe(
        d.info.total_blocks, d.info.sector_bytes, batch,
        [&](uint64_t lba, uint32_t blocks) -> const uint8_t * {
            if (blocks == 0u || blocks > batch) return nullptr;
            NvmeSqe cmd{};
            cmd.opc = kIoRead;
            cmd.nsid = 1u;
            cmd.prp1 = platform::phys_to_dma(d.scratch_dma.phys);
            cmd.cdw10 = static_cast<uint32_t>(lba & 0xFFFFFFFFULL);
            cmd.cdw11 = static_cast<uint32_t>(lba >> 32);
            cmd.cdw12 = blocks - 1u;
            if (!submit_sync_cmd(d, d.io_q, cmd, 500000ULL)) return nullptr;
            return d.scratch_dma.as<const uint8_t>();
        },
        bootdev::entry_is_recorded_root);
}

} // namespace

/* The message is an edge, so there is nothing to silence. */
void nvme_interrupt(OSObject *, void *, IOService *, int) noexcept {
    g_irq.signal();
}

/* Null when it works, else the reason why not. */
const char *setup_interrupt(NvmeDriver &d) noexcept;

/* Needs the kernel's interrupt controller, so it runs after the drivers that prove it works, as SD's does. The
 * drive may be in use by then: a running wait may switch at any time. */
bool enable_interrupt() noexcept {
    NvmeDriver *d = __atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE);
    if (!d || !d->irq_wanted) return false;
    const char *why = setup_interrupt(*d);
    klog(MALUM_NVME_LOG " completions: %s%s%s\n", why ? "polled (" : "MSI-X", why ? why : "", why ? ")" : "");
    return why == nullptr;
}

WaitStats wait_stats() noexcept {
    return g_irq.stats();
}

TailStats tail_stats() noexcept {
    TailStats s{};
    const NvmeDriver *dp = __atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE);
    if (!dp) return s;
    const NvmeDriver &d = *dp;
    s.chunk_bytes = d.tail_cfg.bg_chunk_bytes;
    s.fg_grace_us = d.tail_cfg.enabled() ? d.tail_cfg.fg_grace_us : 0u;
    s.bg_fg_window = d.tail_cfg.enabled() ? d.tail_cfg.bg_fg_window : 0u;
    s.split_reqs = __atomic_load_n(&d.tail_split_reqs, __ATOMIC_RELAXED);
    s.split_chunks = __atomic_load_n(&d.tail_split_chunks, __ATOMIC_RELAXED);
    s.fg_read_signals = __atomic_load_n(&d.tail_fg_read_signals, __ATOMIC_RELAXED);
    s.bg_throttled = __atomic_load_n(&d.tail_bg_throttled, __ATOMIC_RELAXED);
    s.bg_promoted = __atomic_load_n(&d.tail_bg_promoted, __ATOMIC_RELAXED);
    return s;
}

bool is_online() noexcept {
    const NvmeDriver *d = __atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE);
    return d != nullptr && driver_online(*d);
}

void query_info(ControllerInfo &out) noexcept {
    NvmeDriver *d = __atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE);
    if (!d) {
        mem_zero(&out, sizeof(out));
        return;
    }
    platform::ScopedIoLock guard(d->lock);
    mem_copy(&out, &d->info, sizeof(out));
}

bool read_temperature_millic(uint32_t *out_millic) noexcept {
    NvmeDriver *d = __atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE);
    if (!out_millic || !d || !driver_online(*d)) return false;
    SmartHealth s{};
    {
        platform::ScopedIoLock guard(d->lock);
        s = d->info.smart;
    }
    if (!s.valid || s.temperature_k <= 273u) return false;
    const uint32_t mc = temperature_c(s.temperature_k) * 1000u;
    if (mc == 0u || mc >= 125000u) return false;
    *out_millic = mc;
    return true;
}

bool trim_range(uint64_t start_lba, uint32_t block_count) noexcept {
    if (block_count == 0u) return false;
    return blk_doDiscard(nullptr, start_lba, block_count) == kIOReturnSuccess;
}

/* Normal shutdown notification before the board resets or powers off. Clearing `online` under the
 * driver lock makes every later request fail fast instead of reaching a controller that is shutting
 * down; the I/O commands already in flight are then drained (up to 2 s). The controller then flushes its
 * volatile state and reports CSTS.SHST = complete, which is what keeps the SMART unsafe-shutdown
 * count from climbing on every reboot. */
bool shutdown_notify() noexcept {
    NvmeDriver *dp = __atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE);
    if (!dp) return false;
    NvmeDriver &d = *dp;
    {
        platform::ScopedIoLock guard(d.lock);
        if (!driver_online(d)) {
            if (__atomic_load_n(&d.dma_stop_pending, __ATOMIC_ACQUIRE)) (void)stop_dma_and_end_io_locked(d);
            return false;
        }
        __atomic_store_n(&d.online, false,
                         __ATOMIC_RELEASE); /* no new commands; the ones in flight finish below */
        d.info.online = false;
        reset_tail_pace_locked(d);
        wake_offline_waiters_locked(d);
    }
    drain_io(d, 2000000ULL);
    platform::ScopedIoLock guard(d.lock);

    const uint32_t csts = d.bar0.rd32(kRegCsts);
    if (csts == 0xFFFFFFFFu || (csts & 1u) == 0u) {
        reap_io_locked(d);
        const bool stopped = stop_dma_and_end_io_locked(d);
        klog(MALUM_NVME_LOG
             " shutdown: controller not ready (CSTS=0x%08x stopped=%u), skipping notification\n",
             csts, stopped ? 1u : 0u);
        return false;
    }
    const uint32_t rtd3e = read_le32(d.controller_id + quiesce::kNvmeIdRtd3eOffset);
    const uint32_t timeout_ms = quiesce::nvme_shutdown_timeout_ms(rtd3e);
    const uint64_t t0 = now_usec();
    d.bar0.wr32(kRegCc, quiesce::nvme_cc_with_shutdown(d.bar0.rd32(kRegCc)));
    platform::dsb_sy();
    quiesce::NvmeGone gone;
    bool done = false;
    (void)platform::wait_us_until(static_cast<uint64_t>(timeout_ms) * 1000ULL, 1000u, [&]() noexcept {
        const uint32_t now = d.bar0.rd32(kRegCsts);
        done = quiesce::nvme_shutdown_complete(now);
        return done || gone(now, now_usec());
    });
    const uint32_t took_ms = static_cast<uint32_t>((now_usec() - t0) / 1000ULL);
    reap_io_locked(d);
    if (done) {
        d.io.fail_issued();
        wake_done_locked(d);
    } else {
        (void)stop_dma_and_end_io_locked(d);
    }
    klog(MALUM_NVME_LOG " shutdown notification %s in %u ms (CSTS=0x%08x RTD3E=%u us limit=%u ms)\n",
         done ? "complete" : "TIMED OUT", took_ms, d.bar0.rd32(kRegCsts), rtd3e, timeout_ms);
    return done;
}

void quarantine_exposed_driver(NvmeDriver *drv, const char *reason) noexcept {
    const bool bme_stopped = static_cast<bool>(stop_controller_dma(*drv));
    __atomic_store_n(&drv->online, false, __ATOMIC_RELEASE);
    drv->info.online = false;
    __atomic_store_n(&drv->dma_quarantined, true, __ATOMIC_RELEASE);
    __atomic_store_n(&drv->dma_stop_pending, !bme_stopped, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_nvme, drv, __ATOMIC_RELEASE);
    }
    klog(MALUM_NVME_LOG " %s (bme_stopped=%u); retaining exposed DMA and guarding retry\n", reason,
         bme_stopped ? 1u : 0u);
}

/* Starts the controller. Before any DMA address is exposed, failure frees the driver cleanly.
 * Once ASQ/ACQ/HMB addresses have been exposed, failure stops DMA best-effort, retains the allocations, because
 * the drive has been told their addresses, and publishes the offline quarantined driver so retries cannot
 * re-enable hardware or duplicate g_nvme. */
bool start_controller(NvmeDriver *drv) noexcept {
    if (enable_controller_and_create_ioq(*drv) && nvme_identify_and_smart(*drv) &&
        configure_power_management(*drv) && setup_host_memory(*drv) &&
        !__atomic_load_n(&drv->needs_reset, __ATOMIC_ACQUIRE) && (drv->bar0.rd32(kRegCsts) & (1u << 1)) == 0u)
        return true;
    if (!__atomic_load_n(&drv->dma_exposed, __ATOMIC_ACQUIRE)) {
        klog(MALUM_NVME_LOG " NVMe controller init failed before DMA exposure\n");
        (void)stop_controller_dma(*drv);
        cleanup_driver(drv, DeviceDone::never_given());
        return false;
    }
    quarantine_exposed_driver(drv, "NVMe controller init/Identify failed after DMA exposure");
    return false;
}

/* What the chip's file has to find out for register_nvme(). */
struct Endpoint {
    MmioRegion rc; /* for DriveConfig and stop_controller_dma() */
    uint64_t bar0_pa;
    bool irq_wanted;
    uint32_t id; /* vendor, and device in the upper half */
    uint8_t link_gen;
    uint8_t link_width;
    uint16_t mps_bytes;
    uint16_t mrrs_bytes;
    bool ext_tag;
    uint8_t aspm;
};

/* Brings the link up if need be. True: there is an NVMe drive, it answers at bar0_pa, and it may reach memory. */
static bool find_drive(Endpoint &ep) noexcept;

bool register_nvme() noexcept {
    if (NvmeDriver *existing = __atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE)) return driver_online(*existing);

    Endpoint ep{};
    if (!find_drive(ep)) return false;

    auto *drv = static_cast<NvmeDriver *>(kpi_IOMallocData(sizeof(NvmeDriver)));
    if (!drv) return false;
    mem_zero(drv, sizeof(NvmeDriver));
    drv->lock = kpi_IOLockAlloc();
    drv->rc = ep.rc;
    drv->irq_wanted = ep.irq_wanted;
    drv->info.pcie_gen = ep.link_gen;
    drv->info.pcie_width = ep.link_width;
    drv->info.pcie_mps = ep.mps_bytes;
    drv->info.pcie_mrrs = ep.mrrs_bytes;
    drv->info.pcie_ext_tag = ep.ext_tag;
    drv->info.pcie_aspm = ep.aspm;
    drv->info.vendor_id = static_cast<uint16_t>(ep.id & 0xFFFFu);
    drv->info.device_id = static_cast<uint16_t>(ep.id >> 16);

    if (!drv->lock || !drv->bar0.map(ep.bar0_pa, kBar0Bytes) ||
        !drv->scratch_dma.alloc_combined(4096u, 4096u) ||
        !drv->slot_pages.alloc_combined(kIoSlots * kPrpPageSize, 4096u)) {
        klog(MALUM_NVME_LOG " Failed to map BAR0 @ 0x%llx or allocate DMA scratch\n", ep.bar0_pa);
        cleanup_driver(drv, DeviceDone::never_given());
        return false;
    }

    const uint32_t cap_lo = drv->bar0.rd32(kRegCapLo);
    const uint32_t cap_hi = drv->bar0.rd32(kRegCapHi);
    const uint64_t cap = static_cast<uint64_t>(cap_lo) | (static_cast<uint64_t>(cap_hi) << 32);
    /* FACT-05: verify 4 KiB host page support (CAP.MPSMIN == 0) and clamp I/O queue depth to CAP.MQES + 1. */
    const uint32_t mpsmin = static_cast<uint32_t>((cap >> 48) & 0xFu);
    const uint32_t mqes_entries = static_cast<uint32_t>(cap & 0xFFFFu) + 1u;
    const uint32_t cap_dstrd = static_cast<uint32_t>((cap >> 32) & 0xFu);
    const uint32_t cap_stride = 4u << cap_dstrd;
    const uint32_t io_q_depth = mqes_entries < kIoQDepth ? mqes_entries : kIoQDepth;
    if (cap_lo == 0xFFFFFFFFu || cap_hi == 0xFFFFFFFFu || mpsmin != 0u || io_q_depth < 2u ||
        cap_dstrd > 12u || kRegDoorbellBase + 3u * cap_stride + 4u > kBar0Bytes) {
        klog(MALUM_NVME_LOG " Unsupported controller CAP (MPSMIN=%u MQES+1=%u DSTRD=%u); aborting\n", mpsmin,
             mqes_entries, cap_dstrd);
        cleanup_driver(drv, DeviceDone::never_given());
        return false;
    }
    if (!init_queue_pair(drv->admin_q, 0u, kAdminQDepth) || !init_queue_pair(drv->io_q, 1u, io_q_depth)) {
        klog(MALUM_NVME_LOG " Failed to allocate NVMe DMA rings\n");
        cleanup_driver(drv, DeviceDone::never_given());
        return false;
    }
    const uint32_t active_io_slots = io_q_depth - 1u;
    drv->io.set_limit(active_io_slots);

    klog(MALUM_NVME_LOG " queues in memory of type 0x%02x (0x44 is write-combined)\n",
         memory_attribute(drv->io_q.sq_dma.as<const void>()));
    drv->info.nvme_version = drv->bar0.rd32(kRegVs);
    drv->db_stride_bytes = 4u << ((cap >> 32) & 0xFu);
    const uint32_t to_500ms = static_cast<uint32_t>((cap >> 24) & 0xFFu);
    drv->timeout_ms = (to_500ms ? to_500ms : 10u) * 500u;
    uint32_t pollers = 1u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_pollers", &pollers, sizeof(pollers));
    drv->io_poller_max = pollers < 1u ? 1u : pollers > active_io_slots ? active_io_slots : pollers;
    if (drv->io_poller_max != 1u) klog(MALUM_NVME_LOG " %u I/O waiters poll the CQ\n", drv->io_poller_max);
    uint32_t zeromap = 1u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_zeromap", &zeromap, sizeof(zeromap));
    drv->zeromap_enabled = zeromap != 0u;
    if (!drv->zeromap_enabled) klog(MALUM_NVME_LOG " zero-map DMA disabled (malum_nvme_zeromap=0)\n");

    uint32_t vptr_cache_arg = 1u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_vptr_cache", &vptr_cache_arg, sizeof(vptr_cache_arg));
    drv->vptr_cache_enabled = vptr_cache_arg != 0u;

    uint32_t posted_db_arg = 1u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_posted_db", &posted_db_arg, sizeof(posted_db_arg));
    drv->posted_db_enabled = posted_db_arg != 0u;
    if (drv->posted_db_enabled) {
        if (!drv->bar0_db.map_posted(ep.bar0_pa + kRegDoorbellBase, kBar0Bytes - kRegDoorbellBase)) {
            klog(MALUM_NVME_LOG " posted doorbell map failed; falling back to Device-nGnRnE BAR0\n");
        }
    }

    uint32_t fast_barriers_arg = 1u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_fast_barriers", &fast_barriers_arg, sizeof(fast_barriers_arg));
    drv->fast_barriers_enabled = fast_barriers_arg != 0u;

    uint32_t fast_4k_arg = 1u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_fast_4k", &fast_4k_arg, sizeof(fast_4k_arg));
    drv->fast_4k_enabled = fast_4k_arg != 0u;

    uint32_t dc_ivac_arg = 2u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_dc_ivac", &dc_ivac_arg, sizeof(dc_ivac_arg));
    drv->dc_ivac_mode = static_cast<uint8_t>(dc_ivac_arg > 2u ? 2u : dc_ivac_arg);

    uint32_t mdts_kb_arg = kDefaultMdtsCapKb;
    (void)kpi_PE_parse_boot_argn("malum_nvme_mdts_kb", &mdts_kb_arg, sizeof(mdts_kb_arg));
    if (mdts_kb_arg < kMinMdtsCapKb) mdts_kb_arg = kMinMdtsCapKb;
    if (mdts_kb_arg > kMaxMdtsCapKb) mdts_kb_arg = kMaxMdtsCapKb;
    drv->mdts_cap_kb = mdts_kb_arg;

    uint32_t apst_arg = 0u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_apst", &apst_arg, sizeof(apst_arg));
    drv->apst_keep_default = apst_arg != 0u;

    uint32_t unmap_arg = 1u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_unmap", &unmap_arg, sizeof(unmap_arg));
    drv->unmap_enabled = unmap_arg != 0u;

    uint32_t lowqd_spin_us = 1u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_lowqd_spin_us", &lowqd_spin_us, sizeof(lowqd_spin_us));
    drv->lowqd_spin.configure(lowqd_spin_us);
    if (drv->lowqd_spin.is_early_yield_only())
        klog(MALUM_NVME_LOG " low-QD FG read early-yield mode (0 us spin)\n");
    else if (drv->lowqd_spin.configured_us() != 0u)
        klog(MALUM_NVME_LOG " low-QD FG read predictive adaptive spin=%u us (cap=%u us)\n",
             drv->lowqd_spin.configured_us(), lowqd::kMaxSpinUs);

    if (!start_controller(drv)) return false;

    drv->tail_cfg = tail::Config{};
    drv->tail_cfg.hw_slots = active_io_slots;
    uint32_t bg_chunk_kb = 256u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_bg_chunk_kb", &bg_chunk_kb, sizeof(bg_chunk_kb));
    drv->tail_cfg.bg_chunk_bytes =
        tail::sanitize_chunk_bytes(bg_chunk_kb, drv->info.sector_bytes, drv->info.max_transfer_bytes);
    if (drv->tail_cfg.enabled()) {
        uint32_t v = 0u;
        if (kpi_PE_parse_boot_argn("malum_nvme_bg_fg_window", &v, sizeof(v)) && v >= 1u && v <= 4u)
            drv->tail_cfg.bg_fg_window = v;
        if (kpi_PE_parse_boot_argn("malum_nvme_fg_reserve", &v, sizeof(v)) && v <= 15u)
            drv->tail_cfg.fg_reserve = v;
        if (kpi_PE_parse_boot_argn("malum_nvme_fg_grace_us", &v, sizeof(v)) && v <= tail::kMaxFgGraceUs)
            drv->tail_cfg.fg_grace_us = v;
        if (kpi_PE_parse_boot_argn("malum_nvme_bg_starve_us", &v, sizeof(v)) && v >= 1000u && v <= 250000u)
            drv->tail_cfg.bg_starve_us = v;
        uint32_t pace_us = 0u;
        if (kpi_PE_parse_boot_argn("malum_nvme_bg_pace_us", &pace_us, sizeof(pace_us)))
            drv->tail_cfg.bg_pace_us = tail::sanitize_pace_us(pace_us);
        if (drv->tail_cfg.pace_enabled()) {
            if (kpi_PE_parse_boot_argn("malum_nvme_bg_credit_kb", &v, sizeof(v)) &&
                (v == 0u || (v >= 256u && v <= 8192u)))
                drv->tail_cfg.bg_credit_bytes = v * 1024u;
            if (kpi_PE_parse_boot_argn("malum_nvme_bg_credit_min_kb", &v, sizeof(v)) &&
                v >= tail::kMinChunkKb && v <= (drv->tail_cfg.bg_chunk_bytes / 1024u))
                drv->tail_cfg.bg_credit_min_bytes =
                    tail::sanitize_chunk_bytes(v, drv->info.sector_bytes, drv->tail_cfg.bg_chunk_bytes);
            if (kpi_PE_parse_boot_argn("malum_nvme_fg_target_us", &v, sizeof(v)) && v >= 100u && v <= 2000u)
                drv->tail_cfg.fg_target_us = v;
            if (kpi_PE_parse_boot_argn("malum_nvme_bg_debt_max_us", &v, sizeof(v)) &&
                v >= drv->tail_cfg.bg_pace_us && v <= 2000u)
                drv->tail_cfg.bg_debt_max_us = v;
            if (drv->tail_cfg.bg_debt_max_us < drv->tail_cfg.bg_pace_us)
                drv->tail_cfg.bg_debt_max_us = drv->tail_cfg.bg_pace_us;
            if (drv->tail_cfg.fg_recover_us > drv->tail_cfg.fg_target_us)
                drv->tail_cfg.fg_recover_us = drv->tail_cfg.fg_target_us / 2u;
        }
        drv->tail_pace.reset(drv->tail_cfg.bg_credit_bytes);
        klog(MALUM_NVME_LOG " adaptive write chunking enabled: chunk=%uKiB bg_win=%u fg_res=%u grace=%uus "
                            "starve=%uus pace=%uus credit=%uKiB min_chunk=%uKiB fg_tgt=%uus max_debt=%uus\n",
             drv->tail_cfg.bg_chunk_bytes / 1024u, drv->tail_cfg.bg_fg_window, drv->tail_cfg.fg_reserve,
             drv->tail_cfg.fg_grace_us, drv->tail_cfg.bg_starve_us, drv->tail_cfg.bg_pace_us,
             drv->tail_cfg.bg_credit_bytes / 1024u, drv->tail_cfg.bg_credit_min_bytes / 1024u,
             drv->tail_cfg.fg_target_us, drv->tail_cfg.bg_debt_max_us);
    }

    if (__atomic_load_n(&drv->needs_reset, __ATOMIC_ACQUIRE) ||
        (drv->bar0.rd32(kRegCsts) & (1u << 1)) != 0u) {
        quarantine_exposed_driver(drv, "NVMe controller fatal/invalid before online publication");
        return false;
    }
    __atomic_store_n(&drv->online, true, __ATOMIC_RELEASE);
    drv->info.online = true;
    __atomic_store_n(&g_nvme, drv, __ATOMIC_RELEASE);

    klog(MALUM_NVME_LOG " Online! PCIe1 Gen%u x%u %04x:%04x '%s' fw=%s %llu blks x %uB (%llu MiB) TRIM=%u "
                        "HMB=%u/%u "
                        "SMART=%u temp=%uC\n",
         drv->info.pcie_gen, drv->info.pcie_width, drv->info.vendor_id, drv->info.device_id, drv->info.model,
         drv->info.firmware, drv->info.total_blocks, drv->info.sector_bytes,
         (drv->info.total_blocks * drv->info.sector_bytes) >> 20, drv->info.supports_trim ? 1u : 0u,
         static_cast<uint32_t>(drv->info.hmb_bytes / hmb::kPageSize), drv->info.hmpre_pages,
         drv->info.smart.valid ? 1u : 0u,
         drv->info.smart.temperature_k > 273u ? (drv->info.smart.temperature_k - 273u) : 0u);

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!g_prov_meta.init(chip::kControllerClass, &kpi_gMetaClass_IOService, kProvInstanceSize,
                          meta_alloc_null) ||
        !g_blk_meta.init(chip::kDriveClass, &kpi_gMetaClass_IOBlockStorageDevice, kBlkInstanceSize,
                         meta_alloc_null)) {
        if (mod) kpi_OSMetaClass_postModLoad(mod);
        quarantine_exposed_driver(drv, "IOKit metaclass init failed");
        return false;
    }
    if (drv->info.smart.valid) {
        (void)smart::init_metaclass();
    }
    if (mod) kpi_OSMetaClass_postModLoad(mod);

    g_prov_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    g_blk_vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    g_prov_inst = kpi_IOMallocData(kProvInstanceSize);
    g_blk_inst = kpi_IOMallocData(kBlkInstanceSize);
    if (!g_prov_vptr || !g_blk_vptr || !g_prov_inst || !g_blk_inst) {
        quarantine_exposed_driver(drv, "IOKit object allocation failed");
        return false;
    }

    mem_zero(g_prov_inst, kProvInstanceSize);
    set_vslot(g_prov_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_prov_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_prov_vptr, kpi::kSlotGetMetaClass, prov_getMetaClass);
    auto *prov = static_cast<IOService *>(g_prov_inst);
    kpi_IOService_ctor(prov, g_prov_meta.as_meta());
    install_vptr(prov, g_prov_vptr);
    kpi_OSMetaClass_instanceConstructed(g_prov_meta.as_meta());
    if (!kpi_IOService_init(prov, nullptr)) {
        quarantine_exposed_driver(drv, "IOService provider init failed");
        return false;
    }
    kpi_IORegistryEntry_setName(prov, chip::kControllerClass, nullptr);
    kpi_IORegistryEntry_setPropStr(prov, "Model", drv->info.model);
    kpi_IORegistryEntry_setPropStr(prov, "Serial Number", drv->info.serial);
    kpi_IORegistryEntry_setPropStr(prov, "Firmware Revision", drv->info.firmware);
    kpi_IORegistryEntry_setPropU64(prov, "PCIeLinkGen", drv->info.pcie_gen, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "PCIeMPS", drv->info.pcie_mps, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "PCIeMRRS", drv->info.pcie_mrrs, 32u);
    kpi_IORegistryEntry_setPropBool(prov, "PCIeExtTag", drv->info.pcie_ext_tag);
    kpi_IORegistryEntry_setPropU64(prov, "LowQdSpinUs", drv->lowqd_spin.configured_us(), 32u);
    kpi_IORegistryEntry_setPropBool(prov, "MalumVptrCache", drv->vptr_cache_enabled);
    kpi_IORegistryEntry_setPropBool(prov, "MalumPostedDoorbell",
                                    drv->posted_db_enabled && drv->bar0_db.valid());
    kpi_IORegistryEntry_setPropBool(prov, "MalumFastBarriers", drv->fast_barriers_enabled);
    kpi_IORegistryEntry_setPropBool(prov, "MalumFast4kActive", drv->fast_4k_enabled);
    kpi_IORegistryEntry_setPropU64(prov, "MalumDcIvacMode", drv->dc_ivac_mode, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "MalumHmbActiveBytes", drv->info.hmb_bytes, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "MalumMdtsEffectiveBytes", drv->info.max_transfer_bytes, 32u);
    kpi_IORegistryEntry_setPropBool(prov, "MalumApstDisabled", drv->apst_disabled);
    kpi_IORegistryEntry_setPropU64(prov, "MalumUnmapMaxRanges",
                                   (drv->info.supports_trim && drv->unmap_enabled) ? kDsmMaxRanges : 0u, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "HMBPreferredPages", drv->info.hmpre_pages, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "HMBAllocatedPages", drv->info.hmb_bytes / hmb::kPageSize, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "TailChunkBytes", drv->tail_cfg.bg_chunk_bytes, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "TailFgGraceUs",
                                   drv->tail_cfg.enabled() ? drv->tail_cfg.fg_grace_us : 0u, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "TailBgFgWindow",
                                   drv->tail_cfg.enabled() ? drv->tail_cfg.bg_fg_window : 0u, 32u);
    publish_smart_props(prov, drv->info.smart);
    if (drv->info.smart.valid) g_smart_policy.mark_refreshed(static_cast<uint32_t>(now_usec() / 1000u));

    mem_zero(g_blk_inst, kBlkInstanceSize);
    set_vslot(g_blk_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_blk_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_blk_vptr, kpi::kSlotGetMetaClass, blk_getMetaClass);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoEjectMedia, blk_doEjectMedia);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoFormatMedia, blk_doFormatMedia);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoGetFormatCapacities, blk_doGetFormatCapacities);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoLockUnlockMedia, blk_doLockUnlockMedia);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoSynchronizeCache, blk_doSynchronizeCache);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetVendorString, blk_getVendor);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetProductString, blk_getProduct);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetRevisionString, blk_getRevision);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetAdditionalInfo, blk_getInfo);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportBlockSize, blk_reportBlockSize);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportEjectability, blk_reportEjectability);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportLockability, blk_reportLockability);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportMaxValidBlock, blk_reportMaxValidBlock);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportMediaState, blk_reportMediaState);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportPollRequirements, blk_reportPollReqs);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportRemovability, blk_reportRemovability);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportWriteProtection, blk_reportWriteProtection);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetWriteCacheState, blk_getWriteCache);
    set_vslot(g_blk_vptr, kpi::kSlotBlkSetWriteCacheState, blk_setWriteCache);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoAsyncReadWrite, blk_doAsyncReadWrite);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoSynchronize, blk_doSynchronize);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoDiscard, blk_doDiscard);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoUnmap, blk_doUnmap);

    auto *blk = static_cast<IOService *>(g_blk_inst);
    kpi_IOBlockStorageDevice_ctor(blk, g_blk_meta.as_meta());
    install_vptr(blk, g_blk_vptr);
    kpi_OSMetaClass_instanceConstructed(g_blk_meta.as_meta());
    if (!kpi_IOBlockStorageDevice_init(blk, nullptr)) { /* see usb_storage_rp1.cpp */
        quarantine_exposed_driver(drv, "IOBlockStorageDevice init failed");
        return false;
    }
    kpi_IORegistryEntry_setName(blk, chip::kDriveClass, nullptr);
    storage_props::publish(blk, {nullptr, drv->info.model, drv->info.firmware, drv->info.serial,
                                 "Solid State", "PCI-Express", "Internal"});
    const uint32_t sector_bytes = drv->info.sector_bytes;
    const uint64_t max_blks = sector_bytes ? (drv->info.max_transfer_bytes / sector_bytes) : 0ULL;
    const uint64_t max_bytes = max_blks * sector_bytes;
    if (max_bytes != 0ULL && max_blks != 0ULL) {
        kpi_IORegistryEntry_setPropU64(blk, "IOMaximumByteCountRead", max_bytes, 64u);
        kpi_IORegistryEntry_setPropU64(blk, "IOMaximumByteCountWrite", max_bytes, 64u);
        kpi_IORegistryEntry_setPropU64(blk, "IOMaximumBlockCountRead", max_blks, 64u);
        kpi_IORegistryEntry_setPropU64(blk, "IOMaximumBlockCountWrite", max_blks, 64u);
    }
    /* IOBlockStorageDriver copies these at start: Unmap routes APFS TRIM to doUnmap, and Force Unit Access
     * lets APFS issue per-write FUA (CDW12 bit 30) instead of full-drive DKIOCSYNCHRONIZECACHE flushes.
     * FUA only propagates NVMe CDW12 bit 30; it makes no claim of drive power-loss protection (PLP). */
    if (OSObject *feat = kpi_OSDictionary_withCapacity(3u)) {
        if (OSObject *unmap = kpi_OSBoolean_withBoolean(drv->info.supports_trim && drv->unmap_enabled))
            kpi_OSDictionary_setObject(feat, "Unmap", unmap); /* OSBoolean singletons: no release */
        if (OSObject *barrier = kpi_OSBoolean_withBoolean(true))
            kpi_OSDictionary_setObject(feat, "Barrier", barrier);
        if (OSObject *fua = kpi_OSBoolean_withBoolean(true))
            kpi_OSDictionary_setObject(feat, "Force Unit Access", fua);
        kpi_IORegistryEntry_setPropObj(blk, "IOStorageFeatures", feat);
        kpi_OSObject_release(feat);
    }
    if (drv->info.smart.valid) {
        const smart::Backend backend{
            drv,
            [](void *ctx, bool is_ns) noexcept -> const uint8_t * {
                auto *d = static_cast<NvmeDriver *>(ctx);
                if (!d) return nullptr;
                platform::ScopedIoLock guard(d->lock);
                if (!d->online) return nullptr;
                return is_ns ? d->namespace_id : d->controller_id;
            },
            [](void *ctx, uint8_t *out_buf, uint32_t copy_size,
               SmartHealth *summary_out) noexcept -> int32_t {
                auto *d = static_cast<NvmeDriver *>(ctx);
                if (!d) return kIOReturnOffline;
                bool refreshed = false;
                SmartHealth summary{};
                {
                    platform::ScopedIoLock guard(d->lock);
                    if (!d->online) return kIOReturnOffline;
                    if (!sample_health_locked(*d, smart::kHealthTimeoutUs, refreshed))
                        return kIOReturnIOError;
                    summary = d->info.smart;
                    if (out_buf && copy_size > 0u) {
                        const uint32_t n = copy_size > smart::kHealthSize ? smart::kHealthSize : copy_size;
                        mem_copy(out_buf, d->health.bytes, n);
                    }
                }
                if (summary_out) *summary_out = summary;
                if (refreshed && g_prov_inst) {
                    publish_smart_props(static_cast<IOService *>(g_prov_inst), summary);
                }
                return kIOReturnSuccess;
            },
        };
        (void)smart::publish(blk, g_blk_vptr, backend);
    }

    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !kpi_IOService_attach(prov, resources)) {
        quarantine_exposed_driver(drv, "IOService provider attach failed");
        return false;
    }
    kpi_IOService_start(prov, resources);
    if (!kpi_IOService_attach(blk, prov)) {
        quarantine_exposed_driver(drv, "IOBlockStorageDevice attach failed");
        return false;
    }
    kpi_IOService_start(blk, prov);

    const auto disk = probe_nvme_partitions(*drv);
    if (bootdev::publish_before_root(bootdev::Transport::Nvme, disk.hasApfs, disk.hasRoot, drv->info.model)) {
        g_publish_deferred = false;
        kpi_IOService_registerService(blk, 0u);
    } else {
        g_publish_deferred = true;
        klog(MALUM_NVME_LOG " drive is not the startup disk -> deferring registration until after root\n");
    }
    return true;
}

void root_device_resolved() noexcept {
    NvmeDriver *d = __atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE);
    if (d && driver_online(*d) && g_publish_deferred && g_blk_inst) {
        g_publish_deferred = false;
        klog(MALUM_NVME_LOG " root device resolved -> registering deferred NVMe drive now\n");
        kpi_IOService_registerService(static_cast<IOService *>(g_blk_inst), 0u);
    }
}

uint64_t registry_id() noexcept {
    return is_online() && g_blk_inst ? kpi_IORegistryEntry_getRegistryEntryID(g_blk_inst) : 0u;
}

/* macOS doesn't panic by itself when the drive it runs from is gone: it goes on for minutes while every program that
 * starts crashes. A thread of its own, because the driver gives the drive up with its lock held.
 *
 * The wait lets the first messages of the driver and of APFS out. On a Pi 5 the crashes begin 14 s after the loss, and
 * from then on there is more to print than the serial line can take. */
void lost_drive_thread(void *) noexcept {
    constexpr uint32_t kLookMs = 1000u, kMessagesMs = 5000u;
    while (is_online())
        kpi_IOSleep(kLookMs);
    kpi_IOSleep(kMessagesMs);
    /* A shutdown takes the drive offline as well. It goes on as always, even if the drive was lost before it. */
    if (__atomic_load_n(&g_has_root, __ATOMIC_ACQUIRE) && kpi_get_system_inshutdown() == 0) {
        diag::before_panic();
        kpi_panic("Malum: the startup drive (NVMe) stopped answering and was given up");
    }
    kpi_IOExitThread();
}

/* Can come more than once: if root can't be mounted, XNU looks for it again and may find another disk. */
void panic_when_lost(bool has_root) noexcept {
    __atomic_store_n(&g_has_root, has_root, __ATOMIC_RELEASE);
    if (!has_root || __atomic_exchange_n(&g_lost_thread_started, true, __ATOMIC_ACQ_REL)) return;
    if (!kpi_IOCreateThread(lost_drive_thread, nullptr))
        klog(MALUM_NVME_LOG " no thread: if this drive is lost, macOS goes on without it\n");
}

void poll_smart(uint32_t now_ms) noexcept {
    NvmeDriver *dp = __atomic_load_n(&g_nvme, __ATOMIC_ACQUIRE);
    if (!dp || !driver_online(*dp) || !g_prov_inst) return;
    if (!g_smart_policy.should_refresh(now_ms)) return;
    g_smart_policy.mark_refreshed(now_ms);

    NvmeSqe smart_cmd{};
    smart_cmd.opc = kAdminGetLogPage;
    smart_cmd.nsid = 0xFFFFFFFFu;
    smart_cmd.prp1 = platform::phys_to_dma(g_nvme->scratch_dma.phys);
    smart_cmd.cdw10 = 0x02u | (127u << 16);

    SmartHealth next{};
    bool ok = false;
    {
        platform::ScopedIoLock guard(g_nvme->lock);
        if (driver_online(*g_nvme)) {
            diag::poll_link(*g_nvme);
        }
        ok = submit_admin_cmd_locked(*g_nvme, smart_cmd, smart::kHealthTimeoutUs);
        if (ok) {
            platform::dsb_ld();
            smart::snapshot(g_nvme->health.bytes, g_nvme->scratch_dma.as<const volatile uint8_t>());
            g_nvme->health.available = true;
            g_nvme->health.next_us = now_usec() + smart::kRefreshIntervalUs;
            next = decode_smart_log(g_nvme->health.bytes);
            g_nvme->info.smart = next;
        }
    }
    if (!ok) return;
    publish_smart_props(static_cast<IOService *>(g_prov_inst), next);
    uint8_t prev_warn = 0u;
    if (g_smart_policy.warning_changed(next.critical_warning, prev_warn)) {
        klog(MALUM_NVME_LOG
             " SMART critical warning changed: 0x%02x -> 0x%02x (temp=%uC spare=%u%% used=%u%%)\n",
             prev_warn, next.critical_warning, temperature_c(next.temperature_k), next.avail_spare,
             next.pct_used);
    }
}

} // namespace malum::nvme
