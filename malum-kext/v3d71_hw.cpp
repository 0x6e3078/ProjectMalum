/* Broadcom VideoCore VII (V3D 7.1.7) hardware driver implementation. */

#include "v3d71_hw.hpp"
#include "malum_v3d_service.hpp"
#include "v3d_diagnostics.hpp"
#include "v3d_display_mapping.hpp"
#include "v3d_conversion.hpp"
#include "v3d_address_index.hpp"
#include "v3d_recovery.hpp"
#include "v3d_failure.hpp"
#include "v3d_mmu_fault.hpp"
#include "v3d_cl_walk.hpp"
#include "malum_platform.hpp"
#include "vc_mailbox.hpp"

#include "display_bcm2712.hpp"

namespace malum::v3d {

namespace {

/* Verified BCM2712 V3D 7.1.7 physical hardware map */
inline constexpr uint64_t kPmBasePhys = 0x107d200000ULL;
inline constexpr uint64_t kV3dHubPhys = 0x1002000000ULL;
inline constexpr uint64_t kV3dCore0Phys = 0x1002008000ULL;
inline constexpr uint64_t kV3dSmsPhys = 0x1002030800ULL;

/* Low-RAM V3D MMU arenas (below 0x08000000 initramfs and 0x40000000 XNU RAM) */
inline constexpr uint64_t kV3dScratchPhys = 0x06001000ULL; /* 4 KiB illegal-addr scratch, guard page */
inline constexpr uint64_t kV3dPtPhys = 0x06400000ULL;      /* 4 MiB flat 1-level PT */
inline constexpr uint32_t kV3dPtBytes = 4u * 1024u * 1024u;
inline constexpr uint32_t kV3dPtEntries = kV3dPtBytes / 4u; /* 1M x 4 KiB = 4 GiB VA */

/* PM_GRAFX_2712 */
inline constexpr uint32_t kPmPassword = 0x5a000000u;
inline constexpr uint32_t kPmGrafx2712 = 0x304u;
inline constexpr uint32_t kPmV3dRstn = (1u << 6);

/* V3D 7.1 HUB registers */
inline constexpr uint32_t kHubIdent0 = 0x00008u;
inline constexpr uint32_t kHubIdent1 = 0x0000cu;
inline constexpr uint32_t kHubIdent2 = 0x00010u;
inline constexpr uint32_t kHubIdent3 = 0x00014u;
inline constexpr uint32_t kHubIntSts = 0x00050u;
inline constexpr uint32_t kHubIntClr = 0x00058u;
inline constexpr uint32_t kHubIntMskSet = 0x00060u;
inline constexpr uint32_t kHubIntMskClr = 0x00064u;
inline constexpr uint32_t kHubIntTfuC = (1u << 1);
inline constexpr uint32_t kHubIntMmuCap = (1u << 3);
inline constexpr uint32_t kHubIntMmuPti = (1u << 4);
inline constexpr uint32_t kHubIntMmuWrv = (1u << 5);
inline constexpr uint32_t kHubIntMmuErr = kHubIntMmuWrv | kHubIntMmuPti | kHubIntMmuCap;
inline constexpr uint32_t kHubIrqMask = kHubIntTfuC | kHubIntMmuErr;

/* BCM2712 V3D 7.1 GIC-400 SPIs (bcm2712-rpi-5-b.dtb + Linux drivers/gpu/drm/v3d/v3d_irq.c):
 *   source 0: HUB   (TFU + MMU) = GIC_SPI 250 -> GIC INTID 282
 *   source 1: CORE0 (CL + CSD)  = GIC_SPI 249 -> GIC INTID 281 */
inline constexpr uint32_t kV3dHubIntId = 282u;
inline constexpr uint32_t kV3dCore0IntId = 281u;
inline constexpr uint32_t kDefaultIrqFastSpinUs = 200u;
inline constexpr uint32_t kDefaultQueueSpinUs = 60u;
inline constexpr uint32_t kDefaultWaitSpinUs = 50u;

/* V3D 7.1 TFU registers (HUB offsets) */
inline constexpr uint32_t kTfuCs = 0x00700u;
inline constexpr uint32_t kTfuIcfg = 0x00708u;
inline constexpr uint32_t kTfuIia = 0x0070cu;
inline constexpr uint32_t kTfuIca = 0x00710u;
inline constexpr uint32_t kTfuIis = 0x00714u;
inline constexpr uint32_t kTfuIua = 0x00718u;
inline constexpr uint32_t kTfuIoc = 0x0071cu;
inline constexpr uint32_t kTfuIoa = 0x00720u;
inline constexpr uint32_t kTfuIos = 0x00724u;
inline constexpr uint32_t kTfuCoef0 = 0x00728u;
inline constexpr uint32_t kTfuCoef1 = 0x0072cu;
inline constexpr uint32_t kTfuCoef2 = 0x00730u;
inline constexpr uint32_t kTfuCoef3 = 0x00734u;
inline constexpr uint32_t kTfuIcfgIoc = (1u << 0);

/* V3D 7.1 MMU registers (HUB offsets) */
inline constexpr uint32_t kMmucControl = 0x01000u;
inline constexpr uint32_t kMmucEnable = (1u << 0);
inline constexpr uint32_t kMmucFlush = (1u << 1);
inline constexpr uint32_t kMmucFlushing = (1u << 2);
inline constexpr uint32_t kMmuCtl = 0x01200u;
inline constexpr uint32_t kMmuCtlEnable = (1u << 0);
inline constexpr uint32_t kMmuCtlTlbClear = (1u << 2);
inline constexpr uint32_t kMmuCtlTlbClearing = (1u << 7);
inline constexpr uint32_t kMmuCtlWrvInt = (1u << 10);
inline constexpr uint32_t kMmuCtlWrvAbort = (1u << 11);
inline constexpr uint32_t kMmuCtlPtiEnable = (1u << 16);
inline constexpr uint32_t kMmuCtlPtiInt = (1u << 18);
inline constexpr uint32_t kMmuCtlPtiAbort = (1u << 19);
inline constexpr uint32_t kMmuCtlCapInt = (1u << 25);
inline constexpr uint32_t kMmuCtlCapAbort = (1u << 26);
inline constexpr uint32_t kMmuPtPaBase = 0x01204u;
inline constexpr uint32_t kMmuIllegalAddr = 0x01230u;
inline constexpr uint32_t kMmuIllegalEnable = (1u << 31);
inline constexpr uint32_t kMmuVioAddr = 0x01234u;
inline constexpr uint32_t kMmuDebugInfo = 0x01238u;

/* V3D 7.1 CORE0 registers */
inline constexpr uint32_t kCtlIdent0 = 0x00000u;
inline constexpr uint32_t kCtlIdent1 = 0x00004u;
inline constexpr uint32_t kCtlIdent2 = 0x00008u;
inline constexpr uint32_t kCtlSlcaCtl = 0x00024u;
inline constexpr uint32_t kCtlL2tcaCtl = 0x00030u;
inline constexpr uint32_t kCtlL2tFlSta = 0x00034u;
inline constexpr uint32_t kCtlL2tFlEnd = 0x00038u;
inline constexpr uint32_t kCtlIntSts = 0x00050u;
inline constexpr uint32_t kCtlIntClr = 0x00058u;
inline constexpr uint32_t kCtlIntMskSet = 0x00060u;
inline constexpr uint32_t kCtlIntMskClr = 0x00064u;
inline constexpr uint32_t kIntFrDone = (1u << 0);
inline constexpr uint32_t kIntFlDone = (1u << 1);
inline constexpr uint32_t kIntOutOMem = (1u << 2);
inline constexpr uint32_t kIntCsdDoneV7 = (1u << 6);
inline constexpr uint32_t kCoreIrqMask = kIntFrDone | kIntFlDone | kIntOutOMem | kIntCsdDoneV7;

/* V3D 7.1 CLE registers (CORE0 offsets) */
inline constexpr uint32_t kCleCt0Cs = 0x00100u;
inline constexpr uint32_t kCleCt1Cs = 0x00104u;
inline constexpr uint32_t kCleCt0Ea = 0x00108u;
inline constexpr uint32_t kCleCt0Ca = 0x00110u;
/* CT1 registers sit 4 bytes above their CT0 twins, as CS, QBA and QEA do here */
inline constexpr uint32_t kCleCt1Ea = kCleCt0Ea + 4u;
inline constexpr uint32_t kCleCt1Ca = kCleCt0Ca + 4u;
inline constexpr uint32_t kCleCt0Qts = 0x0015cu;
inline constexpr uint32_t kCleCt0Qba = 0x00160u;
inline constexpr uint32_t kCleCt1Qba = 0x00164u;
inline constexpr uint32_t kCleCt0Qea = 0x00168u;
inline constexpr uint32_t kCleCt1Qea = 0x0016cu;
inline constexpr uint32_t kCleCt0Qma = 0x00170u;
inline constexpr uint32_t kCleCt0Qms = 0x00174u;
inline constexpr uint32_t kPtbBpca = 0x00300u;
inline constexpr uint32_t kPtbBpcs = 0x00304u;
inline constexpr uint32_t kPtbBpoa = 0x00308u;
inline constexpr uint32_t kPtbBpos = 0x0030cu;

/* V3D 7.1 CSD registers (CORE0 offsets) */
inline constexpr uint32_t kCsdStatus = 0x00900u;
inline constexpr uint32_t kCsdQueuedCfg0 = 0x00930u;
inline constexpr uint32_t kCsdQueuedCfg7 = 0x0094cu;

inline constexpr uint32_t kMaxBos = 8192u;
/* One hole per buffer at most (v3d_page_arena.hpp), so a release is always recorded. With 512,
 * a desktop running the iOS Simulator filled the table; each release after that dropped its
 * addresses, the 4 GiB window filled up while 0.5 GiB was in use, and every buffer larger than
 * the holes left was refused until a reboot. 64 KiB. */
inline constexpr uint32_t kMaxFreeSpans = kMaxBos;
inline constexpr size_t kMaxBoBytes =
    1024u * 1024u * 1024u; /* one buffer (Geekbench's Feature Matching: 547 MB) */

enum BoKind : uint8_t {
    kBoKindAlloc = 0,
    kBoKindIOSurface = 1,
    kBoKindPhys = 2,
};

/* Why the last buffer could not be made or imported (g.lock). A client only sees
 * kIOReturnNoMemory / kIOReturnNotFound, so the reason goes to the log. */
enum class BoFailure : uint8_t {
    kNone,
    kOffline,
    kSize,
    kHandles,
    kSlots,
    kAddress,
    kPages,
    kUnwired,
    kMemory,
    kSurfaceRoot,
    kSurface,
    kDescriptor,
};

const char *bo_failure_name(BoFailure why) noexcept {
    switch (why) {
    case BoFailure::kNone:
        return "unknown";
    case BoFailure::kOffline:
        return "GPU offline";
    case BoFailure::kSize:
        return "size out of range";
    case BoFailure::kHandles:
        return "handles exhausted";
    case BoFailure::kSlots:
        return "buffer table full";
    case BoFailure::kAddress:
        return "no GPU address range";
    case BoFailure::kPages:
        return "physical pages not resolved";
    case BoFailure::kUnwired:
        return "surface memory could not be wired";
    case BoFailure::kMemory:
        return "no memory";
    case BoFailure::kSurfaceRoot:
        return "no IOSurfaceRoot";
    case BoFailure::kSurface:
        return "surface not found for this task";
    case BoFailure::kDescriptor:
        return "surface has no memory descriptor";
    }
    return "unknown";
}

using BufferPages = PageArena<kV3dPtEntries, kMaxFreeSpans>;
using BufferIndex = AddressIndex<BufferPages, kMaxBos>;
static_assert(BufferIndex::extent == kV3dPtEntries * PageTable::unit);

struct BoEntry {
    bool used;
    uint8_t kind;
    bool prepared;
    uint8_t pins;              /* uAPI v2: queued/running jobs that reference this BO */
    bool cpu_mapped;           /* D4: true if CPU has mapped this BO (IOSurface or IOConnectMapMemory) */
    bool tile_scratch_cleaned; /* D4: true after initial pre-sync of pure qma/qts binner scratch BO */
    uint32_t handle;
    uint32_t gpu_va;
    uint32_t num_pages_4k;
    uint32_t va_alloc_pages;
    size_t size_bytes;
    IOBufferMemoryDescriptor *mem;
    IOSurface *iosurf;
    IOMemoryDescriptor *ext_md;
    IOMemoryMap *iomap;
    void *kvaddr;
    uintptr_t owner; /* opaque user-client id; kKernelOwner for driver-internal BOs */
    IOSurface *scanout_source;
    uint32_t scanout_pitch;
    /* A destroyed buffer (used = false) keeps its slot and memory until the GPU has forgotten its address. */
    bool lent;
    uint32_t next_lent;  /* slot + 1, 0 at the end */
    uint64_t lent_until; /* the mapping change that removed it */
};

struct IrqState {
    bool enabled;             /* both HUB (282) and CORE0 (281) IRQs registered and active */
    bool relay_armed;         /* EL2 SPI relay HVC accepted for INTIDs 281 & 282 */
    uint32_t fast_spin_us;    /* bounded masked-IRQ spin before sleeping (default 200 us) */
    IOService *nub;           /* retained /arm-io/v3d AppleARMIODevice */
    IOSimpleLock *lock;       /* spinlock synchronizing ISR & waiter (always taken with IRQs masked) */
    uint32_t pending_hub;     /* latched HUB INT_STS bits */
    uint32_t pending_core;    /* latched CORE0 INT_STS bits */
    uint32_t wait_hub_mask;   /* HUB bits current waiter is blocked on */
    uint32_t wait_core_mask;  /* CORE0 bits current waiter is blocked on */
    uint32_t armed_hub_mask;  /* HUB bits ISR is currently allowed to consume */
    uint32_t armed_core_mask; /* CORE0 bits ISR is currently allowed to consume */
    bool waiting;             /* true while waiter is armed on wait_event */
    uint32_t wait_event;      /* XNU wait_event_t address */
    uint64_t hub_irqs;
    uint64_t core_irqs;
    uint64_t wakes;
    uint64_t fast_hits;
    uint64_t irq_waits;
    uint64_t timeouts;
};

struct ClearStats {
    uint64_t count, bytes, us;

    void add(uint64_t size, uint64_t time) noexcept {
        __atomic_add_fetch(&count, 1u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&bytes, size, __ATOMIC_RELAXED);
        __atomic_add_fetch(&us, time, __ATOMIC_RELAXED);
    }
};

struct State {
    bool online;
    Recovery recovery;
    TileReserve tiles;
    uintptr_t direct_owner; /* client whose direct (v1) job is running, 0 if none (lock) */
    MappingChanges mappings;
    IOLock *lock;    /* protects BO table, VA allocator, pins (never held across HW execution) */
    IOLock *hw_lock; /* serializes ALL V3D hardware registers (lock order: hw_lock > lock) */
    MmioRegion pm;
    MmioRegion sms;
    MmioRegion hub;
    MmioRegion core0;
    MmioRegion pt_map;
    MmioRegion scratch_map;
    volatile uint32_t *pt;

    uint32_t hub_ident0, hub_ident1, hub_ident2, hub_ident3;
    uint32_t core_ident0, core_ident1, core_ident2;
    uint32_t mmu_debug;
    uint32_t ver, iprev, ncores, nslc, qups, total_qpus, va_width, pa_width;

    BufferPages pages;
    BufferIndex *addresses;
    uint32_t next_handle;
    BoEntry *bos;
    int16_t *handle_hint;   /* direct-mapped (handle & (kMaxBos-1)) -> slot hint */
    uint32_t bo_active_end; /* exclusive upper bound of used slots in bos[] */
    uint32_t live_bos;      /* written under lock, read atomically by query_perf_stats */
    uint32_t lent_head;     /* destroyed buffers, oldest first: slot + 1, 0 if none (lock; read atomically) */
    uint32_t lent_tail;
    uint64_t lent_bytes;  /* lock; read atomically */
    BoFailure bo_failure; /* lock */
    uint64_t bo_failures; /* client CREATE/IMPORT requests that failed */
    IOSurfaceRoot *surface_root;
    DisplayMapping scanouts[2][MALUM_DISPLAY_BUFFERS]; /* display, scanout buffer index */
    /* Scanout telemetry: TFU jobs whose output is the HDMI framebuffer BO, i.e. the
     * WindowServer present path (Metal commit -> TFU -> FB). */
    uint64_t fb_presents;
    uint64_t fb_last_present_us;
    uint32_t fb_last_ios;

