// SPDX-License-Identifier: MIT
/* Gives a PCI Express xHCI controller to Apple's AppleUSBXHCIPCI, as docs/APPLE-USB-STACK.md describes: Apple's bridge for virtual
 * machines gets its configuration space from here. DMA is coherent and uses physical addresses, so nothing else is patched.
 *
 * Only with a kernel made with --apple-usb-coherent and a device tree that names the controller (altra_machine.py --usb). */

#include "i210_altra.hpp"
#include "malum_platform.hpp"
#include "pci_altra.hpp"
#include "usb_bridge_altra.hpp"
#include "vma2_kpi.hpp"

extern "C" malum::IOReturn
kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(void *resolver, void *nub,
                                                                  uint32_t *vectors, uint32_t count);

using namespace malum;

namespace {

/* "malum-altra-usb" in the device tree's /defaults, from altra_boot_data.py */
struct Place {
    uint64_t ecam, smmu;
    uint64_t root_port, function; /* offsets in `ecam` */
    uint64_t root_port_id, id;
    uint64_t bar;
    uint64_t intid; /* of its INTA */
    uint64_t gicd;
    uint64_t boot_mpidr;
};
static_assert(sizeof(Place) == 80u);

constexpr uint32_t kIspendr = 0x200u, kIrouter = 0x6000u; /* GICD, Arm IHI 0069, 12.9 */
constexpr uint32_t kMostRuntime = 0x8000u;
/* AppleVirtualPlatformPCIEMSIController panics unless bit 31 is set. The function has no MSI capability, so that the vectors are
 * never used. */
constexpr uint32_t kMsiTyper = 0x80000000u | 1000u << 16 | 8u;

Place g_place;
usb_altra::Bridge g_bridge;
MmioRegion g_config, g_xhci, g_gicd;
uint32_t g_op, g_runtime;

bool open_config() noexcept {
    Place &at = g_place;
    if (!kpi_PE_get_default("malum-altra-usb", &at, sizeof(at)) || at.ecam == 0u || at.intid < 32u ||
        at.intid > 1019u) {
        klog("[MALUM-AUSB] the device tree names no USB controller\n");
        return false;
    }
    MmioRegion smmu{}, port{};
    if (!smmu.map(at.smmu, 0x1000u) || !port.map(at.ecam + at.root_port, 0x1000u)) return false;
    const uint32_t cr0 = smmu.rd32(pci_altra::kSmmuCr0), gbpa = smmu.rd32(pci_altra::kSmmuGbpa);
    if (!pci_altra::smmu_passes(cr0, gbpa)) {
        klog("[MALUM-AUSB] the SMMU would translate or block DMA: CR0=0x%x GBPA=0x%x\n", cr0, gbpa);
        return false;
    }
    /* Asked first, as a function that isn't there may answer with an SError. */
    const uint32_t port_id = port.rd32(0u), buses = port.rd32(0x18u);
    if (port_id != at.root_port_id || (buses >> 8 & 0xFFu) != (at.function >> 20 & 0xFFu)) {
        klog("[MALUM-AUSB] another root port than expected: id=0x%x buses=0x%x\n", port_id, buses);
        return false;
    }
    if (!g_config.map(at.ecam + at.function, 0x1000u)) return false;
    const uint32_t id = g_config.rd32(0u), type = g_config.rd32(0x08u), bar = g_config.rd32(0x10u);
    const uint32_t high = (bar & 4u) != 0u ? g_config.rd32(0x14u) : 0u;
    if (id != at.id || type >> 8 != 0x0C0330u || (bar & ~0xFu) != at.bar || high != 0u) {
        klog("[MALUM-AUSB] another controller than expected: id=0x%x class=0x%x BAR0=0x%x:%x\n", id,
             type >> 8, high, bar);
        return false;
    }
    g_bridge.describe(id, type, bar & ~0xFu, g_config.rd32(0x2Cu));
    return true;
}

/* Apple's bridge reads the configuration space before AppleUSBXHCIPCI starts. */
bool ready() noexcept {
    static int state; /* 0 not yet, 1 ready, -1 not usable */
    if (state == 0) state = open_config() ? 1 : -1;
    return state == 1;
}

uint32_t config_read(uint32_t space, uint32_t offset, uint32_t width) noexcept {
    if (i210_altra::ours(space)) return i210_altra::read(space, offset, width);
    return ready() ? g_bridge.read(space, offset, width) : usb_altra::Bridge::ones(width);
}

void config_write(uint32_t space, uint32_t offset, uint32_t width, uint32_t value) noexcept {
    if (i210_altra::ours(space)) return i210_altra::write(space, offset, width, value);
    if (ready()) g_bridge.write(space, offset, width, value);
}

/* The controller's own interrupt doesn't reach the kernel yet. So it is made pending by hand when there is something to do, and
 * Apple's handler runs as usual. */
void raise_interrupts(void *) {
    const auto word = static_cast<uint32_t>(kIspendr + g_place.intid / 32u * 4u);
    for (;;) {
        kpi_IOSleep(1u);
        if (usb_altra::wants_interrupt(g_xhci.rd32(g_op), g_xhci.rd32(g_runtime + 0x20u)))
            g_gicd.wr32(word, 1u << g_place.intid % 32u);
    }
}

bool wait_for(uint32_t reg, uint32_t mask, uint32_t value, uint32_t ms) noexcept {
    for (; (g_xhci.rd32(reg) & mask) != value; --ms) {
        if (ms == 0u) return false;
        kpi_IOSleep(1u);
    }
    return true;
}

bool bring_up() noexcept {
    if (!ready() || !g_gicd.map(g_place.gicd, 0x10000u)) return false;
    /* The root ports snoop the processor's caches, but not for requests with No Snoop set. */
    const auto config = [](uint32_t offset) noexcept { return g_config.rd32(offset); };
    const uint32_t express = pci_altra::express_capability(config);
    if (express == 0u) return false;
    const uint32_t control = express + pci_altra::kDeviceControl;
    g_config.wr32(control, pci_altra::without_no_snoop(config(control)));
    g_config.wr32(pci_altra::kCommand, pci_altra::command_value(config(pci_altra::kCommand), true));
    if ((config(control) & pci_altra::kNoSnoop) != 0u) {
        klog("[MALUM-AUSB] the controller keeps No Snoop on\n");
        return false;
    }
    if (!g_xhci.map(g_place.bar, kMostRuntime + 0x40u)) return false;
    const uint32_t first = g_xhci.rd32(0u);
    g_op = first & 0xFFu;
    g_runtime = g_xhci.rd32(0x18u) & ~0x1Fu;
    if (first == 0xFFFFFFFFu || g_op < 0x20u || g_runtime == 0u || g_runtime > kMostRuntime ||
        (g_xhci.rd32(0x10u) & 1u) == 0u) { /* AC64: all RAM is above 4 GiB */
        klog("[MALUM-AUSB] not a usable xHCI controller: 0x%x\n", first);
        return false;
    }
    /* AppleUSBXHCI can't halt a controller that it didn't start. xHCI 1.2, 5.4.1: stop, wait for HCHalted, reset. */
    g_xhci.wr32(g_op, g_xhci.rd32(g_op) & ~1u);
    if (!wait_for(g_op + 4u, 1u, 1u, 100u)) {
        klog("[MALUM-AUSB] the controller doesn't stop\n");
        return false;
    }
    g_xhci.wr32(g_op, 2u);
    if (!wait_for(g_op, 2u, 0u, 1000u) || !wait_for(g_op + 4u, 1u << 11, 0u, 1000u)) {
        klog("[MALUM-AUSB] the controller's reset doesn't end\n");
        return false;
    }
    /* The kernel never writes the routing registers, and its CPU numbers aren't the ones that the GIC knows. */
    const auto route = static_cast<uint32_t>(kIrouter + 8u * g_place.intid);
    g_gicd.wr32(route + 4u, static_cast<uint32_t>(g_place.boot_mpidr >> 32));
    g_gicd.wr32(route, static_cast<uint32_t>(g_place.boot_mpidr));
    klog("[MALUM-AUSB] xHCI %x.%x, id=0x%x\n", first >> 24, first >> 20 & 0xFu,
         static_cast<uint32_t>(g_place.id));
    return true;
}

} // namespace

