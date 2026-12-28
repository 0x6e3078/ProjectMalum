/* Apple's own USB stack on the RP1 xHCI controllers: the kext side of docs/APPLE-USB-STACK.md.
 *
 * build_malum_kext.py --apple-usb redirects these kernelcache sites here:
 *   - AppleVirtualPlatformPCIE config accessors   -> malum_apple_usb_cfg_*      (emulated config space)
 *   - ...InterruptResolver::resolvePCIInterrupt     -> malum_apple_usb_resolve_irq
 *   - AppleUSBXHCIPCI::start                        -> malum_apple_usb_xhcipci_start_hook
 *   - IODMACommand setSpecification/prepare/complete -> malum_apple_usb_{setspec,prepare,complete}_hook
 *   - IOMemoryDescriptor::performOperation          -> malum_apple_usb_perfop_hook (real incoherent-IO ops)
 *   - USB kexts' GOT imports of OutputHost64, getPhysicalAddress and the DMA buffer allocator
 * apple_usb_dt.py adds the /arm-io/pcie node that makes AppleVirtualPlatformPCIE match at all; without
 * it none of this code runs.
 *
 * Interrupts (phase 2), the bounded controller handoff, fail-closed start and DMA-buffer handling follow
 * Pectin PR #19 (github.com/Cosmo/pectin, 0fdb947) by Cosmo, which adapted this file for Pectin; MIT.
 * Level-triggered MSI-X with the IACK after the event rings (malum_usb_level) is from Pectin 4133f41. */

#include "apple_usb.hpp"

#include "apple_usb_bridge.hpp"
#include "boot_device.hpp"
#include "malum_platform.hpp"
#include "rp1_endpoint.hpp"
#include "rp1_msi.hpp"
#include "vma2_kpi.hpp"
#include "xhci_handoff.hpp"

extern "C" {
bool kpi_IODMACommand_OutputHost64(void *target, uint64_t address, uint64_t length, void *segments,
                                   uint32_t index);
uint64_t kpi_IOMemoryDescriptor_getPhysicalAddress(void *md);
void *kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(void *task, uint32_t options,
                                                                  size_t capacity, size_t alignment,
                                                                  uint32_t address_bits, void *mapper);
malum::IOReturn kpi_IOSetProcessorCacheMode(malum::task_t task, uintptr_t address, uint64_t length,
                                            uint32_t cache_mode);
extern malum::task_t kpi_kernel_task;
uintptr_t kpi_ml_static_ptovirt(uint64_t paddr);
uint64_t kpi_AppleUSBHostDMABufferMemoryDescriptor_getPhysicalSegment(void *md, uint64_t offset,
                                                                      uint64_t *length, uint32_t options);
malum::IOReturn kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(void *resolver, void *nub,
                                                                                  uint32_t *vectors,
                                                                                  uint32_t count);
}

