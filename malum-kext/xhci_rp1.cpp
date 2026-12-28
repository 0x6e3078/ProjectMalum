/* Clean-room RP1 Synopsys DWC3 / USB 3.0 xHCI Host Controller & Native IOHIDDevice
 * USB Keyboard/Mouse Driver for Project Malum (macOS 27.2.1 on Raspberry Pi 5).
 *
 * Architecture:
 *   - Probes & initializes BOTH RP1 Synopsys DWC3 xHCI 1.1 host controllers:
 *       * xHCI0 @ RP1 BAR1 + 0x200000 (USB 3.0 + USB 2.0 ports)
 *       * xHCI1 @ RP1 BAR1 + 0x300000 (USB 3.0 + USB 2.0 ports)
 *   - Uses BCM2712 PCIe2 hole-free 64 GiB inbound DMA window (0x10_0000_0000 -> Host 0x0)
 *   - Uncached ml_io_map() DMA rings (DCBAA, Command Ring, Event Ring, Transfer Rings,
 *     Device Contexts, Scratchpad Array) -> zero ARM64 64B cache-line false sharing
 *   - Hot-plug enumerates USB HID keyboards, mice, and combo receivers (class 3)
 *   - Publishes native macOS IOHIDDevice subclasses (`MalumUSBHIDDevice`) feeding raw USB
 *     HID Interrupt-IN reports directly into stock Apple IOHIDEventDriver -> WindowServer!
 */

#include "xhci_rp1.hpp"
#include "boot_device.hpp"
#include "device_memory.hpp"
#include "eth_rp1_macb.hpp"
#include "dwc3_quirks.hpp"
#include "malum_platform.hpp"
#include "quiesce_policy.hpp"
#include "rp1_msi.hpp"
#include "usb_protocol.hpp"
#include "usb_bulk_storage.hpp"
#include "usb_config.hpp"
#include "hid_report_fixup.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace malum::xhci {

namespace {

inline constexpr uint64_t kRp1DmaHiMask = 0x1000000000ULL; /* RC_BAR4 64 GiB @ 0x10_0000_0000 */
inline constexpr uint32_t kNumControllers = 2u;
inline constexpr uint32_t kMaxSlotsPerHc = 16u;
inline constexpr uint32_t kMaxPortResetTries = 5u; /* per connect, one per ~250 ms hot-plug scan */
inline constexpr uint32_t kHubSilentLimit = 3u;    /* each unanswered request blocks the bus for 300 ms */
inline constexpr uint32_t kMaxHidDevs = 16u;
inline constexpr uint32_t kRingTrbs = 64u;
inline constexpr uint32_t kHidInstanceSz = 0x400u;
inline constexpr uint32_t kHidStateOff = 0x380u;

/* Synopsys DWC3 global registers (relative to controller base) */
inline constexpr uint32_t kDwc3Gsbuscfg0 = 0xC100u;
inline constexpr uint32_t kDwc3Gsbuscfg1 = 0xC104u;
inline constexpr uint32_t kDwc3Gctl = 0xC110u;
inline constexpr uint32_t kDwc3Gsnpsid = 0xC120u;

/* xHCI Capability registers */
inline constexpr uint32_t kCapLength = 0x00u;
inline constexpr uint32_t kCapHcsParams1 = 0x04u;
inline constexpr uint32_t kCapHcsParams2 = 0x08u;
inline constexpr uint32_t kCapHccParams1 = 0x10u;
inline constexpr uint32_t kCapDboff = 0x14u;
inline constexpr uint32_t kCapRtsoff = 0x18u;

/* xHCI Operational registers (relative to op_base) */
inline constexpr uint32_t kOpUsbCmd = 0x00u;
inline constexpr uint32_t kOpUsbCmdInte = (1u << 2);
inline constexpr uint32_t kOpUsbSts = 0x04u;
inline constexpr uint32_t kOpUsbStsEint = (1u << 3);
inline constexpr uint32_t kOpCrcrLo = 0x18u;
inline constexpr uint32_t kOpCrcrHi = 0x1Cu;
inline constexpr uint32_t kOpDcbaapLo = 0x30u;
inline constexpr uint32_t kOpDcbaapHi = 0x34u;
inline constexpr uint32_t kOpConfig = 0x38u;
inline constexpr uint32_t kOpPortScBase = 0x400u;

/* xHCI Interrupter 0 registers (relative to rt_base + 0x20) */
inline constexpr uint32_t kIrIman = 0x00u;
inline constexpr uint32_t kIrImanIp = (1u << 0);
inline constexpr uint32_t kIrImanIe = (1u << 1);
inline constexpr uint32_t kIrImod = 0x04u;
inline constexpr uint32_t kIrImodDefault = 0x000001F4u; /* 125 us normal runtime moderation */
inline constexpr uint32_t kIrErstSz = 0x08u;
inline constexpr uint32_t kIrErstBaLo = 0x10u;
inline constexpr uint32_t kIrErstBaHi = 0x14u;
inline constexpr uint32_t kIrErdpLo = 0x18u;
inline constexpr uint32_t kIrErdpHi = 0x1Cu;
inline constexpr uint32_t kIrErdpEhb = (1u << 3);

/* xHCI TRB types */
inline constexpr uint32_t kTrbNormal = 1u;
inline constexpr uint32_t kTrbSetup = 2u;
inline constexpr uint32_t kTrbData = 3u;
inline constexpr uint32_t kTrbStatus = 4u;
inline constexpr uint32_t kTrbLink = 6u;
inline constexpr uint32_t kTrbEnableSlot = 9u;
inline constexpr uint32_t kTrbAddrDev = 11u;
inline constexpr uint32_t kTrbConfigEp = 12u;
inline constexpr uint32_t kTrbNoOpCmd = 23u;
inline constexpr uint32_t kTrbXferEvt = 32u;
inline constexpr uint32_t kTrbCmdCompEvt = 33u;
inline constexpr uint32_t kTrbPortStatusChgEvt = 34u;

/* RP1 MSI-X -> MIP0 vectors for xHCI0 (RP1 line 31) and xHCI1 (RP1 line 36), indices 7 and 8 in /arm-io/rp1-msi. */
inline constexpr uint32_t kXhciMsiVectorBase = 7u;
inline constexpr uint32_t kXhciMsiLines[kNumControllers] = {rp1::msi::usb0, rp1::msi::usb1};
inline constexpr uint64_t kIrqWakeTimeoutUs = 100000ULL; /* 100 ms max idle sleep */
inline constexpr uint64_t kIrqHotplugScanUs = 250000ULL; /* 250 ms root-port hot-plug scan */
inline constexpr uint64_t kIrqHubScanUs = 500000ULL;     /* 500 ms hub port scan */
inline constexpr uint32_t kIrqMissedLimit = 16u;     /* consecutive timed-out waits with undelivered events */
inline constexpr uint32_t kIrqEmptyStormLimit = 64u; /* consecutive empty ISRs without ring work */

struct alignas(16) Trb {
    volatile uint32_t p0;
    volatile uint32_t p1;
    volatile uint32_t status;
    volatile uint32_t ctrl;
};
static_assert(sizeof(Trb) == 16u, "xHCI TRB must be 16 bytes");

struct alignas(16) ErstEntry {
    volatile uint32_t base_lo;
    volatile uint32_t base_hi;
    volatile uint32_t size;
    volatile uint32_t rsvd;
};

struct DmaPage {
    IOBufferMemoryDescriptor *md;
    uint8_t *nc_va;
    uint64_t pa;
};

struct HidDeviceCtx {
    bool active;
    uint8_t hc_idx;
    uint8_t port_num;
    uint8_t slot_id;
    uint8_t ep_dci;
    uint16_t vid;
    uint16_t pid;
    uint16_t ep_mps;
    uint16_t report_desc_len;
    uint8_t proto; /* 1=keyboard, 2=mouse, 0=generic HID */
    uint8_t tr_pcs;
    uint8_t ep_addr;
    uint8_t if_num;
    uint8_t out_report_id;
    uint8_t out_len;
    uint8_t out_report[8];
    volatile bool out_pending; /* set by setReport, sent by the worker loop (SET_REPORT on EP0) */
    uint8_t err_logs;
    uint8_t reset_cc;   /* completion code that halted the endpoint */
    uint8_t fail_count; /* consecutive recoveries without a good report */
    bool needs_reset;
    bool got_report;
    /* Kept so the watchdog can re-add a Disabled endpoint (Pectin hid_watchdog_locked). */
    uint8_t speed;
    uint8_t root_port; /* 1-based root hub port */
    uint8_t xhci_ival; /* Endpoint Context Interval (period = 125 us << xhci_ival) */
    uint8_t readd_tries;
    uint32_t route_str;
    uint32_t tt_word;
    /* Delivery statistics (HIDSTAT) and watchdog pacing. */
    uint32_t reports;
    uint32_t errors;
    uint32_t recovers;
    uint32_t stat_last_reports;
    uint64_t next_recover_us;
    uint64_t next_stat_us;
    uint32_t tr_enq;
    DmaPage ep_ring;
    DmaPage report_buf;
    IOMemoryDescriptor *report_md;
    void *iohid_obj;
    uint8_t report_desc[512];
};

/* What the hot-plug scan knows about the hub in a slot. */
struct HubState {
    uint8_t ports; /* 0: not a hub, or one that is no longer asked */
    uint8_t speed;
    uint8_t root_port;
    uint8_t silent;    /* scans in a row it did not answer */
    uint8_t up[16];    /* by port number: reset, enabled and handed to enumeration */
    uint8_t tries[16]; /* resets that left the port disabled since the last connect */
};

struct XhciController {
    bool online;
    uint8_t idx;
    MmioRegion mmio;
    uint32_t op_off;
    uint32_t db_off;
    uint32_t rt_off;
    uint32_t max_slots;
    uint32_t max_ports;
    uint32_t ctx_size; /* 32 or 64 bytes */
    uint32_t cmd_enq;
    uint8_t cmd_pcs;
    uint32_t evt_deq;
    uint8_t evt_ccs;
    IOLock *lock;
    uint8_t port_enumerated[16];
    uint8_t port_tries[16]; /* root-port resets that left the port disabled since the last connect */
    uint8_t port_slot[16];
    uint8_t slot_parent[kMaxSlotsPerHc + 1u]; /* hub slot a device hangs off (0 = root port) */
    uint8_t slot_live[kMaxSlotsPerHc + 1u];
    uint8_t slot_hub_port[kMaxSlotsPerHc + 1u]; /* the hub's port number, with slot_parent */
    HubState hub[kMaxSlotsPerHc + 1u];

    DmaPage dcbaa;
    DmaPage cmd_ring;
    DmaPage evt_ring;
    DmaPage erst;
    DmaPage scratch_arr;
    DmaPage scratch_bufs[8];
    DmaPage in_ctx;
    DmaPage ctrl_buf;
    DmaPage dev_ctx[kMaxSlotsPerHc + 1u];
    DmaPage ep0_ring[kMaxSlotsPerHc + 1u];
    uint32_t ep0_enq[kMaxSlotsPerHc + 1u];
    uint8_t ep0_pcs[kMaxSlotsPerHc + 1u];

    bool irq_routed;
    bool irq_enabled;
    bool irq_level;
    IOService *irq_nub;
    volatile uint32_t irq_hits;
    volatile uint32_t irq_empty;
    volatile uint32_t irq_pending;
};

inline constexpr uint32_t kMaxBulkDevs = 4u;
inline constexpr uint32_t kMaxBulkXferBytes = 262144u; /* 256 KiB cacheable contiguous DMA buffer */
inline constexpr uint32_t kXhciTrbBoundary = 65536u;   /* xHCI 1.1 §4.11.2.1 64 KiB TRB boundary */

struct DmaBuffer {
    IOBufferMemoryDescriptor *md;
    uint8_t *va;
    uint64_t pa;
    uint32_t size;
};

struct BulkTransportCtx {
    usb_stor::bot::Probe probe; /* TEST UNIT READY polling, resumed by xhci_worker_thread */
    bool active;
    uint8_t hc_idx;
    uint8_t slot_id;
    uint8_t if_num;
    uint8_t in_dci;
    uint8_t out_dci;
    uint8_t in_ep_addr;
    uint8_t out_ep_addr;
    uint8_t in_pcs;
    uint8_t out_pcs;
    uint16_t in_mps;
    uint16_t out_mps;
    uint32_t in_enq;
    uint32_t out_enq;
    DmaPage in_ring;
    DmaPage out_ring;
    DmaBuffer xfer_buf;
};

struct UsbDriverState {
    XhciController hc[kNumControllers];
    HidDeviceCtx hid[kMaxHidDevs];
    BulkTransportCtx bulk[kMaxBulkDevs];
    IOService *usb_provider;
    CustomMetaClass prov_meta;
    CustomMetaClass hid_meta;
    uint64_t *prov_vptr;
    uint64_t *hid_vptr;
    bool hid_class_ready;
    uint64_t rp1_bar1_pa;
    uint32_t irq_wake;
    bool irq_on;
    uint32_t irq_wakeups;
    uint32_t irq_late;
    uint32_t irq_storms;
};

UsbDriverState *g_usb = nullptr;

inline uint64_t to_rp1_dma(uint64_t host_pa) noexcept {
    return host_pa | kRp1DmaHiMask;
}

/* Pages handed back by free_dma_page. They stay allocated and mapped: the uncached alias comes from ml_io_map,
 * which has no exported unmap, and releasing a page while that mapping exists panics in pmap_recycle_page. */
DmaPage g_page_pool[32];
uint32_t g_page_pool_n = 0u;

bool alloc_dma_page(DmaPage &pg) noexcept {
    if (g_page_pool_n > 0u) {
        pg = g_page_pool[--g_page_pool_n];
        mem_zero(pg.nc_va, kHostPageSize);
        __asm__ volatile("dsb st" ::: "memory");
        return true;
    }
    pg.md = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
    if (!pg.md) return false;
    auto *md = reinterpret_cast<IOMemoryDescriptor *>(pg.md);
    if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) return false;
    IOByteCount seg_len = 0;
    const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &seg_len, 0u);
    if (!pa || seg_len < kHostPageSize) return false;
    void *cached = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(pg.md);
    if (!cached) return false;
    mem_zero(cached, kHostPageSize);
    cpu_cache_clean_inv(cached, kHostPageSize);
    const uintptr_t nc = kpi_ml_io_map(pa, kHostPageSize);
    if (!nc) return false;
    pg.pa = pa;
    pg.nc_va = reinterpret_cast<uint8_t *>(nc);
    return true;
}

void free_dma_page(DmaPage &pg) noexcept {
    if (pg.md && pg.nc_va && g_page_pool_n < sizeof(g_page_pool) / sizeof(g_page_pool[0])) {
        g_page_pool[g_page_pool_n++] = pg;
    } else if (pg.md && !pg.nc_va) {
        /* never aliased: safe to release */
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(pg.md);
        kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(pg.md));
    } /* else: pool full, leak the mapped page rather than free it */
    pg.md = nullptr;
    pg.pa = 0ULL;
    pg.nc_va = nullptr;
}

void free_dma_buffer(DmaBuffer &buf) noexcept {
    if (buf.md) {
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(buf.md);
        kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(buf.md));
        buf.md = nullptr;
    }
    buf.va = nullptr;
    buf.pa = 0ULL;
    buf.size = 0u;
}

bool alloc_dma_buffer(DmaBuffer &buf, uint32_t want_bytes) noexcept {
    free_dma_buffer(buf);
    static constexpr uint32_t kTrySizes[] = {262144u, 131072u, 65536u, 16384u};
    for (uint32_t sz : kTrySizes) {
        if (sz > want_bytes) continue;
        const size_t align = (sz >= kXhciTrbBoundary) ? kXhciTrbBoundary : kHostPageSize;
        IOBufferMemoryDescriptor *bmd = kpi_IOBufferMemoryDescriptor_withOptions(
            kIODirectionInOut | 0x00000010u /* kIOMemoryPhysicallyContiguous */, sz, align);
        if (!bmd) continue;
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(bmd);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
            continue;
        }
        IOByteCount seg_len = 0;
        const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &seg_len, 0u);
        void *va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd);
        if (!pa || seg_len < sz || !va) {
            kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
            continue;
        }
        mem_zero(va, sz);
        cpu_cache_clean_inv(va, sz);
        buf.md = bmd;
        buf.va = static_cast<uint8_t *>(va);
        buf.pa = pa;
        buf.size = sz;
        return true;
    }
    return false;
}