    uint64_t tfu_jobs, cl_jobs, csd_jobs;
    uint32_t self_test_pass, self_test_mbps;
    uint32_t csd_self_test_pass, csd_gflops_x10;
    IrqState irq;
    SoftFaults soft; /* hw_lock */
    bool d4_opt_enabled;
    bool pipe_enabled;
    uint32_t qspin_us;
    uint32_t wspin_us;
    uint64_t pipe_hits;
    uint64_t d4_skipped_syncs;
    uint64_t d4_skipped_bytes;
    uint64_t busy_cl_us;
    uint64_t busy_csd_us;
    uint64_t busy_tfu_us;
    uint64_t bin_us, render_us, clean_us, clean_bytes;
    CleanStats clean[kCleanCallers];
    uint64_t bo_alloc_bytes;
    bool bo_uncached;  /* malum_bo_cache=0 */
    ClearStats clears; /* new buffers; atomic */
};

State g{};

/* What the hardware showed when a job failed, read before any reset. The first cause
 * wins; it travels with the job's binning state, so a job binned ahead keeps its own. */
struct FailNote {
    uint8_t reason; /* MalumJobFailure */
    uint8_t flags;  /* MALUM_FAILF_MOVING */
    bool regs;      /* the registers below were read */
    uint32_t csts, hsts;
    uint32_t ct0cs, ct1cs, ct0ca, ct1ca, ct0ea, ct1ea;
    uint32_t int_sts, hub_sts, mmu_ctl, vio, bpca, bpcs;
    uint64_t phase_us;
    /* a stopped render list: where CT1CA lies (ClWhere) and the buffer holding it */
    uint8_t where;
    uint32_t where_handle, where_offset;
};

enum : uint8_t { kProbeNone = 0, kProbeCt0 = 1, kProbeCt1 = 2 };

void note_failure(FailNote &n, uint8_t reason, uint32_t csts, uint32_t hsts, uint64_t phase_us,
                  uint8_t probe = kProbeNone) noexcept {
    if (n.reason) return;
    n.reason = reason;
    n.csts = csts;
    n.hsts = hsts;
    n.phase_us = phase_us;
    if (!g.online || g.recovery.blocked()) return; /* the core may not answer */
    n.regs = true;
    n.ct0cs = g.core0.rd32(kCleCt0Cs);
    n.ct1cs = g.core0.rd32(kCleCt1Cs);
    n.ct0ca = g.core0.rd32(kCleCt0Ca);
    n.ct1ca = g.core0.rd32(kCleCt1Ca);
    n.ct0ea = g.core0.rd32(kCleCt0Ea);
    n.ct1ea = g.core0.rd32(kCleCt1Ea);
    n.int_sts = g.core0.rd32(kCtlIntSts);
    n.bpca = g.core0.rd32(kPtbBpca);
    n.bpcs = g.core0.rd32(kPtbBpcs);
    n.hub_sts = g.hub.rd32(kHubIntSts);
    n.mmu_ctl = g.hub.rd32(kMmuCtl);
    n.vio = g.hub.rd32(kMmuVioAddr);
    if (probe == kProbeNone) return;
    /* a timed-out list that still advances was slow, one that does not is stuck */
    udelay(1000u);
    const bool moved =
        (probe & kProbeCt0) ? g.core0.rd32(kCleCt0Ca) != n.ct0ca : g.core0.rd32(kCleCt1Ca) != n.ct1ca;
    if (moved) n.flags |= MALUM_FAILF_MOVING;
}

ReleasedRanges<32> g_released; /* g.lock */

// Sample time before status so a descheduled thread still observes completion.
bool await_clear(MmioRegion &bank, uint32_t reg, uint32_t mask) noexcept {
    const auto start = now_usec();
    do {
        const auto elapsed = now_usec() - start;
        if (!(bank.rd32(reg) & mask)) return true;
        if (elapsed >= 50000u) return false;
        __asm__ volatile("yield" ::: "memory");
    } while (true);
}

bool mmu_flush_all() noexcept {
    g.hub.wr32(kMmucControl, kMmucFlush | kMmucEnable);
    if (!await_clear(g.hub, kMmucControl, kMmucFlushing)) {
        klog("[malum:gpu] MMUC flush timeout (ctrl=0x%08x)\n", g.hub.rd32(kMmucControl));
        return false;
    }
    const uint32_t ctl = g.hub.rd32(kMmuCtl);
    g.hub.wr32(kMmuCtl, ctl | kMmuCtlTlbClear);
    if (!await_clear(g.hub, kMmuCtl, kMmuCtlTlbClearing)) {
        klog("[malum:gpu] MMU TLB clear timeout (ctl=0x%08x)\n", g.hub.rd32(kMmuCtl));
        return false;
    }
    return true;
}

void invalidate_gpu_caches() noexcept {
    g.core0.wr32(kCtlL2tcaCtl, (1u << 0));
    g.core0.wr32(kCtlSlcaCtl, (0xfu << 24) | (0xfu << 16) | (0xfu << 8) | 0xfu);
}

bool clean_gpu_caches() noexcept {
    return finish_writes([](uint32_t command, uint32_t busy) {
        g.core0.wr32(kCtlL2tcaCtl, command);
        if (await_clear(g.core0, kCtlL2tcaCtl, busy)) return true;
        klog("[malum:gpu] cache command 0x%x timed out\n", command);
        return false;
    });
}

inline int64_t el2_spi_relay_set(uint32_t intid, bool enable) noexcept {
    register uint64_t x0 __asm__("x0") = 0x77770008ULL;
    register uint64_t x1 __asm__("x1") = intid;
    register uint64_t x2 __asm__("x2") = enable ? 1ULL : 0ULL;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return static_cast<int64_t>(x0);
}

inline uint64_t make_deadline_us(uint64_t timeout_us) noexcept {
    uint64_t now = 0, delta = 0;
    kpi_clock_get_uptime(&now);
    kpi_nanoseconds_to_absolutetime(timeout_us * 1000ULL, &delta);
    return now + delta;
}

void v3d_hub_isr(OSObject *, void *, IOService *, int) noexcept {
    if (!g.irq.lock) return;
    kpi_IOSimpleLockLock(g.irq.lock);
    const uint32_t armed = g.irq.armed_hub_mask;
    const uint32_t sts = armed ? (g.hub.rd32(kHubIntSts) & armed) : 0u;
    bool wake = false;
    if (sts != 0u) {
        g.hub.wr32(kHubIntClr, sts);
        g.irq.hub_irqs++;
        g.irq.pending_hub |= sts;
        if (g.irq.waiting && (g.irq.pending_hub & g.irq.wait_hub_mask) != 0u) {
            g.irq.waiting = false;
            g.core0.wr32(kCtlIntMskSet, kCoreIrqMask);
            g.hub.wr32(kHubIntMskSet, kHubIrqMask);
            g.irq.wakes++;
            wake = true;
        }
    }
    kpi_IOSimpleLockUnlock(g.irq.lock);
    if (wake) {
        (void)kpi_thread_wakeup_prim(&g.irq.wait_event, /*oneThread=*/true, kThreadAwakened);
    }
}

void v3d_core_isr(OSObject *, void *, IOService *, int) noexcept {
    if (!g.irq.lock) return;
    kpi_IOSimpleLockLock(g.irq.lock);
    const uint32_t armed = g.irq.armed_core_mask;
    const uint32_t sts = armed ? (g.core0.rd32(kCtlIntSts) & armed) : 0u;
    bool wake = false;
    if (sts != 0u) {
        g.core0.wr32(kCtlIntClr, sts);
        g.irq.core_irqs++;
        g.irq.pending_core |= sts;
        if (g.irq.waiting && (g.irq.pending_core & g.irq.wait_core_mask) != 0u) {
            g.irq.waiting = false;
            g.core0.wr32(kCtlIntMskSet, kCoreIrqMask);
            g.hub.wr32(kHubIntMskSet, kHubIrqMask);
            g.irq.wakes++;
            wake = true;
        }
    }
    kpi_IOSimpleLockUnlock(g.irq.lock);
    if (wake) {
        (void)kpi_thread_wakeup_prim(&g.irq.wait_event, /*oneThread=*/true, kThreadAwakened);
    }
}

/* Keep V3D interrupt lines masked by default; wait_v3d_events unmasks them only if a job
 * outlasts the bounded fast-spin window and needs to sleep. */
void apply_v3d_irq_masks() noexcept {
    if (g.irq.enabled && g.irq.lock) {
        const bool prev = kpi_ml_set_interrupts_enabled(false);
        kpi_IOSimpleLockLock(g.irq.lock);
        g.hub.wr32(kHubIntMskSet, 0xffffffffu);
        g.core0.wr32(kCtlIntMskSet, 0xffffffffu);
        g.hub.wr32(kHubIntClr, 0xffffffffu);
        g.core0.wr32(kCtlIntClr, 0xffffffffu);
        g.irq.pending_hub = 0u;
        g.irq.pending_core = 0u;
        g.irq.wait_hub_mask = 0u;
        g.irq.wait_core_mask = 0u;
        g.irq.armed_hub_mask = 0u;
        g.irq.armed_core_mask = 0u;
        g.irq.waiting = false;
        kpi_IOSimpleLockUnlock(g.irq.lock);
        kpi_ml_set_interrupts_enabled(prev);
    } else {
        g.hub.wr32(kHubIntMskSet, 0xffffffffu);
        g.core0.wr32(kCtlIntMskSet, 0xffffffffu);
        g.hub.wr32(kHubIntClr, 0xffffffffu);
        g.core0.wr32(kCtlIntClr, 0xffffffffu);
    }
}

void clear_irq_state(uint32_t core_mask, uint32_t hub_mask) noexcept {
    /* V3D IRQs are masked and armed_*_mask == 0 whenever we are outside wait_v3d_events sleep,
     * and g.hw_lock serializes all HW register writes, so no ISR can race here. */
    if (core_mask) {
        g.core0.wr32(kCtlIntClr, core_mask);
        g.irq.pending_core &= ~core_mask;
    }
    if (hub_mask) {
        g.hub.wr32(kHubIntClr, hub_mask);
        g.irq.pending_hub &= ~hub_mask;
    }
}

/* Wait for any bit in core_mask (CORE0) or hub_mask (HUB).
 * With hardware IRQs registered: keeps V3D IRQs masked during a bounded tight spin
 * (default 200 us) so short BCL/TFU/CSD/RCL phases complete with zero GIC/EL2 traps and
 * sub-microsecond latency. If the job exceeds fast_spin_us, unmasks only the waited bits
 * under g.irq.lock and sleeps cleanly until v3d_core_isr / v3d_hub_isr wakes us or
 * deadline_abs expires, then re-masks before returning. */
bool wait_hw_events(uint32_t core_mask, uint32_t hub_mask, uint64_t deadline_abs, uint32_t poll_timeout_us,
                    uint32_t &out_core, uint32_t &out_hub) noexcept {
    out_core = 0u;
    out_hub = 0u;

    if (!g.irq.enabled || !g.irq.lock) {
        const uint64_t start = now_usec();
        for (;;) {
            const uint64_t now = now_usec(); /* before the status, as below */
            const uint32_t h = hub_mask ? (g.hub.rd32(kHubIntSts) & hub_mask) : 0u;
            const uint32_t c = core_mask ? (g.core0.rd32(kCtlIntSts) & core_mask) : 0u;
            if ((c | h) != 0u) {
                if (c) g.core0.wr32(kCtlIntClr, c);
                if (h) g.hub.wr32(kHubIntClr, h);
                out_core = c;
                out_hub = h;
                return true;
            }
            if ((now - start) >= poll_timeout_us) return false;
            __asm__ volatile("yield" ::: "memory");
        }
    }

    const uint32_t spin_us = g.irq.fast_spin_us;
    const uint64_t spin_start = now_usec();
    for (;;) {
        const uint32_t c = core_mask ? (g.core0.rd32(kCtlIntSts) & core_mask) : 0u;
        const uint32_t h = hub_mask ? (g.hub.rd32(kHubIntSts) & hub_mask) : 0u;
        if ((c | h) != 0u) {
            if (c) g.core0.wr32(kCtlIntClr, c);
            if (h) g.hub.wr32(kHubIntClr, h);
            out_core = c;
            out_hub = h;
            g.irq.fast_hits++;
            return true;
        }
        if (spin_us == 0u || (now_usec() - spin_start) >= spin_us) break;
        __asm__ volatile("yield" ::: "memory");
    }

    auto consume_locked = [&]() noexcept -> bool {
        if (core_mask) {
            const uint32_t hw = g.core0.rd32(kCtlIntSts) & core_mask;
            if (hw) {
                g.core0.wr32(kCtlIntClr, hw);
                g.irq.pending_core |= hw;
            }
        }
        if (hub_mask) {
            const uint32_t hw = g.hub.rd32(kHubIntSts) & hub_mask;
            if (hw) {
                g.hub.wr32(kHubIntClr, hw);
                g.irq.pending_hub |= hw;
            }
        }
        const uint32_t c = g.irq.pending_core & core_mask;
        const uint32_t h = g.irq.pending_hub & hub_mask;
        if ((c | h) != 0u) {
            g.irq.pending_core &= ~c;
            g.irq.pending_hub &= ~h;
            out_core = c;
            out_hub = h;
            return true;
        }
        return false;
    };

    auto disarm_locked = [&]() noexcept {
        g.irq.waiting = false;
        g.irq.wait_core_mask = 0u;
        g.irq.wait_hub_mask = 0u;
        g.irq.armed_core_mask = 0u;
        g.irq.armed_hub_mask = 0u;
        g.core0.wr32(kCtlIntMskSet, kCoreIrqMask);
        g.hub.wr32(kHubIntMskSet, kHubIrqMask);
    };

    g.irq.irq_waits++;
    for (;;) {
        const bool prev = kpi_ml_set_interrupts_enabled(false);
        kpi_IOSimpleLockLock(g.irq.lock);
        uint64_t now_abs = 0; /* before the status: a job that finished by then is never called late */
        kpi_clock_get_uptime(&now_abs);
        if (consume_locked()) {
            disarm_locked();
            kpi_IOSimpleLockUnlock(g.irq.lock);
            kpi_ml_set_interrupts_enabled(prev);
            return true;
        }
        if (now_abs >= deadline_abs) {
            disarm_locked();
            g.irq.timeouts++;
            kpi_IOSimpleLockUnlock(g.irq.lock);
            kpi_ml_set_interrupts_enabled(prev);
            return false;
        }
        g.irq.wait_core_mask = core_mask;
        g.irq.wait_hub_mask = hub_mask;
        g.irq.armed_core_mask = core_mask;
        g.irq.armed_hub_mask = hub_mask;
        g.irq.waiting = true;
        const int wr = kpi_assert_wait_deadline(&g.irq.wait_event, kThreadUnint, deadline_abs);
        if (core_mask) g.core0.wr32(kCtlIntMskClr, core_mask);
        if (hub_mask) g.hub.wr32(kHubIntMskClr, hub_mask);
        kpi_IOSimpleLockUnlock(g.irq.lock);
        kpi_ml_set_interrupts_enabled(prev);

        if (wr == kThreadWaiting) {
            (void)kpi_thread_block(nullptr);
        }
    }
}

/* Called between waits, IRQs disarmed. Writing MMU_CTL back as read (without the TLB clear
 * command) leaves its control bits as they are and acknowledges the latched fault status, as
 * mmu_flush_all's write does between jobs; without it the status would raise the next wait. */
void acknowledge_page_fault(uint32_t ctl) noexcept {
    g.hub.wr32(kMmuCtl, ctl & ~kMmuCtlTlbClear);
    g.hub.wr32(kHubIntClr, kHubIntMmuPti);
}

/* A page-table fault of a running control list (v3d_mmu_fault.hpp): takes it out of h;
 * true when nothing else is left to report and the wait goes on. */
bool absorb_page_fault(uint32_t core_mask, uint32_t c, uint32_t &h) noexcept {
    const bool cl = (core_mask & (kIntFrDone | kIntFlDone)) != 0u;
    if (!g.soft.absorbable(h, kHubIntMmuPti, kHubIntMmuErr, cl)) return false;
    const uint32_t ctl = g.hub.rd32(kMmuCtl);
    const uint32_t vio = g.hub.rd32(kMmuVioAddr);
    acknowledge_page_fault(ctl);
    h &= ~kHubIntMmuPti;
    g.soft.take();
    g.soft.address = fault_address(vio, g.va_width);
    g.soft.phase = fault_phase_bits((core_mask & kIntFrDone) != 0u, (core_mask & kIntFlDone) != 0u,
                                    (core_mask & kIntCsdDoneV7) != 0u);
    uint64_t held = 0;
    if (g.soft.log.admit(now_usec(), held)) {
        klog("[malum:gpu] MMU fault absorbed: pte invalid at va=0x%llx while %s, job seq=%llu fault %u, "
             "ctl=0x%08x (%llu absorbed in all, %llu logs held back)%s\n",
             static_cast<unsigned long long>(fault_address(vio, g.va_width)),
             fault_phase((core_mask & kIntFrDone) != 0u, (core_mask & kIntFlDone) != 0u,
                         (core_mask & kIntCsdDoneV7) != 0u),
             static_cast<unsigned long long>(g.soft.seqno), g.soft.absorbed, ctl,
             static_cast<unsigned long long>(__atomic_load_n(&g.soft.total, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(held),
             g.soft.silenced(cl) ? "; its further faults no longer wake the driver" : "");
    }
    return (c | h) == 0u;
}

bool wait_v3d_events(uint32_t core_mask, uint32_t hub_mask, uint64_t deadline_abs, uint32_t poll_timeout_us,
                     uint32_t &out_core, uint32_t &out_hub) noexcept {
    const bool cl = (core_mask & (kIntFrDone | kIntFlDone)) != 0u;
    return wait_past_faults(
        g.soft, cl, kHubIntMmuPti, hub_mask, poll_timeout_us, now_usec,
        [&](uint32_t hub, uint32_t poll, uint32_t &got_hub) noexcept {
            const bool got = wait_hw_events(core_mask, hub, deadline_abs, poll, out_core, out_hub);
            got_hub = out_hub;
            return got;
        },
        [&](uint32_t &got_hub) noexcept {
            const bool more = absorb_page_fault(core_mask, out_core, got_hub);
            out_hub = got_hub;
            return more;
        },
        []() noexcept {
            if (g.hub.rd32(kHubIntSts) & kHubIntMmuPti) acknowledge_page_fault(g.hub.rd32(kMmuCtl));
        });
}

void setup_irqs() noexcept {
    int irq_arg = 1;
    (void)kpi_PE_parse_boot_argn("pi5_v3d_irq", &irq_arg, sizeof(irq_arg));
    if (irq_arg == 0) {
        klog("[malum:gpu] IRQ mode disabled by pi5_v3d_irq=0 (polling fallback)\n");
        return;
    }

    int spin_arg = static_cast<int>(kDefaultIrqFastSpinUs);
    (void)kpi_PE_parse_boot_argn("pi5_v3d_irq_spin", &spin_arg, sizeof(spin_arg));
    if (spin_arg < 0) spin_arg = 0;
    if (spin_arg > 2000) spin_arg = 2000;
    g.irq.fast_spin_us = static_cast<uint32_t>(spin_arg);

    g.irq.lock = kpi_IOSimpleLockAlloc();
    if (!g.irq.lock) {
        klog("[malum:gpu] IRQ setup: IOSimpleLockAlloc failed (polling fallback)\n");
        return;
    }

    IORegistryEntry *entry = kpi_IOBSDRegistryEntryForDeviceTree("/arm-io/v3d");
    IOService *nub =
        entry ? reinterpret_cast<IOService *>(const_cast<OSObject *>(
                    kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(entry), "IOService")))
              : nullptr;
    if (!nub) {
        if (entry) kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
        klog("[malum:gpu] IRQ setup: /arm-io/v3d DT node missing (polling fallback)\n");
        return;
    }

    /* Keep V3D interrupt lines masked while registering & enabling GIC SPIs. */
    g.hub.wr32(kHubIntMskSet, 0xffffffffu);
    g.core0.wr32(kCtlIntMskSet, 0xffffffffu);
    g.hub.wr32(kHubIntClr, 0xffffffffu);
    g.core0.wr32(kCtlIntClr, 0xffffffffu);

    auto *target = reinterpret_cast<OSObject *>(nub);
    const IOReturn rc_hub = kpi_IOService_registerInterrupt(nub, 0, target, v3d_hub_isr, nullptr);
    const IOReturn rc_core = (rc_hub == kIOReturnSuccess)
                                 ? kpi_IOService_registerInterrupt(nub, 1, target, v3d_core_isr, nullptr)
                                 : rc_hub;
    if (rc_hub != kIOReturnSuccess || rc_core != kIOReturnSuccess) {
        klog("[malum:gpu] IRQ setup: registerInterrupt failed hub=0x%x core=0x%x (polling fallback)\n",
             rc_hub, rc_core);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
        return;
    }

    const IOReturn en_hub = kpi_IOService_enableInterrupt(nub, 0);
    const IOReturn en_core = (en_hub == kIOReturnSuccess) ? kpi_IOService_enableInterrupt(nub, 1) : en_hub;
    if (en_hub != kIOReturnSuccess || en_core != kIOReturnSuccess) {
        klog("[malum:gpu] IRQ setup: enableInterrupt failed hub=0x%x core=0x%x (polling fallback)\n", en_hub,
             en_core);
        (void)kpi_IOService_disableInterrupt(nub, 0);
        (void)kpi_IOService_disableInterrupt(nub, 1);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
        return;
    }

    const int64_t rel_hub = el2_spi_relay_set(kV3dHubIntId, true);
    const int64_t rel_core = el2_spi_relay_set(kV3dCore0IntId, true);
    if (rel_hub != 0 || rel_core != 0) {
        klog("[malum:gpu] IRQ setup: EL2 SPI relay unsupported (hub=%lld core=%lld) -> polling fallback\n",
             static_cast<long long>(rel_hub), static_cast<long long>(rel_core));
        (void)kpi_IOService_disableInterrupt(nub, 0);
        (void)kpi_IOService_disableInterrupt(nub, 1);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
        return;
    }

    g.irq.nub = nub; /* retains 'entry' reference for driver lifetime */
    g.irq.relay_armed = true;
    g.irq.enabled = true;
    apply_v3d_irq_masks();
    klog("[malum:gpu] Interrupt-driven completion ACTIVE (HUB=INTID %u/SPI %u, CORE0=INTID %u/SPI %u, "
         "spin=%uus qspin=%uus wspin=%uus pipe=%u)\n",
         kV3dHubIntId, kV3dHubIntId - 32u, kV3dCore0IntId, kV3dCore0IntId - 32u, g.irq.fast_spin_us,
         g.qspin_us, g.wspin_us, g.pipe_enabled ? 1u : 0u);
}

/* Program the hub/core interrupt state and the GPU MMU. The page table itself lives in RAM
 * and survives a V3D reset, so this is all that recovery needs to redo. */
bool program_mmu_and_irqs() noexcept {
    g.core0.wr32(kCtlL2tFlSta, 0u);
    g.core0.wr32(kCtlL2tFlEnd, 0xffffffffu);
    apply_v3d_irq_masks();

    g.hub.wr32(kMmuPtPaBase, static_cast<uint32_t>(kV3dPtPhys >> 12));
    g.hub.wr32(kMmuCtl, kMmuCtlEnable | kMmuCtlPtiEnable | kMmuCtlPtiAbort | kMmuCtlPtiInt | kMmuCtlWrvAbort |
                            kMmuCtlWrvInt | kMmuCtlCapAbort | kMmuCtlCapInt);
    g.hub.wr32(kMmuIllegalAddr, static_cast<uint32_t>(kV3dScratchPhys >> 12) | kMmuIllegalEnable);
    g.hub.wr32(kMmucControl, kMmucEnable);
    return g.mappings.synchronize(mmu_flush_all, true);
}

bool reset_after_fault_locked() noexcept {
    const bool ok = g.recovery.attempt([] { return transition(g.sms, Transition::Reset, udelay); },
                                       program_mmu_and_irqs, now_usec);
    klog("[malum:gpu] recovery %s\n", ok ? "complete" : "blocked");
    return ok;
}

inline bool hw_usable_locked() noexcept {
    return g.recovery.ready(now_usec, reset_after_fault_locked);
}

// Only flush between jobs or at a tile allocation stall. Flushing a
// running binning job can wedge it. Recovery prepares the next submission.
bool begin_job_locked() noexcept {
    if (!g.online || !hw_usable_locked()) return false;
    if (g.mappings.synchronize(mmu_flush_all)) return true;
    reset_after_fault_locked();
    return false;
}

inline void register_bo_slot_locked(int slot, uint32_t handle) noexcept {
    if (g.handle_hint) g.handle_hint[handle & (kMaxBos - 1u)] = static_cast<int16_t>(slot);
    if (static_cast<uint32_t>(slot) + 1u > g.bo_active_end) {
        g.bo_active_end = static_cast<uint32_t>(slot) + 1u;
    }
}

BoEntry *find_bo_locked(uint32_t handle) noexcept {
    if (!handle || !g.bos) return nullptr;
    if (g.handle_hint) {
        const int16_t h = g.handle_hint[handle & (kMaxBos - 1u)];
        if (h >= 0 && static_cast<uint32_t>(h) < kMaxBos && g.bos[h].used && g.bos[h].handle == handle) {
            return &g.bos[h];
        }
    }
    const uint32_t end = g.bo_active_end;
    for (uint32_t i = 0; i < end; ++i) {
        if (g.bos[i].used && g.bos[i].handle == handle) {
            if (g.handle_hint) g.handle_hint[handle & (kMaxBos - 1u)] = static_cast<int16_t>(i);
            return &g.bos[i];
        }
    }
    return nullptr;
}

int alloc_bo_slot_locked() noexcept {
    if (!g.bos) return -1;
    for (uint32_t i = 0; i < kMaxBos; ++i) {
        if (!g.bos[i].used && !g.bos[i].lent) return static_cast<int>(i);
    }
    return -1;
}

/* Clients map buffers copy-back (uc_clientMemoryForType), and so does the kernel. malum_bo_cache=0 asks for
 * uncached memory, as every version before this switch did: it took 0x100 for kIOMemoryKernelUserShared. */
IOOptionBits bo_options(bool uncached) noexcept {
    return kIODirectionInOut |
           (uncached ? kIOMapInhibitCache : (kIOMemoryKernelUserShared | kIOMapCopybackCache));
}

/* bzero may use DC ZVA, which faults on Device memory, so ask the MMU first. */
void clear_bo_memory(void *kv, size_t size) noexcept {
    const uint32_t attribute = memory_attribute(kv);
    if (attribute == 0xffu)
        ram_zero(kv, size);
    else
        mem_zero(kv, size);
}

/* Zeroed, wired memory for a BO. Needs no lock: clearing a large one takes a while. */
IOBufferMemoryDescriptor *alloc_bo_memory(size_t req_size, void **out_kv) noexcept {
    if (req_size == 0u || req_size > kMaxBoBytes) return nullptr;
    const size_t size = (req_size + kHostPageSize - 1u) & ~(kHostPageSize - 1u);
    auto *mem = kpi_IOBufferMemoryDescriptor_withOptions(bo_options(g.bo_uncached), size, kHostPageSize);
    if (!mem) return nullptr;
    auto *md = reinterpret_cast<IOMemoryDescriptor *>(mem);
    if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mem));
        return nullptr;
    }
    void *kv = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(mem);
    if (!kv) {
        kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mem));
        return nullptr;
    }
    const uint64_t start = now_usec();
    clear_bo_memory(kv, size);
    cpu_cache_clean_inv(kv, size);
    g.clears.add(size, now_usec() - start);
    *out_kv = kv;
    return mem;
}

void free_bo_memory(IOBufferMemoryDescriptor *mem) noexcept {
    kpi_IOGeneralMemoryDescriptor_complete(reinterpret_cast<IOMemoryDescriptor *>(mem), kIODirectionInOut);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(mem));
}

void publish_page_edits() noexcept {
    __asm__ volatile("dsb sy" ::: "memory");
    g.mappings.publish();
}

BoEntry *bo_failed_locked(BoFailure why) noexcept {
    g.bo_failure = why;
    return nullptr;
}

