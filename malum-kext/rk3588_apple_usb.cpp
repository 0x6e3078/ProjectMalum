/* Apple's native USB 3.0 stack (AppleUSBXHCIPCI) on Radxa ROCK 5B (RK3588) DWC3 controllers.
 *
 * Verified against the ROCK 5B DTB in u-boot-inindev-v2025.10-rock5b.bin:
 *   - xHCI0: /usb@fc400000 (usb_host1_xhci, dr_mode=host, USB2+USB3 Type-A) -> GIC_SPI 221 (INTID 253)
 *   - xHCI1: /usb@fcd00000 (usb_host2_xhci, dr_mode=host, USB3 Type-A)      -> GIC_SPI 222 (INTID 254)
 *   - GICD:  0xfe600000 (GIC-600 Non-Secure, DS=0; SPIs are Group 1 NS level-high)
 *
 * DMA maintenance and 32-bit Low-DRAM bounce hooks live in rk3588_apple_usb_dma.cpp.
 */

#include <stddef.h>
#include <stdint.h>

#include "apple_usb_bridge.hpp"
#include "rk3588_dma32.hpp"
#include "vma2_kpi.hpp"
#include "xhci_handoff.hpp"

extern "C" {
malum::IOReturn kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(void *resolver, void *nub,
                                                                                  uint32_t *vectors,
                                                                                  uint32_t count);
}

