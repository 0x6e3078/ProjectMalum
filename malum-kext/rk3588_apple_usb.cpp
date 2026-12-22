/* Apple's native USB 3.0 stack (AppleUSBXHCIPCI) on Radxa ROCK 5B (RK3588) DWC3 controllers.
 *
 * Verified against the ROCK 5B DTB in u-boot-inindev-v2025.10-rock5b.bin:
 *   - xHCI0: /usb@fc400000 (usb_host1_xhci, dr_mode=host, USB2+USB3 Type-A) -> GIC_SPI 221 (INTID 253)
 *   - xHCI1: /usb@fcd00000 (usb_host2_xhci, dr_mode=host, USB3 Type-A)      -> GIC_SPI 222 (INTID 254)
 *   - GICD:  0xfe600000 (GIC-600 Non-Secure, DS=0; SPIs are Group 1 NS level-high)
 *
 * Reuses the shared apple_usb_bridge.hpp, xhci_handoff.hpp, and apple_usb_patches.py architecture
 * from docs/APPLE-USB-STACK.md with RK3588's direct SoC bus (1:1 DMA addressing, no RP1 RC_BAR4
 * offset) and direct GIC-600 SPIs (with a 50 ms watchdog or 1 ms polled fallback via GICD_ISPENDR).
 */

#include <stddef.h>
#include <stdint.h>

#include "apple_usb_bridge.hpp"
#include "vma2_kpi.hpp"
#include "xhci_handoff.hpp"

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