/* Every exit of a bulk transport ends any readiness probe still pending on it (Pectin release_bulk_memory).
 * Memory the controller may still use (idle = false) is given up, not reused. */
void release_bulk_memory(BulkTransportCtx &b, DeviceDone done) noexcept {
    b.probe.cancel();
    if (!done) {
        b.in_ring = {};
        b.out_ring = {};
        b.xfer_buf = {};
        return;
    }
    free_dma_page(b.in_ring);
    free_dma_page(b.out_ring);
    free_dma_buffer(b.xfer_buf);
}

/* =========================================================================
 * Native macOS IOHIDDevice Subclass (`MalumUSBHIDDevice`)
 * ========================================================================= */
const OSMetaClass *usb_prov_getMetaClass(const void *) noexcept {
    return g_usb->prov_meta.as_meta();
}
const OSMetaClass *usb_hid_getMetaClass(const void *) noexcept {
    return g_usb->hid_meta.as_meta();
}
OSObject *alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {}

inline HidDeviceCtx *hid_ctx_of(const void *self) noexcept {
    return *reinterpret_cast<HidDeviceCtx *const *>(static_cast<const uint8_t *>(self) + kHidStateOff);
}

OSObject *hid_newTransportString(const void *) noexcept {
    return kpi_OSString_withCString("USB");
}

OSObject *hid_newManufacturerString(const void *) noexcept {
    return kpi_OSString_withCString("Project Malum RP1 USB");
}

OSObject *hid_newProductString(const void *self) noexcept {
    const HidDeviceCtx *ctx = hid_ctx_of(self);
    if (!ctx) return kpi_OSString_withCString("USB HID Device");
    if (ctx->proto == 1u) return kpi_OSString_withCString("RP1 USB Keyboard");
    if (ctx->proto == 2u) return kpi_OSString_withCString("RP1 USB Mouse");
    return kpi_OSString_withCString("RP1 USB HID Device");
}

OSObject *hid_newVendorIDNumber(const void *self) noexcept {
    const HidDeviceCtx *ctx = hid_ctx_of(self);
    return kpi_OSNumber_withNumber(ctx ? ctx->vid : 0x05ACu, 32u);
}

OSObject *hid_newProductIDNumber(const void *self) noexcept {
    const HidDeviceCtx *ctx = hid_ctx_of(self);
    return kpi_OSNumber_withNumber(ctx ? ctx->pid : 0x024Fu, 32u);
}

OSObject *hid_newPrimaryUsagePageNumber(const void *) noexcept {
    return kpi_OSNumber_withNumber(0x01u /* Generic Desktop */, 32u);
}

OSObject *hid_newPrimaryUsageNumber(const void *self) noexcept {
    const HidDeviceCtx *ctx = hid_ctx_of(self);
    const uint64_t usage = (ctx && ctx->proto == 2u) ? 0x02u /* Mouse */ : 0x06u /* Keyboard */;
    return kpi_OSNumber_withNumber(usage, 32u);
}

IOReturn hid_newReportDescriptor(const void *self, IOMemoryDescriptor **out_desc) noexcept {
    const HidDeviceCtx *ctx = hid_ctx_of(self);
    if (!ctx || !out_desc || ctx->report_desc_len == 0u) return kIOReturnError;
    IOBufferMemoryDescriptor *bmd =
        kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, ctx->report_desc_len, 1u);
    if (!bmd) return kIOReturnNoMemory;
    void *dst = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd);
    if (!dst) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(bmd));
        return kIOReturnNoMemory;
    }
    mem_copy(dst, ctx->report_desc, ctx->report_desc_len);
    *out_desc = reinterpret_cast<IOMemoryDescriptor *>(bmd);
    return kIOReturnSuccess;
}

/* Output reports (keyboard LEDs): latch the newest one; the worker loop sends it, so this never takes hc.lock. */
IOReturn hid_setReport(void *self, IOMemoryDescriptor *report, uint32_t type, uint32_t options) noexcept {
    HidDeviceCtx *ctx = hid_ctx_of(self);
    if (!ctx || !report) return kIOReturnBadArgument;
    if (type != 1u /* kIOHIDReportTypeOutput */) return kIOReturnUnsupported;
    const IOByteCount len = kpi_IOMemoryDescriptor_getLength(report);
    if (len == 0u || len > sizeof(ctx->out_report)) return kIOReturnBadArgument;
    ctx->out_len = static_cast<uint8_t>(kpi_IOMemoryDescriptor_readBytes(report, 0u, ctx->out_report, len));
    ctx->out_report_id = static_cast<uint8_t>(options & 0xFFu);
    __asm__ volatile("dmb ish" ::: "memory");
    ctx->out_pending = true;
    if (g_usb && __atomic_load_n(&g_usb->irq_on, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&g_usb->irq_wake, 1u, __ATOMIC_RELEASE);
        (void)kpi_thread_wakeup_prim(&g_usb->irq_wake, true, kThreadAwakened);
    }
    return kIOReturnSuccess;
}

struct IOHIDCompletion {
    void *target;
    void (*action)(void *target, void *parameter, IOReturn status, uint32_t buffer_size_remaining);
    void *parameter;
};

IOReturn hid_setReportAsync(void *self, IOMemoryDescriptor *report, uint32_t type, uint32_t options, uint32_t,
                            IOHIDCompletion *completion) noexcept {
    const IOReturn ret = hid_setReport(self, report, type, options);
    if (completion && completion->action) {
        completion->action(completion->target, completion->parameter, ret, 0u);
    }
    return ret;
}

bool ensure_hid_classes() noexcept {
    if (g_usb->hid_class_ready) return true;
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources) return false;

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok1 = g_usb->prov_meta.init("MalumRP1USBHost", &kpi_gMetaClass_IOService, 0x180u, alloc_null);
    const bool ok2 =
        g_usb->hid_meta.init("MalumUSBHIDDevice", &kpi_gMetaClass_IOHIDDevice, kHidInstanceSz, alloc_null);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok1 || !ok2) return false;

    g_usb->prov_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    g_usb->hid_vptr = clone_vtable(kpi_vtable_IOHIDDevice, kpi::kVtableSlotsIOHIDDevice);
    void *prov_mem = kpi_IOMallocData(0x180u);
    if (!g_usb->prov_vptr || !g_usb->hid_vptr || !prov_mem) return false;

    mem_zero(prov_mem, 0x180u);
    set_vslot(g_usb->prov_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_usb->prov_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_usb->prov_vptr, kpi::kSlotGetMetaClass, usb_prov_getMetaClass);

    auto *prov = static_cast<IOService *>(prov_mem);
    kpi_IOService_ctor(prov, g_usb->prov_meta.as_meta());
    install_vptr(prov, g_usb->prov_vptr);
    kpi_OSMetaClass_instanceConstructed(g_usb->prov_meta.as_meta());
    if (!kpi_IOService_init(prov, nullptr)) return false;
    kpi_IORegistryEntry_setName(prov, "MalumRP1USBHost", nullptr);
    kpi_IORegistryEntry_setPropStr(prov, "IOClass", "MalumRP1USBHost");
    if (!kpi_IOService_attach(prov, resources)) return false;
    kpi_IOService_start(prov, resources);
    kpi_IOService_registerService(prov, 0u);
    g_usb->usb_provider = prov;

    set_vslot(g_usb->hid_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_usb->hid_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_usb->hid_vptr, kpi::kSlotGetMetaClass, usb_hid_getMetaClass);
    set_vslot(g_usb->hid_vptr, kpi::kSlotHidNewTransportString, hid_newTransportString);
    set_vslot(g_usb->hid_vptr, kpi::kSlotHidNewManufacturerString, hid_newManufacturerString);
    set_vslot(g_usb->hid_vptr, kpi::kSlotHidNewProductString, hid_newProductString);
    set_vslot(g_usb->hid_vptr, kpi::kSlotHidNewVendorIDNumber, hid_newVendorIDNumber);
    set_vslot(g_usb->hid_vptr, kpi::kSlotHidNewProductIDNumber, hid_newProductIDNumber);
    set_vslot(g_usb->hid_vptr, kpi::kSlotHidNewPrimaryUsageNumber, hid_newPrimaryUsageNumber);
    set_vslot(g_usb->hid_vptr, kpi::kSlotHidNewPrimaryUsagePageNumber, hid_newPrimaryUsagePageNumber);
    set_vslot(g_usb->hid_vptr, kpi::kSlotHidNewReportDescriptor, hid_newReportDescriptor);
    set_vslot(g_usb->hid_vptr, kpi::kSlotHidSetReport, hid_setReport);
    set_vslot(g_usb->hid_vptr, kpi::kSlotHidSetReportAsync, hid_setReportAsync);

    g_usb->hid_class_ready = true;
    return true;
}

bool publish_iohid_device(HidDeviceCtx &ctx) noexcept {
    if (!ensure_hid_classes() || !g_usb->usb_provider) return false;
    void *obj = kpi_IOMallocData(kHidInstanceSz);
    if (!obj) return false;
    mem_zero(obj, kHidInstanceSz);
    *reinterpret_cast<HidDeviceCtx **>(static_cast<uint8_t *>(obj) + kHidStateOff) = &ctx;

    kpi_IOHIDDevice_ctor(obj, g_usb->hid_meta.as_meta());
    install_vptr(obj, g_usb->hid_vptr);
    kpi_OSMetaClass_instanceConstructed(g_usb->hid_meta.as_meta());
    if (!kpi_IOHIDDevice_init(obj, nullptr)) return false;

    auto *svc = static_cast<IOService *>(obj);
    kpi_IORegistryEntry_setName(svc, ctx.proto == 2u ? "MalumUSBMouse" : "MalumUSBKeyboard", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "MalumUSBHIDDevice");
    kpi_IORegistryEntry_setPropStr(svc, "Transport", "USB");
    kpi_IORegistryEntry_setPropU64(svc, "VendorID", ctx.vid, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "ProductID", ctx.pid, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "PrimaryUsagePage", 0x01u, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "PrimaryUsage", ctx.proto == 2u ? 0x02u : 0x06u, 32u);
    /* Keyboard driver personalities only match interfaces that carry HIDDefaultBehavior */
    kpi_IORegistryEntry_setPropStr(svc, "HIDDefaultBehavior", "");
    if (!kpi_IOService_attach(svc, g_usb->usb_provider)) return false;
    if (!kpi_IOHIDDevice_start(obj, g_usb->usb_provider)) return false;
    kpi_IOService_registerService(svc, 0u);
    ctx.iohid_obj = obj;
    klog("[MALUM-USB] Published native IOHIDDevice (%s vid=0x%04x pid=0x%04x repDesc=%uB) -> WindowServer!\n",
         ctx.proto == 2u ? "Mouse" : (ctx.proto == 1u ? "Keyboard" : "HID"), ctx.vid, ctx.pid,
         ctx.report_desc_len);
    return true;
}

/* =========================================================================
 * xHCI Ring, Command, Control Transfer, and Interrupt-IN Helpers
 * ========================================================================= */
inline uint32_t op_rd32(const XhciController &hc, uint32_t off) noexcept {
    return hc.mmio.rd32(hc.op_off + off);
}
inline void op_wr32(const XhciController &hc, uint32_t off, uint32_t v) noexcept {
    hc.mmio.wr32(hc.op_off + off, v);
}
inline uint32_t ir_rd32(const XhciController &hc, uint32_t off) noexcept {
    return hc.mmio.rd32(hc.rt_off + 0x20u + off);
}
inline void ir_wr32(const XhciController &hc, uint32_t off, uint32_t v) noexcept {
    hc.mmio.wr32(hc.rt_off + 0x20u + off, v);
}
inline void ring_db(const XhciController &hc, uint32_t slot, uint32_t target) noexcept {
    hc.mmio.wr32(hc.db_off + slot * 4u, target);
}

/* Writes a Link TRB back to the ring start and wraps. Its Chain bit is clear, so it must never fall
 * inside a multi-TRB TD (xHCI 1.1 §4.11.5.1): callers building chained TDs use ring_reserve. */
void ring_wrap(Trb *ring, uint64_t ring_dma, uint32_t &enq, uint8_t &pcs) noexcept {
    /* The Link TRB goes at the enqueue slot, not the last one: on an early wrap the slots after
     * enq still hold last lap's TRBs, whose stale cycle bit would stop the controller. */
    Trb &lnk = ring[enq];
    lnk.p0 = static_cast<uint32_t>(ring_dma & 0xFFFFFFFFULL);
    lnk.p1 = static_cast<uint32_t>(ring_dma >> 32);
    lnk.status = 0u;
    /* The skipped slots get this lap's cycle bit. Otherwise they keep the one from two laps back, which is also
     * the next lap's, and the controller would run them again as soon as it got past enq. */
    for (uint32_t i = enq + 1u; i < kRingTrbs; ++i) {
        ring[i].p0 = 0u;
        ring[i].p1 = 0u;
        ring[i].status = 0u;
        ring[i].ctrl = pcs & 1u;
    }
    __asm__ volatile("dsb st" ::: "memory");
    lnk.ctrl = (kTrbLink << 10) | (1u << 1) /* Toggle Cycle */ | (pcs & 1u);
    enq = 0u;
    pcs ^= 1u;
}

/* Wraps early when the next `trbs` TRBs would not fit before the Link TRB, so a chained TD is
 * always contiguous. */
void ring_reserve(Trb *ring, uint64_t ring_dma, uint32_t &enq, uint8_t &pcs, uint32_t trbs) noexcept {
    if (enq + trbs > kRingTrbs - 1u) ring_wrap(ring, ring_dma, enq, pcs);
}

uint64_t ring_push(Trb *ring, uint64_t ring_dma, uint32_t &enq, uint8_t &pcs, uint32_t p0, uint32_t p1,
                   uint32_t status, uint32_t ctrl) noexcept {
    if (enq >= kRingTrbs - 1u) ring_wrap(ring, ring_dma, enq, pcs);
    const uint32_t idx = enq++;
    Trb &t = ring[idx];
    t.p0 = p0;
    t.p1 = p1;
    t.status = status;
    __asm__ volatile("dsb st" ::: "memory");
    t.ctrl = (ctrl & ~1u) | (pcs & 1u);
    __asm__ volatile("dsb st" ::: "memory");
    return ring_dma + static_cast<uint64_t>(idx) * sizeof(Trb);
}

bool poll_event(XhciController &hc, Trb &out_evt) noexcept {
    auto *ring = reinterpret_cast<Trb *>(hc.evt_ring.nc_va);
    __asm__ volatile("dsb ld" ::: "memory");
    Trb &e = ring[hc.evt_deq];
    const uint32_t ctrl = e.ctrl;
    if ((ctrl & 1u) != hc.evt_ccs) return false;
    __asm__ volatile("dsb ld" ::: "memory");
    out_evt.p0 = e.p0;
    out_evt.p1 = e.p1;
    out_evt.status = e.status;
    out_evt.ctrl = ctrl;

    hc.evt_deq++;
    if (hc.evt_deq >= kRingTrbs) {
        hc.evt_deq = 0u;
        hc.evt_ccs ^= 1u;
    }
    return true;
}

void flush_erdp(XhciController &hc) noexcept {
    const uint64_t erdp = to_rp1_dma(hc.evt_ring.pa + static_cast<uint64_t>(hc.evt_deq) * sizeof(Trb));
    hc.mmio.wr32_relaxed(hc.rt_off + 0x20u + kIrErdpLo,
                         static_cast<uint32_t>(erdp & 0xFFFFFFFFULL) | kIrErdpEhb);
    ir_wr32(hc, kIrErdpHi, static_cast<uint32_t>(erdp >> 32));
}

bool has_pending_event(const XhciController &hc) noexcept {
    auto *ring = reinterpret_cast<const Trb *>(hc.evt_ring.nc_va);
    __asm__ volatile("dsb ld" ::: "memory");
    return (ring[hc.evt_deq].ctrl & 1u) == hc.evt_ccs;
}

void arm_hid_intr_in(XhciController &hc, HidDeviceCtx &h) noexcept;
void reset_halted_ep_locked(XhciController &hc, uint8_t slot_id, uint8_t dci, uint64_t ring_pa, uint32_t enq,
                            uint8_t pcs) noexcept;