// The caller owns the backing until all page entries have been installed.
// Under g.lock, a failed mapping leaves neither a handle nor a VA reservation.
template <class Runs> BoEntry *install_buffer_locked(BoKind kind, size_t bytes, Runs runs) noexcept {
    if (!g.online) return bo_failed_locked(BoFailure::kOffline);
    if (!bytes || bytes > kV3dPtEntries * PageTable::unit) return bo_failed_locked(BoFailure::kSize);
    // Memory types share the handle namespace. Never wrap into a stale handle.
    if (!g.next_handle) return bo_failed_locked(BoFailure::kHandles);
    const int slot = alloc_bo_slot_locked();
    if (slot < 0) return bo_failed_locked(BoFailure::kSlots);
    const auto pages = static_cast<uint32_t>(1 + (bytes - 1) / PageTable::unit);
    const auto range = g.pages.take(pages + 1); /* and the guard page */
    if (!range.first) return bo_failed_locked(BoFailure::kAddress);
    const PageTable table{g.pt};
    const bool ready = table.populate(range, bytes, runs);
    if (ready) table.guard(range.first + pages, kV3dScratchPhys);
    publish_page_edits();
    if (!ready) {
        g.pages.give(range);
        return bo_failed_locked(BoFailure::kPages);
    }

    auto &entry = g.bos[slot];
    mem_zero(&entry, sizeof(entry));
    entry.used = true;
    entry.kind = kind;
    entry.handle = issue_handle(g.next_handle);
    entry.gpu_va = range.first << 12;
    entry.num_pages_4k = pages;
    entry.va_alloc_pages = range.count();
    entry.size_bytes = bytes;
    register_bo_slot_locked(slot, entry.handle);
    g.addresses->assign(range, slot);
    __atomic_add_fetch(&g.live_bos, 1u, __ATOMIC_RELAXED);
    return &entry;
}

BoEntry *map_descriptor_locked(BoKind kind, IOMemoryDescriptor *md, size_t bytes) noexcept {
    return install_buffer_locked(kind, bytes, [md](uint64_t offset) {
        IOByteCount length = 0;
        const auto address = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, offset, &length, 0u);
        return PhysicalRun{address, length};
    });
}

BoEntry *map_bo_memory_locked(size_t req_size, IOBufferMemoryDescriptor *mem, void *kv) noexcept {
    const auto size = (req_size + kHostPageSize - 1u) & ~(kHostPageSize - 1u);
    auto *bo = map_descriptor_locked(kBoKindAlloc, reinterpret_cast<IOMemoryDescriptor *>(mem), size);
    if (!bo) return nullptr;
    bo->prepared = true;
    bo->mem = mem;
    bo->kvaddr = kv;
    __atomic_add_fetch(&g.bo_alloc_bytes, static_cast<uint64_t>(size), __ATOMIC_RELAXED);
    return bo;
}

BoEntry *create_bo_locked(size_t req_size) noexcept {
    void *kv = nullptr;
    IOBufferMemoryDescriptor *mem = alloc_bo_memory(req_size, &kv);
    if (!mem) return nullptr;
    BoEntry *bo = map_bo_memory_locked(req_size, mem, kv);
    if (!bo) free_bo_memory(mem);
    return bo;
}

IOSurfaceRoot *get_surface_root_locked() noexcept {
    if (g.surface_root) return g.surface_root;
    OSDictionary *match = kpi_IOService_serviceMatching("IOSurfaceRoot", nullptr);
    if (!match) return nullptr;
    IOService *svc = kpi_IOService_copyMatchingService(match);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
    if (svc) g.surface_root = reinterpret_cast<IOSurfaceRoot *>(svc);
    return g.surface_root;
}

// Consumes the caller's IOSurface reference, including on failure.
BoEntry *map_iosurface_locked(IOSurface *surf) noexcept {
    IOMemoryDescriptor *md = kpi_IOSurface_getMemoryDescriptor(surf);
    /* The calls below are only valid for this type: for any other the kernel panics. */
    const auto *object = reinterpret_cast<const OSObject *>(md);
    if (!md || !kpi_OSMetaClassBase_metaCast(object, "IOGeneralMemoryDescriptor")) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(surf));
        return bo_failed_locked(BoFailure::kDescriptor);
    }

    const size_t raw_len = static_cast<size_t>(kpi_IOMemoryDescriptor_getLength(md));
    if (raw_len == 0u || raw_len > (256u * 1024u * 1024u)) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(surf));
        return bo_failed_locked(BoFailure::kSize);
    }
    const bool prepared = kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) == kIOReturnSuccess;
    auto *bo = map_descriptor_locked(kBoKindIOSurface, md, raw_len);
    if (!bo) {
        if (prepared) kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(surf));
        if (!prepared && g.bo_failure == BoFailure::kPages) g.bo_failure = BoFailure::kUnwired;
        return nullptr;
    }
    bo->prepared = prepared;
    bo->cpu_mapped = true; // Clients can write directly through IOSurfaceLock.
    bo->iosurf = surf;
    bo->ext_md = md;
    bo->iomap = kpi_IOMemoryDescriptor_map(md, 0u);
    if (bo->iomap) {
        bo->kvaddr = reinterpret_cast<void *>(kpi_IOMemoryMap_getVirtualAddress(bo->iomap));
        if (bo->kvaddr) cpu_cache_clean_inv(bo->kvaddr, raw_len);
    }
    return bo;
}

BoEntry *import_iosurface_locked(uint32_t surface_id, task_t task) noexcept {
    if (!g.online || !g.bos) return bo_failed_locked(BoFailure::kOffline);
    if (!surface_id) return bo_failed_locked(BoFailure::kSurface);
    IOSurfaceRoot *root = get_surface_root_locked();
    if (!root) return bo_failed_locked(BoFailure::kSurfaceRoot);

    IOSurface *surf = kpi_IOSurfaceRoot_lookupSurface(root, surface_id, task);
    if (!surf) return bo_failed_locked(BoFailure::kSurface);

    return map_iosurface_locked(surf);
}

BoEntry *map_phys_bo_locked(uint64_t phys_addr, size_t size_bytes) noexcept {
    if (!size_bytes || size_bytes > kV3dPtEntries * PageTable::unit) return nullptr;
    const auto bytes = (size_bytes + PageTable::unit - 1) & ~(PageTable::unit - 1);
    return install_buffer_locked(kBoKindPhys, bytes, [=](uint64_t) { return PhysicalRun{phys_addr, bytes}; });
}
/* Returns a destroyed buffer's memory to the system. */
void release_backing(const BoEntry &bo, DeviceDone done) noexcept {
    if (!done) return;
    if (bo.kind == kBoKindAlloc) {
        if (bo.mem) {
            auto *md = reinterpret_cast<IOMemoryDescriptor *>(bo.mem);
            if (bo.prepared) kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(bo.mem));
        }
    } else if (bo.kind == kBoKindIOSurface) {
        if (bo.iomap) kpi_OSObject_release(reinterpret_cast<const OSObject *>(bo.iomap));
        if (bo.prepared && bo.ext_md) kpi_IOGeneralMemoryDescriptor_complete(bo.ext_md, kIODirectionInOut);
        if (bo.iosurf) kpi_OSObject_release(reinterpret_cast<const OSObject *>(bo.iosurf));
    }
    if (bo.kind == kBoKindPhys && bo.ext_md)
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(bo.ext_md));
    if (bo.scanout_source) kpi_OSObject_release(reinterpret_cast<const OSObject *>(bo.scanout_source));
}

bool any_lent() noexcept {
    return __atomic_load_n(&g.lent_head, __ATOMIC_ACQUIRE) != 0u;
}

/* Frees the memory of destroyed buffers whose addresses the GPU has forgotten. Takes g.lock per buffer and
 * frees outside it: giving back a large one takes a while. */
void return_lent() noexcept {
    while (any_lent()) {
        kpi_IOLockLock(g.lock);
        BoEntry bo{};
        const uint32_t head = g.lent_head;
        if (head && g.mappings.done(g.bos[head - 1u].lent_until)) {
            bo = g.bos[head - 1u];
            mem_zero(&g.bos[head - 1u], sizeof(BoEntry));
            if (!bo.next_lent) g.lent_tail = 0u;
            __atomic_store_n(&g.lent_head, bo.next_lent, __ATOMIC_RELEASE);
            __atomic_sub_fetch(&g.lent_bytes, static_cast<uint64_t>(bo.size_bytes), __ATOMIC_RELAXED);
        }
        kpi_IOLockUnlock(g.lock);
        if (!bo.lent) return;
        release_backing(bo, g.mappings.done(bo.lent_until));
    }
}

/* Unmaps the buffer. Its memory follows later (settle_lent): the GPU's address cache may still hold the old
 * translation until the next flush, which has to wait for the running job. */
bool destroy_bo_locked(uint32_t handle) noexcept {
    BoEntry *bo = find_bo_locked(handle);
    if (!bo) return false;

    const uint32_t start_page = bo->gpu_va >> 12;
    g_released.add(handle, bo->gpu_va, static_cast<uint32_t>(bo->size_bytes));
    PageTable{g.pt}.clear(start_page, bo->num_pages_4k + 1u); /* and the guard page */
    publish_page_edits();
    const PageRange reservation{start_page, start_page + bo->va_alloc_pages};
    g.addresses->retire(reservation);
    g.pages.give(reservation);

    if (bo->kind == kBoKindAlloc) {
        const uint64_t sz = static_cast<uint64_t>(bo->size_bytes);
        uint64_t cur = __atomic_load_n(&g.bo_alloc_bytes, __ATOMIC_RELAXED);
        __atomic_store_n(&g.bo_alloc_bytes, (cur > sz) ? (cur - sz) : 0ULL, __ATOMIC_RELAXED);
    }
    const uint32_t slot = static_cast<uint32_t>(bo - g.bos);
    if (g.handle_hint && g.handle_hint[handle & (kMaxBos - 1u)] == static_cast<int16_t>(slot)) {
        g.handle_hint[handle & (kMaxBos - 1u)] = -1;
    }
    __atomic_sub_fetch(&g.live_bos, 1u, __ATOMIC_RELAXED);
    bo->used = false;
    bo->handle = 0u;
    bo->lent = true;
    bo->next_lent = 0u;
    bo->lent_until = g.mappings.latest();
    __atomic_add_fetch(&g.lent_bytes, static_cast<uint64_t>(bo->size_bytes), __ATOMIC_RELAXED);
    if (g.lent_tail)
        g.bos[g.lent_tail - 1u].next_lent = slot + 1u;
    else
        __atomic_store_n(&g.lent_head, slot + 1u, __ATOMIC_RELEASE);
    g.lent_tail = slot + 1u;
    while (g.bo_active_end > 0u && !g.bos[g.bo_active_end - 1u].used) {
        --g.bo_active_end;
    }
    return true;
}

bool submit_tfu_locked(const TfuJobReq &req, uint64_t *elapsed_us, FailNote *note = nullptr) noexcept {
    if (!begin_job_locked()) return false;
    clear_irq_state(0u, kHubIntTfuC | kHubIntMmuErr);

    const uint64_t t0 = now_usec();
    g.hub.wr32_relaxed(kTfuIia, req.iia);
    g.hub.wr32_relaxed(kTfuIis, req.iis);
    g.hub.wr32_relaxed(kTfuIca, req.ica);
    g.hub.wr32_relaxed(kTfuIua, req.iua);
    g.hub.wr32_relaxed(kTfuIoa, req.ioa);
    g.hub.wr32_relaxed(kTfuIoc, req.ioc);
    g.hub.wr32_relaxed(kTfuIos, req.ios);
    g.hub.wr32_relaxed(kTfuCoef0, req.coef[0]);
    g.hub.wr32_relaxed(kTfuCoef1, req.coef[1]);
    g.hub.wr32_relaxed(kTfuCoef2, req.coef[2]);
    g.hub.wr32_relaxed(kTfuCoef3, req.coef[3]);
    g.hub.wr32(kTfuIcfg, req.icfg | kTfuIcfgIoc);
    const uint64_t deadline = g.irq.enabled ? make_deadline_us(200000ULL) : 0ULL;

    uint32_t csts = 0u, sts = 0u;
    const bool done = wait_v3d_events(0u, kHubIntTfuC | kHubIntMmuErr, deadline, 200000u, csts, sts);
    const uint64_t dt = now_usec() - t0;

    if (!done || (sts & kHubIntMmuErr) != 0u) {
        if (note) note_failure(*note, MALUM_FAIL_TFU, csts, sts, dt); /* before the reset */
        klog("[malum:gpu] TFU FAIL done=%d sts=0x%08x vio=0x%08x cs=0x%08x\n", done ? 1 : 0, sts,
             g.hub.rd32(kMmuVioAddr), g.hub.rd32(kTfuCs));
        (void)
            reset_after_fault_locked(); /* it may still run: stop it before the next job and before its memory goes */
        return false;
    }
    g.tfu_jobs++;
    __atomic_add_fetch(&g.busy_tfu_us, dt, __ATOMIC_RELAXED);
    if (elapsed_us) *elapsed_us = dt;
    return true;
}

static void start_compute(const CsdJobReq &req) noexcept {
    for (uint32_t i = 1u; i <= 6u; ++i) {
        g.core0.wr32_relaxed(kCsdQueuedCfg0 + 4u * i, req.cfg[i]);
    }
    g.core0.wr32_relaxed(kCsdQueuedCfg7, req.cfg7);
    g.core0.wr32(kCsdQueuedCfg0, req.cfg[0]);
}

bool submit_csd_locked(const CsdJobReq &req, uint64_t *elapsed_us, FailNote *note = nullptr) noexcept {
    if (!begin_job_locked()) return false;
    invalidate_gpu_caches();
    clear_irq_state(kIntCsdDoneV7, kHubIntMmuErr);
    const uint64_t t0 = now_usec();
    start_compute(req);
    const uint64_t deadline = g.irq.enabled ? make_deadline_us(500000ULL) : 0ULL;

    uint32_t csts = 0u, hsts = 0u;
    const bool done = wait_v3d_events(kIntCsdDoneV7, kHubIntMmuErr, deadline, 500000u, csts, hsts);
    const bool clean = clean_gpu_caches();
    const uint64_t dt = now_usec() - t0;

    if (!clean || !done || (csts & kIntCsdDoneV7) == 0u || (hsts & kHubIntMmuErr) != 0u) {
        if (note) note_failure(*note, MALUM_FAIL_CSD, csts, hsts, dt);
        klog("[malum:gpu] CSD FAIL done=%d csts=0x%08x hsts=0x%08x vio=0x%08x csd=0x%08x\n", done ? 1 : 0,
             csts, hsts, g.hub.rd32(kMmuVioAddr), g.core0.rd32(kCsdStatus));
        (void)reset_after_fault_locked(); /* as for the TFU */
        return false;
    }
    g.csd_jobs++;
    __atomic_add_fetch(&g.busy_csd_us, dt, __ATOMIC_RELAXED);
    if (elapsed_us) *elapsed_us = dt;
    return true;
}

// Durations are dispatch to observed completion, excluding queue and cache work.
constexpr uint64_t bcl_tail_us(uint64_t start, uint64_t end, uint64_t covered_until) noexcept {
    const uint64_t from = start > covered_until ? start : covered_until;
    return end > from ? end - from : 0;
}

struct BclExecState {
    TileOverflow overflow;
    bool active;
    bool done;
    bool ok;
    bool deferred_dyn_oom;
    uint64_t t0;
    uint64_t busy_us;
    uint64_t deadline;
    FailNote note; /* why the job failed: binning, or any later phase */
};

bool use_tile_reserve(BclExecState &job) noexcept {
    if (!job.overflow.borrow(g.tiles)) return false;
    g.core0.wr32(kPtbBpoa, g.tiles.address);
    g.core0.wr32(kPtbBpos, g.tiles.bytes);
    return true;
}

void start_bcl_hw_regs(const ClJobReq &req, BclExecState &st) noexcept {
    st.t0 = now_usec();
    st.active = true;
    st.done = false;
    st.ok = true;
    st.deferred_dyn_oom = false;
    g.core0.wr32(kPtbBpos, 0u);
    if (req.qma) {
        g.core0.wr32(kCleCt0Qma, req.qma);
        g.core0.wr32(kCleCt0Qms, req.qms);
    }
    if (req.qts) {
        g.core0.wr32_relaxed(kCleCt0Qts, (1u << 1) | req.qts);
    }
    g.core0.wr32_relaxed(kCleCt0Qba, req.bcl_start);
    g.core0.wr32(kCleCt0Qea, req.bcl_end);
    st.deadline = g.irq.enabled ? make_deadline_us(500000ULL) : 0ULL;
}

bool alloc_dyn_oom_for_bcl(BclExecState &st) noexcept {
    kpi_IOLockLock(g.lock);
    auto &spill = st.overflow;
    BoEntry *bo = spill.count < TileOverflow::limit ? create_bo_locked(TileOverflow::chunk) : nullptr;
    if (!bo) {
        kpi_IOLockUnlock(g.lock);
        klog("[malum:gpu] no more tile storage after %u allocations\n", spill.count);
        return false;
    }
    spill.handles[spill.count++] = bo->handle;
    const auto oom_va = bo->gpu_va;
    const auto oom_sz = static_cast<uint32_t>(bo->size_bytes);
    kpi_IOLockUnlock(g.lock);
    if (!g.mappings.synchronize(mmu_flush_all)) return false;
    g.core0.wr32(kPtbBpoa, oom_va);
    g.core0.wr32(kPtbBpos, oom_sz);
    return true;
}

bool finish_bcl_hw(const ClJobReq &req, BclExecState &st) noexcept {
    uint32_t poll_rem_us = 500000u;
    for (;;) {
        uint32_t csts = 0u, hsts = 0u;
        const bool got =
            wait_v3d_events(kIntFlDone | kIntOutOMem, kHubIntMmuErr, st.deadline, poll_rem_us, csts, hsts);
        if (!got) break;
        if ((hsts & kHubIntMmuErr) != 0u) {
            note_failure(st.note, MALUM_FAIL_BCL_MMU, csts, hsts, now_usec() - st.t0);
            klog("[malum:gpu] BCL MMU FAULT hsts=0x%08x vio=0x%08x ct0cs=0x%08x\n", hsts,
                 g.hub.rd32(kMmuVioAddr), g.core0.rd32(kCleCt0Cs));
            st.ok = false;
            st.active = false;
            return false;
        }
        if ((csts & kIntOutOMem) != 0u) {
            if (!use_tile_reserve(st) && !alloc_dyn_oom_for_bcl(st)) {
                note_failure(st.note, MALUM_FAIL_BCL_OOM, csts, hsts, now_usec() - st.t0);
                st.ok = false;
                st.active = false;
                return false;
            }
        }
        if ((csts & kIntFlDone) != 0u) {
            st.busy_us = now_usec() - st.t0;
            st.done = true;
            st.active = false;
            return true;
        }
        if (!g.irq.enabled) {
            const uint64_t elapsed = now_usec() - st.t0;
            poll_rem_us = elapsed >= 500000ULL ? 0u : static_cast<uint32_t>(500000ULL - elapsed);
        }
    }
    note_failure(st.note, MALUM_FAIL_BCL_TIMEOUT, 0u, 0u, now_usec() - st.t0, kProbeCt0);
    klog("[malum:gpu] BCL timeout ct0cs=0x%08x sts=0x%08x ct0ca=0x%08x ct0ea=0x%08x bpca=0x%08x bpcs=0x%08x "
         "bcl=0x%08x..0x%08x qms=0x%x oom=%u\n",
         g.core0.rd32(kCleCt0Cs), g.core0.rd32(kCtlIntSts), g.core0.rd32(kCleCt0Ca), g.core0.rd32(kCleCt0Ea),
         g.core0.rd32(kPtbBpca), g.core0.rd32(kPtbBpcs), req.bcl_start, req.bcl_end, req.qms,
         st.overflow.regions());
    st.ok = false;
    st.active = false;
    return false;
}

void retire_tiles(BclExecState &job, bool idle) noexcept {
    const auto retained = job.overflow.retire(g.tiles, idle, [](const uint32_t *handles, unsigned n) {
        kpi_IOLockLock(g.lock);
        for (unsigned i = 0; i < n; ++i)
            destroy_bo_locked(handles[i]);
        kpi_IOLockUnlock(g.lock);
    });
    if (retained) klog("[malum:gpu] retained %u tile allocations after failed reset\n", retained);
}

bool submit_cl_locked(const ClJobReq &req, uint64_t *elapsed_us) noexcept {
    if (!begin_job_locked()) return false;
    g.soft.begin(0u);
    const uint64_t t0 = now_usec();

    uint64_t render_us = 0;
    BclExecState bcl{};
    bcl.ok = true;
    bool ok = true;

    if (req.bcl_start && req.bcl_end > req.bcl_start) {
        invalidate_gpu_caches();
        clear_irq_state(kIntFlDone | kIntOutOMem, kHubIntMmuErr);
        start_bcl_hw_regs(req, bcl);
        ok = finish_bcl_hw(req, bcl);
    }

    if (ok && req.rcl_start && req.rcl_end > req.rcl_start) {
        invalidate_gpu_caches();
        clear_irq_state(kIntFrDone, kHubIntMmuErr);
        const uint64_t start = now_usec();
        g.core0.wr32_relaxed(kCleCt1Qba, req.rcl_start);
        g.core0.wr32(kCleCt1Qea, req.rcl_end);
        const uint64_t rcl_deadline = g.irq.enabled ? make_deadline_us(500000ULL) : 0ULL;

        uint32_t csts = 0u, hsts = 0u;
        const bool got = wait_v3d_events(kIntFrDone, kHubIntMmuErr, rcl_deadline, 500000u, csts, hsts);
        bool rdone = false;
        if (got) {
            if ((hsts & kHubIntMmuErr) != 0u) {
                klog("[malum:gpu] RCL MMU FAULT hsts=0x%08x vio=0x%08x ct1cs=0x%08x\n", hsts,
                     g.hub.rd32(kMmuVioAddr), g.core0.rd32(kCleCt1Cs));
                ok = false;
            } else if ((csts & kIntFrDone) != 0u) {
                render_us = now_usec() - start;
                rdone = true;
            }
        }
        if (!clean_gpu_caches()) ok = false;
        if (ok && !rdone) {
            klog("[malum:gpu] RCL timeout ct1cs=0x%08x sts=0x%08x\n", g.core0.rd32(kCleCt1Cs),
                 g.core0.rd32(kCtlIntSts));
            ok = false;
        }
    }

    /* After a fault or timeout the CLE may still be running and using the overflow BOs:
     * reset the core first, and leak them rather than free memory the GPU may still write. */
    const bool idle = ok || reset_after_fault_locked();
    retire_tiles(bcl, idle);
    if (!ok) return false;

    const uint64_t dt = now_usec() - t0;
    g.cl_jobs++;
    __atomic_add_fetch(&g.busy_cl_us, bcl.busy_us + render_us, __ATOMIC_RELAXED);
    if (elapsed_us) *elapsed_us = dt;
    return true;
}

void settle_lent() noexcept;

// Keep the same allocation and retirement order for both startup probes.
template <class Exercise> void with_test_buffers(size_t first, size_t second, Exercise run) noexcept {
    BoEntry *a = create_bo_locked(first);
    BoEntry *b = create_bo_locked(second);
    if (a && b) run(*a, *b);
    if (a) destroy_bo_locked(a->handle);
    if (b) destroy_bo_locked(b->handle);
}

