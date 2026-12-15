/* Apple's own USB stack on the RP1 xHCI controllers: the kext side of docs/APPLE-USB-STACK.md.
 *
 * build_malum_kext.py --apple-usb redirects these kernelcache sites here:
 *   - AppleVirtualPlatformPCIE config accessors   -> ravyn_apple_usb_cfg_*      (emulated config space)
 *   - ...InterruptResolver::resolvePCIInterrupt     -> ravyn_apple_usb_resolve_irq
 *   - AppleUSBXHCIPCI::start                        -> ravyn_apple_usb_xhcipci_start_hook
 *   - IODMACommand setSpecification/prepare/complete -> ravyn_apple_usb_{setspec,prepare,complete}_hook
 *   - IOMemoryDescriptor::performOperation          -> ravyn_apple_usb_perfop_hook (real incoherent-IO ops)
 *   - USB kexts' GOT imports of OutputHost64, getPhysicalAddress and the DMA buffer allocator
 * apple_usb_dt.py adds the /arm-io/pcie node that makes AppleVirtualPlatformPCIE match at all; without
 * it none of this code runs. */

#include "apple_usb.hpp"

#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

extern "C" {
bool kpi_IODMACommand_OutputHost64(void *target, uint64_t address, uint64_t length, void *segments,
                                   uint32_t index);
uint64_t kpi_IOMemoryDescriptor_getPhysicalAddress(void *md);
void *kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(void *task, uint32_t options,
                                                                  size_t capacity, size_t alignment,
                                                                  uint32_t address_bits, void *mapper);
ravyn::IOReturn kpi_IOSetProcessorCacheMode(ravyn::task_t task, uintptr_t address, uint64_t length,
                                            uint32_t cache_mode);
extern ravyn::task_t kpi_kernel_task;
uintptr_t kpi_ml_static_ptovirt(uint64_t paddr);
uint64_t kpi_AppleUSBHostDMABufferMemoryDescriptor_getPhysicalSegment(void *md, uint64_t offset,
                                                                      uint64_t *length, uint32_t options);
ravyn::IOReturn kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(void *resolver, void *nub,
                                                                                  uint32_t *vectors,
                                                                                  uint32_t count);
}