/* Apple's bridge wants an MSI frame in the GIC. altra_boot_data.py points it here. */
extern "C" __attribute__((section(".rodata.malum_msi_frame"), aligned(16384), used))
const uint32_t malum_apple_usb_msi_frame[4096] = {0u, 0u, kMsiTyper};

#define MALUM_HOOK __attribute__((section(".text.malum_hooks"), used))

extern "C" MALUM_HOOK uint32_t malum_apple_usb_cfg_read32(void *, uint32_t space, uint32_t offset) {
    return config_read(space, offset & 0xFCu, 4u);
}
extern "C" MALUM_HOOK uint32_t malum_apple_usb_cfg_read16(void *, uint32_t space, uint32_t offset) {
    return config_read(space, offset & 0xFEu, 2u);
}
extern "C" MALUM_HOOK uint32_t malum_apple_usb_cfg_read8(void *, uint32_t space, uint32_t offset) {
    return config_read(space, offset, 1u);
}
extern "C" MALUM_HOOK void malum_apple_usb_cfg_write32(void *, uint32_t space, uint32_t offset,
                                                       uint32_t value) {
    config_write(space, offset & 0xFCu, 4u, value);
}
extern "C" MALUM_HOOK void malum_apple_usb_cfg_write16(void *, uint32_t space, uint32_t offset,
                                                       uint32_t value) {
    config_write(space, offset & 0xFEu, 2u, value);
}
extern "C" MALUM_HOOK void malum_apple_usb_cfg_write8(void *, uint32_t space, uint32_t offset,
                                                      uint32_t value) {
    config_write(space, offset, 1u, value);
}