void measure_copy(BoEntry &input, BoEntry &output) noexcept {
    using namespace diagnostics;
    auto *source = static_cast<uint32_t *>(input.kvaddr);
    auto *target = static_cast<uint32_t *>(output.kvaddr);
    copy::prepare(source, target);
    cpu_cache_clean_inv(source, copy::bytes);
    cpu_cache_clean_inv(target, copy::bytes);
    const auto job = copy::request(input.gpu_va, output.gpu_va);
    const auto t = measure([&](uint64_t *dt) { return submit_tfu_locked(job, dt); }, now_usec, false);
    if (!t.started) return;

    cpu_cache_clean_inv(target, copy::bytes);
    const auto errors = copy::mismatches(source, target);
    g.self_test_pass = t.complete && !errors;
    g.self_test_mbps = copy::megabytes_per_second(t.series_us);
    klog("[malum:gpu] TFU 1024x768 BGRA8 HW BLIT %s! err=%u 1f=%lluus 8f=%lluus (~%u MB/s)\n",
         g.self_test_pass ? "PASS" : "FAIL", errors, static_cast<unsigned long long>(t.first_us),
         static_cast<unsigned long long>(t.series_us), g.self_test_mbps);
}

void measure_arithmetic(BoEntry &shader, BoEntry &uniforms) noexcept {
    using namespace diagnostics;
    auto *program = static_cast<uint64_t *>(shader.kvaddr);
    compute::prepare(program);
    cpu_cache_clean_inv(program, compute::words * sizeof(*program));
    const auto request = compute::request(g.iprev, shader.gpu_va, uniforms.gpu_va);
    const auto t = measure([&](uint64_t *dt) { return submit_csd_locked(request, dt); }, now_usec, true);
    if (!t.started) return;

    mbox::Telemetry clocks{};
    mbox::query_telemetry(clocks);
    const auto rate = compute::rate(t.series_us, g.total_qpus, clocks.v3d_cur_hz);
    g.csd_self_test_pass = t.complete && rate.plausible();
    g.csd_gflops_x10 = rate.plausible() ? rate.measured : 0;
    klog("[malum:gpu] CSD QPU FP32 self-test %s: 1d=%lluus 8d=%lluus %u.%u GFLOPS "
         "(peak %llu.%llu @ %u MHz)%s\n",
         g.csd_self_test_pass ? "PASS" : "FAIL", static_cast<unsigned long long>(t.first_us),
         static_cast<unsigned long long>(t.series_us), rate.measured / 10, rate.measured % 10,
         static_cast<unsigned long long>(rate.peak / 10), static_cast<unsigned long long>(rate.peak % 10),
         clocks.v3d_cur_hz / 1000000,
         rate.plausible() ? "" : " ABOVE PEAK: work accounting wrong, not reporting it");
}

/* malum_bo_bench=1: both cache modes next to each other, on memory no client sees. The attribute is read again
 * after a copy-back mapping like a client's, which changes the pages for the kernel too. Takes no lock. */
void measure_bo_memory() noexcept {
    const auto rate = [](size_t bytes, uint64_t us) {
        return static_cast<unsigned long long>(us ? bytes / us : 0u); /* bytes per us = MB/s */
    };
    const auto read = [](const void *kv, size_t bytes) {
        const auto *p = static_cast<const volatile uint64_t *>(kv);
        const uint64_t start = now_usec();
        for (size_t i = 0; i < bytes / sizeof(*p); ++i)
            (void)p[i];
        return now_usec() - start;
    };
    constexpr size_t sizes[]{1u, 8u, 32u};
    constexpr bool modes[]{true, false};
    for (const size_t mib : sizes) {
        for (const bool uncached : modes) {
            const size_t bytes = mib << 20;
            uint64_t t[4]{now_usec()};
            auto *mem = kpi_IOBufferMemoryDescriptor_withOptions(bo_options(uncached), bytes, kHostPageSize);
            auto *md = reinterpret_cast<IOMemoryDescriptor *>(mem);
            if (!mem) continue;
            if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) {
                kpi_OSObject_release(reinterpret_cast<const OSObject *>(mem));
                continue;
            }
            if (void *kv = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(mem)) {
                t[1] = now_usec();
                clear_bo_memory(kv, bytes);
                t[2] = now_usec();
                cpu_cache_clean_inv(kv, bytes);
                t[3] = now_usec();
                const uint32_t before = memory_attribute(kv);
                const uint64_t read_us = read(kv, bytes);
                const uint64_t start = now_usec();
                mem_zero(kv, bytes);
                const uint64_t write_us = now_usec() - start;
                IOMemoryMap *map = kpi_IOMemoryDescriptor_map(md, kIOMapCopybackCache);
                const uint32_t after = memory_attribute(kv);
                klog("[malum:bo] bench %s %u MiB: alloc=%lluus clear=%lluus clean=%lluus read=%lluMB/s "
                     "write=%lluMB/s attr=0x%02x mapped=%u attr=0x%02x\n",
                     uncached ? "uncached" : "cached", static_cast<unsigned>(mib),
                     static_cast<unsigned long long>(t[1] - t[0]),
                     static_cast<unsigned long long>(t[2] - t[1]),
                     static_cast<unsigned long long>(t[3] - t[2]), rate(bytes, read_us),
                     rate(bytes, write_us), before, map ? 1u : 0u, after);
                if (map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(map));
                cpu_cache_clean_inv(kv, bytes);
            }
            free_bo_memory(mem);
        }
    }
    klog("[malum:bo] bench end\n");
}

void run_boot_selftests_locked() noexcept {
    with_test_buffers(diagnostics::copy::bytes, diagnostics::copy::bytes, measure_copy);
    with_test_buffers(16384, 4096, measure_arithmetic);
    if (g.irq.enabled) {
        klog("[malum:gpu] IRQ selftest stats: hub=%llu core=%llu wakes=%llu fast=%llu waits=%llu to=%llu\n",
             static_cast<unsigned long long>(g.irq.hub_irqs),
             static_cast<unsigned long long>(g.irq.core_irqs), static_cast<unsigned long long>(g.irq.wakes),
             static_cast<unsigned long long>(g.irq.fast_hits),
             static_cast<unsigned long long>(g.irq.irq_waits),
             static_cast<unsigned long long>(g.irq.timeouts));
    }
}

} // namespace

bool init() noexcept {
    if (g.online) return true;

    g.lock = kpi_IOLockAlloc();
    g.hw_lock = kpi_IOLockAlloc();
    g.bos = static_cast<BoEntry *>(kpi_IOMallocData(sizeof(BoEntry) * kMaxBos));
    g.handle_hint = static_cast<int16_t *>(kpi_IOMallocData(sizeof(int16_t) * kMaxBos));
    auto *holes = static_cast<PageRange *>(kpi_IOMallocData(BufferPages::storage_bytes));
    g.addresses = static_cast<BufferIndex *>(kpi_IOMallocData(sizeof(BufferIndex)));
    if (!g.lock || !g.hw_lock || !g.bos || !g.handle_hint || !holes || !g.addresses) return false;
    mem_zero(g.addresses, sizeof(BufferIndex));
    mem_zero(g.bos, sizeof(BoEntry) * kMaxBos);
    for (uint32_t i = 0; i < kMaxBos; ++i)
        g.handle_hint[i] = -1;
    g.bo_active_end = 0u;
    g.pages.reset(holes);
    g.next_handle = 1u;

    /* 1. Power & clock V3D via VideoCore Mailbox */
    mbox::set_clock_state(mbox::kClkV3d, 1u);
    const uint32_t v3d_actual = mbox::restore_v3d_clock();
    udelay(2000u);

    /* 2. Deassert PM_V3DRSTN */
    if (g.pm.map(kPmBasePhys, 0x1000u)) {
        const uint32_t old = g.pm.rd32(kPmGrafx2712);
        if ((old & kPmV3dRstn) == 0u) {
            udelay(5u);
            g.pm.wr32(kPmGrafx2712, kPmPassword | old | kPmV3dRstn);
            udelay(10u);
        }
    }

    /* 3. Power up & reset V3D 7.1 SMS */
    if (!g.sms.map(kV3dSmsPhys, 0x1000u)) return false;
    const bool sms_up = transition(g.sms, Transition::Power, udelay);
    const bool sms_out = transition(g.sms, Transition::Reset, udelay);
    if (!sms_up || !sms_out) { /* HUB and CORE0 are off limits while the block is in reset */
        klog("[malum:gpu] SMS power-on timeout (powered %d, out of reset %d)\n", sms_up ? 1 : 0,
             sms_out ? 1 : 0);
        return false;
    }

    /* 4. Map HUB & CORE0 and identify silicon */
    if (!g.hub.map(kV3dHubPhys, 0x4000u) || !g.core0.map(kV3dCore0Phys, 0x6000u)) {
        klog("[malum:gpu] failed to map HUB/CORE0\n");
        return false;
    }
    g.hub_ident0 = g.hub.rd32(kHubIdent0);
    g.hub_ident1 = g.hub.rd32(kHubIdent1);
    g.hub_ident2 = g.hub.rd32(kHubIdent2);
    g.hub_ident3 = g.hub.rd32(kHubIdent3);
    g.core_ident0 = g.core0.rd32(kCtlIdent0);
    g.core_ident1 = g.core0.rd32(kCtlIdent1);
    g.core_ident2 = g.core0.rd32(kCtlIdent2);
    g.mmu_debug = g.hub.rd32(kMmuDebugInfo);

    const uint32_t tver = g.hub_ident1 & 0xfu;
    const uint32_t rev = (g.hub_ident1 >> 4) & 0xfu;
    g.ver = tver * 10u + rev;
    g.iprev = (g.hub_ident3 >> 8) & 0xffu;
    g.ncores = (g.hub_ident1 >> 8) & 0xfu;
    g.nslc = (g.core_ident1 >> 4) & 0xfu;
    g.qups = (g.core_ident1 >> 8) & 0xfu;
    g.total_qpus = g.nslc * g.qups;
    g.va_width = 30u + ((g.mmu_debug >> 4) & 0xfu);
    g.pa_width = 30u + ((g.mmu_debug >> 8) & 0xfu);

    klog("[malum:gpu] HUB_ID0=0x%08x (V3D %u.%u.%u) cores=%u slices=%u "
         "qpus=%u (SIMD16=%u) VA=%ub PA=%ub clk=%uMHz\n",
         g.hub_ident0, tver, rev, g.iprev, g.ncores, g.nslc, g.total_qpus, g.total_qpus * 16u, g.va_width,
         g.pa_width, v3d_actual / 1000000u);

    if (g.hub_ident0 != 0x42554856u || g.ver != 71u) return false;

    /* 5. Map 4 MiB flat 1-level MMU page table + 4 KiB scratch page */
    if (!g.pt_map.map(kV3dPtPhys, kV3dPtBytes) || !g.scratch_map.map(kV3dScratchPhys, 0x1000u)) {
        klog("[malum:gpu] failed to map MMU page table / scratch\n");
        return false;
    }
    g.pt = reinterpret_cast<volatile uint32_t *>(g.pt_map.raw());
    for (uint32_t i = 0; i < kV3dPtEntries; ++i)
        g.pt[i] = 0u;
    /* The GPU reads this page behind every buffer. To a list reader zeros mean halt. */
    for (uint32_t at = 0; at < 0x1000u; at += 4u)
        g.scratch_map.wr32(at, 0u);
    __asm__ volatile("dsb sy" ::: "memory");

    if (!program_mmu_and_irqs()) return false;

    int d4_arg = 1;
    (void)kpi_PE_parse_boot_argn("pi5_v3d_d4", &d4_arg, sizeof(d4_arg));
    g.d4_opt_enabled = (d4_arg != 0);

    int bo_cache = 1;
    (void)kpi_PE_parse_boot_argn("malum_bo_cache", &bo_cache, sizeof(bo_cache));
    g.bo_uncached = bo_cache == 0;

    int pipe_arg = 1;
    (void)kpi_PE_parse_boot_argn("pi5_v3d_pipe", &pipe_arg, sizeof(pipe_arg));
    g.pipe_enabled = (pipe_arg != 0);

    int mmu_fatal_arg = 0; /* 1: every GPU MMU fault fails its job (v3d_mmu_fault.hpp) */
    (void)kpi_PE_parse_boot_argn("pi5_v3d_mmu_fatal", &mmu_fatal_arg, sizeof(mmu_fatal_arg));
    g.soft.fatal = (mmu_fatal_arg != 0);
    g.soft.log = LogGate{32u, 10000000u, 0u, 0u, 0u};

    int qspin_arg = static_cast<int>(kDefaultQueueSpinUs);
    (void)kpi_PE_parse_boot_argn("pi5_v3d_qspin", &qspin_arg, sizeof(qspin_arg));
    if (qspin_arg < 0) qspin_arg = 0;
    if (qspin_arg > 1000) qspin_arg = 1000;
    g.qspin_us = static_cast<uint32_t>(qspin_arg);

    int wspin_arg = static_cast<int>(kDefaultWaitSpinUs);
    (void)kpi_PE_parse_boot_argn("pi5_v3d_wspin", &wspin_arg, sizeof(wspin_arg));
    if (wspin_arg < 0) wspin_arg = 0;
    if (wspin_arg > 2000) wspin_arg = 2000;
    g.wspin_us = static_cast<uint32_t>(wspin_arg);

    setup_irqs();

    g.online = true;
    klog("[malum:gpu] 4 MiB MMU active (pt=0x%llx scratch=0x%llx), page-table faults of control lists %s\n",
         static_cast<unsigned long long>(kV3dPtPhys), static_cast<unsigned long long>(kV3dScratchPhys),
         g.soft.fatal ? "fail the job (pi5_v3d_mmu_fatal=1)" : "are absorbed");

    kpi_IOLockLock(g.hw_lock);
    kpi_IOLockLock(g.lock);
    if (auto *bo = create_bo_locked(TileOverflow::chunk)) {
        g.tiles.address = bo->gpu_va;
        g.tiles.bytes = static_cast<uint32_t>(bo->size_bytes);
        klog("[malum:bo] new buffers %s, kernel attribute 0x%02x, first clear %lluus\n",
             g.bo_uncached ? "uncached (malum_bo_cache=0)" : "cached", memory_attribute(bo->kvaddr),
             static_cast<unsigned long long>(g.clears.us));
    }
    kpi_IOLockUnlock(g.lock);
    kpi_IOLockUnlock(g.hw_lock);

    int bench = 0;
    (void)kpi_PE_parse_boot_argn("malum_bo_bench", &bench, sizeof(bench));
    if (bench) kpi_IOCreateThread([](void *) { measure_bo_memory(); }, nullptr);

    int run_st = 0;
    (void)kpi_PE_parse_boot_argn("pi5_v3d_selftest", &run_st, sizeof(run_st));
    if (run_st != 0) {
        kpi_IOCreateThread(
            [](void *) {
                if (!g.online || !g.lock || !g.hw_lock) return;
                kpi_IOLockLock(g.hw_lock);
                kpi_IOLockLock(g.lock);
                run_boot_selftests_locked();
                kpi_IOLockUnlock(g.lock);
                kpi_IOLockUnlock(g.hw_lock);
            },
            nullptr);
    }
    return true;
}

bool is_online() noexcept {
    return g.online;
}

void query_info(DeviceInfo &out) noexcept {
    mem_zero(&out, sizeof(out));
    out.hub_ident0 = g.hub_ident0;
    out.hub_ident1 = g.hub_ident1;
    out.hub_ident2 = g.hub_ident2;
    out.hub_ident3 = g.hub_ident3;
    out.core_ident0 = g.core_ident0;
    out.core_ident1 = g.core_ident1;
    out.core_ident2 = g.core_ident2;
    out.ver = g.ver;
    out.iprev = g.iprev;
    out.total_qpus = g.total_qpus;
    out.va_width = g.va_width;
    out.pa_width = g.pa_width;
    out.self_test_pass = g.self_test_pass;
    out.self_test_mbps = g.self_test_mbps;
    out.csd_self_test_pass = g.csd_self_test_pass;
    out.csd_gflops_x10 = g.csd_gflops_x10;
    out.tfu_jobs = g.tfu_jobs;
    out.cl_jobs = g.cl_jobs;
    out.csd_jobs = g.csd_jobs;

    mbox::Telemetry tel{};
    mbox::query_telemetry_cached(tel);
    out.board_rev = tel.board_rev;
    out.arm_cur_hz = tel.arm_cur_hz;
    out.arm_meas_hz = tel.arm_meas_hz;
    out.arm_max_hz = tel.arm_max_hz;
    out.v3d_cur_hz = tel.v3d_cur_hz;
    out.v3d_meas_hz = tel.v3d_meas_hz;
    out.v3d_max_hz = tel.v3d_max_hz;
    out.temp_millic = tel.temp_millic;
    out.throttled = tel.throttled;
}

/* What the allocator held when a client's buffer request failed (g.lock). */
struct BoShortfall {
    BoFailure why;
    uint32_t live, frontier, holes;
};

BoShortfall bo_shortfall_locked(BoFailure why) noexcept {
    return {why, __atomic_load_n(&g.live_bos, __ATOMIC_RELAXED), g.pages.frontier, g.pages.used};
}

// Rate-limited like failed waits: the first 32, then every 256th.
void log_bo_failure(const char *request, uint64_t arg, const BoShortfall &s) noexcept {
    const uint64_t n = __atomic_add_fetch(&g.bo_failures, 1u, __ATOMIC_RELAXED);
    if (n > 32u && (n % 256u) != 0u) return;
    klog("[malum:gpu] %s %llu failed: %s (%u buffers, VA frontier page 0x%x, %u holes; %llu failures)\n",
         request, static_cast<unsigned long long>(arg), bo_failure_name(s.why), s.live, s.frontier, s.holes,
         static_cast<unsigned long long>(n));
}

bool create_bo(size_t req_size, uintptr_t owner, BoCreateResult &out) noexcept {
    if (!g.online || owner == kKernelOwner) return false;
    void *kv = nullptr;
    IOBufferMemoryDescriptor *mem = alloc_bo_memory(req_size, &kv);
    kpi_IOLockLock(g.lock);
    g.bo_failure = req_size == 0u || req_size > kMaxBoBytes ? BoFailure::kSize : BoFailure::kMemory;
    BoEntry *bo = mem ? map_bo_memory_locked(req_size, mem, kv) : nullptr;
    const bool ok = (bo != nullptr);
    if (ok) {
        bo->owner = owner;
        out.handle = bo->handle;
        out.gpu_va = bo->gpu_va;
        out.aligned_size = bo->size_bytes;
    }
    const auto shortfall = bo_shortfall_locked(g.bo_failure);
    kpi_IOLockUnlock(g.lock);
    if (!ok) {
        if (mem) free_bo_memory(mem);
        log_bo_failure("CREATE_BUFFER bytes", req_size, shortfall);
    }
    return ok;
}

bool import_iosurface(uint32_t surface_id, task_t task, uintptr_t owner, BoCreateResult &out) noexcept {
    if (!g.online || owner == kKernelOwner) return false;
    kpi_IOLockLock(g.lock);
    g.bo_failure = BoFailure::kNone;
    BoEntry *bo = import_iosurface_locked(surface_id, task);
    const bool ok = (bo != nullptr);
    if (ok) {
        bo->owner = owner;
        out.handle = bo->handle;
        out.gpu_va = bo->gpu_va;
        out.aligned_size = bo->size_bytes;
    }
    const auto shortfall = bo_shortfall_locked(g.bo_failure);
    kpi_IOLockUnlock(g.lock);
    if (!ok) log_bo_failure("IMPORT_SURFACE id", surface_id, shortfall);
    return ok;
}

bool get_or_map_scanout_gpu_va(uint32_t display, uint32_t index, uint64_t base, size_t bytes,
                               BoCreateResult &out) noexcept {
    if (!g.online || !base || !bytes || display > 1u || index >= MALUM_DISPLAY_BUFFERS) return false;
    // Never nest the framebuffer lock inside the GPU lock. The descriptor holds
    // this allocation alive even if hot-plug retires the plane in between.
    bool dram = false;
    auto *md = display::retain_scanout_memory(display, index, dram, base, bytes);
    if (!md) return false;
    kpi_IOLockLock(g.lock);
    auto &slot = g.scanouts[display][index];
    auto *old = slot.buffer.handle ? find_bo_locked(slot.buffer.handle) : nullptr;
    const bool in_use = old && (old->pins || g.direct_owner || g.recovery.blocked());
    const bool ok = slot.resolve(
        base, bytes, out,
        [&](uint64_t address, size_t size) {
            auto *bo = map_phys_bo_locked(address, size);
            if (bo) {
                bo->ext_md = md;
                md = nullptr;
                if (old) destroy_bo_locked(old->handle);
            }
            return bo;
        },
        in_use);
    kpi_IOLockUnlock(g.lock);
    settle_lent();
    if (md) kpi_OSObject_release(reinterpret_cast<const OSObject *>(md));
    return ok;
}

bool register_scanout_conversion(uint32_t surface_id, task_t task, uintptr_t owner, uint32_t handle,
                                 uint32_t pitch) noexcept {
    if (!g.online || !task || !owner || !surface_id || !handle || !pitch) return false;
    kpi_IOLockLock(g.lock);
    auto *bo = find_bo_locked(handle);
    if (!bo || bo->owner != owner || bo->kind != kBoKindAlloc) {
        kpi_IOLockUnlock(g.lock);
        return false;
    }
    IOSurfaceRoot *root = get_surface_root_locked();
    IOSurface *surface = root ? kpi_IOSurfaceRoot_lookupSurface(root, surface_id, task) : nullptr;
    const uint32_t width = surface ? kpi_IOSurface_getWidth(surface) : 0u;
    const uint32_t height = surface ? kpi_IOSurface_getHeight(surface) : 0u;
    const uint32_t format = surface ? kpi_IOSurface_getPixelFormat(surface) : 0u;
    const bool valid = (needs_conversion(format) || format == kScanoutBgra) && width >= 640u &&
                       width <= 4096u && height >= 400u && height <= 2160u && pitch >= width * 4u &&
                       (pitch & 3u) == 0u && pitch / 4u <= 0xffffu &&
                       static_cast<uint64_t>(pitch) * height <= bo->size_bytes;
    if (valid) {
        if (bo->scanout_source != surface) {
            if (bo->scanout_source)
                kpi_OSObject_release(reinterpret_cast<const OSObject *>(bo->scanout_source));
            bo->scanout_source = surface;
            surface = nullptr;
        }
        bo->scanout_pitch = pitch;
    }
    if (surface) kpi_OSObject_release(reinterpret_cast<const OSObject *>(surface));
    kpi_IOLockUnlock(g.lock);
    if (!valid) {
        static uint32_t notes = 0u;
        if (__atomic_fetch_add(&notes, 1u, __ATOMIC_RELAXED) < 8u) {
            klog("[malum:dual-hdmi] scanout conversion rejected: surface=%u format=0x%08x %ux%u pitch=%u\n",
                 surface_id, format, width, height, pitch);
        }
    }
    return valid;
}