namespace ravyn::apple_usb {
namespace {

constexpr uint16_t kVendorRaspberryPi = 0x1de4u;
constexpr uint16_t kDeviceRp1 = 0x0001u;

/* The bridge `ranges` window (apple_usb_dt.py): PCI 0x40000000 + 2 MiB -> RP1 0x1c00200000. */
constexpr uint32_t kPciWindow = 0x40000000u;
constexpr uint32_t kBarSize = 0x100000u;
constexpr uint32_t kFunctions = 2u;

struct ControllerInfo {
    uint64_t phys;
    uint32_t intid; /* RP1 IRQ -> MIP0 SPI 128+n -> GIC INTID */
};
constexpr ControllerInfo kControllers[kFunctions] = {
    {0x1c00200000ULL, 191u}, /* RP1_INT_USBHOST0_0 = 31 */
    {0x1c00300000ULL, 196u}, /* RP1_INT_USBHOST1_0 = 36 */
};

constexpr uint64_t kGicdPhys = 0x107fff9000ULL;
constexpr uint32_t kGicdIspendr = 0x200u;

constexpr uint32_t kDwc3Gsbuscfg0 = 0xC100u;
constexpr uint32_t kDwc3Gsbuscfg1 = 0xC104u;
constexpr uint32_t kDwc3Gctl = 0xC110u;
constexpr uint32_t kDwc3Gsnpsid = 0xC120u;
constexpr uint32_t kUsbCmdInte = 1u << 2;

constexpr uint32_t kIOWriteCombineCache = 4u;
constexpr uint64_t kMaxDramPhys = 0x400000000ULL; /* 16 GiB: above every Pi 5's RAM */
constexpr uint64_t kPhysChunk = 0x4000u;          /* never hand ml_static_ptovirt a range past a 16K page */
constexpr uint32_t kIOMemoryIncoherentIOFlush = 1u;
constexpr uint32_t kIOMemoryMapperNone = 0x800u;

/* MSI_TYPER: bit 31 is required by AppleVirtualPlatformPCIEMSIController::init. The vectors are never
 * allocated because the functions have no MSI capability. */
constexpr uint32_t kMsiTyper = 0x80000000u | (1000u << 16) | 8u;

struct ConfigSpace {
    uint8_t b[256];
};

constexpr void put16(ConfigSpace &c, uint32_t off, uint16_t v) {
    c.b[off] = static_cast<uint8_t>(v);
    c.b[off + 1u] = static_cast<uint8_t>(v >> 8);
}

constexpr ConfigSpace make_config() {
    ConfigSpace c{};
    put16(c, 0x00u, kVendorRaspberryPi);
    put16(c, 0x02u, kDeviceRp1);
    c.b[0x09u] = 0x30u; /* xHCI */
    c.b[0x0Au] = 0x03u; /* USB */
    c.b[0x0Bu] = 0x0Cu; /* serial bus */
    put16(c, 0x2Cu, kVendorRaspberryPi);
    put16(c, 0x2Eu, kDeviceRp1);
    c.b[0x3Du] = 1u;    /* INTA */
    c.b[0x60u] = 0x30u; /* SBRN: USB 3.0 */
    c.b[0x61u] = 0x20u; /* FLADJ default */
    return c;
}

constexpr ConfigSpace make_write_mask() {
    ConfigSpace m{};
    m.b[0x04u] = 0x46u; /* memory space, bus master, parity error response */
    m.b[0x05u] = 0x05u; /* SERR, INTx disable */
    m.b[0x0Cu] = 0xFFu;
    m.b[0x0Du] = 0xFFu;
    m.b[0x12u] = 0xF0u; /* BAR0: 32-bit non-prefetchable memory, 1 MiB */
    m.b[0x13u] = 0xFFu;
    m.b[0x3Cu] = 0xFFu;
    m.b[0x61u] = 0x3Fu;
    return m;
}

constexpr ConfigSpace kWriteMask = make_write_mask();
constinit ConfigSpace g_cfg[kFunctions] = {make_config(), make_config()};

struct Controller {
    MmioRegion mmio;
    uint32_t op_off;
    uint32_t rt_off;
    uint32_t pends;
    bool online;
};
Controller g_hc[kFunctions];
MmioRegion g_gicd;
uint32_t g_init_state; /* 0 idle, 1 running, 2 done */

struct Address {
    uint32_t bus, dev, fn, reg;
};

constexpr Address decode(uint32_t space, uint32_t offset) {
    return {(space >> 16) & 0xFFu, (space >> 11) & 0x1Fu, (space >> 8) & 0x7u,
            ((space >> 16) & 0xF00u) | (offset & 0xFFu)};
}

ConfigSpace *function_at(const Address &a) {
    if (a.bus != 0u || a.fn != 0u || a.dev >= kFunctions) return nullptr;
    return &g_cfg[a.dev];
}

uint32_t cfg_get(const ConfigSpace &c, uint32_t reg, uint32_t width) {
    uint32_t v = 0u;
    for (uint32_t i = 0; i < width; ++i)
        v |= static_cast<uint32_t>(c.b[reg + i]) << (8u * i);
    return v;
}

uint32_t cfg_read(uint32_t space, uint32_t offset, uint32_t width) {
    const Address a = decode(space, offset);
    const ConfigSpace *c = function_at(a);
    if (!c) return width == 4u ? 0xFFFFFFFFu : ((1u << (8u * width)) - 1u);
    if (a.reg + width > sizeof(c->b)) return 0u; /* no extended capabilities */
    return cfg_get(*c, a.reg, width);
}

void cfg_write(uint32_t space, uint32_t offset, uint32_t width, uint32_t value) {
    const Address a = decode(space, offset);
    ConfigSpace *c = function_at(a);
    if (!c || a.reg + width > sizeof(c->b)) return;
    const uint32_t old_cmd = cfg_get(*c, 0x04u, 2u);
    const uint32_t old_bar = cfg_get(*c, 0x10u, 4u);
    for (uint32_t i = 0; i < width; ++i) {
        const uint8_t m = kWriteMask.b[a.reg + i];
        const uint8_t v = static_cast<uint8_t>(value >> (8u * i));
        c->b[a.reg + i] = static_cast<uint8_t>((c->b[a.reg + i] & ~m) | (v & m));
    }
    const uint32_t cmd = cfg_get(*c, 0x04u, 2u);
    const uint32_t bar = cfg_get(*c, 0x10u, 4u);
    if (cmd != old_cmd || (bar != old_bar && bar != 0xFFF00000u)) {
        klog("[RAVYN-AUSB] 00:%02x.0 cmd %#06x bar0 %#010x\n", a.dev, cmd, bar);
    }
}

/* The configurator may assign the BARs in either order, so the controller follows the BAR. */
int controller_of(uint32_t dev) {
    if (dev >= kFunctions) return -1;
    const uint32_t bar = cfg_get(g_cfg[dev], 0x10u, 4u) & 0xFFF00000u;
    if (bar >= kPciWindow && bar < kPciWindow + kFunctions * kBarSize) {
        return static_cast<int>((bar - kPciWindow) / kBarSize);
    }
    return static_cast<int>(dev);
}

uint64_t rd64(const MmioRegion &m, uint32_t off) {
    return static_cast<uint64_t>(m.rd32(off)) | (static_cast<uint64_t>(m.rd32(off + 4u)) << 32);
}

/* Apple's driver does not log xHCI completion codes or controller state, so log the state once a device
 * has had time to enumerate. */
void dump_state(uint32_t c, uint32_t ms) {
    const Controller &hc = g_hc[c];
    const MmioRegion &m = hc.mmio;
    const uint32_t ir0 = hc.rt_off + 0x20u;
    klog("[RAVYN-AUSB] t=%ums xHCI%u cmd %#x sts %#x dcbaap %#llx iman %#x erdp %#llx portsc %#x %#x %#x "
         "pends %u\n",
         ms, c, m.rd32(hc.op_off), m.rd32(hc.op_off + 4u),
         static_cast<unsigned long long>(rd64(m, hc.op_off + 0x30u)), m.rd32(ir0),
         static_cast<unsigned long long>(rd64(m, ir0 + 0x18u)), m.rd32(hc.op_off + 0x400u),
         m.rd32(hc.op_off + 0x410u), m.rd32(hc.op_off + 0x420u), hc.pends);
}

void poll_irqs(void *) {
    /* Phase 1 of the design: the RP1 MSI-X -> MIP0 path is not set up yet, so turn the controller's
     * pending-event state into a GIC SPI by hand. Apple's handler runs in normal interrupt context. */
    static constexpr uint32_t kDumpAt[] = {3000u, 20000u};
    uint32_t ms = 0, next = 0;
    for (;;) {
        for (uint32_t c = 0; c < kFunctions; ++c) {
            Controller &hc = g_hc[c];
            if (!hc.online) continue;
            /* AppleUSBXHCI acknowledges IMAN.IP and leaves USBSTS.EINT set, so key on the interrupter. */
            const uint32_t cmd = hc.mmio.rd32(hc.op_off);
            const uint32_t iman = hc.mmio.rd32(hc.rt_off + 0x20u);
            if ((cmd & kUsbCmdInte) != 0u && (iman & 3u) == 3u && iman != 0xFFFFFFFFu) {
                const uint32_t id = kControllers[c].intid;
                g_gicd.wr32(kGicdIspendr + (id / 32u) * 4u, 1u << (id % 32u));
                ++hc.pends;
            }
        }
        if (next < sizeof(kDumpAt) / sizeof(kDumpAt[0]) && ms >= kDumpAt[next]) {
            for (uint32_t c = 0; c < kFunctions; ++c)
                if (g_hc[c].online) dump_state(c, ms);
            ++next;
        }
        kpi_IOSleep(1u);
        ++ms;
    }
}

void bring_up() {
    MmioRegion rc{};
    if (rc.map(platform::kPcie2RcBase, 0x10000u) &&
        (rc.rd32(platform::kPcieMiscPcieStatus) & 0x30u) == 0x30u) {
        platform::configure_bcm2712_inbound_dma(rc);
    } else {
        klog("[RAVYN-AUSB] PCIe2 link to RP1 is down; controllers cannot DMA\n");
    }

    for (uint32_t c = 0; c < kFunctions; ++c) {
        Controller &hc = g_hc[c];
        if (!hc.mmio.map(kControllers[c].phys, 0x10000u)) continue;
        const uint32_t cap0 = hc.mmio.rd32(0x00u);
        const uint32_t caplen = cap0 & 0xFFu;
        if (caplen < 0x20u || caplen > 0x80u || (cap0 >> 16) == 0u || (cap0 >> 16) == 0xFFFFu) {
            klog("[RAVYN-AUSB] xHCI%u @ %#llx not responding (cap0 %#010x)\n", c,
                 static_cast<unsigned long long>(kControllers[c].phys), cap0);
            continue;
        }
        /* Host mode and the RP1 AXI burst setup that xhci_rp1 uses (rp1.dtsi: axi-pipe-limit 8). The
         * generic AppleUSBXHCIPCI path knows nothing about DWC3 globals. */
        const uint32_t snpsid = hc.mmio.rd32(kDwc3Gsnpsid);
        if ((snpsid >> 16) == 0x5533u || (snpsid >> 16) == 0x3331u) {
            hc.mmio.wr32(kDwc3Gctl, (hc.mmio.rd32(kDwc3Gctl) & ~(3u << 12)) | (1u << 12));
            hc.mmio.wr32(kDwc3Gsbuscfg0, (hc.mmio.rd32(kDwc3Gsbuscfg0) & ~0xFFu) | 0x0Eu);
            hc.mmio.wr32(kDwc3Gsbuscfg1, (hc.mmio.rd32(kDwc3Gsbuscfg1) & ~0xF00u) | (8u << 8));
        }
        hc.op_off = caplen;
        hc.rt_off = hc.mmio.rd32(0x18u) & ~0x1Fu;
        /* Firmware can leave the controller running (seen: USBSTS 0x18, HCH clear, HSE set), and
         * AppleUSBXHCI then fails to halt it. Halt and reset it here, as xhci_rp1 does. */
        const uint32_t sts0 = hc.mmio.rd32(caplen + 0x04u);
        hc.mmio.wr32(caplen, hc.mmio.rd32(caplen) & ~1u);
        for (uint32_t i = 0; i < 20u && (hc.mmio.rd32(caplen + 0x04u) & 1u) == 0u; ++i)
            kpi_IOSleep(1u);
        hc.mmio.wr32(caplen, 1u << 1 /* HCRST */);
        uint32_t ms = 0;
        for (; ms < 500u; ++ms) {
            if ((hc.mmio.rd32(caplen) & (1u << 1)) == 0u && (hc.mmio.rd32(caplen + 0x04u) & (1u << 11)) == 0u)
                break;
            kpi_IOSleep(1u);
        }
        hc.online = true;
        klog("[RAVYN-AUSB] xHCI%u @ %#llx DWC3 %#010x xHCI %#06x -> INTID %u (polled); USBSTS %#x -> "
             "%#x after reset (%u ms)\n",
             c, static_cast<unsigned long long>(kControllers[c].phys), snpsid, cap0 >> 16,
             kControllers[c].intid, sts0, hc.mmio.rd32(caplen + 0x04u), ms);
    }

    if (!g_gicd.map(kGicdPhys, 0x1000u)) {
        klog("[RAVYN-AUSB] cannot map GICD; no USB interrupts\n");
        return;
    }
    kpi_IOCreateThread(poll_irqs, nullptr);
}

/* Cache maintenance to the point of coherency over [va, va + len): DC CIVAC (clean+invalidate) or DC CVAC
 * (clean). The kernel's own routines are no-ops on this coherent-platform kernel. */
void dcache_maintain(uintptr_t va, uint64_t len, bool invalidate) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t line = 4ULL << ((ctr >> 16) & 0xFu);
    __asm__ volatile("dsb sy" ::: "memory");
    for (uintptr_t p = va & ~(line - 1u); p < va + len; p += line) {
        if (invalidate)
            __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
        else
            __asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void dcache_clean_invalidate(uintptr_t va, uint64_t len) {
    dcache_maintain(va, len, true);
}

/* The same for a physical range, through the physical aperture. The aperture is only guaranteed
 * contiguous within a page, so translate one 16K chunk at a time. Anything outside DRAM is skipped. */
void dcache_maintain_phys(uint64_t pa, uint64_t len, bool invalidate) {
    if (pa >= kMaxDramPhys || len > kMaxDramPhys - pa) return;
    while (len != 0u) {
        uint64_t n = kPhysChunk - (pa & (kPhysChunk - 1u));
        if (n > len) n = len;
        dcache_maintain(kpi_ml_static_ptovirt(pa), n, invalidate);
        pa += n;
        len -= n;
    }
}

/* Rings, contexts, DCBAA and scratchpads come from this allocator and are touched by the CPU and the
 * controller with no cache maintenance in between, which only works on a coherent bus. BCM2712 PCIe is
 * not coherent, so remap them write-combine (Normal non-cacheable). The allocator hands out whole,
 * page-aligned kernel_map pages (it always passes a physical mask). */
void make_uncached(void *md, size_t capacity) {
    void *va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(static_cast<IOBufferMemoryDescriptor *>(md));
    const uintptr_t addr = reinterpret_cast<uintptr_t>(va);
    const uint64_t len =
        (static_cast<uint64_t>(capacity) + kHostPageSize - 1u) & ~(static_cast<uint64_t>(kHostPageSize) - 1u);
    if (!va || (addr & (kHostPageSize - 1u)) != 0u || len == 0u) {
        klog("[RAVYN-AUSB] DMA buffer %p (%#llx B) not page-granular; left cacheable\n", va,
             static_cast<unsigned long long>(capacity));
        return;
    }
    /* The allocator zero-filled this buffer through a cacheable mapping. Those dirty lines must reach RAM
     * now: left in L2/L3 they are evicted later, on top of whatever the driver and the controller wrote
     * since through the write-combine mapping (seen: DCBAA, contexts, scratchpad and TD pool turning to
     * zeros under a running controller). IOFlushProcessorCache and flush_dcache are no-ops on this
     * coherent-platform kernel, so clean+invalidate by VA here; the caches are physically tagged, so
     * that covers the physical-aperture alias too. Again after the remap, for lines fetched meanwhile. */
    dcache_clean_invalidate(addr, len);
    const IOReturn ret = kpi_IOSetProcessorCacheMode(kpi_kernel_task, addr, len, kIOWriteCombineCache);
    dcache_clean_invalidate(addr, len);
    if (ret != kIOReturnSuccess) {
        klog("[RAVYN-AUSB] DMA buffer %p pa %#llx +%#llx -> write-combine: %#x\n", va,
             static_cast<unsigned long long>(kpi_IOMemoryDescriptor_getPhysicalAddress(md)),
             static_cast<unsigned long long>(len), static_cast<uint32_t>(ret));
    }
}

} // namespace

bool selected() noexcept {
    char value[16] = {};
    if (!kpi_PE_parse_boot_argn("malum_usb", value, sizeof(value))) return false;
    const char want[] = "apple";
    for (size_t i = 0; i < sizeof(want); ++i) {
        if (value[i] != want[i]) return false;
    }
    return true;
}

} // namespace ravyn::apple_usb

using namespace ravyn;
using namespace ravyn::apple_usb;

/* Referenced only by address: the DT points the GIC's reg[2] and the bridge's ECAM reg at this page. */
extern "C" __attribute__((section(".rodata.malum_msi_frame"), aligned(4096), used))
const uint32_t ravyn_apple_usb_msi_frame[1024] = {0u, 0u, kMsiTyper};

#define MALUM_HOOK __attribute__((section(".text.malum_hooks"), used))

/* AppleVirtualPlatformPCIE::configRead{32,16,8} and configWrite{32,16,8}
 * (this, IOPCIAddressSpace, UInt8 offset[, value]). Narrow results are returned zero-extended to 32 bits. */
extern "C" MALUM_HOOK uint32_t ravyn_apple_usb_cfg_read32(void *, uint32_t space, uint32_t offset) {
    return cfg_read(space, offset & 0xFCu, 4u);
}
extern "C" MALUM_HOOK uint32_t ravyn_apple_usb_cfg_read16(void *, uint32_t space, uint32_t offset) {
    return cfg_read(space, offset & 0xFEu, 2u);
}
extern "C" MALUM_HOOK uint32_t ravyn_apple_usb_cfg_read8(void *, uint32_t space, uint32_t offset) {
    return cfg_read(space, offset & 0xFFu, 1u);
}
extern "C" MALUM_HOOK void ravyn_apple_usb_cfg_write32(void *, uint32_t space, uint32_t offset, uint32_t v) {
    cfg_write(space, offset & 0xFCu, 4u, v);
}
extern "C" MALUM_HOOK void ravyn_apple_usb_cfg_write16(void *, uint32_t space, uint32_t offset, uint32_t v) {
    cfg_write(space, offset & 0xFEu, 2u, v & 0xFFFFu);
}
extern "C" MALUM_HOOK void ravyn_apple_usb_cfg_write8(void *, uint32_t space, uint32_t offset, uint32_t v) {
    cfg_write(space, offset & 0xFFu, 1u, v & 0xFFu);
}

/* IOPCIBridge::resolveLegacyInterrupts calls resolvePCIInterrupt(provider, deviceNum, pin, &irq). */
extern "C" MALUM_HOOK IOReturn ravyn_apple_usb_resolve_irq(void *, void *, uint32_t device, uint32_t pin,
                                                           uint32_t *irq) {
    if (!irq) return kIOReturnBadArgument;
    const int c = pin == 0u ? controller_of(device) : -1;
    if (c < 0) return kIOReturnUnsupported;
    *irq = kControllers[c].intid;
    klog("[RAVYN-AUSB] 00:%02x.0 INTA -> xHCI%d INTID %u\n", device, c, *irq);
    return kIOReturnSuccess;
}

/* Runs at the top of every AppleUSBXHCIPCI::start, before Apple resets the controller. */
/* AppleUSBXHCIPCI::start only walks the nub's existing IOInterruptSpecifiers; nothing on this platform
 * fills them for a legacy INTx device (IOPCIBridge's ResolvePCIInterrupt platform call never reaches the
 * vma2 resolver here). Publish them the way the resolver would. setDeviceInterrupts ignores `this`
 * (apple_usb_patches.check_pcidevice_layout pins that, and IOPCIDevice::space at +168). */
static void publish_legacy_interrupt(void *nub) {
    if (!nub) return;
    const uint32_t space =
        *reinterpret_cast<const volatile uint32_t *>(static_cast<const uint8_t *>(nub) + 168);
    const uint32_t device = (space >> 11) & 0x1fu;
    const int c = controller_of(device);
    if (c < 0) {
        klog("[RAVYN-AUSB] 00:%02x.0 has no controller behind its BAR\n", device);
        return;
    }
    uint32_t vector = kControllers[c].intid;
    const IOReturn r =
        kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(nullptr, nub, &vector, 1u);
    klog("[RAVYN-AUSB] 00:%02x.0 INTA -> xHCI%d INTID %u: %#x\n", device, c, vector, r);
}

extern "C" MALUM_HOOK void ravyn_apple_usb_prestart(void *, void *provider) {
    if (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) != 2u) {
        uint32_t idle = 0u;
        if (__atomic_compare_exchange_n(&g_init_state, &idle, 1u, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            klog("[RAVYN-AUSB] Apple USB stack on RP1 (msi frame %p)\n",
                 static_cast<const void *>(ravyn_apple_usb_msi_frame));
            bring_up();
            __atomic_store_n(&g_init_state, 2u, __ATOMIC_RELEASE);
        } else {
            while (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) != 2u)
                kpi_IOSleep(1u);
        }
    }
    publish_legacy_interrupt(provider);
}