void dispatch_hid_xfer_event_locked(XhciController &hc, const Trb &ev) noexcept {
    const uint8_t slot_id = static_cast<uint8_t>((ev.ctrl >> 24) & 0xFFu);
    const uint8_t ep_id = static_cast<uint8_t>((ev.ctrl >> 16) & 0x1Fu);
    const uint32_t cc = (ev.status >> 24) & 0xFFu;
    for (uint32_t i = 0; i < kMaxHidDevs; ++i) {
        HidDeviceCtx &h = g_usb->hid[i];
        if (h.active && h.hc_idx == hc.idx && h.slot_id == slot_id && h.ep_dci == ep_id) {
            if (cc == usb::kCompSuccess || cc == usb::kCompShortPkt) {
                h.fail_count = 0u;
                ++h.reports;
                if (!h.got_report) {
                    h.got_report = true;
                    klog("[MALUM-USB] xHCI%u slot=%u ep=%u: first HID report\n", hc.idx, slot_id, ep_id);
                }
                if (h.iohid_obj && h.report_md) {
                    __asm__ volatile("dsb ld" ::: "memory");
                    (void)kpi_IOHIDDevice_handleReport(h.iohid_obj, h.report_md, 0u, 0u);
                    mbox::notify_hid_input();
                }
            } else {
                ++h.errors;
                if (h.err_logs < 8u) {
                    ++h.err_logs;
                    klog("[MALUM-USB] xHCI%u slot=%u ep=%u: HID xfer cc=%u\n", hc.idx, slot_id, ep_id, cc);
                }
                /* Recovery runs from the worker loop so command waits never nest */
                h.reset_cc = static_cast<uint8_t>(cc);
                h.needs_reset = true;
                return;
            }
            arm_hid_intr_in(hc, h);
            return;
        }
    }
}

bool usb_control_xfer(XhciController &hc, uint8_t slot_id, uint8_t bmReq, uint8_t bReq, uint16_t wVal,
                      uint16_t wIdx, uint16_t wLen, uint8_t *out_data, uint32_t *out_got) noexcept;

inline constexpr uint8_t kMaxHidRecoveries = 5u;

/* Endpoint Context state (xHCI 1.1 6.2.3): 0 Disabled, 1 Running, 2 Halted, 3 Stopped, 4 Error. */
inline constexpr uint32_t kEpDisabled = 0u, kEpHalted = 2u, kEpStopped = 3u, kEpError = 4u;

uint32_t hid_ep_state(const XhciController &hc, const HidDeviceCtx &h) noexcept {
    if (!h.slot_id || h.slot_id > kMaxSlotsPerHc || !h.ep_dci || h.ep_dci > 31u ||
        !hc.dev_ctx[h.slot_id].nc_va)
        return kEpDisabled;
    __asm__ volatile("dsb ld" ::: "memory");
    return *reinterpret_cast<const volatile uint32_t *>(hc.dev_ctx[h.slot_id].nc_va +
                                                        h.ep_dci * hc.ctx_size) &
           7u;
}

/* Reset halted HID interrupt endpoints, at most once per endpoint per 250 ms. Reset Endpoint
 * zeroes the host's data toggle, so whenever the context was Halted (a STALL, or a babble or
 * transaction error) the device side is brought back too with CLEAR_FEATURE(ENDPOINT_HALT). */
void recover_hid_eps_locked(XhciController &hc) noexcept {
    const uint64_t now = now_usec();
    for (uint32_t i = 0; i < kMaxHidDevs; ++i) {
        HidDeviceCtx &h = g_usb->hid[i];
        if (!h.active || h.hc_idx != hc.idx || !h.needs_reset || now < h.next_recover_us) continue;
        h.needs_reset = false;
        h.next_recover_us = now + 250000ULL;
        if (++h.fail_count > kMaxHidRecoveries) {
            klog("[MALUM-USB] xHCI%u slot=%u ep=%u: giving up after %u failed recoveries\n", hc.idx,
                 h.slot_id, h.ep_dci, kMaxHidRecoveries);
            continue;
        }
        ++h.recovers;
        const bool was_halted = hid_ep_state(hc, h) == kEpHalted;
        reset_halted_ep_locked(hc, h.slot_id, h.ep_dci, h.ep_ring.pa, h.tr_enq, h.tr_pcs);
        if (h.reset_cc == usb::kCompStall || was_halted) {
            (void)usb_control_xfer(hc, h.slot_id, 0x02u, 1u /* CLEAR_FEATURE */, 0u /* ENDPOINT_HALT */,
                                   h.ep_addr, 0u, nullptr, nullptr);
        }
        arm_hid_intr_in(hc, h);
    }
}

bool submit_cmd(XhciController &hc, uint32_t p0, uint32_t p1, uint32_t status, uint32_t ctrl,
                Trb &out_comp) noexcept;

/* Drop and re-add a HID interrupt-IN endpoint the controller left Disabled, on a fresh ring.
 * Context Entries stays at least what the slot already has, so other endpoints survive. */
bool readd_hid_ep_locked(XhciController &hc, HidDeviceCtx &h) noexcept {
    const uint32_t cs = hc.ctx_size;
    const auto *out_slot = reinterpret_cast<const volatile uint32_t *>(hc.dev_ctx[h.slot_id].nc_va);
    uint32_t entries = out_slot ? (out_slot[0] >> 27) : 0u;
    if (entries < h.ep_dci) entries = h.ep_dci;
    mem_zero(h.ep_ring.nc_va, kHostPageSize);
    h.tr_enq = 0u;
    h.tr_pcs = 1u;
    mem_zero(hc.in_ctx.nc_va, 2048u); /* 33 contexts x 64 bytes */
    auto *c_icc = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 0u * cs);
    auto *c_slot = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 1u * cs);
    auto *c_ep = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + (1u + h.ep_dci) * cs);
    c_icc[0] = 1u << h.ep_dci; /* drop */
    c_icc[1] = 1u | (1u << h.ep_dci);
    c_slot[0] = (entries << 27) | (static_cast<uint32_t>(h.speed) << 20) | (h.route_str & 0xFFFFFu);
    c_slot[1] = static_cast<uint32_t>(h.root_port) << 16;
    c_slot[2] = h.tt_word;
    const uint64_t tr_dma = to_rp1_dma(h.ep_ring.pa);
    c_ep[0] = static_cast<uint32_t>(h.xhci_ival) << 16;
    c_ep[1] = (3u << 1) | (7u << 3) /* Interrupt IN */ | (static_cast<uint32_t>(h.ep_mps) << 16);
    c_ep[2] = static_cast<uint32_t>(tr_dma & 0xFFFFFFFFULL) | 1u;
    c_ep[3] = static_cast<uint32_t>(tr_dma >> 32);
    c_ep[4] = static_cast<uint32_t>(h.ep_mps) | (static_cast<uint32_t>(h.ep_mps) << 16);
    __asm__ volatile("dsb st" ::: "memory");
    const uint64_t in_dma = to_rp1_dma(hc.in_ctx.pa);
    Trb comp{};
    const bool ok =
        submit_cmd(hc, static_cast<uint32_t>(in_dma & 0xFFFFFFFFULL), static_cast<uint32_t>(in_dma >> 32), 0u,
                   (kTrbConfigEp << 10) | (static_cast<uint32_t>(h.slot_id) << 24), comp);
    klog("[MALUM-USB] HIDWD xHCI%u slot=%u if#%u dci=%u re-add: %s cc=%u state=%u\n", hc.idx, h.slot_id,
         h.if_num, h.ep_dci, ok ? "ok" : "FAILED", (comp.status >> 24) & 0xFFu, hid_ep_state(hc, h));
    return ok;
}

/* HID health check from the worker loop every ~256 ms (from Pectin):
 *  - an endpoint whose context is Halted/Error although no error event reached us is queued for
 *    recovery; a Stopped one gets its doorbell rung; a Disabled one is re-added (3 tries);
 *  - per-interface delivery counts are logged 5 s after arming, then every 10 s while they
 *    change (plus the first periods), from a fixed line budget. */
void hid_watchdog_locked(XhciController &hc) noexcept {
    const uint64_t now = now_usec();
    static uint32_t s_wd_logs = 0u;
    static uint32_t s_stat_logs = 0u;
    for (uint32_t i = 0; i < kMaxHidDevs; ++i) {
        HidDeviceCtx &h = g_usb->hid[i];
        if (!h.active || h.hc_idx != hc.idx) continue;
        const uint32_t st = hid_ep_state(hc, h);
        if (!h.needs_reset && (st == kEpHalted || st == kEpError)) {
            if (s_wd_logs < 16u) {
                ++s_wd_logs;
                klog(
                    "[MALUM-USB] HIDWD xHCI%u slot=%u if#%u dci=%u context state=%u without an error event\n",
                    hc.idx, h.slot_id, h.if_num, h.ep_dci, st);
            }
            h.reset_cc = 0u;
            h.needs_reset = true;
        } else if (st == kEpStopped) {
            ring_db(hc, h.slot_id, h.ep_dci);
        } else if (st == kEpDisabled && h.readd_tries < 3u) {
            ++h.readd_tries;
            if (readd_hid_ep_locked(hc, h) && h.active) {
                /* The re-added endpoint starts at DATA0: bring the device side there too. */
                (void)usb_control_xfer(hc, h.slot_id, 0x02u, 1u, 0u, h.ep_addr, 0u, nullptr, nullptr);
                if (h.active) arm_hid_intr_in(hc, h);
            }
        }
        if (h.active && h.next_stat_us != 0u && now >= h.next_stat_us) {
            h.next_stat_us = now + 10000000ULL;
            const bool changed = h.reports != h.stat_last_reports;
            if (s_stat_logs < 96u && (changed || s_stat_logs < 9u)) {
                ++s_stat_logs;
                klog("[MALUM-USB] HIDSTAT xHCI%u slot=%u if#%u proto=%u dci=%u reports=%u (+%u) errs=%u "
                     "recov=%u "
                     "state=%u\n",
                     hc.idx, h.slot_id, h.if_num, h.proto, h.ep_dci, h.reports,
                     h.reports - h.stat_last_reports, h.errors, h.recovers, hid_ep_state(hc, h));
            }
            h.stat_last_reports = h.reports;
        }
    }
}

/* SET_REPORT(Output) for reports latched by hid_setReport. */
void send_hid_output_reports_locked(XhciController &hc) noexcept {
    for (uint32_t i = 0; i < kMaxHidDevs; ++i) {
        HidDeviceCtx &h = g_usb->hid[i];
        if (!h.active || h.hc_idx != hc.idx || !h.out_pending) continue;
        h.out_pending = false;
        __asm__ volatile("dmb ish" ::: "memory");
        uint8_t buf[sizeof(h.out_report)];
        mem_copy(buf, h.out_report, h.out_len);
        (void)usb_control_xfer(hc, h.slot_id, 0x21u, 0x09u, static_cast<uint16_t>(0x0200u | h.out_report_id),
                               h.if_num, h.out_len, buf, nullptr);
    }
}

bool wait_event_type(XhciController &hc, uint32_t want_type, uint32_t timeout_ms, Trb &out_evt,
                     uint8_t match_slot = 0u, uint8_t match_ep = 0u) noexcept {
    const uint64_t start = now_usec();
    const uint64_t deadline = start + static_cast<uint64_t>(timeout_ms) * 1000ULL;
    bool erdp_dirty = false;
    for (;;) {
        const uint64_t now = now_usec();
        if (now >= deadline) break;
        Trb ev{};
        if (poll_event(hc, ev)) {
            erdp_dirty = true;
            const uint32_t etype = (ev.ctrl >> 10) & 0x3Fu;
            if (etype == want_type) {
                const uint8_t ev_slot = static_cast<uint8_t>((ev.ctrl >> 24) & 0xFFu);
                const uint8_t ev_ep = static_cast<uint8_t>((ev.ctrl >> 16) & 0x1Fu);
                if ((match_slot == 0u || ev_slot == match_slot) && (match_ep == 0u || ev_ep == match_ep)) {
                    flush_erdp(hc);
                    out_evt = ev;
                    return true;
                }
            }
            if (etype == kTrbXferEvt) dispatch_hid_xfer_event_locked(hc, ev);
        } else {
            if (erdp_dirty) {
                flush_erdp(hc);
                erdp_dirty = false;
            }
            const uint64_t elapsed = now - start;
            if (elapsed < 250ULL) {
                __asm__ volatile("yield" ::: "memory");
            } else if (elapsed < 2000ULL) {
                udelay(5u);
            } else {
                udelay(50u);
            }
        }
    }
    if (erdp_dirty) flush_erdp(hc);
    return false;
}

bool submit_cmd(XhciController &hc, uint32_t p0, uint32_t p1, uint32_t status, uint32_t ctrl,
                Trb &out_comp) noexcept {
    auto *ring = reinterpret_cast<Trb *>(hc.cmd_ring.nc_va);
    const auto cmd = static_cast<uint32_t>(
        ring_push(ring, to_rp1_dma(hc.cmd_ring.pa), hc.cmd_enq, hc.cmd_pcs, p0, p1, status, ctrl));
    ring_db(hc, 0u, 0u);
    /* An earlier command that timed out can still complete now. The event names the command it is for: do not
     * take another one's result (or slot number) for ours. The ring is one page: the low word is enough. */
    const uint64_t deadline = now_usec() + 250000ULL;
    for (uint64_t now = now_usec(); now < deadline; now = now_usec()) {
        if (!wait_event_type(hc, kTrbCmdCompEvt, static_cast<uint32_t>((deadline - now + 999u) / 1000u),
                             out_comp))
            break;
        if (out_comp.p0 == cmd) return ((out_comp.status >> 24) & 0xFFu) == usb::kCompSuccess;
    }
    out_comp = {}; /* completion code 0: the controller did not answer */
    return false;
}

/* Halted endpoint -> Stopped, and skip to our enqueue pointer (xHCI 4.6.8, 4.6.10). */
void reset_halted_ep_locked(XhciController &hc, uint8_t slot_id, uint8_t dci, uint64_t ring_pa, uint32_t enq,
                            uint8_t pcs) noexcept {
    const uint32_t ep_slot = (static_cast<uint32_t>(dci) << 16) | (static_cast<uint32_t>(slot_id) << 24);
    Trb comp{};
    (void)submit_cmd(hc, 0u, 0u, 0u, (usb::kTrbResetEp << 10) | ep_slot, comp);
    const uint64_t deq = (to_rp1_dma(ring_pa) + static_cast<uint64_t>(enq) * 16u) | (pcs ? 1ULL : 0ULL);
    (void)submit_cmd(hc, static_cast<uint32_t>(deq & 0xFFFFFFFFULL), static_cast<uint32_t>(deq >> 32), 0u,
                     (usb::kTrbSetTrDeq << 10) | ep_slot, comp);
}

uint32_t g_last_ctrl_cc = 0u;

bool usb_control_xfer(XhciController &hc, uint8_t slot_id, uint8_t bmReq, uint8_t bReq, uint16_t wVal,
                      uint16_t wIdx, uint16_t wLen, uint8_t *out_data, uint32_t *out_got) noexcept {
    auto *ring = reinterpret_cast<Trb *>(hc.ep0_ring[slot_id].nc_va);
    const uint64_t ring_dma = to_rp1_dma(hc.ep0_ring[slot_id].pa);
    const uint32_t setup_lo = static_cast<uint32_t>(bmReq) | (static_cast<uint32_t>(bReq) << 8) |
                              (static_cast<uint32_t>(wVal) << 16);
    const uint32_t setup_hi = static_cast<uint32_t>(wIdx) | (static_cast<uint32_t>(wLen) << 16);
    const bool dir_in = ((bmReq & 0x80u) != 0u);
    const uint32_t trt = (wLen == 0u) ? 0u : (dir_in ? 3u : 2u);

    ring_push(ring, ring_dma, hc.ep0_enq[slot_id], hc.ep0_pcs[slot_id], setup_lo, setup_hi, 8u,
              (kTrbSetup << 10) | (1u << 6) /* IDT */ | (trt << 16));

    if (wLen > 0u) {
        const uint64_t buf_dma = to_rp1_dma(hc.ctrl_buf.pa);
        if (!dir_in && out_data) {
            mem_copy(hc.ctrl_buf.nc_va, out_data, wLen);
            __asm__ volatile("dsb st" ::: "memory");
        }
        ring_push(ring, ring_dma, hc.ep0_enq[slot_id], hc.ep0_pcs[slot_id],
                  static_cast<uint32_t>(buf_dma & 0xFFFFFFFFULL), static_cast<uint32_t>(buf_dma >> 32), wLen,
                  (kTrbData << 10) | (dir_in ? (1u << 16) : 0u));
    }

    const uint32_t status_dir = (wLen > 0u && dir_in) ? 0u : (1u << 16);
    ring_push(ring, ring_dma, hc.ep0_enq[slot_id], hc.ep0_pcs[slot_id], 0u, 0u, 0u,
              (kTrbStatus << 10) | (1u << 5) /* IOC */ | status_dir);
    ring_db(hc, slot_id, 1u); /* EP0 DCI = 1 */

    Trb ev{};
    if (!wait_event_type(hc, kTrbXferEvt, 300u, ev, slot_id, 1u)) {
        g_last_ctrl_cc = 0xFFFFu; /* timeout */
        /* The controller still owns the transfer. Take it back: a late data stage would write into ctrl_buf,
         * which every device shares, and the next request would take this one's event for its own. */
        Trb comp{};
        if (submit_cmd(hc, 0u, 0u, 0u,
                       (usb::kTrbStopEp << 10) | (1u << 16) | (static_cast<uint32_t>(slot_id) << 24), comp) ||
            comp.ctrl != 0u)
            reset_halted_ep_locked(hc, slot_id, 1u, hc.ep0_ring[slot_id].pa, hc.ep0_enq[slot_id],
                                   hc.ep0_pcs[slot_id]);
        return false;
    }
    const uint32_t cc = (ev.status >> 24) & 0xFFu;
    if (cc != 1u && cc != 13u /* Short Packet */) {
        g_last_ctrl_cc = cc;
        /* A STALL (e.g. a mouse rejecting SET_IDLE) halts EP0 until reset */
        reset_halted_ep_locked(hc, slot_id, 1u, hc.ep0_ring[slot_id].pa, hc.ep0_enq[slot_id],
                               hc.ep0_pcs[slot_id]);
        return false;
    }
    if (wLen > 0u && dir_in && out_data) {
        __asm__ volatile("dsb ld" ::: "memory");
        const uint32_t rem = ev.status & 0xFFFFFFu;
        const uint32_t got = (rem <= wLen) ? (wLen - rem) : wLen;
        mem_copy(out_data, hc.ctrl_buf.nc_va, got);
        if (out_got) *out_got = got;
    } else if (out_got) {
        *out_got = wLen;
    }
    return true;
}

