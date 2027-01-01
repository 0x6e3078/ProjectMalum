// SPDX-License-Identifier: MIT
/* Apple's native USB 3.0 stack (AppleUSBXHCIPCI) on RK3588 Synopsys DWC3 controllers.
 *
 * Verified against RK3588 TRM & rk3588-rock-5b.dts (dual MIT/GPL-2.0):
 *   - xHCI0: /usb@fc400000 (usb_host1_xhci, dr_mode=host, USB2+USB3 Type-A) -> GIC_SPI 221 (INTID 253)
 *   - xHCI1: /usb@fcd00000 (usb_host2_xhci, dr_mode=host, USB3 Type-A)      -> GIC_SPI 222 (INTID 254)
 *   - GICD:  0xfe600000 (GIC-600 Non-Secure, DS=0; SPIs are Group 1 NS level-high)
 *
 * DMA cache maintenance hooks live in rk3588_apple_usb_dma.cpp.
 */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "rk3588_power_proto.hpp"
#include "rk3588_usb3.hpp"
#include "rk3588_usb3_proto.hpp"
#include "vma2_kpi.hpp"

extern "C" {
malum::IOReturn kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(void *resolver, void *nub,
                                                                                  uint32_t *vectors,
                                                                                  uint32_t count);
}

namespace malum::rk3588_usb3 {

void dma_mark_32bit_only() noexcept;

namespace {

struct ControllerInfo {
    uint64_t phys;
    uint32_t intid; /* GIC-600 INTID = 32 + GIC_SPI */
    const char *name;
};

constexpr ControllerInfo kControllers[kFunctions] = {
    {0xFC400000ULL, 253u, "usb_host1_xhci"}, /* GIC_SPI 221 + 32 = 253 */
    {0xFCD00000ULL, 254u, "usb_host2_xhci"}, /* GIC_SPI 222 + 32 = 254 */
};

constexpr uint64_t kGicdPhys = platform::kGicdBase;
constexpr uint32_t kGicdIspendr = 0x200u;
constexpr uint32_t kUsbCmdInte = 1u << 2;
constexpr uint32_t kHccParams1Ac64 = 1u;
constexpr uint32_t kMaxRuntimeOffset = 0xFFDCu;
constexpr uint32_t kWatchdogMs = 50u;
constexpr uint64_t kDma32Limit = 0x100000000ULL;

/* RK3588 TRM Part 1: USB2PHY1_GRF (0xFD5D4000, CON2 p.946) & PMU1CRU (0xFD7F0000, CON04[8] p.354). */
constexpr uint64_t kU2Phy1GrfPhys = 0xFD5D4000ULL;
constexpr uint64_t kPmu1CruPhys = 0xFD7F0000ULL;
constexpr uint32_t kPmu1CruSoftrstCon04 = 0x0A10u; /* TRM Part 1 p.354 */
constexpr uint32_t kSrstOtgPhyU3_1Bit = 1u << 8;   /* srst_otgphy_u3_1 */

/* ROCK 5B vcc5v0_host 5V VBUS GPIO4_B0 (/pinctrl/gpio@fec50000, pin 8, active-high). */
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
constinit Controller g_hc[kFunctions]{};
constinit MmioRegion g_gicd{};
uint32_t g_quiescing = 0u;
uint32_t g_watchdog_running = 0u;

/* Enable or power-cycle vcc5v0_host (GPIO4_B0) after DWC3 reset so attached USB 3.0 devices exit
 * U-Boot's stale Polling state and train cleanly to 5 Gbps (and ports still get VBUS if off at boot). */
void power_cycle_vbus() noexcept {
    MmioRegion gpio4;
    if (!gpio4.map(kGpio4Phys, 0x100u)) return;
    const uint32_t dr = gpio4.rd32(0x00u);
    const uint32_t ddr = gpio4.rd32(0x08u);
    const bool was_on = (ddr & kGpio4VbusBit) != 0u && (dr & kGpio4VbusBit) != 0u;
    gpio4.wr32(0x08u, (kGpio4VbusBit << 16) | kGpio4VbusBit); /* output */
    if (was_on) {
        gpio4.wr32(0x00u, kGpio4VbusBit << 16); /* VBUS OFF */
        kpi_IOSleep(150u);
    }
    gpio4.wr32(0x00u, (kGpio4VbusBit << 16) | kGpio4VbusBit); /* VBUS ON */
    kpi_IOSleep(50u);
    klog("[RK3588-USB] %s vcc5v0_host (GPIO4_B0)\n", was_on ? "power-cycled" : "enabled");
}

uint64_t probe_kernel_pa(const void *va) noexcept {
    uint64_t par = 1ULL;
    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1\n" : "=r"(par) : "r"(va) : "memory");
    if (par & 1ULL) return 0ULL;
    return (par & 0x0000FFFFFFFFF000ULL) | (reinterpret_cast<uintptr_t>(va) & 0xFFFULL);
}

void apply_dwc3_quirks(MmioRegion &m, uint32_t idx) noexcept {
    m.wr32(kDwc3Guctl1, apply_guctl1_quirks(m.rd32(kDwc3Guctl1)));
    m.wr32(kDwc3Gusb2PhyCfg, apply_gusb2phycfg_quirks(m.rd32(kDwc3Gusb2PhyCfg)));
    m.wr32(kDwc3Gusb3PipeCtl, apply_gusb3pipectl_quirks(m.rd32(kDwc3Gusb3PipeCtl), idx));
}

void pulse_u2phy1_reset(MmioRegion &pmu1cru) noexcept {
    pmu1cru.wr32(kPmu1CruSoftrstCon04, (kSrstOtgPhyU3_1Bit << 16) | kSrstOtgPhyU3_1Bit);
    kpi_IODelay(10u);
    pmu1cru.wr32(kPmu1CruSoftrstCon04, kSrstOtgPhyU3_1Bit << 16);
    kpi_IODelay(200u);
}

/* Power on u2phy1 (usb_host1_xhci USB 2.0/1.1 PHY) analog block via USB2PHY1_GRF_CON2[13] siddq = 0
 * (RK3588 TRM Part 1 p.946) followed by PMU1CRU_SOFTRST_CON04[8] srst_otgphy_u3_1 reset pulse (p.354). */
void resume_u2phy1() noexcept {
    MmioRegion grf;
    MmioRegion pmu1cru;
    if (!grf.map(kU2Phy1GrfPhys, 0x100u)) return;
    const bool have_cru = pmu1cru.map(kPmu1CruPhys, 0x1000u);
    const uint32_t con2_before = grf.rd32(0x0008u);

    grf.wr32(0x0008u, 1u << 29); /* CON2[13] siddq = 0 (TRM Part 1 p.946) */
    if (have_cru) pulse_u2phy1_reset(pmu1cru);
    kpi_IODelay(2000u);

    klog("[RK3588-USB] u2phy1 resumed: con2=%#x->%#x (rst=%u)\n", con2_before, grf.rd32(0x0008u),
         have_cru ? 1u : 0u);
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
    for (uint32_t c = 0u; c < kFunctions; ++c)
        polled = polled || (g_hc[c].online && g_hc[c].poll_only);
    const uint32_t step = polled ? 1u : kWatchdogMs;
    bool stale[kFunctions] = {};
    uint32_t ms = 0u, next = 0u;
    for (;;) {
        if (__atomic_load_n(&g_quiescing, __ATOMIC_ACQUIRE) != 0u) break;
        for (uint32_t c = 0u; c < kFunctions; ++c) {
            Controller &hc = g_hc[c];
            if (!__atomic_load_n(&hc.online, __ATOMIC_ACQUIRE)) continue;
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
            for (uint32_t c = 0u; c < kFunctions; ++c)
                if (__atomic_load_n(&g_hc[c].online, __ATOMIC_ACQUIRE)) dump_state(c, ms);
            ++next;
        }
        kpi_IOSleep(step);
        ms += step;
    }
    __atomic_store_n(&g_watchdog_running, 0u, __ATOMIC_RELEASE);
    kpi_IOExitThread();
}

bool bring_up(Mode mode, const void *msi_frame_va) {
    if (__atomic_load_n(&g_quiescing, __ATOMIC_ACQUIRE) != 0u) return false;
    MmioRegion pmu{};
    if (!pmu.map(rk3588_power::kPmuPhys, 0x10000u)) {
        klog("[RK3588-USB] PMU @ %#x map failed; USB 3.0 offline\n", rk3588_power::kPmuPhys);
        return false;
    }
    const uint32_t repair = pmu.rd32(rk3588_power::kPmuRepairStatus);
    const uint32_t idle = pmu.rd32(rk3588_power::kPmuIdleStatus);
    if (!rk3588_power::reachable(rk3588_power::kUsb, repair, idle)) {
        klog("[RK3588-USB] PD_USB not reachable (bisr4=%#x idle0=%#x); USB 3.0 offline\n", repair, idle);
        return false;
    }

    const uint64_t kernel_pa = probe_kernel_pa(msi_frame_va);
    resume_u2phy1();
    bool any = false;
    for (uint32_t c = 0u; c < kFunctions; ++c) {
        if (__atomic_load_n(&g_quiescing, __ATOMIC_ACQUIRE) != 0u) break;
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
        const XhciCaps caps = probe_xhci(hc.mmio);
        if (!caps.valid() || caps.runtime > kMaxRuntimeOffset) {
            klog("[RK3588-USB] xHCI%u (%s) @ %#llx unusable (cap0=%#010x hcc1=%#010x gctl=%#010x); offline\n",
                 c, kControllers[c].name, static_cast<unsigned long long>(kControllers[c].phys), cap0, hcc1,
                 gctl0);
            continue;
        }
        if (!ac64) {
            if (kernel_pa == 0ULL || kernel_pa >= kDma32Limit) {
                klog("[RK3588-USB] xHCI%u (%s) DWC3 %#010x xHCI %#06x is 32-bit DMA only (AC64=0) and "
                     "kernel PA %#llx >= 4 GiB; requires RAM below 4 GiB until a 32-bit bounce pool is "
                     "added\n",
                     c, kControllers[c].name, caps.synopsys, caps.version,
                     static_cast<unsigned long long>(kernel_pa));
                continue;
            }
            dma_mark_32bit_only();
        }
        if (caps.dwc3()) apply_dwc3_quirks(hc.mmio, c);

        hc.op_off = caps.operational;
        hc.rt_off = caps.runtime;
        const uint32_t sts0 = hc.mmio.rd32(hc.op_off + 0x04u);
        if (!prepare_xhci_handoff(hc.mmio, caps, kpi_IODelay)) {
            klog("[RK3588-USB] xHCI%u (%s): firmware handoff failed (cmd=%#x sts=%#x); offline\n", c,
                 kControllers[c].name, hc.mmio.rd32(hc.op_off), hc.mmio.rd32(hc.op_off + 0x04u));
            continue;
        }
        hc.poll_only = (mode == Mode::poll);
        __atomic_store_n(&hc.online, true, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&g_quiescing, __ATOMIC_SEQ_CST) != 0u) {
            if (__atomic_exchange_n(&hc.online, false, __ATOMIC_ACQ_REL))
                (void)halt_xhci(hc.mmio, hc.op_off, kpi_IODelay);
            break;
        }
        any = true;
        klog("[RK3588-USB] xHCI%u (%s) @ %#llx DWC3 %#010x xHCI %#06x %s -> INTID %u (%s); USBSTS %#x -> "
             "%#x\n",
             c, kControllers[c].name, static_cast<unsigned long long>(kControllers[c].phys), caps.synopsys,
             caps.version, ac64 ? "64b" : "32b", kControllers[c].intid,
             hc.poll_only ? "polled" : "GIC-600 SPI level", sts0, hc.mmio.rd32(hc.op_off + 0x04u));
    }
    if (!any || __atomic_load_n(&g_quiescing, __ATOMIC_ACQUIRE) != 0u) return false;