namespace malum::rk3588_usb {

bool dma_enable_high_dram_bounce() noexcept;
void dma_mark_32bit_only() noexcept;

namespace {

using malum::apple_usb::Bridge;
using malum::apple_usb::kFunctions;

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
constexpr uint64_t kDma32Limit = rk3588_dma32::kDma32Limit;

/* RK3588 DWC3 global register offsets (verified from ROCK 5B DTB quirks). */
constexpr uint32_t kDwc3Gctl = 0xC110u;
constexpr uint32_t kDwc3Guctl1 = 0xC11Cu;
constexpr uint32_t kDwc3Gusb2PhyCfg = 0xC200u;
constexpr uint32_t kDwc3Gusb3PipeCtl = 0xC2C0u;

/* RK3588 u2phy1_grf (0xfd5d4000, usb_host1_xhci USB2 PHY) and PMU1CRU (0xfd7f0000) reset
 * (SRST_OTGPHY_U3_1 = PMU1CRU_SOFTRST_CON04 bit 8), verified against Linux v6.14
 * drivers/phy/rockchip/phy-rockchip-inno-usb2.c and drivers/clk/rockchip/rst-rk3588.c. */
constexpr uint64_t kU2Phy1GrfPhys = 0xFD5D4000ULL;
constexpr uint64_t kPmu1CruPhys = 0xFD7F0000ULL;
constexpr uint32_t kPmu1CruSoftrstCon04 = 0x0A10u;
constexpr uint32_t kSrstOtgPhyU3_1Bit = 1u << 8;

/* RK3588 ROCK 5B vcc5v0_host 5V VBUS regulator GPIO4_B0 (/pinctrl/gpio@fec50000, pin 8, active-high). */
constexpr uint64_t kGpio4Phys = 0xFEC50000ULL;
constexpr uint32_t kGpio4VbusBit = 1u << 8;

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

/* Power-cycle vcc5v0_host (GPIO4_B0) after DWC3 quirks + xHCI reset so any already-attached
 * USB 3.0 SSD/stick exits U-Boot's stale Polling state and trains cleanly to 5 Gbps at cold boot. */
void power_cycle_vbus() noexcept {
    MmioRegion gpio4;
    if (!gpio4.map(kGpio4Phys, 0x100u)) return;
    const uint32_t dr = gpio4.rd32(0x00u);
    const uint32_t ddr = gpio4.rd32(0x08u);
    if ((ddr & kGpio4VbusBit) == 0u || (dr & kGpio4VbusBit) == 0u) return;
    gpio4.wr32(0x00u, kGpio4VbusBit << 16); /* VBUS OFF */
    kpi_IOSleep(150u);
    gpio4.wr32(0x00u, (kGpio4VbusBit << 16) | kGpio4VbusBit); /* VBUS ON */
    kpi_IOSleep(50u);
    klog("[RK3588-USB] power-cycled vcc5v0_host (GPIO4_B0) for clean cold-boot USB 3.0 link training\n");
}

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

void pulse_u2phy1_reset(MmioRegion &pmu1cru) noexcept {
    pmu1cru.wr32(kPmu1CruSoftrstCon04, (kSrstOtgPhyU3_1Bit << 16) | kSrstOtgPhyU3_1Bit);
    kpi_IODelay(10u);
    pmu1cru.wr32(kPmu1CruSoftrstCon04, kSrstOtgPhyU3_1Bit << 16);
    kpi_IODelay(200u);
}

/* Bring u2phy1 (usb_host1_xhci USB 2.0/1.1 PHY) out of U-Boot's pre-booti rockchip_usb2phy_exit()
 * suspend state (phy_sus=1 at 0x000c bit 11) and apply Linux v6.14 rk3588_usb2phy_tuning() +
 * rockchip_usb2phy_power_on() (including the post-resume SRST_OTGPHY_U3_1 reset required on RK3588). */
void power_on_rk3588_u2phy1() noexcept {
    MmioRegion grf;
    MmioRegion pmu1cru;
    if (!grf.map(kU2Phy1GrfPhys, 0x100u)) {
        klog("[RK3588-USB] u2phy1_grf @ %#llx: ml_io_map failed\n",
             static_cast<unsigned long long>(kU2Phy1GrfPhys));
        return;
    }
    const bool have_cru = pmu1cru.map(kPmu1CruPhys, 0x1000u);
    const uint32_t con0_before = grf.rd32(0x0000u);
    const uint32_t con2_before = grf.rd32(0x0008u);
    const uint32_t con3_before = grf.rd32(0x000Cu);
    const uint32_t st_before = grf.rd32(0x00C0u);

    /* Deassert SIDDQ (bit 13 = 0) to power on the analog block, then reset PHY. */
    grf.wr32(0x0008u, 1u << 29);
    if (have_cru) pulse_u2phy1_reset(pmu1cru);

    /* Suspend config (utmi_termselect=1, utmi_xcvrselect=01, utmi_opmode=01 = 0x15),
     * HS DC voltage +5.89% (0x0900), HS TX pre-emphasis 2x (0x0010), iddig pullup (0x0003). */
    grf.wr32(0x000Cu, (0x1Fu << 16) | 0x0015u);
    grf.wr32(0x0004u, (0x0Fu << 24) | 0x0900u);
    grf.wr32(0x0008u, (0x03u << 19) | 0x0010u);
    grf.wr32(0x0010u, (0x03u << 16) | 0x0003u);

    /* Enable 480 MHz PHY clock (clkout_ctl bit 0 = 0) and exit suspend (phy_sus bit 11 = 0). */
    grf.wr32(0x0000u, 1u << 16);
    grf.wr32(0x000Cu, 1u << 27);

    /* RK3588 requires a PHY reset after exiting suspend before utmi_clk stabilizes (~1.5-2 ms). */
    if (have_cru) pulse_u2phy1_reset(pmu1cru);
    kpi_IODelay(2000u);

    klog("[RK3588-USB] u2phy1 online: con0=%#x->%#x con2=%#x->%#x con3=%#x->%#x st=%#x->%#x (rst=%u)\n",
         con0_before, grf.rd32(0x0000u), con2_before, grf.rd32(0x0008u), con3_before, grf.rd32(0x000Cu),
         st_before, grf.rd32(0x00C0u), have_cru ? 1u : 0u);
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
    power_on_rk3588_u2phy1();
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
            if (kernel_pa == 0ULL) {
                klog("[RK3588-USB] xHCI%u (%s): cannot probe kernel PA for 32-bit DMA controller; offline\n", c,
                     kControllers[c].name);
                continue;
            }
            if (kernel_pa >= kDma32Limit && !dma_enable_high_dram_bounce()) {
                klog("[RK3588-USB] xHCI%u (%s): Low-DRAM 32-bit DMA pool init failed (kernel PA=%#llx); offline\n",
                     c, kControllers[c].name, static_cast<unsigned long long>(kernel_pa));
                continue;
            }
            dma_mark_32bit_only();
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

    power_cycle_vbus();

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

} // namespace
} // namespace malum::rk3588_usb

using namespace malum;
using namespace malum::rk3588_usb;

extern "C" __attribute__((section(".rodata.malum_msi_frame"), aligned(4096), used))
const uint32_t malum_apple_usb_msi_frame[1024] = {0u, 0u, kMsiTyper};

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

extern "C" MALUM_HOOK IOReturn malum_apple_usb_resolve_irq(void *, void *, uint32_t device, uint32_t pin,
                                                           uint32_t *irq) {
    if (!irq) return kIOReturnBadArgument;
    const int c = pin == 0u ? g_bridge.controller(device) : -1;
    if (c < 0) return kIOReturnUnsupported;
    *irq = kControllers[c].intid;
    klog("[RK3588-USB] 00:%02x.0 INTA -> xHCI%d INTID %u\n", device, c, *irq);
    return kIOReturnSuccess;
}

extern "C" MALUM_HOOK bool malum_apple_usb_prestart(void *, void *provider) {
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
             static_cast<const void *>(malum_apple_usb_msi_frame));
        const bool ok = mode != Mode::off && bring_up(mode, malum_apple_usb_msi_frame);
        __atomic_store_n(&g_init_state, ok ? kReady : kFailed, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) == kStarting)
            kpi_IOSleep(1u);
    }
    if (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) != kReady || !g_hc[c].online) return false;
    return publish_interrupt(provider, addr.dev, static_cast<uint32_t>(c));
}

__asm__(
    ".pushsection .text.malum_hooks,\"ax\"\n"
    ".p2align 2\n"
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
    /* RK3588 DWC3 uses level-triggered GIC-600 SPIs (no RP1 MSI-X ack needed). */
    ".globl malum_apple_usb_interrupt_hook\n"
    "malum_apple_usb_interrupt_hook:\n"
    "  b    kpi_AppleUSBXHCI_interruptOccurred + 4\n"
    ".popsection\n");