void arm_hid_intr_in(XhciController &hc, HidDeviceCtx &h) noexcept {
    auto *ring = reinterpret_cast<Trb *>(h.ep_ring.nc_va);
    const uint64_t buf_dma = to_rp1_dma(h.report_buf.pa);
    const uint32_t xfer_len = (h.ep_mps >= 4u && h.ep_mps <= 64u) ? h.ep_mps : 8u;
    ring_push(ring, to_rp1_dma(h.ep_ring.pa), h.tr_enq, h.tr_pcs,
              static_cast<uint32_t>(buf_dma & 0xFFFFFFFFULL), static_cast<uint32_t>(buf_dma >> 32), xfer_len,
              (kTrbNormal << 10) | (1u << 5) /* IOC */ | (1u << 2) /* ISP */);
    ring_db(hc, h.slot_id, h.ep_dci);
}

/* Bring a bulk endpoint back to a known state and skip any abandoned TRBs:
 *   Stop Endpoint  - Running -> Stopped (fails harmlessly if the endpoint is Halted/Stopped)
 *   Reset Endpoint - Halted  -> Stopped (fails harmlessly if it was not Halted)
 *   Set TR Dequeue - point the controller at our enqueue pointer.
 * Returns true if the endpoint had been Halted, i.e. the device-side halt must be cleared too
 * (only then, since Reset Endpoint is what resets the host-side data toggle). */
bool resync_bulk_ep_locked(XhciController &hc, BulkTransportCtx &b, bool dir_in) noexcept {
    const uint8_t dci = dir_in ? b.in_dci : b.out_dci;
    DmaPage &ring_pg = dir_in ? b.in_ring : b.out_ring;
    const uint32_t enq = dir_in ? b.in_enq : b.out_enq;
    const uint8_t pcs = dir_in ? b.in_pcs : b.out_pcs;
    const uint32_t ep_slot = (static_cast<uint32_t>(dci) << 16) | (static_cast<uint32_t>(b.slot_id) << 24);
    Trb comp{};
    (void)submit_cmd(hc, 0u, 0u, 0u, (usb::kTrbStopEp << 10) | ep_slot, comp);
    const bool was_halted = submit_cmd(hc, 0u, 0u, 0u, (usb::kTrbResetEp << 10) | ep_slot, comp);
    const uint64_t deq = (to_rp1_dma(ring_pg.pa) + static_cast<uint64_t>(enq) * 16u) | (pcs ? 1ULL : 0ULL);
    (void)submit_cmd(hc, static_cast<uint32_t>(deq & 0xFFFFFFFFULL), static_cast<uint32_t>(deq >> 32), 0u,
                     (usb::kTrbSetTrDeq << 10) | ep_slot, comp);
    return was_halted;
}

/* Stops both endpoints of a transport whose device stays. Any completion will do: an error means the endpoint was
 * not running. */
DeviceDone stop_bulk_locked(XhciController &hc, const BulkTransportCtx &b) noexcept {
    bool stopped = true;
    const uint8_t endpoints[] = {b.in_dci, b.out_dci};
    for (const uint8_t dci : endpoints) {
        Trb comp{};
        (void)submit_cmd(hc, 0u, 0u, 0u,
                         (usb::kTrbStopEp << 10) | (static_cast<uint32_t>(dci) << 16) |
                             (static_cast<uint32_t>(b.slot_id) << 24),
                         comp);
        stopped = stopped && comp.ctrl != 0u;
    }
    return DeviceDone::when(stopped);
}

/* The address of a bulk context survives removal and can move to another controller.
 * Consult the owning Attachment under hc.lock before touching the transport context. */
BulkTransportCtx *connected_transport(const usb_stor::BulkDeviceConfig &port) noexcept {
    if (!port.connected()) return nullptr;
    auto *b = static_cast<BulkTransportCtx *>(port.transport_ctx);
    return b && b->active && b->hc_idx == port.hc_idx && b->slot_id == port.slot_id ? b : nullptr;
}

bool xhci_bulk_xfer(const usb_stor::BulkDeviceConfig &port, bool dir_in, void *buf, uint32_t len,
                    uint32_t *got_out) noexcept {
    if (!g_usb || port.hc_idx >= kNumControllers) return false;
    XhciController &hc = g_usb->hc[port.hc_idx];
    if (!hc.online) return false;
    platform::ScopedIoLock guard(hc.lock);
    if (!hc.online) return false; /* halted by quiesce() while we waited */
    auto *b = connected_transport(port);
    if (!b || !b->xfer_buf.va || len > b->xfer_buf.size) return false;

    DmaPage &ring_pg = dir_in ? b->in_ring : b->out_ring;
    uint32_t &enq = dir_in ? b->in_enq : b->out_enq;
    uint8_t &pcs = dir_in ? b->in_pcs : b->out_pcs;
    const uint8_t dci = dir_in ? b->in_dci : b->out_dci;
    const uint32_t mps = dir_in ? (b->in_mps ? b->in_mps : 512u) : (b->out_mps ? b->out_mps : 512u);

    if (len > 0u) {
        if (!dir_in) {
            if (buf) mem_copy(b->xfer_buf.va, buf, len);
            cpu_cache_clean(b->xfer_buf.va, len);
        } else {
            cpu_cache_clean_inv(b->xfer_buf.va, len);
        }
    }

    /* Build a multi-TRB chained TD honoring xHCI 1.1 §4.11.2.1 (never cross a 64 KiB boundary). */
    static constexpr uint32_t kMaxTdTrbs = 8u;
    uint64_t trb_dma[kMaxTdTrbs]{};
    uint32_t trb_len[kMaxTdTrbs]{};
    uint32_t trb_cnt = 0u;
    auto *ring = reinterpret_cast<Trb *>(ring_pg.nc_va);
    const uint64_t ring_dma = to_rp1_dma(ring_pg.pa);
    const uint64_t base_dma = to_rp1_dma(b->xfer_buf.pa);

    if (len == 0u) {
        trb_dma[0] = ring_push(ring, ring_dma, enq, pcs, static_cast<uint32_t>(base_dma & 0xFFFFFFFFULL),
                               static_cast<uint32_t>(base_dma >> 32), 0u,
                               (kTrbNormal << 10) | (1u << 5) /* IOC */ | (1u << 2) /* ISP */);
        trb_len[0] = 0u;
        trb_cnt = 1u;
    } else {
        uint32_t need = 0u;
        for (uint32_t o = 0u; o < len; ++need) {
            const uint32_t to_64k =
                kXhciTrbBoundary - static_cast<uint32_t>((base_dma + o) & (kXhciTrbBoundary - 1u));
            o += (len - o < to_64k) ? (len - o) : to_64k;
        }
        if (need > kMaxTdTrbs) return false;
        ring_reserve(ring, ring_dma, enq, pcs, need);
        uint32_t off = 0u;
        while (off < len && trb_cnt < kMaxTdTrbs) {
            const uint64_t cur_dma = base_dma + off;
            const uint32_t to_64k =
                kXhciTrbBoundary - static_cast<uint32_t>(cur_dma & (kXhciTrbBoundary - 1u));
            const uint32_t rem_all = len - off;
            const uint32_t chunk = (rem_all < to_64k) ? rem_all : to_64k;
            const bool is_last = (off + chunk >= len);
            uint32_t td_size = 0u;
            if (!is_last) {
                const uint32_t rem_after = len - (off + chunk);
                const uint32_t rem_pkts = (rem_after + mps - 1u) / mps;
                td_size = (rem_pkts > 31u) ? 31u : rem_pkts;
            }
            const uint32_t status = (td_size << 17) | chunk;
            const uint32_t ctrl = (kTrbNormal << 10) | (1u << 2) /* ISP */ |
                                  (is_last ? (1u << 5) /* IOC */ : (1u << 4) /* CH */);
            trb_dma[trb_cnt] =
                ring_push(ring, ring_dma, enq, pcs, static_cast<uint32_t>(cur_dma & 0xFFFFFFFFULL),
                          static_cast<uint32_t>(cur_dma >> 32), status, ctrl);
            trb_len[trb_cnt] = chunk;
            ++trb_cnt;
            off += chunk;
        }
        if (off < len) {
            (void)resync_bulk_ep_locked(hc, *b, dir_in);
            return false;
        }
    }

    ring_db(hc, b->slot_id, dci);

    Trb ev{};
    if (!wait_event_type(hc, kTrbXferEvt, 5000u, ev, b->slot_id, dci)) {
        /* Timed out: the TD is still owned by the controller. Stop the endpoint and move the
         * dequeue pointer past it before xfer_buf is reused for the next transfer. */
        (void)resync_bulk_ep_locked(hc, *b, dir_in);
        return false;
    }
    const uint32_t cc = (ev.status >> 24) & 0xFFu;
    if (cc != usb::kCompSuccess && cc != usb::kCompShortPkt) return false;

    const uint64_t ev_dma = (static_cast<uint64_t>(ev.p1) << 32) | ev.p0;
    const uint32_t rem = ev.status & 0xFFFFFFu;
    uint32_t got = 0u;
    uint32_t match_idx = trb_cnt - 1u;
    bool matched = false;
    for (uint32_t i = 0u; i < trb_cnt; ++i) {
        if (trb_dma[i] == ev_dma) {
            match_idx = i;
            matched = true;
            break;
        }
        got += trb_len[i];
    }
    if (matched) {
        got += (rem <= trb_len[match_idx]) ? (trb_len[match_idx] - rem) : 0u;
    } else {
        got = (rem <= len) ? (len - rem) : len;
    }

    /* Per xHCI 1.1 §4.10.1.1: a mid-TD Short Packet with ISP=1 emits a second Transfer Event when
     * the controller skips to the final IOC=1 TRB. Drain it so no stale event remains on the ring. */
    if (cc == usb::kCompShortPkt && matched && match_idx + 1u < trb_cnt) {
        Trb ev_tail{};
        if (!wait_event_type(hc, kTrbXferEvt, 500u, ev_tail, b->slot_id, dci)) {
            (void)resync_bulk_ep_locked(hc, *b, dir_in);
        }
    }

    if (dir_in && got > 0u && buf) {
        cpu_cache_clean_inv(b->xfer_buf.va, got);
        mem_copy(buf, b->xfer_buf.va, got);
    }
    if (got_out) *got_out = got;
    return true;
}

bool xhci_recover_bulk_stall(const usb_stor::BulkDeviceConfig &port, bool dir_in) noexcept {
    if (!g_usb || port.hc_idx >= kNumControllers) return false;
    XhciController &hc = g_usb->hc[port.hc_idx];
    if (!hc.online) return false;
    platform::ScopedIoLock guard(hc.lock);
    auto *b = connected_transport(port);
    if (!b) return false;
    const uint8_t ep_addr = dir_in ? b->in_ep_addr : b->out_ep_addr;
    if (!resync_bulk_ep_locked(hc, *b, dir_in)) return true; /* not halted: nothing to clear */
    /* CLEAR_FEATURE(ENDPOINT_HALT) */
    return usb_control_xfer(hc, b->slot_id, 0x02u, 0x01u, 0u, ep_addr, 0u, nullptr, nullptr);
}

/* BOT Reset Recovery (USB MSC BOT 1.0 §5.3.4): resync both bulk rings, issue class-specific
 * Bulk-Only Mass Storage Reset, and CLEAR_FEATURE(ENDPOINT_HALT) only on halted endpoints. */
bool xhci_bot_reset_recovery(const usb_stor::BulkDeviceConfig &port) noexcept {
    if (!g_usb || port.hc_idx >= kNumControllers) return false;
    XhciController &hc = g_usb->hc[port.hc_idx];
    if (!hc.online) return false;
    platform::ScopedIoLock guard(hc.lock);
    auto *b = connected_transport(port);
    if (!b) return false;

    const bool in_halted = resync_bulk_ep_locked(hc, *b, true);
    const bool out_halted = resync_bulk_ep_locked(hc, *b, false);
    const bool reset_ok = usb_control_xfer(hc, b->slot_id, 0x21u, 0xFFu, 0u, b->if_num, 0u, nullptr, nullptr);
    bool in_clear_ok = true;
    bool out_clear_ok = true;
    if (reset_ok) {
        if (in_halted) {
            in_clear_ok =
                usb_control_xfer(hc, b->slot_id, 0x02u, 0x01u, 0u, b->in_ep_addr, 0u, nullptr, nullptr);
        }
        if (out_halted) {
            out_clear_ok =
                usb_control_xfer(hc, b->slot_id, 0x02u, 0x01u, 0u, b->out_ep_addr, 0u, nullptr, nullptr);
        }
    }
    return reset_ok && in_clear_ok && out_clear_ok;
}

void enumerate_device_locked(XhciController &hc, uint32_t root_port_idx, uint32_t speed, uint32_t route_str,
                             uint8_t parent_hub_slot, uint8_t parent_hub_port) noexcept;

void scan_hub_locked(XhciController &hc, uint8_t hub_slot, bool powered_up) noexcept;