bool missing_conversion(uint32_t surface_id, task_t task, uintptr_t owner, bool hdr,
                        display::CopyTiming &waits) noexcept {
    if (!g.online || !task || !owner || !surface_id) return false;
    const auto start = now_usec();
    kpi_IOLockLock(g.lock);
    waits.buffers_us = now_usec() - start;
    auto *root = get_surface_root_locked();
    auto *surface = root ? kpi_IOSurfaceRoot_lookupSurface(root, surface_id, task) : nullptr;
    // BGRA may be imported on demand. Only reject a surface
    // that the copy path itself requires to have been staged.
    bool missing = false;
    if (surface) {
        missing = (hdr || needs_conversion(kpi_IOSurface_getPixelFormat(surface))) &&
                  !find_conversion(g.bos, g.bo_active_end, surface, owner, kpi_IOSurface_getWidth(surface),
                                   kpi_IOSurface_getHeight(surface));
    }
    if (surface) kpi_OSObject_release(reinterpret_cast<const OSObject *>(surface));
    kpi_IOLockUnlock(g.lock);
    return missing;
}

display::CopyResult present_iosurface_on_scanout(uint32_t surface_id, task_t task, uintptr_t owner,
                                                 uint32_t port, uint32_t buffer, uint64_t phys,
                                                 uint32_t capacity, display::Raster output, bool hdr,
                                                 display::Raster &layout,
                                                 display::CopyTiming &waits) noexcept {
    using display::CopyResult;
    waits = {};
    // All destination arguments come from the in-kernel display's acquired buffer.
    if (!g.online || !task || port >= 2u || buffer >= MALUM_DISPLAY_BUFFERS || !output.width ||
        output.width > 4096u || !output.height || output.height > 2160u || !phys || (phys & 4095u))
        return CopyResult::InvalidTarget;

    struct Target {
        uint64_t phys;
        uint32_t size;
        uint32_t handle;
    };
    static Target targets[2][MALUM_DISPLAY_BUFFERS]{};
    const uint64_t begin = now_usec();
    kpi_IOLockLock(g.hw_lock);
    const uint64_t hardware = now_usec();
    kpi_IOLockLock(g.lock);
    waits = {hardware - begin, now_usec() - hardware};
    IOSurfaceRoot *root = get_surface_root_locked();
    IOSurface *surf = root ? kpi_IOSurfaceRoot_lookupSurface(root, surface_id, task) : nullptr;
    if (!surf) {
        kpi_IOLockUnlock(g.lock);
        kpi_IOLockUnlock(g.hw_lock);
        return CopyResult::NoSurface;
    }
    const uint32_t format = kpi_IOSurface_getPixelFormat(surf);
    const auto raster = display::Raster::for_copy(kpi_IOSurface_getWidth(surf), kpi_IOSurface_getHeight(surf),
                                                  output, capacity);
    if (!raster.width) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(surf));
        kpi_IOLockUnlock(g.lock);
        kpi_IOLockUnlock(g.hw_lock);
        return CopyResult::InvalidTarget;
    }
    const auto [width, height, pitch] = raster;
    const auto bytes = pitch * height;
    layout = width == output.width && height == output.height ? display::Raster{} : raster;
    uint32_t src_pitch = kpi_IOSurface_getBytesPerRow(surf);
    const bool converted = hdr || needs_conversion(format);
    const bool direct = !converted && format == kScanoutBgra && src_pitch >= width * 4u &&
                        (src_pitch & 3u) == 0u && src_pitch / 4u <= 0xffffu;
    BoEntry *src = nullptr;
    if (converted) {
        src = find_conversion(g.bos, g.bo_active_end, surf, owner, width, height);
        if (src) src_pitch = src->scanout_pitch;
    } else if (direct) {
        for (uint32_t i = 0; i < g.bo_active_end; ++i) {
            if (g.bos[i].used && g.bos[i].iosurf == surf) {
                src = &g.bos[i];
                break;
            }
        }
    }
    const bool temporary = direct && !src;
    if (temporary) {
        src = map_iosurface_locked(surf);
    } else {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(surf));
    }

    auto &target = targets[port][buffer];
    BoEntry *dst = nullptr;
    if (src && src->pins < 0xffu && static_cast<uint64_t>(src_pitch) * height <= src->size_bytes) {
        if (target.handle != 0u && (target.phys != phys || target.size < bytes)) {
            (void)destroy_bo_locked(target.handle);
            target = {};
        }
        if (target.handle == 0u) {
            dst = map_phys_bo_locked(phys, bytes);
            if (dst) target = {phys, bytes, dst->handle};
        } else {
            dst = find_bo_locked(target.handle);
        }
    }
    if (!src || !dst) {
        if (temporary && src) (void)destroy_bo_locked(src->handle);
        kpi_IOLockUnlock(g.lock);
        kpi_IOLockUnlock(g.hw_lock);
        if (!direct && !converted) return CopyResult::Unsupported;
        if (converted && !src) return CopyResult::NoConversion;
        return CopyResult::Mapping;
    }
    const uint32_t source_handle = src->handle;
    ++src->pins;
    TfuJobReq req{};
    req.iia = src->gpu_va;
    req.iis = src_pitch >> 2;
    req.ioa = dst->gpu_va;
    req.ios = (height << 16) | width;
    req.ioc = (pitch >> 2) << 16;
    req.icfg = 101u << 16; // V3D 7.1 linear 32-bit raster blit, as used by the Metal bundle.
    kpi_IOLockUnlock(g.lock);
    const bool ok = submit_tfu_locked(req, nullptr);
    kpi_IOLockLock(g.lock);
    src = find_bo_locked(source_handle);
    if (src) {
        // A failed copy was stopped by a reset. Keep its source only if that reset did not finish.
        if (ok || !g.recovery.blocked()) {
            --src->pins;
            if (temporary) (void)destroy_bo_locked(source_handle);
        }
    }
    kpi_IOLockUnlock(g.lock);
    kpi_IOLockUnlock(g.hw_lock);
    settle_lent();
    return ok ? CopyResult::Done : CopyResult::Fault;
}

/* Take g.lock to release memory of 'owner'. A direct job names no buffers, so if one of this client
 * is running on another thread, wait for it first: hw_lock is then held too, and returned as true. */
static bool lock_for_release(uintptr_t owner) noexcept {
    kpi_IOLockLock(g.lock);
    if (g.direct_owner != owner) return false;
    kpi_IOLockUnlock(g.lock);
    kpi_IOLockLock(g.hw_lock);
    kpi_IOLockLock(g.lock);
    return true;
}

bool destroy_bo(uint32_t handle, uintptr_t owner) noexcept {
    if (!g.online || owner == kKernelOwner) return false;
    const bool hw_held = lock_for_release(owner);
    /* Only the creating client may free a BO; kernel BOs (OOM overflow, FB) never.
     * A BO pinned by a queued or running v2 job cannot be freed until it retires. */
    BoEntry *bo = find_bo_locked(handle);
    const bool ok =
        bo && bo->owner == owner && bo->pins == 0u && !g.recovery.blocked() && destroy_bo_locked(handle);
    kpi_IOLockUnlock(g.lock);
    if (hw_held) kpi_IOLockUnlock(g.hw_lock);
    settle_lent();
    return ok;
}

uint32_t release_owner(uintptr_t owner) noexcept {
    if (!g.online || owner == kKernelOwner) return 0u;
    quiesce_owner(owner); /* uAPI v2: no queued/running job may still use these BOs */
    uint32_t freed = 0u;
    const bool hw_held = lock_for_release(owner);
    for (uint32_t i = 0; i < kMaxBos; ++i) {
        if (!g.bos[i].used || g.bos[i].owner != owner) continue;
        if (g.bos[i].pins != 0u || g.recovery.blocked()) {
            /* quiesce timed out: the GPU may still use it, so leak rather than free */
            klog("[malum:gpu] release_owner: BO %u still pinned (%u), leaked\n", g.bos[i].handle,
                 g.bos[i].pins);
            continue;
        }
        if (destroy_bo_locked(g.bos[i].handle)) ++freed;
    }
    kpi_IOLockUnlock(g.lock);
    if (hw_held) kpi_IOLockUnlock(g.hw_lock);
    settle_lent();
    return freed;
}

IOMemoryDescriptor *retain_bo_memory(uint32_t handle, uintptr_t owner) noexcept {
    if (!g.online) return nullptr;
    kpi_IOLockLock(g.lock);
    BoEntry *bo = find_bo_locked(handle);
    if (bo && bo->owner != owner) bo = nullptr;
    IOMemoryDescriptor *md = nullptr;
    void *stale = nullptr;
    size_t bytes = 0u;
    if (bo) {
        /* No cache maintenance ran for this buffer so far (pi5_v3d_d4). The kernel's cached mapping may have
         * been read ahead into the cache before the GPU wrote. */
        if (!bo->cpu_mapped && bo->kind == kBoKindAlloc && !g.bo_uncached) {
            stale = bo->kvaddr;
            bytes = bo->size_bytes;
        }
        bo->cpu_mapped = true;
        md = (bo->kind == kBoKindAlloc) ? reinterpret_cast<IOMemoryDescriptor *>(bo->mem) : bo->ext_md;
    }
    if (md) kpi_OSObject_retain(reinterpret_cast<const OSObject *>(md));
    kpi_IOLockUnlock(g.lock);
    if (md && stale) cpu_cache_clean_inv(stale, bytes); /* md keeps the memory */
    return md;
}

/* Cache maintenance on a whole buffer, counted: with large buffers it can cost more than the job. */
void clean_buffer(void *kvaddr, size_t bytes, size_t buffer_bytes, CleanCaller caller) noexcept {
    const uint64_t start = now_usec();
    cpu_cache_clean_inv(kvaddr, bytes);
    const uint64_t us = now_usec() - start;
    __atomic_add_fetch(&g.clean_us, us, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g.clean_bytes, bytes, __ATOMIC_RELAXED);
    CleanStats &by = g.clean[caller];
    __atomic_add_fetch(&by.us, us, __ATOMIC_RELAXED);
    __atomic_add_fetch(&by.calls, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&by.bytes[clean_size_class(buffer_bytes)], bytes, __ATOMIC_RELAXED);
}

bool cache_sync_bo(uint32_t handle, uintptr_t owner, uint64_t address, uint64_t bytes) noexcept {
    if (!g.online) return false;
    kpi_IOLockLock(g.lock);
    BoEntry *bo = find_bo_locked(handle);
    uint64_t first = 0u, count = bo ? bo->size_bytes : 0u;
    const bool ok = (bo != nullptr && bo->owner == owner && bo->kvaddr != nullptr) &&
                    (!bytes || malum_sync_range(bo->gpu_va, bo->size_bytes, address, bytes, &first, &count));
    if (!ok) {
        kpi_IOLockUnlock(g.lock);
        return false;
    }
    if (g.d4_opt_enabled && !bo->cpu_mapped) {
        g.d4_skipped_syncs++;
        g.d4_skipped_bytes += count;
        kpi_IOLockUnlock(g.lock);
        return true;
    }
    void *const kvaddr = static_cast<uint8_t *>(bo->kvaddr) + first;
    const size_t size_bytes = bo->size_bytes;
    const CleanCaller caller = bytes ? kCleanRange : kCleanCall;
    if (bo->pins < 0xffu) {
        ++bo->pins;
        kpi_IOLockUnlock(g.lock);
        clean_buffer(kvaddr, count, size_bytes, caller);
        kpi_IOLockLock(g.lock);
        BoEntry *bo2 = find_bo_locked(handle);
        if (bo2 && bo2->pins) --bo2->pins;
        kpi_IOLockUnlock(g.lock);
    } else {
        clean_buffer(kvaddr, count, size_bytes, caller);
        kpi_IOLockUnlock(g.lock);
    }
    return true;
}

namespace {

// Is the handle, or the GPU address, one of the scanout buffers' mappings? Under the V3D lock.
bool scanout_mapping(uint32_t handle) noexcept {
    for (const auto &display : g.scanouts)
        for (const auto &m : display)
            if (m.owns(handle)) return true;
    return false;
}

bool scanout_target(uint32_t address) noexcept {
    for (const auto &display : g.scanouts)
        for (const auto &m : display)
            if (m.contains(address)) return true;
    return false;
}

bool owner_can_reference_bo_locked(const BoEntry &bo, uintptr_t owner, bool allow_fb) noexcept {
    if (!bo.used) return false;
    if (owner == kKernelOwner) return true;
    if (bo.owner == owner) return true;
    /* Only the shared scanout FB BOs (never internal OOM overflow pool BOs!) may be referenced:
     * the firmware framebuffer and the second scanout buffer of the two-buffer flip. */
    return allow_fb && scanout_mapping(bo.handle) && v3d_svc::can_access_scanout();
}

// The address index proves containment only. Every path still applies
// the client's access policy before using the handle or submitting work.
const BoEntry *job_buffer(uintptr_t owner, uint64_t address, uint64_t bytes, bool display) noexcept {
    const auto *bo = g.addresses->resolve(g.bos, address, bytes);
    return bo && owner_can_reference_bo_locked(*bo, owner, display) ? bo : nullptr;
}

bool validate_cl_job_locked(const ClJobReq &req, uintptr_t owner) noexcept {
    return command_spans(req, [owner](uint32_t address, uint32_t bytes) {
        return job_buffer(owner, address, bytes, false) != nullptr;
    });
}

} // namespace

/* Call with g.lock held, before the direct job starts; and after it, still under hw_lock. */
static inline void direct_begin_locked(uintptr_t owner) noexcept {
    g.direct_owner = owner;
}
static void direct_end() noexcept {
    kpi_IOLockLock(g.lock);
    g.direct_owner = 0u;
    kpi_IOLockUnlock(g.lock);
}

static uint32_t g_fb_stall_logs = 0u;

