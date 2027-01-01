// SPDX-License-Identifier: MIT
/* An NVMe drive behind the RK3588's PCIe controller with four lanes, the chip's part of the driver: nvme_drive_code.hpp has the
 * rest. The boot loader has started the link, given the drive its addresses and let it reach memory (U-Boot: `pci enum`), and
 * that is used as it is. Nothing here writes to the PCIe controller.
 *
 * Read-only for now: macOS sees a write-protected drive, and no command that changes anything on it gets there. */

#include "device_memory.hpp"
#include "malum_platform.hpp"
#include "pcie_link_rk3588.hpp"
#include "rk3588_power_proto.hpp"
#include "vma2_kpi.hpp"

#define MALUM_NVME_LOG "[MALUM-NVME]"

namespace malum::nvme {

namespace chip {
inline constexpr const char *kControllerClass = "MalumNVMeController";
inline constexpr const char *kDriveClass = "MalumNVMe";
inline constexpr const char *kProduct = "NVMe drive"; /* for a drive without a name */
inline constexpr const char *kInfo = "RK3588 PCIe NVMe, read-only";
inline constexpr const char *kHmbBootArg = "malum_nvme_hmb_mb";
inline constexpr uint64_t kMaxDramPhys = platform::kRamEnd;
inline constexpr bool kReadOnly = true;
inline bool may_write(const char *) noexcept {
    return false;
}
inline void busy() noexcept {}
} // namespace chip

namespace {

/* Only the interrupt needs the drive's configuration space, and there is none yet: the driver asks the drive instead. */
struct DriveConfig {
    MmioRegion &rc;
    uint32_t read(uint32_t) noexcept { return 0xFFFFFFFFu; }
    void write(uint32_t, uint32_t) noexcept {}
};

} // namespace

} // namespace malum::nvme

#include "nvme_drive_code.hpp"

namespace malum::nvme {

namespace {

pcie::Link link_of_port(MmioRegion &port) noexcept {
    return pcie::link_of([&port](uint32_t at) noexcept { return port.rd32(at); });
}

/* The drive itself has to say that it has stopped (CSTS.RDY = 0). Until then its memory stays reserved. A drive without a link
 * cannot say anything, and cannot reach the memory either. */
DeviceDone stop_controller_dma(NvmeDriver &d) noexcept {
    if (link_of_port(d.rc).width == 0u) return DeviceDone::when(true);
    d.bar0.wr32(kRegCc, 0u);
    return DeviceDone::when(wait_csts_ready(d, false));
}

} // namespace

const char *setup_interrupt(NvmeDriver &) noexcept {
    return "no interrupt on this chip yet";
}

static bool in_pcie3_window(uint64_t bar) noexcept {
    if (bar % kBar0Bytes != 0u) return false;
    const bool in_mem32 = bar >= platform::kPcie3Window &&
                          bar - platform::kPcie3Window <= platform::kPcie3WindowBytes - kBar0Bytes;
    const bool in_mem64 = bar >= platform::kPcie3Mem64Window &&
                          bar - platform::kPcie3Mem64Window <= platform::kPcie3Mem64WindowBytes - kBar0Bytes;
    return in_mem32 || in_mem64;
}

/* The boot-arg says where U-Boot put the drive. A read of the PCIe controller's registers never comes back if U-Boot has not started
 * it (`pci enum`), so that is looked up first. */
static bool find_drive(Endpoint &ep) noexcept {
    uint64_t bar = 0u;
    if (!kpi_PE_parse_boot_argn("malum_nvme_bar", &bar, sizeof(bar))) return false;
    if (!in_pcie3_window(bar)) {
        klog(MALUM_NVME_LOG " malum_nvme_bar=0x%llx is not in the PCIe controller's window\n", bar);
        return false;
    }
    MmioRegion pmu{}, cru{};
    if (!pmu.map(rk3588_power::kPmuPhys, 0x10000u) || !cru.map(rk3588_power::kCruPhys, 0x1000u)) return false;
    if (!rk3588_power::pcie_started(pmu.rd32(rk3588_power::kPmuRepairStatus),
                                    pmu.rd32(rk3588_power::kPmuIdleStatus),
                                    cru.rd32(rk3588_power::kCruSoftReset32))) {
        klog(MALUM_NVME_LOG " the PCIe controller is off or in reset: `pci enum` in U-Boot starts it\n");
        return false;
    }
    MmioRegion port{}, regs{};
    if (!port.map(platform::kPcie3Dbi, 0x1000u) || !regs.map(bar, 0x1000u)) return false;
    const pcie::Link link = link_of_port(port);
    if (link.width == 0u) {
        klog(MALUM_NVME_LOG " the PCIe link is down\n");
        return false;
    }
    const uint32_t cap = regs.rd32(kRegCapLo), version = regs.rd32(kRegVs);
    if (cap == 0u || cap == 0xFFFFFFFFu || version >> 16 == 0u || version >> 16 > 9u) {
        klog(MALUM_NVME_LOG " no NVMe drive at 0x%llx\n", bar);
        return false;
    }
    ep = {.rc = port,
          .bar0_pa = bar,
          .irq_wanted = false,
          .id = 0u,
          .link_gen = link.gen,
          .link_width = link.width,
          .mps_bytes = 0u,
          .mrrs_bytes = 0u,
          .ext_tag = false,
          .aspm = 0u};
    return true;
}

} // namespace malum::nvme
