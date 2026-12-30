#pragma once
/* The boot option malum_nvme, shared by nvme_bcm2712.cpp and the host tests. */

#include <stdint.h>

namespace malum::pcie {

/* Stage 2b PCIe1/NVMe bring-up is enabled by default unless malum_nvme=0 is passed. */
constexpr bool nvme_enabled(bool arg_present, uint32_t arg_value) noexcept {
    return !arg_present || arg_value != 0u;
}

} // namespace malum::pcie
