// SPDX-License-Identifier: MIT
/* An NVMe drive behind one of the Altra's PCI Express root ports, the chip's part of the driver: nvme_drive_code.hpp has the rest.
 * UEFI has started the link and given the drive its addresses, and that is used as it is. Nothing here writes to the root port
 * or the SMMU.
 *
 * Read-only, unless the device tree has the drive's serial number: macOS sees a write-protected drive, and no command that
 * changes anything on it gets there. */

#include "device_memory.hpp"
#include "malum_platform.hpp"
#include "pci_altra.hpp"
#include "vma2_kpi.hpp"

#define MALUM_NVME_LOG "[MALUM-NVME]"

namespace malum::nvme {

namespace chip {
inline constexpr const char *kControllerClass = "MalumNVMeController";
inline constexpr const char *kDriveClass = "MalumNVMe";
inline constexpr const char *kProduct = "NVMe drive"; /* for a drive without a name */
inline constexpr const char *kInfo = "Altra PCIe NVMe";
inline constexpr const char *kHmbBootArg = "malum_nvme_hmb_mb";
inline constexpr uint64_t kMaxDramPhys = platform::kPhysicalEnd;
inline constexpr bool kReadOnly = true;
inline bool may_write(const char *serial) noexcept {
    char named[pci_altra::kSerialBytes]{};
    if (!kpi_PE_get_default("malum-altra-nvme-writes", named, sizeof(named))) return false;
    const bool same = pci_altra::same_serial(named, serial);
    klog(MALUM_NVME_LOG " writing is %s\n",
         same ? "on: this is the drive that may change" : "off: another serial number than expected");
    return same;
}
inline void busy() noexcept {}
} // namespace chip

namespace {

struct DriveConfig {
    MmioRegion &rc; /* the drive's own configuration space */
    uint32_t read(uint32_t at) noexcept { return rc.rd32(at); }
    void write(uint32_t at, uint32_t value) noexcept { rc.wr32(at, value); }
};

} // namespace

} // namespace malum::nvme

#include "nvme_drive_code.hpp"

namespace malum::nvme {

namespace {

/* Without bus mastering the drive can't start another access to memory; the read makes sure that the write has arrived. */
DeviceDone stop_controller_dma(NvmeDriver &d) noexcept {
    d.bar0.wr32(kRegCc, 0u);
    (void)wait_csts_ready(d, false);
    d.rc.wr32(pci_altra::kCommand, pci_altra::command_value(d.rc.rd32(pci_altra::kCommand), false));
    return DeviceDone::when((d.rc.rd32(pci_altra::kCommand) & pci_altra::kBusMaster) == 0u);
}

/* "malum-altra-nvme" in the device tree's /defaults, from altra_boot_data.py */
struct Place {
    uint64_t ecam;      /* the PCI segment's configuration space (ACPI MCFG) */
    uint64_t smmu;      /* the SMMUv3 in front of it (ACPI IORT) */
    uint64_t root_port; /* offsets of the two functions in `ecam` */
    uint64_t drive;
    uint64_t
        root_port_id; /* vendor and device: another one means another machine, or a card that has moved */
};
static_assert(sizeof(Place) == 40u);

} // namespace

const char *setup_interrupt(NvmeDriver &) noexcept {
    return "no interrupt on this chip yet";
}

static bool find_drive(Endpoint &ep) noexcept {
    Place at{};
    if (!kpi_PE_get_default("malum-altra-nvme", &at, sizeof(at)) || at.ecam == 0u || at.smmu == 0u ||
        at.drive == 0u) {
        klog(MALUM_NVME_LOG " the device tree names no drive\n");
        return false;
    }
    MmioRegion smmu{}, port{}, drive{};
    if (!smmu.map(at.smmu, 0x1000u) || !port.map(at.ecam + at.root_port, 0x1000u)) return false;
    const uint32_t cr0 = smmu.rd32(pci_altra::kSmmuCr0), gbpa = smmu.rd32(pci_altra::kSmmuGbpa);
    if (!pci_altra::smmu_passes(cr0, gbpa)) {
        klog(MALUM_NVME_LOG " the SMMU would translate or block DMA: CR0=0x%x GBPA=0x%x\n", cr0, gbpa);
        return false;
    }
    /* Asked first, as a function that isn't there may answer with an SError. */
    const uint32_t port_id = port.rd32(0u), buses = port.rd32(0x18u);
    if (port_id != at.root_port_id || (buses >> 8 & 0xFFu) != (at.drive >> 20 & 0xFFu)) {
        klog(MALUM_NVME_LOG " another root port than expected: id=0x%x buses=0x%x\n", port_id, buses);
        return false;
    }
    if (!drive.map(at.ecam + at.drive, 0x1000u)) return false;
    const auto config = [&drive](uint32_t offset) noexcept { return drive.rd32(offset); };
    const uint32_t id = config(0u), type = config(0x08u) >> 8, low = config(0x10u);
    const uint64_t bar = static_cast<uint64_t>(config(0x14u)) << 32 | (low & ~0xFu);
    const uint32_t express = pci_altra::express_capability(config);
    if (type != 0x010802u || (low & 7u) != 4u || bar == 0u || express == 0u) {
        klog(MALUM_NVME_LOG " no NVMe drive there: id=0x%x class=0x%x BAR0=0x%llx\n", id, type, bar);
        return false;
    }
    /* The root ports snoop the processor's caches, but not for requests with No Snoop set. */
    const uint32_t control = express + pci_altra::kDeviceControl;
    drive.wr32(control, pci_altra::without_no_snoop(config(control)));
    drive.wr32(pci_altra::kCommand, pci_altra::command_value(config(pci_altra::kCommand), true));
    if ((config(control) & pci_altra::kNoSnoop) != 0u) {
        klog(MALUM_NVME_LOG " the drive keeps No Snoop on\n");
        return false;
    }
    const uint32_t link = config(express + pci_altra::kLinkControlStatus) >> 16;
    ep = {.rc = drive,
          .bar0_pa = bar,
          .irq_wanted = false,
          .id = id,
          .link_gen = static_cast<uint8_t>(link & 0xFu),
          .link_width = static_cast<uint8_t>(link >> 4 & 0x3Fu),
          .mps_bytes = 0u,
          .mrrs_bytes = 0u,
          .ext_tag = false,
          .aspm = 0u};
    return true;
}

} // namespace malum::nvme
