#pragma once
/* Firmware-FDT checks for the RP1 MSI-X -> MIP0 wiring and the RP1 USB hosts that use it.
 * Ported from Pectin (github.com/Cosmo/pectin, PR #19 0fdb947) by Cosmo; MIT, used with permission. */
#include "firmware_fdt.hpp"
#include "rp1_msi.hpp"

namespace ravyn::rp1 {
inline constexpr char kPcie2Path[] = "/axi/pcie@1000120000";
inline constexpr char kRp1Path[] = "/axi/pcie@1000120000/rp1";

/* MIP0 at 0x10_0013_0000 serves PCIe2's MSIs through the 4 KiB message page, with vectors 0..63 on GIC
 * SPI 128..191. */
inline bool supportsMsi(firmware::Tree t) noexcept {
    using namespace firmware;
    constexpr auto m = "/axi/msi-controller@1000130000";
    const auto gic = t.ph("/soc@107c000000/interrupt-controller@7fff9000");
    const auto ranges = t.get(kPcie2Path, "dma-ranges");
    constexpr uint32_t addrHi = msi::messageAddress >> 32, addrLo = uint32_t(msi::messageAddress);
    constexpr uint32_t baseHi = msi::mipBase >> 32, baseLo = uint32_t(msi::mipBase);
    if (!gic || !t.ph(m) || !t.enabled(m) || !text(t.get(m, "compatible"), "brcm,bcm2712-mip") ||
        !cells(t.get(kPcie2Path, "msi-parent"), {t.ph(m)}) ||
        !cells(t.get(m, "reg"), {baseHi, baseLo, 0u, msi::mipSize, addrHi, addrLo, 0u, 0x1000u}) ||
        !cells(t.get(m, "msi-ranges"), {gic, 0u, 128u, 1u, msi::vectorCount}) ||
        !cells(t.get(m, "brcm,msi-offset"), {0u}))
        return false;
    for (unsigned i = 0; i + 28 <= ranges.size; i += 28)
        if (cells({ranges.bytes + i, 28}, {0x3000000u, addrHi, addrLo, baseHi, baseLo, 0u, 0x1000u}))
            return true;
    return false;
}

/* Bit i set: RP1 USB host i is an enabled DWC3 in host mode whose first event ring is the edge-triggered
 * RP1 interrupt the router expects, behind a verified MSI-X path. */
inline unsigned usbInterrupts(firmware::Tree t) noexcept {
    using namespace firmware;
    if (!supportsMsi(t) || !t.enabled(kPcie2Path) || !t.enabled(kRp1Path) || !t.ph(kRp1Path) ||
        !cells(t.get(kRp1Path, "interrupt-parent"), {t.ph(kRp1Path)}))
        return 0;
    const auto host = [&](const char *node, uint32_t address, uint32_t line) {
        return t.enabled(node) && text(t.get(node, "compatible"), "snps,dwc3") &&
               text(t.get(node, "dr_mode"), "host") &&
               cells(t.get(node, "reg"), {0xc0u, address, 0u, 0x100000u}) &&
               cells(t.get(node, "interrupts"), {line, 1u});
    };
    return (host("/axi/pcie@1000120000/rp1/usb@200000", 0x40200000, msi::usb0) ? 1u : 0u) |
           (host("/axi/pcie@1000120000/rp1/usb@300000", 0x40300000, msi::usb1) ? 2u : 0u);
}
} // namespace ravyn::rp1
