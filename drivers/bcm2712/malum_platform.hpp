#pragma once
/* Shared BCM2712 + RP1 freestanding C++20 platform primitives for malum-kext.
 *
 * Consolidates cross-driver infrastructure used by SDHCI, RP1 Ethernet,
 * RP1 USB 3.0 xHCI, VideoCore VII V3D, Display, and BCM2712 PCIe/NVMe:
 *   - BCM2712 64 GiB inbound DMA setup and its addresses
 *   - Barriers, waits, locks and DMA memory, from core's platform_helpers.hpp
 *   - BCM2712 PCIe1 (x1 FFC NVMe) & PCIe2 (RP1) root-complex register map
 */

#include <stddef.h>
#include <stdint.h>

#include "board_info.hpp"
#include "platform_helpers.hpp"
#include "vma2_kpi.hpp"

namespace malum::platform {

using board::is_bcm2712_d0;

using gpu_va_t = uint32_t;

/* BCM2712 hole-free 64 GiB inbound DMA window (RC_BAR4 @ 0x10_0000_0000 -> Host 0x0). */
inline constexpr dma_addr_t kRp1DmaWindowBase = 0x1000000000ULL;
inline constexpr uint64_t kRp1DmaWindowLimit = 0x1000000000ULL;

/* BCM2712 PCIe Root Complex MMIO bases (Pi 5 DTB):
 *   - PCIe1 (x1 FFC NVMe connector): 0x1000110000
 *   - PCIe2 (RP1 southbridge):       0x1000120000
 */
inline constexpr phys_addr_t kPcie1RcBase = 0x1000110000ULL;
inline constexpr phys_addr_t kPcie2RcBase = 0x1000120000ULL;
inline constexpr phys_addr_t kPcie1MemBase = 0x1B00000000ULL;
inline constexpr phys_addr_t kRp1Bar1Base = 0x1C00000000ULL;

/* Broadcom STB / BCM2712 PCIe RC register offsets */
inline constexpr uint32_t kPcieMiscCtrl = 0x4008u;
inline constexpr uint32_t kPcieMiscRcBar2CfgLo = 0x4034u;
inline constexpr uint32_t kPcieMiscRcBar2CfgHi = 0x4038u;
inline constexpr uint32_t kPcieMiscPcieStatus = 0x4068u;
inline constexpr uint32_t kPcieMiscUbusBar2Remap = 0x40B4u;
inline constexpr uint32_t kPcieMiscUbusBar2RemapHi = 0x40B8u;
inline constexpr uint32_t kPcieMiscRcBar4CfgLo = 0x40D4u;
inline constexpr uint32_t kPcieMiscRcBar4CfgHi = 0x40D8u;
/* RC_BAR5/RC_BAR6 config and UBUS remap offsets: worproject/edk2-platforms Bcm2712Pcie.h (BSD-2-Clause-Patent). */
inline constexpr uint32_t kPcieMiscRcBar5CfgLo = 0x40DCu;
inline constexpr uint32_t kPcieMiscRcBar5CfgHi = 0x40E0u;
inline constexpr uint32_t kPcieMiscRcBar6CfgLo = 0x40E4u;
inline constexpr uint32_t kPcieMiscRcBar6CfgHi = 0x40E8u;
inline constexpr uint32_t kPcieMiscUbusBar4RemapLo = 0x410Cu;
inline constexpr uint32_t kPcieMiscUbusBar4RemapHi = 0x4110u;
inline constexpr uint32_t kPcieMiscUbusBar5RemapLo = 0x4114u;
inline constexpr uint32_t kPcieMiscUbusBar5RemapHi = 0x4118u;
inline constexpr uint32_t kPcieMiscUbusBar6RemapLo = 0x411Cu;
inline constexpr uint32_t kPcieMiscUbusBar6RemapHi = 0x4120u;
inline constexpr uint32_t kPcieExtCfgIndex = 0x9000u;
inline constexpr uint32_t kPcieExtCfgData = 0x8000u;

inline constexpr dma_addr_t phys_to_bcm2712_dma(phys_addr_t phys) noexcept {
    return phys | kRp1DmaWindowBase;
}

/* The same under the name that nvme_drive_code.hpp has for it on every chip */
inline constexpr dma_addr_t phys_to_dma(phys_addr_t phys) noexcept {
    return phys_to_bcm2712_dma(phys);
}

inline constexpr dma_addr_t phys_to_rp1_dma(phys_addr_t phys) noexcept {
    return phys_to_bcm2712_dma(phys);
}

inline constexpr phys_addr_t rp1_dma_to_phys(dma_addr_t dma) noexcept {
    return dma & ~kRp1DmaWindowBase;
}

/* Program the hardware-verified BCM2712 PCIe inbound DMA layout (bcm2712.dtsi):
 *   - RC_BAR4: 64 GiB @ PCIe 0x10_0000_0000 -> Host 0x00_0000_0000 (hole-free)
 *   - RC_BAR2/5/6 fallback windows for legacy 32/36-bit accesses
 *   - Enables RC MEM + Bus Master and SCB_ACCESS_EN with >= 64 GiB SCB0 size.
 */
inline void configure_bcm2712_inbound_dma(MmioRegion &rc) noexcept {
    const uint32_t rc_cmd = rc.rd32(0x0004u);
    if ((rc_cmd & 0x06u) != 0x06u) rc.wr32(0x0004u, rc_cmd | 0x06u);

    uint32_t mc = rc.rd32(kPcieMiscCtrl) | (1u << 12); /* SCB_ACCESS_EN */
    if (((mc >> 27) & 0x1Fu) < 19u) {
        mc = (mc & ~(0x1Fu << 27)) | (19u << 27);
    }
    rc.wr32(kPcieMiscCtrl, mc);

    /* RC_BAR2: PCIe 0x00_0000_0000, size=2 GiB (0x10) -> Host 0x0 */
    rc.wr32(kPcieMiscRcBar2CfgLo, 0x00000010u);
    rc.wr32(kPcieMiscRcBar2CfgHi, 0x00000000u);
    rc.wr32(kPcieMiscUbusBar2RemapHi, 0x00000000u);
    rc.wr32(kPcieMiscUbusBar2Remap, 0x00000001u);

    /* RC_BAR4: PCIe 0x10_0000_0000, size=64 GiB (0x15) -> Host 0x0 (hole-free!) */
    rc.wr32(kPcieMiscRcBar4CfgLo, 0x00000015u);
    rc.wr32(kPcieMiscRcBar4CfgHi, 0x00000010u);
    rc.wr32(kPcieMiscUbusBar4RemapHi, 0x00000000u);
    rc.wr32(kPcieMiscUbusBar4RemapLo, 0x00000001u);

    /* RC_BAR5: PCIe 0x01_0000_0000, size=4 GiB (0x11) -> Host 0x01_0000_0000 */
    rc.wr32(kPcieMiscRcBar5CfgLo, 0x00000011u);
    rc.wr32(kPcieMiscRcBar5CfgHi, 0x00000001u);
    rc.wr32(kPcieMiscUbusBar5RemapHi, 0x00000001u);
    rc.wr32(kPcieMiscUbusBar5RemapLo, 0x00000001u);

    /* RC_BAR6: PCIe 0x00_C000_0000, size=1 GiB (0x0F) -> Host 0x00_C000_0000 */
    rc.wr32(kPcieMiscRcBar6CfgLo, 0xC000000Fu);
    rc.wr32(kPcieMiscRcBar6CfgHi, 0x00000000u);
    rc.wr32(kPcieMiscUbusBar6RemapHi, 0x00000000u);
    rc.wr32(kPcieMiscUbusBar6RemapLo, 0xC0000001u);
    dsb_sy();
}

} // namespace malum::platform

/* Forward bridge for the Malum -> Malum rename (chore/rename-malum-2): the clean-room HDMI audio sources
 * (hdmi_audio_*) are already written against malum::. Drop this block when the rename lands. */
namespace malum {
using namespace malum;
} // namespace malum
