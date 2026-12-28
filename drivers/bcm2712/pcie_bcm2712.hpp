#pragma once
/* BCM2712 PCIe1 (external FFC connector) root complex bring-up when the bootloader left the link down.
 * Sequence and register values follow Linux drivers/pci/controller/pcie-brcmstb.c (BCM2712 path),
 * drivers/reset/reset-brcmstb{,-rescal}.c and bcm2712.dtsi from raspberrypi/linux rpi-6.12.y. */

#include "vma2_kpi.hpp"

namespace malum::pcie {

struct LinkTuning {
    uint16_t mps_bytes;  /* Negotiated Max Payload Size in bytes (128 or 256). */
    uint16_t mrrs_bytes; /* Negotiated Max Read Request Size in bytes (128..4096). */
    bool ext_tag;        /* Endpoint Extended Tag Field (8-bit tags) enabled. */
    uint8_t aspm;        /* Active ASPM control bits (0=off, 1=L0s, 2=L1, 3=L0s+L1). */
};

/* Resets and configures the RC mapped at rc, trains the link (Gen max_gen) and assigns BAR0 of the
 * single endpoint (bus 1, device 0) at PCIe address 0, i.e. CPU address platform::kPcie1MemBase.
 * Returns false on any failure. */
bool bring_up_pcie1(MmioRegion &rc, uint8_t max_gen) noexcept;

/* Capability-negotiated PCIe transaction/link tuning (MPS, MRRS, Extended Tag, ASPM) for RC + EP.
 * Safe to call whether the bootloader or bring_up_pcie1() trained the link; logs once to serial.
 * Returns false if RC and EP MPS remain mismatched after fail-closed 128 B fallback (caller must
 * refuse NVMe startup to avoid bus hangs / malformed TLPs). */
bool tune_pcie1_link(MmioRegion &rc, LinkTuning &out) noexcept;

/* Config space of the endpoint (bus 1, device 0, function 0) through the RC's EXT_CFG window. */
uint32_t ep_rd32(MmioRegion &rc, uint16_t off) noexcept;
void ep_wr32(MmioRegion &rc, uint16_t off, uint32_t val) noexcept;

} // namespace malum::pcie