namespace malum::apple_usb {
namespace {

struct ControllerInfo {
    uint64_t phys;
    unsigned line; /* RP1 IRQ of event ring 0; MIP0 vector `line` -> GIC INTID 160 + line */
    constexpr uint32_t intid() const noexcept { return rp1::msi::intid(line); }
};
constexpr ControllerInfo kControllers[kFunctions] = {
    {0x1c00200000ULL, rp1::msi::usb0}, /* INTID 191 */
    {0x1c00300000ULL, rp1::msi::usb1}, /* INTID 196 */
};
constexpr uint64_t kRp1ControllerOffset = 0x200000u;

constexpr uint64_t kGicdPhys = 0x107fff9000ULL;
constexpr uint32_t kGicdIspendr = 0x200u;
constexpr uint32_t kUsbCmdInte = 1u << 2;
constexpr uint32_t kHccParams1Ac64 = 1u;
constexpr uint32_t kMaxRuntimeOffset = 0xffdcu; /* interrupter 0 must fit the 64 KiB mapping */

/* With MSI-X, a pending interrupter seen on this many consecutive watchdog samples is kicked by hand. */
constexpr uint32_t kMsiWatchdogMs = 50u;

constexpr uint32_t kIOWriteCombineCache = 4u;
constexpr uint64_t kMaxDramPhys = 0x400000000ULL; /* 16 GiB: above every Pi 5's RAM */
constexpr uint64_t kPhysChunk = 0x4000u;          /* never hand ml_static_ptovirt a range past a 16K page */
constexpr uint32_t kIOMemoryIncoherentIOFlush = 1u;
constexpr uint32_t kIOMemoryMapperNone = 0x800u;

/* MSI_TYPER: bit 31 is required by AppleVirtualPlatformPCIEMSIController::init. The vectors are never
 * allocated because the functions have no MSI capability. */
constexpr uint32_t kMsiTyper = 0x80000000u | (1000u << 16) | 8u;

constinit Bridge g_bridge;

struct Controller {
    MmioRegion mmio;
    uint32_t op_off;
    uint32_t rt_off;
    uint32_t pends;
    uint32_t interrupters;
    void *owner; /* the AppleUSBXHCIPCI started on it */
    bool online;
    bool msi;
    bool level; /* RP1 waits for its IACK between messages */
};
constinit Controller g_hc[kFunctions]{};
MmioRegion g_gicd;

enum InitState : uint32_t { kIdle, kStarting, kReady, kFailed };
uint32_t g_init_state;

enum class Mode { off, msi, poll };

Mode parse_mode() noexcept {
    char value[16] = {};
    if (!kpi_PE_parse_boot_argn("malum_usb", value, sizeof(value) - 1)) return Mode::off;
    const auto is = [&value](const char *want) {
        size_t i = 0;
        for (; want[i]; ++i)
            if (value[i] != want[i]) return false;
        return value[i] == '\0';
    };
    if (is("apple")) return Mode::msi;
    if (is("apple-poll")) return Mode::poll;
    return Mode::off;
}

/* Boot-arg malum_usb_level=0 goes back to edge messages. */
bool level_messages() noexcept {
    uint32_t v = 1u;
    return !kpi_PE_parse_boot_argn("malum_usb_level", &v, sizeof(v)) || v != 0u;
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
    klog("[MALUM-AUSB] t=%ums xHCI%u cmd %#x sts %#x dcbaap %#llx iman %#x erdp %#llx portsc %#x %#x %#x "
         "%s %u\n",
         ms, c, m.rd32(hc.op_off), m.rd32(hc.op_off + 4u),
         static_cast<unsigned long long>(rd64(m, hc.op_off + 0x30u)), m.rd32(ir0),
         static_cast<unsigned long long>(rd64(m, ir0 + 0x18u)), m.rd32(hc.op_off + 0x400u),
         m.rd32(hc.op_off + 0x410u), m.rd32(hc.op_off + 0x420u), hc.msi ? "msi-rescues" : "pends", hc.pends);
}

/* AppleUSBXHCI acknowledges IMAN.IP and leaves USBSTS.EINT set, so key on the interrupter. */
bool interrupter_pending(const Controller &hc) noexcept {
    const uint32_t cmd = hc.mmio.rd32(hc.op_off);
    const uint32_t iman = hc.mmio.rd32(hc.rt_off + 0x20u);
    return (cmd & kUsbCmdInte) != 0u && (iman & 3u) == 3u && iman != 0xFFFFFFFFu;
}

void set_pending(uint32_t c) noexcept {
    const uint32_t id = kControllers[c].intid();
    g_gicd.wr32(kGicdIspendr + (id / 32u) * 4u, 1u << (id % 32u));
}

/* Polled controllers (phase 1, malum_usb=apple-poll, or MSI-X unavailable): turn the pending-event state
 * into a GIC SPI by hand every 1 ms; Apple's handler then runs in normal interrupt context.
 * MSI-X controllers: a safety net only. An interrupter still pending after two samples kMsiWatchdogMs
 * apart lost its message; kick it once and count it, so a broken route degrades to slow USB with a log
 * line instead of dead USB. */
void watchdog(void *) {
    static constexpr uint32_t kDumpAt[] = {3000u, 20000u};
    bool polled = false;
    for (uint32_t c = 0; c < kFunctions; ++c)
        polled = polled || (g_hc[c].online && !g_hc[c].msi);
    const uint32_t step = polled ? 1u : kMsiWatchdogMs;
    bool stale[kFunctions] = {};
    uint32_t ms = 0, next = 0;
    for (;;) {
        for (uint32_t c = 0; c < kFunctions; ++c) {
            Controller &hc = g_hc[c];
            if (!hc.online) continue;
            const bool pending = interrupter_pending(hc);
            if (!hc.msi) {
                if (pending) {
                    set_pending(c);
                    ++hc.pends;
                }
                continue;
            }
            if ((ms % kMsiWatchdogMs) != 0u) continue;
            if (pending && stale[c]) {
                set_pending(c);
                if (hc.pends++ == 0u)
                    klog("[MALUM-AUSB] xHCI%u: MSI-X did not deliver a pending event; kicking INTID %u\n", c,
                         kControllers[c].intid());
            }
            stale[c] = pending;
        }
        if (next < sizeof(kDumpAt) / sizeof(kDumpAt[0]) && ms >= kDumpAt[next]) {
            for (uint32_t c = 0; c < kFunctions; ++c)
                if (g_hc[c].online) dump_state(c, ms);
            ++next;
        }
        kpi_IOSleep(step);
        ms += step;
    }
}

bool bring_up(Mode mode) {
    const rp1::Endpoint ep = rp1::acquire();
    if (!ep.base) {
        klog("[MALUM-AUSB] PCIe2 link to RP1 is down; controllers cannot DMA\n");
        return false;
    }
    if (ep.base + kRp1ControllerOffset != kControllers[0].phys) {
        klog("[MALUM-AUSB] RP1 window at %#llx, not where the bridge maps the controllers\n",
             static_cast<unsigned long long>(ep.base));
        return false;
    }

    unsigned msi_mask = 0;
    if (mode == Mode::msi) {
        msi_mask = bootdev::usb_interrupts();
        if (!msi_mask) {
            klog("[MALUM-AUSB] firmware FDT does not show the RP1 USB MSI-X wiring; polling\n");
        } else if (!rp1::msi::prepare(ep.base)) {
            klog("[MALUM-AUSB] RP1 MSI-X setup refused; polling\n");
            msi_mask = 0;
        }
    }

    const bool level = level_messages();
    bool any = false;
    for (uint32_t c = 0; c < kFunctions; ++c) {
        Controller &hc = g_hc[c];
        if (!hc.mmio.map(kControllers[c].phys, 0x10000u)) continue;
        const uint32_t cap0 = hc.mmio.rd32(0x00u);
        const auto caps = xhci::host::probe(hc.mmio);
        if (!caps.valid() || caps.runtime > kMaxRuntimeOffset || !(hc.mmio.rd32(0x10u) & kHccParams1Ac64)) {
            klog("[MALUM-AUSB] xHCI%u @ %#llx not usable (cap0 %#010x); left to nobody\n", c,
                 static_cast<unsigned long long>(kControllers[c].phys), cap0);
            continue;
        }
        hc.op_off = caps.operational;
        hc.rt_off = caps.runtime;
        const uint32_t sts0 = hc.mmio.rd32(hc.op_off + 0x04u);
        xhci::host::Controller<MmioRegion, void (*)(unsigned int)> handoff{hc.mmio, caps, kpi_IODelay};
        if (!handoff.prepareHandoff()) {
            klog("[MALUM-AUSB] xHCI%u: firmware handoff failed (USBCMD %#x USBSTS %#x); "
                 "Apple's driver will not start on it\n",
                 c, hc.mmio.rd32(hc.op_off), hc.mmio.rd32(hc.op_off + 0x04u));
            continue;
        }
        hc.msi =
            (msi_mask & (1u << c)) != 0u && caps.interrupters && caps.interrupters <= rp1::msi::usbLines &&
            rp1::msi::route(kControllers[c].line, kControllers[c].line,
                            level ? rp1::msi::Trigger::level : rp1::msi::Trigger::edge, caps.interrupters);
        hc.level = hc.msi && level;
        hc.interrupters = caps.interrupters;
        hc.online = true;
        any = true;
        klog("[MALUM-AUSB] xHCI%u @ %#llx DWC3 %#010x xHCI %#06x, %u interrupters -> INTID %u (%s); "
             "USBSTS %#x -> %#x after reset\n",
             c, static_cast<unsigned long long>(kControllers[c].phys), caps.synopsys, caps.version,
             caps.interrupters, kControllers[c].intid(),
             hc.level ? "MSI-X level"
             : hc.msi ? "MSI-X edge"
                      : "polled",
             sts0, hc.mmio.rd32(hc.op_off + 0x04u));
    }
    if (!any) return false;

    if (!g_gicd.map(kGicdPhys, 0x1000u)) {
        klog("[MALUM-AUSB] cannot map GICD; no polled interrupts or MSI-X safety net\n");
    } else {
        kpi_IOCreateThread(watchdog, nullptr);
    }
    return true;
}

/* AppleUSBXHCIPCI::start only walks the nub's existing IOInterruptSpecifiers; nothing on this platform
 * fills them for a legacy INTx device (IOPCIBridge's ResolvePCIInterrupt platform call never reaches the
 * vma2 resolver here). Publish them the way the resolver would. setDeviceInterrupts ignores `this`
 * (apple_usb_patches.check_pcidevice_layout pins that). The resolver publishes a level-triggered
 * specifier, which is right for the polled path; an MSI-X controller keeps the resolver's GIC reference
 * but gets an edge specifier {intid, 0}, since MIP0 signals one edge per message (Pectin PR #19). */
bool publish_interrupt(void *nub, uint32_t device, uint32_t c) {
    uint32_t vector = kControllers[c].intid();
    const IOReturn r =
        kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(nullptr, nub, &vector, 1u);
    bool ok = r == kIOReturnSuccess;
    if (ok && g_hc[c].msi) {
        const uint32_t specifier[] = {vector, 0u};
        auto *data = reinterpret_cast<OSObject *>(kpi_OSData_withBytes(specifier, sizeof(specifier)));
        OSObject *array = data ? kpi_OSArray_withCapacity(1u) : nullptr;
        ok = array && kpi_OSArray_setObject(array, data) &&
             kpi_IORegistryEntry_setPropObj(nub, "IOInterruptSpecifiers", array);
        if (array) kpi_OSObject_release(array);
        if (data) kpi_OSObject_release(data);
    }
    klog("[MALUM-AUSB] 00:%02x.0 INTA -> xHCI%u INTID %u (%s): %#x%s\n", device, c, vector,
         g_hc[c].msi ? "edge" : "level", static_cast<uint32_t>(r), ok ? "" : " FAILED");
    return ok;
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
 * page-aligned kernel_map pages (it always passes a physical mask). Returns false if the buffer could not
 * be made safe; the caller then refuses it rather than let the controller corrupt it later. */
bool make_uncached(void *md, size_t capacity) {
    void *va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(static_cast<IOBufferMemoryDescriptor *>(md));
    const uintptr_t addr = reinterpret_cast<uintptr_t>(va);
    constexpr size_t mask = kHostPageSize - 1u;
    if (!va || (addr & mask) != 0u || capacity == 0u || capacity > SIZE_MAX - mask) {
        klog("[MALUM-AUSB] DMA buffer %p (%#llx B) not page-granular\n", va,
             static_cast<unsigned long long>(capacity));
        return false;
    }
    const uint64_t len = (capacity + mask) & ~mask;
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
        klog("[MALUM-AUSB] DMA buffer %p pa %#llx +%#llx -> write-combine: %#x\n", va,
             static_cast<unsigned long long>(kpi_IOMemoryDescriptor_getPhysicalAddress(md)),
             static_cast<unsigned long long>(len), static_cast<uint32_t>(ret));
        return false;
    }
    return true;
}

} // namespace

bool selected() noexcept {
    return parse_mode() != Mode::off;
}

uint64_t lost_interrupts(unsigned c) noexcept {
    return c < kFunctions && g_hc[c].online && g_hc[c].msi ? g_hc[c].pends : ~0ULL;
}

} // namespace malum::apple_usb

