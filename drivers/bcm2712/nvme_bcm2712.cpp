/* Clean-room BCM2712 PCIe1 x1 Root Complex & NVMe 1.4+ Storage Driver (`MalumPi5NVMe`), the chip's part.
 *
 * Implements native PCIe1 link/ECAM bring-up, proven BCM2712 RC_BAR4+UBUS inbound DMA, taking the drive's access to
 * memory away, and its interrupt. All that is NVMe and not this chip is in nvme_drive_code.hpp.
 */

#include "nvme_drive.hpp"
#include "boot_device.hpp"
#include "device_memory.hpp"
#include "irq_kernel.hpp"
#include "led_bcm2712.hpp"
#include "malum_platform.hpp"
#include "nvme_msix.hpp"
#include "nvme_option.hpp"
#include "pcie_bcm2712.hpp"
#include "pcie_errors.hpp"
#include "rp1_msi.hpp"
#include "vma2_kpi.hpp"

#define MALUM_NVME_LOG "[PI5-NVME]"
#define MALUM_NVME_LINK_LOG 1

namespace malum::nvme {

namespace chip {
inline constexpr const char *kControllerClass = "MalumPi5NVMeController";
inline constexpr const char *kDriveClass = "MalumPi5NVMe";
inline constexpr const char *kProduct = "BCM2712 NVMe"; /* for a drive without a name */
inline constexpr const char *kInfo = "BCM2712 PCIe1 NVMe";
inline constexpr const char *kHmbBootArg = "pi5_nvme_hmb_mb";
inline constexpr uint64_t kMaxDramPhys = 0x400000000ULL; /* 16 GiB: above every Pi 5's RAM */
inline constexpr bool kReadOnly = false;
inline bool may_write(const char *) noexcept {
    return true;
}
inline void busy() noexcept {
    led::activity();
}
} // namespace chip

namespace {

inline constexpr uint32_t kPcieStatusPhylinkup = (1u << 4);
inline constexpr uint32_t kPcieStatusDlActive = (1u << 5);
inline constexpr uint32_t kPciBusMaster = 1u << 2; /* PCI Command register */
inline constexpr uint32_t kPciIntxDisable = 1u << 10;
inline constexpr uint32_t kPcieCapLinkStatusOff = 0xBCu;

/* The drive's configuration space, for nvme_msix.hpp. */
struct DriveConfig {
    MmioRegion &rc;
    uint32_t read(uint32_t off) noexcept { return pcie::ep_rd32(rc, static_cast<uint16_t>(off)); }
    void write(uint32_t off, uint32_t v) noexcept { pcie::ep_wr32(rc, static_cast<uint16_t>(off), v); }
};

} // namespace

} // namespace malum::nvme

#include "nvme_drive_code.hpp"