/* RP1 masters reach host RAM only through the RC_BAR4 window at bus 0x10_0000_0000.
 * This runs for every segment prepare() generates. IODMACommand's own synchronize goes through cache
 * routines that are no-ops on this coherent-platform kernel, so clean+invalidate the segment here, through
 * the physical aperture, before the controller sees it. */
extern "C" MALUM_HOOK bool ravyn_apple_usb_output_host64(void *target, uint64_t address, uint64_t length,
                                                         void *segments, uint32_t index) {
    dcache_maintain_phys(address & ~platform::kRp1DmaWindowBase, length, true);
    return kpi_IODMACommand_OutputHost64(target, address | platform::kRp1DmaWindowBase, length, segments,
                                         index);
}

/* IOMemoryDescriptor::performOperation for kIOMemoryIncoherentIOFlush (1) and kIOMemoryIncoherentIOStore
 * (2), reached from ravyn_apple_usb_perfop_hook. This kernel implements both as a bare `dsb sy`, so
 * IODMACommand's kNonCoherent prepare (store) and complete (flush) never touched the caches, and nothing
 * invalidated an IN buffer after the device wrote it. Do what xnu does on a non-coherent platform: walk the
 * CPU-physical segments and clean (store) or clean+invalidate (flush) each one. */
extern "C" MALUM_HOOK IOReturn ravyn_apple_usb_incoherent_io(void *md, uint32_t op, uint64_t offset,
                                                             uint64_t length) {
    using GetLength = uint64_t (*)(void *);
    using GetSegment = uint64_t (*)(void *, uint64_t, uint64_t *, uint32_t);
    void *const *vt = *static_cast<void *const *const *>(md);
    const uint64_t total = reinterpret_cast<GetLength>(vt[kpi::kSlotMdGetLength])(md);
    const auto get_segment = reinterpret_cast<GetSegment>(vt[kpi::kSlotMdGetPhysicalSegment]);
    if (offset >= total) return kIOReturnSuccess;
    if (length > total - offset) length = total - offset;
    const bool invalidate = op == kIOMemoryIncoherentIOFlush;
    while (length != 0u) {
        uint64_t seg = 0u;
        const uint64_t pa = get_segment(md, offset, &seg, kIOMemoryMapperNone);
        if (pa == 0u || seg == 0u) break;
        if (seg > length) seg = length;
        dcache_maintain_phys(pa, seg, invalidate);
        offset += seg;
        length -= seg;
    }
    return kIOReturnSuccess;
}