    power_cycle_vbus();

    if (!g_gicd.map(kGicdPhys, 0x1000u)) {
        klog("[RK3588-USB] cannot map GICD @ %#llx; watchdog disabled\n",
             static_cast<unsigned long long>(kGicdPhys));
    } else if (__atomic_load_n(&g_quiescing, __ATOMIC_ACQUIRE) == 0u) {
        __atomic_store_n(&g_watchdog_running, 1u, __ATOMIC_RELEASE);
        if (!kpi_IOCreateThread(watchdog, nullptr))
            __atomic_store_n(&g_watchdog_running, 0u, __ATOMIC_RELEASE);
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

void quiesce() noexcept {
    __atomic_store_n(&g_quiescing, 1u, __ATOMIC_SEQ_CST);
    for (uint32_t i = 0u; i < 100u && __atomic_load_n(&g_watchdog_running, __ATOMIC_ACQUIRE) != 0u; ++i)
        kpi_IOSleep(2u);
    for (uint32_t c = 0u; c < kFunctions; ++c) {
        Controller &hc = g_hc[c];
        if (!__atomic_exchange_n(&hc.online, false, __ATOMIC_ACQ_REL)) continue;
        if (!halt_xhci(hc.mmio, hc.op_off, kpi_IODelay))
            klog("[RK3588-USB] xHCI%u (%s): HCHalted timeout during quiesce\n", c, kControllers[c].name);
    }
}

} // namespace malum::rk3588_usb3

using namespace malum;
using namespace malum::rk3588_usb3;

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
    const auto addr = Bridge::decode(space, 0u);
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

__asm__(".pushsection .text.malum_hooks,\"ax\"\n"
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
        /* RK3588 DWC3 uses level-triggered GIC-600 SPIs (no MSI-X ack needed). */
        ".globl malum_apple_usb_interrupt_hook\n"
        "malum_apple_usb_interrupt_hook:\n"
        "  b    kpi_AppleUSBXHCI_interruptOccurred + 4\n"
        ".popsection\n");