void configure_and_scan_hub_locked(XhciController &hc, uint8_t hub_slot, uint32_t root_port_idx,
                                   uint32_t speed, uint32_t parent_route) noexcept {
    uint8_t hd[16]{};
    uint32_t got = 0u;
    const uint16_t desc_val = (speed >= 4u) ? 0x2A00u : 0x2900u;
    if (!usb_control_xfer(hc, hub_slot, 0xA0u, 6u, desc_val, 0u, 9u, hd, &got) || got < 7u) return;
    const uint8_t nports = hd[2] > 15u ? 15u : hd[2];
    const uint32_t pwr_ms = static_cast<uint32_t>(hd[5]) * 2u + 20u;

    /* Mark slot as a Hub via CONFIGURE_ENDPOINT; xHCI 1.1 EVALUATE_CONTEXT ignores Hub/NumPorts/TTT */
    const uint32_t cs = hc.ctx_size;
    mem_zero(hc.in_ctx.nc_va, 512u);
    auto *icc = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 0u * cs);
    auto *slot = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 1u * cs);
    icc[1] = 0x01u; /* Evaluate Slot Context */
    slot[0] = (1u << 27) | (1u << 26) /* Hub=1 */ | (speed << 20) | (parent_route & 0xFFFFFu);
    slot[1] = ((root_port_idx + 1u) << 16) | (static_cast<uint32_t>(nports) << 24);
    slot[2] = (speed == 3u) ? ((static_cast<uint32_t>(hd[3] >> 5) & 0x3u) << 16) : 0u; /* TT Think Time */
    __asm__ volatile("dsb st" ::: "memory");
    Trb comp{};
    const uint64_t in_dma = to_rp1_dma(hc.in_ctx.pa);
    if (!submit_cmd(hc, static_cast<uint32_t>(in_dma & 0xFFFFFFFFULL), static_cast<uint32_t>(in_dma >> 32),
                    0u, (kTrbConfigEp << 10) | (static_cast<uint32_t>(hub_slot) << 24), comp)) {
        klog("[MALUM-USB] Hub xHCI%u slot=%u: CONFIGURE_ENDPOINT failed cc=%u\n", hc.idx, hub_slot,
             (comp.status >> 24) & 0xFFu);
    }

    for (uint8_t p = 1u; p <= nports; ++p) {
        (void)usb_control_xfer(hc, hub_slot, 0x23u, 3u, usb::kHubFeatPortPower, p, 0u, nullptr, nullptr);
    }
    udelay(pwr_ms * 1000u);

    if (parent_route != 0u) {
        klog("[MALUM-USB] Hub xHCI%u slot=%u: behind another hub, its %u port(s) are not used\n", hc.idx,
             hub_slot, nports);
        return;
    }
    hc.hub[hub_slot] = {};
    hc.hub[hub_slot].ports = nports;
    hc.hub[hub_slot].speed = static_cast<uint8_t>(speed);
    hc.hub[hub_slot].root_port = static_cast<uint8_t>(root_port_idx);
    scan_hub_locked(hc, hub_slot, true);
    uint32_t enumerated = 0u;
    for (uint8_t p = 1u; p <= nports; ++p)
        enumerated += hc.hub[hub_slot].up[p];
    klog("[MALUM-USB] Hub xHCI%u slot=%u: %u downstream port(s), %u device(s) enumerated\n", hc.idx, hub_slot,
         nports, enumerated);
}

void teardown_slot_locked(XhciController &hc, uint8_t slot_id, uint32_t depth = 0u) noexcept {
    if (slot_id == 0u || slot_id > kMaxSlotsPerHc || !hc.slot_live[slot_id]) return;
    hc.slot_live[slot_id] = 0u;
    /* Devices behind a hub have their own slots: tear those down first (max 5 hub tiers). */
    if (depth < 5u) {
        for (uint32_t s = 1u; s <= kMaxSlotsPerHc; ++s) {
            if (hc.slot_live[s] && hc.slot_parent[s] == slot_id) {
                teardown_slot_locked(hc, static_cast<uint8_t>(s), depth + 1u);
            }
        }
    }
    hc.slot_parent[slot_id] = 0u;
    hc.slot_hub_port[slot_id] = 0u;
    hc.hub[slot_id] = {};

    /* Stop the controller using this slot's rings before any of them is freed: until Disable Slot completes it
     * may still DMA into the endpoint rings and report buffers. */
    Trb comp{};
    (void)submit_cmd(hc, 0u, 0u, 0u, (usb::kTrbDisableSlot << 10) | (static_cast<uint32_t>(slot_id) << 24),
                     comp);
    /* Any completion will do: an error means the slot was not enabled. Without one the controller may still
     * use this memory, so leave it alone for good. */
    const auto done = DeviceDone::when(comp.ctrl != 0u);
    auto retire_page = [done](DmaPage &pg) noexcept {
        if (done) free_dma_page(pg);
        pg = {};
    };
    if (done) {
        auto *dcbaa = reinterpret_cast<volatile uint64_t *>(hc.dcbaa.nc_va);
        dcbaa[slot_id] = 0ULL;
        __asm__ volatile("dsb st" ::: "memory");
    } else {
        klog("[MALUM-USB] xHCI%u slot=%u: Disable Slot not confirmed, keeping its memory\n", hc.idx, slot_id);
    }

    usb_stor::detach_slot(hc.idx, slot_id);
    for (uint32_t i = 0; i < kMaxHidDevs; ++i) {
        HidDeviceCtx &h = g_usb->hid[i];
        if (h.active && h.hc_idx == hc.idx && h.slot_id == slot_id) {
            h.active = false;
            if (h.iohid_obj) {
                kpi_IOService_terminate(static_cast<IOService *>(h.iohid_obj), 0u);
                h.iohid_obj = nullptr;
            }
            if (h.report_md) {
                kpi_OSObject_release(reinterpret_cast<const OSObject *>(h.report_md));
                h.report_md = nullptr;
            }
            retire_page(h.ep_ring);
            retire_page(h.report_buf);
        }
    }
    for (uint32_t i = 0; i < kMaxBulkDevs; ++i) {
        BulkTransportCtx &b = g_usb->bulk[i];
        if (b.active && b.hc_idx == hc.idx && b.slot_id == slot_id) {
            b.active = false;
            release_bulk_memory(b, done);
        }
    }
    retire_page(hc.dev_ctx[slot_id]);
    retire_page(hc.ep0_ring[slot_id]);
}

bool hub_port_status_locked(XhciController &hc, uint8_t hub_slot, uint8_t port, uint16_t &status,
                            uint16_t &change) noexcept {
    uint8_t reply[4]{};
    uint32_t got = 0u;
    if (!usb_control_xfer(hc, hub_slot, 0xA3u, 0u, 0u, port, 4u, reply, &got) || got < 4u) return false;
    status = static_cast<uint16_t>(reply[0] | (reply[1] << 8));
    change = static_cast<uint16_t>(reply[2] | (reply[3] << 8));
    return true;
}

/* Resets a hub's port and hands the device to enumeration. False leaves the port for the next scan. */
bool enumerate_hub_port_locked(XhciController &hc, uint8_t hub_slot, uint8_t port) noexcept {
    (void)usb_control_xfer(hc, hub_slot, 0x23u, 3u, usb::kHubFeatPortReset, port, 0u, nullptr, nullptr);
    udelay(60000u);
    (void)usb_control_xfer(hc, hub_slot, 0x23u, 1u, usb::kHubFeatCPortReset, port, 0u, nullptr, nullptr);
    (void)usb_control_xfer(hc, hub_slot, 0x23u, 1u, usb::kHubFeatCPortConn, port, 0u, nullptr, nullptr);
    uint16_t st = 0u, change = 0u;
    if (!hub_port_status_locked(hc, hub_slot, port, st, change)) return false;
    if ((st & usb::kHubPortStatConn) == 0u || (st & usb::kHubPortStatEnable) == 0u) return false;

    const HubState &hub = hc.hub[hub_slot];
    uint32_t dev_speed = 1u; /* Full Speed */
    if (hub.speed >= 4u) {
        dev_speed = 4u; /* SuperSpeed */
    } else if (st & usb::kHubPortStatLowSpeed) {
        dev_speed = 2u; /* Low Speed */
    } else if (st & usb::kHubPortStatHighSpeed) {
        dev_speed = 3u; /* High Speed */
    }
    enumerate_device_locked(hc, hub.root_port, dev_speed, port, hub_slot, port);
    return true;
}

/* Looks for devices that came or went on a hub's ports: the root port shows only the hub itself. A device that
 * just came waits for the next scan, so that its contacts have settled before the reset. powered_up: the
 * hub's ports were switched on by us and the wait is over. */
void scan_hub_locked(XhciController &hc, uint8_t hub_slot, bool powered_up) noexcept {
    HubState &hub = hc.hub[hub_slot];
    for (uint8_t port = 1u; port <= hub.ports; ++port) {
        uint16_t st = 0u, change = 0u;
        if (!hub_port_status_locked(hc, hub_slot, port, st, change)) {
            if (++hub.silent >= kHubSilentLimit) {
                klog("[MALUM-USB] Hub xHCI%u slot=%u does not answer, no longer watching its ports\n", hc.idx,
                     hub_slot);
                hub.ports = 0u;
            }
            return;
        }
        hub.silent = 0u;
        const bool conn = (st & usb::kHubPortStatConn) != 0u;
        const bool changed = (change & usb::kHubPortChangeConn) != 0u;
        if (changed)
            (void)usb_control_xfer(hc, hub_slot, 0x23u, 1u, usb::kHubFeatCPortConn, port, 0u, nullptr,
                                   nullptr);
        if (hub.up[port] && (!conn || changed || (st & usb::kHubPortStatEnable) == 0u)) {
            klog("[MALUM-USB] Hub xHCI%u slot=%u port %u: %s\n", hc.idx, hub_slot, port,
                 conn ? "connect changed" : "unplugged");
            hub.up[port] = 0u;
            for (uint32_t s = 1u; s <= kMaxSlotsPerHc; ++s)
                if (hc.slot_live[s] && hc.slot_parent[s] == hub_slot && hc.slot_hub_port[s] == port)
                    teardown_slot_locked(hc, static_cast<uint8_t>(s));
        }
        if (!conn || changed) hub.tries[port] = 0u;
        if (!conn || (changed && !powered_up) || hub.up[port] || hub.tries[port] >= kMaxPortResetTries)
            continue;
        ++hub.tries[port];
        if (enumerate_hub_port_locked(hc, hub_slot, port)) hub.up[port] = 1u;
    }
}

void teardown_port_slot_locked(XhciController &hc, uint32_t port_idx) noexcept {
    const uint8_t slot_id = hc.port_slot[port_idx];
    hc.port_slot[port_idx] = 0u;
    teardown_slot_locked(hc, slot_id);
}

/* True once the port came out of reset enabled and the device was handed to enumeration; false leaves the
 * port to be retried by the next hot-plug scan. */
bool enumerate_port_locked(XhciController &hc, uint32_t port_idx) noexcept {
    const uint32_t p_off = kOpPortScBase + port_idx * 0x10u;
    uint32_t psc = op_rd32(hc, p_off);
    if ((psc & 1u) == 0u) return false;

    /* Reset even when the port is already enabled: a device takes SET_ADDRESS only in its default state, and an
     * enabled port whose device was addressed before (firmware, a disabled slot, a replug we tore down) fails
     * Address Device with a transaction error on every retry otherwise (found by DarwinTV on the same RP1). */
    {
        op_wr32(hc, p_off, (psc & 0x0E01C3E0u) | (1u << 4) | (1u << 9));
        for (uint32_t i = 0; i < 200u; ++i) {
            udelay(1000u);
            psc = op_rd32(hc, p_off);
            /* done: Port Reset Change, or PR cleared with the port enabled */
            if ((psc & (1u << 21)) != 0u || ((psc & (1u << 4)) == 0u && (psc & 2u) != 0u)) break;
        }
        op_wr32(hc, p_off, (psc & 0x0E01C3E0u) | (1u << 21) | (1u << 17) | (1u << 9));
        udelay(15000u);
        psc = op_rd32(hc, p_off);
    }
    if ((psc & 2u) == 0u) {
        klog("[MALUM-USB] xHCI%u port %u connected but not enabled after reset (PORTSC=0x%08x)\n", hc.idx,
             port_idx + 1u, psc);
        return false;
    }
    const uint32_t speed = (psc >> 10) & 0xFu;
    enumerate_device_locked(hc, port_idx, speed, 0u, 0u, 0u);
    return true;
}