namespace malum::nvme {

namespace {

namespace diag {

/* The Pi's end of the link. Its configuration space is at the start of the controller's registers. */
struct RootConfig {
    MmioRegion &rc;
    uint32_t read(uint32_t off) noexcept { return rc.rd32(off); }
    void write(uint32_t off, uint32_t v) noexcept { rc.wr32(off, v); }
};

struct Link {
    uint32_t status; /* the controller's own */
    pcie::LinkErrors pi, drive;
    uint32_t minutes, minutes_with_signal_errors;
    bool started;
} g_link{};

/* The drive is asked only while the link is up. */
void read_link(NvmeDriver &d, bool clear) noexcept {
    constexpr uint32_t kUp = kPcieStatusPhylinkup | kPcieStatusDlActive;
    RootConfig root{d.rc};
    DriveConfig drive{d.rc};
    g_link.status = d.rc.rd32(platform::kPcieMiscPcieStatus);
    g_link.pi = pcie::link_errors(root, clear);
    g_link.drive = (g_link.status & kUp) == kUp ? pcie::link_errors(drive, clear) : pcie::LinkErrors{};
}

void link(NvmeDriver &d, bool again) noexcept {
    if (!again) read_link(d, false);
    const auto &p = g_link.pi, &v = g_link.drive;
    klog("[PI5-NVME] PCIe status=0x%08x; Pi: link 0x%04x dev 0x%04x corr 0x%08x uncorr 0x%08x; "
         "drive%s: link 0x%04x dev 0x%04x corr 0x%08x uncorr 0x%08x; signal errors in %u of %u minutes\n",
         g_link.status, p.link, p.device, p.correctable, p.uncorrectable, v.answered ? "" : " (no answer)",
         v.link, v.device, v.correctable, v.uncorrectable, g_link.minutes_with_signal_errors, g_link.minutes);
}

/* The first look clears what training the link has left behind, and counts for nothing. */
void poll_link(NvmeDriver &d) noexcept {
    read_link(d, true);
    if (!g_link.started) {
        g_link.started = true;
        return;
    }
    ++g_link.minutes;
    if (g_link.pi.signal() || g_link.drive.signal()) {
        const uint32_t n = ++g_link.minutes_with_signal_errors;
        if (n <= 5u || n % 60u == 0u) link(d, true);
    }
    kpi_IORegistryEntry_setPropU64(g_prov_inst, "PCIeMinutes", g_link.minutes, 32u);
    kpi_IORegistryEntry_setPropU64(g_prov_inst, "PCIeMinutesWithSignalErrors",
                                   g_link.minutes_with_signal_errors, 32u);
}

} // namespace diag

/* nvme_drive_code.hpp says what it is for. */
DeviceDone stop_controller_dma(NvmeDriver &d) noexcept {
    constexpr uint32_t kUp = kPcieStatusPhylinkup | kPcieStatusDlActive;
    if ((d.rc.rd32(platform::kPcieMiscPcieStatus) & kUp) != kUp) return DeviceDone::when(true);
    d.bar0.wr32(kRegCc, 0u);
    const uint32_t cmd = pcie::ep_rd32(d.rc, 0x04u);
    if (cmd == 0xFFFFFFFFu) return DeviceDone::when(false);
    pcie::ep_wr32(d.rc, 0x04u, (cmd & 0xFFFFu) & ~kPciBusMaster);
    const uint32_t rb = pcie::ep_rd32(d.rc, 0x04u);
    return DeviceDone::when(rb != 0xFFFFFFFFu && (rb & kPciBusMaster) == 0u);
}

} // namespace

/* Switches the running controller to MSI-X and proves the interrupt with one admin command. INTx is off since
 * register_nvme(), and its mask has to be cleared before MSI-X is on. */
bool start_msix_locked(NvmeDriver &d) noexcept {
    DriveConfig drive{d.rc};
    d.bar0.wr32(kRegIntmc, 0xFFFFFFFFu);
    if (!msix::enable(drive, d.bar0, d.msix_place, rp1::msi::messageAddress, rp1::msi::nvmeVector))
        return false;
    d.msix = true;
    const uint32_t ticket = g_irq.ticket();
    NvmeSqe probe{};
    probe.opc = kAdminGetFeatures;
    probe.cdw10 = 0x07u; /* number of queues */
    (void)submit_admin_cmd_locked(d, probe, 1000000ULL);
    return d.online && d.msix && check_interrupt(d, ticket);
}

const char *setup_interrupt(NvmeDriver &d) noexcept {
    namespace msi = rp1::msi;
    if (!bootdev::pcie1_msi()) return "other wiring in the firmware's device tree";
    DriveConfig drive{d.rc};
    MmioRegion mip{};
    if (!mip.map(msi::mip1Base, msi::mipSize)) return "MIP1 not mapped";
    platform::ScopedIoLock guard(d.lock);
    if (!d.online) return "drive offline";
    d.msix_place = msix::find(drive, kBar0Bytes);
    if (!d.msix_place.cap) return "no MSI-X table in BAR0";
    if (!msi::map_message_window(d.rc, msi::mip1Base)) return "message window in use";
    IOService *nub = take_interrupt("/arm-io/nvme-msi", 0, nvme_interrupt, nullptr);
    if (!nub) return "no interrupt";
    if (relay_spi(msi::nvmeIntid, true)) {
        msi::accept(mip, msi::nvmeVector);
        if (g_irq.enable() && start_msix_locked(d)) return nullptr;
        g_irq.disable();
        (void)relay_spi(msi::nvmeIntid, false);
    }
    give_back_interrupt(nub, 0);
    return "MSI-X did not start";
}

static bool find_drive(Endpoint &ep) noexcept {
    uint32_t nvme_arg = 1u;
    const bool has_nvme_arg = kpi_PE_parse_boot_argn("malum_nvme", &nvme_arg, sizeof(nvme_arg));
    if (!pcie::nvme_enabled(has_nvme_arg, nvme_arg)) {
        klog("[PI5-NVME] skipped (malum_nvme=0)\n");
        return false;
    }

    MmioRegion rc{};
    if (!rc.map(platform::kPcie1RcBase, 0x10000u)) return false;

    const uint32_t pcie_st = rc.rd32(platform::kPcieMiscPcieStatus);
    if ((pcie_st & (kPcieStatusPhylinkup | kPcieStatusDlActive)) !=
        (kPcieStatusPhylinkup | kPcieStatusDlActive)) {
        /* Speed limit: boot-arg pi5_pcie_gen=1..3 wins, then the firmware FDT max-link-speed
         * property (set by config.txt dtparam=pciex1_gen), otherwise default to Gen 2. */
        const uint32_t dt_gen = bootdev::pcie1_link_speed();
        uint32_t gen = 0u;
        const bool from_arg =
            kpi_PE_parse_boot_argn("pi5_pcie_gen", &gen, sizeof(gen)) && gen >= 1u && gen <= 3u;
        if (!from_arg) gen = dt_gen ? dt_gen : 2u;
        klog("[PI5-NVME] PCIe1 link down (status=0x%08x); bringing up RC at Gen%u (%s)\n", pcie_st, gen,
             from_arg ? "pi5_pcie_gen"
             : dt_gen ? "dtparam=pciex1_gen"
                      : "default");
        if (!pcie::start_pcie1(rc, static_cast<uint8_t>(gen))) {
            klog("[PI5-NVME] PCIe1 bring-up failed (no NVMe SSD attached?)\n");
            return false;
        }
    }

    const uint32_t lnksta = rc.rd32(kPcieCapLinkStatusOff) >> 16;
    const uint8_t link_gen = static_cast<uint8_t>(lnksta & 0xFu);
    const uint8_t link_width = static_cast<uint8_t>((lnksta >> 4) & 0x3Fu);

    /* Program proven BCM2712 64 GiB hole-free inbound DMA (RC_BAR4=0x15 + UBUS_BAR4_REMAP) */
    platform::configure_bcm2712_inbound_dma(rc);

    const uint32_t id = pcie::ep_rd32(rc, 0x00u);
    const uint32_t cls = pcie::ep_rd32(rc, 0x08u);
    const uint32_t class_code = (cls >> 8) & 0xFFFFFFu;
    if (id == 0xFFFFFFFFu || id == 0u || class_code != 0x010802u) {
        if ((class_code >> 8) == 0x0604u) {
            klog("[PI5-NVME] PCIe1 Gen%u x%u has a PCIe switch/bridge at 01:00.0 (id=0x%08x class=0x%06x); "
                 "NVMe behind PCIe switches is not yet supported\n",
                 link_gen, link_width, id, class_code);
        } else {
            klog("[PI5-NVME] PCIe1 Gen%u x%u endpoint id=0x%08x class=0x%06x is not NVMe\n", link_gen,
                 link_width, id, class_code);
        }
        return false;
    }

    pcie::LinkTuning pcie_cfg{};
    if (!pcie::tune_pcie1_link(rc, pcie_cfg)) {
        klog("[PI5-NVME] Aborting startup: PCIe link MPS tuning failed closed\n");
        return false;
    }

    int irq = 1;
    (void)kpi_PE_parse_boot_argn("malum_nvme_irq", &irq, sizeof(irq));
    const uint32_t cmd_reg = pcie::ep_rd32(rc, 0x04u);
    const uint32_t bar0_lo_raw = pcie::ep_rd32(rc, 0x10u);
    const uint32_t bar0_hi = pcie::ep_rd32(rc, 0x14u);
    if (cmd_reg == 0xFFFFFFFFu || bar0_lo_raw == 0xFFFFFFFFu || bar0_hi == 0xFFFFFFFFu) {
        klog("[PI5-NVME] Aborting startup: PCI config read returned 0xFFFFFFFF (cmd=0x%08x "
             "bar0=0x%08x:%08x)\n",
             cmd_reg, bar0_hi, bar0_lo_raw);
        return false;
    }
    pcie::ep_wr32(rc, 0x04u, (cmd_reg & 0xFFFFu) | 0x0006u | (irq ? kPciIntxDisable : 0u));

    const uint32_t bar0_lo = bar0_lo_raw & ~0xFu;
    uint64_t bar0_pa = (static_cast<uint64_t>(bar0_hi) << 32) | bar0_lo;
    if (bar0_pa < platform::kPcie1MemBase) bar0_pa = platform::kPcie1MemBase | (bar0_pa & 0xFFFFFFFu);

    ep = {.rc = rc,
          .bar0_pa = bar0_pa,
          .irq_wanted = irq != 0,
          .id = id,
          .link_gen = link_gen,
          .link_width = link_width,
          .mps_bytes = pcie_cfg.mps_bytes,
          .mrrs_bytes = pcie_cfg.mrrs_bytes,
          .ext_tag = pcie_cfg.ext_tag,
          .aspm = pcie_cfg.aspm};
    return true;
}

} // namespace malum::nvme