using namespace malum;
using namespace malum::apple_usb;

/* Referenced only by address: the DT points the GIC's reg[2] and the bridge's ECAM reg at this page. */
extern "C" __attribute__((section(".rodata.malum_msi_frame"), aligned(4096), used))
const uint32_t malum_apple_usb_msi_frame[1024] = {0u, 0u, kMsiTyper};

#define MALUM_HOOK __attribute__((section(".text.malum_hooks"), used))

/* AppleVirtualPlatformPCIE::configWrite* logs the configurator's command and BAR changes. */
static void cfg_write(uint32_t space, uint32_t offset, uint32_t width, uint32_t value) {
    const auto a = Bridge::decode(space, offset);
    const uint32_t cmd0 = g_bridge.read(space, 0x04u, 2u), bar0 = g_bridge.read(space, 0x10u, 4u);
    g_bridge.write(space, offset, width, value);
    const uint32_t cmd = g_bridge.read(space, 0x04u, 2u), bar = g_bridge.read(space, 0x10u, 4u);
    if (a.bus == 0u && a.fn == 0u && a.dev < kFunctions &&
        (cmd != cmd0 || (bar != bar0 && bar != 0xFFF00000u)))
        klog("[MALUM-AUSB] 00:%02x.0 cmd %#06x bar0 %#010x\n", a.dev, cmd, bar);
}