void enumerate_device_locked(XhciController &hc, uint32_t port_idx, uint32_t speed, uint32_t route_str,
                             uint8_t parent_hub_slot, uint8_t parent_hub_port) noexcept {

    const uint32_t ep0_mps = (speed >= 4u) ? 512u : ((speed == 3u) ? 64u : 8u);

    /* 1. Enable Slot */
    Trb comp{};
    if (!submit_cmd(hc, 0u, 0u, 0u, (kTrbEnableSlot << 10), comp)) return;
    const uint8_t slot_id = static_cast<uint8_t>((comp.ctrl >> 24) & 0xFFu);
    if (slot_id == 0u || slot_id > kMaxSlotsPerHc) return;
    /* Track the slot now, so unplug tears it down (Disable Slot + free pages) even if
     * enumeration fails part-way. */
    hc.slot_live[slot_id] = 1u;
    hc.slot_parent[slot_id] = parent_hub_slot;
    hc.slot_hub_port[slot_id] = parent_hub_port;
    if (route_str == 0u) hc.port_slot[port_idx] = slot_id;
    const uint32_t tt_word =
        (parent_hub_slot != 0u && speed < 3u)
            ? (static_cast<uint32_t>(parent_hub_slot) | (static_cast<uint32_t>(parent_hub_port) << 8))
            : 0u;

    if (!alloc_dma_page(hc.dev_ctx[slot_id]) || !alloc_dma_page(hc.ep0_ring[slot_id])) return;
    hc.ep0_enq[slot_id] = 0u;
    hc.ep0_pcs[slot_id] = 1u;

    /* Program DCBAA[slot_id] */
    auto *dcbaa = reinterpret_cast<volatile uint64_t *>(hc.dcbaa.nc_va);
    dcbaa[slot_id] = to_rp1_dma(hc.dev_ctx[slot_id].pa);
    __asm__ volatile("dsb st" ::: "memory");

    /* 2. Build Input Context & Address Device */
    mem_zero(hc.in_ctx.nc_va, 512u);
    const uint32_t cs = hc.ctx_size;
    auto *icc = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 0u * cs);
    auto *slot = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 1u * cs);
    auto *ep0 = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 2u * cs);
    icc[1] = 0x03u; /* Add Slot + EP0 */
    slot[0] = (1u << 27) /* Context Entries=1 */ | (speed << 20) | (route_str & 0xFFFFFu);
    slot[1] = ((port_idx + 1u) << 16); /* Root Hub Port Number */
    slot[2] = tt_word; /* USB 2.0 HS hub Transaction Translator for an LS/FS device behind a hub */
    const uint64_t ep0_dma = to_rp1_dma(hc.ep0_ring[slot_id].pa);
    ep0[1] = (3u << 1) /* CErr=3 */ | (4u << 3) /* Control EP */ | (ep0_mps << 16);
    ep0[2] = static_cast<uint32_t>(ep0_dma & 0xFFFFFFFFULL) | 1u /* DCS */;
    ep0[3] = static_cast<uint32_t>(ep0_dma >> 32);
    ep0[4] = 8u; /* Average TRB length */
    __asm__ volatile("dsb st" ::: "memory");

    const uint64_t in_dma = to_rp1_dma(hc.in_ctx.pa);
    if (!submit_cmd(hc, static_cast<uint32_t>(in_dma & 0xFFFFFFFFULL), static_cast<uint32_t>(in_dma >> 32),
                    0u, (kTrbAddrDev << 10) | (static_cast<uint32_t>(slot_id) << 24), comp)) {
        klog("[MALUM-USB] xHCI%u port %u speed=%u: Address Device failed cc=%u\n", hc.idx, port_idx + 1u,
             speed, (comp.status >> 24) & 0xFFu);
        return;
    }

    /* USB 2.0 9.2.6.3: the device gets 2 ms after SET_ADDRESS before it must answer; give slow LS/FS
     * devices 10 ms, and one more try of the first descriptor read 20 ms later (as Pectin does). */
    udelay(10000u);

    /* 3. GET_DESCRIPTOR (Device): first 8 bytes for bMaxPacketSize0, fix EP0 if needed, then all 18 */
    uint8_t dev_desc[18];
    mem_zero(dev_desc, sizeof(dev_desc));
    uint32_t got = 0u;
    if (speed < 3u) {
        bool first_ok =
            usb_control_xfer(hc, slot_id, 0x80u, 6u, 0x0100u, 0u, 8u, dev_desc, &got) && got >= 8u;
        if (!first_ok && g_last_ctrl_cc != 0xFFFFu) { /* not after a timeout: that TD may still be queued */
            udelay(20000u);
            first_ok = usb_control_xfer(hc, slot_id, 0x80u, 6u, 0x0100u, 0u, 8u, dev_desc, &got) && got >= 8u;
        }
        if (!first_ok) {
            klog("[MALUM-USB] xHCI%u port %u speed=%u: device descriptor (8 B) failed cc=%u\n", hc.idx,
                 port_idx + 1u, speed, g_last_ctrl_cc);
            return;
        }
        const uint32_t mps0 = dev_desc[7];
        if ((mps0 == 8u || mps0 == 16u || mps0 == 32u || mps0 == 64u) && mps0 != ep0_mps) {
            mem_zero(hc.in_ctx.nc_va, 512u);
            icc[1] = 0x02u; /* evaluate EP0 */
            ep0[1] = (3u << 1) | (4u << 3) | (mps0 << 16);
            __asm__ volatile("dsb st" ::: "memory");
            if (!submit_cmd(hc, static_cast<uint32_t>(in_dma & 0xFFFFFFFFULL),
                            static_cast<uint32_t>(in_dma >> 32), 0u,
                            (usb::kTrbEvaluateCtx << 10) | (static_cast<uint32_t>(slot_id) << 24), comp)) {
                klog("[MALUM-USB] xHCI%u port %u: EP0 max packet %u -> %u failed cc=%u\n", hc.idx,
                     port_idx + 1u, ep0_mps, mps0, (comp.status >> 24) & 0xFFu);
                return;
            }
        }
    }
    if (!usb_control_xfer(hc, slot_id, 0x80u, 6u, 0x0100u, 0u, 18u, dev_desc, &got) || got < 14u) {
        klog("[MALUM-USB] xHCI%u port %u speed=%u: device descriptor failed cc=%u\n", hc.idx, port_idx + 1u,
             speed, g_last_ctrl_cc);
        return;
    }
    const uint16_t vid = static_cast<uint16_t>(dev_desc[8] | (dev_desc[9] << 8));
    const uint16_t pid = static_cast<uint16_t>(dev_desc[10] | (dev_desc[11] << 8));
    klog("[MALUM-USB] xHCI%u port %u speed=%u slot=%u VID:PID=%04x:%04x class=%u\n", hc.idx, port_idx + 1u,
         speed, slot_id, vid, pid, dev_desc[4]);

    /* 4. GET_DESCRIPTOR (Configuration) */
    uint8_t cfg[1024];
    mem_zero(cfg, sizeof(cfg));
    if (!usb_control_xfer(hc, slot_id, 0x80u, 6u, 0x0200u, 0u, 9u, cfg, &got) || got < 9u) {
        klog("[MALUM-USB] slot=%u: configuration descriptor failed cc=%u\n", slot_id, g_last_ctrl_cc);
        return;
    }
    uint16_t total_cfg = static_cast<uint16_t>(cfg[2] | (cfg[3] << 8));
    if (total_cfg > sizeof(cfg)) {
        klog("[MALUM-USB] slot=%u: configuration is %u B, only the first %u B are parsed\n", slot_id,
             total_cfg, static_cast<unsigned>(sizeof(cfg)));
        total_cfg = sizeof(cfg);
    }
    if (!usb_control_xfer(hc, slot_id, 0x80u, 6u, 0x0200u, 0u, total_cfg, cfg, &got)) {
        klog("[MALUM-USB] slot=%u: full configuration descriptor failed cc=%u\n", slot_id, g_last_ctrl_cc);
        return;
    }
    const uint8_t cfg_val = cfg[5];

    /* 5. SET_CONFIGURATION */
    if (!usb_control_xfer(hc, slot_id, 0x00u, 9u, cfg_val, 0u, 0u, nullptr, nullptr)) {
        klog("[MALUM-USB] slot=%u: SET_CONFIGURATION failed cc=%u\n", slot_id, g_last_ctrl_cc);
        return;
    }

    if (dev_desc[4] == usb::kClassHub) {
        configure_and_scan_hub_locked(hc, slot_id, port_idx, speed, route_str);
    }

    /* 6. Parse interfaces: HID (0x03), Mass Storage BOT (0x08), Hub (0x09), and class diagnostics */
    usb::ConfigWalk walk(cfg, got);
    for (auto item = walk.next(); item != usb::ConfigWalk::Item::End; item = walk.next()) {
        const uint8_t cur_if_num = walk.if_num, cur_proto = walk.if_proto;
        if (item == usb::ConfigWalk::Item::Interface) {
            klog("[MALUM-USB] xHCI%u slot=%u if#%u class=0x%02x(%s) sub=0x%02x proto=0x%02x\n", hc.idx,
                 slot_id, cur_if_num, walk.if_class, usb::class_name(walk.if_class), walk.if_sub, cur_proto);
            if (walk.if_class == usb::kClassHub && dev_desc[4] != usb::kClassHub) {
                configure_and_scan_hub_locked(hc, slot_id, port_idx, speed, route_str);
            }
        } else {
            const uint8_t ep_addr = walk.ep_addr;
            const uint16_t ep_mps = walk.ep_mps;
            const uint8_t ep_ival = walk.ep_ival;
            const uint16_t cur_rep_len = walk.report_len;
            if ((ep_addr & 0x80u) != 0u && walk.ep_attr == 3u /* Interrupt IN */) {
                /* Allocate HidDeviceCtx slot */
                HidDeviceCtx *h = nullptr;
                for (uint32_t i = 0; i < kMaxHidDevs; ++i) {
                    if (!g_usb->hid[i].active) {
                        h = &g_usb->hid[i];
                        break;
                    }
                }
                if (!h) break;
                mem_zero(h, sizeof(*h));
                h->hc_idx = hc.idx;
                h->port_num = static_cast<uint8_t>(port_idx + 1u);
                h->slot_id = slot_id;
                h->ep_dci = static_cast<uint8_t>(((ep_addr & 0x0Fu) * 2u) + 1u);
                h->ep_addr = ep_addr;
                h->if_num = cur_if_num;
                h->vid = vid;
                h->pid = pid;
                h->ep_mps = ep_mps ? ep_mps : 8u;
                h->proto = cur_proto;
                h->tr_pcs = 1u;

                /* SET_IDLE(0) & fetch real USB HID Report Descriptor */
                (void)usb_control_xfer(hc, slot_id, 0x21u, 0x0Au, 0u, cur_if_num, 0u, nullptr, nullptr);
                uint16_t want_rep =
                    (cur_rep_len > sizeof(h->report_desc)) ? sizeof(h->report_desc) : cur_rep_len;
                uint32_t rep_got = 0u;
                if (usb_control_xfer(hc, slot_id, 0x81u, 6u, 0x2200u, cur_if_num, want_rep, h->report_desc,
                                     &rep_got) &&
                    rep_got >= 16u) {
                    h->report_desc_len = static_cast<uint16_t>(rep_got);
                    if (h->proto == 1u && hid::fix_keyboard_logical_max(h->report_desc, h->report_desc_len,
                                                                        sizeof(h->report_desc))) {
                        klog("[MALUM-USB] HID slot=%u if#%u: keyboard Logical Maximum made unsigned (%uB -> "
                             "%uB)\n",
                             static_cast<uint32_t>(slot_id), static_cast<uint32_t>(cur_if_num), rep_got,
                             static_cast<uint32_t>(h->report_desc_len));
                    }
                    if (alloc_dma_page(h->ep_ring) && alloc_dma_page(h->report_buf)) {
                        /* Configure Interrupt-IN endpoint in xHCI */
                        mem_zero(hc.in_ctx.nc_va, 1024u);
                        auto *c_icc = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 0u * cs);
                        auto *c_slot = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 1u * cs);
                        auto *c_ep =
                            reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + (1u + h->ep_dci) * cs);
                        c_icc[1] = 1u | (1u << h->ep_dci);
                        c_slot[0] =
                            (static_cast<uint32_t>(h->ep_dci) << 27) | (speed << 20) | (route_str & 0xFFFFFu);
                        c_slot[1] = ((port_idx + 1u) << 16);
                        c_slot[2] = tt_word;
                        uint32_t xhci_ival = 6u;
                        if (speed >= 3u) {
                            xhci_ival = ep_ival ? (ep_ival - 1u) : 6u;
                        } else {
                            const uint32_t frames = ep_ival ? (static_cast<uint32_t>(ep_ival) * 8u) : 64u;
                            xhci_ival = 3u;
                            while (xhci_ival < 10u && (2u << xhci_ival) <= frames)
                                ++xhci_ival;
                        }
                        const uint64_t tr_dma = to_rp1_dma(h->ep_ring.pa);
                        c_ep[0] = (xhci_ival << 16);
                        c_ep[1] = (3u << 1) | (7u << 3) /* Interrupt IN */ |
                                  (static_cast<uint32_t>(h->ep_mps) << 16);
                        c_ep[2] = static_cast<uint32_t>(tr_dma & 0xFFFFFFFFULL) | 1u;
                        c_ep[3] = static_cast<uint32_t>(tr_dma >> 32);
                        c_ep[4] = static_cast<uint32_t>(h->ep_mps) | (static_cast<uint32_t>(h->ep_mps) << 16);
                        __asm__ volatile("dsb st" ::: "memory");

                        if (submit_cmd(hc, static_cast<uint32_t>(in_dma & 0xFFFFFFFFULL),
                                       static_cast<uint32_t>(in_dma >> 32), 0u,
                                       (kTrbConfigEp << 10) | (static_cast<uint32_t>(slot_id) << 24), comp)) {
                            h->report_md = kpi_IOMemoryDescriptor_withPhysicalAddress(
                                h->report_buf.pa, h->ep_mps, kIODirectionInOut);
                            if (h->report_md && publish_iohid_device(*h)) {
                                h->speed = static_cast<uint8_t>(speed);
                                h->root_port = static_cast<uint8_t>(port_idx + 1u);
                                h->xhci_ival = static_cast<uint8_t>(xhci_ival);
                                h->route_str = route_str;
                                h->tt_word = tt_word;
                                h->next_stat_us = now_usec() + 5000000ULL;
                                h->active = true;
                                arm_hid_intr_in(hc, *h);
                            }
                        } else {
                            klog("[MALUM-USB] xHCI%u slot=%u if#%u: HID CONFIGURE_ENDPOINT failed cc=%u\n",
                                 hc.idx, slot_id, cur_if_num, (comp.status >> 24) & 0xFFu);
                        }
                    }
                }
                if (!h->active) {
                    klog("[MALUM-USB] xHCI%u slot=%u if#%u: HID not published (repDesc=%uB)\n", hc.idx,
                         slot_id, cur_if_num, rep_got);
                }
                walk.in_hid_if = false;
            }
        }
    }

    const usb::BulkEndpoint &msc_in = walk.msc_in, &msc_out = walk.msc_out;
    if (msc_in.address != 0u && msc_out.address != 0u) {
        BulkTransportCtx *b = nullptr;
        for (uint32_t i = 0; i < kMaxBulkDevs; ++i) {
            if (!g_usb->bulk[i].active) {
                b = &g_usb->bulk[i];
                break;
            }
        }
        if (b && alloc_dma_page(b->in_ring) && alloc_dma_page(b->out_ring) &&
            alloc_dma_buffer(b->xfer_buf, kMaxBulkXferBytes)) {
            b->hc_idx = hc.idx;
            b->slot_id = slot_id;
            b->if_num = walk.msc_if_num;
            b->in_ep_addr = msc_in.address;
            b->out_ep_addr = msc_out.address;
            b->in_dci = static_cast<uint8_t>(((msc_in.address & 0x0Fu) * 2u) + 1u);
            b->out_dci = static_cast<uint8_t>((msc_out.address & 0x0Fu) * 2u);
            b->in_mps = msc_in.mps;
            b->out_mps = msc_out.mps;
            b->in_enq = 0u;
            b->out_enq = 0u;
            b->in_pcs = 1u;
            b->out_pcs = 1u;

            const uint8_t max_dci = (b->in_dci > b->out_dci) ? b->in_dci : b->out_dci;
            mem_zero(hc.in_ctx.nc_va, 2048u);
            auto *c_icc = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 0u * cs);
            auto *c_slot = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + 1u * cs);
            auto *c_in = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + (1u + b->in_dci) * cs);
            auto *c_out = reinterpret_cast<volatile uint32_t *>(hc.in_ctx.nc_va + (1u + b->out_dci) * cs);
            c_icc[1] = 1u | (1u << b->in_dci) | (1u << b->out_dci);
            c_slot[0] = (static_cast<uint32_t>(max_dci) << 27) | (speed << 20) | (route_str & 0xFFFFFu);
            c_slot[1] = ((port_idx + 1u) << 16);
            c_slot[2] = tt_word;
            const uint64_t in_r = to_rp1_dma(b->in_ring.pa);
            const uint64_t out_r = to_rp1_dma(b->out_ring.pa);
            c_in[1] = (3u << 1) | (6u << 3) | (static_cast<uint32_t>(msc_in.burst) << 8) |
                      (static_cast<uint32_t>(msc_in.mps) << 16);
            c_in[2] = static_cast<uint32_t>(in_r & 0xFFFFFFFFULL) | 1u;
            c_in[3] = static_cast<uint32_t>(in_r >> 32);
            c_in[4] = 3072u; /* xHCI 1.1 §4.14.1.1 recommended Bulk Average TRB Length */
            c_out[1] = (3u << 1) | (2u << 3) | (static_cast<uint32_t>(msc_out.burst) << 8) |
                       (static_cast<uint32_t>(msc_out.mps) << 16);
            c_out[2] = static_cast<uint32_t>(out_r & 0xFFFFFFFFULL) | 1u;
            c_out[3] = static_cast<uint32_t>(out_r >> 32);
            c_out[4] = 3072u;
            __asm__ volatile("dsb st" ::: "memory");

            if (submit_cmd(hc, static_cast<uint32_t>(in_dma & 0xFFFFFFFFULL),
                           static_cast<uint32_t>(in_dma >> 32), 0u,
                           (kTrbConfigEp << 10) | (static_cast<uint32_t>(slot_id) << 24), comp)) {
                b->active = true;
                usb_stor::BulkDeviceConfig scfg{};
                scfg.host = g_usb->usb_provider;
                scfg.transport_ctx = b;
                scfg.bulk_xfer = xhci_bulk_xfer;
                scfg.recover_stall = xhci_recover_bulk_stall;
                scfg.reset_recovery = xhci_bot_reset_recovery;
                scfg.vid = vid;
                scfg.pid = pid;
                scfg.max_xfer_bytes = b->xfer_buf.size;
                scfg.hc_idx = hc.idx;
                scfg.slot_id = slot_id;
                scfg.proto = walk.msc_proto;
                scfg.is_superspeed = (speed >= 4u);
                /* SCSI commands call xhci_bulk_xfer(), which takes hc.lock. A unit that is not ready yet stays
                 * attached with its probe pending; xhci_worker_thread resumes it. */
                kpi_IOLockUnlock(hc.lock);
                const bool attached = b->probe.start(scfg);
                kpi_IOLockLock(hc.lock);
                if (!attached) {
                    b->active = false;
                    release_bulk_memory(*b, stop_bulk_locked(hc, *b));
                }
            } else {
                release_bulk_memory(*b, DeviceDone::when(comp.ctrl != 0u));
            }
        } else if (b) {
            release_bulk_memory(*b, DeviceDone::never_given());
        }
    }
}

bool has_pending_hid_output() noexcept {
    for (uint32_t i = 0u; i < kMaxHidDevs; ++i)
        if (g_usb->hid[i].active && g_usb->hid[i].out_pending) return true;
    return false;
}

/* Masks Interrupter 0, clears USBSTS.EINT before IMAN.IP (xHCI 1.1 §5.4.2), flushes posted MMIO writes
 * across PCIe2/RP1 AXI before optional level-mode APBS IACK, and wakes the worker thread. */
void xhci_interrupt(OSObject *, void *refCon, IOService *, int) noexcept {
    auto *hc = static_cast<XhciController *>(refCon);
    if (!hc || !hc->online) return;
    const uint32_t sts = op_rd32(*hc, kOpUsbSts);
    if ((sts & kOpUsbStsEint) != 0u) op_wr32(*hc, kOpUsbSts, kOpUsbStsEint);
    const uint32_t iman = ir_rd32(*hc, kIrIman);
    ir_wr32(*hc, kIrIman, kIrImanIp); /* RW1C IP, IE=0 until worker drains and re-arms */
    (void)ir_rd32(*hc, kIrIman);      /* flush posted writes before APBS acknowledge */
    if (hc->irq_level) rp1::msi::acknowledge(kXhciMsiLines[hc->idx]);
    if ((sts & kOpUsbStsEint) == 0u && (iman & kIrImanIp) == 0u)
        __atomic_fetch_add(&hc->irq_empty, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&hc->irq_hits, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&hc->irq_pending, 1u, __ATOMIC_RELEASE);
    if (g_usb) {
        __atomic_fetch_add(&g_usb->irq_wake, 1u, __ATOMIC_RELEASE);
        (void)kpi_thread_wakeup_prim(&g_usb->irq_wake, true, kThreadAwakened);
    }
}

void stop_controller_interrupt(XhciController &hc) noexcept {
    if (!hc.irq_enabled) return;
    if (hc.online) {
        ir_wr32(hc, kIrIman, kIrImanIp);
        (void)ir_rd32(hc, kIrIman);
    }
    const int vector = static_cast<int>(kXhciMsiVectorBase + hc.idx);
    if (hc.irq_nub) {
        (void)kpi_IOService_disableInterrupt(hc.irq_nub, vector);
        (void)kpi_IOService_unregisterInterrupt(hc.irq_nub, vector);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(hc.irq_nub));
        hc.irq_nub = nullptr;
    }
    hc.irq_enabled = false;
}

