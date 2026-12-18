#pragma once
/* Pure BCM2712 PCIe1 link-training wait and boot-arg policy shared by pcie_bcm2712.cpp,
 * nvme_bcm2712.cpp, and host unit tests. */

#include <stdint.h>

namespace ravyn::pcie {

/* Initial settle after PERST# deassertion before first LTSSM link_up() poll. */
inline constexpr uint32_t kPerstSettleMs = 10u;
/* PCIe CEM T_pvperl minimum wait after PERST# deassertion before endpoint config cycles. */
inline constexpr uint32_t kCemMinWaitMs = 100u;
/* Poll step while waiting for PCIe1 link training. */
inline constexpr uint32_t kLinkPollStepMs = 5u;
/* Maximum total post-PERST# link training wait (cuts empty-slot wait from 200 ms to 100 ms). */
inline constexpr uint32_t kLinkTimeoutMs = 100u;

/* Remaining PCIe CEM settle time if link trained before kCemMinWaitMs. */
constexpr uint32_t cem_remaining_ms(uint32_t elapsed_ms) noexcept {
    return elapsed_ms < kCemMinWaitMs ? (kCemMinWaitMs - elapsed_ms) : 0u;
}

/* Stage 2b PCIe1/NVMe bring-up is enabled by default unless malum_nvme=0 is passed. */
constexpr bool nvme_enabled(bool arg_present, uint32_t arg_value) noexcept {
    return !arg_present || arg_value != 0u;
}

} // namespace ravyn::pcie