/* AppleVirtualPlatformPCIE::configRead{32,16,8} and configWrite{32,16,8}
 * (this, IOPCIAddressSpace, UInt8 offset[, value]). Narrow results are returned zero-extended to 32 bits. */
extern "C" MALUM_HOOK uint32_t malum_apple_usb_cfg_read32(void *, uint32_t space, uint32_t offset) {
    return g_bridge.read(space, offset & 0xFCu, 4u);
}
extern "C" MALUM_HOOK uint32_t malum_apple_usb_cfg_read16(void *, uint32_t space, uint32_t offset) {
    return g_bridge.read(space, offset & 0xFEu, 2u);
}
extern "C" MALUM_HOOK uint32_t malum_apple_usb_cfg_read8(void *, uint32_t space, uint32_t offset) {
    return g_bridge.read(space, offset & 0xFFu, 1u);
}
extern "C" MALUM_HOOK void malum_apple_usb_cfg_write32(void *, uint32_t space, uint32_t offset, uint32_t v) {
    cfg_write(space, offset & 0xFCu, 4u, v);
}
extern "C" MALUM_HOOK void malum_apple_usb_cfg_write16(void *, uint32_t space, uint32_t offset, uint32_t v) {
    cfg_write(space, offset & 0xFEu, 2u, v & 0xFFFFu);
}
extern "C" MALUM_HOOK void malum_apple_usb_cfg_write8(void *, uint32_t space, uint32_t offset, uint32_t v) {
    cfg_write(space, offset & 0xFFu, 1u, v & 0xFFu);
}