extern "C" MALUM_HOOK IOReturn malum_apple_usb_resolve_irq(void *, void *, uint32_t device, uint32_t pin,
                                                           uint32_t *irq) {
    if (!irq) return kIOReturnBadArgument;
    if (device != 0u || pin != 0u || !ready()) return kIOReturnUnsupported;
    *irq = static_cast<uint32_t>(g_place.intid);
    return kIOReturnSuccess;
}

/* Runs first in AppleUSBXHCIPCI::start. Nobody else gives the PCI device its interrupt here; setDeviceInterrupts() ignores its first
 * argument (apple_usb_patches.py checks that). */
extern "C" MALUM_HOOK bool malum_apple_usb_prestart(void *, void *nub) {
    if (!bring_up()) {
        klog("[MALUM-AUSB] Apple's driver doesn't get the controller\n");
        return false;
    }
    auto vector = static_cast<uint32_t>(g_place.intid);
    if (kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(nullptr, nub, &vector, 1u) !=
        kIOReturnSuccess)
        return false;
    static bool running;
    if (!running) kpi_IOCreateThread(raise_interrupts, nullptr);
    running = true;
    return true;
}

__asm__(".pushsection .text.malum_hooks,\"ax\"\n"
        ".p2align 2\n"
        ".globl malum_apple_usb_xhcipci_start_hook\n"
        "malum_apple_usb_xhcipci_start_hook:\n"
        "  stp  x29, x30, [sp, #-32]!\n"
        "  mov  x29, sp\n"
        "  stp  x0, x1, [sp, #16]\n"
        "  bl   malum_apple_usb_prestart\n"
        "  tbz  w0, #0, 1f\n"
        "  ldp  x0, x1, [sp, #16]\n"
        "  ldp  x29, x30, [sp], #32\n"
        "  b    kpi_AppleUSBXHCIPCI_start + 4\n"
        "1:\n"
        "  mov  w0, #0\n"
        "  ldp  x29, x30, [sp], #32\n"
        "  ret\n"
        ".popsection\n");