extern "C" MALUM_HOOK uint64_t ravyn_apple_usb_get_physical_address(void *md) {
    const uint64_t pa = kpi_IOMemoryDescriptor_getPhysicalAddress(md);
    return pa != 0u ? (pa | platform::kRp1DmaWindowBase) : 0u;
}

extern "C" MALUM_HOOK void *ravyn_apple_usb_dma_buffer(void *task, uint32_t options, size_t capacity,
                                                       size_t alignment, uint32_t address_bits,
                                                       void *mapper) {
    void *md = kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(task, options, capacity, alignment,
                                                                           address_bits, mapper);
    if (md && task == kpi_kernel_task) make_uncached(md, capacity);
    return md;
}

/* Entry-point hooks. The build patches the first instruction of each target into `b <hook>` after checking
 * that it is the expected word; each hook ends by running that word (or skipping it when it is a
 * bti/pacibsp hint, a no-op on Cortex-A76) and branching to target+4.
 *
 * IODMACommand layout (checked by the build): fOutSeg at +80, fMappingOptions at +100. A command whose
 * segment function is our OutputHost64 wrapper is a USB DMA command: force kNonCoherent (2) so prepare()
 * cleans and complete() cleans+invalidates the buffer, and force those flags on in case the caller
 * passed false. */