/* IOPCIBridge::resolveLegacyInterrupts calls resolvePCIInterrupt(provider, deviceNum, pin, &irq). */
extern "C" MALUM_HOOK IOReturn malum_apple_usb_resolve_irq(void *, void *, uint32_t device, uint32_t pin,
                                                           uint32_t *irq) {
    if (!irq) return kIOReturnBadArgument;
    const int c = pin == 0u ? g_bridge.controller(device) : -1;
    if (c < 0) return kIOReturnUnsupported;
    *irq = kControllers[c].intid();
    klog("[MALUM-AUSB] 00:%02x.0 INTA -> xHCI%d INTID %u\n", device, c, *irq);
    return kIOReturnSuccess;
}

/* Runs at the top of every AppleUSBXHCIPCI::start, before Apple resets the controller. The first caller
 * does the one-time setup while any concurrent caller waits. Returning false makes start fail, so Apple's
 * driver never touches a controller that did not come back from the firmware handoff (Pectin PR #19). */
extern "C" MALUM_HOOK bool malum_apple_usb_prestart(void *self, void *provider) {
    if (!provider) return false;
    /* IOPCIDevice::space; apple_usb_patches.check_pcidevice_layout pins the +168 offset. */
    const uint32_t space =
        *reinterpret_cast<const volatile uint32_t *>(static_cast<const uint8_t *>(provider) + 168);
    const auto addr = Bridge::decode(space, 0);
    const int c = g_bridge.controller(addr.dev);
    if (addr.bus || addr.fn || c < 0) {
        klog("[MALUM-AUSB] 00:%02x.%u has no controller behind its BAR\n", addr.dev, addr.fn);
        return false;
    }
    uint32_t expected = kIdle;
    if (__atomic_compare_exchange_n(&g_init_state, &expected, kStarting, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        const Mode mode = parse_mode();
        klog("[MALUM-AUSB] Apple USB stack on RP1, %s interrupts (msi frame %p)\n",
             mode == Mode::poll ? "polled" : "MSI-X", static_cast<const void *>(malum_apple_usb_msi_frame));
        const bool ok = mode != Mode::off && bring_up(mode);
        __atomic_store_n(&g_init_state, ok ? kReady : kFailed, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) == kStarting)
            kpi_IOSleep(1u);
    }
    if (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) != kReady || !g_hc[c].online) return false;
    if (!publish_interrupt(provider, addr.dev, static_cast<uint32_t>(c))) return false;
    __atomic_store_n(&g_hc[c].owner, self, __ATOMIC_RELEASE);
    return true;
}