bool submit_tfu(const TfuJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept {
    if (!g.online) return false;
    kpi_IOLockLock(g.hw_lock);
    kpi_IOLockLock(g.lock);
    const bool valid = job_buffer(owner, req.iia, 16, true) && job_buffer(owner, req.ioa, 16, true);
    if (valid) direct_begin_locked(owner);
    kpi_IOLockUnlock(g.lock);
    const bool ok = valid && submit_tfu_locked(req, elapsed_us);
    if (valid) direct_end();
    bool to_fb = false;
    uint64_t presents = 0ULL, gap_us = 0ULL;
    uint32_t prev_ios = 0u;
    if (ok && scanout_target(req.ioa)) {
        to_fb = true;
        const uint64_t now = now_usec();
        if (g.fb_last_present_us != 0ULL && now > g.fb_last_present_us) gap_us = now - g.fb_last_present_us;
        g.fb_last_present_us = now;
        prev_ios = g.fb_last_ios;
        g.fb_last_ios = req.ios;
        presents = ++g.fb_presents;
    }
    kpi_IOLockUnlock(g.hw_lock);
    if (to_fb) {
        /* Serial-visible proof that WindowServer is still presenting (it does not log to serial):
         * first presents, every 600th, size changes, and (capped) resumption after a >5 s gap.
         * An idle desktop legitimately stops presenting, so a gap alone is not an error. */
        if (presents <= 3ULL || (presents % 600ULL) == 0ULL || req.ios != prev_ios) {
            klog("[malum:gpu] FB present #%llu via TFU %ux%u gap=%llums\n",
                 static_cast<unsigned long long>(presents), req.ios & 0xffffu, req.ios >> 16,
                 static_cast<unsigned long long>(gap_us / 1000ULL));
            if (g.irq.enabled && (presents == 1ULL || (presents % 600ULL) == 0ULL)) {
                klog("[malum:gpu] IRQ stats: hub=%llu core=%llu wakes=%llu fast=%llu waits=%llu to=%llu | D4 "
                     "skip=%llu (%llu KiB)\n",
                     static_cast<unsigned long long>(g.irq.hub_irqs),
                     static_cast<unsigned long long>(g.irq.core_irqs),
                     static_cast<unsigned long long>(g.irq.wakes),
                     static_cast<unsigned long long>(g.irq.fast_hits),
                     static_cast<unsigned long long>(g.irq.irq_waits),
                     static_cast<unsigned long long>(g.irq.timeouts),
                     static_cast<unsigned long long>(g.d4_skipped_syncs),
                     static_cast<unsigned long long>(g.d4_skipped_bytes >> 10));
            }
        } else if (gap_us > 5000000ULL && g_fb_stall_logs < 32u) {
            ++g_fb_stall_logs;
            klog("[malum:gpu] FB present #%llu resumed after %llums stall\n",
                 static_cast<unsigned long long>(presents),
                 static_cast<unsigned long long>(gap_us / 1000ULL));
        }
    }
    return ok;
}

static uint32_t g_cl_fail_logs = 0u;

bool submit_cl(const ClJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept {
    if (!g.online) return false;
    kpi_IOLockLock(g.hw_lock);
    kpi_IOLockLock(g.lock);
    const bool valid = validate_cl_job_locked(req, owner);
    if (valid) direct_begin_locked(owner);
    kpi_IOLockUnlock(g.lock);
    const bool ok = valid && submit_cl_locked(req, elapsed_us);
    if (valid) direct_end();
    kpi_IOLockUnlock(g.hw_lock);
    settle_lent(); /* tile memory added while binning */
    /* One line per failed job (first 64), with the job's addresses, so a user-space
     * CLIF dump can be matched to the fault/timeout line printed above it. */
    if (!ok && g_cl_fail_logs < 64u) {
        ++g_cl_fail_logs;
        klog("[malum:gpu] SUBMIT_CL %s: owner=%p bcl=0x%08x..0x%08x rcl=0x%08x..0x%08x "
             "qma=0x%08x qms=0x%x qts=0x%08x cl_jobs=%llu\n",
             valid ? "FAILED on the GPU" : "REJECTED (addresses not in caller's BOs)",
             reinterpret_cast<void *>(owner), req.bcl_start, req.bcl_end, req.rcl_start, req.rcl_end, req.qma,
             req.qms, req.qts, g.cl_jobs);
    }
    return ok;
}

bool submit_cl_batch(const ClBatchReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept {
    if (!g.online || req.pre_sync_count > 32u || req.post_sync_count > 4u) return false;
    kpi_IOLockLock(g.hw_lock);
    kpi_IOLockLock(g.lock);
    if (!validate_cl_job_locked(req.cl, owner)) {
        kpi_IOLockUnlock(g.lock);
        kpi_IOLockUnlock(g.hw_lock);
        return false;
    }
    for (uint32_t i = 0; i < req.pre_sync_count; ++i) {
        BoEntry *bo = find_bo_locked(req.pre_sync_handles[i]);
        if (!bo || !owner_can_reference_bo_locked(*bo, owner, true)) {
            kpi_IOLockUnlock(g.lock);
            kpi_IOLockUnlock(g.hw_lock);
            return false;
        }
        if (bo->kvaddr) {
            if (g.d4_opt_enabled && !bo->cpu_mapped) {
                g.d4_skipped_syncs++;
                g.d4_skipped_bytes += bo->size_bytes;
            } else {
                cpu_cache_clean_inv(bo->kvaddr, bo->size_bytes);
            }
        }
    }
    for (uint32_t i = 0; i < req.post_sync_count; ++i) {
        BoEntry *bo = find_bo_locked(req.post_sync_handles[i]);
        if (!bo || !owner_can_reference_bo_locked(*bo, owner, true)) {
            kpi_IOLockUnlock(g.lock);
            kpi_IOLockUnlock(g.hw_lock);
            return false;
        }
    }
    direct_begin_locked(owner);
    kpi_IOLockUnlock(g.lock);
    const bool ok = submit_cl_locked(req.cl, elapsed_us);
    direct_end();
    if (ok && req.post_sync_count) {
        kpi_IOLockLock(g.lock);
        for (uint32_t i = 0; i < req.post_sync_count; ++i) {
            BoEntry *bo = find_bo_locked(req.post_sync_handles[i]);
            if (bo && bo->kvaddr) {
                if (g.d4_opt_enabled && !bo->cpu_mapped) {
                    g.d4_skipped_syncs++;
                    g.d4_skipped_bytes += bo->size_bytes;
                } else {
                    cpu_cache_clean_inv(bo->kvaddr, bo->size_bytes);
                }
            }
        }
        kpi_IOLockUnlock(g.lock);
    }
    kpi_IOLockUnlock(g.hw_lock);
    settle_lent();
    return ok;
}

bool submit_csd(const CsdJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept {
    if (!g.online) return false;
    kpi_IOLockLock(g.hw_lock);
    kpi_IOLockLock(g.lock);
    const uint64_t code_va = static_cast<uint64_t>(req.cfg[5]) & ~0x7ULL;
    const uint64_t unif_va = static_cast<uint64_t>(req.cfg[6]);
    bool ok = job_buffer(owner, code_va, 8, false) != nullptr;
    if (ok && unif_va != 0ULL) ok = job_buffer(owner, unif_va, 4, false) != nullptr;
    if (ok) direct_begin_locked(owner);
    kpi_IOLockUnlock(g.lock);
    if (ok) {
        ok = submit_csd_locked(req, elapsed_us);
        direct_end();
    }
    kpi_IOLockUnlock(g.hw_lock);
    return ok;
}

/* =========================================================================
 * uAPI v2: asynchronous job queue (see v3d71_hw.hpp)
 *
 * Locks: g.lock (V3D + BO table) and q.lock (ring + counters) are never held
 * together. The worker pops a job under q.lock, runs it under g.lock exactly
 * like the v1 path (so v1 and v2 jobs are serialised), then retires it under
 * q.lock. Retirement is in FIFO order, so "completed" is a plain counter.
 *
 * Waiting: the worker blocks on &q.count via IOLockSleep while idle and is
 * woken immediately by queue_job() via IOLockWakeup. WAIT_SEQNO and
 * quiesce_owner() block on &q.storage->history.completed via IOLockSleepDeadline and are woken
 * immediately on every job retirement, avoiding IOSleep(1) polling latency.
 * ========================================================================= */
namespace {

constexpr uint32_t kQueueDepth = 64u;
enum : uint8_t { kJobFree = 0, kJobCl = 1, kJobTfu = 2, kJobCsd = 3 };

struct QueuedJob {
    uint8_t type;
    bool cancelled;
    bool private_memory;
    uint8_t pad_;
    uint32_t flags;
    uint32_t bo_count;
    uint32_t pad2_;
    uintptr_t owner;
    uint64_t seqno;
    union {
        ClJobReq cl;
        TfuJobReq tfu;
        CsdJobReq csd;
    };
    uint64_t reads; /* bit n: the job cannot write bo_handles[n] (MALUM_JOB_READS) */
    uint32_t bo_handles[kV2MaxJobBos];
};

/* mem_copy and mem_zero work byte by byte; these run for every job, also with the queue locked */
using JobWord = uint64_t __attribute__((may_alias));
constexpr uint32_t kJobWords = sizeof(QueuedJob) / sizeof(JobWord);
static_assert(alignof(QueuedJob) == alignof(JobWord) && sizeof(QueuedJob) % sizeof(JobWord) == 0);

void copy_job(QueuedJob &to, const QueuedJob &from) noexcept {
    auto *d = reinterpret_cast<JobWord *>(&to);
    const auto *s = reinterpret_cast<const JobWord *>(&from);
    for (uint32_t i = 0; i < kJobWords; ++i)
        d[i] = s[i];
}

void clear_job(QueuedJob &job) noexcept {
    auto *d = reinterpret_cast<JobWord *>(&job);
    for (uint32_t i = 0; i < kJobWords; ++i)
        d[i] = 0;
}

/* QUERY_QUEUE detail words of a recent failure (v3d_jobs.h) */
struct FailRecord {
    uint64_t seqno;
    uintptr_t owner;
    uint64_t words[MALUM_QUEUE_DETAIL_WORDS - MALUM_QUEUE_DETAIL];
};
inline constexpr uint32_t kFailRecords = 16u;

struct QueueStorage {
    QueuedJob ring[kQueueDepth];
    uint64_t paired;
    CompletionHistory<4 * kQueueDepth> history;
    FailRecord failures[kFailRecords];
    uint32_t next_failure;
    uint64_t mmu_faults, timeouts, last_failure; /* read without q.lock by query_perf_stats */
    uint64_t last_failure_job, last_failure_words[3], soft_fault[4]; /* the same */
    struct { /* report_stuck_rcl's, worker thread only */
        uint8_t rcl[2048], list[256], near[96];
        char text[1024];
    } stuck;
};

struct JobQueue {
    IOLock *lock;
    QueueStorage *storage;
    uint32_t head;  /* next job to run */
    uint32_t count; /* queued, not yet popped */
    volatile uint32_t count_atomic;
    uint64_t submitted; /* last seqno handed out */
    volatile uint64_t submitted_atomic;
    volatile uint64_t completed_atomic;
    uint64_t last_failed;
    uint64_t failed_jobs;
    uintptr_t running_owner;    /* owner of the job currently executing on CT1/TFU, 0 if none */
    uintptr_t prefetched_owner; /* owner of the next CL job pipelined on CT0, 0 if none */
    bool worker_sleeping;
    bool reclaim; /* destroyed buffers wait for a flush: do it when no job comes (lock) */
    uint32_t seqno_waiters;
    bool worker_started;
};

JobQueue q{};

/* Lazily set up on the first v2 submit, so a kernel with this patch boots exactly
 * like one without it until a v2 client appears. Called with no lock held; the
 * first-use race is closed by doing it under g.lock. */
void worker_thread(void *) noexcept;

bool ensure_queue() noexcept {
    if (q.worker_started) return true;
    kpi_IOLockLock(g.lock);
    bool ok = q.worker_started;
    if (!ok) {
        if (!q.lock) q.lock = kpi_IOLockAlloc();
        if (!q.storage) {
            q.storage = static_cast<QueueStorage *>(kpi_IOMallocData(sizeof(QueueStorage)));
            if (q.storage) mem_zero(q.storage, sizeof(QueueStorage));
        }
        if (q.lock && q.storage && kpi_IOCreateThread(worker_thread, nullptr)) {
            q.worker_started = true;
            ok = true;
            klog("[malum:gpu] uAPI v2 job queue started (depth %u)\n", kQueueDepth);
        }
    }
    kpi_IOLockUnlock(g.lock);
    return ok;
}

/* Have the GPU forget removed mappings now, then free that memory. Waits for the running job. No job runs while
 * hw_lock is free: the worker waits for a binning that ran ahead before it lets go. */
void reclaim_lent() noexcept {
    kpi_IOLockLock(g.hw_lock);
    if (!g.recovery.blocked()) (void)g.mappings.synchronize(mmu_flush_all);
    kpi_IOLockUnlock(g.hw_lock);
    return_lent();
}

/* After buffers were destroyed, with no lock held. The next job's flush covers them, and the worker frees them
 * after it. If no job comes the worker does both by itself. The caller waits only when much memory is held. */
constexpr uint64_t kMaxLentBytes = 128ULL << 20;
void settle_lent() noexcept {
    if (!any_lent()) return;
    if (!q.worker_started || __atomic_load_n(&g.lent_bytes, __ATOMIC_RELAXED) > kMaxLentBytes) {
        reclaim_lent();
        return;
    }
    kpi_IOLockLock(q.lock);
    q.reclaim = true;
    if (q.worker_sleeping) kpi_IOLockWakeup(q.lock, &q.count, /*oneThread=*/true);
    kpi_IOLockUnlock(q.lock);
}

void unpin_locked(const QueuedJob &j) noexcept {
    for (uint32_t i = 0; i < j.bo_count; ++i) {
        BoEntry *bo = find_bo_locked(j.bo_handles[i]);
        if (bo && bo->pins) --bo->pins;
    }
}

/* The buffer a faulting GPU address lies in or has run past (within 16 groups), or the
 * released one it lay in (g.lock). Returns MALUM_FAILF_* bits. */
uint32_t classify_va_locked(uint64_t va, const QueuedJob &job, uint32_t &handle, uint32_t &rel,
                            const BoEntry *&hit) noexcept {
    handle = rel = 0u;
    hit = nullptr;
    if (!g.addresses || !g.bos || va >= BufferIndex::extent) return 0u;
    auto listed = [&job](uint32_t h) noexcept -> uint32_t {
        for (uint32_t i = 0; i < job.bo_count; ++i)
            if (job.bo_handles[i] == h) return MALUM_FAILF_LISTED;
        return 0u;
    };
    const uint64_t group = va / BufferIndex::stride;
    if (!g.addresses->entries[group]) {
        if (const auto *r = g_released.find(static_cast<uint32_t>(va))) {
            handle = r->handle;
            rel = static_cast<uint32_t>(va) - r->va;
            return MALUM_FAILF_FREED | listed(r->handle);
        }
    }
    for (uint64_t back = 0; back < 16u && back <= group; ++back) {
        const uint16_t token = g.addresses->entries[group - back];
        if (!token || token > kMaxBos) continue;
        const BoEntry &bo = g.bos[token - 1u];
        if (!bo.used || va < bo.gpu_va) continue;
        const uint64_t end = uint64_t{bo.gpu_va} + bo.size_bytes;
        handle = bo.handle;
        hit = &bo;
        rel = static_cast<uint32_t>(va < end ? va - bo.gpu_va : va - end);
        return (va < end ? MALUM_FAILF_IN_BO : MALUM_FAILF_PAST_BO) | listed(bo.handle);
    }
    return 0u;
}

const char *job_type_name(uint8_t type) noexcept {
    return type == kJobCl ? "CL" : type == kJobCsd ? "CSD" : "TFU";
}

LogGate g_failure_log{48u, 10000000u, 0u, 0u, 0u}; /* worker thread */

/* The QUERY_QUEUE detail of a failed job, and its kernel log (worker thread only). */
FailRecord describe_failure(const QueuedJob &job, const FailNote &n, uint32_t reset_flags,
                            uint32_t soft_faults) noexcept {
    FailRecord r{};
    r.seqno = job.seqno;
    r.owner = job.owner;
    uint32_t flags = reset_flags | n.flags;
    const uint64_t va = fault_address(n.vio, g.va_width);
    uint32_t handle = 0u, rel = 0u, size = 0u, pins = 0u, kind = 0u;
    bool own = false;
    if ((n.hsts & kHubIntMmuErr) != 0u && n.regs) {
        flags |= MALUM_FAILF_VA;
        if (n.hsts & kHubIntMmuWrv) flags |= MALUM_FAILF_WRITE;
        if (n.hsts & kHubIntMmuCap) flags |= MALUM_FAILF_CAP;
        kpi_IOLockLock(g.lock);
        const BoEntry *bo = nullptr;
        flags |= classify_va_locked(va, job, handle, rel, bo);
        if (bo) {
            size = static_cast<uint32_t>(bo->size_bytes);
            pins = bo->pins;
            kind = bo->kind;
            own = bo->owner == job.owner;
        }
        kpi_IOLockUnlock(g.lock);
    } else if (n.where) {
        /* a render list that stopped: where its reader was (report_stuck_rcl) */
        flags |= uint32_t{n.where} << MALUM_FAILF_WHERE_SHIFT;
        handle = n.where_handle;
        rel = n.where_offset;
    }
    r.words[0] = failure_word(n.reason, flags, n.ct0cs, n.ct1cs) | (uint64_t{soft_faults & 0xffu} << 8);
    /* compute and TFU jobs have no control list */
    r.words[1] = (flags & MALUM_FAILF_VA)             ? va
                 : job.type != kJobCl                 ? 0u
                 : n.reason == MALUM_FAIL_BCL_TIMEOUT ? n.ct0ca
                                                      : n.ct1ca;
    r.words[2] = handle | (uint64_t{rel} << 32);
    r.words[3] = n.phase_us;

    uint64_t held = 0;
    if (!g_failure_log.admit(now_usec(), held)) return r;
    klog("[malum:gpu] job seq=%llu %s owner=%p FAILED %s after %lluus%s reset=%s (%llu ok, %llu failed) "
         "irq_timeouts=%llu, %u page-table faults absorbed before, %llu failure logs held back\n",
         static_cast<unsigned long long>(job.seqno), job_type_name(job.type),
         reinterpret_cast<void *>(job.owner), malum_fail_name(n.reason),
         static_cast<unsigned long long>(n.phase_us),
         (flags & MALUM_FAILF_MOVING) ? " (control list still moving)" : "",
         (flags & MALUM_FAILF_BLOCKED) ? "FAILED"
         : (flags & MALUM_FAILF_RESET) ? "done"
                                       : "none",
         static_cast<unsigned long long>(__atomic_load_n(&g.recovery.completed, __ATOMIC_RELAXED)),
         static_cast<unsigned long long>(__atomic_load_n(&g.recovery.failed, __ATOMIC_RELAXED)),
         static_cast<unsigned long long>(g.irq.timeouts), soft_faults, static_cast<unsigned long long>(held));
    if (!n.regs) return r;
    klog("[malum:gpu]   ct0 cs=%x ca=%x ea=%x  ct1 cs=%x ca=%x ea=%x  sts=%x hub=%x waited=%x/%x bpca=%x "
         "bpcs=%x\n",
         n.ct0cs, n.ct0ca, n.ct0ea, n.ct1cs, n.ct1ca, n.ct1ea, n.int_sts, n.hub_sts, n.csts, n.hsts, n.bpca,
         n.bpcs);
    if (!(flags & MALUM_FAILF_VA)) return r;
    const char *where = "no buffer near";
    if (flags & MALUM_FAILF_IN_BO)
        where = "inside";
    else if (flags & MALUM_FAILF_PAST_BO)
        where = "past the end of";
    else if (flags & MALUM_FAILF_FREED)
        where = "inside released";
    klog("[malum:gpu]   mmu ctl=%x vio=%x va=0x%llx: %s h=%u 0x%x%s size=0x%x kind=%u pins=%u %s%s\n",
         n.mmu_ctl, n.vio, static_cast<unsigned long long>(va), where, handle, rel,
         (flags & MALUM_FAILF_PAST_BO) ? " bytes" : "", size, kind, pins,
         (flags & MALUM_FAILF_LISTED) ? "listed" : "NOT in the job's list",
         (flags & (MALUM_FAILF_IN_BO | MALUM_FAILF_PAST_BO)) && !own ? ", another client's" : "");
    return r;
}

/* A render list past its deadline gets this much longer before it is called stuck: one that
 * ends in it was slow (and its job succeeds), one that does not is reported below. */
inline constexpr uint32_t kRclGraceUs = 200000u;
LogGate g_rcl_late_log{32u, 10000000u, 0u, 0u, 0u}; /* worker thread */
LogGate g_rcl_stuck_log{8u, 60000000u, 0u, 0u, 0u}; /* worker thread */
uint64_t g_rcl_late_jobs;                           /* atomic */

/* The CPU-visible buffer holding GPU address va (g.lock). */
static_assert(BufferIndex::extent >= (1ULL << 32), "every 32-bit GPU address has an index entry");
const BoEntry *mapped_bo_at_locked(uint32_t va) noexcept {
    if (!g.addresses || !g.bos) return nullptr;
    const uint64_t group = va / BufferIndex::stride;
    for (uint64_t back = 0; back < 16u && back <= group; ++back) {
        const uint16_t token = g.addresses->entries[group - back];
        if (!token || token > kMaxBos) continue;
        const BoEntry &bo = g.bos[token - 1u];
        if (bo.used && va >= bo.gpu_va && va - bo.gpu_va < bo.size_bytes) return &bo;
    }
    return nullptr;
}

/* Copies up to n bytes from va on, inside the buffer that holds va, through its kernel mapping
 * (g.lock). The GPU wrote some of it (tile lists), so the CPU lines go first. Returns the bytes
 * copied: 0 without a mapped buffer. */
uint32_t read_gpu_bytes_locked(uint32_t va, uint8_t *out, uint32_t n) noexcept {
    const BoEntry *bo = mapped_bo_at_locked(va);
    if (!bo || !bo->kvaddr) return 0u;
    const uint32_t rel = va - bo->gpu_va;
    const uint64_t left = bo->size_bytes - rel;
    if (n > left) n = static_cast<uint32_t>(left);
    uint8_t *src = static_cast<uint8_t *>(bo->kvaddr) + rel;
    cpu_cache_clean_inv(src, n);
    mem_copy(out, src, n);
    return n;
}

void klog_text(const char *prefix, const char *text, uint32_t len) noexcept {
    /* IOLog lines stay short: the text goes out in pieces */
    constexpr uint32_t kPiece = 160u;
    char piece[kPiece + 1u];
    for (uint32_t at = 0; at < len || at == 0u; at += kPiece) {
        uint32_t k = 0;
        for (; k < kPiece && at + k < len; ++k)
            piece[k] = text[at + k];
        piece[k] = 0;
        klog("[malum:gpu]   %s%s%s\n", prefix, at ? "... " : "", piece);
        if (len == 0u) break;
    }
}

void note_late_rcl(uint64_t seqno, uint64_t render_us, uint32_t ca_due) noexcept {
    __atomic_add_fetch(&g_rcl_late_jobs, 1ULL, __ATOMIC_RELAXED);
    uint64_t held = 0;
    if (!g_rcl_late_log.admit(now_usec(), held)) return;
    klog("[malum:gpu] job seq=%llu RCL finished after %lluus, past its 500000us deadline (ca=0x%x at the "
         "deadline); counted a success, %llu such logs held back\n",
         static_cast<unsigned long long>(seqno), static_cast<unsigned long long>(render_us), ca_due,
         static_cast<unsigned long long>(held));
}

/* What the reader of a render list that stopped was on, before the reset (worker thread,
 * hw_lock held): where CT1CA lies, the job's RCL layout, and the bytes around CT1CA. Fills in
 * n.where for the client's detail words; logs at most 8 jobs a minute. */
void report_stuck_rcl(uint64_t seqno, const ClJobReq &cl, FailNote &n, uint32_t ca_due,
                      uint32_t cs_due) noexcept {
    if (!q.storage) return;
    uint8_t *const rcl = q.storage->stuck.rcl, *const list = q.storage->stuck.list,
                   *const near = q.storage->stuck.near;
    char *const text = q.storage->stuck.text;
    constexpr uint32_t kText = sizeof q.storage->stuck.text, kRcl = sizeof q.storage->stuck.rcl;
    constexpr uint32_t kList = sizeof q.storage->stuck.list, kNear = sizeof q.storage->stuck.near;
    const uint32_t rcl_len = cl.rcl_end > cl.rcl_start ? cl.rcl_end - cl.rcl_start : 0u;
    const uint32_t ca = n.ct1ca;
    /* the 32-byte line CT1CA is in, with one line either side */
    const uint32_t near_va = ca >= 32u ? (ca & ~31u) - 32u : 0u;
    kpi_IOLockLock(g.lock);
    const uint32_t rcl_n =
        rcl_len ? read_gpu_bytes_locked(cl.rcl_start, rcl, rcl_len < kRcl ? rcl_len : kRcl) : 0u;
    const BoEntry *holder = mapped_bo_at_locked(ca);
    const uint32_t holder_handle = holder ? holder->handle : 0u;
    const uint32_t holder_rel = holder ? ca - holder->gpu_va : 0u;
    /* the window starts inside the holder, so a list at a buffer's start still shows */
    const uint32_t from = holder && near_va < holder->gpu_va ? holder->gpu_va : near_va;
    const uint32_t near_n = holder ? read_gpu_bytes_locked(from, near, kNear) : 0u;
    kpi_IOLockUnlock(g.lock);

    const RclLayout l = rcl_n ? rcl_layout(rcl, rcl_n) : RclLayout{};
    const ClPlace at = place_cl_address(ca, cl.rcl_start, cl.rcl_end, l, cl.qma, cl.qms);
    const ClWhere where = at.where != kWhereUnknown ? at.where : holder ? kWhereOther : kWhereUnknown;
    n.where = static_cast<uint8_t>(where);
    n.where_handle = holder_handle;
    n.where_offset = at.where != kWhereUnknown ? at.offset : holder_rel;

    uint64_t held = 0;
    if (!g_rcl_stuck_log.admit(now_usec(), held)) return;
    TextOut o{text, kText, 0};
    text[0] = 0;
    o.str("stopped at ca=0x");
    o.hex(ca);
    o.str(" (0x");
    o.hex(ca_due);
    o.str(" at the deadline) cs=0x");
    o.hex(n.ct1cs);
    o.str(" (0x");
    o.hex(cs_due);
    o.str(") ea=0x");
    o.hex(n.ct1ea);
    o.str(" rcl=0x");
    o.hex(cl.rcl_start);
    o.str("..0x");
    o.hex(cl.rcl_end);
    o.str(" tiles=0x");
    o.hex(cl.qma);
    o.str("+0x");
    o.hex(cl.qms);
    o.str(": ");
    switch (at.where) {
    case kWhereRcl: {
        if (at.offset == rcl_len) {
            o.str("render list end +0x");
            o.hex(at.offset);
            o.str(", every packet read, the last tile unfinished");
            break;
        }
        const ClPacket k = cl_packet_at(rcl, rcl_n, at.offset);
        uint32_t coord = 0;
        cl_walk(rcl, rcl_n, [&](const ClPacket &p) noexcept {
            if (p.length && p.op == kClSupertileCoordinates && p.offset < k.offset) ++coord;
        });
        o.str("render list +0x");
        o.hex(at.offset);
        o.str(", packet ");
        o.dec(k.op);
        o.str(k.length ? "" : "?");
        o.str(" at +0x");
        o.hex(k.offset);
        o.str(", after ");
        o.dec(coord);
        o.str(" of ");
        o.dec(l.supertiles);
        o.str(" supertiles");
        break;
    }
    case kWhereGeneric:
        o.str("generic tile list ");
        o.dec(at.list);
        o.str(" +0x");
        o.hex(at.offset);
        break;
    case kWhereTileLists:
        o.str("binned tile lists +0x");
        o.hex(at.offset);
        if (at.initial) {
            o.str(", first block of tile ");
            o.dec(at.tile);
            o.str(" (");
            o.dec(at.tile_x);
            o.put(',');
            o.dec(at.tile_y);
            o.str(") = pixels ");
            o.dec(at.tile_x * l.tile_w);
            o.put(',');
            o.dec(at.tile_y * l.tile_h);
        } else {
            o.str(", a chained block");
        }
        break;
    default:
        if (holder) {
            o.str("buffer h=");
            o.dec(holder_handle);
            o.str(" +0x");
            o.hex(holder_rel);
        } else {
            o.str("no mapped buffer");
        }
        break;
    }
    o.str("; csd=0x");
    o.hex(g.core0.rd32(kCsdStatus));
    o.str(" bpcs=0x");
    o.hex(n.bpcs);
    klog("[malum:gpu] job seq=%llu render list stopped (%llu such reports held back)\n",
         static_cast<unsigned long long>(seqno), static_cast<unsigned long long>(held));
    klog_text("", text, o.len);

    o = TextOut{text, kText, 0};
    text[0] = 0;
    o.str("rcl: ");
    o.dec(l.width);
    o.put('x');
    o.dec(l.height);
    o.str(" px, ");
    o.dec(l.render_targets);
    o.str(" RTs, tiles ");
    o.dec(l.tile_w);
    o.put('x');
    o.dec(l.tile_h);
    o.str(" px, ");
    o.dec(l.tiles_x);
    o.put('x');
    o.dec(l.tiles_y);
    o.str(" tiles in supertiles of ");
    o.dec(l.st_w);
    o.put('x');
    o.dec(l.st_h);
    o.str(", frame ");
    o.dec(l.frame_st_w);
    o.put('x');
    o.dec(l.frame_st_h);
    o.str(", ");
    o.dec(l.supertiles);
    o.str(" supertile coords (");
    o.dec(l.first_col);
    o.put(',');
    o.dec(l.first_row);
    o.str(")..(");
    o.dec(l.last_col);
    o.put(',');
    o.dec(l.last_row);
    o.str("), ");
    o.dec(l.lists);
    o.str(" generic lists, ");
    o.dec(l.bases);
    o.str(" list bases, ");
    o.dec(l.packets);
    o.str(" packets in 0x");
    o.hex(l.walked);
    o.str(" of 0x");
    o.hex(rcl_len);
    o.str(" bytes");
    o.str(l.ended ? "" : ", NO END_OF_RENDERING");
    klog_text("", text, o.len);
    klog_text("rcl ops: ", text, format_cl_ops(rcl, rcl_n, 0u, text, kText));

    const uint32_t lists = l.lists < 2u ? l.lists : 2u;
    for (uint32_t i = 0; i < lists; ++i) {
        const uint32_t len = l.list_end[i] > l.list_start[i] ? l.list_end[i] - l.list_start[i] : 0u;
        kpi_IOLockLock(g.lock);
        const uint32_t got =
            len ? read_gpu_bytes_locked(l.list_start[i], list, len < kList ? len : kList) : 0u;
        kpi_IOLockUnlock(g.lock);
        const char *prefix = i ? "generic list 1 ops: " : "generic list 0 ops: ";
        klog_text(prefix, text, format_cl_ops(list, got, 0u, text, kText));
    }
    if (near_n) {
        o = TextOut{text, kText, 0};
        text[0] = 0;
        o.str("bytes from 0x");
        o.hex(from);
        o.str(" ('|' at ca): ");
        const uint32_t mark = ca >= from && ca - from < near_n ? ca - from : near_n;
        o.len += format_cl_bytes(near, near_n, mark, text + o.len, kText - o.len);
        klog_text("", text, o.len);
    }
}

void remember_failure_locked(const FailRecord &r) noexcept {
    QueueStorage &s = *q.storage;
    s.failures[s.next_failure++ % kFailRecords] = r;
    const auto reason = static_cast<uint32_t>(r.words[0] & 0xffu);
    if (mmu_failure(reason)) __atomic_add_fetch(&s.mmu_faults, 1ULL, __ATOMIC_RELAXED);
    if (timeout_failure(reason)) __atomic_add_fetch(&s.timeouts, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&s.last_failure, r.words[0], __ATOMIC_RELAXED);
    __atomic_store_n(&s.last_failure_job, r.seqno, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < 3u; ++i)
        __atomic_store_n(&s.last_failure_words[i], r.words[i + 1u], __ATOMIC_RELAXED);
}

/* Before the job's buffers are unpinned, so that the one at the address is still there. */
void remember_soft_fault(const QueuedJob &job, uint64_t address, uint32_t phase) noexcept {
    uint32_t handle = 0u, rel = 0u;
    const BoEntry *bo = nullptr;
    kpi_IOLockLock(g.lock);
    const uint32_t flags = classify_va_locked(address, job, handle, rel, bo);
    kpi_IOLockUnlock(g.lock);
    const SoftFaultReport r = soft_fault_report(job.seqno, address, handle, rel, flags, phase);
    const uint64_t words[4] = {r.seqno, r.address, r.buffer, r.flags};
    for (uint32_t i = 0; i < 4u; ++i)
        __atomic_store_n(&q.storage->soft_fault[i], words[i], __ATOMIC_RELAXED);
}

inline uint64_t recovery_count() noexcept {
    return __atomic_load_n(&g.recovery.completed, __ATOMIC_RELAXED) +
           __atomic_load_n(&g.recovery.failed, __ATOMIC_RELAXED);
}

struct SyncSpan {
    void *kvaddr;
    size_t size;
    bool post_sync;
};

/* D4 helper: true when 'bo' is strictly the GPU-private binner tile_alloc (qma) or
 * tile_state (qts) scratch BO for a CL job and does not overlap BCL/RCL command streams. */
inline bool is_pure_tile_scratch(const BoEntry &bo, const QueuedJob &job) noexcept {
    if (job.type != kJobCl || bo.kind != kBoKindAlloc) return false;
    const bool matches_q =
        (job.cl.qma != 0u && bo.gpu_va == job.cl.qma) || (job.cl.qts != 0u && bo.gpu_va == job.cl.qts);
    if (!matches_q) return false;
    const uint64_t bo_start = bo.gpu_va;
    const uint64_t bo_end = bo_start + bo.size_bytes;
    if (job.cl.bcl_start >= bo_start && job.cl.bcl_start < bo_end) return false;
    if (job.cl.rcl_start >= bo_start && job.cl.rcl_start < bo_end) return false;
    return true;
}

// Both engines use the same address space and cache. Dispatch only adjacent
// disjoint jobs. Wait for both completion bits before cleaning or unpinning.
bool run_pair(const ClJobReq &cl, const CsdJobReq &csd, uint64_t &render_us, FailNote &note) noexcept {
    clear_irq_state(kIntFrDone | kIntCsdDoneV7, kHubIntMmuErr);
    const uint64_t start = now_usec();
    const uint64_t deadline = g.irq.enabled ? make_deadline_us(500000ULL) : 0ULL;
    g.core0.wr32_relaxed(kCleCt1Qba, cl.rcl_start);
    g.core0.wr32(kCleCt1Qea, cl.rcl_end);
    start_compute(csd);
    uint32_t pending = kIntFrDone | kIntCsdDoneV7;
    uint64_t compute_us = 0;
    while (pending) {
        const uint64_t elapsed = now_usec() - start;
        const uint32_t left = elapsed >= 500000 ? 0u : static_cast<uint32_t>(500000 - elapsed);
        uint32_t core = 0, hub = 0;
        if (!wait_v3d_events(pending, kHubIntMmuErr, deadline, left, core, hub) || (hub & kHubIntMmuErr) ||
            !(core & pending)) {
            const bool mmu = (hub & kHubIntMmuErr) != 0u;
            note_failure(note, mmu ? MALUM_FAIL_PAIR_MMU : MALUM_FAIL_PAIR_TIMEOUT, core, hub,
                         now_usec() - start, !mmu && (pending & kIntFrDone) ? kProbeCt1 : kProbeNone);
            if (!mmu && (pending & kIntFrDone))
                report_stuck_rcl(g.soft.seqno, cl, note, note.ct1ca, note.ct1cs);
            klog("[malum:gpu] PAIR %s core=0x%08x hub=0x%08x pending=0x%x vio=0x%08x ct1cs=0x%08x "
                 "csd=0x%08x\n",
                 mmu ? "MMU FAULT" : "timeout", core, hub, pending, note.vio, note.ct1cs,
                 g.core0.rd32(kCsdStatus));
            return false;
        }
        const uint64_t end = now_usec() - start;
        if (core & kIntFrDone) render_us = end;
        if (core & kIntCsdDoneV7) compute_us = end;
        pending &= ~core;
    }
    if (!clean_gpu_caches()) {
        note_failure(note, MALUM_FAIL_CLEAN, 0u, 0u, now_usec() - start);
        return false;
    }
    ++g.csd_jobs;
    // Charge just the tail to compute so elapsed busy time is counted once.
    if (compute_us > render_us) __atomic_add_fetch(&g.busy_csd_us, compute_us - render_us, __ATOMIC_RELAXED);
    return true;
}

// GPU time so far. Every job adds to it under hw_lock, so what one job added is its own.
uint64_t busy_locked() noexcept {
    return g.busy_cl_us + g.busy_csd_us + g.busy_tfu_us;
}

/* Snapshot pinned BO mappings under g.lock (~2 us), then run pre-DMA cache maintenance WITHOUT
 * holding g.lock. May be called with or without g.hw_lock (strictly respects hw_lock > lock). */
uint32_t snapshot_and_preclean_spans(const QueuedJob &j, SyncSpan *out_spans) noexcept {
    uint32_t nspans = 0u;
    kpi_IOLockLock(g.lock);
    for (uint32_t i = 0; i < j.bo_count; ++i) {
        BoEntry *bo = find_bo_locked(j.bo_handles[i]);
        if (!bo || !bo->kvaddr || !bo->size_bytes) continue;
        const bool written = !((j.reads >> i) & 1u);
        bool dup = false;
        for (uint32_t k = 0; k < nspans; ++k) {
            if (out_spans[k].kvaddr == bo->kvaddr) {
                dup = true;
                out_spans[k].post_sync |= written; /* one mention that may write is enough */
                break;
            }
        }
        if (dup) continue;
        if (g.d4_opt_enabled) {
            if (!bo->cpu_mapped) {
                g.d4_skipped_syncs += 2u;
                g.d4_skipped_bytes += static_cast<uint64_t>(bo->size_bytes) * 2u;
                continue;
            }
            if (is_pure_tile_scratch(*bo, j)) {
                if (bo->tile_scratch_cleaned) {
                    g.d4_skipped_syncs += 2u;
                    g.d4_skipped_bytes += static_cast<uint64_t>(bo->size_bytes) * 2u;
                    continue;
                }
                bo->tile_scratch_cleaned = true;
                g.d4_skipped_syncs += 1u;
                g.d4_skipped_bytes += bo->size_bytes;
                out_spans[nspans].kvaddr = bo->kvaddr;
                out_spans[nspans].size = bo->size_bytes;
                out_spans[nspans].post_sync = false;
                ++nspans;
                continue;
            }
        }
        out_spans[nspans].kvaddr = bo->kvaddr;
        out_spans[nspans].size = bo->size_bytes;
        out_spans[nspans].post_sync = written;
        ++nspans;
    }
    kpi_IOLockUnlock(g.lock);
    for (uint32_t i = 0; i < nspans; ++i) {
        clean_buffer(out_spans[i].kvaddr, out_spans[i].size, out_spans[i].size, kCleanBefore);
    }
    return nspans;
}

void worker_thread(void *) noexcept {
    QueuedJob job;
    QueuedJob pref;
    BclExecState cur_bcl{};
    BclExecState pref_bcl{};
    bool has_pref = false;
    SyncSpan spans[kV2MaxJobBos];
    SyncSpan pref_spans[kV2MaxJobBos];
    uint32_t pref_nspans = 0u;
    uint32_t stats_logs = 0u;
    uint32_t slow_logs = 0u;

    for (;;) {
        uint32_t nspans = 0u;
        if (has_pref) {
            kpi_IOLockLock(q.lock);
            q.running_owner = pref.owner;
            q.prefetched_owner = 0u;
            kpi_IOLockUnlock(q.lock);
            copy_job(job, pref);
            cur_bcl = pref_bcl;
            for (uint32_t i = 0; i < pref_nspans; ++i)
                spans[i] = pref_spans[i];
            nspans = pref_nspans;
            pref_nspans = 0u;
            has_pref = false;
        } else {
            if (g.qspin_us > 0u && __atomic_load_n(&q.count_atomic, __ATOMIC_ACQUIRE) == 0u) {
                const uint64_t spin_start = now_usec();
                while (__atomic_load_n(&q.count_atomic, __ATOMIC_ACQUIRE) == 0u) {
                    if ((now_usec() - spin_start) >= g.qspin_us) break;
                    __asm__ volatile("yield" ::: "memory");
                }
            }
            kpi_IOLockLock(q.lock);
            while (q.count == 0u) {
                if (q.reclaim) {
                    q.reclaim = false;
                    kpi_IOLockUnlock(q.lock);
                    reclaim_lent();
                    kpi_IOLockLock(q.lock);
                    continue;
                }
                q.worker_sleeping = true;
                kpi_IOLockSleep(q.lock, &q.count, kThreadUnint);
                q.worker_sleeping = false;
            }
            copy_job(job, q.storage->ring[q.head]);
            q.storage->ring[q.head].type = kJobFree;
            q.head = (q.head + 1u) % kQueueDepth;
            --q.count;
            __atomic_store_n(&q.count_atomic, q.count, __ATOMIC_RELEASE);
            q.running_owner = job.owner;
            kpi_IOLockUnlock(q.lock);
            mem_zero(&cur_bcl, sizeof(cur_bcl));
            cur_bcl.ok = true;

            if (!job.cancelled && g.online && (job.flags & kV2FlagCacheSync)) {
                nspans = snapshot_and_preclean_spans(job, spans);
            }
        }

        bool paired = false;
        bool ok = !job.cancelled && g.online;
        uint32_t reset_flags = 0u, soft_faults = 0u, soft_phase = 0u;
        uint64_t soft_address = 0u;
        if (!job.cancelled && !g.online) note_failure(cur_bcl.note, MALUM_FAIL_OFFLINE, 0u, 0u, 0u);
        if (ok) {
            kpi_IOLockLock(g.hw_lock);
            const uint64_t resets_before = recovery_count();
            const uint64_t busy = busy_locked();
            /* faults of a binning run ahead count against the job it overlaps */
            g.soft.begin(job.seqno);
            if (job.type == kJobTfu || job.type == kJobCsd) {
                uint64_t dt = 0;
                ok = job.type == kJobTfu ? submit_tfu_locked(job.tfu, &dt, &cur_bcl.note)
                                         : submit_csd_locked(job.csd, &dt, &cur_bcl.note);
                if (!ok && !cur_bcl.note.reason)
                    cur_bcl.note.reason = job.type == kJobTfu ? MALUM_FAIL_TFU : MALUM_FAIL_CSD;
            } else {
                /* a binning that ran ahead and failed was followed by a reset already */
                bool did_reset = !cur_bcl.ok;
                if (!did_reset && !hw_usable_locked()) {
                    did_reset = true;
                    cur_bcl.ok = false;
                    note_failure(cur_bcl.note, MALUM_FAIL_BLOCKED, 0u, 0u, 0u);
                }
                bool reset_ok = !g.recovery.blocked();
                const bool cur_has_bcl = (job.cl.bcl_start != 0u && job.cl.bcl_end > job.cl.bcl_start);
                const bool cur_has_rcl = (job.cl.rcl_start != 0u && job.cl.rcl_end > job.cl.rcl_start);

                /* Phase 1: BCL for cur (skipped if already completed during previous job's RCL) */
                if (cur_has_bcl && cur_bcl.ok && !cur_bcl.done) {
                    if (!cur_bcl.active) cur_bcl.ok = g.mappings.synchronize(mmu_flush_all);
                    if (!cur_bcl.ok) note_failure(cur_bcl.note, MALUM_FAIL_FLUSH, 0u, 0u, 0u);
                    if (cur_bcl.ok && !cur_bcl.active) {
                        invalidate_gpu_caches();
                        clear_irq_state(kIntFlDone | kIntOutOMem, kHubIntMmuErr);
                        start_bcl_hw_regs(job.cl, cur_bcl);
                    }
                    if (cur_bcl.ok && !finish_bcl_hw(job.cl, cur_bcl)) {
                        cur_bcl.ok = false;
                    }
                }
                ok = cur_bcl.ok;

                uint64_t render_us = 0;
                /* Phase 2: RCL for cur, optionally overlapped with CT0 BCL of the next CL job */
                if (ok && cur_has_rcl) {
                    ok = g.mappings.synchronize(mmu_flush_all);
                    if (!ok) note_failure(cur_bcl.note, MALUM_FAIL_FLUSH, 0u, 0u, 0u);
                }
                if (ok && cur_has_rcl) {
                    if (g.pipe_enabled && !cur_bcl.overflow.regions() &&
                        __atomic_load_n(&q.count_atomic, __ATOMIC_ACQUIRE) > 0u) {
                        kpi_IOLockLock(q.lock);
                        if (q.count > 0u) {
                            const QueuedJob &cand = q.storage->ring[q.head];
                            const bool cand_has_bcl = cand.type == kJobCl && cand.cl.bcl_start != 0u &&
                                                      cand.cl.bcl_end > cand.cl.bcl_start;
                            const bool disjoint_tile =
                                !cur_has_bcl ||
                                (cand_has_bcl && cand.cl.qma != job.cl.qma && cand.cl.qts != job.cl.qts);
                            const bool bin = cand_has_bcl && cand.cl.qma && cand.cl.qts && disjoint_tile;
                            const bool compute = cand.type == kJobCsd && job.private_memory &&
                                                 cand.private_memory &&
                                                 malum_disjoint_jobs(job.bo_handles, job.bo_count,
                                                                     cand.bo_handles, cand.bo_count);
                            const bool cache_ok =
                                (cand.flags & kV2FlagCacheSync) == 0u ||
                                (job.private_memory && cand.private_memory &&
                                 malum_can_overlap_cache_sync(job.bo_handles, job.bo_count, job.reads,
                                                              cand.bo_handles, cand.bo_count));
                            if ((bin || compute) && !cand.cancelled && cand.owner == job.owner && cache_ok &&
                                g.mappings.idle()) {
                                copy_job(pref, cand);
                                q.storage->ring[q.head].type = kJobFree;
                                q.head = (q.head + 1u) % kQueueDepth;
                                --q.count;
                                __atomic_store_n(&q.count_atomic, q.count, __ATOMIC_RELEASE);
                                q.prefetched_owner = pref.owner;
                                paired = compute;
                                has_pref = bin;
                                mem_zero(&pref_bcl, sizeof(pref_bcl));
                                pref_bcl.ok = true;
                            }
                        }
                        kpi_IOLockUnlock(q.lock);
                        /* Pre-clean prefetched/paired job BOs before GPU cache invalidation.
                         * Lock order strictly obeys hw_lock > lock (q.lock is already released). */
                        if ((has_pref || paired) && (pref.flags & kV2FlagCacheSync)) {
                            pref_nspans = snapshot_and_preclean_spans(pref, pref_spans);
                        }
                    }

                    invalidate_gpu_caches();
                    if (paired) {
                        ok = run_pair(job.cl, pref.csd, render_us, cur_bcl.note);
                    } else if (has_pref) {
                        clear_irq_state(kIntFrDone | kIntFlDone | kIntOutOMem, kHubIntMmuErr);
                        uint64_t bcl_end_us = 0, render_end_us = 0;
                        const uint64_t rcl_t0 = now_usec();
                        g.core0.wr32_relaxed(kCleCt1Qba, job.cl.rcl_start);
                        g.core0.wr32(kCleCt1Qea, job.cl.rcl_end);
                        start_bcl_hw_regs(pref.cl, pref_bcl);
                        const uint64_t rcl_deadline = g.irq.enabled ? make_deadline_us(500000ULL) : 0ULL;
                        g.pipe_hits++;

                        bool rdone = false;
                        uint32_t poll_rem_us = 500000u;
                        while (!rdone || (pref_bcl.active && !pref_bcl.done && pref_bcl.ok)) {
                            if (rdone && pref_bcl.deferred_dyn_oom) {
                                pref_bcl.deferred_dyn_oom = false;
                                if (!alloc_dyn_oom_for_bcl(pref_bcl)) {
                                    note_failure(pref_bcl.note, MALUM_FAIL_BCL_OOM, 0u, 0u,
                                                 now_usec() - pref_bcl.t0);
                                    pref_bcl.ok = false;
                                    break;
                                }
                            }
                            uint32_t cmask = 0u;
                            if (!rdone) cmask |= kIntFrDone;
                            if (pref_bcl.active && !pref_bcl.done && pref_bcl.ok &&
                                !pref_bcl.deferred_dyn_oom) {
                                cmask |= (kIntFlDone | kIntOutOMem);
                            }
                            if (cmask == 0u) break;

                            uint32_t csts = 0u, hsts = 0u;
                            const bool got =
                                wait_v3d_events(cmask, kHubIntMmuErr, rcl_deadline, poll_rem_us, csts, hsts);
                            if (!got) {
                                if (!rdone) {
                                    note_failure(cur_bcl.note, MALUM_FAIL_PIPE_TIMEOUT, 0u, 0u,
                                                 now_usec() - rcl_t0, kProbeCt1);
                                    report_stuck_rcl(job.seqno, job.cl, cur_bcl.note, cur_bcl.note.ct1ca,
                                                     cur_bcl.note.ct1cs);
                                    klog("[malum:gpu] RCL(pipe) timeout ct1cs=0x%08x ct0cs=0x%08x "
                                         "sts=0x%08x\n",
                                         g.core0.rd32(kCleCt1Cs), g.core0.rd32(kCleCt0Cs),
                                         g.core0.rd32(kCtlIntSts));
                                    ok = false;
                                }
                                if (pref_bcl.active && !pref_bcl.done) {
                                    note_failure(pref_bcl.note,
                                                 rdone ? MALUM_FAIL_BCL_TIMEOUT : MALUM_FAIL_PREV, 0u, 0u,
                                                 now_usec() - pref_bcl.t0, rdone ? kProbeCt0 : kProbeNone);
                                    klog("[malum:gpu] BCL(pipe) timeout ct0cs=0x%08x sts=0x%08x\n",
                                         g.core0.rd32(kCleCt0Cs), g.core0.rd32(kCtlIntSts));
                                    pref_bcl.ok = false;
                                }
                                break;
                            }
                            if ((hsts & kHubIntMmuErr) != 0u) {
                                if (!rdone)
                                    note_failure(cur_bcl.note, MALUM_FAIL_PIPE_MMU, csts, hsts,
                                                 now_usec() - rcl_t0);
                                if (pref_bcl.active && !pref_bcl.done)
                                    note_failure(pref_bcl.note,
                                                 rdone ? MALUM_FAIL_BCL_MMU : MALUM_FAIL_PIPE_MMU, csts, hsts,
                                                 now_usec() - pref_bcl.t0);
                                klog("[malum:gpu] PIPE MMU FAULT hsts=0x%08x vio=0x%08x ct1cs=0x%08x "
                                     "ct0cs=0x%08x\n",
                                     hsts, g.hub.rd32(kMmuVioAddr), g.core0.rd32(kCleCt1Cs),
                                     g.core0.rd32(kCleCt0Cs));
                                if (!rdone) ok = false;
                                if (pref_bcl.active && !pref_bcl.done) pref_bcl.ok = false;
                                break;
                            }
                            if ((csts & kIntFrDone) != 0u) {
                                render_end_us = now_usec();
                                rdone = true;
                            }
                            if ((csts & kIntFlDone) != 0u) {
                                bcl_end_us = rdone && (csts & kIntFrDone) ? render_end_us : now_usec();
                            }
                            if ((csts & kIntOutOMem) && !use_tile_reserve(pref_bcl)) {
                                if (!rdone) {
                                    pref_bcl.deferred_dyn_oom = true;
                                } else if (!alloc_dyn_oom_for_bcl(pref_bcl)) {
                                    note_failure(pref_bcl.note, MALUM_FAIL_BCL_OOM, csts, hsts,
                                                 now_usec() - pref_bcl.t0);
                                    pref_bcl.ok = false;
                                }
                            }
                            if ((csts & kIntFlDone) != 0u) {
                                pref_bcl.done = true;
                                pref_bcl.active = false;
                            }
                            if (!g.irq.enabled) {
                                const uint64_t elapsed = now_usec() - rcl_t0;
                                /* past the limit: one last look at the status, not a verdict */
                                poll_rem_us =
                                    elapsed >= 500000ULL ? 0u : static_cast<uint32_t>(500000ULL - elapsed);
                            }
                        }
                        // CT1 is launched first. Only the CT0 tail extending beyond
                        // a successful CT1 belongs to the next job. Commit that tail
                        // only when the prefetched job itself succeeds.
                        if (ok && rdone) render_us = render_end_us - rcl_t0;
                        pref_bcl.busy_us = bcl_tail_us(pref_bcl.t0, bcl_end_us, ok ? render_end_us : 0);
                        if (rdone && !clean_gpu_caches()) {
                            note_failure(cur_bcl.note, MALUM_FAIL_CLEAN, 0u, 0u, now_usec() - rcl_t0);
                            ok = pref_bcl.ok = false;
                        }
                        if (!ok || !pref_bcl.ok) {
                            /* the reset below also ends the binning that ran ahead */
                            if (!ok) note_failure(pref_bcl.note, MALUM_FAIL_PREV, 0u, 0u, 0u);
                            did_reset = true;
                            reset_ok = reset_after_fault_locked();
                            retire_tiles(cur_bcl, reset_ok);
                            if (pref_bcl.active || !pref_bcl.ok) {
                                pref_bcl.active = false;
                                pref_bcl.ok = false;
                                retire_tiles(pref_bcl, reset_ok);
                            }
                        }
                    } else {
                        clear_irq_state(kIntFrDone, kHubIntMmuErr);
                        const uint64_t rcl_t0 = now_usec();
                        g.core0.wr32_relaxed(kCleCt1Qba, job.cl.rcl_start);
                        g.core0.wr32(kCleCt1Qea, job.cl.rcl_end);
                        const uint64_t rcl_deadline = g.irq.enabled ? make_deadline_us(500000ULL) : 0ULL;

                        uint32_t csts = 0u, hsts = 0u;
                        const bool got =
                            wait_v3d_events(kIntFrDone, kHubIntMmuErr, rcl_deadline, 500000u, csts, hsts);
                        bool rdone = false;
                        if (got) {
                            if ((hsts & kHubIntMmuErr) != 0u) {
                                note_failure(cur_bcl.note, MALUM_FAIL_RCL_MMU, csts, hsts,
                                             now_usec() - rcl_t0);
                                klog("[malum:gpu] RCL MMU FAULT hsts=0x%08x vio=0x%08x ct1cs=0x%08x\n", hsts,
                                     g.hub.rd32(kMmuVioAddr), g.core0.rd32(kCleCt1Cs));
                                ok = false;
                            } else if ((csts & kIntFrDone) != 0u) {
                                render_us = now_usec() - rcl_t0;
                                rdone = true;
                            }
                        }
                        if (ok && !rdone) {
                            /* past the deadline: one more look before it is called stuck */
                            const uint32_t ca_due = g.core0.rd32(kCleCt1Ca);
                            const uint32_t cs_due = g.core0.rd32(kCleCt1Cs);
                            const uint64_t grace = g.irq.enabled ? make_deadline_us(kRclGraceUs) : 0ULL;
                            uint32_t gc = 0u, gh = 0u;
                            if (wait_v3d_events(kIntFrDone, kHubIntMmuErr, grace, kRclGraceUs, gc, gh) &&
                                (gh & kHubIntMmuErr) == 0u && (gc & kIntFrDone) != 0u) {
                                render_us = now_usec() - rcl_t0;
                                rdone = true;
                                note_late_rcl(job.seqno, render_us, ca_due);
                            } else {
                                const bool mmu = (gh & kHubIntMmuErr) != 0u;
                                note_failure(cur_bcl.note, mmu ? MALUM_FAIL_RCL_MMU : MALUM_FAIL_RCL_TIMEOUT,
                                             csts | gc, hsts | gh, now_usec() - rcl_t0,
                                             mmu ? kProbeNone : kProbeCt1);
                                if (!mmu) report_stuck_rcl(job.seqno, job.cl, cur_bcl.note, ca_due, cs_due);
                            }
                        }
                        if (!clean_gpu_caches()) {
                            note_failure(cur_bcl.note, MALUM_FAIL_CLEAN, 0u, 0u, now_usec() - rcl_t0);
                            ok = false;
                        }
                        if (ok && !rdone) {
                            klog("[malum:gpu] RCL timeout ct1cs=0x%08x sts=0x%08x\n", g.core0.rd32(kCleCt1Cs),
                                 g.core0.rd32(kCtlIntSts));
                            ok = false;
                        }
                    }
                }

                const bool idle = ok || (did_reset ? reset_ok : reset_after_fault_locked());
                retire_tiles(cur_bcl, idle);
                if (ok) {
                    g.cl_jobs++;
                    __atomic_add_fetch(&g.busy_cl_us, cur_bcl.busy_us + render_us, __ATOMIC_RELAXED);
                    __atomic_add_fetch(&g.bin_us, cur_bcl.busy_us, __ATOMIC_RELAXED);
                    __atomic_add_fetch(&g.render_us, render_us, __ATOMIC_RELAXED);
                    if (stats_logs < 8u && (g.cl_jobs == 512ULL || (g.cl_jobs % 4096ULL) == 0ULL)) {
                        ++stats_logs;
                        klog("[malum:gpu] stats cl=%llu pipe=%llu fast=%llu waits=%llu core_irq=%llu "
                             "hub_irq=%llu to=%llu\n",
                             static_cast<unsigned long long>(g.cl_jobs),
                             static_cast<unsigned long long>(g.pipe_hits),
                             static_cast<unsigned long long>(g.irq.fast_hits),
                             static_cast<unsigned long long>(g.irq.irq_waits),
                             static_cast<unsigned long long>(g.irq.core_irqs),
                             static_cast<unsigned long long>(g.irq.hub_irqs),
                             static_cast<unsigned long long>(g.irq.timeouts));
                    }
                    /* how close successful jobs come to the 500 ms per-phase deadline */
                    if ((cur_bcl.busy_us > 100000u || render_us > 100000u) && slow_logs < 32u) {
                        ++slow_logs;
                        klog("[malum:gpu] slow job seq=%llu bcl=%lluus rcl=%lluus (deadline 500000us each)\n",
                             static_cast<unsigned long long>(job.seqno),
                             static_cast<unsigned long long>(cur_bcl.busy_us),
                             static_cast<unsigned long long>(render_us));
                    }
                }
            }
            if (recovery_count() != resets_before) reset_flags |= MALUM_FAILF_RESET;
            if (g.recovery.blocked()) reset_flags |= MALUM_FAILF_BLOCKED;
            soft_faults = g.soft.reported();
            soft_address = g.soft.address;
            soft_phase = g.soft.phase;
            v3d_svc::charge_client(job.owner, busy_locked() - busy);
            kpi_IOLockUnlock(g.hw_lock);
        } else {
            retire_tiles(cur_bcl, !g.recovery.blocked());
        }
        if (soft_faults) remember_soft_fault(job, soft_address, soft_phase);
        const bool failed = !ok && !job.cancelled;
        const FailRecord why =
            failed ? describe_failure(job, cur_bcl.note, reset_flags, soft_faults) : FailRecord{};

        for (uint32_t i = 0; i < nspans; ++i) {
            if (spans[i].post_sync) {
                clean_buffer(spans[i].kvaddr, spans[i].size, spans[i].size, kCleanAfter);
            }
        }
        if (paired) {
            for (uint32_t i = 0; i < pref_nspans; ++i) {
                if (pref_spans[i].post_sync) {
                    clean_buffer(pref_spans[i].kvaddr, pref_spans[i].size, pref_spans[i].size, kCleanAfter);
                }
            }
            pref_nspans = 0u;
        }
        kpi_IOLockLock(g.lock);
        unpin_locked(job);
        if (paired) unpin_locked(pref);
        kpi_IOLockUnlock(g.lock);

        kpi_IOLockLock(q.lock);
        q.storage->history.retire(job.seqno, ok, job.cancelled);
        if (paired) {
            q.storage->history.retire(pref.seqno, ok, false);
            if (ok) ++q.storage->paired;
            q.prefetched_owner = 0;
        }
        __atomic_store_n(&q.completed_atomic, paired ? pref.seqno : job.seqno, __ATOMIC_RELEASE);
        q.running_owner = 0u;
        if (!ok && !job.cancelled) {
            q.last_failed = paired ? pref.seqno : job.seqno;
            q.failed_jobs += paired ? 2 : 1;
        }
        if (failed) {
            remember_failure_locked(why);
            if (paired) { /* the compute job shares the verdict */
                FailRecord compute = why;
                compute.seqno = pref.seqno;
                remember_failure_locked(compute);
            }
        }
        if (q.seqno_waiters > 0u) {
            kpi_IOLockWakeup(q.lock, &q.storage->history.completed, /*oneThread=*/false);
        }
        kpi_IOLockUnlock(q.lock);
        display::direct_job_done(job.seqno, ok);
        if (paired) display::direct_job_done(pref.seqno, ok);
        if (!ok && !job.cancelled) {
            klog("[malum:gpu] v2 job seqno=%llu (%s) failed on the GPU\n", job.seqno,
                 job.type == kJobCl    ? "CL"
                 : job.type == kJobCsd ? "CSD"
                                       : "TFU");
        }
        return_lent();
        settle_lent(); /* what this job's flush did not cover, such as its own tile memory */
    }
}

// Transfer endpoints need references even if the caller omitted them.
// Resolve once per endpoint. Existing explicit references keep their order.
bool include_endpoint(QueuedJob &job, uint32_t address, uint32_t bytes, bool display) noexcept {
    const auto *buffer = job_buffer(job.owner, address, bytes, display);
    if (!buffer) return false;
    for (uint32_t i = 0; i < job.bo_count; ++i)
        if (job.bo_handles[i] == buffer->handle) return true;
    if (job.bo_count == kV2MaxJobBos) return false;
    job.bo_handles[job.bo_count++] = buffer->handle;
    return true;
}

V2Result queue_job(QueuedJob &job, uint64_t *seqno) noexcept {
    if (!g.online) return V2Result::kOffline;
    const uint32_t known = kV2FlagCacheSync | (job.type == kJobCl ? kV2FlagMarksReads : 0u);
    if (job.bo_count > kV2MaxJobBos || (job.flags & ~known)) return V2Result::kBadArgs;
    if (!ensure_queue()) return V2Result::kOffline;

    /* 1. validate addresses + BO list and pin, under the V3D lock */
    BoEntry *pinned[kV2MaxJobBos]; /* includes any implicit transfer endpoints */
    kpi_IOLockLock(g.lock);
    bool valid = false;
    if (job.type == kJobCl) {
        valid = command_spans(job.cl, [&](uint32_t address, uint32_t bytes) {
            return include_endpoint(job, address, bytes, false);
        });
    } else if (job.type == kJobTfu) {
        valid = include_endpoint(job, job.tfu.iia, 16, true) && include_endpoint(job, job.tfu.ioa, 16, true);
    } else if (job.type == kJobCsd) {
        valid = include_endpoint(job, job.csd.cfg[5] & ~7u, 8, false) &&
                (!job.csd.cfg[6] || include_endpoint(job, job.csd.cfg[6], 4, false));
    }
    job.private_memory = job.bo_count != 0;
    uint32_t held = 0u; /* counted one by one: a handle may be listed more than once */
    for (; valid && held < job.bo_count; ++held) {
        BoEntry *bo = find_bo_locked(job.bo_handles[held]);
        if (!bo || !owner_can_reference_bo_locked(*bo, job.owner, true) || bo->pins == 0xffu) {
            valid = false;
            break;
        }
        job.private_memory &= bo->kind == kBoKindAlloc && bo->owner == job.owner;
        pinned[held] = bo;
        ++bo->pins;
    }
    if (!valid) {
        while (held)
            --pinned[--held]->pins;
    }
    kpi_IOLockUnlock(g.lock);
    if (!valid) return V2Result::kRejected;

    /* 2. enqueue */
    kpi_IOLockLock(q.lock);
    const bool room = q.count < kQueueDepth;
    if (room) {
        job.seqno = ++q.submitted;
        __atomic_store_n(&q.submitted_atomic, job.seqno, __ATOMIC_RELEASE);
        copy_job(q.storage->ring[(q.head + q.count) % kQueueDepth], job);
        ++q.count;
        __atomic_store_n(&q.count_atomic, q.count, __ATOMIC_RELEASE);
        if (q.worker_sleeping) {
            kpi_IOLockWakeup(q.lock, &q.count, /*oneThread=*/true);
        }
    }
    kpi_IOLockUnlock(q.lock);
    if (!room) {
        kpi_IOLockLock(g.lock);
        unpin_locked(job);
        kpi_IOLockUnlock(g.lock);
        return V2Result::kQueueFull;
    }
    *seqno = job.seqno;
    return V2Result::kOk;
}

void snapshot_locked(QueueStatus &st, uint64_t seq) noexcept {
    st.submitted = q.submitted;
    st.completed = q.storage->history.completed;
    st.outcome = q.storage->history.result(seq);
    st.last_failed = q.last_failed;
    st.failed_jobs = q.failed_jobs;
    st.queued = q.count;
    st.paired = q.storage->paired;
}

/* Failure detail of one of the owner's own jobs (q.lock): other clients' addresses stay private. */
void failure_detail_locked(QueueStatus &st, uint64_t seq, uintptr_t owner) noexcept {
    if (!seq || st.outcome != JobOutcome::Failed) return;
    for (const FailRecord &r : q.storage->failures)
        if (r.seqno == seq && r.owner == owner) mem_copy(st.detail, r.words, sizeof(st.detail));
}

} // namespace

V2Result submit_cl_v2(const ClJobReqV2 &req, uintptr_t owner, uint64_t *seqno) noexcept {
    if (owner == kKernelOwner || !seqno) return V2Result::kBadArgs;
    QueuedJob job;
    clear_job(job);
    job.type = kJobCl;
    job.flags = req.flags;
    job.bo_count = req.bo_count;
    job.owner = owner;
    mem_copy(&job.cl, &req.cl, sizeof(job.cl));
    for (uint32_t i = 0; i < req.bo_count && i < kV2MaxJobBos; ++i) {
        job.bo_handles[i] = req.bo_handles[i];
        if ((req.flags & kV2FlagMarksReads) && (req.bo_handles[i] & MALUM_JOB_READS)) {
            job.bo_handles[i] &= ~MALUM_JOB_READS;
            job.reads |= 1ull << i;
        }
    }
    return queue_job(job, seqno);
}

V2Result submit_csd_v2(const MalumQueuedCsd &req, uintptr_t owner, uint64_t *seqno) noexcept {
    if (owner == kKernelOwner || !seqno || !req.bo_count || req.bo_count > kV2MaxJobBos)
        return V2Result::kBadArgs;
    QueuedJob job{};
    job.type = kJobCsd;
    job.bo_count = req.bo_count;
    job.owner = owner;
    job.csd = req.csd;
    mem_copy(job.bo_handles, req.bo_handles, job.bo_count * sizeof(uint32_t));
    return queue_job(job, seqno);
}

V2Result submit_tfu_v2(const TfuJobReqV2 &req, uintptr_t owner, uint64_t *seqno) noexcept {
    if (owner == kKernelOwner || !seqno) return V2Result::kBadArgs;
    QueuedJob job;
    clear_job(job);
    job.type = kJobTfu;
    job.flags = req.flags;
    job.bo_count = req.bo_count;
    job.owner = owner;
    mem_copy(&job.tfu, &req.tfu, sizeof(job.tfu));
    for (uint32_t i = 0; i < req.bo_count && i < kV2MaxJobBos; ++i)
        job.bo_handles[i] = req.bo_handles[i];
    return queue_job(job, seqno);
}

void query_queue(QueueStatus &st, uint64_t seqno, uintptr_t owner) noexcept {
    mem_zero(&st, sizeof(st));
    if (!q.worker_started) return;
    kpi_IOLockLock(q.lock);
    snapshot_locked(st, seqno);
    failure_detail_locked(st, seqno, owner);
    kpi_IOLockUnlock(q.lock);
}

bool wait_seqno(uint64_t seqno, uint64_t timeout_us, QueueStatus &st, uintptr_t release_owner) noexcept {
    mem_zero(&st, sizeof(st));
    if (!q.worker_started) return false;
    if (timeout_us > 0u && g.wspin_us > 0u &&
        __atomic_load_n(&q.completed_atomic, __ATOMIC_ACQUIRE) < seqno &&
        seqno <= __atomic_load_n(&q.submitted_atomic, __ATOMIC_ACQUIRE)) {
        const uint64_t spin_limit = (timeout_us < g.wspin_us) ? timeout_us : g.wspin_us;
        const uint64_t spin_start = now_usec();
        while (__atomic_load_n(&q.completed_atomic, __ATOMIC_ACQUIRE) < seqno) {
            if ((now_usec() - spin_start) >= spin_limit) break;
            __asm__ volatile("yield" ::: "memory");
        }
    }
    uint64_t deadline = 0;
    bool have_deadline = false;
    kpi_IOLockLock(q.lock);
    for (;;) {
        snapshot_locked(st, seqno);
        if (st.completed >= seqno) {
            kpi_IOLockUnlock(q.lock);
            return true;
        }
        if (seqno > st.submitted || timeout_us == 0u) {
            kpi_IOLockUnlock(q.lock);
            return false;
        }
        if (!have_deadline) {
            const uint64_t capped_us = timeout_us > 3600000000ULL ? 3600000000ULL : timeout_us;
            uint64_t now = 0, delta = 0;
            kpi_clock_get_uptime(&now);
            kpi_nanoseconds_to_absolutetime(capped_us * 1000ULL, &delta);
            deadline = now + delta;
            have_deadline = true;
        }
        ++q.seqno_waiters;
        const int wr = kpi_IOLockSleepDeadline(q.lock, &q.storage->history.completed, deadline, kThreadUnint);
        --q.seqno_waiters;
        if (wr == kThreadTimedOut) {
            snapshot_locked(st, seqno);
            if (st.completed < seqno && release_owner) {
                // The worker dequeues and reserves the next job under this
                // same lock. A cancelled slot retains its pins but can never
                // execute or synchronize a buffer reused by the client.
                for (uint32_t i = 0; i < q.count; ++i) {
                    auto &pending = q.storage->ring[(q.head + i) % kQueueDepth];
                    if (pending.seqno != seqno) continue;
                    if (pending.owner == release_owner) pending.cancelled = true;
                    kpi_IOLockUnlock(q.lock);
                    return false;
                }
                // Already dispatched. The hardware watchdog owns recovery.
                // Keep the receipt live until the worker has released its pins.
                while (st.completed < seqno &&
                       (q.running_owner == release_owner || q.prefetched_owner == release_owner)) {
                    ++q.seqno_waiters;
                    kpi_IOLockSleep(q.lock, &q.storage->history.completed, kThreadUnint);
                    --q.seqno_waiters;
                    snapshot_locked(st, seqno);
                }
            }
            kpi_IOLockUnlock(q.lock);
            return st.completed >= seqno;
        }
    }
}

void quiesce_owner(uintptr_t owner) noexcept {
    if (!q.worker_started || owner == kKernelOwner) return;
    uint64_t now = 0, delta = 0;
    kpi_clock_get_uptime(&now);
    kpi_nanoseconds_to_absolutetime(3000000000ULL, &delta);
    const uint64_t deadline = now + delta;
    /* cancel queued jobs: the worker retires them without running (and unpins) */
    kpi_IOLockLock(q.lock);
    for (uint32_t k = 0; k < q.count; ++k) {
        QueuedJob &j = q.storage->ring[(q.head + k) % kQueueDepth];
        if (j.owner == owner) j.cancelled = true;
    }
    for (;;) {
        bool busy = (q.running_owner == owner) || (q.prefetched_owner == owner);
        for (uint32_t k = 0; !busy && k < q.count; ++k)
            busy = q.storage->ring[(q.head + k) % kQueueDepth].owner == owner;
        if (!busy) {
            kpi_IOLockUnlock(q.lock);
            return;
        }
        ++q.seqno_waiters;
        const int wr = kpi_IOLockSleepDeadline(q.lock, &q.storage->history.completed, deadline, kThreadUnint);
        --q.seqno_waiters;
        if (wr == kThreadTimedOut) {
            kpi_IOLockUnlock(q.lock);
            klog("[malum:gpu] quiesce_owner %p: jobs still pending after 3 s\n",
                 reinterpret_cast<void *>(owner));
            return;
        }
    }
}

void query_perf_stats(PerfStats &out) noexcept {
    out.recoveries = __atomic_load_n(&g.recovery.completed, __ATOMIC_RELAXED);
    out.failed_resets = __atomic_load_n(&g.recovery.failed, __ATOMIC_RELAXED);
    out.cl_us = __atomic_load_n(&g.busy_cl_us, __ATOMIC_RELAXED);
    out.bin_us = __atomic_load_n(&g.bin_us, __ATOMIC_RELAXED);
    out.render_us = __atomic_load_n(&g.render_us, __ATOMIC_RELAXED);
    out.render_jobs = g.cl_jobs;
    out.clean_us = __atomic_load_n(&g.clean_us, __ATOMIC_RELAXED);
    out.clean_bytes = __atomic_load_n(&g.clean_bytes, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < kCleanCallers; ++i) {
        out.clean[i].us = __atomic_load_n(&g.clean[i].us, __ATOMIC_RELAXED);
        out.clean[i].calls = __atomic_load_n(&g.clean[i].calls, __ATOMIC_RELAXED);
        for (uint32_t s = 0; s < kCleanSizes; ++s)
            out.clean[i].bytes[s] = __atomic_load_n(&g.clean[i].bytes[s], __ATOMIC_RELAXED);
    }
    out.csd_us = __atomic_load_n(&g.busy_csd_us, __ATOMIC_RELAXED);
    out.tfu_us = __atomic_load_n(&g.busy_tfu_us, __ATOMIC_RELAXED);
    out.alloc_bytes = __atomic_load_n(&g.bo_alloc_bytes, __ATOMIC_RELAXED);
    out.live_buffers = __atomic_load_n(&g.live_bos, __ATOMIC_RELAXED);
    out.buffer_failures = __atomic_load_n(&g.bo_failures, __ATOMIC_RELAXED);
    out.cleared_buffers = __atomic_load_n(&g.clears.count, __ATOMIC_RELAXED);
    out.cleared_bytes = __atomic_load_n(&g.clears.bytes, __ATOMIC_RELAXED);
    out.clear_us = __atomic_load_n(&g.clears.us, __ATOMIC_RELAXED);
    out.buffers_uncached = g.bo_uncached;
    const uint32_t frontier = __atomic_load_n(&g.pages.frontier, __ATOMIC_RELAXED);
    out.va_bytes = static_cast<uint64_t>(frontier > BufferPages::base ? frontier - BufferPages::base : 0u) *
                   PageTable::unit;
    out.va_holes = __atomic_load_n(&g.pages.used, __ATOMIC_RELAXED);
    out.va_lost_bytes =
        static_cast<uint64_t>(__atomic_load_n(&g.pages.lost, __ATOMIC_RELAXED)) * PageTable::unit;
    out.soft_faults = __atomic_load_n(&g.soft.total, __ATOMIC_RELAXED);
    out.soft_fault_jobs = __atomic_load_n(&g.soft.jobs, __ATOMIC_RELAXED);
    out.soft_muted_jobs = __atomic_load_n(&g.soft.muted, __ATOMIC_RELAXED);
    out.hub_irqs = __atomic_load_n(&g.irq.hub_irqs, __ATOMIC_RELAXED);
    out.core_irqs = __atomic_load_n(&g.irq.core_irqs, __ATOMIC_RELAXED);
    out.late_rcl_jobs = __atomic_load_n(&g_rcl_late_jobs, __ATOMIC_RELAXED);
    if (QueueStorage *s = __atomic_load_n(&q.storage, __ATOMIC_ACQUIRE)) {
        out.mmu_fault_jobs = __atomic_load_n(&s->mmu_faults, __ATOMIC_RELAXED);
        out.timeout_jobs = __atomic_load_n(&s->timeouts, __ATOMIC_RELAXED);
        out.last_failure = __atomic_load_n(&s->last_failure, __ATOMIC_RELAXED);
        out.last_failure_job = __atomic_load_n(&s->last_failure_job, __ATOMIC_RELAXED);
        for (uint32_t i = 0; i < 3u; ++i)
            out.last_failure_words[i] = __atomic_load_n(&s->last_failure_words[i], __ATOMIC_RELAXED);
        for (uint32_t i = 0; i < 4u; ++i)
            out.soft_fault_last[i] = __atomic_load_n(&s->soft_fault[i], __ATOMIC_RELAXED);
    }
}

} // namespace malum::v3d
