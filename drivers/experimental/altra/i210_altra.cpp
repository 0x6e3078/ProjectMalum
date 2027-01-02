// SPDX-License-Identifier: MIT
/* Gives an Intel I210 to Apple's AppleEthernetE1000, on the PCI bridge that usb_altra.cpp answers for.
 *
 * Only if the device tree names the port (altra_machine.py --i210). It also needs the boot-arg skmem_drv_buf_seg_size=16384, which the
 * packer adds: XNU gives the driver one physical address for each segment of packet buffers, and only an IOMMU would make a
 * segment of several pages contiguous. */

#include "i210_altra.hpp"
#include "i210_function_altra.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

extern "C" malum::IOReturn
kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(void *resolver, void *nub,
                                                                  uint32_t *vectors, uint32_t count);

using namespace malum;

namespace {

/* "malum-altra-i210" in the device tree's /defaults, from altra_boot_data.py */
struct Place {
    uint64_t ecam, smmu;
    uint64_t root_port, function; /* offsets in `ecam` */
    uint64_t root_port_id;
    uint64_t bar;
    uint64_t intid; /* one that no device uses */
    uint64_t gicd;
    uint64_t boot_mpidr;
};
static_assert(sizeof(Place) == 72u);

constexpr uint32_t kIspendr = 0x200u, kIrouter = 0x6000u; /* GICD, Arm IHI 0069, 12.9 */
/* The heads of the first receive and send ring (FreeBSD, sys/dev/e1000/e1000_regs.h) */
constexpr uint32_t kReceiveHead = 0x2810u, kSendHead = 0x3810u;

Place g_place;
i210_altra::Function g_function;
MmioRegion g_config, g_registers, g_gicd;

IOService *copy_nub() noexcept {
    const auto object = [](auto *p) noexcept { return reinterpret_cast<OSObject *>(p); };
    OSDictionary *match = kpi_IOService_serviceMatching("IOPCIDevice", nullptr);
    OSObject *properties = kpi_OSDictionary_withCapacity(1u);
    OSObject *where = kpi_OSString_withCString("0:2:0");
    IOService *nub = nullptr;
    if (match && properties && where && kpi_OSDictionary_setObject(properties, "pcidebug", where) &&
        kpi_OSDictionary_setObject(object(match), "IOPropertyMatch", properties))
        nub = kpi_IOService_copyMatchingService(match);
    if (where) kpi_OSObject_release(where);
    if (properties) kpi_OSObject_release(properties);
    if (match) kpi_OSObject_release(object(match));
    return nub;
}

/* No PCI interrupt reaches the kernel yet (usb_altra.cpp), so one is made pending by hand. Apple's driver does nothing if the chip
 * has no cause for it. It runs in user space, so it starts long after macOS has found the port. */
void raise_interrupts(void *) {
    IOService *nub = nullptr;
    for (uint32_t i = 0u; i < 600u && !(nub = copy_nub()); ++i)
        kpi_IOSleep(100u);
    if (!nub) {
        klog("[MALUM-I210] macOS doesn't list the port\n");
        return;
    }
    auto vector = static_cast<uint32_t>(g_place.intid);
    const IOReturn result =
        kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(nullptr, nub, &vector, 1u);
    kpi_OSObject_release(reinterpret_cast<OSObject *>(nub));
    if (result != kIOReturnSuccess) {
        klog("[MALUM-I210] no interrupt for the port: 0x%x\n", result);
        return;
    }
    klog("[MALUM-I210] ready for Apple's driver\n");
    /* Otherwise busy programs hold it up. */
    if (make_current_thread_realtime(2000u, 500u) != 0) klog("[MALUM-I210] no real-time thread\n");
    i210_altra::Pace pace;
    for (;;) {
        if (pace.busy())
            udelay(i210_altra::kTickUs);
        else
            kpi_IOSleep(1u);
        if (pace.next(g_registers.rd32(kReceiveHead), g_registers.rd32(kSendHead)))
            g_gicd.wr32(kIspendr + vector / 32u * 4u, 1u << vector % 32u);
    }
}

bool open_port() noexcept {
    Place &at = g_place;
    if (!kpi_PE_get_default("malum-altra-i210", &at, sizeof(at))) return false;
    if (at.ecam == 0u || at.intid < 32u || at.intid > 1019u) return false;
    MmioRegion smmu{}, port{};
    if (!smmu.map(at.smmu, 0x1000u) || !port.map(at.ecam + at.root_port, 0x1000u)) return false;
    const uint32_t cr0 = smmu.rd32(pci_altra::kSmmuCr0), gbpa = smmu.rd32(pci_altra::kSmmuGbpa);
    if (!pci_altra::smmu_passes(cr0, gbpa)) {
        klog("[MALUM-I210] the SMMU would translate or block DMA: CR0=0x%x GBPA=0x%x\n", cr0, gbpa);
        return false;
    }
    /* Asked first, as a function that isn't there may answer with an SError. */
    const uint32_t port_id = port.rd32(0u), buses = port.rd32(0x18u);
    if (port_id != at.root_port_id || (buses >> 8 & 0xFFu) != (at.function >> 20 & 0xFFu)) {
        klog("[MALUM-I210] another root port than expected: id=0x%x buses=0x%x\n", port_id, buses);
        return false;
    }
    if (!g_config.map(at.ecam + at.function, 0x1000u)) return false;
    const auto config = [](uint32_t offset) noexcept { return g_config.rd32(offset); };
    const uint32_t id = config(0u), bar = config(0x10u), express = pci_altra::express_capability(config);
    if (id != i210_altra::kId || bar != at.bar || express == 0u) {
        klog("[MALUM-I210] another port than expected: id=0x%x BAR0=0x%x\n", id, bar);
        return false;
    }
    /* The root ports snoop the processor's caches, but not for requests with No Snoop set. */
    const uint32_t control = express + pci_altra::kDeviceControl;
    g_config.wr32(control, pci_altra::without_no_snoop(config(control)) & ~pci_altra::kRelaxedOrdering);
    if ((config(control) & (pci_altra::kNoSnoop | pci_altra::kRelaxedOrdering)) != 0u) {
        klog("[MALUM-I210] the port keeps No Snoop or relaxed ordering on\n");
        return false;
    }
    if (!g_registers.map(at.bar, 0x4000u) || !g_gicd.map(at.gicd, 0x10000u)) return false;
    g_function.describe(config, express);
    port.wr32(pci_altra::kCommand, pci_altra::command_value(port.rd32(pci_altra::kCommand), true));
    g_config.wr32(pci_altra::kCommand, g_function.command());
    /* The kernel never writes the routing registers, and its CPU numbers aren't the ones that the GIC knows. */
    const auto route = static_cast<uint32_t>(kIrouter + 8u * at.intid);
    g_gicd.wr32(route + 4u, static_cast<uint32_t>(at.boot_mpidr >> 32));
    g_gicd.wr32(route, static_cast<uint32_t>(at.boot_mpidr));
    kpi_IOCreateThread(raise_interrupts, nullptr);
    return true;
}

/* Apple's bridge asks for the configuration space before any driver starts. */
bool ready() noexcept {
    static int state; /* 0 not yet, 1 ready, -1 not usable */
    if (state == 0) state = open_port() ? 1 : -1;
    return state == 1;
}

} // namespace

namespace malum::i210_altra {

uint32_t read(uint32_t space, uint32_t offset, uint32_t width) noexcept {
    return ready() ? g_function.read(usb_altra::Bridge::at(space, offset), width)
                   : usb_altra::Bridge::ones(width);
}

void write(uint32_t space, uint32_t offset, uint32_t width, uint32_t value) noexcept {
    if (!ready()) return;
    g_function.write(usb_altra::Bridge::at(space, offset), width, value);
    g_config.wr32(pci_altra::kCommand, g_function.command());
}

} // namespace malum::i210_altra