void stop_interrupts() noexcept {
    __atomic_store_n(&g_usb->irq_on, false, __ATOMIC_RELEASE);
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        XhciController &hc = g_usb->hc[c];
        platform::ScopedIoLock guard(hc.lock);
        stop_controller_interrupt(hc);
    }
}

/* Capability-gated RP1 MSI-X setup for one xHCI controller:
 * 1. Check firmware FDT wiring (bootdev::usb_interrupts()).
 * 2. Mask IMAN, drain stale events, unconditionally clear ERDP.EHB/USBSTS.EINT/IMAN.IP, and set IMOD=0
 *    BEFORE routing MSI-X so a latched line cannot suppress an edge or stall the self-test.
 * 3. Route RP1 line (default Trigger::edge matching rp1.dtsi IRQ_TYPE_EDGE_RISING; optional level A/B).
 * 4. Prove delivery with a No-Op command, restoring IMOD on exit and logging stage+registers on failure. */
bool start_controller_interrupt(XhciController &hc, uint64_t rp1_bar1, bool use_level,
                                unsigned fdt_usb_mask) noexcept {
    const uint32_t line = kXhciMsiLines[hc.idx];
    const uint32_t vector = kXhciMsiVectorBase + hc.idx;
    const char *mode_str = use_level ? "level" : "edge";
    const char *fail_stage = "unknown";
    uint32_t d_cmd = 0u, d_sts = 0u, d_iman = 0u, d_imod = 0u, d_erdp = 0u;
    auto snap_regs = [&]() noexcept {
        if (!hc.online) return;
        d_cmd = op_rd32(hc, kOpUsbCmd);
        d_sts = op_rd32(hc, kOpUsbSts);
        d_iman = ir_rd32(hc, kIrIman);
        d_imod = ir_rd32(hc, kIrImod);
        d_erdp = ir_rd32(hc, kIrErdpLo);
    };

    if ((fdt_usb_mask & (1u << hc.idx)) == 0u) {
        klog("[MALUM-USB] xHCI%u irq gated off (stage=fdt-gate, mask=0x%x)\n", hc.idx, fdt_usb_mask);
        return false;
    }

    IORegistryEntry *entry = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/arm-io/rp1-msi"));
    if (!entry) {
        klog("[MALUM-USB] xHCI%u irq setup failed (stage=no-nub, mode=%s, line=%u, intid=%u)\n", hc.idx,
             mode_str, line, rp1::msi::intid(vector));
        return false;
    }
    auto *nub = reinterpret_cast<IOService *>(const_cast<OSObject *>(
        kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(entry), "IOService")));
    bool registered = false;
    bool enabled = false;
    if (!nub) {
        fail_stage = "nub-cast";
    } else if (!rp1::msi::prepare(rp1_bar1)) {
        fail_stage = "msi-prepare";
    } else {
        /* Quiesce controller interrupt state BEFORE routing/enabling MSI-X. */
        {
            platform::ScopedIoLock guard(hc.lock);
            if (!hc.online) {
                fail_stage = "offline";
                goto fail_cleanup;
            }
            ir_wr32(hc, kIrIman, kIrImanIp);
            Trb stale{};
            while (poll_event(hc, stale)) {
                if (((stale.ctrl >> 10) & 0x3Fu) == kTrbXferEvt) dispatch_hid_xfer_event_locked(hc, stale);
            }
            flush_erdp(hc);
            op_wr32(hc, kOpUsbSts, kOpUsbStsEint);
            ir_wr32(hc, kIrIman, kIrImanIp);
            (void)ir_rd32(hc, kIrIman);
            ir_wr32(hc, kIrImod, 0u);
        }
        hc.irq_level = use_level;
        if (kpi_IOService_registerInterrupt(nub, static_cast<int>(vector), reinterpret_cast<OSObject *>(nub),
                                            xhci_interrupt, &hc) != kIOReturnSuccess) {
            fail_stage = "register-irq";
        } else {
            registered = true;
            if (kpi_IOService_enableInterrupt(nub, static_cast<int>(vector)) != kIOReturnSuccess) {
                fail_stage = "enable-irq";
            } else {
                enabled = true;
                if (hc.irq_routed) {
                    if (use_level) rp1::msi::acknowledge(line);
                } else {
                    const auto trig = use_level ? rp1::msi::Trigger::level : rp1::msi::Trigger::edge;
                    hc.irq_routed = rp1::msi::route(line, vector, trig, 1u);
                }
                if (!hc.irq_routed) {
                    fail_stage = "msi-route";
                } else {
                    const uint32_t hits_before = __atomic_load_n(&hc.irq_hits, __ATOMIC_ACQUIRE);
                    bool cmd_ok = false;
                    {
                        platform::ScopedIoLock guard(hc.lock);
                        if (hc.online) {
                            const uint32_t cmd = op_rd32(hc, kOpUsbCmd);
                            if ((cmd & kOpUsbCmdInte) == 0u) op_wr32(hc, kOpUsbCmd, cmd | kOpUsbCmdInte);
                            flush_erdp(hc);
                            op_wr32(hc, kOpUsbSts, kOpUsbStsEint);
                            ir_wr32(hc, kIrIman, kIrImanIp | kIrImanIe);
                            (void)ir_rd32(hc, kIrIman);
                            Trb comp{};
                            cmd_ok = submit_cmd(hc, 0u, 0u, 0u, (kTrbNoOpCmd << 10), comp);
                        }
                    }
                    if (!cmd_ok) {
                        fail_stage = "noop-cmd";
                    } else {
                        bool fired = false;
                        for (uint32_t ms = 0u; ms < 20u; ++ms) {
                            if (__atomic_load_n(&hc.irq_hits, __ATOMIC_ACQUIRE) > hits_before) {
                                fired = true;
                                break;
                            }
                            kpi_IOSleep(1u);
                        }
                        if (fired) {
                            platform::ScopedIoLock guard(hc.lock);
                            if (hc.online) {
                                ir_wr32(hc, kIrIman, kIrImanIp);
                                ir_wr32(hc, kIrImod, kIrImodDefault);
                                (void)ir_rd32(hc, kIrIman);
                            }
                            hc.irq_nub = nub;
                            hc.irq_enabled = true;
                            return true; /* retains entry/nub reference */
                        }
                        fail_stage = "selftest-timeout";
                    }
                }
            }
        }
    }

fail_cleanup:;
    {
        platform::ScopedIoLock guard(hc.lock);
        snap_regs();
        if (hc.online) {
            ir_wr32(hc, kIrIman, kIrImanIp);
            ir_wr32(hc, kIrImod, kIrImodDefault);
            (void)ir_rd32(hc, kIrIman);
        }
    }
    if (enabled) (void)kpi_IOService_disableInterrupt(nub, static_cast<int>(vector));
    if (registered) (void)kpi_IOService_unregisterInterrupt(nub, static_cast<int>(vector));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
    klog("[MALUM-USB] xHCI%u irq setup failed (stage=%s, mode=%s, line=%u, intid=%u, cmd=0x%08x sts=0x%08x "
         "iman=0x%08x imod=0x%08x erdp=0x%08x)\n",
         hc.idx, fail_stage, mode_str, line, rp1::msi::intid(vector), d_cmd, d_sts, d_iman, d_imod, d_erdp);
    return false;
}

bool start_interrupts(uint64_t rp1_bar1, bool use_level, unsigned fdt_usb_mask) noexcept {
    bool any_online = false;
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        XhciController &hc = g_usb->hc[c];
        if (!hc.online) continue;
        any_online = true;
        if (!start_controller_interrupt(hc, rp1_bar1, use_level, fdt_usb_mask)) {
            stop_interrupts();
            return false;
        }
    }
    return any_online;
}

/* Sleeps until any xHCI controller interrupts, a HID output report is queued, or `us` elapses.
 * Returns true if the wait timed out. */
bool wait_for_xhci_interrupt(uint64_t us) noexcept {
    uint64_t at = 0u, delta = 0u;
    kpi_clock_get_uptime(&at);
    kpi_nanoseconds_to_absolutetime(us * 1000ULL, &delta);
    if (kpi_assert_wait_deadline(&g_usb->irq_wake, kThreadUnint, at + delta) != kThreadWaiting) return false;

    bool wake_now = has_pending_hid_output();
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        XhciController &hc = g_usb->hc[c];
        if (!hc.online || !hc.irq_enabled) continue;
        platform::ScopedIoLock guard(hc.lock);
        if (!hc.online) {
            wake_now = true;
            continue;
        }
        flush_erdp(hc);
        const uint32_t sts = op_rd32(hc, kOpUsbSts);
        if ((sts & kOpUsbStsEint) != 0u) op_wr32(hc, kOpUsbSts, kOpUsbStsEint);
        ir_wr32(hc, kIrIman, kIrImanIp | kIrImanIe);
        (void)ir_rd32(hc, kIrIman);
        if (has_pending_event(hc) || __atomic_load_n(&hc.irq_pending, __ATOMIC_ACQUIRE) != 0u)
            wake_now = true;
    }
    if (wake_now) (void)kpi_thread_wakeup_prim(&g_usb->irq_wake, true, kThreadAwakened);

    const bool timed_out = kpi_thread_block(nullptr) == kThreadTimedOut;
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        XhciController &hc = g_usb->hc[c];
        if (!hc.online || !hc.irq_enabled) continue;
        platform::ScopedIoLock guard(hc.lock);
        if (hc.online) {
            ir_wr32(hc, kIrIman, kIrImanIp);
            (void)ir_rd32(hc, kIrIman);
        }
    }
    g_usb->irq_wakeups++;
    return timed_out;
}

void xhci_worker_thread(void *) {
    /* Default polling (0) until GH MSI-X fix is verified on live Pi 5 hardware; opt in via malum_xhci_irq=1. */
    uint32_t irq_arg = 0u;
    uint32_t irq_level_arg = 0u;
    kpi_PE_parse_boot_argn("malum_xhci_irq", &irq_arg, sizeof(irq_arg));
    kpi_PE_parse_boot_argn("malum_xhci_irq_level", &irq_level_arg, sizeof(irq_level_arg));
    const bool use_level = irq_level_arg != 0u;
    const uint64_t rp1_bar1 = g_usb->rp1_bar1_pa;
    const unsigned fdt_usb_mask = bootdev::usb_interrupts();

    /* Start in polling mode: /arm-io/rp1-msi's driver attaches a few seconds into boot. */
    uint32_t tries = (irq_arg != 0u && fdt_usb_mask != 0u) ? 5u : 0u;
    if (irq_arg != 0u && fdt_usb_mask == 0u)
        klog("[MALUM-USB] xHCI irq gated off by firmware FDT (mask=0x0); polling\n");

    const uint64_t t0 = now_usec();
    uint64_t next_try_us = t0 + 3000000ULL;
    uint64_t last_port_scan_us = 0u;
    uint64_t last_hub_scan_us = 0u;
    uint32_t late_in_a_row = 0u;
    uint32_t hits_then = 0u;
    uint32_t empty_then = 0u;
    uint32_t empty_in_a_row = 0u;
    bool timed_out = false;

    for (;;) {
        const uint64_t loop_now = now_usec();
        const bool do_port_scan =
            (last_port_scan_us == 0u) || (loop_now - last_port_scan_us >= kIrqHotplugScanUs);
        const bool do_hub_scan = (last_hub_scan_us == 0u) || (loop_now - last_hub_scan_us >= kIrqHubScanUs);
        if (do_port_scan) last_port_scan_us = loop_now;
        if (do_hub_scan) last_hub_scan_us = loop_now;

        bool any_event = false;
        uint32_t total_hits = 0u;
        uint32_t total_empty = 0u;
        for (uint32_t c = 0u; c < kNumControllers; ++c) {
            XhciController &hc = g_usb->hc[c];
            if (!hc.online) continue;
            __atomic_store_n(&hc.irq_pending, 0u, __ATOMIC_RELAXED);
            total_hits += __atomic_load_n(&hc.irq_hits, __ATOMIC_RELAXED);
            total_empty += __atomic_load_n(&hc.irq_empty, __ATOMIC_RELAXED);

            platform::ScopedIoLock guard(hc.lock);
            if (!hc.online) continue; /* quiesce() halted it while we waited for the lock */
            /* 1. Drain live Interrupt-IN HID transfer events & Port Status Change events */
            Trb ev{};
            bool drained = false;
            bool port_chg = false;
            while (poll_event(hc, ev)) {
                drained = true;
                const uint32_t etype = (ev.ctrl >> 10) & 0x3Fu;
                if (etype == kTrbXferEvt) {
                    dispatch_hid_xfer_event_locked(hc, ev);
                    any_event = true;
                } else if (etype == kTrbPortStatusChgEvt) {
                    port_chg = true;
                }
            }
            if (drained) flush_erdp(hc);
            recover_hid_eps_locked(hc);
            send_hid_output_reports_locked(hc);

            /* 2. Periodic hot-plug port scan (~250ms watchdog or immediate on Port Status Change) */
            if (do_port_scan || port_chg) {
                for (uint32_t p = 0; p < hc.max_ports && p < 16u; ++p) {
                    const uint32_t p_off = kOpPortScBase + p * 0x10u;
                    const uint32_t psc = op_rd32(hc, p_off);
                    const bool conn = (psc & 1u) != 0u;
                    const bool ped = (psc & 2u) != 0u;
                    const bool csc = (psc & (1u << 17)) != 0u;
                    if (hc.port_enumerated[p] && (!conn || !ped || csc)) {
                        /* Unplug, or a fast replug/soft reconnect between scans (CCS=1 with PED=0 or CSC=1):
                         * retire the old slot, then enumerate again below. From Pectin. */
                        if (conn)
                            klog("[MALUM-USB] xHCI%u port %u %s (PORTSC=0x%08x): re-enumerating\n", hc.idx,
                                 p + 1u, ped ? "connect changed" : "disabled", psc);
                        op_wr32(hc, p_off, (psc & 0x0E01C3E0u) | (1u << 17) | (1u << 9));
                        hc.port_enumerated[p] = 0u;
                        teardown_port_slot_locked(hc, p);
                    }
                    if (!conn || (csc && !hc.port_enumerated[p])) hc.port_tries[p] = 0u;
                    /* Mark the port only once its reset left it enabled, so a reset that did not take is
                     * retried on the next scans instead of never again until a replug. */
                    if (conn && !hc.port_enumerated[p] && hc.port_tries[p] < kMaxPortResetTries) {
                        if (enumerate_port_locked(hc, p)) {
                            hc.port_enumerated[p] = 1u;
                            hc.port_tries[p] = 0u;
                        } else if (++hc.port_tries[p] == kMaxPortResetTries) {
                            klog("[MALUM-USB] xHCI%u port %u: still disabled after %u resets, waiting for a "
                                 "replug\n",
                                 hc.idx, p + 1u, kMaxPortResetTries);
                        }
                    }
                }
                /* the ports behind hubs, half as often: several requests each */
                if (do_hub_scan)
                    for (uint8_t s = 1u; s <= kMaxSlotsPerHc; ++s)
                        if (hc.slot_live[s] && hc.hub[s].ports != 0u) scan_hub_locked(hc, s, false);
                if (do_port_scan) hid_watchdog_locked(hc);
            }
        }

        /* 3. Resume USB storage units still becoming ready, outside hc.lock (their SCSI commands take it). */
        const uint64_t now = now_usec();
        for (auto &b : g_usb->bulk) {
            if (!b.active || !b.probe.readiness.due(now) || b.probe.resume()) continue;
            XhciController &hc = g_usb->hc[b.hc_idx];
            platform::ScopedIoLock guard(hc.lock);
            b.active = false;
            release_bulk_memory(b, stop_bulk_locked(hc, b));
        }

        /* 4. Runtime IRQ health checks: missed-interrupt failover and empty-ISR storm guard. */
        if (g_usb->irq_on) {
            if (timed_out && any_event) {
                g_usb->irq_late++;
                late_in_a_row = (total_hits == hits_then) ? (late_in_a_row + 1u) : 1u;
                hits_then = total_hits;
                if (late_in_a_row >= kIrqMissedLimit) {
                    stop_interrupts();
                    klog("[MALUM-USB] interrupts stopped (late=%u); falling back to polling\n",
                         g_usb->irq_late);
                }
            } else if (any_event) {
                late_in_a_row = 0u;
                empty_in_a_row = 0u;
                empty_then = total_empty;
            } else if (total_empty != empty_then) {
                empty_in_a_row += (total_empty - empty_then);
                empty_then = total_empty;
                if (empty_in_a_row >= kIrqEmptyStormLimit) {
                    g_usb->irq_storms++;
                    stop_interrupts();
                    klog("[MALUM-USB] empty interrupt storm (%u empty ISRs); falling back to polling\n",
                         empty_in_a_row);
                }
            }
        }
        timed_out = false;

        if (!g_usb->irq_on && tries != 0u && now >= next_try_us) {
            --tries;
            next_try_us = now + 2000000ULL;
            if (start_interrupts(rp1_bar1, use_level, fdt_usb_mask)) {
                tries = 0u;
                late_in_a_row = 0u;
                empty_in_a_row = 0u;
                hits_then = 0u;
                empty_then = 0u;
                for (uint32_t c = 0u; c < kNumControllers; ++c) {
                    hits_then += __atomic_load_n(&g_usb->hc[c].irq_hits, __ATOMIC_RELAXED);
                    empty_then += __atomic_load_n(&g_usb->hc[c].irq_empty, __ATOMIC_RELAXED);
                }
                __atomic_store_n(&g_usb->irq_on, true, __ATOMIC_RELEASE);
                klog("[MALUM-USB] interrupt-driven (%s, RP1 lines %u/%u, INTIDs %u/%u)\n",
                     use_level ? "level" : "edge", kXhciMsiLines[0], kXhciMsiLines[1],
                     rp1::msi::intid(kXhciMsiVectorBase), rp1::msi::intid(kXhciMsiVectorBase + 1u));
            } else {
                klog("[MALUM-USB] no interrupt yet; polling (%u tries left)\n", tries);
            }
            continue;
        }

        if (g_usb->irq_on) {
            if (any_event) {
                __asm__ volatile("yield" ::: "memory");
                continue;
            }
            timed_out = wait_for_xhci_interrupt(kIrqWakeTimeoutUs);
        } else {
            kpi_IOSleep(any_event ? 1u : 4u);
        }
    }
}