/* After AppleUSBXHCI::interruptOccurred has drained the event rings: let RP1 send the next message. It sends one
 * at once if a line is still high, so an event that arrived meanwhile cannot be missed. The read makes Apple's
 * posted register writes reach the controller first. */
extern "C" MALUM_HOOK void malum_apple_usb_ack_irq(void *self) {
    for (uint32_t c = 0; c < kFunctions; ++c) {
        const Controller &hc = g_hc[c];
        if (!hc.level || __atomic_load_n(&hc.owner, __ATOMIC_ACQUIRE) != self) continue;
        (void)hc.mmio.rd32(hc.op_off + 4u);
        for (uint32_t i = 0; i < hc.interrupters; ++i)
            rp1::msi::acknowledge(kControllers[c].line + i);
    }
}

/* RP1 masters reach host RAM only through the RC_BAR4 window at bus 0x10_0000_0000.
 * This runs for every segment prepare() generates. IODMACommand's own synchronize goes through cache
 * routines that are no-ops on this coherent-platform kernel, so clean+invalidate the segment here, through
 * the physical aperture, before the controller sees it. */
extern "C" MALUM_HOOK bool malum_apple_usb_output_host64(void *target, uint64_t address, uint64_t length,
                                                         void *segments, uint32_t index) {
    dcache_maintain_phys(address & ~platform::kRp1DmaWindowBase, length, true);
    return kpi_IODMACommand_OutputHost64(target, address | platform::kRp1DmaWindowBase, length, segments,
                                         index);
}

/* IOMemoryDescriptor::performOperation for kIOMemoryIncoherentIOFlush (1) and kIOMemoryIncoherentIOStore
 * (2), reached from malum_apple_usb_perfop_hook. This kernel implements both as a bare `dsb sy`, so
 * IODMACommand's kNonCoherent prepare (store) and complete (flush) never touched the caches, and nothing
 * invalidated an IN buffer after the device wrote it. Do what xnu does on a non-coherent platform: walk the
 * CPU-physical segments and clean (store) or clean+invalidate (flush) each one. A hole in the descriptor is
 * an error, not a silent partial flush. */
extern "C" MALUM_HOOK IOReturn malum_apple_usb_incoherent_io(void *md, uint32_t op, uint64_t offset,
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
        if (pa == 0u || seg == 0u) return kIOReturnIOError;
        if (seg > length) seg = length;
        dcache_maintain_phys(pa, seg, invalidate);
        offset += seg;
        length -= seg;
    }
    return kIOReturnSuccess;
}

extern "C" MALUM_HOOK uint64_t malum_apple_usb_get_physical_address(void *md) {
    const uint64_t pa = kpi_IOMemoryDescriptor_getPhysicalAddress(md);
    return pa != 0u ? (pa | platform::kRp1DmaWindowBase) : 0u;
}

