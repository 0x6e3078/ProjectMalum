#pragma once
/* PCIe1, the Pi 5's external PCIe connector, for the NVMe driver. */

#include "pcie_bringup_bcm2712.hpp"

namespace malum::pcie {

/* Starts the link at Gen max_gen at most and gives the single endpoint (bus 1, device 0) its BAR0 at PCIe address 0, i.e. CPU
 * address platform::kPcie1MemBase. This is bring_up_pcie1_with() with the calibration and the bridge reset;
 * malum_pcie_resets=0..3 leaves them out for comparing. Returns false on any failure. */
bool start_pcie1(MmioRegion &rc, uint8_t max_gen) noexcept;

/* From pcie_bringup_bcm2712.hpp, but in pcie_bcm2712.cpp:
 *
 * tune_pcie1_link() negotiates MPS, MRRS, Extended Tag and ASPM for RC + EP. Safe to call whoever trained the link; logs once
 * to serial. Returns false if RC and EP MPS remain mismatched after fail-closed 128 B fallback (caller must refuse NVMe
 * startup to avoid bus hangs / malformed TLPs).
 *
 * configure_endpoint() sets the bus numbers, BAR0 and the forwarding window. bring_up_pcie1_with() calls it. */

} // namespace malum::pcie