namespace ravyn::rk3588_usb {
namespace {

using ravyn::apple_usb::Bridge;
using ravyn::apple_usb::kFunctions;

struct ControllerInfo {
    uint64_t phys;
    uint32_t intid; /* GIC-600 INTID = 32 + GIC_SPI */
    const char *name;
};

constexpr ControllerInfo kControllers[kFunctions] = {
    {0xFC400000ULL, 253u, "usb_host1_xhci"}, /* GIC_SPI 221 + 32 = 253 */
    {0xFCD00000ULL, 254u, "usb_host2_xhci"}, /* GIC_SPI 222 + 32 = 254 */
};

constexpr uint64_t kGicdPhys = 0xFE600000ULL;
constexpr uint32_t kGicdIspendr = 0x200u;
constexpr uint32_t kUsbCmdInte = 1u << 2;
constexpr uint32_t kHccParams1Ac64 = 1u;
constexpr uint32_t kMaxRuntimeOffset = 0xFFDCu;
constexpr uint32_t kWatchdogMs = 50u;
constexpr uint64_t kDma32Limit = 0x100000000ULL;

/* RK3588 DWC3 global register offsets (verified from ROCK 5B DTB quirks). */
constexpr uint32_t kDwc3Gctl = 0xC110u;
constexpr uint32_t kDwc3Guctl1 = 0xC11Cu;
constexpr uint32_t kDwc3Gusb2PhyCfg = 0xC200u;
constexpr uint32_t kDwc3Gusb3PipeCtl = 0xC2C0u;

/* RK3588 u2phy1_grf (0xfd5d4000, usb_host1_xhci USB2 PHY) tuning from Linux phy-rockchip-inno-usb2.c. */
constexpr uint64_t kU2Phy1GrfPhys = 0xFD5D4000ULL;

constexpr uint32_t kIOWriteCombineCache = 4u;
constexpr uint64_t kMaxDramPhys = 0x400000000ULL; /* Covers both 3 GiB low-DRAM and 12 GiB high-DRAM */
constexpr uint64_t kPhysChunk = 0x4000u;
constexpr uint32_t kIOMemoryIncoherentIOFlush = 1u;
constexpr uint32_t kIOMemoryMapperNone = 0x800u;

/* MSI_TYPER: bit 31 required by AppleVirtualPlatformPCIEMSIController::init. */
constexpr uint32_t kMsiTyper = 0x80000000u | (1000u << 16) | 8u;

constinit Bridge g_bridge;

struct Controller {
    MmioRegion mmio;
    uint32_t op_off;
    uint32_t rt_off;
    uint32_t pends;
    bool online;
    bool poll_only;
};
Controller g_hc[kFunctions];
MmioRegion g_gicd;
bool g_dma32_only;

uint64_t probe_kernel_pa(const void *va) noexcept {
    uint64_t par = 1ULL;
    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1\n" : "=r"(par) : "r"(va) : "memory");
    if (par & 1ULL) return 0ULL;
    return (par & 0x0000FFFFFFFFF000ULL) | (reinterpret_cast<uintptr_t>(va) & 0xFFFULL);
}

/* Apply RK3588 board-DTB DWC3 quirks (rock-5b.dts: utmi_wide, dis_enblslpm, dis_u2_freeclk,
 * dis_tx_ipgap_linecheck, dis_del_phy_power_chg, and dis_rxdet_inp3 on usb_host2_xhci). */
void apply_rk3588_dwc3_quirks(MmioRegion &m, uint32_t idx) noexcept {
    m.wr32(kDwc3Guctl1, m.rd32(kDwc3Guctl1) | (1u << 28)); /* TX_IPGAP_LINECHECK_DIS */

    uint32_t u2 = m.rd32(kDwc3Gusb2PhyCfg);
    u2 &= ~((1u << 6) | (1u << 8) | (1u << 30) | (0xFu << 10)); /* clear SUSPHY, ENBLSLPM, U2_FREECLK, TRDTIM */
    u2 |= (1u << 3) | (5u << 10);                               /* PHYIF=16-bit UTMI+, USBTRDTIM=5 */
    m.wr32(kDwc3Gusb2PhyCfg, u2);

    uint32_t u3 = m.rd32(kDwc3Gusb3PipeCtl);
    u3 &= ~((1u << 17) | (1u << 18)); /* clear SUSPHY, DEPOCHANGE */
    if (idx == 1u) u3 |= (1u << 28);  /* DISRXDETINP3 on usb_host2_xhci (0xfcd00000) */
    m.wr32(kDwc3Gusb3PipeCtl, u3);
}

void tune_rk3588_u2phy1() noexcept {
    MmioRegion grf;
    if (!grf.map(kU2Phy1GrfPhys, 0x100u)) return;
    /* Suspend config for u2phy1 (0x4000): utmi_termselect=1, utmi_xcvrselect=01, utmi_opmode=01 (0x15),
     * HS DC voltage +5.89% (0x0900), HS TX pre-emphasis 2x (0x0010); upper 16 bits are Rockchip write masks. */
    grf.wr32(0x000Cu, (0x1Fu << 16) | 0x0015u);
    grf.wr32(0x0004u, (0x0Fu << 24) | 0x0900u);
    grf.wr32(0x0008u, (0x03u << 19) | 0x0010u);
}

enum InitState : uint32_t { kIdle, kStarting, kReady, kFailed };
uint32_t g_init_state;

enum class Mode { off, irq, poll };

Mode parse_mode() noexcept {
    char value[16] = {};
    if (!kpi_PE_parse_boot_argn("malum_usb", value, sizeof(value) - 1)) return Mode::off;
    const auto is = [&value](const char *want) {
        size_t i = 0;
        for (; want[i]; ++i)
            if (value[i] != want[i]) return false;
        return value[i] == '\0';
    };
    if (is("apple")) return Mode::irq;
    if (is("apple-poll")) return Mode::poll;
    return Mode::off;
}

uint64_t rd64(const MmioRegion &m, uint32_t off) {
    return static_cast<uint64_t>(m.rd32(off)) | (static_cast<uint64_t>(m.rd32(off + 4u)) << 32);
}

void dump_state(uint32_t c, uint32_t ms) {
    const Controller &hc = g_hc[c];
    const MmioRegion &m = hc.mmio;
    const uint32_t ir0 = hc.rt_off + 0x20u;
    klog("[RK3588-USB] t=%ums xHCI%u (%s) cmd %#x sts %#x dcbaap %#llx iman %#x erdp %#llx "
         "portsc %#x %#x %s %u\n",
         ms, c, kControllers[c].name, m.rd32(hc.op_off), m.rd32(hc.op_off + 4u),
         static_cast<unsigned long long>(rd64(m, hc.op_off + 0x30u)), m.rd32(ir0),
         static_cast<unsigned long long>(rd64(m, ir0 + 0x18u)), m.rd32(hc.op_off + 0x400u),
         m.rd32(hc.op_off + 0x410u), hc.poll_only ? "pends" : "irq-rescues", hc.pends);
}

bool interrupter_pending(const Controller &hc) noexcept {
    const uint32_t cmd = hc.mmio.rd32(hc.op_off);
    const uint32_t iman = hc.mmio.rd32(hc.rt_off + 0x20u);
    return (cmd & kUsbCmdInte) != 0u && (iman & 3u) == 3u && iman != 0xFFFFFFFFu;
}

void set_pending(uint32_t c) noexcept {
    const uint32_t id = kControllers[c].intid;
    g_gicd.wr32(kGicdIspendr + (id / 32u) * 4u, 1u << (id % 32u));
}

void watchdog(void *) {
    static constexpr uint32_t kDumpAt[] = {1000u, 3000u, 15000u};
    bool polled = false;
    for (uint32_t c = 0; c < kFunctions; ++c)
        polled = polled || (g_hc[c].online && g_hc[c].poll_only);
    const uint32_t step = polled ? 1u : kWatchdogMs;
    bool stale[kFunctions] = {};
    uint32_t ms = 0, next = 0;
    for (;;) {
        for (uint32_t c = 0; c < kFunctions; ++c) {
            Controller &hc = g_hc[c];
            if (!hc.online) continue;
            const bool pending = interrupter_pending(hc);
            if (hc.poll_only) {
                if (pending) {
                    set_pending(c);
                    ++hc.pends;
                }
                continue;
            }
            if ((ms % kWatchdogMs) != 0u) continue;
            if (pending && stale[c]) {
                set_pending(c);
                if (hc.pends++ == 0u)
                    klog("[RK3588-USB] xHCI%u: GIC SPI %u did not fire; watchdog kicking INTID %u\n", c,
                         kControllers[c].intid - 32u, kControllers[c].intid);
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

bool bring_up(Mode mode, const void *msi_frame_va) {
    const uint64_t kernel_pa = probe_kernel_pa(msi_frame_va);
    tune_rk3588_u2phy1();
    bool any = false;
    for (uint32_t c = 0; c < kFunctions; ++c) {
        Controller &hc = g_hc[c];
        if (!hc.mmio.map(kControllers[c].phys, 0x10000u)) {
            klog("[RK3588-USB] xHCI%u @ %#llx: ml_io_map failed\n", c,
                 static_cast<unsigned long long>(kControllers[c].phys));
            continue;
        }
        const uint32_t cap0 = hc.mmio.rd32(0x00u);
        const uint32_t hcc1 = hc.mmio.rd32(0x10u);
        const uint32_t gctl0 = hc.mmio.rd32(kDwc3Gctl);
        const bool ac64 = (hcc1 & kHccParams1Ac64) != 0u;
        const auto caps = xhci::host::probe(hc.mmio);
        if (!caps.valid() || caps.runtime > kMaxRuntimeOffset) {
            klog("[RK3588-USB] xHCI%u (%s) @ %#llx unusable (cap0=%#010x hcc1=%#010x gctl=%#010x); offline\n",
                 c, kControllers[c].name, static_cast<unsigned long long>(kControllers[c].phys), cap0, hcc1,
                 gctl0);
            continue;
        }
        if (!ac64) {
            if (kernel_pa == 0ULL || kernel_pa >= kDma32Limit) {
                klog("[RK3588-USB] xHCI%u (%s): 32-bit DMA only (AC64=0, hcc1=%#010x) but kernel PA=%#llx >= "
                     "4 GiB; boot --mem-gb 3 until 32-bit DMA pool is wired\n",
                     c, kControllers[c].name, hcc1, static_cast<unsigned long long>(kernel_pa));
                continue;
            }
            g_dma32_only = true;
        }
        if (caps.dwc3()) {
            apply_rk3588_dwc3_quirks(hc.mmio, c);
        }
        const uint32_t u2phy1 = hc.mmio.rd32(kDwc3Gusb2PhyCfg);
        const uint32_t u3pipe1 = hc.mmio.rd32(kDwc3Gusb3PipeCtl);
        hc.op_off = caps.operational;
        hc.rt_off = caps.runtime;
        const uint32_t sts0 = hc.mmio.rd32(hc.op_off + 0x04u);
        xhci::host::Controller<MmioRegion, void (*)(unsigned int)> handoff{hc.mmio, caps, kpi_IODelay};
        if (!handoff.prepareHandoff()) {
            klog("[RK3588-USB] xHCI%u (%s): firmware handoff failed (cmd=%#x sts=%#x); offline\n", c,
                 kControllers[c].name, hc.mmio.rd32(hc.op_off), hc.mmio.rd32(hc.op_off + 0x04u));
            continue;
        }
        hc.poll_only = (mode == Mode::poll);
        hc.online = true;
        any = true;
        klog("[RK3588-USB] xHCI%u (%s) @ %#llx DWC3 %#010x xHCI %#06x %s gctl=%#x->%#x u2phy=%#x u3pipe=%#x "
             "-> INTID %u (%s); USBSTS %#x -> %#x\n",
             c, kControllers[c].name, static_cast<unsigned long long>(kControllers[c].phys), caps.synopsys,
             caps.version, ac64 ? "64b" : "32b", gctl0, hc.mmio.rd32(kDwc3Gctl), u2phy1, u3pipe1,
             kControllers[c].intid, hc.poll_only ? "polled" : "GIC-600 SPI level", sts0,
             hc.mmio.rd32(hc.op_off + 0x04u));
    }
    if (!any) return false;

    if (!g_gicd.map(kGicdPhys, 0x1000u)) {
        klog("[RK3588-USB] cannot map GICD @ %#llx; watchdog disabled\n",
             static_cast<unsigned long long>(kGicdPhys));
    } else {
        kpi_IOCreateThread(watchdog, nullptr);
    }
    return true;
}

bool publish_interrupt(void *nub, uint32_t device, uint32_t c) {
    uint32_t vector = kControllers[c].intid;
    const IOReturn r =
        kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(nullptr, nub, &vector, 1u);
    const bool ok = (r == kIOReturnSuccess);
    klog("[RK3588-USB] 00:%02x.0 INTA -> xHCI%u INTID %u (level): %#x%s\n", device, c, vector,
         static_cast<uint32_t>(r), ok ? "" : " FAILED");
    return ok;
}

void dcache_maintain(uintptr_t va, uint64_t len, bool invalidate) {
    uint64_t ctr = 0;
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

bool make_uncached(void *md, size_t capacity) {
    void *va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(static_cast<IOBufferMemoryDescriptor *>(md));
    const uintptr_t addr = reinterpret_cast<uintptr_t>(va);
    constexpr size_t mask = kHostPageSize - 1u;
    if (!va || (addr & mask) != 0u || capacity == 0u || capacity > SIZE_MAX - mask) {
        klog("[RK3588-USB] DMA buffer %p (%#llx B) not page-granular\n", va,
             static_cast<unsigned long long>(capacity));
        return false;
    }
    const uint64_t len = (capacity + mask) & ~mask;
    dcache_maintain(addr, len, true);
    const IOReturn ret = kpi_IOSetProcessorCacheMode(kpi_kernel_task, addr, len, kIOWriteCombineCache);
    dcache_maintain(addr, len, true);
    if (ret != kIOReturnSuccess) {
        klog("[RK3588-USB] DMA buffer %p pa %#llx +%#llx -> write-combine: %#x\n", va,
             static_cast<unsigned long long>(kpi_IOMemoryDescriptor_getPhysicalAddress(md)),
             static_cast<unsigned long long>(len), static_cast<uint32_t>(ret));
        return false;
    }
    return true;
}

} // namespace
} // namespace ravyn::rk3588_usb

using namespace ravyn;
using namespace ravyn::rk3588_usb;

extern "C" __attribute__((section(".rodata.malum_msi_frame"), aligned(4096), used))
const uint32_t ravyn_apple_usb_msi_frame[1024] = {0u, 0u, kMsiTyper};

#define MALUM_HOOK __attribute__((section(".text.malum_hooks"), used))

static void cfg_write(uint32_t space, uint32_t offset, uint32_t width, uint32_t value) {
    const auto a = Bridge::decode(space, offset);
    const uint32_t cmd0 = g_bridge.read(space, 0x04u, 2u), bar0 = g_bridge.read(space, 0x10u, 4u);
    g_bridge.write(space, offset, width, value);
    const uint32_t cmd = g_bridge.read(space, 0x04u, 2u), bar = g_bridge.read(space, 0x10u, 4u);
    if (a.bus == 0u && a.fn == 0u && a.dev < kFunctions &&
        (cmd != cmd0 || (bar != bar0 && bar != 0xFFF00000u)))
        klog("[RK3588-USB] 00:%02x.0 cmd %#06x bar0 %#010x\n", a.dev, cmd, bar);
}

extern "C" MALUM_HOOK uint32_t ravyn_apple_usb_cfg_read32(void *, uint32_t space, uint32_t offset) {
    return g_bridge.read(space, offset & 0xFCu, 4u);
}
extern "C" MALUM_HOOK uint32_t ravyn_apple_usb_cfg_read16(void *, uint32_t space, uint32_t offset) {
    return g_bridge.read(space, offset & 0xFEu, 2u);
}
extern "C" MALUM_HOOK uint32_t ravyn_apple_usb_cfg_read8(void *, uint32_t space, uint32_t offset) {
    return g_bridge.read(space, offset & 0xFFu, 1u);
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

extern "C" MALUM_HOOK IOReturn ravyn_apple_usb_resolve_irq(void *, void *, uint32_t device, uint32_t pin,
                                                           uint32_t *irq) {
    if (!irq) return kIOReturnBadArgument;
    const int c = pin == 0u ? g_bridge.controller(device) : -1;
    if (c < 0) return kIOReturnUnsupported;
    *irq = kControllers[c].intid;
    klog("[RK3588-USB] 00:%02x.0 INTA -> xHCI%d INTID %u\n", device, c, *irq);
    return kIOReturnSuccess;
}

extern "C" MALUM_HOOK bool ravyn_apple_usb_prestart(void *, void *provider) {
    if (!provider) return false;
    const uint32_t space =
        *reinterpret_cast<const volatile uint32_t *>(static_cast<const uint8_t *>(provider) + 168);
    const auto addr = Bridge::decode(space, 0);
    const int c = g_bridge.controller(addr.dev);
    if (addr.bus || addr.fn || c < 0) {
        klog("[RK3588-USB] 00:%02x.%u has no controller behind its BAR\n", addr.dev, addr.fn);
        return false;
    }
    uint32_t expected = kIdle;
    if (__atomic_compare_exchange_n(&g_init_state, &expected, kStarting, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        const Mode mode = parse_mode();
        klog("[RK3588-USB] Apple USB stack on RK3588 DWC3 (%s, msi frame %p)\n",
             mode == Mode::poll ? "polled" : "GIC-600 SPI",
             static_cast<const void *>(ravyn_apple_usb_msi_frame));
        const bool ok = mode != Mode::off && bring_up(mode, ravyn_apple_usb_msi_frame);
        __atomic_store_n(&g_init_state, ok ? kReady : kFailed, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) == kStarting)
            kpi_IOSleep(1u);
    }
    if (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) != kReady || !g_hc[c].online) return false;
    return publish_interrupt(provider, addr.dev, static_cast<uint32_t>(c));
}

/* RK3588 DWC3 accesses DRAM 1:1 (zero DMA window offset), non-coherently: flush/invalidate CPU cache.
 * Fail closed if a 32-bit-only controller (AC64=0) is ever handed a segment above 4 GiB. */
extern "C" MALUM_HOOK bool ravyn_apple_usb_output_host64(void *target, uint64_t address, uint64_t length,
                                                         void *segments, uint32_t index) {
    if (g_dma32_only && (address >= kDma32Limit || length > kDma32Limit - address)) {
        klog("[RK3588-USB] refusing DMA segment above 4 GiB on 32-bit xHCI: pa=%#llx len=%#llx\n",
             static_cast<unsigned long long>(address), static_cast<unsigned long long>(length));
        return false;
    }
    dcache_maintain_phys(address, length, true);
    return kpi_IODMACommand_OutputHost64(target, address, length, segments, index);
}

extern "C" MALUM_HOOK IOReturn ravyn_apple_usb_incoherent_io(void *md, uint32_t op, uint64_t offset,
                                                             uint64_t length) {
    using GetLength = uint64_t (*)(void *);
    using GetSegment = uint64_t (*)(void *, uint64_t, uint64_t *, uint32_t);
    void *const *vt = *static_cast<void *const *const *>(md);
    const uint64_t total = reinterpret_cast<GetLength>(vt[kpi::kSlotMdGetLength])(md);
    const auto get_segment = reinterpret_cast<GetSegment>(vt[kpi::kSlotMdGetPhysicalSegment]);
    if (offset >= total) return kIOReturnSuccess;
    if (length > total - offset) length = total - offset;
    const bool invalidate = (op == kIOMemoryIncoherentIOFlush);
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

extern "C" MALUM_HOOK uint64_t ravyn_apple_usb_get_physical_address(void *md) {
    const uint64_t pa = kpi_IOMemoryDescriptor_getPhysicalAddress(md);
    if (g_dma32_only && pa >= kDma32Limit) {
        klog("[RK3588-USB] refusing ring/context PA %#llx >= 4 GiB on 32-bit xHCI\n",
             static_cast<unsigned long long>(pa));
        return 0ULL;
    }
    return pa;
}

extern "C" MALUM_HOOK void *ravyn_apple_usb_dma_buffer(void *task, uint32_t options, size_t capacity,
                                                       size_t alignment, uint32_t address_bits,
                                                       void *mapper) {
    void *md = kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(task, options, capacity, alignment,
                                                                           address_bits, mapper);
    if (md && task == kpi_kernel_task && !make_uncached(md, capacity)) {
        klog("[RK3588-USB] cannot remap DMA ring write-combine; refusing buffer\n");
        kpi_OSObject_release(static_cast<OSObject *>(md));
        return nullptr;
    }
    return md;
}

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
    "  cbz  w0, 1f\n"
    "  ldp  x0, x1, [sp, #16]\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  b    kpi_AppleUSBXHCIPCI_start + 4\n"
    "1:\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  ret\n"
    "\n"
    /* RK3588 DWC3 uses direct 1:1 CPU physical addresses (no DMA window offset). */
    ".globl ravyn_apple_usb_dmabuf_segment_hook\n"
    "ravyn_apple_usb_dmabuf_segment_hook:\n"
    "  b    kpi_AppleUSBHostDMABufferMemoryDescriptor_getPhysicalSegment + 4\n"
    ".popsection\n");