extern "C" MALUM_HOOK void *malum_apple_usb_dma_buffer(void *task, uint32_t options, size_t capacity,
                                                       size_t alignment, uint32_t address_bits,
                                                       void *mapper) {
    void *md = kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(task, options, capacity, alignment,
                                                                           address_bits, mapper);
    if (md && task == kpi_kernel_task && !make_uncached(md, capacity)) {
        klog("[MALUM-AUSB] cannot share DMA buffer with RP1; refusing it\n");
        kpi_OSObject_release(static_cast<OSObject *>(md));
        return nullptr;
    }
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
    ".globl malum_apple_usb_setspec_hook\n"
    "malum_apple_usb_setspec_hook:\n"
    "  adrp x16, malum_apple_usb_output_host64\n"
    "  add  x16, x16, :lo12:malum_apple_usb_output_host64\n"
    "  cmp  x1, x16\n"
    "  b.ne 1f\n"
    "  and  w3, w3, #0xfffffff0\n"
    "  orr  w3, w3, #2\n"
    "1:\n"
    "  b    kpi_IODMACommand_setSpecification + 4\n"
    "\n"
    ".globl malum_apple_usb_prepare_hook\n"
    "malum_apple_usb_prepare_hook:\n"
    "  ldr  x16, [x0, #80]\n"
    "  adrp x17, malum_apple_usb_output_host64\n"
    "  add  x17, x17, :lo12:malum_apple_usb_output_host64\n"
    "  cmp  x16, x17\n"
    "  b.ne 1f\n"
    "  mov  w3, #1\n"
    "1:\n"
    "  b    kpi_IODMACommand_prepare + 4\n"
    "\n"
    ".globl malum_apple_usb_complete_hook\n"
    "malum_apple_usb_complete_hook:\n"
    "  ldr  x16, [x0, #80]\n"
    "  adrp x17, malum_apple_usb_output_host64\n"
    "  add  x17, x17, :lo12:malum_apple_usb_output_host64\n"
    "  cmp  x16, x17\n"
    "  b.ne 1f\n"
    "  mov  w1, #1\n"
    "1:\n"
    "  ldr  w8, [x0, #104]\n"
    "  b    kpi_IODMACommand_complete + 4\n"
    "\n"
    /* IOMemoryDescriptor::performOperation(options, offset, length): ops 1 and 2 go to the C routine above,
     * everything else to the original past its pacibsp. */
    ".globl malum_apple_usb_perfop_hook\n"
    "malum_apple_usb_perfop_hook:\n"
    "  sub  w16, w1, #1\n"
    "  cmp  w16, #1\n"
    "  b.ls malum_apple_usb_incoherent_io\n"
    "  b    kpi_IOMemoryDescriptor_performOperation + 4\n"
    "\n"
    /* AppleUSBXHCIPCI::start(provider): run the prestart routine; if it refuses the controller, return
     * false from start without running Apple's body. */
    ".globl malum_apple_usb_xhcipci_start_hook\n"
    "malum_apple_usb_xhcipci_start_hook:\n"
    "  stp  x29, x30, [sp, #-32]!\n"
    "  mov  x29, sp\n"
    "  stp  x0, x1, [sp, #16]\n"
    "  bl   malum_apple_usb_prestart\n"
    "  cbz  w0, 1f\n"
    "  ldp  x0, x1, [sp, #16]\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  b    kpi_AppleUSBXHCIPCI_start + 4\n"
    "1:\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  ret\n"
    "\n"
    /* AppleUSBXHCI::interruptOccurred(source, count): Apple's body, then the RP1 acknowledge. */
    ".globl malum_apple_usb_interrupt_hook\n"
    "malum_apple_usb_interrupt_hook:\n"
    "  stp  x29, x30, [sp, #-32]!\n"
    "  mov  x29, sp\n"
    "  str  x0, [sp, #16]\n"
    "  bl   kpi_AppleUSBXHCI_interruptOccurred + 4\n"
    "  ldr  x0, [sp, #16]\n"
    "  bl   malum_apple_usb_ack_irq\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  ret\n"
    "\n"
    /* AppleUSBHostDMABufferMemoryDescriptor::getPhysicalSegment(offset, *len, options). Without a mapper it
         * returns the CPU physical address; plain lookups (options without kIOMemoryMapperNone 0x800 or
         * _kIOMemorySourceSegment 0x2000) feed TRB pointers, so move RAM addresses into the RP1 DMA window.
         * performOperation's cache maintenance passes those bits and must keep the real address. */
    ".globl malum_apple_usb_dmabuf_segment_hook\n"
    "malum_apple_usb_dmabuf_segment_hook:\n"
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