bool init_controller(XhciController &hc, uint8_t idx, uint64_t phys) noexcept {
    hc.idx = idx;
    hc.lock = kpi_IOLockAlloc();
    if (!hc.lock) return false;
    if (!hc.mmio.map(phys, 0x10000u)) return false;

    const uint32_t cap0 = hc.mmio.rd32(kCapLength);
    const uint32_t caplen = cap0 & 0xFFu;
    const uint32_t hciv = (cap0 >> 16) & 0xFFFFu;
    if (caplen < 0x20u || caplen > 0x80u || hciv == 0xFFFFu || hciv == 0u) {
        klog("[MALUM-USB] xHCI%u @ 0x%llx not responsive (cap0=0x%08x)\n", idx,
             static_cast<unsigned long long>(phys), cap0);
        return false;
    }

    /* Configure Synopsys DWC3 global registers (rp1.dtsi: host mode + axi-pipe-limit=8).
     * malum_usb_quirks=0 restores the earlier values exactly (pipe field 8, no quirk bits). */
    uint32_t quirks_arg = 1u;
    kpi_PE_parse_boot_argn("malum_usb_quirks", &quirks_arg, sizeof(quirks_arg));
    const bool quirks = quirks_arg != 0u;
    const uint32_t snpsid = hc.mmio.rd32(kDwc3Gsnpsid);
    if ((snpsid >> 16) == 0x5533u || (snpsid >> 16) == 0x3331u) {
        uint32_t gctl = hc.mmio.rd32(kDwc3Gctl);
        gctl = (gctl & ~(3u << 12)) | (1u << 12); /* PRTCAPDIR = Host */
        hc.mmio.wr32(kDwc3Gctl, gctl);
        hc.mmio.wr32(kDwc3Gsbuscfg0, (hc.mmio.rd32(kDwc3Gsbuscfg0) & ~0xFFu) | 0x0Eu);
        /* The field holds the limit minus one: the DT's limit of 8 is written as 7. */
        const uint32_t bus1 = hc.mmio.rd32(kDwc3Gsbuscfg1);
        hc.mmio.wr32(kDwc3Gsbuscfg1, quirks ? dwc3::gsbuscfg1_with_pipe_limit(bus1, dwc3::kAxiPipeLimit)
                                            : ((bus1 & ~0xF00u) | (dwc3::kLegacyPipeField << 8)));
    }

    const uint32_t hcs1 = hc.mmio.rd32(kCapHcsParams1);
    const uint32_t hcs2 = hc.mmio.rd32(kCapHcsParams2);
    const uint32_t hcc1 = hc.mmio.rd32(kCapHccParams1);
    hc.op_off = caplen;
    hc.db_off = hc.mmio.rd32(kCapDboff) & ~3u;
    hc.rt_off = hc.mmio.rd32(kCapRtsoff) & ~0x1Fu;
    hc.max_slots = hcs1 & 0xFFu;
    if (hc.max_slots > kMaxSlotsPerHc) hc.max_slots = kMaxSlotsPerHc;
    hc.max_ports = (hcs1 >> 24) & 0xFFu;
    hc.ctx_size = ((hcc1 & (1u << 2)) != 0u) ? 64u : 32u;
    const uint32_t max_sp = (((hcs2 >> 21) & 0x1Fu) << 5) | ((hcs2 >> 27) & 0x1Fu);

    /* Halt & Reset xHCI cleanly */
    op_wr32(hc, kOpUsbCmd, op_rd32(hc, kOpUsbCmd) & ~1u);
    for (uint32_t i = 0; i < 200u && (op_rd32(hc, kOpUsbSts) & 1u) == 0u; ++i)
        udelay(100u);
    op_wr32(hc, kOpUsbCmd, 1u << 1 /* HCRST */);
    for (uint32_t i = 0; i < 500u; ++i) {
        if ((op_rd32(hc, kOpUsbCmd) & (1u << 1)) == 0u && (op_rd32(hc, kOpUsbSts) & (1u << 11)) == 0u) break;
        udelay(1000u);
    }

    /* Pi 5 DT quirk bits (dwc3_quirks.hpp), applied after HCRST and before Run/Stop so they hold
     * whether or not the reset touches the global block. DWC_usb3 only: the GTXTHRCFG layout
     * differs on DWC_usb31/32. The log shows the read-back so a missing bit is visible. */
    if (quirks && dwc3::is_dwc_usb3(snpsid)) {
        const uint32_t bus1_was = hc.mmio.rd32(dwc3::kGsbuscfg1);
        hc.mmio.wr32(dwc3::kGsbuscfg1, dwc3::gsbuscfg1_with_pipe_limit(bus1_was, dwc3::kAxiPipeLimit));
        hc.mmio.wr32(dwc3::kGtxthrcfg, dwc3::gtxthrcfg_host(hc.mmio.rd32(dwc3::kGtxthrcfg)));
        hc.mmio.wr32(dwc3::kGusb3pipectl0, dwc3::pipectl_with_quirks(hc.mmio.rd32(dwc3::kGusb3pipectl0)));
        if (dwc3::has_guctl1(snpsid))
            hc.mmio.wr32(dwc3::kGuctl1, dwc3::guctl1_with_quirks(hc.mmio.rd32(dwc3::kGuctl1)));
        klog("[MALUM-USB] xHCI%u DWC3 quirks: GSBUSCFG1 0x%08x->0x%08x GTXTHRCFG=0x%08x GUCTL1=0x%08x "
             "GUSB3PIPECTL0=0x%08x\n",
             idx, bus1_was, hc.mmio.rd32(dwc3::kGsbuscfg1), hc.mmio.rd32(dwc3::kGtxthrcfg),
             hc.mmio.rd32(dwc3::kGuctl1), hc.mmio.rd32(dwc3::kGusb3pipectl0));
    } else {
        klog("[MALUM-USB] xHCI%u DWC3 quirks skipped (%s, GSNPSID=0x%08x)\n", idx,
             quirks ? "not DWC_usb3" : "malum_usb_quirks=0", snpsid);
    }

    /* Allocate uncached DMA rings & device tables */
    if (!alloc_dma_page(hc.dcbaa) || !alloc_dma_page(hc.cmd_ring) || !alloc_dma_page(hc.evt_ring) ||
        !alloc_dma_page(hc.erst) || !alloc_dma_page(hc.in_ctx) || !alloc_dma_page(hc.ctrl_buf)) {
        return false;
    }

    /* Allocate xHCI scratchpad buffers if controller requires them */
    if (max_sp > 0u && max_sp <= 8u) {
        if (!alloc_dma_page(hc.scratch_arr)) return false;
        auto *sp_arr = reinterpret_cast<volatile uint64_t *>(hc.scratch_arr.nc_va);
        for (uint32_t i = 0; i < max_sp; ++i) {
            if (!alloc_dma_page(hc.scratch_bufs[i])) return false;
            sp_arr[i] = to_rp1_dma(hc.scratch_bufs[i].pa);
        }
        auto *dcbaa = reinterpret_cast<volatile uint64_t *>(hc.dcbaa.nc_va);
        dcbaa[0] = to_rp1_dma(hc.scratch_arr.pa);
    }

    /* Program CONFIG, DCBAAP, CRCR, ERST, ERDP */
    op_wr32(hc, kOpConfig, hc.max_slots);
    const uint64_t dcbaa_dma = to_rp1_dma(hc.dcbaa.pa);
    op_wr32(hc, kOpDcbaapLo, static_cast<uint32_t>(dcbaa_dma & 0xFFFFFFFFULL));
    op_wr32(hc, kOpDcbaapHi, static_cast<uint32_t>(dcbaa_dma >> 32));

    hc.cmd_enq = 0u;
    hc.cmd_pcs = 1u;
    const uint64_t cmd_dma = to_rp1_dma(hc.cmd_ring.pa);
    op_wr32(hc, kOpCrcrLo, static_cast<uint32_t>(cmd_dma & 0xFFFFFFFFULL) | 1u /* RCS */);
    op_wr32(hc, kOpCrcrHi, static_cast<uint32_t>(cmd_dma >> 32));

    hc.evt_deq = 0u;
    hc.evt_ccs = 1u;
    const uint64_t evt_dma = to_rp1_dma(hc.evt_ring.pa);
    auto *erst = reinterpret_cast<ErstEntry *>(hc.erst.nc_va);
    erst[0].base_lo = static_cast<uint32_t>(evt_dma & 0xFFFFFFFFULL);
    erst[0].base_hi = static_cast<uint32_t>(evt_dma >> 32);
    erst[0].size = kRingTrbs;
    erst[0].rsvd = 0u;
    __asm__ volatile("dsb st" ::: "memory");

    const uint64_t erst_dma = to_rp1_dma(hc.erst.pa);
    ir_wr32(hc, kIrErstSz, 1u);
    ir_wr32(hc, kIrErdpLo, static_cast<uint32_t>(evt_dma & 0xFFFFFFFFULL));
    ir_wr32(hc, kIrErdpHi, static_cast<uint32_t>(evt_dma >> 32));
    ir_wr32(hc, kIrErstBaLo, static_cast<uint32_t>(erst_dma & 0xFFFFFFFFULL));
    ir_wr32(hc, kIrErstBaHi, static_cast<uint32_t>(erst_dma >> 32));
    ir_wr32(hc, kIrImod, kIrImodDefault);
    ir_wr32(hc, kIrIman, kIrImanIp); /* masked (IE=0) until opt-in IRQ self-test routes and arms it */

    /* Start xHCI host controller & power on all root-hub ports */
    op_wr32(hc, kOpUsbCmd, 1u /* RS */ | (1u << 2) /* INTE */);
    for (uint32_t i = 0; i < 100u && (op_rd32(hc, kOpUsbSts) & 1u) != 0u; ++i)
        udelay(100u);

    uint32_t conn_mask = 0u;
    for (uint32_t p = 0; p < hc.max_ports && p < 16u; ++p) {
        uint32_t psc = op_rd32(hc, kOpPortScBase + p * 0x10u);
        if ((psc & (1u << 9)) == 0u) {
            op_wr32(hc, kOpPortScBase + p * 0x10u, (psc & 0x0E01C3E0u) | (1u << 9));
        }
        if ((psc & 1u) != 0u) conn_mask |= (1u << p);
    }

    hc.online = ((op_rd32(hc, kOpUsbSts) & 1u) == 0u);
    klog("[MALUM-USB] xHCI%u ONLINE! @ 0x%llx DWC3=0x%08x xHCI=0x%04x ports=%u slots=%u ctx=%uB sp=%u "
         "conn=0x%x\n",
         idx, static_cast<unsigned long long>(phys), snpsid, hciv, hc.max_ports, hc.max_slots, hc.ctx_size,
         max_sp, conn_mask);
    /* Which root-hub ports are USB 2 and which USB 3 (xHCI 1.1 section 7.2, Supported Protocol capability), to
     * tell the black USB 2 sockets from the blue ones in a log. */
    uint32_t xecp = ((hcc1 >> 16) & 0xFFFFu) << 2;
    for (uint32_t n = 0; xecp != 0u && xecp < 0x10000u && n < 32u; ++n) {
        const uint32_t cap = hc.mmio.rd32(xecp);
        if ((cap & 0xFFu) == 2u) {
            const uint32_t range = hc.mmio.rd32(xecp + 8u);
            const uint32_t first = range & 0xFFu;
            const uint32_t count = (range >> 8) & 0xFFu;
            klog("[MALUM-USB] xHCI%u USB %x.%x root ports %u-%u\n", idx, cap >> 24, (cap >> 20) & 0xFu, first,
                 count ? first + count - 1u : first);
        }
        const uint32_t next = (cap >> 8) & 0xFFu;
        if (next == 0u) break;
        xecp += next << 2;
    }
    for (uint32_t p = 0; p < hc.max_ports && p < 16u; ++p)
        klog("[MALUM-USB] xHCI%u port %u PORTSC=0x%08x\n", idx, p + 1u,
             op_rd32(hc, kOpPortScBase + p * 0x10u));
    return hc.online;
}

} // namespace

bool register_usb() noexcept {
    if (g_usb) return true;
    g_usb = static_cast<UsbDriverState *>(kpi_IOMallocData(sizeof(UsbDriverState)));
    if (!g_usb) return false;
    mem_zero(g_usb, sizeof(UsbDriverState));

    const uint64_t rp1_bar1 = malum::eth::rp1_bar1_phys();
    g_usb->rp1_bar1_pa = rp1_bar1;
    const bool ok0 = init_controller(g_usb->hc[0], 0u, rp1_bar1 + 0x200000ULL);
    const bool ok1 = init_controller(g_usb->hc[1], 1u, rp1_bar1 + 0x300000ULL);
    if (!ok0 && !ok1) {
        klog("[MALUM-USB] No RP1 xHCI controllers active -> skipping\n");
        return false;
    }

    kpi_IOCreateThread(xhci_worker_thread, nullptr);
    return true;
}

/* Halt/restart path: stop both RP1 controllers so neither keeps DMA-ing into RAM while the
 * firmware resets the board. Clearing RS stops the schedule after the current microframe and
 * the controller confirms with USBSTS.HCH; INTE goes off with it. Marking the controller
 * offline under its lock keeps the worker and storage paths away from it afterwards. */
void quiesce() noexcept {
    if (!g_usb) return; /* malum_usb=apple or no controller: nothing of ours to stop */
    __atomic_store_n(&g_usb->irq_on, false, __ATOMIC_RELEASE);
    for (uint32_t c = 0u; c < kNumControllers; ++c) {
        XhciController &hc = g_usb->hc[c];
        if (!hc.online) continue;
        platform::ScopedIoLock guard(hc.lock);
        stop_controller_interrupt(hc);
        hc.online = false;
        op_wr32(hc, kOpUsbCmd, quiesce::xhci_cmd_stopped(op_rd32(hc, kOpUsbCmd)));
        const bool halted = platform::wait_us_until(quiesce::kXhciHaltTimeoutUs, 100u, [&]() noexcept {
            return (op_rd32(hc, kOpUsbSts) & quiesce::kXhciStsHch) != 0u;
        });
        klog("[MALUM-USB] xHCI%u quiesce: %s (USBSTS=0x%08x)\n", hc.idx, halted ? "halted" : "HALT TIMED OUT",
             op_rd32(hc, kOpUsbSts));
    }
    __atomic_fetch_add(&g_usb->irq_wake, 1u, __ATOMIC_RELEASE);
    (void)kpi_thread_wakeup_prim(&g_usb->irq_wake, true, kThreadAwakened);
}

} // namespace malum::xhci