__asm__(
    ".pushsection .text.malum_hooks,\"ax\"\n"
    ".p2align 2\n"
    ".globl ravyn_apple_usb_setspec_hook\n"
    "ravyn_apple_usb_setspec_hook:\n"
    "  adrp x16, ravyn_apple_usb_output_host64\n"
    "  add  x16, x16, :lo12:ravyn_apple_usb_output_host64\n"
    "  cmp  x1, x16\n"
    "  b.ne 1f\n"
    "  and  w3, w3, #0xfffffff0\n"
    "  orr  w3, w3, #2\n"
    "1:\n"
    "  b    kpi_IODMACommand_setSpecification + 4\n"
    "\n"
    ".globl ravyn_apple_usb_prepare_hook\n"
    "ravyn_apple_usb_prepare_hook:\n"
    "  ldr  x16, [x0, #80]\n"
    "  adrp x17, ravyn_apple_usb_output_host64\n"
    "  add  x17, x17, :lo12:ravyn_apple_usb_output_host64\n"
    "  cmp  x16, x17\n"
    "  b.ne 1f\n"
    "  mov  w3, #1\n"
    "1:\n"
    "  b    kpi_IODMACommand_prepare + 4\n"
    "\n"
    ".globl ravyn_apple_usb_complete_hook\n"
    "ravyn_apple_usb_complete_hook:\n"
    "  ldr  x16, [x0, #80]\n"
    "  adrp x17, ravyn_apple_usb_output_host64\n"
    "  add  x17, x17, :lo12:ravyn_apple_usb_output_host64\n"
    "  cmp  x16, x17\n"
    "  b.ne 1f\n"
    "  mov  w1, #1\n"
    "1:\n"
    "  ldr  w8, [x0, #104]\n"
    "  b    kpi_IODMACommand_complete + 4\n"
    "\n"
    /* IOMemoryDescriptor::performOperation(options, offset, length): ops 1 and 2 go to the C routine above,
     * everything else to the original past its pacibsp. */
    ".globl ravyn_apple_usb_perfop_hook\n"
    "ravyn_apple_usb_perfop_hook:\n"
    "  sub  w16, w1, #1\n"
    "  cmp  w16, #1\n"
    "  b.ls ravyn_apple_usb_incoherent_io\n"
    "  b    kpi_IOMemoryDescriptor_performOperation + 4\n"
    "\n"
    ".globl ravyn_apple_usb_xhcipci_start_hook\n"
    "ravyn_apple_usb_xhcipci_start_hook:\n"
    "  stp  x29, x30, [sp, #-32]!\n"
    "  mov  x29, sp\n"
    "  stp  x0, x1, [sp, #16]\n"
    "  bl   ravyn_apple_usb_prestart\n"
    "  ldp  x0, x1, [sp, #16]\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  b    kpi_AppleUSBXHCIPCI_start + 4\n"
    "\n"
    /* AppleUSBHostDMABufferMemoryDescriptor::getPhysicalSegment(offset, *len, options). Without a mapper it
         * returns the CPU physical address; plain lookups (options without kIOMemoryMapperNone 0x800 or
         * _kIOMemorySourceSegment 0x2000) feed TRB pointers, so move RAM addresses into the RP1 DMA window.
         * performOperation's cache maintenance passes those bits and must keep the real address. */
    ".globl ravyn_apple_usb_dmabuf_segment_hook\n"
    "ravyn_apple_usb_dmabuf_segment_hook:\n"
    "  stp  x29, x30, [sp, #-32]!\n"
    "  mov  x29, sp\n"
    "  str  w3, [sp, #16]\n"
    "  bl   kpi_AppleUSBHostDMABufferMemoryDescriptor_getPhysicalSegment + 4\n"
    "  ldr  w3, [sp, #16]\n"
    "  tbnz w3, #11, 1f\n"
    "  tbnz w3, #13, 1f\n"
    "  cbz  x0, 1f\n"
    "  lsr  x9, x0, #36\n"
    "  cbnz x9, 1f\n"
    "  orr  x0, x0, #0x1000000000\n"
    "1:\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  ret\n"
    ".popsection\n");
